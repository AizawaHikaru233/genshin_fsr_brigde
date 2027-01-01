//! 插件包自更新。
//!
//! 流程：查 GitHub Releases 的最新 tag → 比版本 → 下载整包（7z/zip，走系统代理与加速线路
//! 测速）→ 解到临时目录 → 把整包里的 `payload\` 覆盖到本地 payload → 发布包目录下再更新根目录
//! 文件（`Package-Version.txt` / `upstream-versions.json` / `README.md` / `Feedback.txt` / `license\`）
//! 与安装器 exe（运行中的自身先改名成同目录 `.old` 再写新 exe，失败完整回滚；开发目录缺
//! `Package-Version.txt` 时跳过根元数据与 exe）→ 覆盖前备份的「实际在用」ini 回填回去 →
//! 重新写一遍注入链。旧 `.old` 残留由下次启动的后台线程清理。
//!
//! 版本化组件（Bridge / OptiScaler）覆盖后目录名会变，这里顺手把当前启用版本切到最新的那个，
//! 否则用户更新完跑的还是旧目录里的 DLL。

use std::fs;
use std::path::{Path, PathBuf};
use std::sync::atomic::AtomicBool;
use std::time::Duration;

use serde_json::{json, Value};

use crate::fetch::{self, Report};
use crate::settings::Settings;
use crate::{gamepath, install, paths, pkg};

/// 去掉数字型版本号前多余的 `v`/`V` 前缀，避免前端拼装或日志输出出现 `vv3.0.1`；
/// 非数字占位符（如 `未知`、`vNext`）保持原样，避免误剥字符。
pub(crate) fn normalize_version(raw: &str) -> String {
    let s = raw.trim();
    let stripped = s.trim_start_matches(['v', 'V']);
    if stripped.chars().next().is_some_and(|c| c.is_ascii_digit()) {
        stripped.to_string()
    } else {
        s.to_string()
    }
}

/// 生成带单个小写 `v` 前缀的展示用版本号；非数字占位符原样返回，避免出现 `v未知`。
pub(crate) fn display_version(raw: &str) -> String {
    let norm = normalize_version(raw);
    if norm.chars().next().is_some_and(|c| c.is_ascii_digit()) {
        format!("v{norm}")
    } else {
        norm
    }
}

/// 发布包根目录里安装器 exe 的固定文件名。
pub const INSTALLER_EXE_NAME: &str = "GenshinFSRBridgeInstaller.exe";

/// 当前运行安装器 exe 的编译版本（`Cargo.toml` 的 `CARGO_PKG_VERSION`）。
pub fn installer_version() -> String {
    normalize_version(env!("CARGO_PKG_VERSION"))
}

/// 安装器 exe 是否落后于本地插件包（包已更新到新版但 exe 还是旧版）。
pub fn installer_behind_package(pkg: &str, exe: &str) -> bool {
    newer(pkg, exe)
}

/// 远端版本是否比本地包版本或安装器 exe 版本新；半更新态（包已新、exe 落后）也返回 true。
pub fn needs_update(remote: &str, pkg: &str, exe: &str) -> bool {
    newer(remote, pkg) || newer(remote, exe)
}

/// 本地包版本（包根 `Package-Version.txt`）。
pub fn local_version() -> String {
    let v = normalize_version(&paths::package_version());
    if v.is_empty() {
        "未知".to_string()
    } else {
        v
    }
}

/// 从字符串里抽数字段：`v2.3.1` → [2,3,1]。
fn numbers(text: &str) -> Vec<u64> {
    let mut out = Vec::new();
    let mut cur = String::new();
    for ch in text.chars() {
        if ch.is_ascii_digit() {
            cur.push(ch);
        } else if !cur.is_empty() {
            out.push(cur.parse().unwrap_or(0));
            cur.clear();
        }
    }
    if !cur.is_empty() {
        out.push(cur.parse().unwrap_or(0));
    }
    out
}

/// remote 是否比 local 新（按数字段逐位比较）。
pub fn newer(remote: &str, local: &str) -> bool {
    let a = numbers(remote);
    let b = numbers(local);
    if a.is_empty() {
        return false;
    }
    for i in 0..a.len().max(b.len()) {
        let x = *a.get(i).unwrap_or(&0);
        let y = *b.get(i).unwrap_or(&0);
        if x != y {
            return x > y;
        }
    }
    false
}

/// 查 GitHub 上的最新版本，与本地包和安装器 exe 比。返回给界面的结构。
pub fn check() -> Value {
    let local = local_version();
    let exe_version = installer_version();
    let installer_outdated = installer_behind_package(&local, &exe_version);
    match fetch::latest_release() {
        Ok(rel) => {
            let norm = normalize_version(&rel.tag);
            let remote = if norm.is_empty() {
                rel.tag.trim().to_string()
            } else {
                norm
            };
            let pkg_newer = newer(&rel.tag, &local);
            let exe_newer = newer(&rel.tag, &exe_version);
            json!({
                "ok": true,
                "local": local,
                "exeVersion": exe_version,
                "remote": remote,
                "newer": pkg_newer || exe_newer,
                "pkgNewer": pkg_newer,
                "exeNewer": exe_newer,
                "installerOutdated": installer_outdated,
                "asset": rel.name,
            })
        }
        Err(error) => json!({
            "ok": false,
            "local": local,
            "exeVersion": exe_version,
            "installerOutdated": installer_outdated,
            "error": error,
        }),
    }
}

