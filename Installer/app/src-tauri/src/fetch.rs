//! 组件缺失时联网补齐：ReShade 走官网安装器，其余从本项目的 GitHub Releases 取整包。
//!
//! - 跟随系统代理：读 HKCU 的 Internet Settings（ProxyEnable / ProxyServer / ProxyOverride），
//!   与浏览器、.NET 用的是同一套设置（本机 WinHTTP 是直连，但 IE 代理是开着的，
//!   所以不能走 WinHTTP 的「自动代理」）。
//! - GitHub 走旧脚本那套加速前缀，下载前先测速挑最快的一条。

use std::io::{Cursor, Read, Write};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};

use serde::{Deserialize, Serialize};
use serde_json::Value;
use winreg::enums::HKEY_CURRENT_USER;
use winreg::RegKey;

use crate::settings::Settings;
use crate::{paths, pkg};

use std::fs;

const RELEASE_API: &str =
    "https://api.github.com/repos/AizawaHikaru233/genshin_fsr_brigde/releases/latest";
const FPSUN_RELEASE_API: &str =
    "https://api.github.com/repos/AizawaHikaru233/genshin-fps-unlock/releases/latest";
const OPTI_STABLE_API: &str =
    "https://api.github.com/repos/optiscaler/OptiScaler/releases/latest";
const OPTI_NIGHTLY_API: &str =
    "https://api.github.com/repos/optiscaler/OptiScaler-nightly/releases?per_page=5";
const DEFAULT_STREAMLINE_TAG: &str = "v2.14.16";
const DEFAULT_STREAMLINE_ASSET: &str = "streamline-sdk-v2.14.16.zip";
const DEFAULT_STREAMLINE_SHA256: &str =
    "32041E51DB0CAB709A271B72A352281B690C2ABBD669A827809401A5DD23956B";

/// Streamline 帧生成核心运行时（含 nvngx_dlssg.dll，6 个 DLL 均需 NVIDIA Authenticode 验签）。
pub const STREAMLINE_FG_DLLS: &[&str] = &[
    "sl.interposer.dll",
    "sl.common.dll",
    "sl.dlss_g.dll",
    "sl.reflex.dll",
    "sl.pcl.dll",
    "nvngx_dlssg.dll",
];
/// OptiScaler 的 streamline 子目录只需 5 个 sl.*.dll（nvngx_dlssg.dll 放 OptiScaler 组件根目录）。
const OPTI_STREAMLINE_DLLS: &[&str] = &[
    "sl.interposer.dll",
    "sl.common.dll",
    "sl.dlss_g.dll",
    "sl.reflex.dll",
    "sl.pcl.dll",
];
/// XeFG 帧生成转换层 DLL（未签名社区组件，仅走清单双 SHA-256 校验）。
pub const XEFG_DLL_NAME: &str = "dlssg_to_xefg_intel_is_better.dll";
/// Intel XeSS-FG 运行时 DLL（优先从本地 OptiScaler 目录零流量复用）。
pub const XESS_FG_DLL_NAME: &str = "libxess_fg.dll";

struct TempDirGuard(PathBuf);

