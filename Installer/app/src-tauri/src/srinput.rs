//! 主页「超分输入类型」与「帧生成输入类型」：直接镜像已安装那份 `Dx11FsrBridge.ini` 的
//! `FbUpscale` / `FbUpscaleBackend` 与 `FbFrameGen` / `FbFrameGenBackend`。
//!
//! 判据完全跟随桥（`Dx11FsrBridge.cpp`）：
//! - 超分：四档 `off` / `auto` / `native` / `ngx`（界面显示 `Off` / `Auto` / `FFX` / `NVNGX`，默认 `auto`）；
//!   `off` 写 `FbUpscale=0`，其余写 `FbUpscale=1` + `FbUpscaleBackend=<value>`。
//! - 帧生成：五档 `off` / `auto` / `native` / `ngx` / `xefg`（界面显示 `Off` / `Auto` / `FFX` / `NVNGX` / `XeFG`，默认 `off`）；
//!   `off` 写 `FbFrameGen=0`，其余写 `FbFrameGen=1` + `FbFrameGenBackend=<value>`。

use std::path::{Path, PathBuf};

use crate::gpu;
use crate::ini;
use crate::pkg;
use crate::settings::Settings;

const SECTION: &str = "Dx11FsrBridge";
const KEY_UPSCALE: &str = "FbUpscale";
const KEY_UPSCALE_BACKEND: &str = "FbUpscaleBackend";
const KEY_FG: &str = "FbFrameGen";
const KEY_FG_BACKEND: &str = "FbFrameGenBackend";

/// 超分四档取值，顺序即界面顺序：Off / Auto / FFX / NVNGX。
pub const SR_VALUES: [&str; 4] = ["off", "auto", "native", "ngx"];

/// 帧生成五档取值，顺序即界面顺序：Off / Auto / FFX / NVNGX / XeFG。
pub const FG_VALUES: [&str; 5] = ["off", "auto", "native", "ngx", "xefg"];

/// 已安装那份 `Dx11FsrBridge.ini`：桥没装（或版本目录里没有这份 ini）就返回 None。
pub fn ini_path(settings: &Settings) -> Option<PathBuf> {
    let version = pkg::resolve("bridge", settings)?;
    let path = version.path.join("Dx11FsrBridge.ini");
    path.is_file().then_some(path)
}

fn is_bool_off(raw: &str) -> bool {
    matches!(
        raw.trim().to_ascii_lowercase().as_str(),
        "0" | "false" | "off" | "no"
    )
}

fn is_bool_on(raw: &str) -> bool {
    matches!(
        raw.trim().to_ascii_lowercase().as_str(),
        "1" | "true" | "on" | "yes"
    )
}

fn read_upscale_backend_from(path: &Path) -> String {
    match ini::get(path, SECTION, KEY_UPSCALE_BACKEND)
        .map(|v| v.trim().to_ascii_lowercase())
        .as_deref()
    {
        Some("auto") => "auto".to_string(),
        Some("native") => "native".to_string(),
        Some("ngx") => "ngx".to_string(),
        Some(_) => "native".to_string(),
        None => "auto".to_string(),
    }
}

fn read_sr_from(path: &Path) -> String {
    if let Some(en) = ini::get(path, SECTION, KEY_UPSCALE) {
        if is_bool_off(&en) {
            return "off".to_string();
        }
    }
    read_upscale_backend_from(path)
}

fn read_fg_from(path: &Path) -> String {
    let enabled = ini::get(path, SECTION, KEY_FG)
        .map(|v| is_bool_on(&v))
        .unwrap_or(false);
    if !enabled {
        return "off".to_string();
    }
    match ini::get(path, SECTION, KEY_FG_BACKEND)
        .map(|v| v.trim().to_ascii_lowercase())
        .as_deref()
    {
        Some("auto") => "auto".to_string(),
        Some("native") => "native".to_string(),
        Some("ngx") => "ngx".to_string(),
        Some("xefg") => "xefg".to_string(),
        Some(_) | None => "auto".to_string(),
    }
}

