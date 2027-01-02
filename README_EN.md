# Genshin FSR Bridge

<p align="center">
  <a href="https://github.com/AizawaHikaru233/genshin_fsr_brigde/releases"><img alt="Release" src="https://img.shields.io/github/v/release/AizawaHikaru233/genshin_fsr_brigde?sort=semver&amp;label=release&amp;color=0078D6"></a>
  <a href="Dx11FsrBridge/LICENSE"><img alt="License: GPL-3.0-or-later" src="https://img.shields.io/badge/license-GPL--3.0--or--later-blue"></a>
  <img alt="Platform: Windows DX11" src="https://img.shields.io/badge/platform-Windows%20DX11-6f42c1?logo=windows&amp;logoColor=white">
  <img alt="FSR4 / FSR3 / FSR2" src="https://img.shields.io/badge/FSR-4%20%7C%203%20%7C%202-f97316">
  <img alt="DLSS / DLSS-G" src="https://img.shields.io/badge/DLSS-NGX%20%7C%20DLSS--G-76B900?logo=nvidia&amp;logoColor=white">
  <img alt="AMD FFX12 SDK" src="https://img.shields.io/badge/AMD-FFX12%20SDK-ED1C24?logo=amd&amp;logoColor=white">
  <img alt="Genshin 7.1+" src="https://img.shields.io/badge/Genshin-7.1%2B-0ea5e9">
</p>

<p align="center">
  <a href="README.md">简体中文</a> · <b>English</b>
</p>

<div align="center">
  <img src="assets/readme/hero-en.svg" alt="Genshin DX11 native FSR2 calls hooked by Dx11FsrBridge and routed to AMD FFX12 (FSR4/3/2, FSR-FG, Anti-Lag 2) and NVIDIA NGX/Streamline (DLSS, DLSS-G, Reflex)" width="100%">
</div>

A graphics plugin suite for the Genshin Impact Windows DX11 client. Its core `Dx11FsrBridge` independently hooks the game's native FSR2 calls and forwards them to the AMD FFX12 SDK and NVIDIA NGX / Streamline, providing **FSR4 / FSR3 / FSR2** and **DLSS** upscaling, **FFX FSR Frame Generation / NVIDIA DLSS-G / XeFG multi-frame generation**, **AMD Anti-Lag 2 / NVIDIA Reflex** low latency, and a built-in OSD overlay without external plugins. OptiScaler can optionally be connected for XeSS, FSR4 INT8, and custom frame generation.

This repository also includes `AntiPlayerMosaic/` (mosaic removal & UID hiding) and `TextureLoader/` (3DMigoto-compatible pure texture replacement loader supporting DDS and DirectStorage GDDS). See each subdirectory's README for details.

## Contents