/// 覆盖型更新。成功返回 `{version, files, inis, switched}`；替换了安装器 exe 时另含
/// `exeUpdated:true` 与 `launchExe`。
pub fn apply(s: &mut Settings, report: Report) -> Result<Value, String> {
    let local = local_version();
    let exe_local = installer_version();
    report("正在查询最新版本…");
    let rel = fetch::latest_release()?;
    if !needs_update(&rel.tag, &local, &exe_local) {
        return Err(format!("已经是最新版本（{}）", display_version(&local)));
    }
    report(&format!(
        "发现新版本 {}（当前 {}），开始下载",
        display_version(&rel.tag),
        display_version(&local)
    ));

    let tmp = fetch::temp_dir("update")?;
    let _cleanup = TempDir(tmp.clone());

    let archive = tmp.join(&rel.name);
    let size = fetch::download_mirrored(&rel.url, &archive, "插件包", report)?;
    // 只认 GitHub API 给的 sha256 摘要：没有摘要就拒绝安装。
    let expected = rel
        .sha256
        .as_ref()
        .ok_or_else(|| "GitHub 没有给该附件提供 SHA-256 摘要，已拒绝安装未校验的压缩包".to_string())?;
    crate::verify::check_sha256(&archive, expected, "插件包")?;
    report(&format!("已下载 {}，正在解压", crate::fetch::human(size)));

    let extracted = tmp.join("x");
    fetch::extract_archive(&archive, &extracted)?;
    let new_payload = fetch::find_payload_root(&extracted)
        .ok_or_else(|| "下载到的包里没有 payload 目录".to_string())?;
    let new_root = new_payload
        .parent()
        .map(Path::to_path_buf)
        .unwrap_or_else(|| extracted.clone());

    // 先把「实际在用」的 ini 存到临时目录
    let backup = tmp.join("ini");
    fs::create_dir_all(&backup).map_err(|e| format!("无法创建临时目录：{e}"))?;
    let mut saved: Vec<&'static str> = Vec::new();
    for kind in KINDS {
        if let Some(src) = live_path(kind, s) {
            if src.is_file() {
                let dst = backup.join(backup_name(kind));
                fs::copy(&src, &dst)
                    .map_err(|e| format!("备份 {} 失败：{e}", src.display()))?;
                saved.push(kind);
            }
        }
    }
    report(&format!("已备份 {} 个在用的 ini", saved.len()));

    let prev_bridge_dir = s.bridge_dir.clone();
    let prev_bridge_actual = pkg::chosen_dir("bridge", s);
    let prev_opti_dir = s.opti_dir.clone();
    let mut rollback = RollbackJournal::new(tmp.join("rollback"));

    report("正在覆盖组件文件…");
    let exe_dir = paths::exe_dir();
    let current_exe = std::env::current_exe().ok();
    // 2027-01-01（issue #54 / NOTE 6）：只有发布包目录（根目录存在 Package-Version.txt）才覆盖
    // 根元数据与 license；开发目录没有该文件，跳过以免污染工作区（如 Installer\app\README.md）。
    let was_package_dir = !exe_dir.as_os_str().is_empty()
        && exe_dir.join("Package-Version.txt").is_file();
    let mut exe_target: Option<(PathBuf, PathBuf, bool)> = None;
    let mut exe_updated = false;
    let overlay_result: Result<usize, String> = (|| {
        // 发布包必须自带安装器 exe，缺了直接失败并回滚，避免包版本写成新版而 exe 仍是旧版
        if new_root.join("Package-Version.txt").is_file()
            && !new_root.join(INSTALLER_EXE_NAME).is_file()
        {
            return Err(format!("更新包缺少 {INSTALLER_EXE_NAME}"));
        }
        let mut count = rollback.copy_tree_tracked(&new_payload, &paths::payload_dir())?;
        if was_package_dir {
            for name in [
                "Package-Version.txt",
                "upstream-versions.json",
                "README.md",
                "Feedback.txt",
            ] {
                let src = new_root.join(name);
                if src.is_file() {
                    rollback.copy_file_tracked(&src, &exe_dir.join(name))?;
                    count += 1;
                }
            }
            let license = new_root.join("license");
            if license.is_dir() {
                count += rollback.copy_tree_tracked(&license, &exe_dir.join("license"))?;
            }
        }
        if let Some((src, dst, running_self)) =
            resolve_installer_exe_target(&new_root, &exe_dir, current_exe.as_deref())
        {
            if running_self {
                // 运行中的 exe 不能直接覆盖：先改名暂存为同目录 `.old` 再写入新 exe
                rollback.replace_running_file_tracked(&src, &dst)?;
            } else {
                rollback.copy_file_tracked(&src, &dst)?;
            }
            exe_target = Some((src, dst, running_self));
            exe_updated = true;
            count += 1;
        }
        Ok(count)
    })();
    let files = match overlay_result {
        Ok(n) => n,
        Err(err) => {
            let issues = rollback.rollback();
            for issue in issues {
                crate::log::write(&format!("[update] 回滚问题: {issue}"));
            }
            return Err(format!("覆盖组件文件失败，已回滚：{err}"));
        }
    };

    // 版本化组件：切到最新的版本目录，否则更新完跑的还是旧 DLL
    let mut switched = Vec::new();
    let old_bridge_dir = prev_bridge_actual.clone();
    let mut bridge_migrated: Option<(String, String)> = None;
    if let Some(best) = newest_dir("bridge") {
        if best != s.bridge_dir {
            switched.push(format!("Bridge → {best}"));
            if !old_bridge_dir.is_empty() && !best.eq_ignore_ascii_case(&old_bridge_dir) {
                bridge_migrated = Some((old_bridge_dir.clone(), best.clone()));
            }
            s.bridge_dir = best;
        }
    }
    if let Some(best) = newest_dir("opti") {
        if best != s.opti_dir {
            switched.push(format!("OptiScaler → {best}"));
            s.opti_dir = best;
        }
    }

    report("正在回填 ini 配置…");
    let mut restored: Vec<String> = Vec::new();
    let finish_result: Result<(), String> = (|| {
        if let Some((ref old_dir, ref new_dir)) = bridge_migrated {
            let old_xefg = paths::payload_dir().join(old_dir).join("XeFG");
            if old_xefg.is_dir() {
                let new_xefg = paths::payload_dir().join(new_dir).join("XeFG");
                let copied = rollback.copy_tree_missing_tracked(&old_xefg, &new_xefg)?;
                if copied > 0 {
                    crate::log::write(&format!(
                        "[update] 已迁移 XeFG 运行时: {old_dir}\\XeFG → {new_dir}\\XeFG（{copied} 个文件）"
                    ));
                }
            }
        }
        for kind in &saved {
            let src = backup.join(backup_name(kind));
            if let Some(dst) = live_path(kind, s) {
                rollback.copy_file_tracked(&src, &dst)?;
                restored.push(dst.display().to_string());
            }
        }

        // 重新写一遍托管键与注入链（新版本目录的路径要落进 fps_config.json）
        if !s.game_dir.is_empty() {
            if let Some(exe) = gamepath::find_game_exe(std::path::Path::new(&s.game_dir)) {
                let cancel = AtomicBool::new(false);
                let selected = pkg::with_mandatory(&s.selected);
                let outcome = install::apply(&exe, s.fps, &selected, s, &cancel, |_| {});
                if !outcome.ok {
                    return Err(format!(
                        "重建注入链失败（{}）：{}",
                        outcome.failed_component, outcome.error
                    ));
                }
            }
        }
        Ok(())
    })();
    if let Err(err) = finish_result {
        let issues = rollback.rollback();
        for issue in issues {
            crate::log::write(&format!("[update] 回滚问题: {issue}"));
        }
        s.bridge_dir = prev_bridge_dir;
        s.opti_dir = prev_opti_dir;
        return Err(format!("更新收尾失败，已回滚：{err}"));
    }

    let norm_pkg = normalize_version(&paths::package_version());
    let resolved_version = if norm_pkg.is_empty() {
        normalize_version(rel.tag.trim())
    } else {
        norm_pkg
    };
    let exe_log_suffix = if exe_updated { "，安装器 exe 已替换待重启" } else { "" };
    crate::log::write(&format!(
        "插件包已更新: {} → {}（覆盖 {} 个文件，回填 {} 个 ini{}）",
        local,
        resolved_version,
        files,
        restored.len(),
        exe_log_suffix
    ));
    let mut result = json!({
        "version": resolved_version,
        "files": files,
        "inis": restored,
        "switched": switched,
    });
    if exe_updated {
        result["exeUpdated"] = json!(true);
        if let Some((_, dst, _)) = exe_target {
            result["launchExe"] = json!(paths::to_display(&dst));
        }
    }
    Ok(result)
}

/// 需要备份/回填的 ini 种类。
/// 刻意**不含** `ReShadePreset.ini`：它在游戏目录、由用户自己调（ReShade 界面 / 手改），
/// 包更新不该碰它；只有「恢复默认设置」才会覆盖。
const KINDS: &[&str] = &["reshade", "bridge", "opti", "texture"];