/// 桥实际解析到的 `FbUpscaleBackend`（与 `Dx11FsrBridge.cpp` 一致，独立于 `FbUpscale=0/1`，缺键默认 `auto`）。
fn effective_upscale_backend(settings: &Settings) -> String {
    match ini_path(settings) {
        Some(path) => read_upscale_backend_from(&path),
        None => "auto".to_string(),
    }
}

/// 桥实际会用的超分模式：默认 `auto`；`FbUpscale=0` 时返回 `off`。
pub fn effective(settings: &Settings) -> String {
    match ini_path(settings) {
        Some(path) => read_sr_from(&path),
        None => "auto".to_string(),
    }
}

/// 桥实际会用的帧生成模式：默认 `off`；`FbFrameGen=1` 时跟随 `FbFrameGenBackend`。
pub fn effective_fg(settings: &Settings) -> String {
    match ini_path(settings) {
        Some(path) => read_fg_from(&path),
        None => "off".to_string(),
    }
}

/// `Dx11FsrBridge.cpp` 中 `ffx::backend() == BackendKind::Ngx` 的等价判定：
/// 仅依赖 `FbUpscaleBackend`（`ngx` 或 `auto && rtx`）。
fn upscale_backend_is_ngx(upscale_backend: &str, rtx: bool) -> bool {
    upscale_backend == "ngx" || (upscale_backend == "auto" && rtx)
}

/// 对齐 `Dx11FsrBridge.cpp::fg_wants_ngx()`：`FG=ngx`，或 `FG=auto` 且 `ffx::backend()==Ngx`。
fn fg_wants_ngx_for(upscale_backend: &str, fg: &str, rtx: bool) -> bool {
    fg == "ngx" || (fg == "auto" && upscale_backend_is_ngx(upscale_backend, rtx))
}

fn uses_ngx_for(sr: &str, upscale_backend: &str, fg: &str, rtx: bool) -> bool {
    sr == "ngx" || (sr == "auto" && rtx) || fg_wants_ngx_for(upscale_backend, fg, rtx)
}

fn needs_streamline_fg_for(upscale_backend: &str, fg: &str, rtx: bool, has_opti: bool) -> bool {
    if !fg_wants_ngx_for(upscale_backend, fg, rtx) {
        return false;
    }
    // 非 RTX 且未勾选 OptiScaler 时，单桥无法运行原生 DLSS-G，避免白下 230MB Streamline。
    rtx || has_opti
}

/// 桥会不会走 NGX：超分走 NGX，或帧生成按 `Dx11FsrBridge.cpp::fg_wants_ngx()` 走 NGX。
/// 用来决定「只装桥」时要不要把 `nvngx_dlss.dll` 也补齐；`fg == "xefg"` 时不会误判为需要 NGX。
pub fn uses_ngx(settings: &Settings) -> bool {
    uses_ngx_for(
        &effective(settings),
        &effective_upscale_backend(settings),
        &effective_fg(settings),
        gpu::has_rtx(),
    )
}

/// 帧生成是否显式走 XeFG。
pub fn uses_xefg(settings: &Settings) -> bool {
    effective_fg(settings) == "xefg"
}

/// 帧生成是否需要 NVIDIA Streamline 运行时：
/// - 跟随 `Dx11FsrBridge.cpp::fg_wants_ngx()`（`FG=ngx`，或 `FG=auto` 且 `FbUpscaleBackend` 落位 NGX）；
/// - 非 RTX 且未勾选 OptiScaler 时不触发下载。
pub fn needs_streamline_fg(settings: &Settings) -> bool {
    let has_opti = settings.selected.iter().any(|id| id == "opti");
    needs_streamline_fg_for(
        &effective_upscale_backend(settings),
        &effective_fg(settings),
        gpu::has_rtx(),
        has_opti,
    )
}

