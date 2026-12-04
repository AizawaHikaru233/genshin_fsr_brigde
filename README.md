# Genshin FSR Bridge

<p align="center">
  <a href="https://github.com/AizawaHikaru233/genshin_fsr_brigde/releases"><img alt="Release" src="https://img.shields.io/github/v/release/AizawaHikaru233/genshin_fsr_brigde?sort=semver&amp;label=release&amp;color=0078D6"></a>
  <a href="Dx11FsrBridge/LICENSE"><img alt="License: GPL-3.0-or-later" src="https://img.shields.io/badge/license-GPL--3.0--or--later-blue"></a>
  <img alt="Platform: Windows DX11" src="https://img.shields.io/badge/platform-Windows%20DX11-6f42c1?logo=windows&amp;logoColor=white">
  <img alt="FSR4 / FSR3 / FSR2" src="https://img.shields.io/badge/FSR-4%20%7C%203%20%7C%202-f97316">
  <img alt="DLSS（NGX 后端）" src="https://img.shields.io/badge/DLSS-NGX%20backend-76B900?logo=nvidia&amp;logoColor=white">
  <img alt="AMD FFX12 SDK" src="https://img.shields.io/badge/AMD-FFX12%20SDK-ED1C24?logo=amd&amp;logoColor=white">
  <img alt="Genshin 7.1+" src="https://img.shields.io/badge/Genshin-7.1%2B-0ea5e9">
</p>

<p align="center">
  <b>简体中文</b> · <a href="README_EN.md">English</a>
</p>

<div align="center">
  <img src="assets/readme/hero.svg" alt="原神原生 FSR2 调用经 Dx11FsrBridge 分叉到 AMD FFX12 SDK（FSR4/FSR3/FSR2）与 NVIDIA NGX（DLSS）两条后端" width="100%">
</div>

面向原神 Windows DX11 客户端的图形插件。它独立 hook 游戏原生 FSR2 调用，并转接到 AMD FFX12 官方 SDK 实现超分：在支持的显卡上直接提供 FSR4/FSR3/FSR2，不依赖 OptiScaler 等外部插件；NVIDIA 显卡上还可以切到内置 NGX 后端直接输出 DLSS（同样不需要 OptiScaler），接入 OptiScaler 后可以进一步扩展 XeSS/FSR4 INT8 等超分类型。

本仓库同时包含 `AntiPlayerMosaic/` 与 `TextureLoader/` 两个子项目：前者是独立构建的原神马赛克修复与 UID 隐藏插件；后者是 3DMigoto 兼容的纹理替换 / Mod 加载器（支持 DDS 与 DirectStorage GPU 解压的 GDDS）。用法分别见对应目录的 README 与 NOTICE。

英文说明见 [README_EN.md](README_EN.md)。

## 目录

