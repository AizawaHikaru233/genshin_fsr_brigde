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
  <b>简体中文</b> · <a href="README_EN.md">English</a>
</p>

<div align="center">
  <img src="assets/readme/hero.svg" alt="原神 DX11 原生 FSR2 调用经 Dx11FsrBridge 转接到 AMD FFX12（FSR4/3/2 · FSR-FG · Anti-Lag 2）与 NVIDIA NGX/Streamline（DLSS · DLSS-G · Reflex）" width="100%">
</div>

面向原神 Windows DX11 客户端的图形插件套件。核心组件 `Dx11FsrBridge` 独立 hook 游戏原生 FSR2 调用并转接到 AMD FFX12 SDK 与 NVIDIA NGX / Streamline，在支持的显卡上直接提供 **FSR4 / FSR3 / FSR2** 与 **DLSS** 超分、**FFX FSR 帧生成 / NVIDIA DLSS-G / XeFG 多帧生成**、**AMD Anti-Lag 2 / NVIDIA Reflex** 低延迟与内置 OSD 叠加层，无需 OptiScaler 等外部插件；接入 OptiScaler 后还可进一步扩展 XeSS、FSR4 INT8 与自定义帧生成。

仓库同时包含 `AntiPlayerMosaic/`（马赛克修复与 UID 隐藏）和 `TextureLoader/`（3DMigoto 兼容纯纹理贴图加载器，支持 DDS 与 DirectStorage GDDS），详见各自目录 README。

## 目录

