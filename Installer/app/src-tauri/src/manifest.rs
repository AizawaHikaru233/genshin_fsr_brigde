//! 包内固定版本清单 ``upstream-versions.json``：下载物校验的**唯一期望值来源**。
//!
//! 清单随包发布（包根，与 ``Package-Version.txt`` 同级）。清单缺失或字段缺失时
//! 一律**失败关闭**——宁可让用户手动补文件，也不静默接受未校验的下载。

use std::path::PathBuf;

use serde::Deserialize;

use crate::paths;

#[derive(Deserialize, Default, Debug)]
pub struct Manifest {
    pub dlss: Option<Dlss>,
    pub reshade: Option<Reshade>,
    pub xefg: Option<Xefg>,
    #[serde(default)]
    pub optiscaler: Option<OptiScalerManifest>,
    #[serde(default)]
    pub fpsunlock: Option<FpsUnlockManifest>,
}

#[derive(Deserialize, Default, Debug, Clone)]
pub struct OptiScalerManifest {
    #[serde(rename = "Tag", default)]
    pub tag: Option<String>,
    #[serde(rename = "Asset", default)]
    pub asset: Option<String>,
    #[serde(rename = "ArchiveSha256", default)]
    pub archive_sha256: Option<String>,
    #[serde(rename = "FileVersion", default)]
    pub file_version: Option<String>,
}

#[derive(Deserialize, Default, Debug, Clone)]
pub struct FpsUnlockManifest {
    #[serde(rename = "Tag", default)]
    pub tag: Option<String>,
    // 保留与清单字段映射一致，当前仅在单测中读取。
    #[allow(dead_code)]
    #[serde(rename = "Asset", default)]
    pub asset: Option<String>,
    #[serde(rename = "Sha256", default)]
    pub sha256: Option<String>,
}

#[derive(Deserialize, Debug)]
pub struct Xefg {
    #[serde(rename = "Tag", default)]
    pub tag: Option<String>,
    #[serde(rename = "Asset", default)]
    pub asset: Option<String>,
    #[serde(rename = "ArchiveSha256", default)]
    pub archive_sha256: Option<String>,
    #[serde(rename = "DllSha256", default)]
    pub dll_sha256: Option<String>,
}

#[derive(Deserialize, Debug)]
pub struct Dlss {
    #[serde(rename = "Tag", default)]
    pub tag: Option<String>,
    #[serde(rename = "Asset", default)]
    pub asset: Option<String>,
    #[serde(rename = "ArchiveSha256", default)]
    pub archive_sha256: Option<String>,
    #[serde(rename = "DllSha256", default)]
    pub dll_sha256: Option<String>,
}

#[derive(Deserialize, Debug, Clone)]
pub struct Reshade {
    #[serde(rename = "Version", default)]
    pub version: Option<String>,
    #[serde(rename = "SetupUrl", default)]
    pub setup_url: Option<String>,
    #[serde(rename = "SetupSha256", default)]
    pub setup_sha256: Option<String>,
    #[serde(rename = "DllSha256", default)]
    pub dll_sha256: Option<String>,
    // 保留与清单字段映射一致，当前仅在单测中读取。
    #[allow(dead_code)]
    #[serde(rename = "DllVersion", default)]
    pub dll_version: Option<String>,
}

fn candidates() -> Vec<PathBuf> {
    let mut list = vec![paths::exe_dir().join("upstream-versions.json")];
    if let Some(root) = paths::payload_dir().parent() {
        list.push(root.join("upstream-versions.json"));
    }
    list
}