impl Drop for TempDirGuard {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

/// OptiScaler 解压裁切排除名单（2026-12-26：放行全部 DX12 帧生成组件，
/// 仅排除 Windows DX11/DX12 不需要的 Vulkan 运行时大文件、nvngx_dlssd.dll 与安装脚本）。
const OPTI_EXCLUDE_FILES: &[&str] = &[
    "amd_fidelityfx_vk.dll",
    "amd_fidelityfx_upscaler_vk.dll",
    "amd_fidelityfx_framegeneration_vk.dll",
    "nvngx_dlssd.dll",
    "setup_linux.sh",
    "setup_windows.bat",
    "!! readme_extract all files to game folder !!.txt",
];
/// 与旧脚本 Configure.ps1 相同的候选线路：直连 + 三个 GitHub 加速前缀。
const MIRRORS: &[&str] = &["", "https://ghfast.top/", "https://gh-proxy.com/", "https://ghproxy.net/"];
const UA: &str = "GenshinFSRBridgeInstaller";

pub type Report<'a> = &'a dyn Fn(&str);

/// 统一的字节数显示（下载进度、日志都用它）。
pub fn human(size: u64) -> String {
    if size >= 1024 * 1024 {
        format!("{:.1} MB", size as f64 / 1048576.0)
    } else if size >= 1024 {
        format!("{} KB", size / 1024)
    } else {
        format!("{size} B")
    }
}

/* ── 系统代理 ── */

#[derive(Default, Clone)]
pub struct Proxy {
    /// 形如 `192.168.31.6:7890`；None 表示系统未启用固定代理。
    pub server: Option<String>,
    pub bypass: Vec<String>,
}

fn reg_string(key: &RegKey, name: &str) -> String {
    key.get_value::<String, _>(name).unwrap_or_default()
}

/// 读当前用户的 WinINet 代理设置（和浏览器同一份）。
pub fn system_proxy() -> Proxy {
    let Ok(key) = RegKey::predef(HKEY_CURRENT_USER)
        .open_subkey("Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings")
    else {
        return Proxy::default();
    };
    let enabled: u32 = key.get_value("ProxyEnable").unwrap_or(0);
    if enabled == 0 {
        return Proxy::default();
    }
    let raw = reg_string(&key, "ProxyServer");
    let raw = raw.trim();
    if raw.is_empty() {
        return Proxy::default();
    }
    // 可能是 "host:port"，也可能是 "http=host:port;https=host:port"
    let picked = if raw.contains('=') {
        let mut chosen: Option<String> = None;
        for part in raw.split(';') {
            let Some((scheme, value)) = part.split_once('=') else {
                continue;
            };
            if scheme.trim().eq_ignore_ascii_case("https") || chosen.is_none() {
                chosen = Some(value.trim().to_string());
                if scheme.trim().eq_ignore_ascii_case("https") {
                    break;
                }
            }
        }
        chosen
    } else {
        Some(raw.to_string())
    };
    let bypass = reg_string(&key, "ProxyOverride")
        .split(';')
        .map(str::trim)
        .filter(|item| !item.is_empty() && *item != "<local>")
        .map(|item| item.to_string())
        .collect();
    Proxy {
        server: picked.filter(|value| !value.is_empty()),
        bypass,
    }
}

fn host_of(url: &str) -> String {
    url.split("://")
        .nth(1)
        .unwrap_or(url)
        .split(['/', '?'])
        .next()
        .unwrap_or("")
        .split('@')
        .last()
        .unwrap_or("")
        .split(':')
        .next()
        .unwrap_or("")
        .to_lowercase()
}

fn pattern_matches(pattern: &str, host: &str) -> bool {
    let pattern = pattern.trim().to_lowercase();
    if pattern.is_empty() {
        return false;
    }
    if pattern == "<local>" {
        return !host.contains('.');
    }
    if let Some(suffix) = pattern.strip_prefix('*') {
        return host.ends_with(suffix);
    }
    if let Some(prefix) = pattern.strip_suffix('*') {
        return host.starts_with(prefix);
    }
    pattern == host
}

fn proxy_for(url: &str) -> Option<String> {
    let proxy = system_proxy();
    let server = proxy.server?;
    let host = host_of(url);
    if proxy.bypass.iter().any(|item| pattern_matches(item, &host)) {
        return None;
    }
    Some(if server.contains("://") {
        server
    } else {
        format!("http://{server}")
    })
}

/* ── ureq ── */

fn agent_with(url: &str, connect: u64, read: u64) -> Result<ureq::Agent, String> {
    let connector = ureq::native_tls::TlsConnector::new().map_err(|e| format!("初始化 TLS 失败：{e}"))?;
    let mut builder = ureq::AgentBuilder::new()
        .tls_connector(Arc::new(connector))
        .user_agent(UA)
        .timeout_connect(Duration::from_secs(connect))
        .timeout_read(Duration::from_secs(read))
        .timeout_write(Duration::from_secs(30))
        .timeout(Duration::from_secs(1800));
    if let Some(server) = proxy_for(url) {
        let proxy = ureq::Proxy::new(&server).map_err(|e| format!("代理地址无效（{server}）：{e}"))?;
        builder = builder.proxy(proxy);
    }
    Ok(builder.build())
}

fn agent(url: &str) -> Result<ureq::Agent, String> {
    agent_with(url, 20, 60)
}

/// 下载到 dest，按已写字节数回报进度。
fn http_download(url: &str, dest: &Path, label: &str, report: Report) -> Result<u64, String> {
    http_download_with(url, dest, label, report, 20, 60, None)
}

/// slow_guard：(至少要有多少字节, 多少时间内) —— 期限内没到这个量就判这条线路太慢。
fn http_download_with(
    url: &str,
    dest: &Path,
    label: &str,
    report: Report,
    connect: u64,
    read: u64,
    slow_guard: Option<(u64, Duration)>,
) -> Result<u64, String> {
    let started = Instant::now();
    let resp = agent_with(url, connect, read)?
        .get(url)
        .call()
        .map_err(|e| format!("请求失败：{e}"))?;
    let total: Option<u64> = resp
        .header("Content-Length")
        .and_then(|value| value.parse().ok());
    let mut reader = resp.into_reader();
    let mut file = fs::File::create(dest).map_err(|e| format!("无法写入临时文件：{e}"))?;
    let mut buffer = vec![0u8; 256 * 1024];
    let mut done = 0u64;
    let mut next_report = Instant::now();
    loop {
        let read_bytes = match reader.read(&mut buffer) {
            Ok(n) => n,
            Err(e) => return Err(format!("下载中断（{}）：{e}", human(done))),
        };
        if read_bytes == 0 {
            break;
        }
        file.write_all(&buffer[..read_bytes])
            .map_err(|e| format!("写入临时文件失败：{e}"))?;
        done += read_bytes as u64;
        if let Some((min_bytes, limit)) = slow_guard {
            if done < min_bytes && started.elapsed() > limit {
                return Err(format!(
                    "线路太慢（{} 秒只拿到 {}）",
                    limit.as_secs(),
                    human(done)
                ));
            }
        }
        if Instant::now() >= next_report {
            next_report = Instant::now() + Duration::from_millis(400);
            match total {
                Some(total) if total > 0 => report(&format!(
                    "正在下载{label}… {} / {}",
                    human(done),
                    human(total)
                )),
                _ => report(&format!("正在下载{label}… {}", human(done))),
            }
        }
    }
    Ok(done)
}

fn http_text(url: &str) -> Result<String, String> {
    let resp = agent(url)?
        .get(url)
        .call()
        .map_err(|e| format!("请求失败：{e}"))?;
    resp.into_string().map_err(|e| format!("读取响应失败：{e}"))
}

/// 拉一小段量带宽，返回字节/秒。探测用短超时，避免某条线路挂住拖慢选择。
fn probe_speed(url: &str) -> u64 {
    let Ok(agent) = agent_with(url, 4, 3) else { return 0 };
    let started = Instant::now();
    let Ok(resp) = agent
        .get(url)
        .set("Range", "bytes=0-524287")
        .call()
    else {
        return 0;
    };
    let mut reader = resp.into_reader();
    let mut buffer = vec![0u8; 64 * 1024];
    let mut done = 0u64;
    while started.elapsed() < Duration::from_secs(3) && done < 512 * 1024 {
        match reader.read(&mut buffer) {
            Ok(0) => break,
            Ok(n) => done += n as u64,
            Err(_) => break,
        }
    }
    let seconds = started.elapsed().as_secs_f64().max(0.05);
    (done as f64 / seconds) as u64
}

/// 四条线路并行测速（串行要十几秒，太像卡住了），按速度从快到慢排。
fn rank_mirrors(url: &str) -> Vec<(u64, &'static str)> {
    let mut results: Vec<(u64, &'static str)> = Vec::new();
    std::thread::scope(|scope| {
        let handles: Vec<_> = MIRRORS
            .iter()
            .map(|prefix| {
                let full = format!("{prefix}{url}");
                let prefix = *prefix;
                scope.spawn(move || (probe_speed(&full), prefix))
            })
            .collect();
        for handle in handles {
            results.push(handle.join().unwrap_or((0, "")));
        }
    });
    results.sort_by(|a, b| b.0.cmp(&a.0));
    results
}

/* ── 线路选择 ── */

fn download_direct(url: &str, dest: &Path, label: &str, report: Report) -> Result<u64, String> {
    http_download(url, dest, label, report)
}

/// 先测速挑最快的线路，失败就顺着速度往下换。
pub fn download_mirrored(url: &str, dest: &Path, label: &str, report: Report) -> Result<u64, String> {
    report("正在测速选择下载线路…");
    let ranked = rank_mirrors(url);
    match ranked.first() {
        Some((speed, prefix)) if *speed > 0 => {
            let name = if prefix.is_empty() { "直连" } else { prefix.trim_end_matches('/') };
            report(&format!("走 {name}（{}/s）", human(*speed)));
        }
        _ => report("线路都没测通，先直接试一次…"),
    }
    let mut last = String::from("没有可用线路");
    for (_, prefix) in ranked {
        let full = format!("{prefix}{url}");
        let guard = Some((2 * 1024 * 1024, Duration::from_secs(30)));
        match http_download_with(&full, dest, label, report, 15, 20, guard) {
            Ok(size) if size > 0 => return Ok(size),
            Ok(_) => last = format!("{full}: 服务器返回空文件"),
            Err(err) => last = format!("{full}: {err}"),
        }
    }
    Err(format!("下载失败（{last}）"))
}

/* ── GitHub release ── */

fn rank(name: &str) -> u8 {
    let lower = name.to_lowercase();
    if lower.ends_with(".7z") {
        2
    } else if lower.ends_with(".zip") {
        1
    } else {
        0
    }
}

/// 最新 release 的版本号与整包附件。
pub struct Release {
    pub tag: String,
    pub name: String,
    pub url: String,
    /// GitHub API 给该附件的 sha256 摘要（缺失时调用方必须拒绝安装）。
    pub sha256: Option<String>,
}

/// 查 GitHub 最新 release：版本号 + 优先 7z 的整包地址。走系统代理与加速线路。
pub fn latest_release() -> Result<Release, String> {
    latest_release_matching(RELEASE_API, &rank)
}

/// 查任意仓库的最新 release，用 `score` 给附件打分（0 = 不要）。
fn latest_release_matching(api: &str, score: &dyn Fn(&str) -> u8) -> Result<Release, String> {
    let mut last = String::from("没有可用的线路");
    let mut body = String::new();
    for prefix in MIRRORS {
        match http_text(&format!("{prefix}{api}")) {
            Ok(text) if !text.trim().is_empty() => {
                body = text;
                break;
            }
            Ok(_) => last = format!("{prefix}{api}: 返回空内容"),
            Err(err) => last = format!("{prefix}{api}: {err}"),
        }
    }
    if body.is_empty() {
        return Err(format!("查询 GitHub Releases 失败（{last}）"));
    }
    if !body.trim_start().starts_with('{') {
        return Err("GitHub Releases 返回的不是 JSON（可能被限流）".to_string());
    }
    let json: Value = serde_json::from_str(&body).map_err(|e| format!("解析 Releases 响应失败：{e}"))?;
    let tag = json["tag_name"]
        .as_str()
        .or_else(|| json["name"].as_str())
        .unwrap_or_default()
        .to_string();
    let assets = json["assets"]
        .as_array()
        .ok_or_else(|| "最新 release 里没有附件".to_string())?;
    let mut best: Option<(u8, String, String, Option<String>)> = None;
    for asset in assets {
        let (Some(name), Some(url)) = (
            asset["name"].as_str(),
            asset["browser_download_url"].as_str(),
        ) else {
            continue;
        };
        let asset_score = score(name);
        if asset_score == 0 {
            continue;
        }
        let digest = asset["digest"]
            .as_str()
            .map(|v| v.trim().trim_start_matches("sha256:").to_uppercase())
            .filter(|v| v.len() == 64);
        if best.as_ref().map(|b| asset_score > b.0).unwrap_or(true) {
            best = Some((asset_score, name.to_string(), url.to_string(), digest));
        }
    }
    match best {
        Some((_, name, url, sha256)) => Ok(Release { tag, name, url, sha256 }),
        None => Err("最新 release 里没有可用的附件".to_string()),
    }
}

/// 从 GitHub 最新 release 里挑一个整包（优先 7z，其次 zip）。
fn release_asset() -> Result<Release, String> {
    latest_release()
}

/// 校验从本项目 GitHub release 下载的整包：只认 API 给的 sha256 摘要（缺就失败关闭）。
fn verify_release_archive(rel: &Release, archive: &Path) -> Result<(), String> {
    let expected = rel.sha256.as_ref().ok_or_else(|| {
        "GitHub 没有给该附件提供 SHA-256 摘要，已拒绝安装未校验的压缩包".to_string()
    })?;
    crate::verify::check_sha256(archive, expected, "插件包")
}

/* ── 解压 ── */

pub fn extract_archive(archive: &Path, dest: &Path) -> Result<(), String> {
    fs::create_dir_all(dest).map_err(|e| format!("无法创建临时目录：{e}"))?;
    let name = archive
        .file_name()
        .map(|s| s.to_string_lossy().to_lowercase())
        .unwrap_or_default();
    if name.ends_with(".7z") {
        sevenz_rust::decompress_file(archive, dest).map_err(|e| format!("解压 7z 失败：{e}"))
    } else if name.ends_with(".zip") {
        let file = fs::File::open(archive).map_err(|e| format!("打不开压缩包：{e}"))?;
        let mut zip = zip::ZipArchive::new(file).map_err(|e| format!("解压 zip 失败：{e}"))?;
        zip.extract(dest).map_err(|e| format!("解压 zip 失败：{e}"))
    } else {
        Err("不支持的压缩格式".to_string())
    }
}

/// 官方 ReShade 安装器是 PE 里挂了 zip；按 512 对齐扫到 PK\x03\x04 再当 zip 读。
fn extract_reshade_dll(setup: &Path, dest: &Path) -> Result<(), String> {
    let bytes = fs::read(setup).map_err(|e| format!("读取 ReShade 安装器失败：{e}"))?;
    let mut offset = None;
    let mut pos = 0usize;
    while pos + 4 <= bytes.len() {
        if bytes[pos] == b'P' && bytes[pos + 1] == b'K' && bytes[pos + 2] == 3 && bytes[pos + 3] == 4 {
            offset = Some(pos);
            break;
        }
        pos += 512;
    }
    let offset = offset.ok_or_else(|| "官方安装器里没找到内嵌压缩包".to_string())?;
    let mut archive = zip::ZipArchive::new(Cursor::new(&bytes[offset..]))
        .map_err(|e| format!("解压官方安装器失败：{e}"))?;
    let mut entry = archive
        .by_name("ReShade64.dll")
        .map_err(|_| "官方安装器里没有 ReShade64.dll".to_string())?;
    if let Some(parent) = dest.parent() {
        fs::create_dir_all(parent).map_err(|e| format!("无法创建目录：{e}"))?;
    }
    let mut out = fs::File::create(dest).map_err(|e| format!("无法写入 ReShade64.dll：{e}"))?;
    std::io::copy(&mut entry, &mut out).map_err(|e| format!("解出 ReShade64.dll 失败：{e}"))?;
    Ok(())
}

/* ── 组件补齐 ── */

fn payload_prefixes(id: &str) -> Vec<&'static str> {
    match id {
        "fpsun" => vec!["FpsUnlocker"],
        "bridge" => vec!["Bridge", "AMD"],
        "opti" => vec!["OptiScaler"],
        "reshade" => vec!["ReShade"],
        "texture" => vec!["TextureLoader"],
        "mosaic" => vec!["AntiPlayerMosaic"],
        _ => Vec::new(),
    }
}

/// 在解压结果里找 `payload` 目录（允许套一层包装目录）。
pub fn find_payload_root(dir: &Path) -> Option<PathBuf> {
    if !dir.is_dir() {
        return None;
    }
    let direct = dir.join("payload");
    if direct.is_dir() {
        return Some(direct);
    }
    for entry in fs::read_dir(dir).ok()?.flatten() {
        let path = entry.path();
        if path.is_dir() {
            let nested = path.join("payload");
            if nested.is_dir() {
                return Some(nested);
            }
        }
    }
    None
}

fn copy_missing(src: &Path, dst: &Path, copied: &mut Vec<String>) -> Result<(), String> {
    if src.is_file() {
        if dst.exists() {
            return Ok(());
        }
        if let Some(parent) = dst.parent() {
            fs::create_dir_all(parent).map_err(|e| format!("无法创建目录：{e}"))?;
        }
        fs::copy(src, dst).map_err(|e| format!("复制 {} 失败：{e}", src.display()))?;
        copied.push(dst.display().to_string());
        return Ok(());
    }
    if !src.is_dir() {
        return Ok(());
    }
    fs::create_dir_all(dst).map_err(|e| format!("无法创建目录：{e}"))?;
    for entry in fs::read_dir(src).map_err(|e| format!("读取 {} 失败：{e}", src.display()))? {
        let entry = entry.map_err(|e| e.to_string())?;
        copy_missing(&entry.path(), &dst.join(entry.file_name()), copied)?;
    }
    Ok(())
}

/// 把整包里匹配本组件的目录（`Bridge` / `Bridge_v2.3.1` 等）与 default_config 补进 payload。
fn copy_component_from(
    archive_payload: &Path,
    id: &str,
    copied: &mut Vec<String>,
) -> Result<(), String> {
    let payload = paths::payload_dir();
    let prefixes = payload_prefixes(id);
    let entries = fs::read_dir(archive_payload).map_err(|e| format!("读取 payload 失败：{e}"))?;
    for entry in entries.flatten() {
        let path = entry.path();
        let name = entry.file_name().to_string_lossy().to_string();
        let matched = prefixes.iter().any(|prefix| {
            let lower = name.to_lowercase();
            let prefix = prefix.to_lowercase();
            lower == prefix || lower.starts_with(&format!("{prefix}_"))
        });
        if matched && path.is_dir() {
            copy_missing(&path, &payload.join(&name), copied)?;
        }
    }
    let templates = archive_payload.join("default_config");
    if templates.is_dir() {
        copy_missing(&templates, &payload.join("default_config"), copied)?;
    }
    Ok(())
}

static TEMP_SEQ: AtomicU64 = AtomicU64::new(0);

/// 原子复制文件：先写入目标同目录隐藏临时文件并 `sync_all`，再 `rename` 落盘，
/// 失败时清理临时文件，防止断电或中途出错残留半截 DLL 导致后续 `.is_file()` 误跳过。
fn copy_file_atomic(src: &Path, dst: &Path) -> Result<(), String> {
    let parent = dst
        .parent()
        .ok_or_else(|| format!("目标路径缺少父目录：{}", dst.display()))?;
    fs::create_dir_all(parent)
        .map_err(|e| format!("无法创建目录 {}：{e}", parent.display()))?;
    let fname = dst
        .file_name()
        .and_then(|s| s.to_str())
        .unwrap_or("file");
    let seq = TEMP_SEQ.fetch_add(1, Ordering::Relaxed);
    let tmp = parent.join(format!(".{fname}.tmp.{}.{seq}", std::process::id()));
    let write_res: std::io::Result<()> = (|| {
        let mut reader = fs::File::open(src)?;
        let mut writer = fs::File::create(&tmp)?;
        std::io::copy(&mut reader, &mut writer)?;
        writer.sync_all()?;
        Ok(())
    })();
    if let Err(e) = write_res {
        let _ = fs::remove_file(&tmp);
        return Err(format!("写入临时文件 {} 失败：{e}", tmp.display()));
    }
    if let Err(e) = fs::rename(&tmp, dst) {
        let _ = fs::remove_file(&tmp);
        return Err(format!("替换目标文件 {} 失败：{e}", dst.display()));
    }
    Ok(())
}

pub fn temp_dir(tag: &str) -> Result<PathBuf, String> {
    let seq = TEMP_SEQ.fetch_add(1, Ordering::Relaxed);
    let dir = std::env::temp_dir().join(format!(
        "gfsr-fetch-{tag}-{}-{seq}",
        std::process::id()
    ));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).map_err(|e| format!("无法创建临时目录：{e}"))?;
    Ok(dir)
}