fn write_sr_to(path: &Path, value: &str) -> Result<(), String> {
    if !SR_VALUES.contains(&value) {
        return Err(format!("不支持的超分输入类型：{value}"));
    }
    if value == "off" {
        ini::set(path, SECTION, KEY_UPSCALE, "0")
            .map_err(|e| format!("写入 Dx11FsrBridge.ini 失败：{e}"))?;
        return Ok(());
    }
    ini::set(path, SECTION, KEY_UPSCALE, "1")
        .map_err(|e| format!("写入 Dx11FsrBridge.ini 失败：{e}"))?;
    ini::set(path, SECTION, KEY_UPSCALE_BACKEND, value)
        .map_err(|e| format!("写入 Dx11FsrBridge.ini 失败：{e}"))
}

fn write_fg_to(path: &Path, value: &str) -> Result<(), String> {
    if !FG_VALUES.contains(&value) {
        return Err(format!("不支持的帧生成输入类型：{value}"));
    }
    if value == "off" {
        ini::set(path, SECTION, KEY_FG, "0")
            .map_err(|e| format!("写入 Dx11FsrBridge.ini 失败：{e}"))?;
        return Ok(());
    }
    ini::set(path, SECTION, KEY_FG, "1")
        .map_err(|e| format!("写入 Dx11FsrBridge.ini 失败：{e}"))?;
    ini::set(path, SECTION, KEY_FG_BACKEND, value)
        .map_err(|e| format!("写入 Dx11FsrBridge.ini 失败：{e}"))
}

/// 写用户选的超分开关与后端。
pub fn write(settings: &Settings, value: &str) -> Result<(), String> {
    if !SR_VALUES.contains(&value) {
        return Err(format!("不支持的超分输入类型：{value}"));
    }
    let path = ini_path(settings)
        .ok_or_else(|| "还没装 Dx11FsrBridge：找不到 Dx11FsrBridge.ini".to_string())?;
    write_sr_to(&path, value)
}