fn backup_name(kind: &str) -> &'static str {
    match kind {
        "reshade" => "ReShade.ini",
        "bridge" => "Bridge.ini",
        "opti" => "OptiScaler.ini",
        _ => "TextureLoader.ini",
    }
}

/// 某种 ini 在「实际使用位置」上的路径。
fn live_path(kind: &str, s: &Settings) -> Option<PathBuf> {
    match kind {
        "reshade" => {
            if s.game_dir.is_empty() {
                None
            } else {
                Some(PathBuf::from(&s.game_dir).join("ReShade.ini"))
            }
        }
        "bridge" => Some(pkg::dll_path_of("bridge", s).parent()?.join("Dx11FsrBridge.ini")),
        "opti" => Some(pkg::dll_path_of("opti", s).parent()?.join("OptiScaler.ini")),
        _ => Some(paths::payload_dir().join("TextureLoader").join("TextureLoader.ini")),
    }
}

/// payload 里当前版本号最大的版本目录（按目录名里的数字比）。
fn newest_dir(id: &str) -> Option<String> {
    pkg::versions_of(id)
        .into_iter()
        .max_by(|a, b| numbers(&a.dir).cmp(&numbers(&b.dir)))
        .map(|v| v.dir)
}

/// 规范化目录路径用于同目录比较：尽量解析符号链接/`..`，去掉 Windows `\\?\` 前缀，
/// 统一分隔符并转小写（Windows 路径大小写不敏感）。
fn normalize_dir_for_compare(path: &Path) -> String {
    let resolved = fs::canonicalize(path).unwrap_or_else(|_| path.to_path_buf());
    let text = resolved.to_string_lossy();
    let stripped = if let Some(rest) = text.strip_prefix(r"\\?\UNC\") {
        format!(r"\\{rest}")
    } else if let Some(rest) = text.strip_prefix(r"\\?\") {
        rest.to_string()
    } else {
        text.into_owned()
    };
    stripped
        .replace('/', "\\")
        .trim_end_matches('\\')
        .to_ascii_lowercase()
}

fn same_path_dir(a: &Path, b: &Path) -> bool {
    normalize_dir_for_compare(a) == normalize_dir_for_compare(b)
}

/// 解析安装器 exe 的更新目标 `(src, dst, is_running_self)`。
///
/// - `exe_dir` 为空或开发目录（缺少 `Package-Version.txt`）返回 `None`；
/// - 正在运行的 `current_exe` 与 `exe_dir` 同目录且存在：目标为 `current_exe`（兼容改名运行），
///   `is_running_self=true`；
/// - 否则回退 `exe_dir/GenshinFSRBridgeInstaller.exe`（存在才返回，`is_running_self=false`）；
/// - 新包缺 exe 或无可用目标一律 `None`。
fn resolve_installer_exe_target(
    new_root: &Path,
    exe_dir: &Path,
    current_exe: Option<&Path>,
) -> Option<(PathBuf, PathBuf, bool)> {
    if exe_dir.as_os_str().is_empty() {
        return None;
    }
    let src = new_root.join(INSTALLER_EXE_NAME);
    if !src.is_file() {
        return None;
    }
    if !exe_dir.join("Package-Version.txt").is_file() {
        return None;
    }
    if let Some(current) = current_exe {
        if current.is_file()
            && current
                .parent()
                .is_some_and(|parent| same_path_dir(parent, exe_dir))
        {
            return Some((src, current.to_path_buf(), true));
        }
    }
    let standard = exe_dir.join(INSTALLER_EXE_NAME);
    if standard.is_file() {
        return Some((src, standard, false));
    }
    None
}

/// 判断文件名是不是安装器 exe 的旧版残留：`<base>.old` 或 `<base>.old.<纯数字>`，
/// 基名为固定的 `GenshinFSRBridgeInstaller.exe` 及可选的当前运行 exe 名；大小写不敏感。
/// 必须整体匹配（例如 `.old.12.tmp`、`installer.old.log` 都不算），避免误删无关文件。
pub(crate) fn is_staged_old_name(name: &str, current_exe_name: Option<&str>) -> bool {
    let lower = name.trim().to_ascii_lowercase();
    let mut bases = vec![INSTALLER_EXE_NAME.to_ascii_lowercase()];
    if let Some(cur) = current_exe_name {
        let cur = cur.trim().to_ascii_lowercase();
        if !cur.is_empty() && !bases.iter().any(|b| b == &cur) {
            bases.push(cur);
        }
    }
    bases.iter().any(|base| {
        if lower == format!("{base}.old") {
            return true;
        }
        let prefix = format!("{base}.old.");
        match lower.strip_prefix(&prefix) {
            Some(suffix) => !suffix.is_empty() && suffix.chars().all(|c| c.is_ascii_digit()),
            None => false,
        }
    })
}

/// 候选重启路径本身是否落在旧版 `.old` 残留上（含当前运行 exe 改名后的残留）。
pub(crate) fn is_staged_old_path(path: &Path) -> bool {
    let Some(name) = path.file_name().and_then(|n| n.to_str()) else {
        return false;
    };
    let current_name = std::env::current_exe()
        .ok()
        .and_then(|p| p.file_name().map(|n| n.to_string_lossy().into_owned()));
    is_staged_old_name(name, current_name.as_deref())
}

/// 删除文件；遇到只读文件先清只读位再删，文件不存在视为成功。
fn remove_readonly_file(path: &Path) -> std::io::Result<()> {
    match fs::remove_file(path) {
        Ok(()) => Ok(()),
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(()),
        Err(e) => {
            if let Ok(meta) = fs::metadata(path) {
                let mut perms = meta.permissions();
                if perms.readonly() {
                    perms.set_readonly(false);
                    if fs::set_permissions(path, perms).is_ok() {
                        return fs::remove_file(path);
                    }
                }
            }
            Err(e)
        }
    }
}

/// 扫描目录一层的普通文件，删除匹配的旧版安装器残留（`<exe>.old` / `<exe>.old.<数字>`）。
/// 跳过目录与 `current_exe_name` 自身；删除失败按 `retries` 重试，仍失败静默跳过。
/// 返回实际清理掉的文件名列表。
fn cleanup_old_files_in_dir(
    dir: &Path,
    current_exe_name: Option<&str>,
    retries: u32,
    delay: Duration,
) -> Vec<String> {
    let mut cleaned = Vec::new();
    let entries = match fs::read_dir(dir) {
        Ok(entries) => entries,
        Err(_) => return cleaned,
    };
    let current_lower = current_exe_name
        .map(|s| s.trim().to_ascii_lowercase())
        .filter(|s| !s.is_empty());
    for entry in entries.flatten() {
        let name = entry.file_name().to_string_lossy().into_owned();
        if current_lower.as_deref() == Some(name.to_ascii_lowercase().as_str()) {
            continue;
        }
        let is_regular_file = entry.file_type().map(|t| t.is_file()).unwrap_or(false);
        if !is_regular_file || !is_staged_old_name(&name, current_exe_name) {
            continue;
        }
        let path = entry.path();
        for attempt in 0..=retries {
            if remove_readonly_file(&path).is_ok() {
                cleaned.push(name);
                break;
            }
            if attempt < retries && !delay.is_zero() {
                std::thread::sleep(delay);
            }
        }
    }
    cleaned
}

