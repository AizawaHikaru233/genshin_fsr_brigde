//! 「插件配置 → 渲染精度档位」：镜像已安装那份 `Dx11FsrBridge.ini` 的
//! `RenderScaleMenu`（渲染精度菜单总开关）、`RenderScaleCapUnlock`（解除 >2K 显示器 1.0 上限）
//! 与 `RenderScaleScales`（RenderScaleMenu=1 时的 9 槽自定义渲染精度，范围 [0.2, 2.0]）。
//!
//! 解析/格式化规则与桥（`RenderScaleMenu.cpp` 的 `parse_render_scale_scales` /
//! `format_render_scale_label`）保持完全一致：逗号分隔、恰好 9 项、四舍五入到 3 位小数、
//! 去尾零但至少保留 1 位小数（"1.0" / "1.25" / "0.333"）。

use std::path::PathBuf;

use crate::ini;
use crate::settings::Settings;
use crate::srinput;

const SECTION: &str = "Dx11FsrBridge";
const KEY_MENU: &str = "RenderScaleMenu";
const KEY_CAP_UNLOCK: &str = "RenderScaleCapUnlock";
const KEY_SCALES: &str = "RenderScaleScales";

/// 与桥头文件 `k_default_render_scales` 逐项一致（改这里必须同步改 C++ 与 package.ini / Deploy-Bridge.ps1）。
pub const DEFAULT_SCALES: [f32; 9] = [0.5, 0.6, 0.7, 0.8, 0.9, 1.0, 1.2, 1.5, 2.0];
pub const MIN_SCALE: f32 = 0.2;
pub const MAX_SCALE: f32 = 2.0;

/// 槽位对应游戏原生 9 档标签（仅用于 UI 提示，不参与写盘）。
pub const NATIVE_LABELS: [&str; 9] = ["原 0.6", "原 0.8", "原 0.9", "原 1.0", "原 1.1", "原 1.2", "原 1.3", "原 1.4", "原 1.5"];

fn ini_path(settings: &Settings) -> Option<PathBuf> {
    srinput::ini_path(settings)
}

/// 与桥 `format_render_scale_label` 完全一致的格式化：3 位小数舍入、去尾零、至少 1 位小数。
pub fn format_scale(value: f32) -> String {
    if !value.is_finite() {
        return "0.0".to_string();
    }
    let milli = (value as f64 * 1000.0).round() as i64;
    let whole = milli / 1000;
    let frac = (milli % 1000).abs();
    if frac == 0 {
        return format!("{}.0", whole);
    }
    let mut digits = format!("{:03}", frac);
    while digits.len() > 1 && digits.ends_with('0') {
        digits.pop();
    }
    format!("{}.{}", whole, digits)
}

/// 与桥 `parse_render_scale_scales` 完全一致的解析：恰好 9 项、8 个逗号、每项有限且在 [0.2, 2.0]。
pub fn parse_scales(raw: &str) -> Result<[f32; 9], String> {
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        return Err("留空或为空".to_string());
    }
    let parts: Vec<&str> = raw.split(',').collect();
    if parts.len() != 9 {
        return Err(format!("需要恰好 9 项，实际 {} 项", parts.len()));
    }
    let mut out = [0.0f32; 9];
    for (idx, part) in parts.iter().enumerate() {
        let token = part.trim();
        if token.is_empty() {
            return Err(format!("第 {} 项为空", idx + 1));
        }
        let value: f32 = token
            .parse()
            .map_err(|_| format!("第 {} 项不是数字：{}", idx + 1, token))?;
        if !value.is_finite() || value < MIN_SCALE || value > MAX_SCALE {
            return Err(format!(
                "第 {} 项 {} 超出范围 {}–{}",
                idx + 1,
                token,
                MIN_SCALE,
                MAX_SCALE
            ));
        }
        out[idx] = value;
    }
    Ok(out)
}

pub fn format_scales(scales: &[f32; 9]) -> String {
    scales
        .iter()
        .map(|v| format_scale(*v))
        .collect::<Vec<_>>()
        .join(",")
}

pub fn is_default(scales: &[f32; 9]) -> bool {
    scales
        .iter()
        .zip(DEFAULT_SCALES.iter())
        .all(|(a, b)| (a - b).abs() < 1e-5)
}

fn parse_bool_ini(value: Option<String>, default: bool) -> bool {
    match value.as_deref().map(|s| s.trim()) {
        Some("0") | Some("false") | Some("False") => false,
        Some("1") | Some("true") | Some("True") => true,
        _ => default,
    }
}

