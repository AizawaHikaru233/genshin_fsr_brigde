//! 主页「超分输入类型」与「帧生成输入类型」：直接镜像已安装那份 `Dx11FsrBridge.ini` 的
//! `FbUpscale` / `FbUpscaleBackend` 与 `FbFrameGen` / `FbFrameGenBackend`。
//!
//! 判据完全跟随桥（`Dx11FsrBridge.cpp`）：
//! - 超分：四档 `off` / `auto` / `native` / `ngx`（界面显示 `Off` / `Auto` / `FFX` / `NVNGX`，默认 `auto`）；
//!   `off` 写 `FbUpscale=0`，其余写 `FbUpscale=1` + `FbUpscaleBackend=<value>`。
//! - 帧生成：四档 `off` / `auto` / `native` / `ngx`（界面显示 `Off` / `Auto` / `FFX` / `NVNGX`，默认 `off`）；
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

/// 界面与后端共用的四档取值，顺序即界面顺序：Off / Auto / FFX / NVNGX。
pub const VALUES: [&str; 4] = ["off", "auto", "native", "ngx"];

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

fn read_sr_from(path: &Path) -> String {
    if let Some(en) = ini::get(path, SECTION, KEY_UPSCALE) {
        if is_bool_off(&en) {
            return "off".to_string();
        }
    }
    match ini::get(path, SECTION, KEY_UPSCALE_BACKEND).as_deref() {
        Some("auto") => "auto".to_string(),
        Some("native") => "native".to_string(),
        Some("ngx") => "ngx".to_string(),
        Some(_) => "native".to_string(),
        None => "auto".to_string(),
    }
}

fn read_fg_from(path: &Path) -> String {
    let enabled = ini::get(path, SECTION, KEY_FG)
        .map(|v| is_bool_on(&v))
        .unwrap_or(false);
    if !enabled {
        return "off".to_string();
    }
    match ini::get(path, SECTION, KEY_FG_BACKEND).as_deref() {
        Some("auto") => "auto".to_string(),
        Some("native") => "native".to_string(),
        Some("ngx") => "ngx".to_string(),
        Some(_) | None => "auto".to_string(),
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

/// 桥会不会走 NGX：超分或帧生成显式选 `ngx`，或选 `auto` 且当前显卡支持 RTX。
/// 用来决定「只装桥」时要不要把 `nvngx_dlss.dll` 也补齐。
pub fn uses_ngx(settings: &Settings) -> bool {
    let sr = effective(settings);
    let fg = effective_fg(settings);
    let rtx = gpu::has_rtx();
    sr == "ngx" || fg == "ngx" || ((sr == "auto" || fg == "auto") && rtx)
}

fn write_sr_to(path: &Path, value: &str) -> Result<(), String> {
    if !VALUES.contains(&value) {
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
    if !VALUES.contains(&value) {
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
    if !VALUES.contains(&value) {
        return Err(format!("不支持的超分输入类型：{value}"));
    }
    let path = ini_path(settings)
        .ok_or_else(|| "还没装 Dx11FsrBridge：找不到 Dx11FsrBridge.ini".to_string())?;
    write_sr_to(&path, value)
}

/// 写用户选的帧生成开关与后端。
pub fn write_fg(settings: &Settings, value: &str) -> Result<(), String> {
    if !VALUES.contains(&value) {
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

        write_fg_to(&p, "off").unwrap();
        assert_eq!(read_fg_from(&p), "off");
        assert_eq!(ini::get(&p, SECTION, KEY_FG).as_deref(), Some("0"));
        assert_eq!(ini::get(&p, SECTION, KEY_FG_BACKEND).as_deref(), Some("ngx"));
        assert!(write_fg_to(&p, "invalid").is_err());
        let _ = fs::remove_dir_all(p.parent().unwrap());
    }
}