| Overview | Usage | Development & Support |
| :--- | :--- | :--- |
| [Support Scope and Risk Notice](#support-scope-and-risk-notice)<br>[Demo](#demo)<br>[Core Features](#core-features)<br>[GPU Support and Notes](#gpu-support-and-notes) | [Release Packages and Usage](#release-packages-and-usage)<br>[Logs and Issue Feedback](#logs-and-issue-feedback) | [Repository Layout](#repository-layout)<br>[Build and Signing](#build-and-signing)<br>[Third-Party Components and License](#third-party-components-and-license) |

## Support Scope and Risk Notice

- Targets the CN (`YuanShen.exe`) and Global (`GenshinImpact.exe`) Windows DX11 clients (verified on `7.0` / `7.1+`).
- Locates FSR2 calls and il2cpp methods via dynamic signature recognition without hard-coded RVAs; if a game update breaks signatures, the bridge safely skips hooking and falls back to native rendering.
- Not affiliated with or endorsed by `HoYoverse`, `miHoYo`, `Genshin Impact`, or `原神`; all trademarks belong to their respective owners.

> [!WARNING]
> Third-party DLLs, injectors, mods, and graphics plugins may violate game rules and could result in account restrictions or bans. Users assume all responsibility.

## Demo

<table>
  <tr>
    <td width="50%" align="center" valign="top">
      <a href="assets/FSR4激活.jpg"><img src="assets/FSR4激活.jpg" alt="FSR4 + Frame Gen + Built-in OSD" width="100%"></a>
      <br>
      <sub><b>FSR4 + FSR-FG + Built-in OSD</b> · <code>FSR 4.1.2</code> + <code>FSR-FG 4.0.2</code> + <code>HDR10 PQ</code> + <code>Anti-Lag 2</code> (RX 9070 XT, 350 FPS)</sub>
    </td>
    <td width="50%" align="center" valign="top">
      <a href="assets/超分档位切换.jpg"><img src="assets/超分档位切换.jpg" alt="Custom 9-tier render scale" width="100%"></a>
      <br>
      <sub><b>Extended Render Scale</b> · 9 customizable tiers (<code>0.5–2.0</code>, including <code>1.0</code> native AA &amp; supersampling)</sub>
    </td>
  </tr>
</table>

<table>
  <tr>
    <td width="50%" align="center" valign="top">
      <a href="assets/readme/installer-home.jpg"><img src="assets/readme/installer-home.jpg" alt="Installer · Home" width="100%"></a>
      <br>
      <sub><b>Installer · Home</b> · game directory, FPS cap, 4-state upscaling &amp; frame-gen switches (Off / Auto / FFX / NVNGX), and component selection</sub>
    </td>
    <td width="50%" align="center" valign="top">
      <a href="assets/readme/installer-plugins.jpg"><img src="assets/readme/installer-plugins.jpg" alt="Installer · Plugins" width="100%"></a>
      <br>
      <sub><b>Installer · Plugins</b> · 9-tier render scale editor and multi-version switching (including OptiScaler Stable &amp; Nightly)</sub>
    </td>
  </tr>
</table>

## Core Features

```mermaid
flowchart LR
    G["Genshin DX11 client<br/>native FSR2 calls"] --> B["Dx11FsrBridge.dll<br/>DX11 Hook · D3D12 Proxy · OSD"]
    B -->|"FFX backend"| S["AMD FFX12 SDK<br/>FSR4/3/2 · FSR-FG · Anti-Lag 2"]
    B -->|"NGX / Streamline backend"| N["NVIDIA NGX &amp; Streamline<br/>DLSS · DLSS-G · Reflex"]
    S --> P["Final output"]
    N --> P
```

| Module | Capability | Notes |
| :---: | --- | --- |
| 🎯 | **Dual-Backend Upscaling** | Forwards native FSR2 calls to **AMD FFX12 (FSR4 / FSR3 / FSR2)** or **NVIDIA NGX (DLSS)** with live backend & model-version switching. |
| 🎞 | **Native Frame Generation** | Built-in D3D12 proxy swapchain supporting **FFX FSR FG** (`4.0.2` / `3.1.6` live switch & direct-dispatch), **NVIDIA DLSS-G**, and **XeFG (`dlssg-to-xefg`, 2x–6x & Dynamic MFG)**; cross-backend supported, auto-fallback to FFX FG if unsupported or runtime DLLs are missing. |
| ⚡ | **Low Latency** | Supports **AMD Anti-Lag 2** and **NVIDIA Reflex**; NGX FG auto-enables Reflex while FFX FG follows `FbLowLatency`. |
| 🖥 | **Built-in OSD Overlay** | Press `Insert` to toggle live upscaling/FG switches, hot-switch backends, view the FPS mini-overlay, and save INI settings; coexists cleanly with OptiScaler. |
| 🎚 | **Render & Visual Extensions** | 9 customizable render-scale tiers (`0.2–2.0`, unlocking high-res 1.0 cap), HDR10 ST.2084 PQ chain, world-space nameplate anti-ghosting split, and PS5 volumetric cloud unlock. |
| 🖼 | **TextureLoader** | 3DMigoto-compatible `[TextureOverride]` **pure texture** mod loader (DDS + DirectStorage GDDS; model/mesh/shader mods not supported). |

## GPU Support and Notes

| Component | AMD | NVIDIA | Intel |
| --- | --- | --- | --- |
| Dx11FsrBridge (FSR4/3/2 · FSR-FG) | ✅ | ✅ | ✅ |
| Dx11FsrBridge built-in DLSS / DLSS-G (NGX) | ❌ (via OptiScaler) | ✅ RTX 20 series+ (GTX 16 / MX unsupported) | ❌ (via OptiScaler) |
| Dx11FsrBridge built-in XeFG (`dlssg-to-xefg`) | ✅ RDNA2+ | ✅ RTX 20 series+ | ✅ Arc |
| OptiScaler (DLSS / XeSS / FSR4 INT8) | ✅ | ✅ | ✅ |
| AntiPlayerMosaic / ReShade + RenoDX | ✅ | ✅ (OptiScaler + ReShade together may be unstable) | ✅ |
| TextureLoader (pure texture mods) | ✅ | ⚠️ Not recommended (off by default; manual opt-in) | ⚠️ Untested |

- **NGX (DLSS / DLSS-G) prerequisites**: NVIDIA RTX GPU + driver (`_nvngx.dll`), plus `nvngx_dlss.dll` / Streamline runtime (not bundled in release packages; fetched and signature-verified automatically by the installer into `payload\NVIDIA\DLSS\` and `payload\NVIDIA\Streamline\`, or placed manually).
- **XeFG (`dlssg-to-xefg`) prerequisites**: not bundled in release packages; when XeFG is enabled, the installer fetches `dlssg_to_xefg_intel_is_better.dll` from [dlssg-to-xefg](https://github.com/FakeMichau/dlssg-to-xefg) releases with dual SHA-256 verification against `upstream-versions.json`, and reuses or downloads `libxess_fg.dll` into `payload\Bridge\XeFG\` (manual placement is also supported).
- **AMD GPU note for XeFG**: Built-in AMD Anti-Lag 2 is automatically skipped in XeFG mode to avoid conflicting with the async presentation pacer, and is replaced by **frame-start soft low-latency** (`XeFgSoftLowLatency`, live-toggleable in OSD) plus **frame-start soft FPS capping** (OSD `Soft Max FPS (XeFG)`, targeting final output FPS); please still disable **Radeon™ Anti-Lag** for this game in AMD Adrenalin, otherwise driver-level Anti-Lag spinning inside `Present` can cause periodic frame-time waves.
- **Upscaling & Frame Gen switches** on the installer Home page (Upscaling: 4 states, defaults to `Auto`; Frame Gen: 5 states, defaults to `Off`):

| Option | Upscaling INI | Frame Gen INI | Behavior |
| --- | --- | --- | --- |
| **Off** | `FbUpscale=0` | `FbFrameGen=0` | Disabled |
| **Auto** | `FbUpscale=1` + `auto` | `FbFrameGen=1` + `auto` | Upscaling auto-picks by GPU (RTX→NGX, others→FFX); FG follows upscaler |
| **FFX** | `FbUpscale=1` + `native` | `FbFrameGen=1` + `native` | Force FFX (FSR / FSR-FG) |
| **NVNGX** | `FbUpscale=1` + `ngx` | `FbFrameGen=1` + `ngx` | Force NGX (DLSS / DLSS-G); FG auto-falls back to FFX FG if unsupported |
| **XeFG** | — | `FbFrameGen=1` + `xefg` | Force native built-in XeFG (2x–6x / Dynamic MFG); auto-falls back to FFX FG if runtime DLLs are missing |

- **NVIDIA caveats**: OptiScaler and ReShade work fine individually, but running both together may be unstable on NVIDIA. TextureLoader frequently drops replaced textures on NVIDIA and is disabled by default (can still be enabled manually).

## Release Packages and Usage

GitHub release packages do not bundle ReShade binaries, NVIDIA DLSS / Streamline, or XeFG (`dlssg-to-xefg`) runtimes; the graphical installer fetches and verifies them on the user's machine on demand:
- ReShade (`ReShade64.dll`) is fetched from `reshade.me` when ticked;
- NVIDIA DLSS (`nvngx_dlss.dll`) and Streamline FG runtimes (`nvngx_dlssg.dll` + `sl.*.dll`) are fetched from official NVIDIA Streamline releases when DLSS or Frame Generation is enabled (and synced into OptiScaler's directory when OptiScaler is ticked);
- XeFG (`dlssg_to_xefg_intel_is_better.dll`, reusing or fetching `libxess_fg.dll`) is downloaded from official [dlssg-to-xefg](https://github.com/FakeMichau/dlssg-to-xefg) releases into `payload\Bridge\XeFG\` when XeFG frame generation is selected;
- The **About** page provides one-click individual updaters for **FPS Unlocker**, **OptiScaler (Stable and Nightly stored independently)**, and **ReShade**.

### Windows Graphical Installer (Windows 10 1809+ / 11)

1. Download the latest archive from [Releases](https://github.com/AizawaHikaru233/genshin_fsr_brigde/releases) and extract to a path **without non-ASCII or illegal characters** (`GenshinFSRBridgeInstaller.exe` beside `payload\`).
2. Launch `GenshinFSRBridgeInstaller.exe`, pick the Genshin Impact folder, configure FPS cap, upscaling / frame-gen switches, and components, then click **Save** (writes only to `payload\FpsUnlocker\fps_config.json`; leaves the game folder untouched).
3. Click **Launch game** (or use the desktop shortcut). In game, set Anti-Aliasing to **`FSR2`**; any render scale from `0.5` to `2.0` (including `1.0` native AA) is supported.

### Linux (Wine/Proton) / Windows Manual Injection

- The graphical installer requires WebView2; on Linux, use a Wine/Proton launcher with DLL injection to load the DLLs from `payload\`.
- **Injection order**: `Dx11FsrBridge.dll` **must load before** `OptiScaler.dll`. When configuring OptiScaler manually, set `[Libraries] OptiDllPath` to the directory containing `amd_fidelityfx_upscaler_dx12.dll` (root directory for `0.9.x`, `OptiScaler\` subdirectory for `0.10+` nightly).

## Repository Layout

| Directory | Description |
| --- | --- |
| `Dx11FsrBridge/` | Core bridge plugin (FFX12 / NGX / Frame Gen / Low Latency / Built-in OSD) and release INI template. |
| `AntiPlayerMosaic/` | Anti-mosaic, UID hiding, and underwater mosaic fix plugin. |
| `TextureLoader/` | 3DMigoto-compatible pure texture mod loader (DDS + GDDS). |
| `Installer/` | Tauri 2 + Rust + WebView2 graphical installer. |
| `SharedResources/` | Upstream component runtimes and default config templates (including authorized RenoDX HDR add-on). |

## Build and Signing

Requires Visual Studio (Desktop development with C++), Windows SDK, CMake 3.20+ (Ninja), and Rust (`cargo`):

```powershell
# 1. Build the graphical installer
powershell -ExecutionPolicy Bypass -File .\Installer\app\build-app.ps1

# 2. Fetch upstream baselines (pins OptiScaler v0.9.5 & Streamline v2.14.16; fetches latest FPS Unlocker / ReShade / FFX SDK)
powershell -ExecutionPolicy Bypass -File .\tools\Update-UpstreamComponents.ps1 -WorkspaceRoot .

# 3. Build release packages (add -GithubOnly for the GitHub release archive only)
powershell -ExecutionPolicy Bypass -File .\Build-OnlineInstaller.ps1 -Configuration Release
```

Outputs are written to `dist\原神解帧FSR插件包_v*.7z` and `dist\github-release\GenshinFSRBridge_v*.7z`. For optional code signing of the three first-party DLLs and installer, generate a local certificate with `scripts\New-SigningCertificate.ps1` and set `$env:FSR_SIGN_PFX_PASSWORD` before packaging (upstream binaries are never signed).

## Logs and Issue Feedback

After reproducing an issue, do not relaunch the game; attach your GPU model, game version, selected mode, and the relevant logs to [Issues](https://github.com/AizawaHikaru233/genshin_fsr_brigde/issues) (never include account details or personal information):

| # | File | Notes |
| :---: | --- | --- |
| 1 | `payload/Bridge/Dx11FsrBridge.log` | **Required** |
| 2 | `payload/Bridge/ngx/nvngx*.log` | When using built-in DLSS (path logged as `ngx_core appdata=`) |
| 3 | `payload/Bridge/XeFG/dlssg_to_xefg_intel_is_better.log` | When using XeFG frame generation (or custom `XeFgDllDir` if set) |
| 4 | `payload/OptiScaler/OptiScaler.log` & `OptiScaler.ini` | When using OptiScaler |
| 5 | `payload/ReShade/ReShade.log` / `AntiPlayerMosaic.log` / `TextureLoader.log` | When relevant |

## Third-Party Components and License

- First-party code is licensed under [GPL-3.0-or-later](Dx11FsrBridge/LICENSE); modified redistributions must include full source under the same license.
- FFX12 ffx-api headers, Microsoft Detours, and NVIDIA NGX headers are build dependencies only under their respective licenses (NVIDIA NGX is licensed under the NVIDIA RTX SDKs License and is not covered by GPL-3.0).
- NVIDIA DLSS / Streamline, ReShade, and XeFG (`dlssg-to-xefg` / `libxess_fg.dll`) binaries are not bundled; they are fetched on the user's machine by the installer. [OptiScaler](https://github.com/optiscaler/OptiScaler), [dlssg-to-xefg](https://github.com/FakeMichau/dlssg-to-xefg), and all other upstream components belong to their respective authors.

<div align="center">
  <sub>Genshin FSR Bridge · GPL-3.0-or-later · <a href="https://github.com/AizawaHikaru233/genshin_fsr_brigde/releases">Releases</a> · <a href="https://github.com/AizawaHikaru233/genshin_fsr_brigde/issues">Issues</a></sub>
</div>