/// 解析清单文本，容忍 UTF-8 BOM。
///
/// 2026-11-26（清单 BOM 事故）：清单原先由 `Set-Content -Encoding UTF8` 生成，该参数在
/// PowerShell 5.1 下写的是「UTF-8 **带** BOM」，而 `serde_json` 不接受 BOM（报
/// `expected value at line 1 column 1`）⇒ `load()` 返回 None ⇒ `dlss_expectation()` /
/// `reshade_expectation()` 全部 Err ⇒ 安装器的 DLSS/ReShade 联网下载**永远失败关闭**，
/// 用户没有任何可恢复路径。生成端已改为无 BOM 落盘，这里再容忍一次：已经发出去的旧包
/// 与被手工改过的清单都不该因此报废。
///
/// 容忍的只有 BOM；空串、截断 JSON 等坏内容仍必须报错（失败关闭的语义不变），
/// 见下方 `parse_rejects_garbage`。
fn parse(text: &str) -> Result<Manifest, serde_json::Error> {
    serde_json::from_str(text.trim_start_matches('\u{feff}'))
}

/// 读包根清单；读不到返回 None（调用方据此失败关闭）。
pub fn load() -> Option<Manifest> {
    for path in candidates() {
        if !path.is_file() {
            continue;
        }
        match std::fs::read_to_string(&path) {
            Ok(text) => match parse(&text) {
                Ok(manifest) => return Some(manifest),
                Err(err) => {
                    crate::log::write(&format!("[verify] 清单解析失败 {}: {err}", path.display()))
                }
            },
            Err(err) => {
                crate::log::write(&format!("[verify] 清单读取失败 {}: {err}", path.display()))
            }
        }
    }
    None
}

/// DLSS 的期望值；缺任何一项都当作"不可校验"。
pub fn dlss_expectation() -> Result<(String, String, String, Option<String>), String> {
    let manifest =
        load().ok_or_else(|| "包里缺少 upstream-versions.json，无法校验下载内容".to_string())?;
    let dlss = manifest
        .dlss
        .ok_or_else(|| "upstream-versions.json 里没有 dlss 段".to_string())?;
    let tag = dlss
        .tag
        .filter(|v| !v.trim().is_empty())
        .ok_or_else(|| "清单里没有 dlss.Tag".to_string())?;
    let asset = dlss
        .asset
        .filter(|v| !v.trim().is_empty())
        .ok_or_else(|| "清单里没有 dlss.Asset".to_string())?;
    let archive = dlss
        .archive_sha256
        .filter(|v| !v.trim().is_empty())
        .ok_or_else(|| "清单里没有 dlss.ArchiveSha256".to_string())?;
    Ok((tag, asset, archive, dlss.dll_sha256))
}

/// ReShade 官方安装器的期望值。
pub fn reshade_expectation() -> Result<(String, String, Option<String>), String> {
    let manifest =
        load().ok_or_else(|| "包里缺少 upstream-versions.json，无法校验下载内容".to_string())?;
    let reshade = manifest
        .reshade
        .ok_or_else(|| "upstream-versions.json 里没有 reshade 段".to_string())?;
    let url = reshade
        .setup_url
        .filter(|v| !v.trim().is_empty())
        .ok_or_else(|| "清单里没有 reshade.SetupUrl".to_string())?;
    let sha = reshade
        .setup_sha256
        .filter(|v| !v.trim().is_empty())
        .ok_or_else(|| "清单里没有 reshade.SetupSha256".to_string())?;
    Ok((url, sha, reshade.dll_sha256))
}

fn extract_xefg_expectation(manifest: Manifest) -> Result<(String, String, String, String), String> {
    let xefg = manifest
        .xefg
        .ok_or_else(|| "upstream-versions.json 里没有 xefg 段".to_string())?;
    let tag = xefg
        .tag
        .filter(|v| !v.trim().is_empty())
        .ok_or_else(|| "清单里没有 xefg.Tag".to_string())?;
    let asset = xefg
        .asset
        .filter(|v| !v.trim().is_empty())
        .ok_or_else(|| "清单里没有 xefg.Asset".to_string())?;
    let archive = xefg
        .archive_sha256
        .filter(|v| !v.trim().is_empty())
        .ok_or_else(|| "清单里没有 xefg.ArchiveSha256".to_string())?;
    let dll = xefg
        .dll_sha256
        .filter(|v| !v.trim().is_empty())
        .ok_or_else(|| "清单里没有 xefg.DllSha256".to_string())?;
    Ok((tag, asset, archive, dll))
}