/// 补齐某个组件在 payload 里缺失的文件，返回补了哪些文件。
pub fn fetch_component(id: &str, settings: &Settings, report: Report) -> Result<Vec<String>, String> {
    let mut copied = Vec::new();
    let payload = paths::payload_dir();
    let reshade_dll = payload.join("ReShade\\ReShade64.dll");
    if id == "reshade" && !reshade_dll.is_file() {
        // 期望值全部来自包内清单；清单缺失/下不到预期文件就失败关闭。
        let (setup_url, setup_sha, dll_sha) = crate::manifest::reshade_expectation()?;
        report("正在从 ReShade 官网下载官方安装器…");
        let dir = temp_dir("reshade")?;
        let _guard = TempDirGuard(dir.clone());
        let setup = dir.join("ReShade_Setup.exe");
        download_direct(&setup_url, &setup, " ReShade 官方安装器", report)?;
        crate::verify::check_sha256(&setup, &setup_sha, "ReShade 官方安装器")?;
        report("正在从官方安装器里解出 ReShade64.dll…");
        extract_reshade_dll(&setup, &reshade_dll)?;
        if let Some(expected) = dll_sha.as_deref() {
            crate::verify::check_sha256(&reshade_dll, expected, "ReShade64.dll")?;
        }
        // ReShade 官方二进制本身不带 Authenticode 签名，这里只认清单里的 SHA-256。
        copied.push(reshade_dll.display().to_string());
    }

    // 还缺的其它文件（以及 ReShade 的 shaders 之类）从本项目的 GitHub 整包补
    let still_missing: Vec<String> = pkg::missing_files(&[id.to_string()], settings)
        .into_iter()
        .filter(|line| line.starts_with(&format!("{id}:")))
        .collect();
    if still_missing.is_empty() {
        return Ok(copied);
    }

    report("正在查询 GitHub Releases 里的最新整包…");
    let rel = release_asset()?;
    let dir = temp_dir("release")?;
    let _guard = TempDirGuard(dir.clone());
    let archive = dir.join(&rel.name);
    download_mirrored(&rel.url, &archive, &format!(" {}", rel.name), report)?;
    verify_release_archive(&rel, &archive)?;
    report("正在解压…");
    let unpacked = dir.join("unpacked");
    extract_archive(&archive, &unpacked)?;
    let root =
        find_payload_root(&unpacked).ok_or_else(|| "整包里没有找到 payload 目录".to_string())?;
    report("正在补进管理器目录…");
    copy_component_from(&root, id, &mut copied)?;
    Ok(copied)
}

/* ── NVIDIA DLSS 运行时（RTX 显卡 + OptiScaler 才需要） ── */

/// 递归收集目录下所有 `nvngx_dlss.dll`，跳过 development 目录、优先 `bin\x64\` 下的生产版。
fn find_nvngx_dlss(root: &Path) -> Option<PathBuf> {
    fn walk(dir: &Path, out: &mut Vec<PathBuf>) {
        let Ok(entries) = fs::read_dir(dir) else {
            return;
        };
        for entry in entries.flatten() {
            let path = entry.path();
            if path.is_dir() {
                let name = path
                    .file_name()
                    .map(|s| s.to_string_lossy().to_lowercase())
                    .unwrap_or_default();
                if name == "development" {
                    continue;
                }
                walk(&path, out);
            } else if path
                .file_name()
                .map(|s| s.to_string_lossy().eq_ignore_ascii_case("nvngx_dlss.dll"))
                .unwrap_or(false)
            {
                out.push(path);
            }
        }
    }
    let mut found = Vec::new();
    walk(root, &mut found);
    found.sort_by_key(|p| {
        let lower = p.to_string_lossy().to_lowercase().replace('/', "\\");
        let production = !lower.ends_with("\\bin\\x64\\nvngx_dlss.dll");
        (production, lower)
    });
    found.into_iter().next()
}

/// 把本包内置的 DLSS 运行时复制到目标目录（启动 / 保存 / 安装 / 切版本共用）。
/// 只在 payload 里确实有文件时才动手；没有就让调用方走联网那条路。
pub fn install_bundled(dest: &Path) -> Result<(), String> {
    let bundled = paths::payload_dir().join("NVIDIA").join("DLSS").join("nvngx_dlss.dll");
    if !bundled.is_file() {
        return Err("payload 里没有 NVIDIA\\DLSS\\nvngx_dlss.dll".to_string());
    }
    // 包内文件也要对得上清单（防打包错、防被替换）；清单缺失则不做这项检查。
    if let Ok((_, _, _, Some(expected))) = crate::manifest::dlss_expectation() {
        crate::verify::check_sha256(&bundled, &expected, "内置 nvngx_dlss.dll")?;
    }
    copy_dlss(&bundled, dest)
}

fn copy_dlss(src: &Path, dest: &Path) -> Result<(), String> {
    if let Some(parent) = dest.parent() {
        fs::create_dir_all(parent).map_err(|e| format!("无法创建目录：{e}"))?;
    }
    fs::copy(src, dest).map_err(|e| format!("复制 nvngx_dlss.dll 失败：{e}"))?;
    let license = src.with_file_name("nvngx_dlss.license.txt");
    if license.is_file() {
        let _ = fs::copy(&license, dest.with_file_name("nvngx_dlss.license.txt"));
    }
    Ok(())
}

/// 把 nvngx_dlss.dll 放进 OptiScaler 组件目录（ini 的 `NvngxDlssPath = auto` 相对它解析）。
/// 先看 payload 里有没有现成的 DLSS 组件，没有就从 NVIDIA 官方 Streamline 取。
pub fn fetch_dlss(dest: &Path, report: Report) -> Result<String, String> {
    let bundled = paths::payload_dir()
        .join("NVIDIA")
        .join("DLSS")
        .join("nvngx_dlss.dll");
    if bundled.is_file() {
        report("正在安装现成的 NVIDIA DLSS 组件…");
        copy_dlss(&bundled, dest)?;
        return Ok("payload 里已有".to_string());
    }

    // 版本与摘要全部锁定在包内清单：不去"取最新"，也不接受没有摘要的下载。
    let (tag, asset, archive_sha, dll_sha) = crate::manifest::dlss_expectation()?;
    let url = format!(
        "https://github.com/NVIDIA-RTX/Streamline/releases/download/{tag}/{asset}"
    );
    let dir = temp_dir("dlss")?;
    let _guard = TempDirGuard(dir.clone());
    let archive = dir.join(&asset);
    download_mirrored(&url, &archive, &format!(" NVIDIA DLSS（{tag}）"), report)?;
    crate::verify::check_sha256(&archive, &archive_sha, "NVIDIA Streamline 压缩包")?;
    report("正在解压 NVIDIA Streamline 组件包…");
    let unpacked = dir.join("unpacked");
    extract_archive(&archive, &unpacked)?;
    let dll = find_nvngx_dlss(&unpacked)
        .ok_or_else(|| "NVIDIA Streamline 官方包中没有找到 nvngx_dlss.dll".to_string())?;
    if let Some(expected) = dll_sha.as_deref() {
        crate::verify::check_sha256(&dll, expected, "nvngx_dlss.dll")?;
    }
    crate::verify::require_authenticode(&dll, "nvngx_dlss.dll")?;
    copy_dlss(&dll, dest)?;
    Ok(format!("Streamline {tag}"))
}

/* ── 帧生成运行时（NVNGX + Streamline）自动补全与 OptiScaler 目录同步 ── */

fn streamline_payload_dir() -> PathBuf {
    paths::payload_dir().join("NVIDIA").join("Streamline")
}

fn dlss_payload_path() -> PathBuf {
    paths::payload_dir()
        .join("NVIDIA")
        .join("DLSS")
        .join("nvngx_dlss.dll")
}

fn find_streamline_bin_x64(root: &Path, file_name: &str) -> Option<PathBuf> {
    fn walk(dir: &Path, target: &str, out: &mut Vec<PathBuf>) {
        let Ok(entries) = fs::read_dir(dir) else {
            return;
        };
        for entry in entries.flatten() {
            let path = entry.path();
            if path.is_dir() {
                let name = path
                    .file_name()
                    .map(|s| s.to_string_lossy().to_lowercase())
                    .unwrap_or_default();
                if name == "development" || name == "_artifacts" || name == "develop_x64" {
                    continue;
                }
                walk(&path, target, out);
            } else if path
                .file_name()
                .map(|s| s.to_string_lossy().eq_ignore_ascii_case(target))
                .unwrap_or(false)
            {
                out.push(path);
            }
        }
    }
    let mut found = Vec::new();
    walk(root, file_name, &mut found);
    found.sort_by_key(|p| {
        let lower = p.to_string_lossy().to_lowercase().replace('/', "\\");
        let suffix = format!("\\bin\\x64\\{}", file_name.to_lowercase());
        (!lower.ends_with(&suffix), lower)
    });
    found.into_iter().next()
}

/// 检查帧生成所需的 NVNGX + Streamline 文件是否缺失（含已勾选 OptiScaler 时的目标目录）。
pub fn fg_runtime_missing(opti_component_dir: Option<&Path>) -> bool {
    let sl_dir = streamline_payload_dir();
    if !dlss_payload_path().is_file() {
        return true;
    }
    for name in STREAMLINE_FG_DLLS {
        if !sl_dir.join(name).is_file() {
            return true;
        }
    }
    if let Some(opti_dir) = opti_component_dir {
        if !opti_dir.join("nvngx_dlssg.dll").is_file() {
            return true;
        }
        let opti_sl = opti_dir.join("streamline");
        for name in OPTI_STREAMLINE_DLLS {
            if !opti_sl.join(name).is_file() {
                return true;
            }
        }
    }
    false
}

