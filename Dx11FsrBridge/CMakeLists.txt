cmake_minimum_required(VERSION 3.20)

# 版本号**全仓库唯一事实源** = 仓库根 `../Version.cmake`（2026-09-28 用户要求：
# **所有自有组件的版本号同步迭代**，本组件本次无内容改动也照样跟号）。
# ⇒ 改版本只改 `Version.cmake` 一行；`.rc` 通过下面生成的头读取，不再手写。
# 组件目录不能单独拷出构建：事实源缺失时**显式失败**，不静默退回本地硬编码。
if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../Version.cmake")
    message(FATAL_ERROR "缺少自有组件版本单一事实源：${CMAKE_CURRENT_SOURCE_DIR}/../Version.cmake（请使用完整仓库检出）")
endif()
include("${CMAKE_CURRENT_SOURCE_DIR}/../Version.cmake")
project(Dx11FsrBridge VERSION ${FSR_SUITE_VERSION} LANGUAGES C CXX RC)

# 生成版本头供 .rc 使用（生成到构建目录，避免污染源码树）。
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/Version.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/Version.h"
    @ONLY)

# ⚠️⚠️ 宏名**严重误导**（2026-09-27 复核确认）：`EXPERIMENTAL` 听起来像"实验开关、
#      可以关掉"，但它包的**全是生产主干**：
#        - `try_fsr2_translation_draw`（draw 翻译派发主链）
#        - `fsr2_family_skip`（合成族预处理跳过，ini 里 FbFamilySkip 默认 =1）
#        - `Fsr2TranslationMode` 的 mode-2 按需识别路径
#        - **`FbTransparentJitter` 的 ini 读取点物理上位于该宏块内（3864…4327 行）**
#        - 以及整个 FSR2 键组（FbUpscale*/Fsr2*/FbTransparentJitter/FbDrawEntryFilter/Il2Cpp 钩子…）
#      ⇒ **在 Release 里把它置 OFF 会让上面整片静默失效、且没有任何报错** ✗
#      ⇒ **本开关不是诊断开关**：不要与 `DX11FSRBRIDGE_DIAGNOSTICS` 混淆，
#        更不要在发布构建里关掉它。如需改名请当作"改构建接口"单独评审（本轮刻意不改名）。
option(DX11FSRBRIDGE_RELEASE_RUNTIME "Build the release runtime" ON)
option(DX11FSRBRIDGE_BUILD_FAMILY_TEST "Build the FbFamilyTakeover state-machine test" OFF)
# 统一测试开关（2026-09-19）。
#
# 背景：仓库有 7 个 `*Test.cpp`，但此前**只有** `FbFamilyTakeoverTest` 接了 CMake
# （且需单独开 `DX11FSRBRIDGE_BUILD_FAMILY_TEST`）。其余 6 个被 git 跟踪却**从不编译**
# —— 会静默腐烂（改坏也没人知道），而它们恰是唯一能自动验证核心逻辑的东西。
#
# 这里接入**无需 FFX SDK 头**的两个：
#   - `Il2CppCallSiteHookTest`  —— 只需 `Il2CppCallSiteHook.cpp`
#   - `FfxBackendTest`        —— 只需 `FfxBackend.cpp`（其 `FfxBackend.h`
#     仅依赖 <cstdint>/<string>，不需要 ffx_api 头）
#
# **未接入**（原因已核实，非疏漏）：
#   - 历史参考表（GPU id → 架构）已删除：其被测函数在生产代码中已不存在，见提交历史
# 先保证"能无外部依赖编译"的测试进 CI。
option(DX11FSRBRIDGE_BUILD_TESTS "Build the SDK-free unit tests (il2cpp callsite, ffx12 backend)" OFF)

# ---- 诊断/探针代码开关（2026-09-27）----
#
# 目的：把**所有诊断/探针代码**挡在**发布构建之外**：
#   - `FbPerfProbe`（分段性能探针，`PerfProbe.h` 约 2000 行 + 散在 5 个文件里的埋点）
#   - `FbInputDump`（FSR2 输入纹理抓帧）
#   - 各类 `*Probe*` / `Trace*` / `Dump*`（HDR 探针、像素着色器追踪、纹理创建追踪、
#     相似度探针、GPU timing、early-output 探针……）
#
# 语义：
#   OFF（默认 = 发布构建）⇒ 诊断代码**完全不参与编译** ⇒ 产物里连诊断字符串都没有；
#   ON （开发/排查构建）  ⇒ 诊断代码照旧编译，`PerfProbeTest` / `FbInputDumpTest`
#                            这两个诊断专用 test target 也一起建出来。
#
# ⚠️ 源码树**一个文件都不删**：排除全靠本开关 +
#    `#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)`，所以将来排查问题
#    打开开关就拿到全部工具（与"删掉"在发布产物上等价，但保留了工具）。
#
# ⚠️ Debug 配置**自动**视为开发构建：单配置生成器（Ninja / Makefile）下
#    `CMAKE_BUILD_TYPE=Debug` ⇒ 自动打开本开关，不需要额外传参。
#    多配置生成器（VS / Xcode）下 `CMAKE_BUILD_TYPE` 为空 ⇒ 请显式传
#    `-DDX11FSRBRIDGE_DIAGNOSTICS=ON`。
option(DX11FSRBRIDGE_DIAGNOSTICS
    "Compile diagnostics/probes (FbPerfProbe, FbInputDump, *Probe*, Trace*, Dump*) - keep OFF for release" OFF)

# ---- 诊断：强制 NGX 放手（仅实机取证；默认关，不进发布）----
option(DX11FSRBRIDGE_FORCE_NGX_RELEASE "Force NGX global release after first successful init (diagnostic only, keep OFF for release)" OFF)

# ---- D3D11 NGX（DLSS 超分）后端开关 ----
# NGX 头已随仓库分发（`third_party/ngx/`，许可与来源见该目录 `NOTICE.md`）⇒ 全新检出默认
# 就能编出 NGX 构型，与发布包一致。仍保留「头缺失 ⇒ 自动降级为 OFF，只打一行 STATUS、
# 不 FATAL」这条兜底：显式删掉头文件或裁剪仓库时，其余部分必须仍能构建。
option(DX11FSRBRIDGE_ENABLE_NGX "Build the D3D11 NGX (DLSS) backend" ON)
# 2026-12-20（NGX DLSS-G Phase 1）：NGX DLSS-G（帧生成）运行期开关。
# 默认 ON；仅当 NGX 与 Streamline 头（third_party/streamline/sl.h）同时就绪时实际编译
# NgxDlssG.cpp（缺失头时只打 STATUS 降级，严禁 FATAL）。纯逻辑层 NgxDlssGTest 无条件构建。
option(DX11FSRBRIDGE_ENABLE_DLSSG "Build NGX DLSS-G (Frame Generation) runtime" ON)