/// 启动时后台调用：清理安装器目录里上次更新遗留的 `.old` 旧版 exe。
pub fn cleanup_old_installer_files() {
    let dir = paths::exe_dir();
    if dir.as_os_str().is_empty() {
        return;
    }
    let current_name = std::env::current_exe()
        .ok()
        .and_then(|p| p.file_name().map(|n| n.to_string_lossy().into_owned()));
    let cleaned = cleanup_old_files_in_dir(
        &dir,
        current_name.as_deref(),
        3,
        Duration::from_millis(500),
    );
    for name in cleaned {
        crate::log::write(&format!("[update] 已清理旧版安装器残留: {name}"));
    }
}

/// 文件级回滚账本：记录覆盖前备份、新建文件与运行中 exe 的改名暂存；失败时按逆序恢复，
/// 同时保留 payload 中未被本次包覆盖的用户文件（DLSS/ReShade/Mods 等）。
struct RollbackJournal {
    backup_root: PathBuf,
    overwritten: Vec<(PathBuf, PathBuf)>,
    created: Vec<PathBuf>,
    renamed_live: Vec<(PathBuf, PathBuf)>,
    next_id: usize,
}

impl RollbackJournal {
    fn new(backup_root: PathBuf) -> Self {
        Self {
            backup_root,
            overwritten: Vec::new(),
            created: Vec::new(),
            renamed_live: Vec::new(),
            next_id: 0,
        }
    }

    fn copy_file_tracked(&mut self, src: &Path, dst: &Path) -> Result<(), String> {
        if let Some(parent) = dst.parent() {
            fs::create_dir_all(parent)
                .map_err(|e| format!("创建目录 {} 失败：{e}", parent.display()))?;
        }
        if dst.exists() && !dst.is_dir() {
            fs::create_dir_all(&self.backup_root)
                .map_err(|e| format!("创建回滚备份目录失败：{e}"))?;
            let bak = self.backup_root.join(format!("f_{}", self.next_id));
            self.next_id += 1;
            fs::copy(dst, &bak).map_err(|e| format!("备份 {} 失败：{e}", dst.display()))?;
            self.overwritten.push((dst.to_path_buf(), bak));
            // 覆盖只读目标前先清只读位，否则 fs::copy 在 Windows 上会拒绝覆盖
            if let Ok(meta) = fs::metadata(dst) {
                let mut perms = meta.permissions();
                if perms.readonly() {
                    perms.set_readonly(false);
                    fs::set_permissions(dst, perms)
                        .map_err(|e| format!("清除只读属性 {} 失败：{e}", dst.display()))?;
                }
            }
        } else if !dst.exists() {
            self.created.push(dst.to_path_buf());
        }
        fs::copy(src, dst).map_err(|e| format!("覆盖 {} 失败：{e}", dst.display()))?;
        Ok(())
    }

    /// 运行中 exe 的暂存路径：同目录优先 `<name>.old`（若已存在先清只读删除），
    /// 删不掉（被占用/目录占位）再顺延 `<name>.old.<纯数字序号>`，确保不覆盖有效 `.old`。
    fn staged_old_path_for(&mut self, live: &Path) -> PathBuf {
        let dir = live.parent().unwrap_or_else(|| Path::new("."));
        let name = live
            .file_name()
            .map(|n| n.to_string_lossy().into_owned())
            .unwrap_or_else(|| INSTALLER_EXE_NAME.to_string());
        let primary = dir.join(format!("{name}.old"));
        if !primary.exists() || remove_readonly_file(&primary).is_ok() {
            return primary;
        }
        let mut seq = 1usize;
        loop {
            let candidate = dir.join(format!("{name}.old.{seq}"));
            if !candidate.exists() || remove_readonly_file(&candidate).is_ok() {
                return candidate;
            }
            seq += 1;
        }
    }

    /// 替换正在被占用的文件（运行中的安装器 exe）：先改名到同目录 `.old` 并立刻入账，
    /// 再写入新文件；中途失败时由 `rollback()` 按账本找回 `.old`。
    fn replace_running_file_tracked(&mut self, src: &Path, live: &Path) -> Result<PathBuf, String> {
        if !live.exists() {
            self.copy_file_tracked(src, live)?;
            return Ok(live.to_path_buf());
        }
        if let Ok(meta) = fs::metadata(live) {
            let mut perms = meta.permissions();
            if perms.readonly() {
                perms.set_readonly(false);
                let _ = fs::set_permissions(live, perms);
            }
        }
        let staged_old = self.staged_old_path_for(live);
        fs::rename(live, &staged_old)
            .map_err(|e| format!("暂存运行中的 {} 失败：{e}", live.display()))?;
        // 必须在写新文件之前入账：后续任何一步失败，回滚都要能找回原文件
        self.renamed_live.push((live.to_path_buf(), staged_old));
        fs::copy(src, live).map_err(|e| format!("写入新版 {} 失败：{e}", live.display()))?;
        Ok(live.to_path_buf())
    }

    fn copy_tree_tracked(&mut self, src: &Path, dst: &Path) -> Result<usize, String> {
        if src.is_file() {
            self.copy_file_tracked(src, dst)?;
            return Ok(1);
        }
        fs::create_dir_all(dst).map_err(|e| format!("无法创建目录：{e}"))?;
        let mut count = 0;
        let entries = fs::read_dir(src).map_err(|e| format!("读取 {} 失败：{e}", src.display()))?;
        for entry in entries {
            let entry = entry.map_err(|e| format!("读取目录项 {} 失败：{e}", src.display()))?;
            count += self.copy_tree_tracked(&entry.path(), &dst.join(entry.file_name()))?;
        }
        Ok(count)
    }

    /// 仅复制目标不存在的文件（不覆盖新包已有文件），并记入回滚账本的 `created`。
    fn copy_tree_missing_tracked(&mut self, src: &Path, dst: &Path) -> Result<usize, String> {
        if src.is_file() {
            if dst.exists() {
                return Ok(0);
            }
            self.copy_file_tracked(src, dst)?;
            return Ok(1);
        }
        if !src.is_dir() {
            return Ok(0);
        }
        fs::create_dir_all(dst).map_err(|e| format!("无法创建目录：{e}"))?;
        let mut count = 0;
        let entries = fs::read_dir(src).map_err(|e| format!("读取 {} 失败：{e}", src.display()))?;
        for entry in entries {
            let entry = entry.map_err(|e| format!("读取目录项 {} 失败：{e}", src.display()))?;
            count += self.copy_tree_missing_tracked(&entry.path(), &dst.join(entry.file_name()))?;
        }
        Ok(count)
    }