/// 把 `payload\NVIDIA\Streamline\` 与 `payload\NVIDIA\DLSS\` 中的帧生成组件同步到 OptiScaler 组件目录。
pub fn sync_fg_to_opti(opti_component_dir: &Path) -> Result<(), String> {
    let sl_dir = streamline_payload_dir();
    let opti_sl = opti_component_dir.join("streamline");
    fs::create_dir_all(&opti_sl).map_err(|e| format!("无法创建 OptiScaler streamline 目录：{e}"))?;
    for name in OPTI_STREAMLINE_DLLS {
        let src = sl_dir.join(name);
        let dst = opti_sl.join(name);
        if src.is_file() && !dst.is_file() {
            fs::copy(&src, &dst).map_err(|e| format!("复制 {name} 到 OptiScaler 失败：{e}"))?;
        }
    }
    let src_dlssg = sl_dir.join("nvngx_dlssg.dll");
    let dst_dlssg = opti_component_dir.join("nvngx_dlssg.dll");
    if src_dlssg.is_file() && !dst_dlssg.is_file() {
        fs::copy(&src_dlssg, &dst_dlssg)
            .map_err(|e| format!("复制 nvngx_dlssg.dll 到 OptiScaler 失败：{e}"))?;
    }
    let src_dlss = dlss_payload_path();
    let dst_dlss = opti_component_dir.join("nvngx_dlss.dll");
    if src_dlss.is_file() && !dst_dlss.is_file() {
        copy_dlss(&src_dlss, &dst_dlss)?;
    }
    let src_ffx_fg = paths::payload_dir()
        .join("AMD")
        .join("amd_fidelityfx_framegeneration_dx12.dll");
    let dst_ffx_fg = opti_component_dir.join("amd_fidelityfx_framegeneration_dx12.dll");
    if src_ffx_fg.is_file() && !dst_ffx_fg.is_file() {
        let _ = fs::copy(&src_ffx_fg, &dst_ffx_fg);
    }
    Ok(())
}

/// 开启帧生成时自动补全 NVNGX + Streamline 运行时；若勾选了 OptiScaler，同时放置到 OptiScaler 对应目录。
pub fn fetch_fg_runtime(opti_component_dir: Option<&Path>, report: Report) -> Result<String, String> {
    let sl_dir = streamline_payload_dir();
    let dlss_dst = dlss_payload_path();
    let need_download = !dlss_dst.is_file()
        || STREAMLINE_FG_DLLS.iter().any(|name| !sl_dir.join(name).is_file());

    let mut source = String::from("payload 已有");
    if need_download {
        let (tag, asset, archive_sha) = match crate::manifest::dlss_expectation() {
            Ok((t, a, sha, _)) => (t, a, sha),
            Err(_) => (
                DEFAULT_STREAMLINE_TAG.to_string(),
                DEFAULT_STREAMLINE_ASSET.to_string(),
                DEFAULT_STREAMLINE_SHA256.to_string(),
            ),
        };
        let url = format!(
            "https://github.com/NVIDIA-RTX/Streamline/releases/download/{tag}/{asset}"
        );
        let dir = temp_dir("fg-streamline")?;
        let _guard = TempDirGuard(dir.clone());
        let archive = dir.join(&asset);
        download_mirrored(&url, &archive, &format!(" NVIDIA Streamline（{tag}）"), report)?;
        crate::verify::check_sha256(&archive, &archive_sha, "NVIDIA Streamline 压缩包")?;
        report("正在解压 NVIDIA Streamline 帧生成组件…");
        let unpacked = dir.join("unpacked");
        extract_archive(&archive, &unpacked)?;

        fs::create_dir_all(&sl_dir).map_err(|e| format!("无法创建 Streamline 目录：{e}"))?;
        if let Some(dlss_dll) = find_nvngx_dlss(&unpacked) {
            crate::verify::require_authenticode(&dlss_dll, "nvngx_dlss.dll")?;
            copy_dlss(&dlss_dll, &dlss_dst)?;
        }
        for name in STREAMLINE_FG_DLLS {
            let dll = find_streamline_bin_x64(&unpacked, name)
                .ok_or_else(|| format!("Streamline 官方包中未找到生产版 {name}"))?;
            crate::verify::require_authenticode(&dll, name)?;
            fs::copy(&dll, sl_dir.join(name))
                .map_err(|e| format!("写入 {name} 失败：{e}"))?;
        }
        source = format!("Streamline {tag}");
    }

    if let Some(opti_dir) = opti_component_dir {
        report("正在同步帧生成组件到 OptiScaler 目录…");
        sync_fg_to_opti(opti_dir)?;
    }
    Ok(source)
}

/* ── XeFG 帧生成运行时（dlssg-to-xefg + libxess_fg.dll） ── */

/// 桥默认 XeFG 运行时目录：`<bridge_dir>\XeFG`。
pub fn xefg_dir(bridge_dir: &Path) -> PathBuf {
    bridge_dir.join("XeFG")
}

/// 按字典序稳定递归查找目标文件（大小写无关），兼容压缩包中多层目录。
fn find_file_case_insensitive(root: &Path, target: &str) -> Option<PathBuf> {
    fn walk(dir: &Path, target: &str, out: &mut Vec<PathBuf>) {
        let Ok(entries) = fs::read_dir(dir) else {
            return;
        };
        for entry in entries.flatten() {
            let path = entry.path();
            if path.is_dir() {
                walk(&path, target, out);
            } else if path.is_file()
                && path
                    .file_name()
                    .map(|s| s.to_string_lossy().eq_ignore_ascii_case(target))
                    .unwrap_or(false)
            {
                out.push(path);
            }
        }
    }
    let mut found = Vec::new();
    walk(root, target, &mut found);
    found.sort_by(|a, b| {
        a.to_string_lossy()
            .to_ascii_lowercase()
            .cmp(&b.to_string_lossy().to_ascii_lowercase())
    });
    found.into_iter().next()
}

/// 解析用户在 `<bridge_dir>\Dx11FsrBridge.ini` 中显式配置的 `XeFgDllDir`（与 `Dx11FsrBridge.cpp` /
/// `XeFgNative.cpp` 保持一致：不做环境变量展开，相对路径基于 `bridge_dir` 拼接）。
fn custom_xefg_dir(bridge_dir: &Path) -> Option<PathBuf> {
    let bridge_ini = bridge_dir.join("Dx11FsrBridge.ini");
    let raw_dir = crate::ini::get(&bridge_ini, "Dx11FsrBridge", "XeFgDllDir")?;
    let trimmed = raw_dir.trim().trim_matches('"');
    if trimmed.is_empty() {
        return None;
    }
    let candidate = PathBuf::from(trimmed);
    Some(if candidate.is_relative() {
        bridge_dir.join(candidate)
    } else {
        candidate
    })
}

/// 返回 XeFG 当前实际生效目录：若 INI 指定了非空 `XeFgDllDir` 则优先使用，否则返回 `<bridge_dir>\XeFG`。
pub fn xefg_active_dir(bridge_dir: &Path) -> PathBuf {
    custom_xefg_dir(bridge_dir).unwrap_or_else(|| xefg_dir(bridge_dir))
}

/// 检查 XeFG 运行时是否缺失：
/// 1. 若 `<bridge_dir>\Dx11FsrBridge.ini` 配置了非空 `[Dx11FsrBridge] XeFgDllDir`，
///    按 `XeFgNative.cpp` 规则解析（相对路径基于 `bridge_dir`），若该目录已有
///    `dlssg_to_xefg_intel_is_better.dll` 且（同目录或 `<bridge_dir>\..\OptiScaler\` 存在
///    `libxess_fg.dll`），则视为完整（尊重用户自定义路径）；
/// 2. 否则检查 `<bridge_dir>\XeFG\` 是否同时存在两个必需 DLL，缺任一即返回 `true`。
pub fn xefg_runtime_missing(bridge_dir: &Path) -> bool {
    if let Some(custom_dir) = custom_xefg_dir(bridge_dir) {
        let has_xefg = custom_dir.join(XEFG_DLL_NAME).is_file();
        let has_xess = custom_dir.join(XESS_FG_DLL_NAME).is_file()
            || bridge_dir
                .parent()
                .map(|p| p.join("OptiScaler").join(XESS_FG_DLL_NAME).is_file())
                .unwrap_or(false);
        if has_xefg && has_xess {
            return false;
        }
    }
    let dir = xefg_dir(bridge_dir);
    !(dir.join(XEFG_DLL_NAME).is_file() && dir.join(XESS_FG_DLL_NAME).is_file())
}

/// 补齐 XeFG 帧生成运行时（落盘到 `xefg_active_dir`，与报错弹窗、打开目录及日志扫描口径一致）：
/// - `libxess_fg.dll` 优先从本地 OptiScaler 目录零流量复用；
/// - `dlssg_to_xefg_intel_is_better.dll` 优先复用 `payload\XeFG\`，缺失时按 `upstream-versions.json`
///   从上游 GitHub Releases 下载并通过压缩包 + DLL 双 SHA-256 校验（未签名组件，不验 Authenticode）。
pub fn fetch_xefg_runtime(
    bridge_dir: &Path,
    opti_dirs: &[PathBuf],
    report: Report,
) -> Result<String, String> {
    if !xefg_runtime_missing(bridge_dir) {
        return Ok("本地已有".to_string());
    }
    let dst_dir = xefg_active_dir(bridge_dir);
    fs::create_dir_all(&dst_dir).map_err(|e| format!("无法创建 XeFG 目录：{e}"))?;

    // 步骤 1：libxess_fg.dll 零流量优先复用本地 OptiScaler。
    let dst_xess = dst_dir.join(XESS_FG_DLL_NAME);
    let mut missing_xess = false;
    if !dst_xess.is_file() {
        let mut xess_candidates: Vec<PathBuf> = Vec::new();
        for d in opti_dirs {
            xess_candidates.push(d.join(XESS_FG_DLL_NAME));
            xess_candidates.push(d.join("OptiScaler").join(XESS_FG_DLL_NAME));
        }
        xess_candidates.push(
            paths::payload_dir()
                .join("OptiScaler")
                .join(XESS_FG_DLL_NAME),
        );
        if let Some(parent) = bridge_dir.parent() {
            xess_candidates.push(parent.join("OptiScaler").join(XESS_FG_DLL_NAME));
        }
        if let Some(src_xess) = xess_candidates.into_iter().find(|p| p.is_file()) {
            report("正在从本地 OptiScaler 复用 libxess_fg.dll…");
            copy_file_atomic(&src_xess, &dst_xess)
                .map_err(|e| format!("复制 {XESS_FG_DLL_NAME} 失败：{e}"))?;
        } else {
            missing_xess = true;
        }
    }

    // 步骤 2：dlssg_to_xefg_intel_is_better.dll（不覆盖已存在文件）。
    let dst_xefg = dst_dir.join(XEFG_DLL_NAME);
    let mut source = String::from("本地已有");
    if !dst_xefg.is_file() {
        let bundled_dir = paths::payload_dir().join("XeFG");
        let bundled_dll = bundled_dir.join(XEFG_DLL_NAME);
        if bundled_dll.is_file() {
            report("正在安装本地 XeFG 运行时…");
            // 严格失败关闭：清单缺失或损坏时拒绝安装未校验的本地预置 DLL。
            let (_, _, _, expected_sha) = crate::manifest::xefg_expectation()?;
            crate::verify::check_sha256(&bundled_dll, &expected_sha, XEFG_DLL_NAME)?;
            copy_file_atomic(&bundled_dll, &dst_xefg)
                .map_err(|e| format!("复制 {XEFG_DLL_NAME} 失败：{e}"))?;
            let dst_license = dst_dir.join("XeFG-LICENSE.txt");
            if !dst_license.is_file() {
                for lic_name in ["XeFG-LICENSE.txt", "LICENSE"] {
                    let lic = bundled_dir.join(lic_name);
                    if lic.is_file() {
                        let _ = copy_file_atomic(&lic, &dst_license);
                        break;
                    }
                }
            }
            source = "payload 已有".to_string();
        } else {
            let (tag, asset, archive_sha, dll_sha) = crate::manifest::xefg_expectation()?;
            let url = format!(
                "https://github.com/FakeMichau/dlssg-to-xefg/releases/download/{tag}/{asset}"
            );
            let dir = temp_dir("xefg")?;
            let _guard = TempDirGuard(dir.clone());
            let archive = dir.join(&asset);
            download_mirrored(&url, &archive, &format!(" XeFG（{tag}）"), report)?;
            crate::verify::check_sha256(&archive, &archive_sha, "dlssg-to-xefg 压缩包")?;
            report("正在解压 dlssg-to-xefg 运行时…");
            let unpacked = dir.join("unpacked");
            extract_archive(&archive, &unpacked)?;
            let dll = find_file_case_insensitive(&unpacked, XEFG_DLL_NAME)
                .ok_or_else(|| format!("dlssg-to-xefg 压缩包中未找到 {XEFG_DLL_NAME}"))?;
            // 未签名社区组件：严禁调用 require_authenticode，仅依赖清单双 SHA-256 失败关闭校验。
            crate::verify::check_sha256(&dll, &dll_sha, XEFG_DLL_NAME)?;
            copy_file_atomic(&dll, &dst_xefg)
                .map_err(|e| format!("写入 {XEFG_DLL_NAME} 失败：{e}"))?;
            let dst_license = dst_dir.join("XeFG-LICENSE.txt");
            if !dst_license.is_file() {
                if let Some(license) = find_file_case_insensitive(&unpacked, "LICENSE") {
                    let _ = copy_file_atomic(&license, &dst_license);
                }
            }
            source = format!("dlssg-to-xefg {tag}");
        }
    }

    if missing_xess {
        return Err(format!(
            "缺少 {XESS_FG_DLL_NAME}：请先补齐或保留 OptiScaler 目录，或手动放入 {}",
            paths::to_display(&dst_dir)
        ));
    }
    Ok(source)
}