set(DX11FSRBRIDGE_DIAGNOSTICS_ON ${DX11FSRBRIDGE_DIAGNOSTICS})
if(NOT DX11FSRBRIDGE_DIAGNOSTICS_ON AND CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(DX11FSRBRIDGE_DIAGNOSTICS_ON ON)
    message(STATUS "Dx11FsrBridge: CMAKE_BUILD_TYPE=Debug ⇒ 自动启用诊断开关（开发构建）")
endif()
if(DX11FSRBRIDGE_DIAGNOSTICS_ON)
    message(STATUS "Dx11FsrBridge: 诊断/探针代码 **参与编译**（DX11FSRBRIDGE_ENABLE_DIAGNOSTICS=1）")
else()
    message(STATUS "Dx11FsrBridge: 诊断/探针代码 **排除出编译**（发布构建）")
endif()

# The bridge deliberately uses the deployed ffx-api runtime provider.  The
# static open-SDK host was tested in-game and produced a black output, while
# this provider has a known-good render path and exposes 2.3.4/3.1.5/4.1.1.
#
# 头文件来源：AMD FidelityFX SDK。其许可限定"binary form only"再分发，故不
# vendor 进仓库；默认取 OptiScaler 源码树的 FidelityFX-SDK-v2 子模块，并在
# 配置阶段 staging 到构建目录（保持 SDK 的 api/include 与 upscalers/include
# 两层结构——ffx_upscale.h 内部用 "../../api/include/ffx_api.h" 相对包含，
# 扁平化会破坏它）。
# 前置：git -C OptiScaler-src submodule update --init external/FidelityFX-SDK-v2
# 也可用 -DFFX_SDK_KIT_ROOT=<...>/Kits/FidelityFX 指定其它 SDK 快照。
set(FFX_SDK_KIT_ROOT
    "${CMAKE_CURRENT_SOURCE_DIR}/../OptiScaler-src/external/FidelityFX-SDK-v2/Kits/FidelityFX"
    CACHE PATH "Path to the FidelityFX SDK Kits/FidelityFX directory")
set(FFX_API_STAGE_ROOT
    "${CMAKE_BINARY_DIR}/ffx-sdk-stage"
    CACHE PATH "Build-time staging root for the FidelityFX SDK headers")
if(EXISTS "${FFX_SDK_KIT_ROOT}/api/include/ffx_api.h" AND
   EXISTS "${FFX_SDK_KIT_ROOT}/upscalers/include/ffx_upscale.h")
    # file(COPY <dir>) 复制的是目录内容，故显式给出目标子目录以保留 SDK 层次。
    file(COPY "${FFX_SDK_KIT_ROOT}/api/include/" DESTINATION "${FFX_API_STAGE_ROOT}/api/include")
    file(COPY "${FFX_SDK_KIT_ROOT}/upscalers/include/" DESTINATION "${FFX_API_STAGE_ROOT}/upscalers/include")
endif()
if(EXISTS "${FFX_SDK_KIT_ROOT}/framegeneration/include/ffx_framegeneration.h" AND
   EXISTS "${FFX_SDK_KIT_ROOT}/framegeneration/include/dx12/ffx_api_framegeneration_dx12.h")
    file(COPY "${FFX_SDK_KIT_ROOT}/framegeneration/include/" DESTINATION "${FFX_API_STAGE_ROOT}/framegeneration/include")
endif()
set(FFX_API_INCLUDE_ROOT "${FFX_API_STAGE_ROOT}/api/include")
set(FFX_UPSCALER_INCLUDE_ROOT "${FFX_API_STAGE_ROOT}/upscalers/include")
set(FFX_FG_INCLUDE_ROOT "${FFX_API_STAGE_ROOT}/framegeneration/include")
if(NOT EXISTS "${FFX_API_INCLUDE_ROOT}/ffx_api.h" OR
   NOT EXISTS "${FFX_UPSCALER_INCLUDE_ROOT}/ffx_upscale.h")
    message(FATAL_ERROR "FidelityFX ffx-api headers were not found under ${FFX_API_STAGE_ROOT} "
        "(init OptiScaler-src submodule external/FidelityFX-SDK-v2, or pass -DFFX_SDK_KIT_ROOT=...)")
endif()

# 2026-11-23（诊断探针 / 审核 R7）：侧车 trace 探针的**构建期门控**。
#
# 为什么必须门控：AGENTS.md §二.5「诊断默认关」、§四.E「生产应为关」。本探针会在**每个用户**
# 的游戏目录里留 `_tj-trace.txt` / `_tj-trace.err` —— 从本树直接打发布包就会变成所有用户都带上。
# 默认 OFF ⇒ 发布构建里 TjTraceProbe.cpp 不进编译、tjtrace::write 全部是头文件里的内联空实现
# （见 TjTraceProbe.h），产物里连 `_tj-trace.txt` 这个宽字符串都不会有。
#
# ⚠️ 残留如实交代（2026-11-23 / 审核 MINOR-3）：OFF 构建**不是**"一行不留"——实测 11 个 stage
#   字面量留在产物里（21 个里剩 11 个；ON 构建 21/21 全在）。逐条归属：
#     · 10 个来自 TransparentJitterHook.cpp：`if (auto p = g_probe_sink.load()) p("tj_...")` 那批
#       调用点仍会编译（g_probe_sink 恒 nullptr ⇒ 空转；每次 shutdown 约 20 次原子读 + 少量分支）；
#     · 1 个（`tj_sink_gate`）来自 Dx11FsrBridge.cpp 的 `transparent_jitter_log()` —— 它的
#       `tj_sink_called` 字面量被编译器折掉了，但 `tj_sink_gate` 连同 `enabled=unknown` /
#       `line_tag=%s` 那串格式字面量留下了（实跑实测，不是推测）。
#   它们不产生任何 I/O、不取锁、不分配，故不违反 §二.5 的发布红线；但**不要**把它说成零残留。
#   已宏门控的部分（确实消失）：`tj_probe_sink()` 函数体、`set_probe_sink()` 调用、整个
#   TjTraceProbe.cpp（`_tj-trace.txt` / `_tj-trace.err` 宽串、`phase=`、`dropped=%llu` 均查不到）。
# 排查时打开：`-DDX11FSRBRIDGE_TJ_TRACE_PROBE=ON`。
option(DX11FSRBRIDGE_TJ_TRACE_PROBE
    "Compile the transparent-jitter sidecar trace probe (_tj-trace.txt/_tj-trace.err) - keep OFF for release" OFF)

add_library(Dx11FsrBridge SHARED
    Dx11FsrBridge.cpp
    BridgeLogger.cpp
    # 2026-11-23（诊断探针）：侧车 trace 写入单元（只用 kernel32、**常态不取锁**、不碰 CRT 流）。
    # （不写成绝对的"不取锁"：进程曾调 setlocale 时 UCRT 的 snprintf 会取 __acrt_locale_lock；
    #  例外与依据见 TjTraceProbe.h 顶部"纪律"第 2 条。）
    # 独立 TU 的理由见 TjTraceProbe.h 顶部：Dx11FsrBridge.cpp / BridgeLogger.cpp /
    # TransparentJitterHook.cpp 三方都要写 trace，而 BridgeLogger.cpp 刻意不 include 桥的头。
    # ⚠️ 刻意**不**加进 TransparentJitterHookTest 的源列表。诚实表述：这**不是**链接层保证
    #    ——g_probe_sink 定义在 TransparentJitterHook.cpp，而测试 target 编译了那个 TU，
    #    静态初始化必然发生。真正的保证是**调用约定**：测试从不调用 set_probe_sink，
    #    故 g_probe_sink 保持初值 nullptr，所有 if (auto p = g_probe_sink.load()) 分支都空转。
    #    2026-11-23（审核 R7）：本 TU 改为**由 option 门控**，见下方 target_sources。
    Dx11FsrBridge.rc
    RenderScaleMenu.cpp
    FbFamilyTakeover.cpp
    Il2CppCallSiteHook.cpp
    TransparentJitterHook.cpp
    FfxBackend.cpp
    NgxParamMap.cpp
    NgxProviderPick.cpp
    # 2026-12-18（NPC 名牌拖影根治）：超分前分流到透明 OverlayRT + 超分后合成（正式模块，含发布构型）。
    NameplateOverlay.cpp
    # 2026-12-18（实验性角色描边倍率调节）：一次性 DXBC VS 修补器（正式模块，含发布构型）。
    OutlineWidthPatcher.cpp
    # 2026-12-18（PS5 体积云解锁）：可选放行 Cloud_Switcher.m_PS5Only 体积云海（正式模块，默认开）。
    VolumetricCloudUnlock.cpp
    # 2026-12-19（自适应负 MipLODBias 与强制各向异性过滤）：默认双关（off / 0），正式模块。
    SamplerMipBias.cpp
    # 2026-12-20（Phase 1 DX11 帧生成前置）：共享 BackBuffer D3D12 Flip 交换链代理（默认 0）。
    D3D12SwapChainProxy.cpp
    # 2026-12-25（Feat #1）：AMD Anti-Lag 2（DX12 + FFX 4.0.2 帧生成原生协同 + 纯 D3D11 回退）。
    AmdAntiLag2.cpp
    # 2026-12-25（参考 dlssg-to-fsr3）：AMD 驱动内置 FSR4 帧生成 Provider 升级代理。
    AmdFfxDriverUpgrade.cpp
    # 2026-12-25（Feat OSD v2）：基于 Dear ImGui 的轻量化内置 OSD 叠加层与 FPS 浮窗。
    BridgeOsd.cpp
    # 2027-01-02（CO-LIVE-DSV-DEPTH-01）：同帧实时场景 DSV 深度追踪器（ON/OFF 均编，零日志/Detours 依赖）。
    LiveDsvDepthTracker.cpp
    third_party/imgui/imgui.cpp
    third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp
    third_party/imgui/imgui_widgets.cpp
    third_party/imgui/imgui_impl_win32.cpp
)

# ⚠️ `FbInputDump.cpp`（抓帧诊断）**只在诊断构建里**进源列表：
# 发布构建 ⇒ 这个 .cpp 一行都不编译 ⇒ `FbInputDump*` 9 个 ini 键名、
# `fsr2_input_dump*` / `fb_input_dump` 等字符串全部不会进产物。
# 源码文件本身**保留在仓库里**（不删），靠本开关切换。
if(DX11FSRBRIDGE_DIAGNOSTICS_ON)
    target_sources(Dx11FsrBridge PRIVATE FbInputDump.cpp)
    # 2026-12-04（阶段 6-3a）：GPU 拷贝计时段（原 NgxBackend.cpp 的 S8 段，372 行）外移成独立 TU。
    #   与上一行同一开关：release 构型这个 .cpp 一行都不编译 ⇒ 产物里连 copy_gpu 字符串都没有。
    target_sources(Dx11FsrBridge PRIVATE NgxDiagCopyGpu.cpp)
    # 2026-12-18（NPC 名牌拖影取证）：单帧 ColorRT 写入抓录 + 可选 PS 跳过验证探针（仅诊断构型）。
    target_sources(Dx11FsrBridge PRIVATE NameplateProbe.cpp)
    # 2027-01-01（CO-RESEARCH-01 M1）：原始输入边界只读诊断探针（仅诊断构型；默认关闭）。
    target_sources(Dx11FsrBridge PRIVATE ResearchCapture.cpp ResearchFrameTrace.cpp)
    # 2027-01-02（Issue #58）：最小仅诊断 Shader Dump 探针（仅诊断构型；默认关闭）。
    target_sources(Dx11FsrBridge PRIVATE ResearchShaderDump.cpp)
endif()

# 侧车 trace 探针：**只在显式打开时**进源列表并定义宏（默认 OFF ⇒ 一行都不编译）。
# 与 DX11FSRBRIDGE_DIAGNOSTICS 刻意解耦：那个开关带的是 FbPerfProbe/FbInputDump 那一批，
# 本探针要能单独开关（它写的是进程退出期的落盘证据，与帧内诊断无关）。
if(DX11FSRBRIDGE_TJ_TRACE_PROBE)
    target_sources(Dx11FsrBridge PRIVATE TjTraceProbe.cpp)
    target_compile_definitions(Dx11FsrBridge PRIVATE DX11FSRBRIDGE_TJ_TRACE_PROBE=1)
    message(STATUS "Dx11FsrBridge: 侧车 trace 探针 **参与编译**（DX11FSRBRIDGE_TJ_TRACE_PROBE=1）")
else()
    message(STATUS "Dx11FsrBridge: 侧车 trace 探针 **排除出编译**（发布构建；调用点为空实现）")
endif()

# 诊断开关宏：只有打开时才定义（发布构建**不定义** ⇒ 所有
# `#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)` 块整体不参与编译）。
if(DX11FSRBRIDGE_DIAGNOSTICS_ON)
    target_compile_definitions(Dx11FsrBridge PRIVATE DX11FSRBRIDGE_ENABLE_DIAGNOSTICS=1)
endif()

# 强制放手开关宏：只有打开时才定义（发布构建**不定义** ⇒ 整块不参与编译）。
if(DX11FSRBRIDGE_FORCE_NGX_RELEASE)
    target_compile_definitions(Dx11FsrBridge PRIVATE DX11FSRBRIDGE_FORCE_NGX_RELEASE)
    message(STATUS "Dx11FsrBridge: 强制 NGX 放手 **参与编译**（诊断构建）")
endif()

# NGX 后端接线（SDS §5.1）。★ 三行缺一不可：只写 include 目录与宏、不写 target_sources
# ⇒ `NgxBackend.cpp` 永不进编译单元 ⇒ ngx 的 13 个符号未定义 ⇒ **LNK2019**（本 target 无 GLOB）。
if(DX11FSRBRIDGE_ENABLE_NGX)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ngx/nvsdk_ngx_defs.h")
        target_sources(Dx11FsrBridge PRIVATE NgxBackend.cpp Ngx12Backend.cpp NgxShaders.cpp NgxProviderProbe.cpp NgxReflex.cpp)
        target_include_directories(Dx11FsrBridge PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ngx")
        target_compile_definitions(Dx11FsrBridge PRIVATE DX11FSRBRIDGE_ENABLE_NGX=1)
        message(STATUS "Dx11FsrBridge: NGX 后端参与编译（DX11FSRBRIDGE_ENABLE_NGX=1）")
    else()
        message(STATUS "NGX headers not found (Dx11FsrBridge/third_party/ngx/nvsdk_ngx_defs.h); "
                       "building without the NGX backend. Restore them with "
                       "tools/Fetch-NgxHeaders.ps1 if this checkout is incomplete.")
        set(DX11FSRBRIDGE_ENABLE_NGX OFF)
    endif()
endif()

# NGX DLSS-G 运行期（2026-12-20）：仅 NGX 与 DLSSG 同时打开且 Streamline 头存在时
# 编译 NgxDlssG.cpp（动态 LoadLibrary 绑定，不链接任何 Streamline .lib）；头缺失只 STATUS 降级。
if(DX11FSRBRIDGE_ENABLE_NGX AND DX11FSRBRIDGE_ENABLE_DLSSG)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/streamline/sl.h")
        target_sources(Dx11FsrBridge PRIVATE
            NgxDlssG.cpp
            XeFg/XeFgNative.cpp
            XeFg/XeFgSwapChain.cpp)
        target_include_directories(Dx11FsrBridge PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party/streamline")
        target_compile_definitions(Dx11FsrBridge PRIVATE DX11FSRBRIDGE_ENABLE_DLSSG=1)
        message(STATUS "Dx11FsrBridge: NGX DLSS-G + 原生 XeFG 运行期参与编译（DX11FSRBRIDGE_ENABLE_DLSSG=1）")
    else()
        message(STATUS "Streamline headers not found (Dx11FsrBridge/third_party/streamline/sl.h); "
                       "building without NGX DLSS-G runtime. Restore them with "
                       "tools/Update-UpstreamComponents.ps1 if this checkout is incomplete.")
        set(DX11FSRBRIDGE_ENABLE_DLSSG OFF)
    endif()
endif()

# 旧方案已彻底移除：Fsr2TranslationLayer（旧翻译层）与 Dx11On12Swapchain（On12 引导）
# 不再编译进 DLL；OptiScaler 以新 ffx12 链路为基底接入。
#
# ⚠️ 默认值必须是 ON（曾经是 OFF，是个静默失效陷阱）：
# 宏名里的 "EXPERIMENTAL" 已名不副实——它现在包住的是**在用的生产路径**：
#   - try_fsr2_translation_draw（draw 翻译派发主链）
#   - fsr2_family_skip（合成族预处理跳过，ini 里 FbFamilySkip 默认 =1）
#   - Fsr2TranslationMode 的 mode-2 按需识别路径
#   - 一批 FSR2 内省/统计（format_bytes_per_pixel、translation dispatch 计数等）
# 仓库里**没有任何构建脚本**传这个宏，此前它只存在于本机 build 目录的 CMakeCache
# 任何全新 clone / CI / 换机构建都会拿到 OFF → 翻译层整块消失，而 ini 里
# FbFamilySkip=1 仍在声称"已跳过预处理"——配置与二进制不一致，且无任何报错。

if(DX11FSRBRIDGE_RELEASE_RUNTIME)
    # Debug 配置（--config Debug）**不**定义正式版过滤宏 → 日志全量输出。
    # Release 定义 DX11FSRBRIDGE_RELEASE_RUNTIME=1 → 由 BridgeLogger 按**显式等级**裁剪。
    #
    # ⚠️ 2026-09-19 修正过时注释：此处原写"Release 保持白名单精简
    # （error_terms + basic_terms）"——那是**旧日志方案**的描述，已不适用：
    #   - 新 BridgeLogger 用显式 `LOG_DEBUG/INFO/WARN/ERROR` + 每分类等级，
    #     不再按消息内容猜等级（见 BridgeLogger.h 的设计目标说明）。
    #   - `basic_terms` 在白名单里已不存在；`error_terms` 仅保留给
    #     **兼容路径** `level_from_prefix`（BridgeLogger.cpp:253），
    #     新代码不再经过它。
    #
    # 另：此处原还定义了 `DX11FSRBRIDGE_DEBUG_RUNTIME=1`（Debug 配置），
    # 但全仓库**无任何代码引用**该宏（已核实），属死定义，已删除。
    target_compile_definitions(Dx11FsrBridge PRIVATE
        $<$<NOT:$<CONFIG:Debug>>:DX11FSRBRIDGE_RELEASE_RUNTIME=1>
    )
endif()

target_compile_features(Dx11FsrBridge PRIVATE cxx_std_20)
if(MSVC)
    # /EHsc 仅 Debug 配置开（异常展开——排查用，消除 C4530）；
    # Release 不开（异常展开表使 DLL +184KB；桥自身不抛 C++ 异常，catch 为防御，
    # 无 /EHsc 时异常直接 terminate（fail-fast），与旧版 762KB 行为一致）。
    target_compile_options(Dx11FsrBridge PRIVATE /utf-8 $<$<CONFIG:Debug>:/EHsc>)
    if(DX11FSRBRIDGE_RELEASE_RUNTIME)
        # 2026-12-26（体积精简）：Release 开启函数/数据级 COMDAT 裁剪（/Gy /Gw + /OPT:REF /OPT:ICF）
        # 与 /GR-（全库无 dynamic_cast/typeid，移除 RTTI 表）；热路径业务 TU 保持全速 /O2。
        target_compile_options(Dx11FsrBridge PRIVATE $<$<CONFIG:Release>:/GL /Gy /Gw /GR->)
        target_link_options(Dx11FsrBridge PRIVATE $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>)
        target_link_options(Dx11FsrBridge PRIVATE $<$<CONFIG:Release>:/MAP:$<TARGET_FILE_DIR:Dx11FsrBridge>/Dx11FsrBridge.map>)
        # 冷路径/启动期一次性模块与 Dear ImGui 按体积优化（/O1），避免 /O2 /Ob2 过度内联膨胀 .text；
        # 帧内热路径（Dx11FsrBridge/FfxBackend/NgxBackend/Ngx12Backend/D3D12SwapChainProxy/NgxDlssG/
        # NameplateOverlay/AmdAntiLag2/NgxReflex/FbFamilyTakeover/TransparentJitterHook）全部维持 /O2。
        set_source_files_properties(
            third_party/imgui/imgui.cpp
            third_party/imgui/imgui_draw.cpp
            third_party/imgui/imgui_tables.cpp
            third_party/imgui/imgui_widgets.cpp
            third_party/imgui/imgui_impl_win32.cpp
            BridgeOsd.cpp
            BridgeLogger.cpp
            RenderScaleMenu.cpp
            Il2CppCallSiteHook.cpp
            OutlineWidthPatcher.cpp
            VolumetricCloudUnlock.cpp
            SamplerMipBias.cpp
            NgxProviderProbe.cpp
            NgxProviderPick.cpp
            NgxParamMap.cpp
            AmdFfxDriverUpgrade.cpp
            PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Release>:/O1>"
        )
    endif()
endif()
target_compile_definitions(Dx11FsrBridge PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)
target_include_directories(Dx11FsrBridge PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/detours"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
    "${FFX_API_INCLUDE_ROOT}"
    "${FFX_UPSCALER_INCLUDE_ROOT}"
    # .rc 里 `#include "Version.h"` 需要能找到生成的头（RC 编译器也吃 include 目录）
    "${CMAKE_CURRENT_BINARY_DIR}"
)
# 2026-12-20（Phase 2A）：仅当 framegeneration 头文件存在时启用原生 FFX FG 编译路径。
if(EXISTS "${FFX_FG_INCLUDE_ROOT}/ffx_framegeneration.h" AND
   EXISTS "${FFX_FG_INCLUDE_ROOT}/dx12/ffx_api_framegeneration_dx12.h")
    target_include_directories(Dx11FsrBridge PRIVATE "${FFX_FG_INCLUDE_ROOT}")
    target_compile_definitions(Dx11FsrBridge PRIVATE DX11FSRBRIDGE_HAS_FFX_FRAMEGEN=1)
    message(STATUS "Dx11FsrBridge: FidelityFX Frame Generation headers found (DX11FSRBRIDGE_HAS_FFX_FRAMEGEN=1)")
else()
    message(STATUS "Dx11FsrBridge: FidelityFX Frame Generation headers absent; FbFrameGen(native) will fall back to Phase 1 pass-through")
endif()
# 生成头变化时重编 .rc，否则改版本号不会反映到产物。
set_source_files_properties(Dx11FsrBridge.rc PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/Version.h")
target_link_libraries(Dx11FsrBridge PRIVATE
    d3d11
    d3d12
    d3dcompiler
    dxgi
    # T-10：DisplayConfigGetDeviceInfo / QueryDisplayConfig（Windows 显示配置 API）
    # 用于探测显示器真实 HDR 状态。这三个函数在 user32.lib。
    user32
    # 2026-11-14：GetFileVersionInfoSizeW / GetFileVersionInfoW / VerQueryValueW ——
    # NgxBackend.cpp 用它读 nvngx_dlss.dll 的 FileVersion（"ngx_core init ok=1 … dlss=" 行）。
    # ★ 为什么直接链 version.lib，而不是 GetModuleHandleW("version.dll") + GetProcAddress：
    #   ① 少一条运行期失败路径：GetProcAddress 拿不到就得在日志里加一种新的失败形态，
    #      而它在本机上永远不会发生（§一.6：不引入测不到的分支）；
    #   ② 静态 import 表让依赖在加载期就暴露，而不是等到第一次读版本时才发现。
    # ⚠️ 关于风险面，如实记录（2026-11-14 实测更正）：
    #   version.dll **不是** KnownDLL（本机 Windows 10.0.26300 实测 HKLM\SYSTEM\
    #   CurrentControlSet\Control\Session Manager\KnownDLLs 共 38 项，其中没有 VERSION；
    #   换 Windows 版本数量会变，故注明环境）。因此这条 import 走的是
    #   标准 DLL 搜索顺序 —— **游戏 exe 所在目录优先于 System32**。若该目录被放了一个
    #   同名 version.dll，加载的就是它。
    #   补充两点常被说错的事实（2026-11-14 用 PE 导入表与 KnownDLLs 实测核对）：
    #   · SafeDllSearchMode 只影响"当前目录"的位置，**exe 目录恒在 System32 之前**；
    #     而**本 DLL 自身所在目录不会被搜索**（DLL 搜索不使用"本模块目录"）。
    #   · 不能拿 user32 当同类：user32 **是** KnownDLL，根本不走搜索顺序；
    #     d3d11 / dxgi 也不在本 DLL 的导入表里（d3d11 是运行期 LoadLibrary）。
    #   真正同类的例子是导入表里那些非 KnownDLL 项：MSVCP140 / VCRUNTIME140 /
    #   D3DCOMPILER_47 / d3d12 —— 它们同样按搜索顺序解析。
    #   代价只是一条静态 import 表项（三个函数），用于读取模块自身的 .rc 版本资源。
    version
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/detours/detours.lib"
)

if(DX11FSRBRIDGE_BUILD_FAMILY_TEST)
    # ⚠️ 配对开关检查（2026-11-13 补）：只开 BUILD_FAMILY_TEST、不开 DIAGNOSTICS 时，
    #   下面第 10 / 11 / 13 节的被测符号全在 `#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)`
    #   里 ⇒ 会得到一片 `C2065: 未声明的标识符`，而根因只是一个宏没开，极易被误判成
    #   「源码编不过」（本仓库已发生过一次：有人据此判定该测试「从 HEAD 起就编译不过」，
    #   实际是配置缺开关）。这里提前拦下，避免再去读那一屏编译错误。
    if(NOT DX11FSRBRIDGE_DIAGNOSTICS_ON)
        message(WARNING
            "DX11FSRBRIDGE_BUILD_FAMILY_TEST=ON 但 DX11FSRBRIDGE_DIAGNOSTICS=OFF："
            "FbFamilyTakeoverTest 的第 10/11/13 节被测符号由 DX11FSRBRIDGE_ENABLE_DIAGNOSTICS 门控，"
            "本配置下必然出现一片 C2065。请成对开启："
            "-DDX11FSRBRIDGE_BUILD_FAMILY_TEST=ON -DDX11FSRBRIDGE_DIAGNOSTICS=ON")
    endif()
    add_executable(FbFamilyTakeoverTest
        FbFamilyTakeoverTest.cpp
        FbFamilyTakeover.cpp
    )
    target_compile_features(FbFamilyTakeoverTest PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(FbFamilyTakeoverTest PRIVATE /utf-8 /W3)
    endif()
    target_compile_definitions(FbFamilyTakeoverTest PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        UNICODE
        _UNICODE
    )
    # ⚠️ 本 test target 必须与主 target **用同一个诊断开关**（2026-10-01 收尾清理）：
    #   `FbFamilyTakeover.h/.cpp` 里那批"只喂日志"的纯函数（累积 draw 去向分类 / 输入别名
    #   分类 / 共享几何输入分类 / 抖动新鲜度）现由 `DX11FSRBRIDGE_ENABLE_DIAGNOSTICS` 门控，
    #   而它们**正是**本测试第 10 / 11 / 13 节的被测对象 ⇒ 不带上这个宏，诊断构建里这几节
    #   连编译都过不了。口径与 `fsrbridge_configure_test`（第 268 行附近）一致：
    #   测试 target 与 DLL 必须同开关。（发布构建 `DX11FSRBRIDGE_DIAGNOSTICS=OFF`
    #   ⇒ 本 target 根本不建 ⇒ 对发布产物零影响。）
    if(DX11FSRBRIDGE_DIAGNOSTICS_ON)
        target_compile_definitions(FbFamilyTakeoverTest PRIVATE DX11FSRBRIDGE_ENABLE_DIAGNOSTICS=1)
    endif()
endif()

# ---- 单元测试接入（2026-09-19：此前被跟踪但从不编译）----
#
# 背景：仓库有 7 个 `*Test.cpp`，此前**只有** `FbFamilyTakeoverTest` 接了 CMake
# （且需单独开 `DX11FSRBRIDGE_BUILD_FAMILY_TEST`）。其余 6 个被 git 跟踪却**从不编译**
# —— 会静默腐烂，而它们恰是唯一能自动验证核心逻辑的东西。
#
# 接入实测结论（逐个编译并运行过，不是估计）：
#   ✅ `Il2CppCallSiteHookTest` —— 可编译、**运行通过**（`ALL PASS`）。
#      接入后立刻暴露一个真实缺陷：`shutdown()` 不清 per-instance 表，
#      残留的**失效实例指针**会污染下一次 `install()`（已修）。
#   ⚠️ `FfxBackendTest` —— 可编译，但**运行仍崩溃**（见下），故单独开关。
option(DX11FSRBRIDGE_BUILD_TESTS "Build the runnable SDK-free unit tests (il2cpp callsite)" OFF)
option(DX11FSRBRIDGE_BUILD_BACKEND_TEST
    "Build FfxBackendTest (KNOWN ISSUE: crashes in ffxCreateContext under the isolated test harness)"
    OFF)

# 共用设置函数：把主 target 用到的宏与警告级别统一施加到测试 target
#
# ★ 2026-11-10（A 阶段）：本函数原先包在
#   `if(DX11FSRBRIDGE_BUILD_TESTS OR DX11FSRBRIDGE_BUILD_BACKEND_TEST)` 块内，
#   现移到块外。原因：`NgxParamMapTest` 是**零依赖**的纯映射层单测，必须在
#   **默认构建**（两个开关都 OFF）下就能编译 —— 若函数仍在块内，那个 target
#   在默认配置下根本不存在。测试 target 不进 DLL 源列表 ⇒ 对产物零影响。
function(fsrbridge_configure_test target)
    target_compile_features(${target} PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(${target} PRIVATE /utf-8 /W3)
    endif()
    target_compile_definitions(${target} PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        UNICODE
        _UNICODE
    )
    # ⚠️ 测试 target 必须与主 target **用同一个诊断开关**：
    # 否则要么诊断 test 在没有诊断实现的构建里编译失败（PerfProbeTest /
    # FbInputDumpTest），要么 `Il2CppCallSiteHookTest` /
    # `TransparentJitterHookTest` 与 DLL 走不同的 `PerfProbe.h` 分支。
    if(DX11FSRBRIDGE_DIAGNOSTICS_ON)
        target_compile_definitions(${target} PRIVATE DX11FSRBRIDGE_ENABLE_DIAGNOSTICS=1)
    endif()
endfunction()

# ---- NGX 参数映射纯函数层单测（2026-11-10，A 阶段）----
#
# `NgxParamMap.h/.cpp` 是**零 D3D / 零 NGX / 零全局**的纯计算层 ⇒ 本 target
# **不需要任何开关**：不需要 FFX SDK 头、不需要 NGX 头（`DX11FSRBRIDGE_ENABLE_NGX=OFF`
# 照样构建）、不需要 GPU、不需要游戏、不链 Detours。
# 它把重构前**只能实机验证**的五处公式（CreateFlags / jitter 六模式 / MV scale /
# reset / reactive 尺寸守卫）用**位模式**钉住：测试里的 oracle 是重构前原代码
# **另抄一份**，断言用 `std::bit_cast` 比位（不是 epsilon）。
add_executable(NgxParamMapTest
    NgxParamMapTest.cpp
    NgxParamMap.cpp
)
fsrbridge_configure_test(NgxParamMapTest)
target_include_directories(NgxParamMapTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
enable_testing()
add_test(NAME NgxParamMapTest COMMAND NgxParamMapTest)

# ---- NgxReactiveHotToggleTest：D3D11 Reactive Mask 热切回归测试（L2-Maint / §41）----
# 独立开在 enable_testing() 之后，不触碰主 target 区块与 VtableCloneCacheTest 区块。
if(DX11FSRBRIDGE_ENABLE_NGX)
    add_executable(NgxReactiveHotToggleTest
        NgxReactiveHotToggleTest.cpp
        NgxShaders.cpp
        NgxParamMap.cpp
        NgxProviderPick.cpp
        NgxProviderProbe.cpp
    )
    fsrbridge_configure_test(NgxReactiveHotToggleTest)
    if(DX11FSRBRIDGE_DIAGNOSTICS_ON)
        target_sources(NgxReactiveHotToggleTest PRIVATE NgxDiagCopyGpu.cpp)
    endif()
    target_include_directories(NgxReactiveHotToggleTest PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ngx"
    )
    target_compile_definitions(NgxReactiveHotToggleTest PRIVATE
        DX11FSRBRIDGE_ENABLE_NGX=1
        $<$<NOT:$<CONFIG:Debug>>:DX11FSRBRIDGE_RELEASE_RUNTIME=1>
    )
    if(DX11FSRBRIDGE_ENABLE_DLSSG)
        target_compile_definitions(NgxReactiveHotToggleTest PRIVATE DX11FSRBRIDGE_ENABLE_DLSSG=1)
    endif()
    target_link_libraries(NgxReactiveHotToggleTest PRIVATE
        d3d11 d3dcompiler dxgi version shell32 ole32
    )
    add_test(NAME NgxReactiveHotToggleTest COMMAND NgxReactiveHotToggleTest)
endif()

# ---- NgxReflexTest：NVIDIA Reflex Phase 1 纯逻辑层单测（2026-12-20）----
# 与 NgxParamMapTest 同性质：NgxReflex.h 只依赖标准 C++ 头（零 D3D / Win32 / NGX / 全局），
# 不需要任何开关（NGX OFF 构型同样构建并通过）、不需要 GPU / 游戏 / NVAPI。
# 它钉住配置解析、OptiScaler/Streamline 冲突判据、NVAPI ABI 尺寸/偏移/版本、帧标记状态机
# 与失败锁存状态机；运行时（NgxReflex.cpp）直接委托同一份头文件实现，避免两份逻辑漂移。
add_executable(NgxReflexTest
    NgxReflexTest.cpp
)
fsrbridge_configure_test(NgxReflexTest)
target_include_directories(NgxReflexTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME NgxReflexTest COMMAND NgxReflexTest)

# ---- AmdAntiLag2Test：AMD Anti-Lag 2 纯逻辑层单测（2026-12-25，Feat #1）----
# AmdAntiLag2.h 只依赖标准 C++ 头（零 D3D / Win32 / AMD 驱动 / 全局），
# 验证配置解析、MaxFps 钳制、官方 ABI 尺寸/偏移/位域与失败锁存状态机。
add_executable(AmdAntiLag2Test
    AmdAntiLag2Test.cpp
)
fsrbridge_configure_test(AmdAntiLag2Test)
target_include_directories(AmdAntiLag2Test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME AmdAntiLag2Test COMMAND AmdAntiLag2Test)

# ---- BridgeOsdTest：内置 OSD 纯逻辑层单测（2026-12-25，v2）----
add_executable(BridgeOsdTest
    BridgeOsdTest.cpp
)
fsrbridge_configure_test(BridgeOsdTest)
target_include_directories(BridgeOsdTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME BridgeOsdTest COMMAND BridgeOsdTest)

# ---- VtableCloneCacheTest：Issue #42 vtable 克隆缓存纯逻辑层单测（2026-12-29）----
# 零 Win32 / 零 D3D / 零 NGX / 零全局依赖，无条件参与构建与 ctest。
add_executable(VtableCloneCacheTest
    VtableCloneCacheTest.cpp
)
fsrbridge_configure_test(VtableCloneCacheTest)
target_include_directories(VtableCloneCacheTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME VtableCloneCacheTest COMMAND VtableCloneCacheTest)

# ---- NgxDlssGTest：NGX DLSS-G Phase 1 纯逻辑层单测（2026-12-20）----
# 与 NgxReflexTest 同性质：NgxDlssG.h 纯逻辑层只依赖标准 C++ 头（零 D3D / Win32 / Streamline /
# 全局），不需要任何开关（NGX OFF / DLSSG OFF 构型同样构建并通过）、不需要 GPU / 游戏 / DLL。
add_executable(NgxDlssGTest
    NgxDlssGTest.cpp
)
fsrbridge_configure_test(NgxDlssGTest)
target_include_directories(NgxDlssGTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME NgxDlssGTest COMMAND NgxDlssGTest)

# ---- XeFgNativeTest：原生内置 XeFG 配置解析、显卡架构分类、NGX 参数表与 OSD 差量单测 ----
add_executable(XeFgNativeTest
    XeFgNativeTest.cpp
)
fsrbridge_configure_test(XeFgNativeTest)
target_include_directories(XeFgNativeTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME XeFgNativeTest COMMAND XeFgNativeTest)

# ---- NgxDlssGDilate3aTest：DLSS-G §43 3a 边界膨胀 GPU/CPU 逐像素对照（2026-12-29）----
# 不依赖 DX11FSRBRIDGE_ENABLE_NGX / DLSSG 宏；硬件 D3D11 优先，失败回退 WARP。
add_executable(NgxDlssGDilate3aTest
    NgxDlssGDilate3aTest.cpp
)
fsrbridge_configure_test(NgxDlssGDilate3aTest)
target_include_directories(NgxDlssGDilate3aTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(NgxDlssGDilate3aTest PRIVATE d3d11 d3dcompiler dxgi)
add_test(NAME NgxDlssGDilate3aTest COMMAND NgxDlssGDilate3aTest)

# ---- NgxDlssGDilate3bTest：DLSS-G §43 3b 最近边界+遮挡阻断 GPU/CPU 逐像素对照（2026-12-29）----
# 不依赖 DX11FSRBRIDGE_ENABLE_NGX / DLSSG 宏；硬件 D3D11 优先，失败回退 WARP。
add_executable(NgxDlssGDilate3bTest
    NgxDlssGDilate3bTest.cpp
)
fsrbridge_configure_test(NgxDlssGDilate3bTest)
target_include_directories(NgxDlssGDilate3bTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(NgxDlssGDilate3bTest PRIVATE d3d11 d3dcompiler dxgi)
add_test(NAME NgxDlssGDilate3bTest COMMAND NgxDlssGDilate3bTest)

# ---- NgxDlssGDilate3cTest：DLSS-G §43 3c 相对速度自适应宽度 GPU/CPU 逐像素对照（2026-12-29）----
# 不依赖 DX11FSRBRIDGE_ENABLE_NGX / DLSSG 宏；硬件 D3D11 优先，失败回退 WARP。
add_executable(NgxDlssGDilate3cTest
    NgxDlssGDilate3cTest.cpp
)
fsrbridge_configure_test(NgxDlssGDilate3cTest)
target_include_directories(NgxDlssGDilate3cTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(NgxDlssGDilate3cTest PRIVATE d3d11 d3dcompiler dxgi)
add_test(NAME NgxDlssGDilate3cTest COMMAND NgxDlssGDilate3cTest)

# ---- NgxTransOutlineMvTest：CO-TRANS-OUTLINE-MV-01 半透明描边 MV 源头修复 GPU/CPU 逐位对照 ----
# 不依赖 DX11FSRBRIDGE_ENABLE_NGX / DLSSG 宏；硬件 D3D11 优先，失败回退 WARP。
add_executable(NgxTransOutlineMvTest
    NgxTransOutlineMvTest.cpp
)
fsrbridge_configure_test(NgxTransOutlineMvTest)
target_include_directories(NgxTransOutlineMvTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(NgxTransOutlineMvTest PRIVATE d3d11 d3dcompiler dxgi)
add_test(NAME NgxTransOutlineMvTest COMMAND NgxTransOutlineMvTest)

# ---- NgxH4ConsistencyTest：CO-H4-COUNTEREXAMPLES-01 v2 SR/FG 时空一致性离线反例套件 ----
# 不依赖 DX11FSRBRIDGE_ENABLE_NGX / DLSSG 宏；硬件 D3D11 优先，失败回退 WARP。
add_executable(NgxH4ConsistencyTest
    NgxH4ConsistencyTest.cpp
    NgxParamMap.cpp
)
fsrbridge_configure_test(NgxH4ConsistencyTest)
target_include_directories(NgxH4ConsistencyTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(NgxH4ConsistencyTest PRIVATE d3d11 d3dcompiler dxgi)
add_test(NAME NgxH4ConsistencyTest COMMAND NgxH4ConsistencyTest "${CMAKE_CURRENT_SOURCE_DIR}")

# ---- NgxDlssGClothJfaTest：布料深度修复 JFA 单步链 vs 8/4/2/1 LDS 融合版 GPU 逐比特对照 ----
# 不依赖 DX11FSRBRIDGE_ENABLE_NGX / DLSSG 宏；硬件 D3D11 优先，失败回退 WARP。
add_executable(NgxDlssGClothJfaTest
    NgxDlssGClothJfaTest.cpp
)
fsrbridge_configure_test(NgxDlssGClothJfaTest)
target_include_directories(NgxDlssGClothJfaTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(NgxDlssGClothJfaTest PRIVATE d3d11 d3dcompiler dxgi)
add_test(NAME NgxDlssGClothJfaTest COMMAND NgxDlssGClothJfaTest)

# ---- Ngx12BackendTest：D3D12 NGX 超分后端纯逻辑层单测（2026-12-20）----
# 与 NgxDlssGTest 同性质：Ngx12Backend.h 纯逻辑段只依赖标准 C++ 头（零 D3D / Win32 / NGX /
# 全局），不需要任何开关（NGX OFF 构型同样构建并通过）、不需要 GPU / 游戏 / DLL。
add_executable(Ngx12BackendTest
    Ngx12BackendTest.cpp
)
fsrbridge_configure_test(Ngx12BackendTest)
target_include_directories(Ngx12BackendTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME Ngx12BackendTest COMMAND Ngx12BackendTest)

# ---- NgxProviderPickTest：NGX「实现来源」选择顺序（PR A / A2）----
# 与 NgxParamMapTest 同性质：`NgxProviderPick.h/.cpp` 零 D3D / 零 NGX / 零全局，
# 因此同样不需要任何开关、不需要 GPU/游戏/注册表。
# 它钉住的是 ensure_init() 第 1..3 步的选择顺序：
#   Nvidia 模式硬失败不换来源 / External 模式跳过注册表 / Auto 模式注册表优先。
# 这几条此前只能靠实机凑环境（无 OptiScaler、只装桥、有/无注册表）验证。
add_executable(NgxProviderPickTest
    NgxProviderPickTest.cpp
    NgxProviderPick.cpp
)
fsrbridge_configure_test(NgxProviderPickTest)
target_include_directories(NgxProviderPickTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME NgxProviderPickTest COMMAND NgxProviderPickTest)

# ---- NgxFeatureGateTest：NGX 初始化前的准入判定（#11 阶段 B）----
# 与上述两个 target 同性质：`NgxFeatureGate.h` 零 D3D / 零 NGX / 零全局 / 零 I/O，只 include
# <cstdint> ⇒ 不需要任何开关、不需要 GPU / 游戏 / NGX 头 / 注册表。
# 它钉住的是 ensure_init 第 5c 步的决策表：只有 proxy==0 且 ok==1 且 raw 精确等于 4 或 8
# 才拒绝，其余（代理在回答 / 查询失败 / 组合位 / 未知位）一律放行。
# 为什么这条判据必须有穷举单测：真实触发条件（厂商答 raw∈{4,8}）在开发机上造不出来，
# 而它决定「这一局要不要在 Init_Ext 之前收场」⇒ 只能靠测试把「实现 == 决策表」钉死。
add_executable(NgxFeatureGateTest
    NgxFeatureGateTest.cpp
)
fsrbridge_configure_test(NgxFeatureGateTest)
target_include_directories(NgxFeatureGateTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME NgxFeatureGateTest COMMAND NgxFeatureGateTest)
# ---- NgxDepthSrvFmtTest：深度输入纹理格式 → SRV 视图格式的纯映射 ----
# 与 NgxFeatureGateTest 同性质：`NgxDepthSrvFmt.h` 零 D3D 设备 / 零 NGX / 零全局 / 零 I/O，
# 只 include <cstddef> 与 <dxgiformat.h>（纯枚举头，无 LIB / 无 COM）⇒ 不需要任何开关，不需要
# GPU / 游戏 / NGX 头 / 注册表，默认构建即编译。
# 它钉住的是 ensure_depth_src_srv 的「纹理格式 → 视图格式」表：选错族时 D3D11 只在运行期返回
# E_INVALIDARG，而失败路径静默 fail-open 到原生（玩家只看到超分没生效）⇒ 只能靠测试把
# 「实现 == 映射表」钉死。★ 真设备上的族合法性由独立探针取证，不由本 target 声称。
add_executable(NgxDepthSrvFmtTest
    NgxDepthSrvFmtTest.cpp
)
fsrbridge_configure_test(NgxDepthSrvFmtTest)
target_include_directories(NgxDepthSrvFmtTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME NgxDepthSrvFmtTest COMMAND NgxDepthSrvFmtTest)

# ---- NgxConfigParseTest：INI 十进制浮点解析的纯函数 + Win32 集成测试 ----
# `NgxConfigParse.h` 零 D3D / 零 NGX / 零全局状态，测试仅额外验证 GetPrivateProfileStringW
# 的真实返回口径（截断/引号/UTF-16LE BOM/缺键默认值），默认构建即编译。
add_executable(NgxConfigParseTest
    NgxConfigParseTest.cpp
)
fsrbridge_configure_test(NgxConfigParseTest)
target_include_directories(NgxConfigParseTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME NgxConfigParseTest COMMAND NgxConfigParseTest)

# ---- OutlineWidthPatcherTest：角色描边 VS 字节码修补器单测（支持 --corpus 真实语料 + WARP 验证）----
add_executable(OutlineWidthPatcherTest
    OutlineWidthPatcherTest.cpp
    OutlineWidthPatcher.cpp
)
fsrbridge_configure_test(OutlineWidthPatcherTest)
target_include_directories(OutlineWidthPatcherTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME OutlineWidthPatcherTest COMMAND OutlineWidthPatcherTest)

# ---- NgxShapeGuardTest：NGX 决策层的结构形状回归守卫（阶段 2a）----
# 与上述四个 target 同性质：只读 10 个源文件的**文本**（外加 NgxFeatureGate.h 的纯函数），
# 零 D3D / 零 NGX / 零全局 / 零 I/O，因此不需要任何开关，默认构建即编译。
# 它把「守卫调用点配对率 / 判定位单一来源 / key 字段集 / 三调用点同源 / 日志标记集合」这些
# 此前只能靠人读代码核对的**结构约束**变成会变红的断言；行数基线与 44 个内存变异都在测试
# 二进制内部（--selfcheck），因此 CI 里永久携带负例。
# ⚠️ add_test 的工作目录默认是 CMAKE_CURRENT_BINARY_DIR ⇒ 必须显式把源码目录当实参传进去，
#    否则测试按「源目录兜底三条」全失败并 FAIL（那是设计行为，不是环境问题）。
add_executable(NgxShapeGuardTest
    NgxShapeGuardTest.cpp
)
fsrbridge_configure_test(NgxShapeGuardTest)
target_include_directories(NgxShapeGuardTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME NgxShapeGuardTest COMMAND NgxShapeGuardTest "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME NgxShapeGuardTestSelfCheck
    COMMAND NgxShapeGuardTest --selfcheck "${CMAKE_CURRENT_SOURCE_DIR}")
# ---- NgxDecisionsTest：纯决策层 ngx_decide 的宿主测试脚手架（阶段 2b）----
# 与 NgxShapeGuardTest 同性质：零 D3D / 零 NGX / 零全局 / 零 I/O，只读 NgxDecisions.h 的文本
# 并调纯函数，不需要任何开关，默认构建即编译。当前只做 L2 洁净扫描 + L1 账本一致性（本层还
# 没有决策函数，cases 恒为 0），决策差分矩阵由后续批次逐条登记进账本。
# ⚠️ add_test 的工作目录默认是 CMAKE_CURRENT_BINARY_DIR ⇒ 必须显式把源码目录当实参传进去；
#    缺了这个参数，测试会打印 usage 并以退出码 1 结束（那是设计行为，不是环境问题）。
add_executable(NgxDecisionsTest
    NgxDecisionsTest.cpp
)
fsrbridge_configure_test(NgxDecisionsTest)
target_include_directories(NgxDecisionsTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME NgxDecisionsTest COMMAND NgxDecisionsTest "${CMAKE_CURRENT_SOURCE_DIR}")
# 为什么账本自证必须自己是一条 ctest：它不在任何其它闸门里 —— NgxDecisionsTest 的 add_test 只传
#   源码目录（不跑 --ledger-selftest）；CI 的 $expected 只按测试名查「已注册 + Passed」；每批的
#   固定命令清单也不含它。若不单独注册，「账本判据还能不能红」就没有任何自动化门禁：CI 全绿只
#   覆盖「测试跑过」，不覆盖「自证还活着」—— 而这必须在账本第一次装进真实条目之前就成立，否则
#   那之后的绿灯证明不了判据仍在工作。
add_test(NAME NgxDecisionsLedgerSelftest
    COMMAND NgxDecisionsTest "${CMAKE_CURRENT_SOURCE_DIR}" --ledger-selftest)

# ---- VolumetricCloudUnlockTest：PS5 体积云解锁纯函数扫描与关闭态单测 ----
# 零 GPU / 零 Detours / 零 Win32 依赖：用 VOLUMETRIC_CLOUD_UNLOCK_NO_DETOURS 剥离 Detour 实现，
# 在任意构型（含 Release 发布构建）默认编译运行。
add_executable(VolumetricCloudUnlockTest
    VolumetricCloudUnlockTest.cpp
    VolumetricCloudUnlock.cpp
)
fsrbridge_configure_test(VolumetricCloudUnlockTest)
target_compile_definitions(VolumetricCloudUnlockTest PRIVATE VOLUMETRIC_CLOUD_UNLOCK_NO_DETOURS=1)
target_include_directories(VolumetricCloudUnlockTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME VolumetricCloudUnlockTest COMMAND VolumetricCloudUnlockTest)

# ---- OptiScalerTimeBridgeTest：OptiScalerTimeBridge.h 的纯 PE 解析 / 门控单测 ----
# 零 GPU / 零 Detours / 零 OptiScaler 依赖，默认构建即编译。
add_executable(OptiScalerTimeBridgeTest
    OptiScalerTimeBridgeTest.cpp
)
fsrbridge_configure_test(OptiScalerTimeBridgeTest)
target_include_directories(OptiScalerTimeBridgeTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME OptiScalerTimeBridgeTest COMMAND OptiScalerTimeBridgeTest)

# ---- SamplerMipBiasTest：采样器 FbMipLodBias / FbForceAnisotropy 纯函数与运行期 mock COM 回归单测 ----
# 零 GPU / 零 d3d11.lib / 零 Detours 依赖：用内存 mock ID3D11Device / ID3D11SamplerState 验证完整运行期路径，
# 在任意构型（含 Release 发布构建）默认编译运行。
add_executable(SamplerMipBiasTest
    SamplerMipBiasTest.cpp
    SamplerMipBias.cpp
)
fsrbridge_configure_test(SamplerMipBiasTest)
target_include_directories(SamplerMipBiasTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME SamplerMipBiasTest COMMAND SamplerMipBiasTest)

# ---- MvPrecisionUpgradeTest：路线 A 16-bit MV/RT 池精度升格纯函数与无锁登记表单测 ----
# 零 GPU / 零 d3d11.lib / 零 Detours 依赖，在任意构型（含 Release 发布构建）默认编译运行。
add_executable(MvPrecisionUpgradeTest
    MvPrecisionUpgradeTest.cpp
)
fsrbridge_configure_test(MvPrecisionUpgradeTest)
target_include_directories(MvPrecisionUpgradeTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME MvPrecisionUpgradeTest COMMAND MvPrecisionUpgradeTest)

# ---- D3D12ProxyFrameLatencyTest：D3D12SwapChainProxy FrameLatency 所有权守卫单测 ----
# 零 GPU / 零 D3D .lib / 零 Detours 依赖，在任意构型（含 Release 发布构建）默认编译运行。
add_executable(D3D12ProxyFrameLatencyTest
    D3D12ProxyFrameLatencyTest.cpp
)
fsrbridge_configure_test(D3D12ProxyFrameLatencyTest)
target_include_directories(D3D12ProxyFrameLatencyTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME D3D12ProxyFrameLatencyTest COMMAND D3D12ProxyFrameLatencyTest)

# ---- FfxQueueGuardTest：Issue #47 FFX12 COMPUTE 队列准入与设备移除退避/熔断纯逻辑单测 ----
# 零 D3D / Win32 / COM / FFX 依赖，在任意构型（含 Release 发布构建）默认编译运行。
add_executable(FfxQueueGuardTest
    FfxQueueGuardTest.cpp
)
fsrbridge_configure_test(FfxQueueGuardTest)
target_include_directories(FfxQueueGuardTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME FfxQueueGuardTest COMMAND FfxQueueGuardTest)

# ---- RenderScaleMenuTest：Issue #52 渲染精度菜单纯逻辑、倒计时隔离与字节码匹配单测 ----
# 零 Win32 / D3D / Detours 依赖，仅 include RenderScaleMenuLogic.h，默认构建即编译。
add_executable(RenderScaleMenuTest
    RenderScaleMenuTest.cpp
)
fsrbridge_configure_test(RenderScaleMenuTest)
target_include_directories(RenderScaleMenuTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME RenderScaleMenuTest COMMAND RenderScaleMenuTest)

if(DX11FSRBRIDGE_BUILD_TESTS)
    # il2cpp callsite hook：观察/跳过/还原模式 + per-instance 隔离 + 相机 hook。
    # 需链 Il2CppCallSiteHook.cpp。**此测试已实测通过**。
    add_executable(Il2CppCallSiteHookTest
        Il2CppCallSiteHookTest.cpp
        Il2CppCallSiteHook.cpp
    )
    fsrbridge_configure_test(Il2CppCallSiteHookTest)
    target_include_directories(Il2CppCallSiteHookTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    enable_testing()
    add_test(NAME Il2CppCallSiteHookTest COMMAND Il2CppCallSiteHookTest)

    # 透明队列抖动修复（FbTransparentJitter）：签名定位 + 只读/强制的透传 + 还原纪律
    # + 日志纪律（钩子逐次调用不打日志）。不需要游戏、不需要 GPU、不链接
    # BridgeLogger（日志走注入的 sink）。
    add_executable(TransparentJitterHookTest
        TransparentJitterHookTest.cpp
        TransparentJitterHook.cpp
    )
    fsrbridge_configure_test(TransparentJitterHookTest)
    target_include_directories(TransparentJitterHookTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME TransparentJitterHookTest COMMAND TransparentJitterHookTest)

    # FbUpscaleBackend=auto 的型号判据（GpuBackendPick.h，纯 header，零依赖）：
    # RTX -> ngx；GTX / MX / 非 NVIDIA -> native；名字认不出关键字时按 device id 兜底
    # （只认 Ampere / Ada / Blackwell，Turing 与 GTX 16 同段故不兜底）。
    # 不需要游戏、不需要 GPU、不链接任何库。
    add_executable(GpuBackendPickTest
        GpuBackendPickTest.cpp
    )
    fsrbridge_configure_test(GpuBackendPickTest)
    target_include_directories(GpuBackendPickTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME GpuBackendPickTest COMMAND GpuBackendPickTest)

    # 2027-01-02（CO-LIVE-DSV-DEPTH-01）：实时 DSV 深度追踪器硬件 D3D11 单测（不依赖 DIAGNOSTICS 或 NGX）。
    add_executable(LiveDsvDepthTrackerTest
        LiveDsvDepthTrackerTest.cpp
        LiveDsvDepthTracker.cpp
    )
    fsrbridge_configure_test(LiveDsvDepthTrackerTest)
    target_compile_definitions(LiveDsvDepthTrackerTest PRIVATE LIVE_DSV_DEPTH_TEST=1)
    target_include_directories(LiveDsvDepthTrackerTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(LiveDsvDepthTrackerTest PRIVATE d3d11 dxgi)
    add_test(NAME LiveDsvDepthTrackerTest COMMAND LiveDsvDepthTrackerTest)

    # ---- 以下两个 test target 是**诊断专用**，随诊断开关一起排除 ----
    #
    # ⚠️ 必须一起排除，否则发布构建会挂：`PerfProbeTest` 要测 `perf_probe::read_*` /
    # `reset_for_test` / 直方图；`FbInputDumpTest` 要链 `FbInputDump.cpp`——
    # 两者在发布构建里**根本不存在**（诊断核心被 `#if` 排除、诊断 .cpp 不在源列表里）。
    if(DX11FSRBRIDGE_DIAGNOSTICS_ON)
        # FSR2 输入纹理转储的纯函数单测：PNG 结构/CRC/zlib 回读、motion 平方解码、
        # 半精度转换、raw 头。**不需要 GPU、不需要游戏、不链接 BridgeLogger**
        # （用 FBINPUTDUMP_NO_LOGGER 把日志裁剪为空操作）。
        # 这些公式必须与 FfxBackend.cpp 的 CS 一致——不一致会让诊断图本身说谎。
        add_executable(FbInputDumpTest
            FbInputDumpTest.cpp
            FbInputDump.cpp
        )
        fsrbridge_configure_test(FbInputDumpTest)
        target_compile_definitions(FbInputDumpTest PRIVATE FBINPUTDUMP_NO_LOGGER)
        target_include_directories(FbInputDumpTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
        add_test(NAME FbInputDumpTest COMMAND FbInputDumpTest)

        # 分段性能探针（FbPerfProbe）：**header-only** ⇒ 本 target 只需这一个 .cpp。
        # 覆盖：关时零开销 / 段累计与 max / 抽样步长 / 计数器 / 帧计数 /
        # 汇总行只打一行且复位 / 汇总不可重入 / 间隔语义。
        add_executable(PerfProbeTest
            PerfProbeTest.cpp
        )
        fsrbridge_configure_test(PerfProbeTest)
        target_include_directories(PerfProbeTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
        add_test(NAME PerfProbeTest COMMAND PerfProbeTest)

        # 2027-01-01（CO-RESEARCH-01 M1）：原始输入捕获探针纯逻辑 + 独立 D3D11 校准测试。
        # 仅诊断构型 + BUILD_TESTS 构建与注册；不依赖游戏/NGX/Streamline/FFX SDK。
        add_executable(ResearchCaptureTest
            ResearchCaptureTest.cpp
            ResearchCapture.cpp
            ResearchFrameTrace.cpp
        )
        fsrbridge_configure_test(ResearchCaptureTest)
        target_compile_definitions(ResearchCaptureTest PRIVATE DX11FSRBRIDGE_ENABLE_DIAGNOSTICS=1 RESEARCH_CAPTURE_TEST=1)
        target_include_directories(ResearchCaptureTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
        target_link_libraries(ResearchCaptureTest PRIVATE d3d11 d3d12 dxgi d3dcompiler)
        add_test(NAME ResearchCaptureLogicTest COMMAND ResearchCaptureTest --logic)
        add_test(NAME ResearchCaptureD3D11Test COMMAND ResearchCaptureTest --d3d11)

        # 2027-01-02（CO-RESEARCH-03）：单帧上游 D3D11 绘制/Pass 溯源追踪器单元测试（仅诊断构型）。
        add_executable(ResearchFrameTraceTest
            ResearchFrameTraceTest.cpp
            ResearchFrameTrace.cpp
            ResearchCapture.cpp
            OutlineWidthPatcher.cpp
        )
        fsrbridge_configure_test(ResearchFrameTraceTest)
        target_compile_definitions(ResearchFrameTraceTest PRIVATE DX11FSRBRIDGE_ENABLE_DIAGNOSTICS=1 RESEARCH_CAPTURE_TEST=1)
        target_include_directories(ResearchFrameTraceTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
        target_link_libraries(ResearchFrameTraceTest PRIVATE d3d11 d3d12 dxgi d3dcompiler)
        add_test(NAME ResearchFrameTraceTest COMMAND ResearchFrameTraceTest)

        # 2027-01-02（Issue #58）：最小仅诊断 Shader Dump 探针单元测试（仅诊断构型）。
        add_executable(ResearchShaderDumpTest
            ResearchShaderDumpTest.cpp
            ResearchShaderDump.cpp
        )
        fsrbridge_configure_test(ResearchShaderDumpTest)
        target_compile_definitions(ResearchShaderDumpTest PRIVATE DX11FSRBRIDGE_ENABLE_DIAGNOSTICS=1 RESEARCH_SHADER_DUMP_TEST=1)
        target_include_directories(ResearchShaderDumpTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
        add_test(NAME ResearchShaderDumpTest COMMAND ResearchShaderDumpTest)
    else()
        message(STATUS "Dx11FsrBridge: 跳过诊断专用 test target "
            "(PerfProbeTest / FbInputDumpTest) —— 发布构建不编译诊断代码")
    endif()
endif()

if(DX11FSRBRIDGE_BUILD_BACKEND_TEST)
    # ⚠️ **已知问题（2026-09-19 实测）**：本测试能编译、能跑到 FFX context 创建，
    #    但在 `g_runtime.create`（FFX SDK 的 `ffxCreateContext`，D3D12 后端路径）
    #    处**抛出未捕获异常**而终止（退出码 0xE06D7363）。
    #
    #    已核实的事实：
    #      - `ensure_pool` **成功**（GPU 互操作池已建好，逐步打印确认）
    #      - 崩溃发生在 `create_context` 调用第三方 SDK 时，**不在本仓库代码里**
    #      - 三种 SDK DLL 变体（41MB AMD 版 / 28MB ×2）表现**完全一致**
    #      - 加 `/EHsc` 后 `catch(...)` 仍抓不到 → 不是标准 C++ 异常路径
    #    因此判断是**测试环境**（裸 D3D11/D3D12 设备 + 隔离上下文）不满足 SDK 的
    #    内部前提，而非产品缺陷 —— 游戏内该路径正常工作（实测日志有
    #    `ffx12_path chain=direct->ffx_dispatch`）。
    #
    #    但由此**发现并修复了一处真实健壮性缺口**：`create_context` 对
    #    `g_runtime.create` **没有异常保护**，SDK 抛异常会崩掉整个游戏进程。
    #    已加 fail-open 的 try/catch（见 FfxBackend.cpp）。
    #
    #    保持本开关默认 OFF，避免让"已知失败的测试"混进 CI 绿灯。
    # 2026-11-09（PR #12 审查次要项 6）：**本 test 只覆盖 native 路径**。
    #   不定义 DX11FSRBRIDGE_ENABLE_NGX ⇒ FfxBackend.cpp 里的 ngx:: 分支
    #   （#if defined(DX11FSRBRIDGE_ENABLE_NGX) 内）不参与编译 ⇒ 测试不覆盖 NGX 路径。
    #   理由：本 test 在隔离 harness 下已知运行崩溃（见上方 message），扩展其覆盖面
    #   没有价值；NGX 路径的编译覆盖由 .github/workflows/compile-check.yml 的
    #   NGX ON job 承担。它只在 PR 与 workflow_dispatch 时触发，不覆盖每个提交 ⇒
    #   「某提交的 NGX 编译覆盖」须按运行记录逐条判断（看 headSha 与触发方式），本注释
    #   不维护逐提交状态。以下两条为已核实的运行记录（非穷举，不代表撰写时最新）：
    #     d58b077  — run 46269829330（dnjcgqz/genshin_fsr_brigde，workflow_dispatch，2026-11-29T13:53Z，NGX ON job success）
    #     be5e096a — run 45058555434（AizawaHikaru233/genshin_fsr_brigde，workflow_dispatch，2026-11-22T19:03Z，success）
    #   复核：`gh run list -R dnjcgqz/genshin_fsr_brigde --workflow=compile-check.yml --limit 100`（fork）
    #   与 `gh run list -R AizawaHikaru233/genshin_fsr_brigde --workflow=compile-check.yml --limit 100`（upstream）；
    #   单条用 `gh run view <id> -R <repo> --json headSha,createdAt,event`。
    #   注意：PR 触发的运行构建 refs/pull/N/merge 的合并树，headSha 仍是 PR 头提交 ⇒
    #   即使 headSha 匹配，被编译的也只是合并树（未必等于该提交的树），需另行判断。
    #   2026-11-29 两次更正：①「该 job 已配置、从未在 GitHub 上运行过」与记录不符；
    #   ② 首版更正写「…其后 36 个提交未被编译 ⇒ 该时点的 NGX 编译覆盖仍为 NOT VERIFIED」
    #   亦不成立 —— d58b077 本身已被 run 46269829330 编译（NGX ON job success）。故本注释
    #   不再陈述任何「当前覆盖状态」，一律按运行记录判断。
    add_executable(FfxBackendTest
        FfxBackendTest.cpp
        FfxBackend.cpp
    )
    fsrbridge_configure_test(FfxBackendTest)
    target_include_directories(FfxBackendTest PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
        "${FFX_API_INCLUDE_ROOT}"
        "${FFX_UPSCALER_INCLUDE_ROOT}"
    )
    target_link_libraries(FfxBackendTest PRIVATE d3d11 d3d12 d3dcompiler dxgi)

    message(STATUS "Dx11FsrBridge: building FfxBackendTest "
        "(KNOWN ISSUE: crashes in ffxCreateContext under the isolated test harness)")
endif()