| 概览 | 使用 | 开发与支持 |
| :--- | :--- | :--- |
| [支持范围与风险声明](#支持范围与风险声明)<br>[效果演示](#效果演示)<br>[功能](#功能)<br>[GPU 支持与 N 卡注意事项](#gpu-支持与-n-卡注意事项) | [发布包](#发布包)<br>[芙芙启动器插件包源码与本地构建](#芙芙启动器插件包源码与本地构建)<br>[使用方法](#使用方法)<br>[日志与问题反馈](#日志与问题反馈) | [仓库结构](#仓库结构)<br>[构建](#构建)<br>[第三方组件](#第三方组件)<br>[许可证](#许可证)<br>[赞赏与支持](#赞赏与支持) |

## 支持范围与风险声明

- 目标支持原神中国服与全球服的 Windows DX11 客户端。
- 已适配原神 `7.0`、`7.1` 并实测通过。桥通过**动态特征识别**定位游戏内部的 FSR2 调用与
  il2cpp 方法，不依赖写死的 RVA / 序言字节，因此**并不局限于已实测的版本**：后续游戏更新
  只要没有大改（FSR2 调用路径与相关内部结构保持稳定）即可直接支持，无需等待本项目更新。
- 若某次更新确实改动了这些内部结构，桥会在特征不匹配时放弃 hook 并回退（不会崩溃），
  此时**超分可能失效**，需等本项目跟进适配。详见 [GPU 支持与 N 卡注意事项](#gpu-支持与-n-卡注意事项)。
- 功能与硬件前提：FSR4/FSR3/FSR2 的实际可用档位取决于**显卡型号与驱动版本**
  （例如 FSR4 需要 RDNA4 及对应驱动）。文中"在支持的显卡上"均指该节所列范围，
  请先对照确认自己的显卡在列。
- 本项目与 `HoYoverse`、`miHoYo`、`《原神》`及 `Genshin Impact` 均无关联，也未获得其认可或授权；相关名称与商标归其各自权利人所有。

> [!WARNING]
> 使用第三方 DLL、注入器、Mod 或图形插件可能违反游戏规则，并可能导致账号限制或封禁。使用者须自行评估风险并承担全部责任。

## 效果演示

<table>
  <tr>
    <td width="50%" align="center" valign="top">
      <a href="assets/FSR4激活.jpg"><img src="assets/FSR4激活.jpg" alt="FSR4 激活" width="100%"></a>
      <br>
      <sub><b>FSR4 激活</b> · 叠加层显示 <code>FSR 4.1.0</code>（AMD Radeon RX 9070 XT）</sub>
    </td>
    <td width="50%" align="center" valign="top">
      <a href="assets/超分档位切换.jpg"><img src="assets/超分档位切换.jpg" alt="超分档位切换" width="100%"></a>
      <br>
      <sub><b>渲染精度扩展</b> · 画质菜单可选 <code>0.2–0.999</code></sub>
    </td>
  </tr>
</table>

<table>
  <tr>
    <td width="50%" align="center" valign="top">
      <a href="assets/readme/installer-home.jpg"><img src="assets/readme/installer-home.jpg" alt="安装器 · 主页" width="100%"></a>
      <br>
      <sub><b>安装器 · 主页</b> · 游戏目录、帧率上限、超分输入类型（Auto / FFX / NVNGX）、安装内容，一屏改完</sub>
    </td>
    <td width="50%" align="center" valign="top">
      <a href="assets/readme/installer-plugins.jpg"><img src="assets/readme/installer-plugins.jpg" alt="安装器 · 插件配置" width="100%"></a>
      <br>
      <sub><b>安装器 · 插件配置</b> · 组件版本切换、Mods 目录、解帧工具选项</sub>
    </td>
  </tr>
</table>

<sub>上两图为实机游戏截图（3840×2160），下两图为安装器界面（2564×1604）；点击均可查看原图。</sub>

## 发布包

包由构建脚本直接组装，安装器默认就是 `Installer/` 里的图形安装器（详见 `Installer/README.md`）；旧的 PowerShell 安装脚本（`tools/FpsUnlockInstaller/`）已不参与发布包，源码暂时保留，需要时可加 `-ScriptInstaller` 打一个旧流程的包。反馈与组件清单位于 `assets/FpsUnlockPackage/`，运行资源和默认配置位于 `SharedResources/`。包根 `README.md` 就是本文件，`assets/readme/` 里的演示图会一起带上。

GitHub 发布包不会内置 ReShade 二进制与 NVIDIA DLSS 运行时：勾了 ReShade 才从 reshade.me 取；RTX 显卡上勾了 Dx11FsrBridge（超分输入类型为 Auto 或 NVNGX）或者勾了 OptiScaler 时，从 NVIDIA 官方 Streamline 取 `nvngx_dlss.dll` —— 前者放进 `payload\NVIDIA\DLSS\`（Bridge 的 NGX 后端从这里读），后者另外再放一份到 OptiScaler 的组件目录（GTX 16 只吃 FSR4 INT8，不部署 DLSS）。本地分发包里哪些组件需要自行补齐，按包内实际内容处理。

要生成 GitHub 发布包，请在 Windows 上运行：

```powershell
powershell -ExecutionPolicy Bypass -File .\Build-OnlineInstaller.ps1 -Configuration Release -GithubOnly
```

构建结果位于 `dist\原神解帧FSR插件包_v*.7z`，GitHub 发布目录生成 `dist\github-release\GenshinFSRBridge_v*.7z`。GitHub Actions 只构建和发布这个 GitHub 发布包，不生成芙芙包。

## 芙芙启动器插件包源码与本地构建

上游组件基线（OptiScaler 固定 v0.9.5，

```powershell
powershell -ExecutionPolicy Bypass -File .\tools\Update-UpstreamComponents.ps1 -WorkspaceRoot .
powershell -ExecutionPolicy Bypass -File .\Build-OnlineInstaller.ps1 -Configuration Release
```

也可以让构建脚本先自动更新上游组件再打包（`-FetchUpstream`）。芙芙启动器插件包仅写入本地 `dist\FSR-Bridge-Plugin.v*.zip`，不会进入 GitHub Actions 或 GitHub Release。

## 功能

Bridge 只拦截一次游戏原生 FSR2 调用，然后在它后面接上两条后端 —— AMD FFX12 SDK 与 NVIDIA NGX（DLSS）：

```mermaid
flowchart LR
    G["原神 DX11 客户端<br/>原生 FSR2 调用"] --> B["Dx11FsrBridge.dll<br/>DX11 Hook · FFX12 资源转接"]
    B -->|"Ffx12Backend=native，或 auto 判为非 RTX"| S["AMD FFX12 SDK<br/>FSR4 / FSR3 / FSR2"]
    B -->|"Ffx12Backend=ngx，或 auto 判为 RTX"| N["NVIDIA NGX<br/>DLSS"]
    S --> P["游戏画面<br/>超分输出"]
    N --> P
```

| 模块 | 能力 | 说明 |
| :---: | --- | --- |
| 🎯 | **原生 FSR 转接** | 通过 DX11 设备与上下文拦截获取原神的 FSR2 调用时机。 |
| 🧩 | **FFX12 资源转接** | 为 FFX12 SDK 准备颜色、深度、运动向量、抖动和历史资源，并转接超分 dispatch。 |
| ⚡ | **自动档位匹配** | 按显卡能力自动匹配 FSR 系列（FSR4/FSR3/FSR2），支持显卡上无需外部插件即可超分。 |
| 🟩 | **NGX 后端（DLSS）** | RTX 20 系起可把同一个 FSR2 调用改走 NVIDIA NGX 输出 DLSS，同样不需要 OptiScaler；判据、前置条件与获取方式见下方「[N 卡不接 OptiScaler 也能开 DLSS](#n-卡不接-optiscaler-也能开-dlssngx-后端)」。 |
| 🎚 | **渲染精度扩展** | 将游戏渲染精度菜单扩展为 `0.2–0.999`。 |
| 📝 | **运行日志** | 运行时日志默认写入 DLL 同目录的 `Dx11FsrBridge.log`，用于排查加载与 Hook 状态。 |
| 🖼 | **TextureLoader**（纹理/Mod 加载器） | 3DMigoto 兼容的 `[TextureOverride]` Mod 加载（DDS 替换 + GDDS DirectStorage GPU 解压），默认从插件包内 `Mods` 目录加载。**当前只支持纯纹理贴图类 Mod，不支持模型类 Mod**，见下方「[TextureLoader 支持范围](#textureloader-支持范围)」。**该组件在 N 卡上不推荐**（极大概率出现替换贴图 Mod 加载丢失，但不是完全不可用，仍可手动开启），见下方「[GPU 支持与 N 卡注意事项](#gpu-支持与-n-卡注意事项)」。 |

## GPU 支持与 N 卡注意事项

| 组件 | AMD | NVIDIA | Intel |
| --- | --- | --- | --- |
| FSR Bridge（FSR4/FSR3/FSR2） | ✅ | ✅ | ✅ |
| FSR Bridge 内置 DLSS（NGX 后端） | ❌ 不适用 | ✅ RTX 20 系及以上（GTX 16 / MX 不支持） | ❌ 不适用 |
| OptiScaler（DLSS/XeSS/FSR4 INT8） | ✅ | ✅ | ✅ |
| 反虚化 / 隐藏 UID、ReShade + RenoDX | ✅ | ✅ | ✅ |
| **OptiScaler + ReShade 同时启用** | ✅ | ⚠️ **可能不稳定** | ✅ |
| **TextureLoader（纹理/Mod 加载器）** | ✅ 支持 | ⚠️ **不推荐（可能加载丢失，可手动开启）** | ⚠️ 未验证 |

<sub>✅ 支持 · ⚠️ 有前提或不推荐</sub>

### N 卡不接 OptiScaler 也能开 DLSS（NGX 后端）

Bridge 内置了一个 **NVIDIA NGX 后端**：在 N 卡上直接把游戏原生的 FSR2 调用转成 **DLSS**，**不需要 OptiScaler**。走哪条后端由 `payload\Bridge\Dx11FsrBridge.ini` 的 `[Dx11FsrBridge] Ffx12Backend` 决定 —— 安装器主页的「超分输入类型」就是它的图形入口：

| 安装器选项 | 写入值 | 含义 |
| --- | --- | --- |
| **Auto**（默认） | `auto` | 按显卡型号自动落位：RTX 走 NGX（DLSS），其余走 FFX（FSR4/FSR3/FSR2） |
| **FFX** | `native` | 强制走自带的 FFX12 SDK，只出 FSR4/FSR3/FSR2 |
| **NVNGX** | `ngx` | 强制走 NVIDIA NGX，只出 DLSS；非 N 卡 / 非 RTX 会失败并回退游戏原版 FSR2 |

> [!NOTE]
> 这是**超分输入接口**（把游戏的超分调用接到哪条后端），**不是**超分档位或超分类型的选择。

`auto` 的判定在 `Dx11FsrBridge/GpuBackendPick.h`：厂商必须是 NVIDIA（`0x10DE`）；适配器描述含 `GTX` / `MX` 判否（这两条产品线没有 Tensor 核心，GTX 16 系也不行）；含 `RTX` 判是；描述被 OEM 改写认不出关键字时按 device id 兜底，只认 Ampere / Ada / Blackwell —— Turing 段与 GTX 16 系同段、无法区分，保守判否。判错不会坏：真跑不起来时逐帧 fail-open 回退游戏原生 FSR2。

**开 DLSS 的三个前提（缺一不可）**：

1. **NVIDIA RTX 显卡** + 正常安装的显卡驱动。`_nvngx.dll` 由驱动提供，Bridge 从注册表 `HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore` 找到它（来源也可用 `NgxProvider` 指定：`nvidia` / `external` / `auto`）。
2. **DLSS 运行时 `nvngx_dlss.dll` 必须存在**（仓库与发布包都**不内置**它）。放进下面任一位置即可，Bridge 按此顺序自动探测（判据是**目录里确实有 `nvngx_dlss.dll`**，不是目录存在）：
   1. `payload\Bridge\`（`Dx11FsrBridge.dll` 同目录）
   2. `payload\NVIDIA\DLSS\` ← **安装器的放置位置**
   3. `payload\OptiScaler\Optiscaler\`（OptiScaler 自带的那份）

   也可以用 `payload\Bridge\Dx11FsrBridge.ini` 的 `NgxFeatureDirs` 写死目录（分号分隔，写了就不再自动探测）。
3. 有**可写**的 NGX 工作目录：默认 `payload\Bridge\ngx\`，不可写时回落到 `%LOCALAPPDATA%\GenshinFsrBridge\ngx\`；实际路径见日志 `ngx_core appdata=…`。

**怎么拿到 `nvngx_dlss.dll`**：在安装器里勾选 **Dx11FsrBridge**，显卡是 RTX 且超分输入类型为 Auto / NVNGX 时，安装器会自动从 NVIDIA 官方 Streamline 取一份放到 `payload\NVIDIA\DLSS\`（勾了 OptiScaler 时同一份还会再放进 OptiScaler 的组件目录）。也可以自己下载 DLSS 运行时（`nvngx_dlss.dll`，例如从 NVIDIA Streamline 包里取）后**导入**到上面任一目录 —— 手动导入与自动下载完全等价。

**验收判据**（`payload\Bridge\Dx11FsrBridge.log`，默认日志等级下即可见）：

```text
ngx_core backend=ngx auto=ngx vendor=0x10DE gpu="NVIDIA GeForce RTX 4070 SUPER"
ngx_core provider resolved=nvidia_registry module=...\_nvngx.dll
ngx_core init ok=1 available=1 rc=0x1
ngx_core create_feature ok=1 preset=0 rc=0x1
```

游戏内应能看到 NVIDIA 的 DLSS 调试叠加层（形如 `DLSS V310.9.16 (default) DX11 chain d3d`）。叠加层消失、日志停在 `create_feature ok=0 rc=…`，说明这次会话的 NGX 没建起来。

**参数语义**：通用段的键（`TransparentJitter`、`Ffx12DepthInverted`、`Ffx12JitterMode`、`Ffx12JitterDelay`、`Fsr2MotionVectorsJittered`）两条后端都生效；FFX 专用段的键（`Ffx12NonLinear`、`Ffx12Hdr`、`Ffx12FovScale`、`Ffx12CameraNear` 等）**只对 FFX 生效**，NGX 走自己的 `Ngx*` 段（`NgxHdr`、`NgxRenderPreset`、`NgxCrossKeyReuse`、`NgxLogLevel` 等）。

> [!WARNING]
> **已知问题（2.5.0 及更早版本）**：游戏渲染精度高于 `0.7`（菜单里的 `0.8`–`0.999`）时，部分机器上 NGX 建 feature 会失败（`ngx_core create_feature ok=0 rc=0xBAD00010`，即 `UnsupportedParameter`），且**本次游戏会话内不会重试** —— 表现为 DLSS 调试叠加层消失、超分回到游戏原版 FSR2，必须重启游戏。原因是桥把这几档的显示/渲染比（≈1.0–1.3）一律映射成 DLSS 的 `UltraQuality` 档，而该档只接受固定比例。主分支已修复（建 feature 前把该档兜底为 `MaxQuality`，渲染精度 `0.9` 实测由失败转为正常），修复随下一版发布；在此之前渲染精度用 `0.7` 及以下可以避开（`0.7` 已实测正常，更低档未逐一验证）。

### N 卡上 OptiScaler 与 ReShade 同时启用可能不稳定

> [!WARNING]
> **单独使用 OptiScaler、或单独使用 ReShade，都没有问题；两者同时启用时，在 NVIDIA 环境下可能出现异常或不稳定。**

这取决于二者的加载顺序与 N 卡驱动之间的交互，与本项目代码无关——本项目只负责按默认顺序把它们加载起来。

若遇到异常：

- **先单独排查**：暂时只启用其中一个，确认问题是否消失；
- 到 [OptiScaler 官方仓库](https://github.com/optiscaler/OptiScaler) 或本项目 [Issues](https://github.com/AizawaHikaru233/genshin_fsr_brigde/issues) 反馈，并附上游戏目录下的 `OptiScaler.log` 与 `ReShade.log`；
- 若仍不稳定，建议**二者只保留一个**：FSR Bridge 自身的 FSR4/FSR3/FSR2 与 N 卡上的 DLSS 都不依赖它们——需要 XeSS / FSR4 INT8 时启用 OptiScaler，需要 HDR 时启用 ReShade。

### TextureLoader 在 N 卡上不推荐（可能丢失贴图 Mod）

**TextureLoader 在 N 卡上不推荐使用，但没有被封锁：仍然可以手动开启。**

**N 卡极大概率会出现替换的贴图纹理 mod 加载丢失的问题，而不是完全不可用；但不推荐用，运气好的时候可以正常使用，没有找到特定条件。**

<details>
<summary><b>为什么 N 卡上替换贴图 Mod 可能加载丢失？（排查记录）</b></summary>

项目作者没有 N 卡，只能依靠 QQ 群群友协助反复测试，始终无法定位根因——已排除 mod 贴图文件本身（3139 个 DDS 全量校验均为合法 BC3）、格式与 SRV 视图处理（N 卡日志字段与 A 卡逐项一致且 `hr=0`）、哈希匹配与 ini 覆盖、线程路径（两机同构）、跨机文件差异（FNV 指纹逐位一致）、alpha 通道内容，以及初始数据缓冲被后继加载复用（该缺陷已修复，但 N 卡画面仍异常）。唯一无法在本地复现的环节是 **N 卡驱动的纹理创建 / 上载时机**。

</details>

因此发布包一律按下列方式处理：

- **TextureLoader 的配置项与安装项始终可见、可手动开启**：芙芙启动器插件包与 GitHub 发布包不再按显卡隐藏或强制停用该组件；在 N 卡上选择/打开它时会给出「不推荐」的提示，仅此而已。
- **在 N 卡上所有自动路径都不会主动开启它**：N 卡的「一键安装全部模块」不含 TextureLoader（必须手动输入 5 才会装上）、恢复出厂设置、还原配置 / 应用配置模板、配置缺失或配置损坏时的默认值都不会开启它——你没手动启用过时它保持**关闭**，已手动启用的也不会被这些路径替你关掉。只有你显式启用（安装时手动选择模块 5、在插件配置界面打开开关，或命令行传入 `-EnableTextureLoader`）才会加载该 DLL。
- **想彻底修复的 N 卡用户**：欢迎自行拉取本仓库源码修复，然后提交合并请求（Pull Request）。
- **也可以赞助作者一张 NVIDIA 显卡**，作者会尝试定位并修复该问题。

> [!NOTE]
> A 卡用户不受影响：交互式安装仍会询问是否启用（默认否），之后可在插件配置界面随时开关。「一键安装全部模块」会自动包含它（N 卡除外——N 卡上需手动选择模块 5）。

### TextureLoader 支持范围

**TextureLoader 当前只支持「纯纹理贴图类」Mod，不支持「模型类」Mod。**

| 类型 | 支持 | 说明 |
|---|---|---|
| **纯纹理贴图**（DDS / GDDS） | ✅ 支持 | 以 3DMigoto 兼容 `hash=` 匹配，替换纹理像素内容 |
| 模型 / 网格替换（mesh、`.buf`、`.ib`） | ❌ 暂不支持 | 需 hook 顶点/索引缓冲与绘制调用，本组件不介入 |
| 骨骼 / 动画修改 | ❌ 暂不支持 | 同上 |
| 材质 / 着色器替换 | ❌ 暂不支持 | 需 hook shader 编译或材质常量 |
| `[CommandList*]` / `[Present]` 等绘制阶段指令 | ❌ 暂不支持 | 未实现绘制命令重放 |

哈希算法逐字移植自 3DMigoto，所以 **mod 作者预生成的 `hash=` 可直接复用**；
但**执行能力远小于 3DMigoto** —— 后者是完整的绘制拦截与命令重放框架，
本组件只实现了"纹理创建时替换像素"这一条路径。

> [!NOTE]
> 若 Mod 同时包含贴图与模型，**贴图部分会生效、模型部分不会** ——
> 表现为"贴图变了但外形没变"，这不是缺陷，是当前功能边界。
> 完整说明见 [`TextureLoader/README.md`](TextureLoader/README.md#支持范围)。

## 仓库结构

| 目录 | 说明 |
| --- | --- |
| 仓库根目录 | FSR Bridge 源码、配置与构建文件。 |
| `AntiPlayerMosaic/` | 反虚化、隐藏 UID 与水下马赛克修复插件。 |
| `FufuGraphicsPlugin/` | 芙芙启动器的bootstrap、配置文件和安装脚本。 |
| `TextureLoader/` | 3DMigoto 兼容纹理替换 / Mod 加载器（DDS + GDDS，**仅纯纹理贴图类 Mod**）。 |
| `Installer/` | 图形安装器（Tauri 2 + Rust + WebView2）：管理注入链、组件版本、组件日志与插件包自更新。 |
| `SharedResources/` | 随包分发的运行时资源与组件归档。原神专用 RenoDX HDR 滤镜 Add-on 及其再分发授权记录归档于 `SharedResources/ReShade/runtime/reshade-shaders/`。 |

## 使用方法

> [!WARNING]
> 本插件包**仅面向 Windows 10 1809+ / Windows 11**，未做 Linux 兼容：图形安装器依赖 WebView2 运行时，
> 在 Wine / Proton 下无法运行（双击后立即退出）。Linux 用户请走下方的
> **Linux 安装 / Windows 手动安装**流程。

### Windows 图形安装器

1. 从 [Releases](https://github.com/AizawaHikaru233/genshin_fsr_brigde/releases) 下载**最新版本**的插件包，
   解压到**不含中文或非法字符**的目录（`GenshinFSRBridgeInstaller.exe` 必须和 `payload\` 同级）。
2. 双击 `GenshinFSRBridgeInstaller.exe`。不需要管理员权限，也不会往系统目录写东西。
3. 点「更换…」选择原神安装目录，安装器会自己扫注册表和常见路径。
4. 勾选**要启用的组件**，点「保存」——这一步把选中组件的绝对路径写进
   `payload\FpsUnlocker\fps_config.json` 的注入链（`DllList`），游戏目录里不会多出 DLL。

   - **只需替换超分模型** → 至少勾 **Dx11FsrBridge**（必装，默认已勾）
   - **需要 DLSS（N 卡）** → 只勾 **Dx11FsrBridge** 就够：超分输入类型保持 **Auto**（或选 **NVNGX**），
     安装器会顺带把 `nvngx_dlss.dll` 补到 `payload\NVIDIA\DLSS\`；说明见
     「[N 卡不接 OptiScaler 也能开 DLSS](#n-卡不接-optiscaler-也能开-dlssngx-后端)」
   - **需要 XeSS（或非 N 卡想用 DLSS 接口）** → 再勾 **OptiScaler**
   - **需要 HDR 增强** → 勾 **ReShade + RenoDX**（N 卡同时开 OptiScaler 会提示兼容性风险）

5. 点「启动游戏」。安装器会在 `payload\FpsUnlocker\` 原地拉起解帧工具，由它注入并启动游戏。
   之后直接双击桌面快捷方式（安装时可选）或从启动器启动即可。

> [!IMPORTANT]
> **游戏内设置（必须）**：启用 `FSR2` 抗锯齿，且渲染精度需**低于 `1`**。

GitHub 发布包内置 FPS Unlocker 与 OptiScaler；缺组件时安装器会在「插件配置」里给出「下载」按钮，
当场从官方上游补齐（ReShade 来自 reshade.me，其余来自本仓库 Releases），不需要重下整包。
本地分发包需要自行补齐相应组件。

旧的 PowerShell 安装脚本（`一键配置.bat` / `GenshinFSRBridgeTools.bat`）不再随包分发；
需要旧流程时可用 `Build-OnlineInstaller.ps1 -ScriptInstaller` 自行打包。

### Linux 安装 / Windows 手动安装

1. 从 [Releases](https://github.com/AizawaHikaru233/genshin_fsr_brigde/releases) 下载**最新版本**的插件包，
   解压到**不含中文或非法字符**的目录。
2. 找一个**支持在 Linux + Wine/Proton 环境下给原神注入 DLL** 的启动器。
   （Windows 上改用其它支持 DLL 注入的启动器时，同样参考本流程。）
3. 安装组件：

   - **只需替换超分模型** → 至少安装 **Bridge**
   - **需要 DLSS（N 卡）** → 仍然只需 **Bridge**，但**必须**自备 `nvngx_dlss.dll`，放进
     `payload\Bridge\`、`payload\NVIDIA\DLSS\` 或 `payload\OptiScaler\Optiscaler\`（发布包不内置它）
   - **需要 XeSS（或非 N 卡想用 DLSS 接口）** → 还需安装 **OptiScaler**

**注入顺序**：**Bridge 必须先于 OptiScaler**；其他插件没有严格要求。

手动注入 OptiScaler 时，推荐二选一：

- 把 `OptiScaler.ini` 中 **`[Libraries]`** 段的 **`OptiDllPath`** 改为**超分组件所在目录**
  —— 即含 `amd_fidelityfx_upscaler_dx12.dll` 的那个目录。它**不一定**是 `OptiScaler.dll` 所在目录：

  | OptiScaler 版本 | 布局 | `OptiDllPath` 应填 |
  |---|---|---|
  | 0.9.x | 平铺：组件与 `OptiScaler.dll` 同层 | `OptiScaler.dll` 所在目录 |
  | 0.10 每夜版 | 嵌套：组件在 `OptiScaler\` 子目录 | 该 `OptiScaler\` 子目录 |
- 按 OptiScaler 官方推荐方式，把**整套文件**复制到游戏主程序所在目录，再指定注入 DLL。

> [!IMPORTANT]
> 注意 `OptiScaler.dll` 与 `OptiScaler.ini` **两种布局下都在根层**（OptiScaler 从自身所在目录读 ini），
> 所以**不要**直接把 ini 所在目录当作 `OptiDllPath`。填错会导致 OptiScaler 注入成功
> 却找不到任何超分后端（"接管了却无法启用"），退出时还可能 DETACH 卡死、进程残留。

游戏主程序按发行版区分：

| 发行版 | 主程序 |
|---|---|
| 国服 | `YuanShen.exe` |
| 国际服 | `GenshinImpact.exe` |

### 组件说明与路径

`Dx11FsrBridge.dll` 独立 hook 原神的 FSR2 调用并转接到 AMD FFX12 SDK，在支持的显卡上直接实现
FSR4/FSR3/FSR2 超分，**无需 OptiScaler 等外部插件**；RTX 显卡上还可以切到内置 NGX 后端直接输出
**DLSS**（同样不需要 OptiScaler，但需要 `nvngx_dlss.dll`，见上文）。可选接入
[OptiScaler](https://github.com/optiscaler/OptiScaler) 扩展超分类型（XeSS、FSR4 INT8 等；非 N 卡也可借它提供 DLSS 接口）。
安装包已按默认顺序配置好组件加载，通常无需手动指定；`AntiPlayerMosaic.dll` 为可选的反虚化 / UID 隐藏插件。

接入 OptiScaler 与 ReShade 后，它们的运行配置位于各自组件目录。OptiScaler 的 DLL 与日志路径、
ReShade 的着色器 / 纹理 / Preset / 截图路径均使用**相对路径**，避免安装目录含中文时被第三方配置保存逻辑错误转码。
只有游戏目录中用于定位外置 ReShade 目录的 `[INSTALL] BasePath` 在跨目录或跨盘安装时必须使用动态生成的绝对路径。

## 构建

需要 Visual Studio（含 C++ 桌面开发组件）、Windows SDK 和 CMake 3.20 或更新版本（Ninja 生成器）。发布配置需要仓库内的 `Dx11FsrBridge\third_party` 目录，其中包含 FFX12 ffx-api 头文件、Microsoft Detours 构建依赖与 NVIDIA NGX 头文件。

还要 Rust 工具链（`cargo`）来编图形安装器：先跑一次 `Installer\app\build-app.ps1` 生成 `Installer\app\GenshinFSRBridgeInstaller.exe`，打包脚本会直接取它；没有这个 exe 时会报错提示。

脚本固定 OptiScaler v0.9.5，

```powershell
powershell -ExecutionPolicy Bypass -File .\tools\Update-UpstreamComponents.ps1 -WorkspaceRoot .
```

本地构建需自行补齐所需组件。

然后构建全部发行包：

```powershell
powershell -ExecutionPolicy Bypass -File .\Build-OnlineInstaller.ps1 -Configuration Release
```

需要先更新组件再打包时可合并为 `-FetchUpstream`。四个自有 DLL（Bridge / AntiPlayerMosaic / TextureLoader / FufuGraphicsPlugin）由构建脚本以 Ninja 生成器自动编译，无需手动执行 cmake。

### 代码签名（可选）

自有二进制默认**不签名**。要签，先在本机生成一把自签名代码签名证书（只写文件，不写入证书存储）：

```powershell
$env:FSR_SIGN_PFX_PASSWORD = '<口令>'
pwsh -File .\scripts\New-SigningCertificate.ps1
```

然后带着同一个环境变量打包即可 —— 脚本会签 4 个自有 DLL 与图形安装器，并回读校验签名、哈希、签名者指纹与时间戳：

```powershell
$env:FSR_SIGN_PFX_PASSWORD = '<口令>'
pwsh -File .\Build-OnlineInstaller.ps1 -Configuration Release
```

不配证书时打包照常进行，但会打印一次"本次产物未签名"的警告；配了证书却签失败会**直接中止**（`-RequireSigning` 可强制要求签名）。也可以单独签已编译好的产物：`pwsh -File .\scripts\Sign-Binaries.ps1`（加 `-VerifyOnly` 只校验）。上游组件（OptiScaler / ReShade / DLSS / FFX / FPS Unlocker）一律不签。

⚠️ 自签名**不等于可信**：没把证书导入「受信任的根证书颁发机构」的机器上仍显示"未知发布者"，也拿不到 SmartScreen 信任；要让提示消失，把生成的 `.cer` 用 `certutil -addstore Root` 与 `-addstore TrustedPublisher` 导入。私钥（`.pfx`）默认生成在仓库外的 `%LOCALAPPDATA%\FSR\signing\`，**不要提交、不要随包分发**。想把私钥放在别处（云盘、移动硬盘等）：在 `%LOCALAPPDATA%\FSR\signing\pfx-path.txt` 里写一行 PFX 完整路径即可，打包脚本与签名脚本都按这一行解析（仓库里不出现任何本机路径）。

## 日志与问题反馈

Bridge 和反虚化组件默认会保留错误日志（接入 OptiScaler/ReShade 时它们也会保留各自日志）。每次重新运行会覆盖上一轮日志。
遇到游戏无法启动、FSR 无法激活、切换超分后闪退或其他异常时，请在复现后不要再次启动游戏，并提供：

| # | 文件 / 信息 | 适用场景 |
| :---: | --- | --- |
| 1 | `payload/Bridge/Dx11FsrBridge.log` | **必须** |
| 2 | `payload/Bridge/ngx/nvngx.log` 与同目录的 `nvngx_dlss_*.log` | 使用内置 DLSS（NGX 后端）时；目录以日志里 `ngx_core appdata=` 那行为准 |
| 3 | `payload/OptiScaler/OptiScaler.log` 与 `payload/OptiScaler/OptiScaler.ini` | 使用 OptiScaler 时 |
| 4 | `payload/ReShade/ReShade.log` | 涉及 ReShade 时 |
| 5 | `payload/AntiPlayerMosaic/AntiPlayerMosaic.log` | 涉及反虚化、UID 或水下马赛克时 |
| 6 | `payload/TextureLoader/TextureLoader.log` | 涉及纹理替换 / Mod 加载时 |
| 7 | 芙芙插件目录下的 `FSR-Bridge-Plugin.log` | 使用芙芙启动器插件时 |
| 8 | 显卡型号、游戏版本、异常发生阶段和所选超分模式 | — |

需要进一步排查时，可临时将 `OptiScaler.ini`（接入 OptiScaler 时）中 `Log` 下的 `LogLevel` 改为 `1（Debug）`或 `0（Trace）`，但诊断结束后应恢复正式配置以避免额外开销。

排查内置 DLSS 时，可把 `payload\Bridge\Dx11FsrBridge.ini` 的 `[Dx11FsrBridge] NgxLogLevel` 从默认 `1` 调到 `2`（info）或 `3`（debug）；默认 `1` 只记录错误级的取证行（`ngx_core …` 与 NGX 自己的返回码）。

> [!CAUTION]
> 不要把游戏账号、登录信息或包含个人信息的截图提交到公开 Issue。

## 第三方组件

- FFX12 ffx-api 头文件与 Microsoft Detours 仅作为构建依赖，保留各自原始许可证与声明。
- NVIDIA NGX（DLSS）头文件同样仅作为构建依赖（编译可选的 DLSS 后端），来源、固定版本与 SHA-256 见 `Dx11FsrBridge/third_party/ngx/NOTICE.md`。它按 NVIDIA RTX SDKs License 授权，**不由 GPL-3.0-or-later 覆盖**；许可原文随该目录与发布包内 `payload/Bridge/NVIDIA-NGX-SDK-LICENSE.txt` 一并提供。
- OptiScaler 是独立项目：<https://github.com/optiscaler/OptiScaler>。
- 本地分发包需要自行补齐相应组件，并遵守各组件授权要求。
- 本项目不包含 NVIDIA DLSS 与 AMD FSR SDK 运行时二进制（`_nvngx.dll` 由显卡驱动提供，`nvngx_dlss.dll` 由安装器在用户机器上获取，也可自行下载后放进上文列出的目录）。

## 许可证

本项目采用 [GPL-3.0-or-later](Dx11FsrBridge/LICENSE)。你可以使用、修改和再分发代码；分发修改版本时必须同时提供对应完整源码，并以 GPL-3.0-or-later 发布。

## 赞赏与支持

如果这个项目帮到了你，可以用微信扫下面的赞赏码请我喝杯咖啡。**赞赏完全自愿，与能否使用、功能多少无关。**

<div align="center">
  <img src="assets/readme/wechat-reward.png" alt="微信赞赏码" width="320">
</div>

**关于赞赏的声明**

- 本项目全部功能免费开源（GPL-3.0-or-later），**没有付费版、会员制，也不存在「赞赏后解锁」的内容**；赞赏与否不影响任何功能、更新与发布节奏。
- 赞赏属于**无偿赠与**，不构成购买、订阅或服务承诺，**不附带**技术支持优先级、定制开发或「问题必解」义务。问题反馈照常走 [Issues](https://github.com/AizawaHikaru233/genshin_fsr_brigde/issues)。
- 赞赏码仅用于微信扫码转账；本项目**不会**因赞赏向你索取任何个人信息（手机号、收货地址、游戏账号等一律不需要）。
- 本项目是个人非官方项目，与游戏官方（miHoYo / HoYoverse）及其他第三方组件作者无隶属或授权关系，赞赏不代表任何官方认可。
- 若赞赏码失效或显示异常，请在 Issues 中告知。

<div align="center">
  <sub>Genshin FSR Bridge · GPL-3.0-or-later · <a href="https://github.com/AizawaHikaru233/genshin_fsr_brigde/releases">Releases</a> · <a href="https://github.com/AizawaHikaru233/genshin_fsr_brigde/issues">Issues</a></sub>
</div>