/* ── 关于页：单独更新上游组件（FPS Unlocker / OptiScaler 正式版 & 每夜版 / ReShade）── */

fn latest_release_from_list(api: &str, score: &dyn Fn(&str) -> u8) -> Result<Release, String> {
    let mut last = String::from("没有可用的线路");
    let mut body = String::new();
    for prefix in MIRRORS {
        match http_text(&format!("{prefix}{api}")) {
            Ok(text) if !text.trim().is_empty() => {
                body = text;
                break;
            }
            Ok(_) => last = format!("{prefix}{api}: 返回空内容"),
            Err(err) => last = format!("{prefix}{api}: {err}"),
        }
    }
    if body.is_empty() {
        return Err(format!("查询 GitHub Releases 失败（{last}）"));
    }
    let list: Vec<Value> =
        serde_json::from_str(&body).map_err(|e| format!("解析 Releases 列表失败：{e}"))?;
    for rel in list {
        let tag = rel["tag_name"]
            .as_str()
            .or_else(|| rel["name"].as_str())
            .unwrap_or_default()
            .to_string();
        let Some(assets) = rel["assets"].as_array() else {
            continue;
        };
        let mut best: Option<(u8, String, String, Option<String>)> = None;
        for asset in assets {
            let (Some(name), Some(url)) = (
                asset["name"].as_str(),
                asset["browser_download_url"].as_str(),
            ) else {
                continue;
            };
            let asset_score = score(name);
            if asset_score == 0 {
                continue;
            }
            let digest = asset["digest"]
                .as_str()
                .map(|v| v.trim().trim_start_matches("sha256:").to_uppercase())
                .filter(|v| v.len() == 64);
            if best.as_ref().map(|b| asset_score > b.0).unwrap_or(true) {
                best = Some((asset_score, name.to_string(), url.to_string(), digest));
            }
        }
        if let Some((_, name, url, sha256)) = best {
            return Ok(Release {
                tag,
                name,
                url,
                sha256,
            });
        }
    }
    Err("未找到可用的每夜版发布附件".to_string())
}

fn is_opti_excluded(name: &str) -> bool {
    let lower = name.to_lowercase();
    OPTI_EXCLUDE_FILES.iter().any(|&ex| lower == ex)
}

fn copy_opti_tree_filtered(src: &Path, dst: &Path) -> Result<usize, String> {
    fs::create_dir_all(dst).map_err(|e| format!("无法创建目录 {}：{e}", dst.display()))?;
    let mut count = 0usize;
    for entry in fs::read_dir(src).map_err(|e| format!("读取 {} 失败：{e}", src.display()))? {
        let entry = entry.map_err(|e| e.to_string())?;
        let name = entry.file_name().to_string_lossy().to_string();
        if is_opti_excluded(&name) {
            continue;
        }
        let path = entry.path();
        let target = dst.join(&name);
        if path.is_dir() {
            count += copy_opti_tree_filtered(&path, &target)?;
        } else if path.is_file() {
            // 保留已有的 OptiScaler.ini（首次安装时才复制上游默认 ini）
            if name.eq_ignore_ascii_case("OptiScaler.ini") && target.is_file() {
                continue;
            }
            if name.eq_ignore_ascii_case("OptiScaler-UpscalingFiles.json") && target.is_file() {
                continue;
            }
            fs::copy(&path, &target).map_err(|e| format!("写入 {} 失败：{e}", target.display()))?;
            count += 1;
        }
    }
    Ok(count)
}

fn find_file_recursive(root: &Path, file_name: &str) -> Option<PathBuf> {
    for entry in fs::read_dir(root).ok()?.flatten() {
        let path = entry.path();
        if path.is_file()
            && path
                .file_name()
                .map(|s| s.to_string_lossy().eq_ignore_ascii_case(file_name))
                .unwrap_or(false)
        {
            return Some(path);
        }
        if path.is_dir() {
            if let Some(hit) = find_file_recursive(&path, file_name) {
                return Some(hit);
            }
        }
    }
    None
}

/// 单独更新上游组件的结果。`skipped` 为 true 表示本地已与远端一致，未执行下载与覆盖。
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ComponentUpdateOutcome {
    pub version: String,
    pub dir: Option<String>,
    pub skipped: bool,
}

const COMP_VERSION_FILE: &str = ".component-version.json";

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
struct ComponentVersionMarker {
    #[serde(default)]
    tag: String,
    #[serde(default)]
    asset: String,
    #[serde(default)]
    archive_sha256: Option<String>,
    #[serde(default)]
    main_file_sha256: String,
}

fn non_empty_trimmed(s: Option<&str>) -> Option<&str> {
    s.map(str::trim).filter(|v| !v.is_empty())
}

fn versions_equal(a: &str, b: &str) -> bool {
    let na = crate::update::normalize_version(a);
    let nb = crate::update::normalize_version(b);
    if na.is_empty() || nb.is_empty() {
        return false;
    }
    na.eq_ignore_ascii_case(&nb)
}

fn parse_file_version4(raw: &str) -> Option<(u16, u16, u16, u16)> {
    let s = raw.trim();
    if s.is_empty() {
        return None;
    }
    // 同时兼容点分（0.9.5.5）与逗号分隔（2, 14, 16, 0），每段 trim 后严格要求 4 段 u16。
    let mut parts = s.split(['.', ',']).map(str::trim);
    let a = parts.next()?.parse::<u16>().ok()?;
    let b = parts.next()?.parse::<u16>().ok()?;
    let c = parts.next()?.parse::<u16>().ok()?;
    let d = parts.next()?.parse::<u16>().ok()?;
    if parts.next().is_some() {
        return None;
    }
    Some((a, b, c, d))
}

fn opti_main_dll(dir: &Path) -> Option<PathBuf> {
    let flat = dir.join("OptiScaler.dll");
    if flat.is_file() {
        return Some(flat);
    }
    let nested = dir.join("OptiScaler").join("OptiScaler.dll");
    if nested.is_file() {
        return Some(nested);
    }
    None
}

fn read_component_marker(dir: &Path, main_file_sha: &str) -> Option<ComponentVersionMarker> {
    let expected = main_file_sha.trim();
    if expected.is_empty() {
        return None;
    }
    let text = fs::read_to_string(dir.join(COMP_VERSION_FILE)).ok()?;
    let marker: ComponentVersionMarker =
        serde_json::from_str(text.trim_start_matches('\u{feff}')).ok()?;
    let stored = marker.main_file_sha256.trim();
    if stored.is_empty() || !stored.eq_ignore_ascii_case(expected) {
        return None;
    }
    Some(marker)
}

fn write_component_marker(dir: &Path, marker: &ComponentVersionMarker) -> Result<(), String> {
    fs::create_dir_all(dir).map_err(|e| format!("无法创建标记目录 {}：{e}", dir.display()))?;
    let json = serde_json::to_string_pretty(marker)
        .map_err(|e| format!("序列化组件版本标记失败：{e}"))?;
    let seq = TEMP_SEQ.fetch_add(1, Ordering::Relaxed);
    let pid = std::process::id();
    let target = dir.join(COMP_VERSION_FILE);
    let tmp = dir.join(format!(".{COMP_VERSION_FILE}.tmp.{pid}.{seq}"));
    let bak = dir.join(format!(".{COMP_VERSION_FILE}.bak.{pid}.{seq}"));

    let write_res: std::io::Result<()> = (|| {
        let mut f = fs::File::create(&tmp)?;
        f.write_all(json.as_bytes())?;
        f.sync_all()?;
        Ok(())
    })();
    if let Err(e) = write_res {
        let _ = fs::remove_file(&tmp);
        return Err(format!("写入临时标记 {} 失败：{e}", tmp.display()));
    }
    if target.exists() {
        if let Err(e) = fs::rename(&target, &bak) {
            let _ = fs::remove_file(&tmp);
            return Err(format!("备份旧标记 {} 失败：{e}", target.display()));
        }
        if let Err(e) = fs::rename(&tmp, &target) {
            let _ = fs::rename(&bak, &target);
            let _ = fs::remove_file(&tmp);
            return Err(format!("替换标记 {} 失败：{e}", target.display()));
        }
        let _ = fs::remove_file(&bak);
    } else if let Err(e) = fs::rename(&tmp, &target) {
        let _ = fs::remove_file(&tmp);
        return Err(format!("写入标记 {} 失败：{e}", target.display()));
    }
    Ok(())
}

fn is_fpsun_up_to_date(
    dst: &Path,
    rel: &Release,
    baseline: Option<&crate::manifest::FpsUnlockManifest>,
) -> bool {
    if !dst.is_file() {
        return false;
    }
    let Ok(local_sha) = crate::verify::sha256_file(dst) else {
        return false;
    };
    if let Some(remote_sha) = non_empty_trimmed(rel.sha256.as_deref()) {
        return local_sha.eq_ignore_ascii_case(remote_sha);
    }
    if let Some(parent) = dst.parent() {
        if let Some(marker) = read_component_marker(parent, &local_sha) {
            if versions_equal(&marker.tag, &rel.tag) {
                return true;
            }
        }
    }
    if let Some(base) = baseline {
        if let (Some(sha), Some(tag)) = (
            non_empty_trimmed(base.sha256.as_deref()),
            non_empty_trimmed(base.tag.as_deref()),
        ) {
            if local_sha.eq_ignore_ascii_case(sha) && versions_equal(tag, &rel.tag) {
                return true;
            }
        }
    }
    false
}