/// XeFG（dlssg-to-xefg）的期望值；缺任何一项都当作“不可校验”（失败关闭）。
pub fn xefg_expectation() -> Result<(String, String, String, String), String> {
    let manifest =
        load().ok_or_else(|| "包里缺少 upstream-versions.json，无法校验下载内容".to_string())?;
    extract_xefg_expectation(manifest)
}

/// 清单里的 FPS Unlocker 基线（用于单独更新组件预检，缺失返回 None）。
pub fn fpsunlock_baseline() -> Option<FpsUnlockManifest> {
    load()?.fpsunlock
}

/// 清单里的 OptiScaler 基线（用于单独更新组件预检，缺失返回 None）。
pub fn optiscaler_baseline() -> Option<OptiScalerManifest> {
    load()?.optiscaler
}

/// 清单里的 ReShade 基线（用于单独更新组件预检，缺失返回 None）。
pub fn reshade_baseline() -> Option<Reshade> {
    load()?.reshade
}

/// 清单实际路径（日志/自检用）。
pub fn manifest_path() -> Option<PathBuf> {
    candidates().into_iter().find(|p| p.is_file())
}

#[cfg(test)]
mod tests {
    use super::*;

    // 与真实清单同形（键名 PascalCase），只留判定需要的字段。
    const MANIFEST: &str = r#"{
        "dlss": { "Tag": "v2.14.16", "Asset": "streamline.zip", "ArchiveSha256": "AA" },
        "reshade": { "SetupUrl": "https://reshade.me/Setup.exe", "SetupSha256": "BB" },
        "xefg": { "Tag": "build-37", "Asset": "dlssg-to-xefg-37.zip", "ArchiveSha256": "CC", "DllSha256": "DD" }
    }"#;

    const FULL_MANIFEST: &str = r#"{
        "optiscaler": {
            "Tag": "v0.9.5",
            "Asset": "Optiscaler_0.9.5-final.20261116.7z",
            "ArchiveSha256": "77E3",
            "FileVersion": "0.9.5.5"
        },
        "dlss": { "Tag": "v2.14.16", "Asset": "streamline.zip", "ArchiveSha256": "AA" },
        "fpsunlock": {
            "Tag": "v3.6.3",
            "Asset": "unlockfps_nc.exe",
            "Sha256": "C8DD"
        },
        "reshade": {
            "Version": "6.9.1",
            "SetupUrl": "https://reshade.me/Setup.exe",
            "SetupSha256": "BB",
            "DllSha256": "DF86",
            "DllVersion": "6.9.1.2251"
        },
        "xefg": { "Tag": "build-29", "Asset": "dlssg-to-xefg-29.zip", "ArchiveSha256": "CC", "DllSha256": "DD" }
    }"#;

    #[test]
    fn parse_accepts_plain_manifest() {
        let manifest = parse(MANIFEST).expect("无 BOM 的清单必须能解析");
        assert!(manifest.dlss.is_some());
        assert!(manifest.reshade.is_some());
        assert!(manifest.xefg.is_some());
        // 老版清单缺少新增字段时必须向后兼容
        assert!(manifest.optiscaler.is_none());
        assert!(manifest.fpsunlock.is_none());
        let reshade = manifest.reshade.as_ref().unwrap();
        assert!(reshade.version.is_none());
        assert!(reshade.dll_version.is_none());
    }

    #[test]
    fn parse_accepts_full_manifest_with_baselines() {
        let manifest = parse(FULL_MANIFEST).expect("完整清单必须能解析");
        let opti = manifest.optiscaler.expect("optiscaler 段必须解析");
        assert_eq!(opti.tag.as_deref(), Some("v0.9.5"));
        assert_eq!(opti.asset.as_deref(), Some("Optiscaler_0.9.5-final.20261116.7z"));
        assert_eq!(opti.archive_sha256.as_deref(), Some("77E3"));
        assert_eq!(opti.file_version.as_deref(), Some("0.9.5.5"));

        let fpsun = manifest.fpsunlock.expect("fpsunlock 段必须解析");
        assert_eq!(fpsun.tag.as_deref(), Some("v3.6.3"));
        assert_eq!(fpsun.asset.as_deref(), Some("unlockfps_nc.exe"));
        assert_eq!(fpsun.sha256.as_deref(), Some("C8DD"));

        let reshade = manifest.reshade.expect("reshade 段必须解析");
        assert_eq!(reshade.version.as_deref(), Some("6.9.1"));
        assert_eq!(reshade.dll_sha256.as_deref(), Some("DF86"));
        assert_eq!(reshade.dll_version.as_deref(), Some("6.9.1.2251"));
    }

    #[test]
    fn parse_accepts_bom_prefixed_manifest() {
        // 回归用例：带 BOM 时 serde_json 直接报错 ⇒ 下载永远失败关闭（本次事故）。
        let manifest = parse(&format!("\u{feff}{MANIFEST}")).expect("带 BOM 的清单必须能解析");
        assert_eq!(manifest.dlss.as_ref().unwrap().tag.as_deref(), Some("v2.14.16"));
        assert_eq!(manifest.reshade.as_ref().unwrap().setup_sha256.as_deref(), Some("BB"));
        assert_eq!(manifest.xefg.as_ref().unwrap().tag.as_deref(), Some("build-37"));
        assert_eq!(manifest.xefg.as_ref().unwrap().dll_sha256.as_deref(), Some("DD"));
    }

    #[test]
    fn xefg_expectation_valid_and_fail_closed() {
        let ok = parse(MANIFEST).unwrap();
        assert_eq!(
            extract_xefg_expectation(ok).unwrap(),
            (
                "build-37".to_string(),
                "dlssg-to-xefg-37.zip".to_string(),
                "CC".to_string(),
                "DD".to_string()
            )
        );

        let no_xefg = parse(r#"{ "dlss": {} }"#).unwrap();
        assert!(extract_xefg_expectation(no_xefg).is_err());

        for bad in [
            r#"{ "xefg": { "Asset": "a.zip", "ArchiveSha256": "CC", "DllSha256": "DD" } }"#,
            r#"{ "xefg": { "Tag": "  ", "Asset": "a.zip", "ArchiveSha256": "CC", "DllSha256": "DD" } }"#,
            r#"{ "xefg": { "Tag": "build-37", "ArchiveSha256": "CC", "DllSha256": "DD" } }"#,
            r#"{ "xefg": { "Tag": "build-37", "Asset": "a.zip", "DllSha256": "DD" } }"#,
            r#"{ "xefg": { "Tag": "build-37", "Asset": "a.zip", "ArchiveSha256": "CC" } }"#,
            r#"{ "xefg": { "Tag": "build-37", "Asset": "a.zip", "ArchiveSha256": "CC", "DllSha256": "" } }"#,
        ] {
            let m = parse(bad).unwrap();
            assert!(
                extract_xefg_expectation(m).is_err(),
                "缺失或空白字段必须失败关闭: {bad}"
            );
        }
    }

    #[test]
    fn parse_rejects_garbage() {
        // 容忍 BOM ≠ 容忍坏内容：清单读不出来时仍要失败关闭，不许静默当成"空清单"。
        assert!(parse("").is_err(), "空串必须报错");
        assert!(parse("\u{feff}").is_err(), "只有 BOM 也必须报错");
        assert!(parse("\u{feff}{\"dlss\":").is_err(), "截断的 JSON 必须报错");
    }
}