/// 写用户选的帧生成开关与后端。
pub fn write_fg(settings: &Settings, value: &str) -> Result<(), String> {
    if !FG_VALUES.contains(&value) {
        return Err(format!("不支持的帧生成输入类型：{value}"));
    }
    let path = ini_path(settings)
        .ok_or_else(|| "还没装 Dx11FsrBridge：找不到 Dx11FsrBridge.ini".to_string())?;
    write_fg_to(&path, value)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::fs;

    fn temp_ini(name: &str, content: &str) -> PathBuf {
        let dir = std::env::temp_dir().join(format!("fsr_srinput_test_{name}_{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        let p = dir.join("Dx11FsrBridge.ini");
        fs::write(&p, content).unwrap();
        p
    }

    #[test]
    fn sr_defaults_and_roundtrip() {
        let p = temp_ini("sr", "[Dx11FsrBridge]\nFbUpscale=1\nFbUpscaleBackend=auto\n");
        assert_eq!(read_sr_from(&p), "auto");
        write_sr_to(&p, "off").unwrap();
        assert_eq!(read_sr_from(&p), "off");
        assert_eq!(ini::get(&p, SECTION, KEY_UPSCALE).as_deref(), Some("0"));
        assert_eq!(ini::get(&p, SECTION, KEY_UPSCALE_BACKEND).as_deref(), Some("auto"));

        write_sr_to(&p, "ngx").unwrap();
        assert_eq!(read_sr_from(&p), "ngx");
        assert_eq!(ini::get(&p, SECTION, KEY_UPSCALE).as_deref(), Some("1"));
        assert_eq!(ini::get(&p, SECTION, KEY_UPSCALE_BACKEND).as_deref(), Some("ngx"));

        write_sr_to(&p, "native").unwrap();
        assert_eq!(read_sr_from(&p), "native");
        assert!(write_sr_to(&p, "xefg").is_err(), "超分输入不允许 xefg");
        assert!(write_sr_to(&p, "invalid").is_err());
        let _ = fs::remove_dir_all(p.parent().unwrap());
    }

    #[test]
    fn fg_defaults_and_roundtrip() {
        let p = temp_ini("fg", "[Dx11FsrBridge]\n");
        assert_eq!(read_fg_from(&p), "off");

        write_fg_to(&p, "auto").unwrap();
        assert_eq!(read_fg_from(&p), "auto");
        assert_eq!(ini::get(&p, SECTION, KEY_FG).as_deref(), Some("1"));
        assert_eq!(ini::get(&p, SECTION, KEY_FG_BACKEND).as_deref(), Some("auto"));

        write_fg_to(&p, "native").unwrap();
        assert_eq!(read_fg_from(&p), "native");
        write_fg_to(&p, "ngx").unwrap();
        assert_eq!(read_fg_from(&p), "ngx");
        write_fg_to(&p, "xefg").unwrap();
        assert_eq!(read_fg_from(&p), "xefg");
        assert_eq!(ini::get(&p, SECTION, KEY_FG).as_deref(), Some("1"));
        assert_eq!(ini::get(&p, SECTION, KEY_FG_BACKEND).as_deref(), Some("xefg"));

        write_fg_to(&p, "off").unwrap();
        assert_eq!(read_fg_from(&p), "off");
        assert_eq!(ini::get(&p, SECTION, KEY_FG).as_deref(), Some("0"));
        assert_eq!(ini::get(&p, SECTION, KEY_FG_BACKEND).as_deref(), Some("xefg"));
        assert!(write_fg_to(&p, "invalid").is_err());
        let _ = fs::remove_dir_all(p.parent().unwrap());
    }

    #[test]
    fn case_insensitive_read_and_backend_predicates() {
        let p = temp_ini(
            "case",
            "[Dx11FsrBridge]\nFbUpscale=1\nFbUpscaleBackend=  NGX \nFbFrameGen=1\nFbFrameGenBackend= XeFG \n",
        );
        assert_eq!(read_sr_from(&p), "ngx");
        assert_eq!(read_fg_from(&p), "xefg");
        let _ = fs::remove_dir_all(p.parent().unwrap());

        // xefg 帧生成不会把非 NGX 超分误判为 uses_ngx
        assert!(!uses_ngx_for("off", "auto", "xefg", true));
        assert!(!uses_ngx_for("native", "native", "xefg", true));
        assert!(!uses_ngx_for("auto", "auto", "xefg", false));
        assert!(uses_ngx_for("auto", "auto", "xefg", true));
        assert!(uses_ngx_for("ngx", "ngx", "xefg", false));

        // FG=auto 对齐 Dx11FsrBridge.cpp::fg_wants_ngx()：跟随 FbUpscaleBackend
        assert!(!uses_ngx_for("native", "native", "auto", true));
        assert!(!needs_streamline_fg_for("native", "auto", true, false));
        assert!(!needs_streamline_fg_for("native", "auto", true, true));
        assert!(uses_ngx_for("off", "auto", "auto", true));
        assert!(needs_streamline_fg_for("auto", "auto", true, false));
        assert!(!uses_ngx_for("off", "native", "auto", true));
        assert!(!needs_streamline_fg_for("native", "auto", true, false));
        assert!(needs_streamline_fg_for("ngx", "auto", true, false));
        assert!(!needs_streamline_fg_for("ngx", "auto", false, false));
        assert!(needs_streamline_fg_for("ngx", "auto", false, true));

        // Streamline 运行时分流：off / native / xefg 永不触发；非 RTX 无 OptiScaler 不为 FG=ngx 白下
        assert!(!needs_streamline_fg_for("auto", "off", true, true));
        assert!(!needs_streamline_fg_for("auto", "native", true, true));
        assert!(!needs_streamline_fg_for("auto", "xefg", true, true));
        assert!(!needs_streamline_fg_for("auto", "auto", false, true));
        assert!(needs_streamline_fg_for("auto", "auto", true, false));
        assert!(!needs_streamline_fg_for("native", "ngx", false, false));
        assert!(needs_streamline_fg_for("native", "ngx", false, true));
        assert!(needs_streamline_fg_for("native", "ngx", true, false));
    }
}