fn is_optiscaler_up_to_date(
    dst: &Path,
    nightly: bool,
    rel: &Release,
    baseline: Option<&crate::manifest::OptiScalerManifest>,
) -> bool {
    let Some(dll_path) = opti_main_dll(dst) else {
        return false;
    };
    let Ok(local_sha) = crate::verify::sha256_file(&dll_path) else {
        return false;
    };
    if let Some(marker) = read_component_marker(dst, &local_sha) {
        // 2026-12-31（前置审核 NOTE-1）：有效 marker 命中时直接按 marker 分支返回，不回退 baseline。
        let m_sha = non_empty_trimmed(marker.archive_sha256.as_deref());
        let r_sha = non_empty_trimmed(rel.sha256.as_deref());
        return match (m_sha, r_sha) {
            (Some(a), Some(b)) => a.eq_ignore_ascii_case(b),
            (Some(_), None) | (None, Some(_)) => false,
            (None, None) => {
                if nightly {
                    false
                } else {
                    let rel_name = rel.name.trim();
                    versions_equal(&marker.tag, &rel.tag)
                        && !rel_name.is_empty()
                        && marker.asset.trim().eq_ignore_ascii_case(rel_name)
                }
            }
        };
    }
    if nightly {
        return false;
    }
    let Some(base) = baseline else {
        return false;
    };
    let Some(base_ver) =
        non_empty_trimmed(base.file_version.as_deref()).and_then(parse_file_version4)
    else {
        return false;
    };
    let Some(disk_ver) = crate::verify::pe_file_version(&dll_path) else {
        return false;
    };
    if base_ver != disk_ver {
        return false;
    }
    let b_sha = non_empty_trimmed(base.archive_sha256.as_deref());
    let r_sha = non_empty_trimmed(rel.sha256.as_deref());
    match (b_sha, r_sha) {
        (Some(a), Some(b)) => a.eq_ignore_ascii_case(b),
        (Some(_), None) | (None, Some(_)) => false,
        (None, None) => {
            let (Some(b_tag), Some(b_asset)) = (
                non_empty_trimmed(base.tag.as_deref()),
                non_empty_trimmed(base.asset.as_deref()),
            ) else {
                return false;
            };
            let rel_name = rel.name.trim();
            versions_equal(b_tag, &rel.tag)
                && !rel_name.is_empty()
                && b_asset.eq_ignore_ascii_case(rel_name)
        }
    }
}

fn is_reshade_up_to_date(
    dst: &Path,
    remote_version: &str,
    baseline: Option<&crate::manifest::Reshade>,
) -> bool {
    if !dst.is_file() {
        return false;
    }
    let Ok(local_sha) = crate::verify::sha256_file(dst) else {
        return false;
    };
    if let Some(parent) = dst.parent() {
        if let Some(marker) = read_component_marker(parent, &local_sha) {
            if versions_equal(&marker.tag, remote_version) {
                return true;
            }
        }
    }
    // 故意不做 PE 前三段兜底，避免非 Addon 版或 .rsrc 完好的损坏 DLL 误跳过。
    if let Some(base) = baseline {
        if let (Some(sha), Some(ver)) = (
            non_empty_trimmed(base.dll_sha256.as_deref()),
            non_empty_trimmed(base.version.as_deref()),
        ) {
            if local_sha.eq_ignore_ascii_case(sha) && versions_equal(ver, remote_version) {
                return true;
            }
        }
    }
    false
}

/// 独立更新 FPS Unlocker 到最新正式版并替换 `payload\FpsUnlocker\unlockfps_nc.exe`。
pub fn update_fps_unlocker(report: Report) -> Result<ComponentUpdateOutcome, String> {
    report("正在查询 FPS Unlocker 最新版本…");
    let rel = latest_release_matching(FPSUN_RELEASE_API, &|name| {
        if name.eq_ignore_ascii_case("unlockfps_nc.exe") {
            2
        } else {
            0
        }
    })?;
    let dst = paths::payload_dir()
        .join("FpsUnlocker")
        .join("unlockfps_nc.exe");
    let baseline = crate::manifest::fpsunlock_baseline();
    if is_fpsun_up_to_date(&dst, &rel, baseline.as_ref()) {
        return Ok(ComponentUpdateOutcome {
            version: rel.tag,
            dir: None,
            skipped: true,
        });
    }
    let dir = temp_dir("upd-fpsun")?;
    let _guard = TempDirGuard(dir.clone());
    let downloaded = dir.join(&rel.name);
    download_mirrored(
        &rel.url,
        &downloaded,
        &format!(" FPS Unlocker ({})", rel.tag),
        report,
    )?;
    if let Some(sha) = rel.sha256.as_deref() {
        crate::verify::check_sha256(&downloaded, sha, "FPS Unlocker")?;
    }
    if let Some(parent) = dst.parent() {
        fs::create_dir_all(parent).map_err(|e| format!("无法创建 FpsUnlocker 目录：{e}"))?;
    }
    fs::copy(&downloaded, &dst).map_err(|e| {
        format!("替换 unlockfps_nc.exe 失败（请先关闭正在运行的解帧工具或游戏）：{e}")
    })?;
    if let Some(parent) = dst.parent() {
        if let Ok(main_sha) = crate::verify::sha256_file(&dst) {
            let marker = ComponentVersionMarker {
                tag: rel.tag.clone(),
                asset: rel.name.clone(),
                archive_sha256: non_empty_trimmed(rel.sha256.as_deref())
                    .map(|s| s.to_uppercase()),
                main_file_sha256: main_sha,
            };
            if let Err(err) = write_component_marker(parent, &marker) {
                crate::log::write(&format!("[fetch] 写入 FPS Unlocker 版本标记失败：{err}"));
            }
        }
    }
    Ok(ComponentUpdateOutcome {
        version: rel.tag,
        dir: None,
        skipped: false,
    })
}

/// 独立更新 OptiScaler（正式版写 `payload\OptiScaler`，每夜版写 `payload\OptiScaler_Nightly`，互不覆盖）。
/// 裁切规则放行全部 DX12 帧生成组件，并保留目标目录中已有的 `OptiScaler.ini`。
pub fn update_optiscaler(nightly: bool, report: Report) -> Result<ComponentUpdateOutcome, String> {
    let channel = if nightly { "每夜版" } else { "正式版" };
    report(&format!("正在查询 OptiScaler 最新{channel}…"));
    let score = |name: &str| -> u8 {
        let lower = name.to_lowercase();
        if !lower.contains("optiscaler") {
            return 0;
        }
        if lower.ends_with(".7z") {
            2
        } else if lower.ends_with(".zip") {
            1
        } else {
            0
        }
    };
    let rel = if nightly {
        latest_release_from_list(OPTI_NIGHTLY_API, &score)?
    } else {
        latest_release_matching(OPTI_STABLE_API, &score)?
    };

    let target_dir_name = if nightly {
        "OptiScaler_Nightly"
    } else {
        "OptiScaler"
    };
    let dst = paths::payload_dir().join(target_dir_name);
    let baseline = if nightly {
        None
    } else {
        crate::manifest::optiscaler_baseline()
    };
    if is_optiscaler_up_to_date(&dst, nightly, &rel, baseline.as_ref()) {
        return Ok(ComponentUpdateOutcome {
            version: rel.tag,
            dir: Some(target_dir_name.to_string()),
            skipped: true,
        });
    }

    let dir = temp_dir(if nightly {
        "upd-opti-nightly"
    } else {
        "upd-opti-stable"
    })?;
    let _guard = TempDirGuard(dir.clone());
    let archive = dir.join(&rel.name);
    download_mirrored(
        &rel.url,
        &archive,
        &format!(" OptiScaler {channel} ({})", rel.tag),
        report,
    )?;
    if let Some(sha) = rel.sha256.as_deref() {
        crate::verify::check_sha256(&archive, sha, "OptiScaler 压缩包")?;
    }
    report("正在解压 OptiScaler…");
    let unpacked = dir.join("unpacked");
    extract_archive(&archive, &unpacked)?;
    let main_dll = find_file_recursive(&unpacked, "OptiScaler.dll")
        .ok_or_else(|| "压缩包中未找到 OptiScaler.dll".to_string())?;
    let src_root = main_dll
        .parent()
        .ok_or_else(|| "无法定位 OptiScaler 根目录".to_string())?;

    report(&format!("正在写入 payload\\{target_dir_name}…"));
    copy_opti_tree_filtered(src_root, &dst)?;
    if let Some(dll_after) = opti_main_dll(&dst) {
        if let Ok(main_sha) = crate::verify::sha256_file(&dll_after) {
            let marker = ComponentVersionMarker {
                tag: rel.tag.clone(),
                asset: rel.name.clone(),
                archive_sha256: non_empty_trimmed(rel.sha256.as_deref())
                    .map(|s| s.to_uppercase()),
                main_file_sha256: main_sha,
            };
            if let Err(err) = write_component_marker(&dst, &marker) {
                crate::log::write(&format!(
                    "[fetch] 写入 {target_dir_name} 版本标记失败：{err}"
                ));
            }
        }
    }
    Ok(ComponentUpdateOutcome {
        version: rel.tag,
        dir: Some(target_dir_name.to_string()),
        skipped: false,
    })
}

fn parse_latest_reshade_version(html: &str) -> Option<String> {
    // 优先匹配 ReShade_Setup_X.Y.Z_Addon.exe
    let marker = "ReShade_Setup_";
    let mut rest = html;
    while let Some(pos) = rest.find(marker) {
        rest = &rest[pos + marker.len()..];
        let ver: String = rest
            .chars()
            .take_while(|c| c.is_ascii_digit() || *c == '.')
            .collect();
        let after = &rest[ver.len()..];
        if ver.split('.').count() == 3 && after.starts_with("_Addon.exe") {
            return Some(ver);
        }
    }
    None
}