    fn rollback(&self) -> Vec<String> {
        let mut issues = Vec::new();
        for path in self.created.iter().rev() {
            if let Err(e) = fs::remove_file(path) {
                if e.kind() != std::io::ErrorKind::NotFound {
                    let retry_ok = fs::metadata(path)
                        .ok()
                        .and_then(|meta| {
                            let mut perms = meta.permissions();
                            if perms.readonly() {
                                perms.set_readonly(false);
                                fs::set_permissions(path, perms).ok()?;
                                return Some(fs::remove_file(path).is_ok());
                            }
                            None
                        })
                        .unwrap_or(false);
                    if !retry_ok {
                        issues.push(format!("删除新建文件 {} 失败：{e}", path.display()));
                    }
                }
            }
        }
        for (live, backup) in self.overwritten.iter().rev() {
            if let Err(e) = fs::copy(backup, live) {
                issues.push(format!("恢复 {} 失败：{e}", live.display()));
            }
        }
        // 恢复被改名暂存的运行中 exe：先清只读删掉新写入的文件；
        // 删除失败时绝不 rename 覆盖，保住 `.old` 供用户手动恢复，并记录 issue。
        for (live, staged_old) in self.renamed_live.iter().rev() {
            match remove_readonly_file(live) {
                Ok(()) => {
                    if let Err(e) = fs::rename(staged_old, live) {
                        issues.push(format!(
                            "恢复 {} 失败（原文件保留在 {}）：{e}",
                            live.display(),
                            staged_old.display()
                        ));
                    }
                }
                Err(e) => issues.push(format!(
                    "删除新版文件 {} 失败，已保留原文件 {}：{e}",
                    live.display(),
                    staged_old.display()
                )),
            }
        }
        issues
    }
}

#[cfg(test)]
mod tests {
    use std::path::Path;
    use std::time::Duration;

    use super::{
        cleanup_old_files_in_dir, display_version, installer_behind_package, installer_version,
        is_staged_old_name, needs_update, newer, normalize_version, resolve_installer_exe_target,
        RollbackJournal, INSTALLER_EXE_NAME,
    };

    #[test]
    fn version_helpers_normalize_and_display_prefixes() {
        let cases = [
            ("v3.0.1", "3.0.1", "v3.0.1"),
            ("V3.0.1", "3.0.1", "v3.0.1"),
            ("vv3.0.1", "3.0.1", "v3.0.1"),
            (" 3.0.1 ", "3.0.1", "v3.0.1"),
            ("3.0.1-rc1", "3.0.1-rc1", "v3.0.1-rc1"),
            ("v3.0.1-rc1", "3.0.1-rc1", "v3.0.1-rc1"),
            ("v", "v", "v"),
            ("VV", "VV", "VV"),
            ("未知", "未知", "未知"),
            ("vNext", "vNext", "vNext"),
            ("", "", ""),
            ("   ", "", ""),
        ];
        for (raw, expected_norm, expected_disp) in cases {
            assert_eq!(normalize_version(raw), expected_norm, "normalize({raw:?})");
            assert_eq!(display_version(raw), expected_disp, "display({raw:?})");
        }
    }

    #[test]
    fn newer_remains_compatible_with_prefixed_and_placeholder_versions() {
        assert!(newer("v3.0.1", "3.0.0"));
        assert!(newer("V3.0.1", "v3.0.0"));
        assert!(newer("vv3.0.1", "未知"));
        assert!(!newer("v3.0.1", "3.0.1"));
        // 既有 numbers() 会把 rc1 提取为第 4 段数字 [3,0,1,1]，因此与规范化后的同版本相等（不做行为改动）
        assert!(!newer("v3.0.1-rc1", "3.0.1-rc1"));
        assert!(newer("v3.0.1-rc1", "3.0.1"));
        assert!(!newer("v", "3.0.0"));
        assert!(!newer("VV", "3.0.0"));
        assert!(!newer("vNext", "3.0.0"));
        assert!(!newer("未知", "3.0.0"));
        assert!(!newer("", "3.0.0"));
        assert!(!newer("   ", "3.0.0"));
    }

