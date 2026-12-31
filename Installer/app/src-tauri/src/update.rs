//! 插件包自更新。
//!
//! 流程：查 GitHub Releases 的最新 tag → 比版本 → 下载整包（7z/zip，走系统代理与加速线路
//! 测速）→ 解到临时目录 → 把整包里的 `payload\` 覆盖到本地 payload → 根目录文件
//! （`Package-Version.txt` / `upstream-versions.json` / `README.md` / `Feedback.txt` / `license\`）
//! 一并更新，**安装器 exe 自己不覆盖**（正在运行，覆盖会失败）→ 覆盖前备份的「实际在用」ini
//! 回填回去 → 重新写一遍注入链。
//!
//! 版本化组件（Bridge / OptiScaler）覆盖后目录名会变，这里顺手把当前启用版本切到最新的那个，
//! 否则用户更新完跑的还是旧目录里的 DLL。

use std::fs;
use std::path::{Path, PathBuf};
use std::sync::atomic::AtomicBool;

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

/// 查 GitHub 上的最新版本，与本地比。返回给界面的结构。
pub fn check() -> Value {
    let local = local_version();
    match fetch::latest_release() {
        Ok(rel) => {
            let norm = normalize_version(&rel.tag);
            let remote = if norm.is_empty() {
                rel.tag.trim().to_string()
            } else {
                norm
            };
            json!({
                "ok": true,
                "local": local,
                "remote": remote,
                "newer": newer(&rel.tag, &local),
                "asset": rel.name,
            })
        }
        Err(error) => json!({ "ok": false, "local": local, "error": error }),
    }
}

/// 覆盖型更新。成功返回 `{version, files, inis, bridgeDir, optiDir}`。
pub fn apply(s: &mut Settings, report: Report) -> Result<Value, String> {
    let local = local_version();
    report("正在查询最新版本…");
    let rel = fetch::latest_release()?;
    if !newer(&rel.tag, &local) {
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
    let overlay_result: Result<usize, String> = (|| {
        let mut count = rollback.copy_tree_tracked(&new_payload, &paths::payload_dir())?;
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
    crate::log::write(&format!(
        "插件包已更新: {} → {}（覆盖 {} 个文件，回填 {} 个 ini）",
        local,
        resolved_version,
        files,
        restored.len()
    ));
    Ok(json!({
        "version": resolved_version,
        "files": files,
        "inis": restored,
        "switched": switched,
    }))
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

/// 文件级回滚账本：记录覆盖前备份与新建文件；失败时按逆序恢复，
/// 同时保留 payload 中未被本次包覆盖的用户文件（DLSS/ReShade/Mods 等）。
struct RollbackJournal {
    backup_root: PathBuf,
    overwritten: Vec<(PathBuf, PathBuf)>,
    created: Vec<PathBuf>,
    next_id: usize,
}

impl RollbackJournal {
    fn new(backup_root: PathBuf) -> Self {
        Self {
            backup_root,
            overwritten: Vec::new(),
            created: Vec::new(),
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
        } else if !dst.exists() {
            self.created.push(dst.to_path_buf());
        }
        fs::copy(src, dst).map_err(|e| format!("覆盖 {} 失败：{e}", dst.display()))?;
        Ok(())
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
        issues
    }
}

#[cfg(test)]
mod tests {
    use super::{display_version, newer, normalize_version, RollbackJournal};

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
}

struct TempDir(PathBuf);

impl Drop for TempDir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}