/// 独立更新 ReShade 到官网最新 Addon 正式版并替换 `payload\ReShade\ReShade64.dll`。
pub fn update_reshade_latest(report: Report) -> Result<ComponentUpdateOutcome, String> {
    report("正在查询 ReShade 官网最新版本…");
    let html = http_text("https://reshade.me")?;
    let version = parse_latest_reshade_version(&html)
        .ok_or_else(|| "无法从 reshade.me 解析最新 ReShade 版本号".to_string())?;
    let dst = paths::payload_dir().join("ReShade").join("ReShade64.dll");
    let baseline = crate::manifest::reshade_baseline();
    if is_reshade_up_to_date(&dst, &version, baseline.as_ref()) {
        return Ok(ComponentUpdateOutcome {
            version,
            dir: None,
            skipped: true,
        });
    }
    let asset_name = format!("ReShade_Setup_{version}_Addon.exe");
    let url = format!("https://reshade.me/downloads/{asset_name}");
    let dir = temp_dir("upd-reshade")?;
    let _guard = TempDirGuard(dir.clone());
    let setup = dir.join(&asset_name);
    download_direct(&url, &setup, &format!(" ReShade {version}"), report)?;
    report("正在提取 ReShade64.dll…");
    extract_reshade_dll(&setup, &dst)?;
    if let Some(parent) = dst.parent() {
        if let Ok(main_sha) = crate::verify::sha256_file(&dst) {
            let marker = ComponentVersionMarker {
                tag: version.clone(),
                asset: asset_name,
                archive_sha256: None,
                main_file_sha256: main_sha,
            };
            if let Err(err) = write_component_marker(parent, &marker) {
                crate::log::write(&format!("[fetch] 写入 ReShade 版本标记失败：{err}"));
            }
        }
    }
    Ok(ComponentUpdateOutcome {
        version,
        dir: None,
        skipped: false,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn count_files(dir: &Path) -> usize {
        let mut total = 0;
        if let Ok(entries) = fs::read_dir(dir) {
            for entry in entries.flatten() {
                let path = entry.path();
                if path.is_dir() {
                    total += count_files(&path);
                } else {
                    total += 1;
                }
            }
        }
        total
    }

    #[test]
    fn opti_filter_allows_fg_and_blocks_vk() {
        assert!(!is_opti_excluded("amd_fidelityfx_framegeneration_dx12.dll"));
        assert!(!is_opti_excluded("dlssg_to_fsr3_amd_is_better.dll"));
        assert!(!is_opti_excluded("fakenvapi.dll"));
        assert!(!is_opti_excluded("libxess_fg.dll"));
        assert!(!is_opti_excluded("nvngx_dlssg.dll"));
        assert!(is_opti_excluded("amd_fidelityfx_upscaler_vk.dll"));
        assert!(is_opti_excluded("amd_fidelityfx_framegeneration_vk.dll"));
        assert!(is_opti_excluded("setup_windows.bat"));
    }

    #[test]
    fn find_file_case_insensitive_nested_and_sorted() {
        let root = std::env::temp_dir()
            .join(format!("gfsr-xefg-find-test-{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        let dll_dir = root.join("custom").join("dlssg-to-xefg").join("dlssg");
        let lic_dir = root.join("custom").join("dlssg-to-xefg");
        let alt_dir = root.join("zz_alt");
        fs::create_dir_all(&dll_dir).unwrap();
        fs::create_dir_all(&alt_dir).unwrap();
        let expected_dll = dll_dir.join("dlssg_to_xefg_intel_is_better.dll");
        let expected_lic = lic_dir.join("LICENSE");
        fs::write(&expected_dll, b"dll").unwrap();
        fs::write(&expected_lic, b"mit").unwrap();
        fs::write(alt_dir.join("DLSSG_TO_XEFG_INTEL_IS_BETTER.DLL"), b"alt").unwrap();

        assert_eq!(
            find_file_case_insensitive(&root, XEFG_DLL_NAME),
            Some(expected_dll)
        );
        assert_eq!(
            find_file_case_insensitive(&root, "license"),
            Some(expected_lic)
        );
        assert_eq!(find_file_case_insensitive(&root, "missing.dll"), None);
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn xefg_runtime_missing_default_and_custom_dir() {
        let root = std::env::temp_dir()
            .join(format!("gfsr-xefg-missing-test-{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        let bridge_dir = root.join("Bridge");
        let opti_dir = root.join("OptiScaler");
        let default_xefg = xefg_dir(&bridge_dir);
        fs::create_dir_all(&default_xefg).unwrap();

        // 默认 XeFG 目录缺任一文件均判缺失
        assert!(xefg_runtime_missing(&bridge_dir));
        fs::write(default_xefg.join(XEFG_DLL_NAME), b"xefg").unwrap();
        assert!(xefg_runtime_missing(&bridge_dir));
        fs::write(default_xefg.join(XESS_FG_DLL_NAME), b"xess").unwrap();
        assert!(!xefg_runtime_missing(&bridge_dir));

        // 删掉默认目录文件，测试自定义相对 XeFgDllDir + 复用父级 OptiScaler\libxess_fg.dll
        let _ = fs::remove_dir_all(&default_xefg);
        let custom_dir = bridge_dir.join("MyXeFG");
        fs::create_dir_all(&custom_dir).unwrap();
        fs::write(
            bridge_dir.join("Dx11FsrBridge.ini"),
            "[Dx11FsrBridge]\nXeFgDllDir = MyXeFG\n",
        )
        .unwrap();
        fs::write(custom_dir.join(XEFG_DLL_NAME), b"xefg").unwrap();
        assert!(xefg_runtime_missing(&bridge_dir));

        fs::create_dir_all(&opti_dir).unwrap();
        fs::write(opti_dir.join(XESS_FG_DLL_NAME), b"xess").unwrap();
        assert!(!xefg_runtime_missing(&bridge_dir));

        // 删掉 OptiScaler 下的 libxess_fg.dll，改为自定义目录同目录放置
        let _ = fs::remove_file(opti_dir.join(XESS_FG_DLL_NAME));
        assert!(xefg_runtime_missing(&bridge_dir));
        fs::write(custom_dir.join(XESS_FG_DLL_NAME), b"xess").unwrap();
        assert!(!xefg_runtime_missing(&bridge_dir));

        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn copy_file_atomic_and_unique_temp_dir() {
        let d1 = temp_dir("uniq").unwrap();
        let d2 = temp_dir("uniq").unwrap();
        assert_ne!(d1, d2, "同进程连续 temp_dir 必须返回唯一路径");
        assert!(d1.is_dir() && d2.is_dir());

        let src = d1.join("sample.dll");
        let dst = d2.join("nested").join("sample.dll");
        fs::write(&src, b"payload-v1").unwrap();
        copy_file_atomic(&src, &dst).unwrap();
        assert_eq!(fs::read(&dst).unwrap(), b"payload-v1");

        // 覆盖已有目标且不残留 .tmp 文件
        fs::write(&src, b"payload-v2-longer").unwrap();
        copy_file_atomic(&src, &dst).unwrap();
        assert_eq!(fs::read(&dst).unwrap(), b"payload-v2-longer");

        // 源文件缺失时返回 Err 且不污染目标、不残留临时文件
        let missing = d1.join("does_not_exist.dll");
        assert!(copy_file_atomic(&missing, &dst).is_err());
        assert_eq!(fs::read(&dst).unwrap(), b"payload-v2-longer");

        let entries: Vec<_> = fs::read_dir(dst.parent().unwrap())
            .unwrap()
            .flatten()
            .map(|e| e.file_name().to_string_lossy().into_owned())
            .collect();
        assert_eq!(entries, vec!["sample.dll".to_string()]);

        let _ = fs::remove_dir_all(&d1);
        let _ = fs::remove_dir_all(&d2);
    }

    #[test]
    fn parse_reshade_version_from_html() {
        let html = r#"<a href="/downloads/ReShade_Setup_6.4.1_Addon.exe">Download</a>"#;
        assert_eq!(parse_latest_reshade_version(html).as_deref(), Some("6.4.1"));
        assert_eq!(parse_latest_reshade_version("no link"), None);
    }

    #[test]
    fn versions_equal_normalizes_and_rejects_empty() {
        assert!(versions_equal("v0.9.5", "0.9.5"));
        assert!(versions_equal(" V3.6.3 ", "3.6.3"));
        assert!(versions_equal("build-29", "BUILD-29"));
        assert!(!versions_equal("", "0.9.5"));
        assert!(!versions_equal("   ", ""));
        assert!(!versions_equal("v0.9.5", "v0.9.6"));
    }

    #[test]
    fn parse_file_version4_strict_and_trimmed() {
        assert_eq!(parse_file_version4("0.9.5.5"), Some((0, 9, 5, 5)));
        assert_eq!(parse_file_version4(" 2, 14, 16, 0 "), Some((2, 14, 16, 0)));
        assert_eq!(parse_file_version4("0.9.5"), None);
        assert_eq!(parse_file_version4("0.9.5.5.1"), None);
        assert_eq!(parse_file_version4("0.9..5"), None);
        assert_eq!(parse_file_version4("0.9.5.70000"), None);
        assert_eq!(parse_file_version4(""), None);
    }

    #[test]
    fn component_marker_roundtrip_overwrite_and_hash_drift() {
        let dir = temp_dir("marker").unwrap();
        let _guard = TempDirGuard(dir.clone());

        let m1 = ComponentVersionMarker {
            tag: "v1.0.0".to_string(),
            asset: "pkg-v1.7z".to_string(),
            archive_sha256: Some("AAAA".to_string()),
            main_file_sha256: "1111".to_string(),
        };
        write_component_marker(&dir, &m1).unwrap();
        assert_eq!(read_component_marker(&dir, "1111"), Some(m1.clone()));
        assert_eq!(read_component_marker(&dir, "1111".to_uppercase().as_str()), Some(m1));
        assert_eq!(read_component_marker(&dir, "2222"), None);
        assert_eq!(read_component_marker(&dir, ""), None);

        let m2 = ComponentVersionMarker {
            tag: "v1.1.0".to_string(),
            asset: "pkg-v1.1.7z".to_string(),
            archive_sha256: None,
            main_file_sha256: "abcd".to_string(),
        };
        write_component_marker(&dir, &m2).unwrap();
        assert_eq!(read_component_marker(&dir, "ABCD"), Some(m2));
        assert_eq!(read_component_marker(&dir, "1111"), None);

        // 不应残留任何 .tmp / .bak 文件
        let entries: Vec<_> = fs::read_dir(&dir)
            .unwrap()
            .flatten()
            .map(|e| e.file_name().to_string_lossy().into_owned())
            .collect();
        assert_eq!(entries, vec![COMP_VERSION_FILE.to_string()]);
    }

    #[test]
    fn fpsun_up_to_date_checks_remote_sha_marker_and_baseline() {
        let dir = temp_dir("fpsun-precheck").unwrap();
        let _guard = TempDirGuard(dir.clone());
        let exe = dir.join("unlockfps_nc.exe");

        let rel_with_sha = |tag: &str, sha: &str| Release {
            tag: tag.to_string(),
            name: "unlockfps_nc.exe".to_string(),
            url: String::new(),
            sha256: Some(sha.to_string()),
        };
        let rel_no_sha = |tag: &str| Release {
            tag: tag.to_string(),
            name: "unlockfps_nc.exe".to_string(),
            url: String::new(),
            sha256: None,
        };

        // 主文件缺失
        assert!(!is_fpsun_up_to_date(&exe, &rel_no_sha("v3.6.3"), None));

        fs::write(&exe, b"fpsun-bin").unwrap();
        let exe_sha = crate::verify::sha256_file(&exe).unwrap();

        // 远端有 SHA-256：直接比对本地哈希
        assert!(is_fpsun_up_to_date(&exe, &rel_with_sha("v9.9.9", &exe_sha.to_lowercase()), None));
        assert!(!is_fpsun_up_to_date(&exe, &rel_with_sha("v3.6.3", &"0".repeat(64)), None));

        // 远端无 SHA-256：走基线
        let base = crate::manifest::FpsUnlockManifest {
            tag: Some("v3.6.3".to_string()),
            asset: Some("unlockfps_nc.exe".to_string()),
            sha256: Some(exe_sha.clone()),
        };
        assert!(is_fpsun_up_to_date(&exe, &rel_no_sha("3.6.3"), Some(&base)));
        assert!(!is_fpsun_up_to_date(&exe, &rel_no_sha("3.6.4"), Some(&base)));

        // 写入有效 marker：远端无 SHA-256 时优先匹配 marker
        write_component_marker(
            &dir,
            &ComponentVersionMarker {
                tag: "v3.7.0".to_string(),
                asset: "unlockfps_nc.exe".to_string(),
                archive_sha256: None,
                main_file_sha256: exe_sha,
            },
        )
        .unwrap();
        assert!(is_fpsun_up_to_date(&exe, &rel_no_sha("3.7.0"), None));
        assert!(!is_fpsun_up_to_date(&exe, &rel_no_sha("3.7.1"), None));
    }

    #[test]
    fn optiscaler_up_to_date_covers_stable_nightly_sha_mismatch_and_nested_layout() {
        let dir = temp_dir("opti-precheck").unwrap();
        let _guard = TempDirGuard(dir.clone());
        let nested_dir = dir.join("OptiScaler");
        fs::create_dir_all(&nested_dir).unwrap();
        let dll = nested_dir.join("OptiScaler.dll");
        fs::write(&dll, b"fake-opti-dll").unwrap();
        assert_eq!(opti_main_dll(&dir), Some(dll.clone()));
        let dll_sha = crate::verify::sha256_file(&dll).unwrap();

        let make_rel = |tag: &str, name: &str, sha: Option<&str>| Release {
            tag: tag.to_string(),
            name: name.to_string(),
            url: String::new(),
            sha256: sha.map(|s| s.to_string()),
        };

        // 无 marker 且为 nightly：绝不跳过
        assert!(!is_optiscaler_up_to_date(
            &dir,
            true,
            &make_rel("nightly", "OptiScaler-nightly.7z", Some("AA")),
            None
        ));

        // 无 marker 且为 stable：基线 FileVersion 缺失或磁盘 DLL 非 PE（读不到版本）时绝不跳过
        let base_no_ver = crate::manifest::OptiScalerManifest {
            tag: Some("v0.9.5".to_string()),
            asset: Some("OptiScaler_0.9.5.7z".to_string()),
            archive_sha256: Some("AA".to_string()),
            file_version: None,
        };
        assert!(!is_optiscaler_up_to_date(
            &dir,
            false,
            &make_rel("v0.9.5", "OptiScaler_0.9.5.7z", Some("AA")),
            Some(&base_no_ver)
        ));

        // 借用系统 kernel32.dll 测试：
        // (1) 无 marker 时基线 FileVersion 不符必不跳过；
        // (2) 有有效 marker 但哈希不等时，即使基线 FileVersion/tag/asset 完全匹配也必须直接返回 false（NOTE-1）。
        let k32 = Path::new("C:\\Windows\\System32\\kernel32.dll");
        if k32.is_file() {
            let pe_dir = temp_dir("opti-pe").unwrap();
            let _pe_guard = TempDirGuard(pe_dir.clone());
            let pe_dll = pe_dir.join("OptiScaler.dll");
            fs::copy(k32, &pe_dll).unwrap();
            let wrong_ver = crate::manifest::OptiScalerManifest {
                tag: Some("v0.9.5".to_string()),
                asset: Some("OptiScaler_0.9.5.7z".to_string()),
                archive_sha256: Some("AA".to_string()),
                file_version: Some("0.9.5.5".to_string()),
            };
            assert!(!is_optiscaler_up_to_date(
                &pe_dir,
                false,
                &make_rel("v0.9.5", "OptiScaler_0.9.5.7z", Some("AA")),
                Some(&wrong_ver)
            ));

            let (a, b, c, d) = crate::verify::pe_file_version(&pe_dll).unwrap();
            let pe_ver_str = format!("{a}.{b}.{c}.{d}");
            let pe_sha = crate::verify::sha256_file(&pe_dll).unwrap();
            let base_matching_pe = crate::manifest::OptiScalerManifest {
                tag: Some("v0.9.5".to_string()),
                asset: Some("OptiScaler_0.9.5.7z".to_string()),
                archive_sha256: Some("AABB".to_string()),
                file_version: Some(pe_ver_str),
            };
            // 无 marker 时该基线确实能命中（证明下面 marker 拦截不是靠基线本身失败）
            assert!(is_optiscaler_up_to_date(
                &pe_dir,
                false,
                &make_rel("v0.9.5", "OptiScaler_0.9.5.7z", Some("AABB")),
                Some(&base_matching_pe)
            ));
            // 写入主文件哈希匹配、但 archive_sha256 不匹配的 marker → 必须直接返回 false，不回退 baseline
            write_component_marker(
                &pe_dir,
                &ComponentVersionMarker {
                    tag: "v0.9.5".to_string(),
                    asset: "OptiScaler_0.9.5.7z".to_string(),
                    archive_sha256: Some("DEAD".to_string()),
                    main_file_sha256: pe_sha,
                },
            )
            .unwrap();
            assert!(!is_optiscaler_up_to_date(
                &pe_dir,
                false,
                &make_rel("v0.9.5", "OptiScaler_0.9.5.7z", Some("AABB")),
                Some(&base_matching_pe)
            ));
        }

        // marker 存在（有 archive_sha256）：匹配则跳过，不匹配或单侧缺 sha256 保守返回 false
        write_component_marker(
            &dir,
            &ComponentVersionMarker {
                tag: "v0.9.5".to_string(),
                asset: "OptiScaler_0.9.5.7z".to_string(),
                archive_sha256: Some("AABB".to_string()),
                main_file_sha256: dll_sha.clone(),
            },
        )
        .unwrap();
        assert!(is_optiscaler_up_to_date(
            &dir,
            false,
            &make_rel("v0.9.5", "OptiScaler_0.9.5.7z", Some("aabb")),
            None
        ));
        assert!(!is_optiscaler_up_to_date(
            &dir,
            false,
            &make_rel("v0.9.5", "OptiScaler_0.9.5.7z", Some("CCDD")),
            None
        ));
        assert!(!is_optiscaler_up_to_date(
            &dir,
            false,
            &make_rel("v0.9.5", "OptiScaler_0.9.5.7z", None),
            None
        ));

        // marker 无 archive_sha256：nightly 保守返回 false；stable 严格校验 tag + asset
        write_component_marker(
            &dir,
            &ComponentVersionMarker {
                tag: "v0.9.5".to_string(),
                asset: "OptiScaler_0.9.5-a.7z".to_string(),
                archive_sha256: None,
                main_file_sha256: dll_sha,
            },
        )
        .unwrap();
        assert!(!is_optiscaler_up_to_date(
            &dir,
            true,
            &make_rel("v0.9.5", "OptiScaler_0.9.5-a.7z", None),
            None
        ));
        assert!(is_optiscaler_up_to_date(
            &dir,
            false,
            &make_rel("0.9.5", "optiscaler_0.9.5-a.7z", None),
            None
        ));
        // 同 tag 不同 asset 不误跳过
        assert!(!is_optiscaler_up_to_date(
            &dir,
            false,
            &make_rel("0.9.5", "OptiScaler_0.9.5-b.7z", None),
            None
        ));
        // 单侧远端有 sha256 不误跳过
        assert!(!is_optiscaler_up_to_date(
            &dir,
            false,
            &make_rel("0.9.5", "OptiScaler_0.9.5-a.7z", Some("EE")),
            None
        ));
    }

    #[test]
    fn reshade_up_to_date_no_pe_fallback_for_corrupt_or_non_addon() {
        let dir = temp_dir("reshade-precheck").unwrap();
        let _guard = TempDirGuard(dir.clone());
        let dll = dir.join("ReShade64.dll");

        assert!(!is_reshade_up_to_date(&dll, "6.9.1", None));

        // 模拟损坏或非 Addon 的同版本 DLL：即使远端版本等于基线版本，只要哈希不等且无 marker 就必不跳过
        fs::write(&dll, b"corrupt-or-non-addon-reshade").unwrap();
        let dll_sha = crate::verify::sha256_file(&dll).unwrap();
        let base_mismatch = crate::manifest::Reshade {
            version: Some("6.9.1".to_string()),
            setup_url: None,
            setup_sha256: None,
            dll_sha256: Some("0".repeat(64)),
            dll_version: Some("6.9.1.2251".to_string()),
        };
        assert!(!is_reshade_up_to_date(&dll, "6.9.1", Some(&base_mismatch)));

        // 基线哈希与版本同时匹配才跳过
        let base_match = crate::manifest::Reshade {
            version: Some("6.9.1".to_string()),
            setup_url: None,
            setup_sha256: None,
            dll_sha256: Some(dll_sha.to_lowercase()),
            dll_version: Some("6.9.1.2251".to_string()),
        };
        assert!(is_reshade_up_to_date(&dll, "v6.9.1", Some(&base_match)));
        assert!(!is_reshade_up_to_date(&dll, "6.9.2", Some(&base_match)));

        // 有效 marker 匹配远端版本时跳过；文件被替换（哈希漂移）后失效
        write_component_marker(
            &dir,
            &ComponentVersionMarker {
                tag: "6.9.2".to_string(),
                asset: "ReShade_Setup_6.9.2_Addon.exe".to_string(),
                archive_sha256: None,
                main_file_sha256: dll_sha,
            },
        )
        .unwrap();
        assert!(is_reshade_up_to_date(&dll, "6.9.2", None));
        fs::write(&dll, b"replaced-dll").unwrap();
        assert!(!is_reshade_up_to_date(&dll, "6.9.2", None));
    }

    #[test]
    fn print_system_proxy() {
        let proxy = system_proxy();
        println!("[proxy] server={:?} bypass={:?}", proxy.server, proxy.bypass);
        println!("[proxy] github → {:?}", proxy_for("https://github.com/x"));
        println!("[proxy] local → {:?}", proxy_for("http://127.0.0.1:9222/json"));
    }

    /// 用 env GFSR_TEST_URL 指向一个 URL，验证下载链路。
    #[test]
    fn download_probe() {
        let Ok(url) = std::env::var("GFSR_TEST_URL") else {
            return;
        };
        let dest = std::env::temp_dir().join("gfsr-download-probe.bin");
        let _ = fs::remove_file(&dest);
        let report = |text: &str| println!("[probe] {text}");
        let started = Instant::now();
        let size = download_direct(&url, &dest, " probe", &report).unwrap();
        println!(
            "[probe] 完成 {} 用时 {:.1}s（{}/s）",
            human(size),
            started.elapsed().as_secs_f64(),
            human((size as f64 / started.elapsed().as_secs_f64().max(0.05)) as u64)
        );
        assert!(size > 1024);
        let _ = fs::remove_file(&dest);
    }

    /// 用 env GFSR_TEST_DLSS=1 打开：验证 NVIDIA DLSS 运行时的获取链路。
    #[test]
    fn dlss_probe() {
        if std::env::var("GFSR_TEST_DLSS").is_err() {
            return;
        }
        let out = std::env::temp_dir().join("gfsr-dlss-test");
        let _ = fs::remove_dir_all(&out);
        fs::create_dir_all(&out).unwrap();
        let dest = out.join("nvngx_dlss.dll");
        let report = |text: &str| println!("[dlss] {text}");
        let started = Instant::now();
        let source = fetch_dlss(&dest, &report).unwrap();
        let size = fs::metadata(&dest).unwrap().len();
        println!(
            "[dlss] 来源 {source}，{} 用时 {:.1}s",
            human(size),
            started.elapsed().as_secs_f64()
        );
        assert!(size > 1024 * 1024, "nvngx_dlss.dll 太小：{size}");
        let _ = fs::remove_dir_all(&out);
    }

    /// 用 env GFSR_TEST_7Z 指向一个真实的 7z 包，验证 7z 解压链路。
    #[test]
    fn decompress_local_7z() {
        let Ok(path) = std::env::var("GFSR_TEST_7Z") else {
            return;
        };
        let out = std::env::temp_dir().join("gfsr-7z-test");
        let _ = fs::remove_dir_all(&out);
        fs::create_dir_all(&out).unwrap();
        let started = Instant::now();
        extract_archive(Path::new(&path), &out).unwrap();
        let files = count_files(&out);
        println!("[7z] {} 个文件，用时 {:.1}s", files, started.elapsed().as_secs_f64());
        assert!(files > 5, "解压出的文件太少：{files}");
        let _ = fs::remove_dir_all(&out);
    }
}