| 概览 | 使用 | 开发与支持 |
| :--- | :--- | :--- |
| [支持范围与风险声明](#支持范围与风险声明)<br>[效果演示](#效果演示)<br>[核心功能](#核心功能)<br>[GPU 支持与注意事项](#gpu-支持与注意事项) | [发布包与使用方法](#发布包与使用方法)<br>[日志与问题反馈](#日志与问题反馈) | [仓库结构](#仓库结构)<br>[构建与签名](#构建与签名)<br>[第三方组件与许可证](#第三方组件与许可证)<br>[赞赏与支持](#赞赏与支持) |

## 支持范围与风险声明

- 面向原神国服（`YuanShen.exe`）与国际服（`GenshinImpact.exe`）Windows DX11 客户端（已实测 `7.0` / `7.1+`）。
- 通过动态特征识别定位 FSR2 调用与 il2cpp 方法，不依赖固定 RVA；若游戏大改导致特征失配，桥会安全放弃 hook 并回退原版渲染（不崩溃）。
- 本项目与 `HoYoverse`、`miHoYo`、`《原神》`及 `Genshin Impact` 无任何关联；相关商标归各自权利人所有。

> [!WARNING]
> 使用第三方 DLL、注入器、Mod 或图形插件可能违反游戏规则并导致账号风险，使用者须自行评估并承担全部责任。

## 效果演示

<table>
  <tr>
    <td width="50%" align="center" valign="top">
      <a href="assets/FSR4激活.jpg"><img src="assets/FSR4激活.jpg" alt="FSR4 + 帧生成 + 内置 OSD" width="100%"></a>
      <br>
      <sub><b>FSR4 + FSR-FG + 内置 OSD</b> · <code>FSR 4.1.2</code> + <code>FSR-FG 4.0.2</code> + <code>HDR10 PQ</code> + <code>Anti-Lag 2</code>（RX 9070 XT，350 FPS）</sub>
    </td>
    <td width="50%" align="center" valign="top">
      <a href="assets/超分档位切换.jpg"><img src="assets/超分档位切换.jpg" alt="自定义 9 档渲染精度" width="100%"></a>
      <br>
      <sub><b>渲染精度扩展</b> · 画质菜单自定义 9 档（<code>0.5–2.0</code>，含 <code>1.0</code> 原生与超采样）</sub>
    </td>
  </tr>
</table>

<table>
  <tr>
    <td width="50%" align="center" valign="top">
      <a href="assets/readme/installer-home.jpg"><img src="assets/readme/installer-home.jpg" alt="安装器 · 主页" width="100%"></a>
      <br>
      <sub><b>安装器 · 主页</b> · 游戏目录、帧率上限、超分 / 帧生成四档开关（Off / Auto / FFX / NVNGX）与组件管理</sub>
    </td>
    <td width="50%" align="center" valign="top">
      <a href="assets/readme/installer-plugins.jpg"><img src="assets/readme/installer-plugins.jpg" alt="安装器 · 插件配置" width="100%"></a>
      <br>
      <sub><b>安装器 · 插件配置</b> · 9 档渲染精度配置、Bridge / OptiScaler 正式版与每夜版多版本切换</sub>
    </td>
  </tr>
</table>

## 核心功能

```mermaid
flowchart LR
    G["原神 DX11 客户端<br/>原生 FSR2 调用"] --> B["Dx11FsrBridge.dll<br/>DX11 Hook · D3D12 Proxy · OSD"]
    B -->|"FFX 后端"| S["AMD FFX12 SDK<br/>FSR4/3/2 · FSR-FG · Anti-Lag 2"]
    B -->|"NGX / Streamline 后端"| N["NVIDIA NGX &amp; Streamline<br/>DLSS · DLSS-G · Reflex"]
    S --> P["最终画面输出"]
    N --> P
```

| 模块 | 能力 | 说明 |
| :---: | --- | --- |
| 🎯 | **双后端超分** | 独立转接原生 FSR2 调用：支持 **AMD FFX12（FSR4 / FSR3 / FSR2）** 与 **NVIDIA NGX（DLSS）**，支持运行期热切换后端与模型版本。 |
| 🎞 | **原生帧生成** | 内置 D3D12 代理交换链，支持 **FFX FSR 帧生成**（含 `4.0.2` / `3.1.6` 热切与直派发模式）、**NVIDIA DLSS-G** 与 **XeFG（`dlssg-to-xefg`，2x–6x 与 Dynamic 多帧生成）**；支持跨后端组合，不支持或缺少运行库时自动回落 FFX FG。 |
| ⚡ | **低延迟联动** | 支持 **AMD Anti-Lag 2** 与 **NVIDIA Reflex**；NGX 帧生成启动时自动启用 Reflex，FFX 帧生成由 `FbLowLatency` 独立控制。 |
| 🖥 | **内置 OSD 叠加层** | 按 `Insert` 呼出/关闭，支持实时开关超分与帧生成、热切后端、常驻 FPS 浮窗与一键保存 INI，并与 OptiScaler 菜单共存。 |
| 🎚 | **画质与渲染扩展** | 9 档自定义渲染精度（`0.2–2.0`，自动解锁高分辨率 1.0 上限）、HDR10 ST.2084 PQ 链、世界空间名牌防拖影分流与 PS5 体积云海解锁。 |
| 🖼 | **TextureLoader** | 3DMigoto 兼容 `[TextureOverride]` **纯纹理贴图** Mod 加载（DDS + DirectStorage GDDS，不支持模型/网格/着色器 Mod）。 |

## GPU 支持与注意事项

| 组件 | AMD | NVIDIA | Intel |
| --- | --- | --- | --- |
| Dx11FsrBridge（FSR4/3/2 · FSR-FG） | ✅ | ✅ | ✅ |
| Dx11FsrBridge 内置 DLSS / DLSS-G（NGX） | ❌（可经 OptiScaler 转接） | ✅ RTX 20 系及以上（GTX 16 / MX 不支持） | ❌（可经 OptiScaler 转接） |
| Dx11FsrBridge 内置 XeFG（`dlssg-to-xefg`） | ✅ RDNA2 及以上 | ✅ RTX 20 系及以上 | ✅ Arc |
| OptiScaler（DLSS / XeSS / FSR4 INT8） | ✅ | ✅ | ✅ |
| AntiPlayerMosaic / ReShade + RenoDX | ✅ | ✅（N 卡同时开 OptiScaler + ReShade 可能不稳定） | ✅ |
| TextureLoader（纯纹理贴图 Mod） | ✅ | ⚠️ 不推荐（默认不勾选，可手动开启） | ⚠️ 未验证 |

- **NGX（DLSS / DLSS-G）前提**：需 NVIDIA RTX 显卡与正常驱动（提供 `_nvngx.dll`），以及 `nvngx_dlss.dll` / Streamline 运行时（不随发布包内置，安装器会自动从 NVIDIA 官方 Streamline 下载验签并补齐到 `payload\NVIDIA\DLSS\` 与 `payload\NVIDIA\Streamline\`，也可手动放入）。
- **XeFG（`dlssg-to-xefg`）前提**：不随发布包内置；启用 XeFG 时，安装器会按 `upstream-versions.json` 双 SHA-256 校验从 [dlssg-to-xefg](https://github.com/FakeMichau/dlssg-to-xefg) 官方 Release 获取 `dlssg_to_xefg_intel_is_better.dll`，并复用或补齐 `libxess_fg.dll` 至 `payload\Bridge\XeFG\`（也支持手动放置）。
- **AMD 显卡使用 XeFG 注意事项**：XeFG 模式下内置 AMD Anti-Lag 2 已自动跳过以避免与异步呈现节拍冲突，并自动改用**帧首纯软件低延迟**（`XeFgSoftLowLatency`，支持 OSD 免重启热开关）与**帧首软件限帧**（OSD「软件限帧 (XeFG)」，按最终输出帧率限帧）；同时仍请在 AMD Adrenalin 驱动面板中为本游戏关闭 **Radeon™ Anti-Lag**，否则驱动级 Anti-Lag 在 `Present` 内自旋可能导致帧时间周期性波动。
- **超分与帧生成开关**：安装器主页提供 **超分**（四档，默认 `Auto`）与 **帧生成**（五档，默认 `Off`）控制：

| 选项 | 超分写入值 | 帧生成写入值 | 说明 |
| --- | --- | --- | --- |
| **Off** | `FbUpscale=0` | `FbFrameGen=0` | 关闭对应功能 |
| **Auto** | `FbUpscale=1` + `auto` | `FbFrameGen=1` + `auto` | 超分按显卡自动（RTX→NGX，其余→FFX）；帧生成跟随超分后端 |
| **FFX** | `FbUpscale=1` + `native` | `FbFrameGen=1` + `native` | 强制使用 FFX（FSR / FSR-FG） |
| **NVNGX** | `FbUpscale=1` + `ngx` | `FbFrameGen=1` + `ngx` | 强制使用 NGX（DLSS / DLSS-G），不支持时帧生成自动回落 FFX FG |
| **XeFG** | — | `FbFrameGen=1` + `xefg` | 强制使用原生内置 XeFG（2x–6x / Dynamic 多帧生成），缺少运行库时自动回落 FFX FG |

- **N 卡兼容性**：单独使用 OptiScaler 或 ReShade 均正常，两者在 N 卡上同时启用可能不稳定；TextureLoader 在 N 卡上存在较高概率贴图丢失，默认关闭但允许手动开启。

## 发布包与使用方法

GitHub 发布包不内置 ReShade 二进制、NVIDIA DLSS / Streamline 与 XeFG（`dlssg-to-xefg`）运行时，由图形安装器在用户机器上按需从官方源下载并校验 SHA-256 / 签名：
- 勾选 ReShade 时从 `reshade.me` 获取 `ReShade64.dll`；
- RTX 启用 DLSS 或开启帧生成时从 NVIDIA 官方 Streamline 获取 `nvngx_dlss.dll`、`nvngx_dlssg.dll` 与 `sl.*.dll`，勾选 OptiScaler 时同步放置到 OptiScaler 对应目录；
- 帧生成选择 XeFG 时从 [dlssg-to-xefg](https://github.com/FakeMichau/dlssg-to-xefg) 官方 Release 获取 `dlssg_to_xefg_intel_is_better.dll`（并复用或补齐 `libxess_fg.dll`）至 `payload\Bridge\XeFG\`；
- 「关于」页提供 **FPS Unlocker**、**OptiScaler（正式版与每夜版独立目录、互不覆盖）**、**ReShade** 一键单独更新。

### Windows 图形安装器（Windows 10 1809+ / 11）

1. 从 [Releases](https://github.com/AizawaHikaru233/genshin_fsr_brigde/releases) 下载最新压缩包，解压到**不含中文或非法字符**的目录（`GenshinFSRBridgeInstaller.exe` 与 `payload\` 同级）。
2. 双击 `GenshinFSRBridgeInstaller.exe`，选择原神目录，按需设置帧率上限、超分 / 帧生成开关与组件列表后点「保存」（仅写入 `payload\FpsUnlocker\fps_config.json` 注入链，不污染游戏目录）。
3. 点击「启动游戏」（或使用创建的桌面快捷方式）。游戏内抗锯齿需选择 **`FSR2`**，渲染精度支持 `0.5–2.0` 任意档位（含 `1.0` 原生抗锯齿）。

### Linux（Wine/Proton）/ Windows 手动注入

- 图形安装器依赖 WebView2，Linux 环境下请使用支持 DLL 注入的启动器手动加载 `payload\` 下对应 DLL。
- **注入顺序**：`Dx11FsrBridge.dll` **必须先于** `OptiScaler.dll`；手动配置 OptiScaler 时，`[Libraries] OptiDllPath` 需指向包含 `amd_fidelityfx_upscaler_dx12.dll` 的目录（`0.9.x` 为根目录，`0.10+` 每夜版为 `OptiScaler\` 子目录）。

## 仓库结构

| 目录 | 说明 |
| --- | --- |
| `Dx11FsrBridge/` | 核心桥接插件源码（FFX12 / NGX / 帧生成 / 低延迟 / 内置 OSD）与发布配置模板。 |
| `AntiPlayerMosaic/` | 反虚化、隐藏 UID 与水下马赛克修复插件。 |
| `TextureLoader/` | 3DMigoto 兼容纯纹理贴图加载器（DDS + GDDS）。 |
| `Installer/` | Tauri 2 + Rust + WebView2 图形安装器。 |
| `SharedResources/` | 上游组件运行时与默认配置模板（含获授权再分发的原神 RenoDX HDR Add-on）。 |

## 构建与签名

需要 Visual Studio（C++ 桌面开发）、Windows SDK、CMake 3.20+（Ninja）与 Rust 工具链（`cargo`）：

```powershell
# 1. 编译图形安装器
powershell -ExecutionPolicy Bypass -File .\Installer\app\build-app.ps1

# 2. 拉取上游组件基线（固定 OptiScaler v0.9.5 与 Streamline v2.14.16，拉取最新 FPS Unlocker / ReShade / FFX SDK）
powershell -ExecutionPolicy Bypass -File .\tools\Update-UpstreamComponents.ps1 -WorkspaceRoot .

# 3. 构建全部发布包（加 -GithubOnly 仅生成 GitHub 发布包）
powershell -ExecutionPolicy Bypass -File .\Build-OnlineInstaller.ps1 -Configuration Release
```

产物输出至 `dist\原神解帧FSR插件包_v*.7z` 与 `dist\github-release\GenshinFSRBridge_v*.7z`。如需对 3 个自有 DLL 与安装器进行可选代码签名，先运行 `scripts\New-SigningCertificate.ps1` 生成本地证书，再设置 `$env:FSR_SIGN_PFX_PASSWORD` 后打包（上游组件一律不签名）。

## 日志与问题反馈

复现异常后请勿再次启动游戏，在 [Issues](https://github.com/AizawaHikaru233/genshin_fsr_brigde/issues) 提交显卡型号、游戏版本、所选模式及以下日志（勿附带账号或个人隐私信息）：

| # | 文件 | 说明 |
| :---: | --- | --- |
| 1 | `payload/Bridge/Dx11FsrBridge.log` | **必须** |
| 2 | `payload/Bridge/ngx/nvngx*.log` | 使用内置 DLSS（NGX）时（以日志 `ngx_core appdata=` 路径为准） |
| 3 | `payload/Bridge/XeFG/dlssg_to_xefg_intel_is_better.log` | 使用 XeFG 帧生成时（若设置了 `XeFgDllDir` 则以自定义目录为准） |
| 4 | `payload/OptiScaler/OptiScaler.log` 与 `OptiScaler.ini` | 接入 OptiScaler 时 |
| 5 | `payload/ReShade/ReShade.log` / `AntiPlayerMosaic.log` / `TextureLoader.log` | 涉及对应组件时 |

## 第三方组件与许可证

- 本项目自有代码采用 [GPL-3.0-or-later](Dx11FsrBridge/LICENSE) 开源；分发修改版本须同步提供完整源码并保持相同许可。
- FFX12 ffx-api 头文件、Microsoft Detours 与 NVIDIA NGX 头文件仅作为构建依赖，遵循各自原始许可（NVIDIA NGX 遵循 NVIDIA RTX SDKs License，不受 GPL-3.0 覆盖）。
- 本项目不内置 NVIDIA DLSS / Streamline、ReShade 与 XeFG（`dlssg-to-xefg` / `libxess_fg.dll`）二进制，由安装器在用户机器上按需获取；[OptiScaler](https://github.com/optiscaler/OptiScaler)、[dlssg-to-xefg](https://github.com/FakeMichau/dlssg-to-xefg) 与其他上游组件版权归原作者所有。

## 赞赏与支持

本项目全部功能免费开源（无付费版或赞赏解锁项）。如果对你有帮助，欢迎自愿请作者喝杯咖啡（无偿赠与，不构成技术支持承诺）：

<div align="center">
  <img src="assets/readme/wechat-reward.png" alt="微信赞赏码" width="320">
</div>

<div align="center">
  <sub>Genshin FSR Bridge · GPL-3.0-or-later · <a href="https://github.com/AizawaHikaru233/genshin_fsr_brigde/releases">Releases</a> · <a href="https://github.com/AizawaHikaru233/genshin_fsr_brigde/issues">Issues</a></sub>
</div>