/// 读取当前安装的 Bridge ini 里的渲染精度配置（供 `post_state` 回给前端）。
pub fn read(settings: &Settings) -> serde_json::Value {
    let path = ini_path(settings);
    let available = path.is_some();
    let menu_enabled = path
        .as_ref()
        .map(|p| parse_bool_ini(ini::get(p, SECTION, KEY_MENU), true))
        .unwrap_or(true);
    let cap_unlock = path
        .as_ref()
        .map(|p| parse_bool_ini(ini::get(p, SECTION, KEY_CAP_UNLOCK), true))
        .unwrap_or(true);
    let scales = path
        .as_ref()
        .and_then(|p| ini::get(p, SECTION, KEY_SCALES))
        .and_then(|raw| parse_scales(&raw).ok())
        .unwrap_or(DEFAULT_SCALES);
    serde_json::json!({
        "available": available,
        "menuEnabled": menu_enabled,
        "capUnlock": cap_unlock,
        "scales": scales.iter().map(|v| format_scale(*v)).collect::<Vec<_>>(),
        "defaults": DEFAULT_SCALES.iter().map(|v| format_scale(*v)).collect::<Vec<_>>(),
        "isDefault": is_default(&scales),
        "nativeLabels": NATIVE_LABELS,
    })
}

fn require_ini(settings: &Settings) -> Result<PathBuf, String> {
    ini_path(settings).ok_or_else(|| "还没装 Dx11FsrBridge：找不到 Dx11FsrBridge.ini".to_string())
}

pub fn write_menu_enabled(settings: &Settings, enabled: bool) -> Result<(), String> {
    let path = require_ini(settings)?;
    ini::set(&path, SECTION, KEY_MENU, if enabled { "1" } else { "0" })
        .map_err(|e| format!("写入 Dx11FsrBridge.ini 失败：{e}"))
}

pub fn write_cap_unlock(settings: &Settings, enabled: bool) -> Result<(), String> {
    let path = require_ini(settings)?;
    ini::set(&path, SECTION, KEY_CAP_UNLOCK, if enabled { "1" } else { "0" })
        .map_err(|e| format!("写入 Dx11FsrBridge.ini 失败：{e}"))
}

pub fn write_scales(settings: &Settings, scales: &[f32; 9]) -> Result<(), String> {
    for (idx, value) in scales.iter().enumerate() {
        if !value.is_finite() || *value < MIN_SCALE || *value > MAX_SCALE {
            return Err(format!(
                "第 {} 档 {} 超出范围 {}–{}",
                idx + 1,
                value,
                MIN_SCALE,
                MAX_SCALE
            ));
        }
    }
    let path = require_ini(settings)?;
    ini::set(&path, SECTION, KEY_SCALES, &format_scales(scales))
        .map_err(|e| format!("写入 Dx11FsrBridge.ini 失败：{e}"))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn format_scale_matches_bridge_rule() {
        assert_eq!(format_scale(1.0), "1.0");
        assert_eq!(format_scale(1.25), "1.25");
        assert_eq!(format_scale(0.333), "0.333");
        assert_eq!(format_scale(0.2), "0.2");
        assert_eq!(format_scale(2.0), "2.0");
        assert_eq!(format_scale(0.9999), "1.0");
    }

    #[test]
    fn parse_default_and_boundaries() {
        let parsed = parse_scales("0.5,0.6,0.7,0.8,0.9,1.0,1.2,1.5,2.0").unwrap();
        assert!(is_default(&parsed));
        let edges = parse_scales("0.2, 0.3, 0.4, 0.5, 1.0, 1.5, 1.8, 1.95, 2.0").unwrap();
        assert_eq!(edges[0], 0.2);
        assert_eq!(edges[8], 2.0);
        assert_eq!(format_scales(&edges), "0.2,0.3,0.4,0.5,1.0,1.5,1.8,1.95,2.0");
    }

    #[test]
    fn parse_rejects_invalid() {
        assert!(parse_scales("").is_err());
        assert!(parse_scales("0.19,0.5,0.6,0.7,0.8,0.9,1.0,1.2,1.5").is_err());
        assert!(parse_scales("0.5,0.6,0.7,0.8,0.9,1.0,1.2,1.5,2.01").is_err());
        assert!(parse_scales("0.5,0.6,0.7,0.8,0.9,1.0,1.2,1.5").is_err());
        assert!(parse_scales("0.5,0.6,0.7,0.8,0.9,1.0,1.2,1.5,1.6,1.7").is_err());
        assert!(parse_scales("0.5,0.6,0.7,0.8,0.9,1.0,1.2,abc,1.5").is_err());
        assert!(parse_scales("0.5,0.6,0.7,0.8,0.9,1.0,1.2,NaN,1.5").is_err());
        assert!(parse_scales("0.5,0.6,0.7,0.8,0.9,1.0,1.2,1.5,").is_err());
    }
}