    fn temp_tree(name: &str) -> std::path::PathBuf {
        let dir = std::env::temp_dir()
            .join(format!("fsr_update_test_{name}_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        dir
    }

    fn cleanup_tree(dir: &Path) {
        fn clear_readonly(dir: &Path) {
            if let Ok(entries) = std::fs::read_dir(dir) {
                for entry in entries.flatten() {
                    let p = entry.path();
                    if let Ok(meta) = std::fs::metadata(&p) {
                        let mut perms = meta.permissions();
                        if perms.readonly() {
                            perms.set_readonly(false);
                            let _ = std::fs::set_permissions(&p, perms);
                        }
                    }
                    if p.is_dir() {
                        clear_readonly(&p);
                    }
                }
            }
        }
        clear_readonly(dir);
        let _ = std::fs::remove_dir_all(dir);
    }

    #[test]
    fn overlay_preserves_untouched_and_overwrites_existing() {
        let root = temp_tree("overlay_ok");
        let src = root.join("src");
        let dst = root.join("dst");
        std::fs::create_dir_all(src.join("sub")).unwrap();
        std::fs::create_dir_all(dst.join("sub")).unwrap();
        std::fs::write(src.join("sub/a.txt"), b"new-a").unwrap();
        std::fs::write(src.join("sub/b.txt"), b"new-b").unwrap();
        std::fs::write(dst.join("sub/a.txt"), b"old-a").unwrap();
        std::fs::write(dst.join("user.dds"), b"user-data").unwrap();

        let mut journal = RollbackJournal::new(root.join("bak"));
        let n = journal.copy_tree_tracked(&src, &dst).unwrap();
        assert_eq!(n, 2);
        assert_eq!(std::fs::read(dst.join("sub/a.txt")).unwrap(), b"new-a");
        assert_eq!(std::fs::read(dst.join("sub/b.txt")).unwrap(), b"new-b");
        assert_eq!(std::fs::read(dst.join("user.dds")).unwrap(), b"user-data");
        let _ = std::fs::remove_dir_all(&root);
    }

    #[test]
    fn overlay_failure_and_rollback_restores_original_state() {
        let root = temp_tree("overlay_rollback");
        let src = root.join("src");
        let dst = root.join("dst");
        std::fs::create_dir_all(src.join("sub")).unwrap();
        std::fs::create_dir_all(dst.join("sub")).unwrap();
        std::fs::write(src.join("sub/a.txt"), b"new-a").unwrap();
        std::fs::write(src.join("sub/b.txt"), b"new-b").unwrap();
        std::fs::write(src.join("sub/blocked.txt"), b"new-blocked").unwrap();
        std::fs::write(dst.join("sub/a.txt"), b"old-a").unwrap();
        // 在目标路径制造目录，迫使 fs::copy 在覆盖该文件时失败
        std::fs::create_dir_all(dst.join("sub/blocked.txt")).unwrap();

        let mut journal = RollbackJournal::new(root.join("bak"));
        journal
            .copy_file_tracked(&src.join("sub/a.txt"), &dst.join("sub/a.txt"))
            .unwrap();
        journal
            .copy_file_tracked(&src.join("sub/b.txt"), &dst.join("sub/b.txt"))
            .unwrap();
        let failed = journal.copy_file_tracked(
            &src.join("sub/blocked.txt"),
            &dst.join("sub/blocked.txt"),
        );
        assert!(failed.is_err());
        let issues = journal.rollback();
        assert!(issues.is_empty(), "unexpected rollback issues: {issues:?}");
        assert_eq!(std::fs::read(dst.join("sub/a.txt")).unwrap(), b"old-a");
        assert!(!dst.join("sub/b.txt").exists());
        let _ = std::fs::remove_dir_all(&root);
    }

    #[test]
    fn copy_tree_missing_tracked_preserves_existing_and_rolls_back() {
        let root = temp_tree("xefg_migrate");
        let old_xefg = root.join("Bridge_old").join("XeFG");
        let new_xefg = root.join("Bridge_new").join("XeFG");
        std::fs::create_dir_all(&old_xefg).unwrap();
        std::fs::create_dir_all(&new_xefg).unwrap();
        std::fs::write(old_xefg.join("dlssg_to_xefg_intel_is_better.dll"), b"old-xefg").unwrap();
        std::fs::write(old_xefg.join("libxess_fg.dll"), b"old-xess").unwrap();
        std::fs::write(new_xefg.join("libxess_fg.dll"), b"new-xess").unwrap();

        let mut journal = RollbackJournal::new(root.join("bak"));
        let copied = journal
            .copy_tree_missing_tracked(&old_xefg, &new_xefg)
            .unwrap();
        assert_eq!(copied, 1);
        assert_eq!(
            std::fs::read(new_xefg.join("dlssg_to_xefg_intel_is_better.dll")).unwrap(),
            b"old-xefg"
        );
        assert_eq!(
            std::fs::read(new_xefg.join("libxess_fg.dll")).unwrap(),
            b"new-xess"
        );

        let issues = journal.rollback();
        assert!(issues.is_empty(), "unexpected rollback issues: {issues:?}");
        assert!(!new_xefg.join("dlssg_to_xefg_intel_is_better.dll").exists());
        assert_eq!(
            std::fs::read(new_xefg.join("libxess_fg.dll")).unwrap(),
            b"new-xess"
        );
        let _ = std::fs::remove_dir_all(&root);
    }

    #[test]
    fn rollback_removes_readonly_created_file() {
        let root = temp_tree("xefg_readonly_rollback");
        let old_xefg = root.join("Bridge_old").join("XeFG");
        let new_xefg = root.join("Bridge_new").join("XeFG");
        std::fs::create_dir_all(&old_xefg).unwrap();
        let src_dll = old_xefg.join("dlssg_to_xefg_intel_is_better.dll");
        std::fs::write(&src_dll, b"readonly-xefg").unwrap();
        let mut perms = std::fs::metadata(&src_dll).unwrap().permissions();
        perms.set_readonly(true);
        std::fs::set_permissions(&src_dll, perms).unwrap();

        let mut journal = RollbackJournal::new(root.join("bak"));
        let copied = journal
            .copy_tree_missing_tracked(&old_xefg, &new_xefg)
            .unwrap();
        assert_eq!(copied, 1);
        let dst_dll = new_xefg.join("dlssg_to_xefg_intel_is_better.dll");
        assert!(dst_dll.is_file());

        let issues = journal.rollback();
        assert!(issues.is_empty(), "unexpected rollback issues: {issues:?}");
        assert!(!dst_dll.exists(), "只读新建文件回滚时必须被清理");

        // 清理测试源目录前恢复只读位
        if let Ok(meta) = std::fs::metadata(&src_dll) {
            let mut p = meta.permissions();
            p.set_readonly(false);
            let _ = std::fs::set_permissions(&src_dll, p);
        }
        let _ = std::fs::remove_dir_all(&root);
    }

    #[test]
    fn needs_update_and_installer_behind_package_matrix() {
        let exe = installer_version();
        assert!(!exe.is_empty());
        assert!(exe.chars().next().is_some_and(|c| c.is_ascii_digit()));

        // 包已更新、exe 仍旧 → 落后；相等或包更旧 → 不落后
        assert!(installer_behind_package("3.1.0", "3.0.1"));
        assert!(installer_behind_package("v3.1.0", "v3.0.1"));
        assert!(!installer_behind_package("3.1.0", "3.1.0"));
        assert!(!installer_behind_package("3.0.1", "3.1.0"));
        assert!(!installer_behind_package("未知", "3.0.1"));
        // exe 版本为空时按 0 段参与比较，包版本非零即视为落后（newer 的既有语义）
        assert!(installer_behind_package("3.1.0", ""));

        // 远端比包或 exe 任一新 → 需要更新
        assert!(needs_update("v3.1.0", "3.0.1", "3.0.1"));
        assert!(needs_update("v3.1.0", "3.1.0", "3.0.1"));
        assert!(needs_update("v3.1.0", "3.0.1", "3.1.0"));
        // 半更新态（pkg=3.1.0, exe=3.0.1, remote=v3.1.0）：旧门禁只比 pkg 会误判已是最新
        assert!(!newer("v3.1.0", "3.1.0"));
        assert!(needs_update("v3.1.0", "3.1.0", "3.0.1"));
        // 版本齐平 / 远端更旧 / 远端占位符 → 无需更新
        assert!(!needs_update("v3.1.0", "3.1.0", "3.1.0"));
        assert!(!needs_update("v3.0.1", "3.1.0", "3.1.0"));
        assert!(!needs_update("未知", "3.1.0", "3.1.0"));
    }

    #[test]
    fn resolve_installer_exe_target_covers_dev_standard_renamed_and_fallback() {
        let root = temp_tree("resolve_exe_target");
        let new_root = root.join("new_pkg");
        std::fs::create_dir_all(&new_root).unwrap();
        let new_exe = new_root.join(INSTALLER_EXE_NAME);
        std::fs::write(&new_exe, b"new-exe").unwrap();

        // 开发目录（无 Package-Version.txt）：直接 None，不碰工作区里的产物
        let dev_dir = root.join("dev");
        std::fs::create_dir_all(&dev_dir).unwrap();
        let dev_exe = dev_dir.join(INSTALLER_EXE_NAME);
        std::fs::write(&dev_exe, b"dev-exe").unwrap();
        assert!(resolve_installer_exe_target(&new_root, &dev_dir, Some(&dev_exe)).is_none());

        // 发布包目录 + 标准名运行：目标为 current_exe，is_running_self=true
        let pkg_dir = root.join("pkg");
        std::fs::create_dir_all(&pkg_dir).unwrap();
        std::fs::write(pkg_dir.join("Package-Version.txt"), b"3.0.1").unwrap();
        let standard = pkg_dir.join(INSTALLER_EXE_NAME);
        std::fs::write(&standard, b"old-exe").unwrap();
        let (src, dst, running_self) =
            resolve_installer_exe_target(&new_root, &pkg_dir, Some(&standard)).unwrap();
        assert_eq!(src, new_exe);
        assert_eq!(dst, standard);
        assert!(running_self);

        // 发布包目录 + 改名运行：目标仍是 current_exe（用户改名的那个），is_running_self=true
        let renamed = pkg_dir.join("MyRenamedInstaller.exe");
        std::fs::write(&renamed, b"old-renamed").unwrap();
        let (_, dst, running_self) =
            resolve_installer_exe_target(&new_root, &pkg_dir, Some(&renamed)).unwrap();
        assert_eq!(dst, renamed);
        assert!(running_self);

        // 目录路径含 `..`：规范化后仍判定为同目录
        std::fs::create_dir_all(pkg_dir.join("unused")).unwrap();
        let dotted_exe = pkg_dir.join("unused").join("..").join(INSTALLER_EXE_NAME);
        let (_, dst, running_self) =
            resolve_installer_exe_target(&new_root, &pkg_dir, Some(&dotted_exe)).unwrap();
        assert_eq!(dst, dotted_exe);
        assert!(running_self);

        // Windows 路径大小写不敏感：大小写不同的同目录也应命中 current_exe
        #[cfg(windows)]
        {
            let upper_exe = root.join("PKG").join("MyRenamedInstaller.exe");
            let (_, dst, running_self) =
                resolve_installer_exe_target(&new_root, &pkg_dir, Some(&upper_exe)).unwrap();
            assert_eq!(dst, upper_exe);
            assert!(running_self);
        }

        // current_exe 不在 exe_dir 同目录 / 缺失 / 文件不存在：回退包目录标准名，false
        let elsewhere_dir = root.join("other");
        std::fs::create_dir_all(&elsewhere_dir).unwrap();
        let elsewhere = elsewhere_dir.join(INSTALLER_EXE_NAME);
        std::fs::write(&elsewhere, b"other").unwrap();
        let (_, dst, running_self) =
            resolve_installer_exe_target(&new_root, &pkg_dir, Some(&elsewhere)).unwrap();
        assert_eq!(dst, standard);
        assert!(!running_self);
        let (_, dst, running_self) =
            resolve_installer_exe_target(&new_root, &pkg_dir, Some(&pkg_dir.join("missing.exe")))
                .unwrap();
        assert_eq!(dst, standard);
        assert!(!running_self);
        let (_, dst, running_self) = resolve_installer_exe_target(&new_root, &pkg_dir, None).unwrap();
        assert_eq!(dst, standard);
        assert!(!running_self);

        // exe_dir 为空：直接 None
        assert!(resolve_installer_exe_target(&new_root, Path::new(""), Some(&standard)).is_none());

        // 新包缺 exe：None
        let empty_root = root.join("new_pkg_missing");
        std::fs::create_dir_all(&empty_root).unwrap();
        std::fs::write(empty_root.join("Package-Version.txt"), b"3.1.0").unwrap();
        assert!(resolve_installer_exe_target(&empty_root, &pkg_dir, Some(&standard)).is_none());

        // 包目录但没有标准名、current_exe 也不在同目录：None
        let bare_dir = root.join("bare");
        std::fs::create_dir_all(&bare_dir).unwrap();
        std::fs::write(bare_dir.join("Package-Version.txt"), b"3.0.1").unwrap();
        assert!(resolve_installer_exe_target(&new_root, &bare_dir, None).is_none());

        cleanup_tree(&root);
    }

    #[test]
    fn replace_running_file_tracked_success_conflict_and_rollback() {
        let root = temp_tree("replace_running");
        let pkg_dir = root.join("pkg");
        std::fs::create_dir_all(&pkg_dir).unwrap();
        let src = root.join("new.exe");
        std::fs::write(&src, b"new-exe").unwrap();
        let live = pkg_dir.join(INSTALLER_EXE_NAME);
        std::fs::write(&live, b"old-exe").unwrap();
        let old_path = pkg_dir.join(format!("{INSTALLER_EXE_NAME}.old"));

        // 1) 正常替换：live 为新内容，同目录生成 .old 为旧内容
        let mut journal = RollbackJournal::new(root.join("bak1"));
        let returned = journal.replace_running_file_tracked(&src, &live).unwrap();
        assert_eq!(returned, live);
        assert_eq!(std::fs::read(&live).unwrap(), b"new-exe");
        assert_eq!(std::fs::read(&old_path).unwrap(), b"old-exe");

        // 回滚：live 恢复旧内容，.old 改名回 live 不残留
        let issues = journal.rollback();
        assert!(issues.is_empty(), "unexpected rollback issues: {issues:?}");
        assert_eq!(std::fs::read(&live).unwrap(), b"old-exe");
        assert!(!old_path.exists(), ".old 应在回滚后消除");

        // 2) 已有只读 .old：先清只读删掉并复用同名
        std::fs::write(&old_path, b"stale-old").unwrap();
        let mut perms = std::fs::metadata(&old_path).unwrap().permissions();
        perms.set_readonly(true);
        std::fs::set_permissions(&old_path, perms).unwrap();
        let mut journal = RollbackJournal::new(root.join("bak2"));
        journal.replace_running_file_tracked(&src, &live).unwrap();
        assert_eq!(std::fs::read(&live).unwrap(), b"new-exe");
        assert_eq!(std::fs::read(&old_path).unwrap(), b"old-exe");
        let issues = journal.rollback();
        assert!(issues.is_empty(), "unexpected rollback issues: {issues:?}");
        assert_eq!(std::fs::read(&live).unwrap(), b"old-exe");
        assert!(!old_path.exists());

        // 3) .old 已存在且删不掉（用非空目录占位模拟被占用）：顺延到 .old.1
        std::fs::create_dir_all(old_path.join("keep")).unwrap();
        std::fs::write(old_path.join("keep/marker.txt"), b"occupied").unwrap();
        let alt_old = pkg_dir.join(format!("{INSTALLER_EXE_NAME}.old.1"));
        let mut journal = RollbackJournal::new(root.join("bak3"));
        journal.replace_running_file_tracked(&src, &live).unwrap();
        assert_eq!(std::fs::read(&live).unwrap(), b"new-exe");
        assert_eq!(std::fs::read(&alt_old).unwrap(), b"old-exe");
        let issues = journal.rollback();
        assert!(issues.is_empty(), "unexpected rollback issues: {issues:?}");
        assert_eq!(std::fs::read(&live).unwrap(), b"old-exe");
        assert!(!alt_old.exists());
        assert!(old_path.join("keep/marker.txt").is_file(), "被占用目录不应被清理");
        std::fs::remove_dir_all(&old_path).unwrap();

        // 4) 删除新 live 失败（用非空目录占位模拟）：记录 issue 且不覆盖 .old，原文件保留
        let live_blocked = pkg_dir.join("blocked_live.exe");
        let staged_old = pkg_dir.join("blocked_live.exe.old");
        std::fs::write(&staged_old, b"precious-old").unwrap();
        std::fs::create_dir_all(live_blocked.join("sub")).unwrap();
        std::fs::write(live_blocked.join("sub/keep.txt"), b"x").unwrap();
        let mut journal = RollbackJournal::new(root.join("bak4"));
        journal.renamed_live.push((live_blocked.clone(), staged_old.clone()));
        let issues = journal.rollback();
        assert_eq!(issues.len(), 1, "expected one issue, got {issues:?}");
        assert_eq!(std::fs::read(&staged_old).unwrap(), b"precious-old", ".old 必须保留");
        assert!(live_blocked.is_dir(), "删除失败时不得用 rename 覆盖目标");
        std::fs::remove_dir_all(&live_blocked).unwrap();
        std::fs::remove_file(&staged_old).unwrap();

        // 5) 只读的新 live 在回滚时也能清只读删除并恢复旧文件
        std::fs::write(&live, b"old-exe-5").unwrap();
        let mut journal = RollbackJournal::new(root.join("bak5"));
        journal.replace_running_file_tracked(&src, &live).unwrap();
        let mut perms = std::fs::metadata(&live).unwrap().permissions();
        perms.set_readonly(true);
        std::fs::set_permissions(&live, perms).unwrap();
        let issues = journal.rollback();
        assert!(issues.is_empty(), "unexpected rollback issues: {issues:?}");
        assert_eq!(std::fs::read(&live).unwrap(), b"old-exe-5");
        assert!(!old_path.exists());

        // 6) live 不存在时走 copy_file_tracked，回滚会删掉新建文件
        let fresh_live = pkg_dir.join("fresh.exe");
        let mut journal = RollbackJournal::new(root.join("bak6"));
        let returned = journal.replace_running_file_tracked(&src, &fresh_live).unwrap();
        assert_eq!(returned, fresh_live);
        assert_eq!(std::fs::read(&fresh_live).unwrap(), b"new-exe");
        let issues = journal.rollback();
        assert!(issues.is_empty(), "unexpected rollback issues: {issues:?}");
        assert!(!fresh_live.exists());

        // 7) 改名后写入新文件失败：账本已入账，rollback 可恢复原 live
        let missing_src = root.join("does_not_exist.exe");
        let mut journal = RollbackJournal::new(root.join("bak7"));
        let err = journal.replace_running_file_tracked(&missing_src, &live);
        assert!(err.is_err());
        assert!(!live.exists());
        assert!(old_path.is_file());
        let issues = journal.rollback();
        assert!(issues.is_empty(), "unexpected rollback issues: {issues:?}");
        assert_eq!(std::fs::read(&live).unwrap(), b"old-exe-5");
        assert!(!old_path.exists());

        cleanup_tree(&root);
    }

    #[test]
    fn copy_file_tracked_overwrites_readonly_target() {
        let root = temp_tree("copy_readonly");
        let src = root.join("src.txt");
        std::fs::write(&src, b"new-content").unwrap();
        let dst = root.join("dst.txt");
        std::fs::write(&dst, b"old-content").unwrap();
        let mut perms = std::fs::metadata(&dst).unwrap().permissions();
        perms.set_readonly(true);
        std::fs::set_permissions(&dst, perms).unwrap();

        let mut journal = RollbackJournal::new(root.join("bak"));
        journal.copy_file_tracked(&src, &dst).unwrap();
        assert_eq!(std::fs::read(&dst).unwrap(), b"new-content");

        let issues = journal.rollback();
        assert!(issues.is_empty(), "unexpected rollback issues: {issues:?}");
        assert_eq!(std::fs::read(&dst).unwrap(), b"old-content");

        cleanup_tree(&root);
    }

    #[test]
    fn is_staged_old_name_and_cleanup_old_files_behavior() {
        // 精确匹配 <base>.old 或 <base>.old.<纯数字>，大小写不敏感
        assert!(is_staged_old_name("GenshinFSRBridgeInstaller.exe.old", None));
        assert!(is_staged_old_name("genshinfsrbridgeinstaller.exe.old", None));
        assert!(is_staged_old_name("GenshinFSRBridgeInstaller.exe.old.12", None));
        assert!(is_staged_old_name("MyInstaller.exe.old", Some("MyInstaller.exe")));
        assert!(is_staged_old_name("myinstaller.exe.old.3", Some("MYINSTALLER.EXE")));
        // 拒绝嵌套后缀、日志文件、非匹配基名
        assert!(!is_staged_old_name("GenshinFSRBridgeInstaller.exe.old.12.tmp", None));
        assert!(!is_staged_old_name("GenshinFSRBridgeInstaller.exe.old.tmp", None));
        assert!(!is_staged_old_name("installer.old.log", None));
        assert!(!is_staged_old_name("GenshinFSRBridgeInstaller.exe.oldx", None));
        assert!(!is_staged_old_name("Other.exe.old", None));
        assert!(!is_staged_old_name("GenshinFSRBridgeInstaller.exe", None));
        assert!(!is_staged_old_name("GenshinFSRBridgeInstaller.exe.old.", None));
        // 空 current_exe_name 不应引入空基名
        assert!(!is_staged_old_name(".old", Some("")));
        assert!(!is_staged_old_name(".old", Some("   ")));

        let dir = temp_tree("cleanup_old");
        let live = dir.join(INSTALLER_EXE_NAME);
        std::fs::write(&live, b"live").unwrap();
        let old1 = dir.join(format!("{INSTALLER_EXE_NAME}.old"));
        let old2 = dir.join(format!("{INSTALLER_EXE_NAME}.old.12"));
        let renamed_old = dir.join("MyInstaller.exe.old.2");
        let keep_tmp = dir.join(format!("{INSTALLER_EXE_NAME}.old.12.tmp"));
        let keep_log = dir.join("installer.old.log");
        let keep_other = dir.join("Other.exe.old");
        let keep_dir = dir.join(format!("{INSTALLER_EXE_NAME}.old.99"));
        for p in [&old1, &old2, &renamed_old, &keep_tmp, &keep_log, &keep_other] {
            std::fs::write(p, b"x").unwrap();
        }
        std::fs::create_dir_all(&keep_dir).unwrap();
        std::fs::write(keep_dir.join("inner.txt"), b"keep").unwrap();
        // 只读残留也要被清掉
        let mut perms = std::fs::metadata(&old1).unwrap().permissions();
        perms.set_readonly(true);
        std::fs::set_permissions(&old1, perms).unwrap();

        let cleaned = cleanup_old_files_in_dir(
            &dir,
            Some("myinstaller.exe"),
            1,
            Duration::from_millis(0),
        );
        let mut sorted = cleaned.clone();
        sorted.sort();
        let mut expected = vec![
            format!("{INSTALLER_EXE_NAME}.old"),
            format!("{INSTALLER_EXE_NAME}.old.12"),
            "MyInstaller.exe.old.2".to_string(),
        ];
        expected.sort();
        assert_eq!(sorted, expected);
        assert!(!old1.exists() && !old2.exists() && !renamed_old.exists());
        assert!(live.is_file(), "正在运行的 exe 必须保留");
        assert!(keep_tmp.is_file());
        assert!(keep_log.is_file());
        assert!(keep_other.is_file());
        assert!(keep_dir.join("inner.txt").is_file(), "目录不应被清理");

        // 再次运行已无匹配残留可清
        let again = cleanup_old_files_in_dir(&dir, None, 0, Duration::from_millis(0));
        assert!(again.is_empty(), "unexpected second cleanup: {again:?}");
        cleanup_tree(&dir);

        // 当前运行 exe 即使名字命中残留规则也不删除
        let dir2 = temp_tree("cleanup_live");
        let odd_live = dir2.join(format!("{INSTALLER_EXE_NAME}.old"));
        std::fs::write(&odd_live, b"still-running").unwrap();
        let cleaned2 = cleanup_old_files_in_dir(
            &dir2,
            Some(&format!("{INSTALLER_EXE_NAME}.old")),
            0,
            Duration::from_millis(0),
        );
        assert!(cleaned2.is_empty(), "当前运行 exe 不应被删: {cleaned2:?}");
        assert!(odd_live.is_file());
        cleanup_tree(&dir2);
    }
}

struct TempDir(PathBuf);

impl Drop for TempDir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}
