#include <Windows.h>
#include <TlHelp32.h>
#include <d3d11.h>
#include <d3d11_3.h>
#include <d3d11_4.h>
#include <d3d11on12.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <dxgi1_5.h>
#include <dxgi1_6.h>
#include <detours/detours.h>
#include "RenderScaleMenu.h"
#include "Fsr2FamilyTakeover.h"
#include "Il2CppCallSiteHook.h"
#include "TransparentJitterHook.h"
#include "Ffx12Backend.h"
#include "D3D12SwapChainProxy.h"
#include "GpuBackendPick.h" // Ffx12Backend=auto 的型号判据（纯 header，零依赖）
#include "NgxBackend.h"   // ngx::set_*（D13 十键 + NgxCrossKeyReuse + NgxZeroCopy + NgxRefuseUnsupported
                          // = 十三个键）。都有消费者；本头不含 NGX SDK 头，故 OFF 构型包含它也安全（REQ-08），
                          // 但下面所有 ngx:: 调用点都被 DX11FSRBRIDGE_ENABLE_NGX 守卫。
// 2026-12-20：D3D12 NGX 超分后端配置镜像与共享 D3D12 设备注入。
#include "Ngx12Backend.h"
// A 阶段（2026-11-10）：NGX 参数映射的**纯计算层**（零 D3D / 零 NGX / 零全局）。
// 本 TU 只把"已算好的归一化 jitter / 配置值"喂进去，公式在 NgxParamMap.cpp。
// ★ 无条件 include：本头只依赖 <cstdint>，OFF 构型同样安全（同上面 NgxBackend.h 的口径）。
#include "NgxParamMap.h"
// 2026-12-06：INI 十进制浮点解析，仅依赖标准库，NGX OFF 构型同样安全。
#include "NgxConfigParse.h"
// 2026-12-20（NGX Reflex Phase 1）：纯标准库头（零 D3D/Win32/NGX），OFF 构型包含同样安全；
// 所有 ngx_reflex:: 调用点与 optiscaler_reflex_conflict_probe 均在 DX11FSRBRIDGE_ENABLE_NGX 内。
#include "NgxReflex.h"
// 2026-12-20（Stage B，NGX DLSS-G Phase 1）：纯标准库头（零 D3D/Win32/NGX），4 构型均可包含；
// 运行期 ngx_dlssg::* 调用点均在 DX11FSRBRIDGE_ENABLE_NGX && DX11FSRBRIDGE_ENABLE_DLSSG 内。
#include "NgxDlssG.h"
#include "Fsr2InputDump.h"
#include "NameplateOverlay.h"
// 2026-12-18（实验性角色描边倍率调节）：一次性 DXBC 修补器，仅依赖标准库。
#include "OutlineWidthPatcher.h"
#include "VolumetricCloudUnlock.h"
// 2026-12-19（自适应负 MipLODBias 与强制各向异性过滤）：默认双关（off / 0），正式模块。
#include "SamplerMipBias.h"
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
// 2026-12-24（路线 A 生产化）：16-bit 运动矢量 / 颜色 RT 池精度升格纯逻辑层，仅依赖标准库。
#include "MvPrecisionUpgrade.h"
#endif
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
#include "NameplateProbe.h"
#endif
#include "BridgeLogger.h"
#include "PerfProbe.h"
// 2026-11-23（诊断探针）：侧车 trace 写入单元（只用 kernel32、**常态不取锁**、不碰 CRT 流）。
// （2026-11-23 / 审核 R5 残留：不写成绝对的"不取锁" —— 若进程曾调 `setlocale`，UCRT 的
//  `snprintf` 会取 `__acrt_locale_lock`。例外与依据见 TjTraceProbe.h 顶部"纪律"第 2 条。）
// 独立 TU 的理由见 TjTraceProbe.h 顶部：本文件 / BridgeLogger.cpp / TransparentJitterHook.cpp
// 三方都要写 trace，而其中 BridgeLogger.cpp 刻意不 include 桥的头。
#include "TjTraceProbe.h"
// 旧方案（On12 引导 / FSR2 翻译层）已移除，不再编译。
//
// 【本文件中的 `B1xx` 编号】= 本项目历次变更批次的编号（`B103`…`B109`）；
//   每个编号的实质内容即紧随其后的注释段落。
//
// 【本文件中的 `E0`–`E3` 标记】= 该条结论的**证据强度**，用于区分「实测过」与「推断」：
//   `E0` = 读源码 / API 语义 / 头文件推断，**未实测**；
//   `E1` = 用独立探针或最小复现实测过（可复现）；
//   `E2` = 在真实游戏会话里实测过（日志 / 画面可查）；
//   `E3` = 由外部确证（上游源码 / 官方文档 / 驱动行为）。
//   ⚠️ 同一个标记在不同注释里的强弱不可比 —— 判断可信度看它旁边写没写具体证据，
//   不要只看等级字母。

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>   // std::tolower（device 调用方判定）
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator> // std::size（显式依赖：本文件另有 38 处调用仅靠间接引入）
#include <mutex>
#include <new> // std::nothrow（RouteSnapshot 发布用：分配失败不能抛异常穿出设备创建 hook）
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{
std::once_flag g_initialize_once;
constexpr std::size_t k_context_vtable_size = 128;
constexpr std::size_t k_context4_vtable_size = 149;
constexpr std::size_t k_device_vtable_size = 80;
// DLSSG exposes the returned DX11-on-DX12 swap chain as IDXGISwapChain4.
// Keep all inherited entries when cloning its vtable, not only the older
// IDXGISwapChain2-sized prefix.
constexpr std::size_t k_swapchain_vtable_size = 41;
// IDXGISwapChain3Vtbl 的项数（40）：与上面 41 项的 IDXGISwapChain4Vtbl 只差最后一项
// SetHDRMetaData。克隆 vtable 时必须按「实际拿到的接口」选长度 —— 拿 41 去拷 IDXGISwapChain3
// 会多读一项邻接内存，拿 40 去覆盖 IDXGISwapChain4 则会漏拷末项。
constexpr std::size_t k_swapchain3_vtable_size = 40;
constexpr std::size_t k_factory_vtable_size = 32;
constexpr std::size_t k_factory2_vtable_size = 40;
#if defined(DX11FSRBRIDGE_COLOR_DIAGNOSTICS)
constexpr bool k_color_diagnostics_enabled = true;
#else
constexpr bool k_color_diagnostics_enabled = false;
#endif
constexpr std::size_t k_idx_device_create_buffer = 3;
constexpr std::size_t k_idx_device_create_texture_2d = 5;
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
constexpr std::size_t k_idx_device_create_srv = 7;
constexpr std::size_t k_idx_device_create_uav = 8;
constexpr std::size_t k_idx_device_create_rtv = 9;
#endif
constexpr std::size_t k_idx_device_create_vertex_shader = 12;
constexpr std::size_t k_idx_device_create_pixel_shader = 15;
constexpr std::size_t k_idx_device_create_compute_shader = 18;
constexpr std::size_t k_idx_device_create_sampler_state = 23;
constexpr std::uint32_t k_context_base_methods = 7;
constexpr std::size_t k_idx_vs_set_constant_buffers = k_context_base_methods + 0;
constexpr std::size_t k_idx_ps_set_shader_resources = k_context_base_methods + 1;
constexpr std::size_t k_idx_ps_set_shader = k_context_base_methods + 2;
constexpr std::size_t k_idx_ps_set_samplers = k_context_base_methods + 3;
constexpr std::size_t k_idx_vs_set_shader = k_context_base_methods + 4;
constexpr std::size_t k_idx_ps_set_constant_buffers = k_context_base_methods + 9;
constexpr std::size_t k_idx_map = k_context_base_methods + 7;
constexpr std::size_t k_idx_unmap = k_context_base_methods + 8;
constexpr std::size_t k_idx_draw_indexed = k_context_base_methods + 5;
constexpr std::size_t k_idx_draw = k_context_base_methods + 6;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
constexpr std::size_t k_idx_draw_indexed_instanced = k_context_base_methods + 13;
constexpr std::size_t k_idx_draw_instanced = k_context_base_methods + 14;
#endif
constexpr std::size_t k_idx_om_set_render_targets = k_context_base_methods + 26;
constexpr std::size_t k_idx_om_set_render_targets_and_uavs = k_context_base_methods + 27;
// Windows SDK 10.0.26100.0\um\d3d11.h:8905-8906：OMSetBlendState 紧随 OMSetRenderTargetsAndUnorderedAccessViews（槽位 35）。
constexpr std::size_t k_idx_om_set_blend_state = k_context_base_methods + 28;
constexpr std::size_t k_idx_dispatch = k_context_base_methods + 34;
constexpr std::size_t k_idx_rs_set_viewports = k_context_base_methods + 37;
constexpr std::size_t k_idx_copy_subresource_region = k_context_base_methods + 39;
constexpr std::size_t k_idx_copy_resource = k_context_base_methods + 40;
constexpr std::size_t k_idx_update_subresource = k_context_base_methods + 41;
constexpr std::size_t k_idx_clear_rtv = k_context_base_methods + 43;
constexpr std::size_t k_idx_clear_dsv = k_context_base_methods + 46;
constexpr std::size_t k_idx_cs_set_shader_resources = k_context_base_methods + 60;
constexpr std::size_t k_idx_cs_set_uavs = k_context_base_methods + 61;
constexpr std::size_t k_idx_cs_set_shader = k_context_base_methods + 62;
constexpr std::size_t k_idx_cs_set_constant_buffers = k_context_base_methods + 64;
constexpr std::size_t k_swapchain_base_methods = 8;
constexpr std::size_t k_idx_present = k_swapchain_base_methods + 0;
constexpr std::size_t k_idx_set_fullscreen_state = k_swapchain_base_methods + 2;
constexpr std::size_t k_idx_get_fullscreen_state = k_swapchain_base_methods + 3;
constexpr std::size_t k_idx_resize_buffers = k_swapchain_base_methods + 5;
constexpr std::size_t k_idx_resize_target = k_swapchain_base_methods + 6;
// 槽位来源：Windows SDK 10.0.26100.0 的 shared/dxgi1_5.h:511 —— IDXGISwapChain4Vtbl 共 41 项，
// [37] CheckColorSpaceSupport、[38] SetColorSpace1、[39] ResizeBuffers1、[40] SetHDRMetaData。
// ★ [39] ResizeBuffers1 有意不钩，不是漏的：桥自身不发起重建、也不读回队列信息，只在
//   ResizeBuffers（槽 13）成功后做后置刷新；ResizeBuffers1 上未做属已知取舍。
// 2026-11-18：k_idx_set_hdr_metadata 原写作 39（指向 ResizeBuffers1，与 hooked_set_hdr_metadata
//   逐参不符），依据见上面这处 SDK 头原文。
constexpr std::size_t k_idx_check_color_space_support = 37;
constexpr std::size_t k_idx_set_color_space1 = 38;
constexpr std::size_t k_idx_set_hdr_metadata = 40;
constexpr std::size_t k_idx_factory_create_swap_chain = 10;
constexpr std::size_t k_idx_factory2_create_swap_chain_for_hwnd = 15;
constexpr std::size_t k_idx_output6_get_desc1 = 27;

struct Config
{
    bool enabled = true;
    bool enable_logging = false;
    // 渲染精度 hook 总开关（ini [Dx11FsrBridge] RenderScaleMenu，默认 1=开启）。
    // 关闭后：不启动渲染精度菜单模块（不 hook 菜单文本/渲染命令构建/精度应用，
    // 也不扩展候选精度档位），游戏回到原生精度档位。用于 A/B 与故障隔离。
    bool render_scale_menu = true;
    // 2026-12-19（4K 1.0 上限解锁）：解除游戏在 >2560x1440 显示器上强制锁 1.0 的限制；
    // 独立开关 RenderScaleCapUnlock，默认 1=开，0=关（见 install_render_scale_cap_unlock）。
    bool render_scale_cap_unlock = true;
    // 2026-12-19（方案 B）：RenderScaleMenu=1 时的 9 槽自定义渲染精度档位；默认 k_default_render_scales。
    std::array<float, 9> render_scale_scales = k_default_render_scales;
    // 日志等级（LogLevel）：0=仅错误 1=核心状态（默认） 2=节流细节 3=全量（trace）
    // 已废弃（保留仅为兼容旧 ini / 旧代码读取）；实际过滤由 logging 决定。
    int log_level = 1;
    // 日志系统配置（[Log] 段）。等级由调用点显式声明，不做内容推断。
    struct LoggingConfig
    {
        blog::Level level = blog::Level::Info;
        bool to_file = true;
        bool to_debugger = false;
        bool truncate_on_start = true;
        // 兼容模式（**默认关**）：把 `log_line()` 回调传来的裸字符串按消息前缀归类。
        //
        // ⚠️ 2026-09-23（`[待办 1]` ①）：本文件 **28 处调用点已全部迁移**到 `LOG_*` 宏，
        // 因此本开关**现在只服务一条路径** —— `initialize_render_scale_menu` 的回调
        // （`RenderScaleMenu.cpp` 只有 `void(const std::string&)` 这一种回调形态，
        // 携带不了分类）。**要移除本开关，须先改回调签名并迁移该模块的 18 处调用。**
        // 关掉时这些行统一落 `core/INFO`，**不会被静默丢弃**。
        bool compat_prefix_categories = false;
        std::uint32_t max_file_kb = 16384;
        std::uint32_t rotate_keep = 2;
        // 异步写队列容量（条）。此前 Config::queue_capacity 从未被读取，
        // 环形队列硬编码 16384，该字段是死配置。
        std::uint32_t queue_capacity = 8192;
        // 定期 flush 间隔（ms）。**0 = 关闭**（回退到"只在收尾路径 flush"的旧行为）。
        // 非 0 钳制到 [200, 10000]；0 必须在钳制**之前**短路，见 load_config 的读取点。
        // 默认 500：这是**有意偏离**"默认值 = 改动前行为"的通用约定 —— 本项修复的就是
        // "进程被杀时缓冲里若干行整段丢失"，默认 0 等于缺陷原样保留、改动无意义。
        // 该偏离的可接受性建立在"flush_interval_ms=0 的回退路径可靠"之上。
        std::uint32_t flush_interval_ms = 500;
        std::vector<std::pair<std::string, blog::Level>> categories;
        // load_config() 在 blog::init() **之前**执行，此时日志器还是关闭状态，
        // 配置解析期的告警会被直接丢弃（"日志撒谎"的同类问题：报告了等于没报告）。
        // 统一缓存到这里，init 之后立刻回放。
        std::vector<std::string> pending_warnings;
    };
    LoggingConfig logging;
    DWORD target_process_id = 0;
    std::wstring target_process_name;
    bool log_all_dispatch = false;
    bool log_resource_ops = false;
    bool log_loader_activity = false;
    bool log_interesting_dispatch_details = false;
    bool hook_present = false;
    bool final_scene_probe = false;
    std::uint32_t final_scene_probe_limit = 6;
    std::uint32_t final_scene_probe_signature_limit = 128;
    bool final_scene_snapshot = false;
    std::uint32_t final_scene_snapshot_interval_frames = 240;
    int dlssg_dxgi_workaround = -1;
    // Exposes HDR10 capability to the game while keeping the physical output
    // on the SDR color space. This is an isolated experimental path.
    bool hdr_swapchain_spoof = false;
    // Actively requests the legacy linear HDR color space on the physical
    // swapchain. It never rewrites swapchain or render-target formats.
    bool hdr_swapchain_force = false;
    // Records the system advanced-color capability query used by the engine.
    // This diagnostic path never changes the returned display state.
    bool hdr_environment_probe = false;
    // Records DXGI output color capabilities without changing output objects.
    bool hdr_output_desc_probe = false;
    // Reports HDR output capability to the game through the DXGI output
    // descriptor only. It does not change the physical display state.
    bool hdr_output_desc_spoof = false;
    // Experimental native-LDR test: request UNORM swapchain buffers instead of sRGB.
    bool native_ldr_swapchain_unorm = false;
    // Experimental process-start renderer replacement.  It is deliberately
    // opt-in: enables a D3D11On12 device plus a DX12 flip-model swapchain.
    bool dx11_on12_swapchain = false;
    // 2026-12-20（Phase 1 DX11 帧生成前置）：用共享 BackBuffer 的 D3D12 Flip SwapChain 代理输出，
    // 默认 0；成功时游戏 D3D11 渲染零转译，失败自动 fail-open 回退原生交换链。
    bool ffx12_d3d12_swapchain = false;
    // 2026-12-20（Phase 2A DX11 原生帧生成）：启用官方 amd_fidelityfx_framegeneration_dx12.dll
    // （隐含启用 D3D12 交换链代理），默认 0；缺少运行时 DLL 或创建失败时自动回退 Phase 1 直出。
    bool ffx12_frame_gen = false;
    // 2026-12-20（Stage B，NGX DLSS-G Phase 1）：opt-in 开关（默认 false/off）；仅 NGX 后端 +
    // NVIDIA RTX 且预检通过时启用 Streamline DLSS-G 与 D3D12 代理，失败 fail-open 回退原生。
    bool ngx_dlssg_on = false;
    // 2026-12-20（Phase 2B 真 4K HUD-less 抓帧）：仅在 Ffx12FrameGen=1 时生效，默认 1。
    bool ffx12_frame_gen_hudless = true;
    // Experimental native-LDR test: rewrite only full-resolution RTV|SRV targets.
    bool native_ldr_final_target_unorm = false;
    // Compresses the spoofed HDR backbuffer to the SDR display range immediately
    // before Present. This is intentionally isolated from OptiScaler and the
    // game's render passes.
    bool hdr_sdr_tone_map = false;
    bool hdr_sdr_tone_map_pq_input = true;
    std::uint32_t hdr_sdr_tone_map_paper_white = 80;
    std::uint32_t hdr_sdr_tone_map_peak = 100;
    // Read-only identification of the last full-resolution draw into a known
    // swapchain target. It is used to select a future tone-map insertion point.
    bool hdr_composite_probe = false;
    std::uint32_t hdr_composite_probe_limit = 32;
    bool dump_pixel_shaders = false;
    bool trace_pixel_shader_draws = false;
    bool trace_texture_creates = false;
    std::uint32_t texture_trace_hotkey = VK_F11;
    std::uint32_t texture_trace_duration_ms = 10000;
    std::uint32_t texture_trace_limit = 128;
    std::uint64_t trace_pixel_shader_hash = 0x78057A29AF6C2D99ull;
    std::uint32_t pixel_shader_trace_limit = 512;
    std::uint64_t target_pixel_shader_hash = 0x78057A29AF6C2D99ull;
    std::uint32_t pixel_shader_replacement_mode = 0;
#if defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
    std::uint32_t fsr2_translation_mode = 0;
    bool fsr2_fast_state_tracking = false;
    bool fsr2_mode2_on_demand_state = true;
    std::uint32_t fsr2_output_validation_target = 0;
    bool fsr2_motion_vectors_jittered = false;
    bool fsr2_positive_motion_vector_scale = false;
    bool fsr2_use_reactive_mask = false;
    bool fsr2_use_transparency_mask = false;
    std::uint32_t fsr2_jitter_mode = 0;
    std::uint32_t fsr2_dump_input_textures = 0;
    // ⚠️ 2026-09-27：`fsr2_compare_output_capture` 已按死代码删除（零读取点、零消费者）。
    std::uint32_t fsr2_sharpness_percent = 0;
    bool fsr2_use_native_exposure = true;
    bool fsr2_compact_linear_output = false;
    bool fsr2_lock_color_producer_shader = true;
    bool fsr2_reset_on_color_path_change = false;
    bool fsr2_reset_on_optiscaler_config_change = false;
    std::uint32_t fsr2_optiscaler_config_reset_frames = 4;
    bool fsr2_reset_on_optiscaler_log_change = false;
    std::uint32_t fsr2_optiscaler_log_reset_duration_ms = 4000;
    bool fsr2_trace_color_producers = false;
    bool fsr2_early_output_probe = false;
    std::uint32_t fsr2_early_output_probe_frames = 60;
    bool block_dx11_on12_upscalers = true;
    // Phase 1：FSR2 5-PS 合成族跳过（默认关闭）。开启后在"上一次累积 pass 被桥成功替换"
    // 的前提下跳过 4 个 render-size 预处理 pass，消除双跑残余。见 Fsr2FamilyTakeover.h。
    bool fsr2_family_skip = false;
    std::uint32_t fsr2_family_expire_ms = 500;
    // Phase 1.5：il2cpp 调用点钩子（默认关闭）。FFX_FSR2::Render 的 inline patch。
    // observe 模式透传+计数（验证调用点/频率）；skip 模式实验性（切断 Mode 2 的
    // jitter/触发链，勿与 Fsr2TranslationMode=2 同开）。
    bool fsr2_il2cpp_hook = false;
    bool fsr2_il2cpp_skip_render = false;
    std::uint32_t fsr2_il2cpp_render_rva = 0;
    std::uint32_t fsr2_il2cpp_ucb_rva = 0;
    // 2026-08-26（AA 修复）：抓取游戏真实相机参数（near/far/FOV，RE 未确定）——
    // ConfigureJitteredProjectionMatrix(camera) 每帧被 OnPreCull 调用。
    bool ffx12_probe_camera = true;
    bool ffx12_camera_hook = false;    // 只在已验证完整序言后显式启用
    std::uint32_t ffx12_camera_rva = 0;
    bool ffx12_projection_hook = false; // 观察已构造的 Camera projection matrix
    std::uint32_t ffx12_projection_setter_rva = 0;
    // 【正式功能】透明队列抖动修复（TransparentJitter，默认**开**）。
    // 强制 Camera.set_useJitteredProjectionMatrixForTransparentRendering 的实参为 true，
    // 让透明队列物件参与超分的时间重建（修复翅膀水晶羽片 / 月环边缘硬阶梯）。
    // 定位走签名发现（锚点 = 特征识别出的 ConfigureJitteredProjectionMatrix），不写死 RVA。
    // 详见 TransparentJitterHook.h。
    bool transparent_jitter = true;
    // 【诊断】分段性能探针（PerfProbe，默认**关**）。
    // 症状"帧率上不去但 GPU 占用低"⇒ 需要知道每帧的时间花在哪一段；
    // 见 PerfProbe.h。`PerfProbeIntervalMs` = 汇总行间隔（默认 1000 ms），
    // `PerfProbeDrawSample` = draw/dispatch 钩子的抽样步长（默认 32，避免逐 draw 计时）。
    bool perf_probe = false;
    std::uint32_t perf_probe_interval_ms = 1000;
    std::uint32_t perf_probe_draw_sample = 32;
    // 【正式功能】入口级过滤（B109，**默认开**）：`inspect_target_upscaler_draw_on_demand`
    // 的调用入口处用调用实参淘汰 `element_count != 3` 的绘制（零 COM 调用）。
    //
    // 依据（真机 `perf_probe_draw_shape_draw` 第 4 行元素数直方图）：`count == 3` 是
    // **唯一有 hits 的桶**（`elem_ix 3` / `elem_dr 3`），其余 24 个区间 hits 全 0，
    // `outside_hits = 0` ⇒ 样本内约 6000 次识别全部满足 `count == 3`；
    // 每区间约 121,100 次调用里可拒掉约 92.2% ⇒ 省约 `0.45 µs × 490 × 92.2% ≈ 203 µs/帧`。
    //
    // ⚠️ 代码层面**两套签名都不检查 `element_count`**（on-demand 路径的注释明说"不硬性
    // 要求 3"）⇒ 判据只是"样本内的必要条件"、**不是代码级等价** ⇒ 因此带**自我证伪保险**
    // （识别成功处检查 element_count，出现非 3 就一次性停用过滤器并打告警行，fail-open）
    // 与 **canary 抽样放行**（让保险可观测，见 PerfProbe.h 的说明）。
    bool draw_entry_filter = true;
    // canary 抽样步长：N = 每 N 个非 3 绘制放行 1 个进内省（保险的探针）；
    // 0 = 不放行（完全信任判据）；1 = 全部放行（等价于不过滤）。
    std::uint32_t draw_entry_filter_canary = 64;
    // Phase 1：进程内 FSR2 2.3.4 后端（ffxApi → amd_fidelityfx_upscaler_dx12.dll）。
    // 桥直接驱动 AMD SDK（不经 OptiScaler）；Phase 2 的调用点接管会调用它的 dispatch。
    bool ffx12 = false;
    std::wstring ffx12_dll_path;
    bool ffx12_fail_closed = false; // 禁止回退原生（测试/故障显式暴露）
    // 2026-12-18（NPC 名牌拖影根治）：超分前分流到透明 OverlayRT + 超分后合成（默认 1=开）。
    // 置 0 恢复原行为（所有半透明都直接画进 FSR 输入 color_tex），用于 A/B 与故障隔离。
    bool nameplate_overlay_split = true;
    // 2026-12-18（4K 原生清晰渲染）：分流后的名牌按 display 分辨率原生重绘 + 1080p 硬件遮挡掩膜，
    // 消除 1080p 双线性放大导致的字体模糊；置 0 退回 1080p OverlayRT 双线性（F10 可切换）。
    bool nameplate_overlay_hires = true;
    // 2026-12-18（实验性角色描边倍率调节）：1.0 = 原样透传（纯 Release 下不挂 CreateVertexShader 钩子）；
    // "auto" 按 display_height/1080 自适应；有效手动范围 [0.25, 4.0]。
    bool outline_width_auto = false;
    float outline_width_scale = 1.0f;
    // 2026-12-18（配套描边 Z 偏移倍率）：默认 "auto"（跟随 width_scale：1 + 2*(w-1)）；
    // 有效手动范围 [0.25, 8.0]，缩放 MUL 中的 0.01f 常量。
    bool outline_z_offset_auto = true;
    float outline_z_offset_scale = 1.0f;
    // 2026-12-18（PS5 体积云解锁）：默认 1（开）；置 0 关闭（零扫描/零 Detour）。在支持区域放行 m_PS5Only 体积云海（如庆云顶）。
    bool volumetric_cloud_unlock = true;
    // 【正式功能】P1 单实例接管（默认**关** = 全量接管）：置 1 时多个 FSR2 上下文并存
    // 只接管**一个**实例，其余实例**放行游戏原生上采样**（返回 false，让游戏的累积 draw
    // 照常执行；返回 true 会吞掉那一路的累积 pass ⇒ 画面冻住）。
    // 历史（为什么默认不开）：引入时（2026-09-28）FFX12 的 GPU 互操作共享层是**全局单份**
    // （共享纹理/fence/单槽 pending/尺寸池），只支持一条流水线；现场实测有两个长期并存的
    // FSR2 上下文（各有一份 ffxContext、历史各归各的）⇒ 两路交替复用同一份共享资源，交付帧
    // 混进另一视角的角色，故先用 P1 消除"并存"。同日 f9e52b3 起该共享层改为**按实例独占**
    // （纹理/UAV/SRV/尺寸池/context/挂起槽全部按 instance_key 隔离，只剩 fence 是全局），
    // 68ed170（2026-10-02）遂把缺省改为 0 全量接管，实测左右 1:1 分屏两路各自 100% 接管
    // （0 拒绝 / 0 吞掉 / 无覆盖层 / 无冻结）。2026-11-10 合并 NGX 后端时被改回 1（回归，
    // 提交说明所谓"与发布 ini 对齐"不成立——改动前两处本来都是 0），2026-11-13 恢复 0。
    // ⚠️ NGX 后端例外：它的 feature/资源池是真全局单实例 ⇒ 无视本键，一律按 1 处理
    //   （见 single_instance_takeover_effective()）。
    bool ffx12_single_instance = false;
    // 接管哪一个（默认 0 = 自动）：0 = render 面积大者优先、面积相同取**最早出现**；
    // 1 = 强制最早出现；2 = 强制最新出现（与 1 互补：改一行 ini 即可换成"另一路"验证）。
    std::uint32_t ffx12_single_instance_pick = 0;
    // ---- P2 追加：诊断 + 两个**默认关**的实验开关（默认值下行为与 P1 完全一致）----
    // diag：把裁决的输入/输出逐项落日志（候选集的年龄/次序/面积、每次交棒的原因、
    //   接管权进入/退出事件、匹配路径）。用户需要证据定位"≤5 秒一次闪烁"的成因。
    bool ffx12_single_instance_diag = false;
    // sticky：粘滞裁决——只要上一任接管者仍在 hold_ms 内被匹配到就**不换人**。
    //   用途：判定"闪烁是否由交接棒本身引起"（A/B 实验）。代价见 ini 注释。
    bool ffx12_single_instance_sticky = false;
    std::uint32_t ffx12_single_instance_hold_ms = 10000;
    // strict：严格匹配实验——接管者这一 draw 若**不是**由"输出关联"匹配上的
    //   （即只靠 token bootstrap 认领，而两路 render 尺寸相同 ⇒ 无法区分），
    //   则不接管、放行原生。用于判定"闪烁是否由 视图↔实例 归属错配引起"。
    bool ffx12_single_instance_strict = false;
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    bool ffx12_probe = false; // 一次性槽位/cb0 探测（诊断用，默认关）
#endif
    // 后端输出读回采样（诊断）。**默认关**：它会 CopySubresourceRegion + Flush +
    // 同步 Map(READ)，阻塞渲染线程直到 GPU 画完，期间 GPU 空转。
    // 此前无条件运行，是正式版里唯一持续存在的 GPU 同步点。
    bool ffx12_readback_probes = false;
    // Present 参数/帧间隔诊断（默认关）。用于定位"焦点窗口下帧数降低"是否来自呈现限速。
    bool ffx12_present_probe = false;
    bool ffx12_feature_fallback = true; // 特征识别兜底：1=运行时特征优先+已有样本(硬编码)兜底；0=纯特征识别（验证用——关闭所有版本特定样本）
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    bool optiscaler_bridge_probe = false; // 遗留 OptiScaler 候选桥路径（frames.jsonl 记录，默认关）
#endif
    // 抖动生成模式。**默认 3**（2026-09-18 由 4 改为 3）：
    //   游戏 jitter 为 [0,1) 的 Halton 相位；FSR2 的 jitterOffset 期望**零中心**亚像素偏移。
    //   模式 4 = -(norm×width)      → 值域 [-1,0]，**恒定带 -0.5px 偏置**、从不跨零；
    //   模式 3 = -(norm×width)+0.5  → 值域 [-0.5,+0.5]，零中心（= v1.2.3 的公式）。
    // 证据（2026-09-18 issue）：DLSS M/L（第二代 transformer）对重投影相位敏感，
    //   模式 4 下累积朝错误方向 → 规则网格状黑线；改模式 3 即恢复正常。
    //   其他上采样模型对半像素偏置较宽容，故长期未被发现 —— 但偏置是**普遍存在**的。
    // 0=+norm*width-0.5, 1=+norm*width(符号反→整体抖), 2=raw, 3=-norm*width+0.5(默认), 4=-norm*width, 5=零
    std::uint32_t ffx12_jitter_mode = 3;
    bool ffx12_depth_inverted = true; // 游戏深度逆方向（0=far）；FSR2 默认 0=near
    bool ffx12_decode_motion = true;  // 游戏 motion 为 R10G10B10A2 平方编码 → 解码 R16G16_FLOAT
    bool ffx12_hdr_input = true;      // 游戏 10-bit HDR 管线
    bool ffx12_auto_exposure = true;  // 2026-08-25 用户确认：原神需要自动曝光
    bool ffx12_non_linear = true;     // 非线性色彩空间（OptiScaler 实证）
    float ffx12_velocity_factor = 0.5f; // FSR2 高亮稳定性（OptiScaler 用 0.5）
    // 运动矢量量级二分：保持已验证方向，只缩放送入 FSR2 的像素量级。
    // 1.0 为现有行为；0.5/2.0 用于隔离“解码量级错误”造成的历史重投影拖影。
    float ffx12_motion_scale = 1.0f;
    float ffx12_camera_near = 0.25f;
    float ffx12_camera_far = 6000.0f;
    // 同一 Render generation 的双缓冲输出只复制首个 SDK 结果，绝不二次推进 FSR2 history。
    bool ffx12_reuse_same_generation = true;
    bool ffx12_output_mark = false;     // 输出标记（诊断：验证画面来源是否 ffx12）
    float ffx12_fov_scale = 1.0f;       // FOV 缩放（AA 重投影验证：1.0=45°）
    // 2026-11-10 实机复测推翻 2026-08-25 的结论：本版本游戏**不再**滞后一帧。
    // 设 1（用上一帧 jitter）会让整个画面变模糊，且不解决 K 预设拖影；设 0 才与 FFX 持平。
    // 四处统一为 0：结构体默认 / load_config fallback / package.ini / Deploy-Bridge.ps1。
    bool ffx12_jitter_delay = false;
    bool ffx12_force_reset = false;   // 诊断：每帧强制 FSR2 reset（与正常对比：相同=历史零贡献/单帧重建）
    // 原生 D3D11 纯 GPU 传输（自建 D3D12 + NT 共享句柄 + D3D11.4 fence）。
    // 默认开：GpuInteropProbe 已在本机字节级验证；不劫持游戏设备为 On12（进场前冻结根因）。
    bool ffx12_gpu_interop = true;
#endif
    // 2026-11-28（L2 #24② Stage 1：输入颜色零拷贝）：opt-in，默认 0 = 与改动前逐字节一致。
    // 为什么字段放在 FSR2_TRANSLATION_EXPERIMENTAL 守卫**之外**：钩子谓词
    // need_create_texture_hook() 在任何构建里都要读得到这个字段。
    // 读取点（:4357-4359 的 GetPrivateProfileIntW + set_zero_copy）与 Ffx12AsyncUpscale 等键
    // 一样在 FSR2_TRANSLATION_EXPERIMENTAL 段内；该宏关闭时整条 native/ffx12 链本就不编译，
    // set_zero_copy 不会被调用、g_zero_copy 保持 false ⇒ 钩子不装，行为等同键=0。
    bool ffx12_zero_copy = false;
    // 输出零拷贝（2026-11-28，Stage 2）：同样放在守卫之外 —— 创建钩子的门禁块要读到它。
    // 语义上依赖 ffx12_zero_copy=1：注入只在输入键的块里求值（见 hooked_create_texture_2d）。
    bool ffx12_zero_copy_output = false;
    // 2026-12-19（自适应负 MipLODBias 与强制各向异性过滤）：放在所有守卫之外，确保任意构型可读。
    sampler_mip_bias::Config sampler_mip_bias_cfg {};
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    // 2026-12-24（路线 A 生产化）：NGX 专用 16-bit MV/RT 池精度升格（NgxMvPrecisionUpgrade，默认 0=关）。
    bool ngx_mv_precision_upgrade = false;
#endif
    bool show_osd = false;
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    bool enable_similarity_probe = false;
    bool reset_similarity_on_recording = true;
#endif
    std::uint32_t candidate_limit_per_frame = 64;
    std::uint32_t interesting_dispatch_log_limit = 256;
    std::uint32_t interesting_dispatch_phase_gap_ms = 1500;
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    std::uint32_t similarity_report_interval_ms = 2000;
#endif
    std::wstring run_label;
};

struct ResourceInfo
{
    std::uint64_t resource_key = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT view_format = DXGI_FORMAT_UNKNOWN;
    std::uint32_t bind_flags = 0;
    std::uint32_t misc_flags = 0;
};

struct BufferInfo
{
    std::uint64_t resource_key = 0;
    std::uint32_t byte_width = 0;
    std::uint32_t bind_flags = 0;
    std::uint32_t usage = 0;
    std::uint32_t binding_slot = UINT32_MAX;
    std::uint64_t last_update_hash = 0;
    std::uint32_t last_update_size = 0;
};

struct DispatchState
{
    std::array<BufferInfo, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT> vs_cbs {};
    std::array<ResourceInfo, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> ps_srvs {};
    std::array<BufferInfo, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT> ps_cbs {};
    std::array<ResourceInfo, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> cs_srvs {};
    std::array<ResourceInfo, D3D11_1_UAV_SLOT_COUNT> cs_uavs {};
    std::array<BufferInfo, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT> cs_cbs {};
    std::array<ResourceInfo, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvs {};
    ResourceInfo dsv {};
    std::uint64_t current_cs_shader = 0;
    std::uint64_t current_cs_hash = 0;
    std::size_t current_cs_size = 0;
    std::uint64_t current_vs_shader = 0;
    std::uint64_t current_vs_hash = 0;
    std::size_t current_vs_size = 0;
    std::uint64_t current_ps_shader = 0;
    std::uint64_t current_ps_hash = 0;
    std::size_t current_ps_size = 0;
    std::uint32_t viewport_width = 0;
    std::uint32_t viewport_height = 0;
    std::uint64_t frame_index = 0;
    std::uint32_t candidate_count = 0;
    std::uint32_t backbuffer_width = 0;
    std::uint32_t backbuffer_height = 0;
};

#if defined(DX11FSRBRIDGE_FINAL_SCENE_PROBE)
struct FinalSceneProbeCandidate
{
    std::uint64_t resource_key = 0;
    ResourceInfo source0 {};
    std::uint64_t pixel_shader_hash = 0;
    std::size_t pixel_shader_size = 0;
    std::uint64_t vertex_shader_hash = 0;
    std::size_t vertex_shader_size = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    std::uint32_t viewport_width = 0;
    std::uint32_t viewport_height = 0;
    std::uint32_t render_target_count = 0;
    std::uint32_t element_count = 0;
    bool indexed = false;
    bool backbuffer = false;
    std::uint32_t display_draw_ordinal = 0;
    std::uint32_t backbuffer_draw_ordinal = 0;
};

struct FinalSceneProbeFrame
{
    std::uint64_t frame_index = 0;
    std::uint32_t display_target_draws = 0;
    std::uint32_t backbuffer_draws = 0;
    std::array<FinalSceneProbeCandidate, 16> candidates {};
    std::uint32_t candidate_count = 0;
    std::array<FinalSceneProbeCandidate, 16> tail_candidates {};
    std::uint32_t tail_candidate_count = 0;
};

struct FinalSceneSnapshotState
{
    ID3D11Texture2D *texture = nullptr;
    ID3D11Query *completion_query = nullptr;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    std::uint64_t queued_frame = 0;
    std::uint64_t queued_count = 0;
    std::uint64_t completed_count = 0;
    bool pending = false;
};
#endif

struct ColorSourceWrite
{
    std::uint64_t sequence = 0;
    std::string stage;
    std::uint64_t shader_hash = 0;
    std::size_t shader_size = 0;
    std::uint32_t call_x = 0;
    std::uint32_t call_y = 0;
    std::uint32_t call_z = 0;
    std::uint32_t viewport_width = 0;
    std::uint32_t viewport_height = 0;
    std::uint64_t vertex_shader_hash = 0;
    std::size_t vertex_shader_size = 0;
    std::vector<ResourceInfo> inputs;
    std::vector<BufferInfo> constant_buffers;
    std::vector<BufferInfo> vertex_constant_buffers;
};

struct OptiScalerBridgePacket
{
    std::uint64_t frame_index = 0;
    std::uint32_t output_width = 0;
    std::uint32_t output_height = 0;
    std::uint32_t render_width = 0;
    std::uint32_t render_height = 0;
    ResourceInfo color {};
    ResourceInfo motion {};
    ResourceInfo depth {};
    ResourceInfo output {};
    std::uint64_t compute_shader = 0;
    std::uint64_t compute_shader_hash = 0;
    std::wstring path = L"compute";
};

struct ShaderInfo
{
    std::uint64_t hash = 0;
    std::size_t bytecode_size = 0;
    bool reflected = false;
    UINT thread_x = 0;
    UINT thread_y = 0;
    UINT thread_z = 0;
    UINT cb_count = 0;
    UINT sampler_count = 0;
    UINT srv_2d_count = 0;
    UINT srv_3d_count = 0;
    UINT srv_other_count = 0;
    UINT uav_2d_count = 0;
    UINT uav_3d_count = 0;
    UINT uav_other_count = 0;
};

#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
struct SimilarityStats
{
    ULONGLONG first_event_tick = 0;
    ULONGLONG last_event_tick = 0;
    std::uint64_t dispatch_count = 0;
    std::uint64_t draw_count = 0;
    std::uint64_t lowres_input_hits = 0;
    std::uint64_t fullres_output_hits = 0;
    std::uint64_t depth_input_hits = 0;
    std::uint64_t motion_input_hits = 0;
    std::uint64_t history_read_after_write_hits = 0;
    std::uint64_t temporal_chain_hits = 0;
    std::uint32_t output_width = 0;
    std::uint32_t output_height = 0;
    ULONGLONG last_report_tick = 0;
    std::unordered_map<std::uint64_t, std::uint64_t> cs_hash_counts;
    std::unordered_map<std::uint64_t, std::uint64_t> ps_hash_counts;
    std::unordered_map<std::uint64_t, std::uint64_t> ps_post_hash_counts;
    std::unordered_map<std::uint64_t, std::string> resource_last_writer;
    std::unordered_map<std::uint64_t, std::uint64_t> resource_read_after_write_counts;
    std::unordered_map<std::string, std::uint64_t> lowres_candidates;
    std::unordered_map<std::string, std::uint64_t> fullres_candidates;
    std::unordered_map<std::string, std::uint64_t> depth_candidates;
    std::unordered_map<std::string, std::uint64_t> motion_candidates;
    std::unordered_map<std::string, std::uint64_t> cs_2d_post_contexts;
    std::unordered_map<std::string, std::uint64_t> ps_post_contexts;
};
#endif

struct ModeMatch
{
    std::wstring name = L"未确定";
    std::uint32_t score = 0;
    std::uint32_t total = 0;
};

HMODULE g_module = nullptr;
Config g_config;
std::filesystem::path g_module_dir;
std::filesystem::path g_log_path;
#if defined(DX11FSRBRIDGE_FG_DXGI_DIAGNOSTICS)
std::atomic_uint64_t g_dxgi_swapchain_request_id = 0;
#endif
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
std::filesystem::path g_frames_path;
std::filesystem::path g_ps_trace_path;
std::filesystem::path g_texture_trace_path;
#endif
std::mutex g_log_mutex;
#if defined(DX11FSRBRIDGE_FINAL_SCENE_PROBE)
std::mutex g_final_scene_probe_mutex;
std::unordered_set<std::uint64_t> g_final_scene_probe_backbuffers;
std::unordered_set<std::uint64_t> g_final_scene_probe_signatures;
FinalSceneProbeFrame g_final_scene_probe_frame;
std::mutex g_final_scene_snapshot_mutex;
FinalSceneSnapshotState g_final_scene_snapshot;
#endif
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
std::filesystem::path g_similarity_path;
std::mutex g_similarity_mutex;
SimilarityStats g_similarity;
std::unordered_map<std::string, SimilarityStats> g_similarity_archives;
#endif
std::atomic_bool g_logging_enabled = false;
// 当前日志等级（0=error 1=info 2=debug 3=trace）；load_config 同步 g_config.log_level。
// Ffx12Backend 等跨模块引用（timing 独立落盘门控）。
int g_bridge_log_level = 1;
// 显卡路由摘要（initialize 早期产生、被 reset_log 清空）——存全局，active 后补打保证可见
//
// 2026-11-14（路由摘要跨线程裸读写，可致 use-after-free）：本块原先是 4 个裸
//   std::string（型号 / vendor 标签 / SDK 路径 / auto 落位摘要）配 2 个裸 bool：
//   由**设备创建 hook**（record_adapter_info ->
//   resolve_backend_auto）写入，由 **draw 派发路径**（log_focus_block，两个调用点都在
//   try_fsr2_translation_draw 内）读取，而两者是否同线程**没有任何代码保证**。
//   std::string 的读-写竞争不只是"读到旧值"：写入方重新分配缓冲后，读者可能拿到
//   已释放的旧指针。逐字段加锁也不够 —— 焦点块要把型号与 vendor 打在同一行，
//   跨字段混合值同样是错的。
//   ⇒ 改为**不可变快照 + 原子发布**（AGENTS.md §二.4：跨线程共享必须用 std::atomic）：
//      · 写者一次性构造完整 RouteSnapshot（4 个字段同批可见），再原子发布指针；
//      · 读者 acquire 一次即拿到整份快照 ⇒ 同一行里的字段必然同源，且不需要任何锁
//        （§二.5 热路径红线：draw 路径不新增锁 / I/O / 字符串拼接）。
struct RouteSnapshot
{
    std::string gpu_name;
    std::string vendor_label;
    std::string sdk_path;
    std::string backend_auto_note;
};

// ⚠️ 生命周期：本快照**只发布一次**（进程内），旧快照**不释放**，生命周期等于进程
//   —— 这样读者拿到指针后物理上不可能遇到 use-after-free，读取处也就不需要回收协议。
//   若将来**需要重发布**（例如适配器信息要在运行期更新），**必须先改成带回收的方案**
//   （引用计数 / hazard pointer / RCU 之类）再动手；否则每重发布一次就泄漏一份快照。
static std::atomic<const RouteSnapshot *> g_route_snapshot { nullptr };
// 只保护「判重 + 构造 + 发布」这一段。日志与 ffx12::set_backend() 一律放锁外
// （§二.4：不在持锁期间做 I/O）。
static std::mutex g_route_publish_mutex;
// 为什么这两个标志仍是独立原子、而不是塞进快照：
//   · g_route_applied 必须在**发布之前**就被写入 —— 否则两个线程会各自判重失败、
//     各发布一份（后发布的覆盖先发布的，先发布的泄漏，焦点框还会抖动）；
//   · g_backend_auto_resolved 同理：resolve_backend_auto 要在**构造快照之前**落位后端。
//   两者都只做一次 false->true 翻转，用 exchange/store 让"谁抢到发布权"成为单点事实。
static std::atomic_bool g_route_applied { false }; // 路由已应用（防止设备补检重复应用）
// Ffx12Backend=auto（按显卡型号自动落位后端）：
//   requested —— ini 里写了 auto，等首个非零 vendor 的适配器信息才判；
//   resolved  —— 已落位。后端是进程级单值，只判一次：后续再看到别的适配器不改后端
//                （多适配器机器上设备可能不止一个）。
//   note      —— 落位摘要（"auto=ngx vendor=0x10DE"），**存在 RouteSnapshot 里**
//                （g_route_snapshot->backend_auto_note），不再有独立全局 —— 它要和
//                型号/vendor 在同一份快照里发布，否则焦点块可能读到"新 note + 旧型号"。
// requested 保持裸 bool：写入在 load_config，读取在设备创建 hook。
// ⚠️ 2026-11-14（审查：注释不实）：原先这里写「此后只读，不存在竞争」，但写点与读点
//   是否同线程**没有代码保证** —— 那正是本次重构要解决的问题。故这是**形式上的数据竞争**，
//   与旧代码同形、非本次引入。未改成原子：本值只判一次且写点早于 hook 安装，实测未观察到
//   问题；但按 §二.4 严格说它不合规，留给后续独立改动（§一.3：不混进本次）。
static bool g_backend_auto_requested = false;
// 2026-11-14（见上方 RouteSnapshot 注释）：resolved 必须在发布快照**之前**落位，
// 故不能塞进快照；用原子 + exchange 保证"落位"这件事在并发下只发生一次。
static std::atomic_bool g_backend_auto_resolved { false };

// OptiScaler 输出定向修复——XeSS/DLSS 的 jitter 需 ≤±0.5（像素/归一化），
// FSR 输出保持原样（互不干扰）。运行时按 OptiScaler.ini 的 Dx11Upscaler/Dx12Upscaler 判定
// （用户菜单切换会写回 INI；限频刷新）。
enum class OptiOutput
{
    Fsr,   // FSR 系（fsr21/22/31/31_12 等）——不干预
    XeSS,  // xess / xess_12
    Dlss,  // dlss
    Unknown
};
static std::atomic<OptiOutput> g_opti_output { OptiOutput::Unknown };
static std::atomic_uint64_t g_opti_output_check_tick { 0 };

static bool contains_ci(const std::wstring &hay, const wchar_t *needle); // 定义在后（classify 区）

// 2026-12-20：缓存 OptiScaler.ini 路径与文件修改时间，避免每 500ms 在渲染线程构造 filesystem::path
// 查盘并在文件未变化时反复 GetPrivateProfileStringW；文件不存在时降频为 5000ms 复查。
static std::atomic<std::uint64_t> g_opti_ini_mtime_raw { 0 };
static std::atomic_bool g_opti_ini_exists { false };

static const std::wstring &optiscaler_ini_path()
{
    static const std::wstring path = []() -> std::wstring
    {
        std::wstring full = g_module_dir.parent_path().wstring();
        if (!full.empty())
            full += L"\\";
        full += L"OptiScaler\\OptiScaler.ini";
        return full;
    }();
    return path;
}

static OptiOutput read_optiscaler_output_state()
{
    OptiOutput out = OptiOutput::Fsr; // 默认 FSR（不干预）
    const std::wstring &ini_path = optiscaler_ini_path();
    WIN32_FILE_ATTRIBUTE_DATA fad {};
    if (ini_path.empty() || GetFileAttributesExW(ini_path.c_str(), GetFileExInfoStandard, &fad) == 0)
    {
        g_opti_ini_exists.store(false, std::memory_order_relaxed);
        g_opti_ini_mtime_raw.store(0, std::memory_order_relaxed);
        return out;
    }
    g_opti_ini_exists.store(true, std::memory_order_relaxed);
    const std::uint64_t mtime_raw =
        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(fad.ftLastWriteTime.dwHighDateTime)) << 32) |
        static_cast<std::uint32_t>(fad.ftLastWriteTime.dwLowDateTime);
    const std::uint64_t cached_mtime = g_opti_ini_mtime_raw.load(std::memory_order_relaxed);
    if (cached_mtime == mtime_raw)
        return g_opti_output.load(std::memory_order_relaxed);
    g_opti_ini_mtime_raw.store(mtime_raw, std::memory_order_relaxed);
    wchar_t buf[64] {};
    // 当前 Bridge 的 dx11on12 输出由 Dx12Upscaler 决定（用户菜单切换写回该键）；
    // Dx11Upscaler 不参与判定。
    GetPrivateProfileStringW(L"Upscalers", L"Dx12Upscaler", L"", buf,
                             static_cast<DWORD>(std::size(buf)), ini_path.c_str());
    const std::wstring sel = buf;
    if (contains_ci(sel, L"xess"))
        out = OptiOutput::XeSS;
    else if (contains_ci(sel, L"dlss"))
        out = OptiOutput::Dlss;
    return out;
}

// 限频刷新（存在时每 500ms 检查文件修改时间；不存在时每 5000ms 复查一次；
// 2026-12-20：仅 mtime 变化才重新读取 INI，无 OptiScaler 时每 5s 仅一次 GetFileAttributesEx）
static OptiOutput opti_output_current()
{
    const std::uint64_t now = GetTickCount64();
    const std::uint64_t last = g_opti_output_check_tick.load(std::memory_order_relaxed);
    const std::uint64_t interval = g_opti_ini_exists.load(std::memory_order_relaxed) ? 500 : 5000;
    if (last == 0 || now - last >= interval)
    {
        g_opti_output_check_tick.store(now, std::memory_order_relaxed);
        const OptiOutput fresh = read_optiscaler_output_state();
        g_opti_output.store(fresh, std::memory_order_relaxed);
        return fresh;
    }
    return g_opti_output.load(std::memory_order_relaxed);
}
// 显卡信息记录（**已不做路由**；定义于 initialize 之前，设备创建 hook 先于定义处使用）
static void record_adapter_info(std::uint32_t vendor, std::uint32_t device_id, const std::wstring &desc);
// 2026-11-14（路由摘要改快照发布）：本函数原先把 note 直接写一个裸全局字符串，
// 而 note 必须与型号/vendor 在同一份 RouteSnapshot 里发布 ⇒ 改成**返回** note，
// 由调用方（record_adapter_info）一次性构造完整快照。vendor_label 由参数传入：
// 函数内部不再读任何路由全局，读点只剩"发布"那一处。
// want_ngx_out：本函数只做**纯计算**，不落位后端、不打日志 —— 那两个副作用由
// apply_backend_auto_result 在快照**发布之后**执行（理由见该函数的注释）。
// resolved_out：本次调用**是否真的落位了后端**。调用方必须据此决定要不要执行副作用 ——
//   本函数有提前返回路径（未写 auto / vendor==0 / 别人先落位），那几种情况下 want_ngx 无意义。
static std::string resolve_backend_auto(std::uint32_t vendor, std::uint32_t device_id,
                                        const std::wstring &desc, const std::string &vendor_label,
                                        bool &want_ngx_out, bool &resolved_out);
static void apply_backend_auto_result(bool want_ngx, const std::string &note);
static void route_from_d3d11_device(ID3D11Device *d3d11_device);
// P1 单实例接管的**生效值**：ini 取值，或后端强制。
// 为什么 NGX 必须强制（2026-11-13 代码审计）：NGX 的 feature 与资源池是**全局唯一实例**
// （NgxBackend.cpp 的 `NgxInstance g_inst`，v8 起不再是 map + LRU），只支持一条流水线。
// 全量接管 + 两路视图交替派发时：尺寸/格式不同 ⇒ 每次 instance_key 变化都
// destroy_instance() + create_instance()；尺寸格式全等 ⇒ 走跨 key 复用，但每帧把
// g_inst.first 置 true 复位时域（那里的原话：否则两个视图的时域累积互相污染）。
// 两种都不可能两路同时正常出图 ⇒ 本键对 NGX 后端无效，一律只接管一个实例。
static bool single_instance_takeover_effective()
{
    return g_config.ffx12_single_instance || ffx12::backend() == ffx12::BackendKind::Ngx;
}

// 后端选择行（`ngx_core backend=…`）的单实例状态后缀：只在「ini 写 0 却被强制」时出现，
// 让日志里的**配置值**与**生效值**能分开读（AGENTS.md §五.6 日志口径自洽）。
static std::string single_instance_log_suffix()
{
    return (!g_config.ffx12_single_instance && ffx12::backend() == ffx12::BackendKind::Ngx)
        ? " single_instance=forced"
        : "";
}
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
std::mutex g_ps_trace_mutex;
std::ofstream g_ps_trace_stream;
std::atomic_uint32_t g_ps_trace_count = 0;
std::atomic_uint64_t g_texture_trace_until_tick = 0;
std::atomic_uint32_t g_texture_trace_count = 0;
#endif
// jitter 数据源定位（功能性，正式版保留）：记录当前目标 draw 的 PS cb0。
// 快照链只跟踪这一个 buffer（全量跟踪每帧 Map/Unmap 会导致 3 FPS），
// target_jitter_pixels 依赖它的 g_buffer_snapshots 内容读取 TAA 抖动。
std::atomic_uint64_t g_trace_ps_cb0_key = 0;
std::atomic_uint64_t g_current_ps_hash = 0;
// 2026-11-27：on-demand 模式下 `hooked_ps_set_shader` 直接透传、不维护 `g_current_ps_hash`
// （那样要保持原有开销/行为），但 PS 门控需要一个"当前 PS 是谁"的廉价影子。
// 这里只存**原始指针**（不做哈希查找、不进锁）——门控只拿它和自己学到的集合比。
std::atomic_uint64_t g_on_demand_ps_key = 0;
std::atomic_uint64_t g_mode2_fast_target_ps_hash = 0;
std::atomic_uint64_t g_mode2_fast_target_ps_key = 0;
std::mutex g_replacement_mutex;
std::vector<std::uint8_t> g_spatial_copy_bytecode;
bool g_spatial_copy_compile_attempted = false;
ID3D11Device *g_replacement_device = nullptr;
ID3D11PixelShader *g_spatial_copy_shader = nullptr;
bool g_spatial_copy_create_failed = false;
std::atomic_uint64_t g_replacement_draw_count = 0;

struct HdrSdrToneMapResources
{
    ID3D11Device *device = nullptr;
    ID3D11Texture2D *source_copy = nullptr;
    ID3D11ShaderResourceView *source_view = nullptr;
    ID3D11RenderTargetView *source_target_view = nullptr;
    ID3D11RenderTargetView *target_view = nullptr;
    ID3D11Texture2D *target_texture = nullptr;
    ID3D11VertexShader *vertex_shader = nullptr;
    ID3D11PixelShader *pixel_shader = nullptr;
    ID3D11SamplerState *sampler = nullptr;
    ID3D11Buffer *constants = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT width = 0;
    UINT height = 0;
    std::uint64_t target_key = 0;
};

std::mutex g_hdr_sdr_tone_map_mutex;
HdrSdrToneMapResources g_hdr_sdr_tone_map_resources;
std::vector<std::uint8_t> g_hdr_sdr_tone_map_vs_bytecode;
std::vector<std::uint8_t> g_hdr_sdr_tone_map_ps_bytecode;
bool g_hdr_sdr_tone_map_shader_compile_attempted = false;
bool g_hdr_sdr_tone_map_shader_create_failed = false;
std::atomic_bool g_hdr_sdr_tone_map_logged = false;

std::mutex g_swapchain_backbuffer_mutex;
std::unordered_set<std::uint64_t> g_swapchain_backbuffer_resources;
std::mutex g_hdr_composite_probe_mutex;
std::unordered_set<std::uint64_t> g_hdr_composite_probe_signatures;
std::atomic_uint32_t g_hdr_composite_probe_count = 0;
// 2026-12-23（P1 多实例活性改用 Present 帧级）：仅在真实 Present 成功完成时递增的帧计数。
// 为什么需要它：墙钟活性窗口会把已停渲、但 Present 稍晚的实例继续当作活跃，而加载/卡顿
// 停帧又可能把仍在画的实例误判失活；改用成功完成的 Present 推进量，逐帧区分"谁还在出画"。
// 放在 FSR2 翻译实验门控之外：所有构型都要在 Present 回调与 P1 裁决处可见。
std::atomic<std::uint64_t> g_p1_present_epoch { 0 };
#if defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
std::atomic_uint64_t g_fsr2_translation_dispatch_count = 0;
std::atomic_uint32_t g_fsr2_translation_failure_count = 0;
std::atomic_uint64_t g_fsr2_translation_candidate_count = 0;
std::atomic_uint64_t g_fsr2_stale_producer_fallback_count = 0;
std::atomic_uint64_t g_fsr2_late_composed_dispatch_count = 0;
std::atomic_bool g_fsr2_dx11on12_block_logged = false;
std::atomic_bool g_fsr2_output_validation_logged = false;
std::atomic_bool g_fsr2_input_textures_dumped = false;
std::atomic_bool g_fsr2_output_pair_dumped = false;
std::atomic_uint32_t g_fsr2_pre_color_capture_index = 0;
std::atomic_bool g_fsr2_pre_color_capture_key_down = false;
std::atomic_uint32_t g_fsr2_input_sequence_capture_index = 0;
std::atomic_uint32_t g_fsr2_input_sequence_frames_remaining = 0;
std::atomic_bool g_fsr2_input_sequence_key_down = false;
std::atomic_bool g_fsr2_color_producers_dumped = false;
std::atomic_bool g_fsr2_motion_producers_dumped = false;
std::atomic_bool g_fsr2_color_candidate_dumped = false;
std::atomic_bool g_fsr2_same_frame_capture_pending = false;
std::atomic_uint32_t g_fsr2_early_output_probe_frames_remaining = 0;
std::atomic_uint64_t g_fsr2_candidate_color_resource = 0;
std::atomic_uint64_t g_fsr2_candidate_producer_output_resource = 0;
std::atomic_uint64_t g_fsr2_candidate_producer_generation = 0;
std::atomic_uint64_t g_fsr2_dynamic_producer_generation = 0;
std::atomic_uint64_t g_fsr2_locked_color_producer_ps_hash = 0;
std::atomic_uint64_t g_fsr2_rejected_color_producer_count = 0;
std::atomic_uint64_t g_fsr2_candidate_sequence = 0;
std::mutex g_fsr2_candidate_color_view_mutex;
ID3D11ShaderResourceView *g_fsr2_candidate_color_view = nullptr;
struct Fsr2DynamicColorTarget
{
    std::uint64_t resource_key = 0;
    std::uint32_t render_width = 0;
    std::uint32_t render_height = 0;
    std::uint32_t output_width = 0;
    std::uint32_t output_height = 0;
};
std::mutex g_fsr2_dynamic_color_path_mutex;
std::deque<Fsr2DynamicColorTarget> g_fsr2_dynamic_color_targets;
std::unordered_map<std::uint64_t, std::uint64_t> g_fsr2_latest_producer_write_generations;
std::unordered_map<std::uint64_t, std::uint64_t> g_fsr2_consumed_producer_generations;
std::unordered_map<std::uint64_t, bool> g_fsr2_late_path_states;
std::atomic_uint64_t g_fsr2_color_path_switch_count = 0;
std::atomic_uint64_t g_fsr2_optiscaler_config_next_poll_tick = 0;
std::atomic_uint64_t g_fsr2_optiscaler_config_last_write = 0;
std::atomic_uint32_t g_fsr2_optiscaler_config_reset_frames_remaining = 0;
std::atomic_uint64_t g_fsr2_optiscaler_log_next_poll_tick = 0;
std::atomic_uint64_t g_fsr2_optiscaler_log_last_write = 0;
std::atomic_uint64_t g_fsr2_optiscaler_log_reset_until_tick = 0;
std::optional<Fsr2DynamicColorTarget> match_fsr2_dynamic_color_producer();
struct Fsr2ColorReplayState
{
    ID3D11PixelShader *pixel_shader = nullptr;
    std::array<ID3D11ShaderResourceView *, 7> shader_resources {};
    ID3D11Buffer *constant_buffer = nullptr;
    std::array<ID3D11SamplerState *, 6> samplers {};
    UINT exposure_slot = UINT_MAX;
    std::uint64_t producer_output_resource_key = 0;
    std::uint64_t producer_generation = 0;
    std::uint32_t render_width = 0;
    std::uint32_t render_height = 0;
};
std::mutex g_fsr2_color_replay_mutex;
Fsr2ColorReplayState g_fsr2_color_replay_state;
ID3D11Device *g_fsr2_color_replay_device = nullptr;
ID3D11Texture2D *g_fsr2_color_replay_output = nullptr;
ID3D11ShaderResourceView *g_fsr2_color_replay_output_view = nullptr;
std::uint32_t g_fsr2_color_replay_output_width = 0;
std::uint32_t g_fsr2_color_replay_output_height = 0;
DXGI_FORMAT g_fsr2_color_replay_output_format = DXGI_FORMAT_UNKNOWN;
std::atomic_uint64_t g_fsr2_color_replay_count = 0;
// ⚠️ 2026-09-27：`Fsr2GpuTimingSlot` 与 `g_fsr2_gpu_timing_*` 全局已随死代码删除
//   （详见 `consume_fsr2_optiscaler_config_reset()` 上方的说明）。
// ⚠️ 2026-09-27：`g_fsr2_translation_recovery_requested` 已按死代码删除（只写不读、无任何引用）。
// 上次成功接管（skip_original_draw）的 tick；用于检测"翻译空窗"（切原生档、
// 加载、过场、dispatch 失败回退）后恢复时强制重置 FSR2 历史，避免旧场景鬼影。
std::atomic<ULONGLONG> g_fsr2_last_translation_tick { 0 };
std::mutex g_fsr2_neutral_exposure_mutex;
ID3D11Device *g_fsr2_neutral_exposure_device = nullptr;
ID3D11Texture2D *g_fsr2_neutral_exposure_texture = nullptr;
ID3D11ShaderResourceView *g_fsr2_neutral_exposure_view = nullptr;
std::atomic_bool g_fsr2_transient_capture_key_down = false;
std::atomic_uint32_t g_fsr2_transient_capture_frames_remaining = 0;
std::atomic_uint32_t g_fsr2_transient_capture_session = 0;
std::atomic_uint32_t g_fsr2_transient_capture_sample = 0;
std::mutex g_fsr2_transient_capture_mutex;
thread_local std::uint32_t g_fsr2_transient_capture_current_session = 0;
thread_local std::uint32_t g_fsr2_transient_capture_current_sample = 0;
thread_local bool g_fsr2_transient_capture_snapshot = false;
thread_local bool g_fsr2_transient_capture_result_recorded = false;
#endif
thread_local bool g_internal_bridge_dispatch = false;

struct ScopedInternalBridgeDispatch
{
    ScopedInternalBridgeDispatch()
    {
        g_internal_bridge_dispatch = true;
    }

    ~ScopedInternalBridgeDispatch()
    {
        g_internal_bridge_dispatch = false;
    }

    ScopedInternalBridgeDispatch(const ScopedInternalBridgeDispatch &) = delete;
    ScopedInternalBridgeDispatch &operator=(const ScopedInternalBridgeDispatch &) = delete;
};

std::mutex g_state_mutex;
std::atomic_bool g_active { false };
DispatchState g_state;
std::mutex g_color_source_mutex;
std::unordered_map<std::uint64_t, std::deque<ColorSourceWrite>> g_color_source_writes;
std::atomic_uint64_t g_color_source_sequence = 0;
std::mutex g_hook_scan_mutex;
std::string g_last_create_hook_scan;
std::string g_last_loader_hook_scan;
// 上次打印 `patch_skipped` 时的值（2026-09-22）。该计数不受
// `log_loader_activity` 门槛约束，靠这个比较"只在变化时打印"来防刷屏。
std::size_t g_last_iat_patch_skipped = 0;
std::string g_last_hdr_environment_hook_scan;
std::atomic_uint32_t g_hdr_environment_probe_call_count = 0;
std::atomic_bool g_hdr_environment_probe_suppressed_logged = false;
std::atomic_bool g_hdr_output_desc_probe_install_started = false;
std::atomic_uint32_t g_hdr_output_desc_probe_call_count = 0;
std::atomic_bool g_hdr_output_desc_probe_suppressed_logged = false;
std::mutex g_dispatch_signature_mutex;
std::unordered_map<std::string, std::uint32_t> g_dispatch_signature_counts;
ULONGLONG g_last_interesting_dispatch_tick = 0;
std::uint32_t g_dispatch_phase = 0;
std::mutex g_shader_info_mutex;
std::unordered_map<std::uint64_t, ShaderInfo> g_compute_shader_info;
std::unordered_map<std::uint64_t, ShaderInfo> g_vertex_shader_info;
std::unordered_map<std::uint64_t, ShaderInfo> g_pixel_shader_info;
std::unordered_map<std::uint64_t, ShaderInfo> g_compute_shader_info_by_hash;
std::mutex g_buffer_info_mutex;
std::unordered_map<std::uint64_t, BufferInfo> g_buffer_info;
struct MappedBufferInfo
{
    void *data = nullptr;
    std::uint32_t size = 0;
};
std::unordered_map<std::uint64_t, MappedBufferInfo> g_mapped_buffers;
std::unordered_map<std::uint64_t, std::vector<std::uint8_t>> g_buffer_snapshots;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
std::mutex g_osd_mutex;
std::wstring g_osd_text = L"Dx11FsrBridge\n正在初始化";
std::atomic_bool g_osd_running { false };
std::atomic<HWND> g_osd_window { nullptr };
HANDLE g_osd_thread = nullptr;
#endif
std::mutex g_mode_mutex;
std::vector<std::string> g_recent_mode_features;
std::unordered_map<int, std::vector<std::string>> g_mode_samples;
std::wstring g_mode_status = L"未校准";
int g_recording_mode = 0;

using create_device_and_swapchain_fn = HRESULT(WINAPI *)(
    IDXGIAdapter *,
    D3D_DRIVER_TYPE,
    HMODULE,
    UINT,
    const D3D_FEATURE_LEVEL *,
    UINT,
    UINT,
    const DXGI_SWAP_CHAIN_DESC *,
    IDXGISwapChain **,
    ID3D11Device **,
    D3D_FEATURE_LEVEL *,
    ID3D11DeviceContext **);
using create_device_fn = HRESULT(WINAPI *)(
    IDXGIAdapter *,
    D3D_DRIVER_TYPE,
    HMODULE,
    UINT,
    const D3D_FEATURE_LEVEL *,
    UINT,
    UINT,
    ID3D11Device **,
    D3D_FEATURE_LEVEL *,
    ID3D11DeviceContext **);
using load_library_a_fn = HMODULE(WINAPI *)(LPCSTR);
using load_library_w_fn = HMODULE(WINAPI *)(LPCWSTR);
using load_library_ex_a_fn = HMODULE(WINAPI *)(LPCSTR, HANDLE, DWORD);
using load_library_ex_w_fn = HMODULE(WINAPI *)(LPCWSTR, HANDLE, DWORD);
using get_proc_address_fn = FARPROC(WINAPI *)(HMODULE, LPCSTR);
using display_config_get_device_info_fn = LONG(WINAPI *)(DISPLAYCONFIG_DEVICE_INFO_HEADER *);
using display_config_set_device_info_fn = LONG(WINAPI *)(DISPLAYCONFIG_DEVICE_INFO_HEADER *);
using output_get_desc1_fn = HRESULT(STDMETHODCALLTYPE *)(IDXGIOutput6 *, DXGI_OUTPUT_DESC1 *);
using factory_create_swap_chain_fn = HRESULT(STDMETHODCALLTYPE *)(IDXGIFactory *, IUnknown *, DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **);
using factory2_create_swap_chain_for_hwnd_fn = HRESULT(STDMETHODCALLTYPE *)(IDXGIFactory2 *, IUnknown *, HWND, const DXGI_SWAP_CHAIN_DESC1 *, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *, IDXGIOutput *, IDXGISwapChain1 **);
using create_buffer_fn = HRESULT(STDMETHODCALLTYPE *)(ID3D11Device *, const D3D11_BUFFER_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Buffer **);
using create_texture_2d_fn = HRESULT(STDMETHODCALLTYPE *)(ID3D11Device *, const D3D11_TEXTURE2D_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Texture2D **);
using create_vertex_shader_fn = HRESULT(STDMETHODCALLTYPE *)(ID3D11Device *, const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11VertexShader **);
using create_pixel_shader_fn = HRESULT(STDMETHODCALLTYPE *)(ID3D11Device *, const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11PixelShader **);
using create_compute_shader_fn = HRESULT(STDMETHODCALLTYPE *)(ID3D11Device *, const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11ComputeShader **);
using create_sampler_state_fn = HRESULT(STDMETHODCALLTYPE *)(ID3D11Device *, const D3D11_SAMPLER_DESC *, ID3D11SamplerState **);
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
using create_srv_fn = HRESULT(STDMETHODCALLTYPE *)(ID3D11Device *, ID3D11Resource *, const D3D11_SHADER_RESOURCE_VIEW_DESC *, ID3D11ShaderResourceView **);
using create_uav_fn = HRESULT(STDMETHODCALLTYPE *)(ID3D11Device *, ID3D11Resource *, const D3D11_UNORDERED_ACCESS_VIEW_DESC *, ID3D11UnorderedAccessView **);
using create_rtv_fn = HRESULT(STDMETHODCALLTYPE *)(ID3D11Device *, ID3D11Resource *, const D3D11_RENDER_TARGET_VIEW_DESC *, ID3D11RenderTargetView **);
#endif

using present_fn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
using vs_set_constant_buffers_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT, ID3D11Buffer *const *);
using vs_set_shader_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, ID3D11VertexShader *, ID3D11ClassInstance *const *, UINT);
using ps_set_shader_resources_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT, ID3D11ShaderResourceView *const *);
using ps_set_shader_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, ID3D11PixelShader *, ID3D11ClassInstance *const *, UINT);
using ps_set_samplers_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT, ID3D11SamplerState *const *);
using ps_set_constant_buffers_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT, ID3D11Buffer *const *);
using cs_set_shader_resources_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT, ID3D11ShaderResourceView *const *);
using cs_set_uavs_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT, ID3D11UnorderedAccessView *const *, const UINT *);
using cs_set_shader_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, ID3D11ComputeShader *, ID3D11ClassInstance *const *, UINT);
using cs_set_constant_buffers_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT, ID3D11Buffer *const *);
using om_set_render_targets_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, ID3D11RenderTargetView *const *, ID3D11DepthStencilView *);
using om_set_render_targets_and_uavs_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT,
    ID3D11RenderTargetView *const *, ID3D11DepthStencilView *, UINT, UINT,
    ID3D11UnorderedAccessView *const *, const UINT *);
using om_set_blend_state_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, ID3D11BlendState *,
    const FLOAT[4], UINT);
using dispatch_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT, UINT);
using draw_indexed_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT, INT);
using draw_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
using draw_indexed_instanced_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT, UINT, INT, UINT);
using draw_instanced_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT, UINT);
#endif
using map_fn = HRESULT(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, ID3D11Resource *, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE *);
using unmap_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, ID3D11Resource *, UINT);
using rs_set_viewports_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, const D3D11_VIEWPORT *);
using copy_resource_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, ID3D11Resource *, ID3D11Resource *);
using copy_subresource_region_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, ID3D11Resource *, UINT, UINT, UINT, UINT, ID3D11Resource *, UINT, const D3D11_BOX *);
using update_subresource_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, ID3D11Resource *, UINT, const D3D11_BOX *, const void *, UINT, UINT);
using clear_rtv_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, ID3D11RenderTargetView *, const FLOAT[4]);
using clear_dsv_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, ID3D11DepthStencilView *, UINT, FLOAT, UINT8);
using set_fullscreen_state_fn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, BOOL, IDXGIOutput *);
using get_fullscreen_state_fn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, BOOL *, IDXGIOutput **);
using resize_buffers_fn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using resize_target_fn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, const DXGI_MODE_DESC *);
using check_color_space_support_fn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain3 *, DXGI_COLOR_SPACE_TYPE, UINT *);
using set_color_space1_fn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain3 *, DXGI_COLOR_SPACE_TYPE);
using set_hdr_metadata_fn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain4 *, DXGI_HDR_METADATA_TYPE, UINT, void *);

create_device_and_swapchain_fn g_original_create_device_and_swapchain = nullptr;
create_device_fn g_original_create_device = nullptr;
load_library_a_fn g_original_load_library_a = nullptr;
load_library_w_fn g_original_load_library_w = nullptr;
load_library_ex_a_fn g_original_load_library_ex_a = nullptr;
load_library_ex_w_fn g_original_load_library_ex_w = nullptr;
get_proc_address_fn g_original_get_proc_address = nullptr;
display_config_get_device_info_fn g_original_display_config_get_device_info = nullptr;
display_config_set_device_info_fn g_original_display_config_set_device_info = nullptr;
output_get_desc1_fn g_original_output_get_desc1 = nullptr;
factory_create_swap_chain_fn g_original_factory_create_swap_chain = nullptr;
factory2_create_swap_chain_for_hwnd_fn g_original_factory2_create_swap_chain_for_hwnd = nullptr;
create_buffer_fn g_original_create_buffer = nullptr;
create_texture_2d_fn g_original_create_texture_2d = nullptr;
create_vertex_shader_fn g_original_create_vertex_shader = nullptr;
create_pixel_shader_fn g_original_create_pixel_shader = nullptr;
create_compute_shader_fn g_original_create_compute_shader = nullptr;
create_sampler_state_fn g_original_create_sampler_state = nullptr;
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
create_srv_fn g_original_create_srv = nullptr;
create_uav_fn g_original_create_uav = nullptr;
create_rtv_fn g_original_create_rtv = nullptr;
#endif
present_fn g_original_present = nullptr;
std::mutex g_swapchain_present_mutex;
std::unordered_map<void *, present_fn> g_original_present_by_instance;
std::unordered_map<void **, present_fn> g_original_present_by_vtable;
// 2026-12-07（M-11）：无锁游戏交换链白名单（由 install_swapchain_hooks 登记，8 个回调入口只读核验）。
// 改用 Detours 全局代码补丁后，NvPresent64.dll 等外源交换链也会进入 hooked_* 回调，必须零锁识别并直接透传。
constexpr std::size_t k_max_hooked_swapchains = 32;
std::array<std::atomic<void *>, k_max_hooked_swapchains> g_hooked_swapchains {};

bool register_hooked_swapchain(void *swapchain)
{
    if (swapchain == nullptr)
        return false;
    for (const auto &slot : g_hooked_swapchains)
    {
        if (slot.load(std::memory_order_acquire) == swapchain)
            return true;
    }
    for (auto &slot : g_hooked_swapchains)
    {
        void *expected = nullptr;
        if (slot.compare_exchange_strong(expected, swapchain, std::memory_order_release, std::memory_order_acquire))
            return true;
        if (expected == swapchain)
            return true;
    }
    return false;
}

bool is_hooked_game_swapchain(const void *swapchain)
{
    if (swapchain == nullptr)
        return false;
    for (const auto &slot : g_hooked_swapchains)
    {
        if (slot.load(std::memory_order_acquire) == swapchain)
            return true;
    }
    return false;
}

struct SwapchainDetourEntry
{
    void *raw_target = nullptr;
    void *trampoline = nullptr;
    void *detour = nullptr;
};
std::mutex g_swapchain_detours_mutex;
std::unordered_map<void *, void *> g_swapchain_detour_trampolines;
std::vector<SwapchainDetourEntry> g_swapchain_detour_entries;
set_fullscreen_state_fn g_original_set_fullscreen_state = nullptr;
get_fullscreen_state_fn g_original_get_fullscreen_state = nullptr;
resize_buffers_fn g_original_resize_buffers = nullptr;
resize_target_fn g_original_resize_target = nullptr;
check_color_space_support_fn g_original_check_color_space_support = nullptr;
set_color_space1_fn g_original_set_color_space1 = nullptr;
set_hdr_metadata_fn g_original_set_hdr_metadata = nullptr;
std::mutex g_swapchain_resize_mutex;
std::unordered_map<void *, resize_buffers_fn> g_original_resize_buffers_by_instance;

// ---------------------------------------------------------------------------
// 2026-11-21（跨类尾调缺陷，Refs #19）：按**原 vtable 指针**为键登记的原函数表。
//
// 为什么需要这一组表：上面那七个 `g_original_*` 是裸全局变量，安装处（本文件
//   install_swapchain_hooks 的登记段）用 `== nullptr` 作判据 ⇒ **只有第一个交换链会写入，
//   之后永不更新**。而钩子可能装到**不同类**的对象上：实测一次真实会话里先后装到
//   原生 dxgi 交换链与 OptiScaler 的 WrappedIDXGISwapChain4（两个对象地址不同）。
//   第二次安装时这些全局指针全都非空 ⇒ 一条都不写 ⇒ 包装类对象的回调里用
//   **包装类的 this** 去跑**原生 dxgi 的函数体**。这就是 issue #19 的崩溃机制：
//   原生实现开头 `mov rcx,[rcx+8]` 把 this+8 处的字段当第二个 vptr 用，包装对象该字段
//   为 0（探针实测原生交换链 +8 恒为第二个 vptr、非零）⇒ 随后 `mov rax,[rcx]` 读零页。
//
// 为什么按 vtable 而不是按对象作键：同类对象的 vtable 相同（同类即同函数体），
//   用 vtable 作键天然把同类对象归并；clone_and_patch_vtable 本来就持有 source（原表），
//   回调侧也能由 this 反查原表（original_vtable_of_instance）。同类的第二个实例会命中
//   同一条记录，不会误配成别的类。
//
// 为什么每项单独一张 map：七个槽的函数指针类型互不相同（签名不同）。
//   用 union / void* 强转抹平类型 = 自己放弃编译期检查，故不这样做。
//
// 与 g_original_*_by_instance 的分工（**并存，不替代**）：
//   · 本组按**vtable**为键 —— **优先**。键是原 vtable 首地址，正常情形下指向模块 .rdata，
//     进程内稳定、天然按类归并。
//   · 按**对象**为键的那两张（present / resize_buffers）—— resize_buffers 那张已排到本组
//     **之后**，只在拿不到 vtable 键或该类没登记时才兜底；present 那张**本次未改**，
//     仍是 hooked_present 的第一级（遗留，见下面「present 的两处真实风险」）。
//   · 2026-11-21（优先级反转，Refs #19）修正：此前按对象的表排在前面，理由是「更具体」。在本仓库里
//     这个理由不成立 —— 「更具体」的代价正是**键会被复用**：DXGI 交换链销毁后对象地址会被
//     复用，复用给**另一个类**时，按对象的表会命中旧类的函数体、却配上新类的 `this`，
//     正是 issue #19 的崩溃形态。类键更粗：键的**值**不受对象地址被复用影响；但它的**取得**要经按对象地址的表，缺口见下方「类键的限定条件」（2026-11-21 措辞修正，未验证）。
//   · 具体优先级见各回调里的兜底链注释（resize_buffers 是三级链）。
//
// present 的两处真实风险（2026-11-21 记录）：① 未修，② 本次已修。逐条写清现状与修法。
//
//   ①【未修】hooked_present 仍**优先**查按对象地址为键的 g_original_present_by_instance
//     （见 hooked_present 里那两级查找）。该表**只增不减**，DXGI 交换链销毁后对象地址会被
//     复用；复用一个**异类**对象时，查到的就是旧类的函数体 ⇒ 用新类的 this 跑旧类的实现，
//     即 issue #19 的跨类尾调形态，只是命中条件比本次修掉的「全局兜底」更窄。
//     为什么本次不动它：hooked_present 是**每帧**路径，改查找顺序属于热路径改动。
//     按本仓库的规矩，热路径必须先给出帧数采样数据再改 —— 本项目有过「热路径加计时探针
//     吃掉 7~8% 帧数，且测到的其实是探针」的事故，故这里不允许凭「看起来更快」下判断。
//     修它需要先做的：㈠ 用**无诊断探针**的构建，对「present 两级查找 vs 仅按类查找」各采一次
//     帧数（用外部工具或极低采样率，不要每帧计时）；㈡ 数据支持后再交换两级顺序。
//
//   ②【本次已修】present 的**安装期缓存值**此前从裸 vptr 读槽位：若该实例此前已被克隆过，
//     vptr[k_idx_present] 就是 &hooked_present 本身 ⇒ 被当成「原函数」缓存 ⇒ 一调用即
//     无限递归。现改为从原表读（见下方 present 登记块），与另外七个槽同一口径；
//     该块每次安装只跑一次，不在逐帧路径上，故按热路径红线无需测量。
//     仍未修的部分：g_original_present / g_original_present_by_instance 两张表同样
//     **只增不减**（对象销毁后条目保留），故风险 ① 的地址复用缺口不因本条修复而消失。
//     要彻底关掉它需要：给这两张表加**对象销毁时的移除**（目前没有可用的 DXGI 销毁回调
//     能可靠触发移除），或让 present 也只按 vtable 为键 —— 后者正是风险 ① 要先测量的那件事。
//
// 键的类型是 `void **`（即 clone_and_patch_vtable 的 source、原 vtable 的首地址）。
// ---------------------------------------------------------------------------
std::mutex g_swapchain_vtable_originals_mutex;
std::unordered_map<void **, set_fullscreen_state_fn> g_original_set_fullscreen_state_by_vtable;
std::unordered_map<void **, get_fullscreen_state_fn> g_original_get_fullscreen_state_by_vtable;
std::unordered_map<void **, resize_buffers_fn> g_original_resize_buffers_by_vtable;
std::unordered_map<void **, resize_target_fn> g_original_resize_target_by_vtable;
std::unordered_map<void **, check_color_space_support_fn> g_original_check_color_space_support_by_vtable;
std::unordered_map<void **, set_color_space1_fn> g_original_set_color_space1_by_vtable;
std::unordered_map<void **, set_hdr_metadata_fn> g_original_set_hdr_metadata_by_vtable;
#if defined(DX11FSRBRIDGE_COLOR_DIAGNOSTICS)
std::mutex g_fsr2_color_diagnostics_mutex;
std::string g_last_fsr2_color_diagnostics;
#endif
vs_set_constant_buffers_fn g_original_vs_set_constant_buffers = nullptr;
vs_set_shader_fn g_original_vs_set_shader = nullptr;
ps_set_shader_resources_fn g_original_ps_set_shader_resources = nullptr;
ps_set_shader_fn g_original_ps_set_shader = nullptr;
ps_set_samplers_fn g_original_ps_set_samplers = nullptr;
ps_set_constant_buffers_fn g_original_ps_set_constant_buffers = nullptr;
cs_set_shader_resources_fn g_original_cs_set_shader_resources = nullptr;
cs_set_uavs_fn g_original_cs_set_uavs = nullptr;
cs_set_shader_fn g_original_cs_set_shader = nullptr;
cs_set_constant_buffers_fn g_original_cs_set_constant_buffers = nullptr;
om_set_render_targets_fn g_original_om_set_render_targets = nullptr;
om_set_render_targets_and_uavs_fn g_original_om_set_render_targets_and_uavs = nullptr;
om_set_blend_state_fn g_original_om_set_blend_state = nullptr;
dispatch_fn g_original_dispatch = nullptr;
draw_indexed_fn g_original_draw_indexed = nullptr;
draw_fn g_original_draw = nullptr;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
draw_indexed_instanced_fn g_original_draw_indexed_instanced = nullptr;
draw_instanced_fn g_original_draw_instanced = nullptr;
#endif
map_fn g_original_map = nullptr;
unmap_fn g_original_unmap = nullptr;
rs_set_viewports_fn g_original_rs_set_viewports = nullptr;
copy_resource_fn g_original_copy_resource = nullptr;
copy_subresource_region_fn g_original_copy_subresource_region = nullptr;
update_subresource_fn g_original_update_subresource = nullptr;
clear_rtv_fn g_original_clear_rtv = nullptr;
clear_dsv_fn g_original_clear_dsv = nullptr;

std::mutex g_vtable_mutex;
std::unordered_map<void *, void **> g_cloned_vtables;
std::unordered_map<void *, void **> g_original_vtables;
std::mutex g_context_device_hook_mutex;
std::unordered_set<std::uint64_t> g_context_device_hook_attempts;
// 2026-12-04（CPU 热路径去锁）：缓存最近已完成设备纹理钩子检查的 context 指针。
// 开启 Ffx12ZeroCopy=1 后，need_create_texture_hook() 为真，原先每次 OMSetRenderTargets
// 都要走 GetDevice + g_context_device_hook_mutex + unordered_set::insert + Release；
// 这里在 install_device_hooks 完成后 release 发布指针，热路径 1 次 acquire 读即返回。
std::atomic<std::uintptr_t> g_context_device_hook_fast_ctx { 0 };
std::atomic_uint32_t g_native_ldr_final_target_candidate_count { 0 };
std::atomic_uint32_t g_native_ldr_texture_create_observed_count { 0 };
// ---- 输入颜色零拷贝（2026-11-28，L2 #24② Stage 1，opt-in Ffx12ZeroCopy）----
// 这些计数器/配额放在这里而不是贴着钩子：桥的低频 ffx12_dispatch 行（本文件 14000 行附近）
// 要用 g_zc_marked，不能引用"定义在它之后"的变量（C++ 要求先声明）。
constexpr std::uint32_t k_zc_max_textures = 16;
constexpr std::uint64_t k_zc_max_bytes = 256ull * 1024ull * 1024ull;
std::atomic_uint32_t g_zc_marked { 0 };          // 进程累计注入成功（真正标记）的张数
std::atomic_uint32_t g_zc_reserved { 0 };        // 当前活跃在位预留张数（含尚未 CreateTexture2D 的；纹理销毁时自动归还）
std::atomic_uint64_t g_zc_reserved_bytes { 0 };  // 当前活跃在位预留字节数（纹理销毁时自动归还）
std::atomic_uint32_t g_zc_reclaimed { 0 };       // 累计因纹理真实销毁而自动归还的张数（2026-12-04，OPEN-ISSUES §13）
std::atomic_uint32_t g_zc_skipped { 0 };         // 因预算耗尽而放弃注入的次数
std::atomic_uint32_t g_zc_create_fallbacks { 0 }; // 注入 create 失败、按原 desc 重试成功的次数
std::atomic_bool g_zc_budget_exhausted_logged { false };
// ---- 零拷贝可观测性：标记表（2026-11-28；**只影响日志，不改任何注入行为**）----
// 为什么桥这边要自己维护一张小表：后端只知道 D3D11 纹理指针，而日志要回答「真实输入是第几号
// mark，上限（16 张）够不够」。注入成功时把 `ID3D11Texture2D* → 预留序号` 记下来，dispatch 时按
// 输入的指针回查即可。**按指针查、不按序号查**：滚动回滚（zc_rollback_budget）只归还计数、
// 序号在后续纹理上会重复出现，按序号查会把「A 的第 3 号」错配成「B 的第 3 号」。
// 为什么**无锁**：写入在纹理创建钩子的注入成功分支，读取在 dispatch 成功分支；用 acquire/
// release 保证「读到指针即能读到配套 index」即可。**绝不可取 g_mutex**：后端会在持有 g_mutex
// 时 CreateTexture2D 重入本钩子，同线程取非递归 timed_mutex 就是死锁。
// 容量 32 远大于张数上限（8）：表满也只丢观测记录，不影响注入与预算（那些是独立原子计数）。
constexpr std::uint32_t k_zc_mark_table_capacity = 32;
struct ZcMarkEntry
{
    std::atomic<ID3D11Texture2D *> texture { nullptr };
    std::atomic<std::uint32_t> index { 0 };
};
std::array<ZcMarkEntry, k_zc_mark_table_capacity> g_zc_marks {};
std::atomic_uint32_t g_zc_marks_registered { 0 }; // 已发布槽数（写入方 release 递增；读方 clamp）
std::atomic_bool g_zc_first_hit_logged { false };  // zc_first_hit 每进程一次
std::uint32_t zc_mark_index_of(const ID3D11Texture2D *texture); // 定义见预算辅助函数一处
void zc_register_mark(ID3D11Texture2D *texture, std::uint32_t index);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
// ---- 输出零拷贝标记跟踪表（2026-11-28，Stage 2；**只喂诊断日志，不设注入上限**）----
// 为什么纯记录、不做预算/拒绝：输出纹理只有 2 张双缓冲（场景切换会换一对），8 槽足够覆盖
// 观测窗口；注入与否只由 zc_output_candidate() 决定 —— 这里加限制反而会改变 Stage 2 的行为。
// 为什么只在诊断构建：验收口径要求发布 DLL 里检索不到 `zc_out_mark`（诊断串不占发布体积）。
constexpr std::uint32_t k_zc_out_mark_slots = 8;
std::array<std::atomic<std::uintptr_t>, k_zc_out_mark_slots> g_zc_out_marks {};
std::atomic_uint32_t g_zc_out_mark_count { 0 }; // 累计标记次数；槽号 = (count-1) % 8（不是张数上限）
#endif
// ---- 输入颜色零拷贝的厂商门禁（2026-11-28：未实测厂商一律 fail-closed；且门禁判定必须与后端开关同源）----
// ① 允许厂商列表与证据：
//   · NVIDIA（0x10DE）：2026-11-28 RTX 4070 SUPER 完成 E1 探针（23/TYPELESS + 0x802 → D3D12
//     opened flags=0x21，typed SRV diff_bytes=0）与 E2 实机。
//   · AMD（0x1002）：2026-12-04 RX 9070 XT（0x1002/0x7550）完成 E1 探针（输入 1080p fmt23 bind=0x28
//     misc=0x802 → d12_flags=0x21 diff_bytes=0；输出 4K fmt23 bind=0xA8 misc=0x802 → allow_uav=1
//     d12_flags=0x25 diff_bytes=0）与 E2 实机（19,456 帧、zc_in=1 / zc_out=1、0 ERROR、画面正常）。
//   · Intel 及未知厂商（0）：尚无 E1/E2 证据，失败形态为黑屏/花屏而非报错 ⇒ 一律 fail-closed。
// ② 为什么门禁放在注入条件里，而不是塞进 need_create_texture_hook()：
//   install_device_hooks（:16563 / :16607）在 route_from_d3d11_device（:16566 / :16610）之前
//   执行 ⇒ 安装钩子时 vendor 必然未知，谓词若掺厂商条件会永远为假、钩子永不安装；
//   而且该谓词由 trace_texture_creates / native_ldr_final_target_unorm 共用，掺进去会连带
//   废掉两个诊断键。Gate 必须晚于 vendor 落值（record_adapter_info），故放在纹理创建时判定。
// ③ 为什么这里重复写 0x10DE / 0x1002：GpuBackendPick.h 已有同一类厂商常量（那里决定 auto 是否选 NGX）。
//   抽公共常量要动那个头文件并让本文件 include 它 —— 超出本次改动范围，故刻意重复并在此注明。
constexpr std::uint32_t k_zc_vendor_nvidia = 0x10DEu;
constexpr std::uint32_t k_zc_vendor_amd = 0x1002u;
std::atomic_uint32_t g_adapter_vendor { 0 };        // 首个成功路由的适配器厂商；0=未知(fail-closed)
std::atomic_bool g_zc_vendor_gate_logged { false }; // 门禁行每进程一次
// 门禁的粘滞结论：三态而不是 bool —— k_zc_gate_undecided=未判定、k_zc_gate_allow=放行、
// k_zc_gate_deny=不注入。取值用命名常量：状态位散落在门禁块与日志行里，字面量 `1`/`2` 读代码时
// 要回头数语义，改一处漏一处就是「判据与动作不同源」。
// 为什么「未判定」必须独立成状态：门禁在**首个**键=1 的纹理创建时才判，并发输家线程此刻可能
// 还没看到结论。输家必须 fail-closed（按不注入处理），但「还没判完」不等于 deny —— 若不区分，
// deny 定案之后每张纹理都会被当成输家，把下面这个一次性标记刷成噪声、也掩盖真实边界。
constexpr int k_zc_gate_undecided = 0;
constexpr int k_zc_gate_allow = 1;
constexpr int k_zc_gate_deny = 2;
std::atomic<int> g_zc_gate_state { k_zc_gate_undecided };
// 只记「是否出现过输家」：并发窗口内的其它输家不再单独记录 —— 那个累计值没有任何出口（日志里
// `count=1` 是字面量），再维护一个计数器只是每张纹理多一次原子 RMW，清零成本大于收益。
// 口径 = 门禁判定窗口内到达、因「本次读到未判定」而没注入的纹理。它与候选/预算判定**互斥**：
// 未定案时根本不进那段，所以远小于候选门槛的小纹理也会被计入 ⇒ 它**不是**「被跳过的候选数」，
// 看到这个标记并不代表漏掉了 1 张颜色输入。
std::atomic_bool g_zc_gate_loser_seen { false };
// ④ 门禁结论必须是**粘滞位**（g_zc_gate_state），注入判据与「关后端」只能同源：
//   若每次注入时都重新调一次判定（旧实现是再算一遍 g_adapter_vendor == 0x10DE），两处独立
//   求值会分歧 —— 门禁按「不支持」关了后端，而后续 vendor 又被另一个 device 的 route 覆盖成
//   0x10DE 时，注入会重新打开 ⇒ 出现 zc_mark>0 但 zc_in=0 / zc_reason=off，违反「不支持厂商
//   等同键=0（不注入）」；反过来则是 NVIDIA 上注入被挡、后端每帧空转。故结论只算一次、只写一次。
// ⑤ 已知边界（以下都是 fail-closed＝最坏退回键=0，可接受）：
//   · 先建 iGPU 设备的混合显卡机器上，门禁会按 iGPU 的 vendor 把 dGPU 上的零拷贝静默关掉；
//     这与 Ffx12Backend=auto「只按首个 device 落位一次」的既有语义一致。
//   · 纹理钩子若经 ensure_context_device_texture_hook 迟到安装、路由从未跑过，vendor 恒 0
//     ⇒ 键=1 也等同键=0。
//   · route 的 IDXGIDevice / GetAdapter / GetDesc 任一失败 ⇒ 不落 vendor ⇒ 同样 fail-closed。
// ⑥ 要放行其它厂商（如 Intel）时，判据只有下面 inject 计算里的 vendor_allowed 这一处，改它并同步 need= 日志即可；
//   但必须先在该厂商上完成 E1 探针（注入 0x802 的纹理能否被 D3D12 打开、typed SRV/UAV 是否逐字节一致）
//   与 E2 实机 —— 该路径的失败形态是黑屏/花屏而不是报错，不能靠代码推断。完整步骤（含必须遵守的
//   四处边界、放行后仍可能被后端/异步条件挡掉）见 docs/OPEN-ISSUES.md §13「厂商门禁的扩展步骤」。

HRESULT WINAPI hooked_create_device_and_swapchain(
    IDXGIAdapter *adapter,
    D3D_DRIVER_TYPE driver_type,
    HMODULE software,
    UINT flags,
    const D3D_FEATURE_LEVEL *feature_levels,
    UINT feature_levels_count,
    UINT sdk_version,
    const DXGI_SWAP_CHAIN_DESC *swapchain_desc,
    IDXGISwapChain **swapchain,
    ID3D11Device **device,
    D3D_FEATURE_LEVEL *feature_level,
    ID3D11DeviceContext **context);

HRESULT WINAPI hooked_create_device(
    IDXGIAdapter *adapter,
    D3D_DRIVER_TYPE driver_type,
    HMODULE software,
    UINT flags,
    const D3D_FEATURE_LEVEL *feature_levels,
    UINT feature_levels_count,
    UINT sdk_version,
    ID3D11Device **device,
    D3D_FEATURE_LEVEL *feature_level,
    ID3D11DeviceContext **context);

HMODULE WINAPI hooked_load_library_a(LPCSTR file_name);
HMODULE WINAPI hooked_load_library_w(LPCWSTR file_name);
HMODULE WINAPI hooked_load_library_ex_a(LPCSTR file_name, HANDLE file, DWORD flags);
HMODULE WINAPI hooked_load_library_ex_w(LPCWSTR file_name, HANDLE file, DWORD flags);
FARPROC WINAPI hooked_get_proc_address(HMODULE module, LPCSTR proc_name);
LONG WINAPI hooked_display_config_get_device_info(DISPLAYCONFIG_DEVICE_INFO_HEADER *request);
LONG WINAPI hooked_display_config_set_device_info(DISPLAYCONFIG_DEVICE_INFO_HEADER *request);
HRESULT STDMETHODCALLTYPE hooked_output_get_desc1(IDXGIOutput6 *output, DXGI_OUTPUT_DESC1 *desc);
HRESULT STDMETHODCALLTYPE hooked_factory_create_swap_chain(IDXGIFactory *factory, IUnknown *device, DXGI_SWAP_CHAIN_DESC *desc, IDXGISwapChain **swapchain);
HRESULT STDMETHODCALLTYPE hooked_factory2_create_swap_chain_for_hwnd(IDXGIFactory2 *factory, IUnknown *device, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1 *desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreen_desc, IDXGIOutput *restrict_to_output, IDXGISwapChain1 **swapchain);
void apply_hdr_swapchain_force(IDXGISwapChain *swapchain);
HRESULT STDMETHODCALLTYPE hooked_create_buffer(ID3D11Device *device, const D3D11_BUFFER_DESC *desc, const D3D11_SUBRESOURCE_DATA *initial_data, ID3D11Buffer **buffer);
HRESULT STDMETHODCALLTYPE hooked_create_texture_2d(ID3D11Device *device, const D3D11_TEXTURE2D_DESC *desc, const D3D11_SUBRESOURCE_DATA *initial_data, ID3D11Texture2D **texture);
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
HRESULT STDMETHODCALLTYPE hooked_create_srv(ID3D11Device *device, ID3D11Resource *resource, const D3D11_SHADER_RESOURCE_VIEW_DESC *desc, ID3D11ShaderResourceView **srv);
HRESULT STDMETHODCALLTYPE hooked_create_uav(ID3D11Device *device, ID3D11Resource *resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC *desc, ID3D11UnorderedAccessView **uav);
HRESULT STDMETHODCALLTYPE hooked_create_rtv(ID3D11Device *device, ID3D11Resource *resource, const D3D11_RENDER_TARGET_VIEW_DESC *desc, ID3D11RenderTargetView **rtv);
#endif
HRESULT STDMETHODCALLTYPE hooked_create_vertex_shader(ID3D11Device *device, const void *shader_bytecode, SIZE_T bytecode_length, ID3D11ClassLinkage *class_linkage, ID3D11VertexShader **vertex_shader);
HRESULT STDMETHODCALLTYPE hooked_create_pixel_shader(ID3D11Device *device, const void *shader_bytecode, SIZE_T bytecode_length, ID3D11ClassLinkage *class_linkage, ID3D11PixelShader **pixel_shader);
HRESULT STDMETHODCALLTYPE hooked_create_compute_shader(ID3D11Device *device, const void *shader_bytecode, SIZE_T bytecode_length, ID3D11ClassLinkage *class_linkage, ID3D11ComputeShader **compute_shader);
void install_device_hooks(ID3D11Device *device);
void log_line(const std::string &line);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
void set_osd_text(const std::wstring &text);
void start_osd();
void update_osd_from_dispatch(std::uint32_t phase, UINT group_x, UINT group_y, UINT group_z);
#endif
bool dlssg_framegen_selected();
bool dlssg_dxgi_workaround_active();
// 交换链钩子决策的唯一来源：外层调用点与 install_swapchain_hooks 内部必须共用这些谓词，
// 否则条件组合（例如只开 HdrCompositeProbe）下外层放行、内层提前 return，钩子静默不装。
bool swapchain_present_hook_needed();
bool swapchain_control_hook_needed();
bool swapchain_color_hook_needed();
bool swapchain_hook_needed();
void update_swapchain_backbuffer_resources(IDXGISwapChain *swapchain);
void record_hdr_composite_candidate(UINT element_count, bool indexed);
void record_hdr_composite_target_bind(const ResourceInfo &target);

// 2026-11-21（跨类尾调缺陷，Refs #19）：回调侧要用它由 this 反查「原 vtable」作查表键。
// 定义在文件后段（紧邻 install_factory_hooks_from_device），故此处只放声明。
void **original_vtable_of_instance(void *instance);
void uninstall_swapchain_detour_hooks();
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
// 2026-12-20（NGX Reflex Phase 1）：首次 Present 激活时由 NgxReflex 运行时回调一次，
// 定义在 optiscaler_ini_candidates 附近；OFF 构型无消费者，故整块 #if 守卫。
ngx_reflex::ConflictProbe optiscaler_reflex_conflict_probe();
#endif

// 2026-12-20（Stage B，NGX DLSS-G Phase 1）：代理建链重入守卫。
// Streamline 升级工厂/交换链期间若重入 hooked_factory2_create_swap_chain_for_hwnd，
// 必须直接透传原函数，不得再进代理逻辑或对 Streamline 真实交换链装钩子。
thread_local bool g_in_d3d12_proxy_create_swapchain = false;

struct ScopedD3D12ProxyCreateGuard
{
    bool previous = false;
    ScopedD3D12ProxyCreateGuard()
        : previous(g_in_d3d12_proxy_create_swapchain)
    {
        g_in_d3d12_proxy_create_swapchain = true;
    }
    ~ScopedD3D12ProxyCreateGuard()
    {
        g_in_d3d12_proxy_create_swapchain = previous;
    }
    ScopedD3D12ProxyCreateGuard(const ScopedD3D12ProxyCreateGuard &) = delete;
    ScopedD3D12ProxyCreateGuard &operator=(const ScopedD3D12ProxyCreateGuard &) = delete;
};

#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
bool dlssg_pool_export_adapter(void *user, void *snapshot_out);
bool dlssg_completed_fence_adapter(void *user, std::uint64_t &out);
void dlssg_on_activated_adapter();
void dlssg_log_adapter(int level, const char *msg);
ngx_dlssg::PrecheckInput ngx_dlssg_conflict_probe();
#endif

void volumetric_cloud_unlock_log_sink(const char *line)
{
    if (line != nullptr)
        LOG_INFO(blog::cat::hook, std::string(line));
}

void sampler_mip_bias_log_sink(const char *line)
{
    if (line != nullptr)
        LOG_INFO(blog::cat::core, std::string(line));
}

std::wstring current_process_name()
{
    wchar_t buffer[MAX_PATH] {};
    GetModuleFileNameW(nullptr, buffer, MAX_PATH);
    return std::filesystem::path(buffer).filename().wstring();
}

std::string narrow(const std::wstring &value)
{
    if (value.empty())
        return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    std::string result(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), result.data(), size, nullptr, nullptr);
    return result;
}

std::string format_string(DXGI_FORMAT format)
{
    std::ostringstream out;
    out << static_cast<std::uint32_t>(format);
    return out.str();
}

std::string hex64(std::uint64_t value)
{
    std::ostringstream out;
    out << "0x" << std::uppercase << std::hex << value;
    return out.str();
}

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
// ---- Stage 2 观测（2026-11-28）：FFX 的「输出目标」到底是谁 ----
// 要回答的问题：后端 dispatch 的同步输出分支做 `context->CopyResource(input.output_target, 后端自建
// 共享纹理)`（Ffx12Backend.cpp 的同步路径），等于每帧一次全分辨率拷贝。若 output_target 是**游戏
// 用 CreateTexture2D 自建**的离屏 RT ⇒ Stage 2（让后端直接写它、省掉这次拷贝）有机会成立；若它是
// swapchain backbuffer（GetBuffer 来的），创建期无法注 BIND_UNORDERED_ACCESS / MISC_SHARED_NTHANDLE
// ⇒ Stage 2 不可达，只需把结论记下来。
// 下面四条**只喂日志**，不参与任何判定；全部只在诊断构建里存在（发布构建连这些静态变量都不生成）。
// 登记范围：只登记「BindFlags 含 RENDER_TARGET 且 ≥1280×720」的纹理。全量登记会让 64 槽环被大量
// 小纹理挤爆，输出 RT 一旦被淘汰就会把 created 误报成 0（§一.6：旁证当结论）⇒ created=0 的准确
// 口径是「不在本进程最近 64 张**大尺寸 RT** 里」，多半是 swapchain 或外部（转译层/驱动）来源。
struct ZcOutRegEntry
{
    std::atomic<std::uintptr_t> ptr { 0 }; // 发布位：先写下面各字段，再 release 写它（同 zc_register_mark）
    std::atomic_uint32_t fmt { 0 };
    std::atomic_uint32_t width { 0 };
    std::atomic_uint32_t height { 0 };
    std::atomic_uint32_t bind { 0 };
    std::atomic_uint32_t misc { 0 };
    std::atomic_uint32_t usage { 0 };
    std::atomic_uint32_t cpu { 0 };
};
constexpr std::uint32_t k_zc_out_reg_slots = 64;       // 环形表容量（按累计写入序号取模，允许覆盖）
constexpr std::uint32_t k_zc_out_cand_limit = 8;       // 候选探针最多 8 条（同时是去重槽数）
constexpr std::uint32_t k_zc_out_win_slots = 8;        // 窗口去重表容量（实测输出 2 张就够，留余量）
constexpr std::uint32_t k_zc_out_win_dispatch = 1024;  // 窗口统计周期（以 dispatch 次数计）
std::array<ZcOutRegEntry, k_zc_out_reg_slots> g_zc_out_reg {};
std::atomic_uint32_t g_zc_out_reg_written { 0 };   // 累计登记条数；环形下标 = 值 % 槽数
std::atomic_bool g_zc_out_desc_logged { false };   // zc_out_desc 每进程只打一条
std::array<std::atomic<std::uintptr_t>, k_zc_out_cand_limit> g_zc_out_cand_ptrs {};
std::atomic_uint32_t g_zc_out_cand_used { 0 };     // 候选探针已认领槽数（= 已打条数）
std::array<std::atomic<std::uintptr_t>, k_zc_out_win_slots> g_zc_out_win_ptrs {};
std::atomic_uint32_t g_zc_out_win_used { 0 };      // 本窗口去重表已认领槽数
std::atomic_bool g_zc_out_win_overflow { false };  // 去重表被塞满过（窗口 distinct 只算下限）
std::atomic_uint32_t g_zc_out_win_count { 0 };     // 累计 dispatch 次数（% 周期 == 0 时开新窗口）

// 登记一条刚创建成功的大尺寸 RT（环形覆盖、无锁、不取任何互斥量）。
// ⚠️ 环形覆盖会在读者读一半时改写同一槽 ⇒ 极端并发下可能读到「指针在、字段是新一轮的」；
//   这只影响诊断行的字段值，不影响结论（created 判据只看指针）。§一.6：这是已知的观测界限。
void zc_out_register(ID3D11Texture2D *texture, const D3D11_TEXTURE2D_DESC &desc)
{
    if (texture == nullptr)
        return;
    const std::uint32_t seq = g_zc_out_reg_written.fetch_add(1, std::memory_order_relaxed);
    ZcOutRegEntry &slot = g_zc_out_reg[seq % k_zc_out_reg_slots];
    const std::uintptr_t ptr = reinterpret_cast<std::uintptr_t>(texture);
    // 先把指针清零再写字段、最后 release 发布指针：让读者要么看不到条目、要么看到自洽的条目。
    slot.ptr.store(0, std::memory_order_release);
    slot.fmt.store(static_cast<std::uint32_t>(desc.Format), std::memory_order_relaxed);
    slot.width.store(desc.Width, std::memory_order_relaxed);
    slot.height.store(desc.Height, std::memory_order_relaxed);
    slot.bind.store(desc.BindFlags, std::memory_order_relaxed);
    slot.misc.store(desc.MiscFlags, std::memory_order_relaxed);
    slot.usage.store(static_cast<std::uint32_t>(desc.Usage), std::memory_order_relaxed);
    slot.cpu.store(desc.CPUAccessFlags, std::memory_order_relaxed);
    slot.ptr.store(ptr, std::memory_order_release);
}

// 在登记表里按指针回查（从最新写到最旧扫：最近登记的才是当前输出目标）。只在一处调用 ——
// zc_out_desc 那一行，每进程一次 ⇒ 最多 64 次读取，代价可忽略。
// 出参是普通的快照结构（不是原子），只是为了让调用点少写几行。
struct ZcOutRegSnapshot
{
    std::uint32_t fmt = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t bind = 0;
    std::uint32_t misc = 0;
    std::uint32_t usage = 0;
    std::uint32_t cpu = 0;
};
bool zc_out_lookup(std::uintptr_t ptr, ZcOutRegSnapshot &out)
{
    if (ptr == 0)
        return false;
    const std::uint32_t written = g_zc_out_reg_written.load(std::memory_order_acquire);
    const std::uint32_t scan = written < k_zc_out_reg_slots ? written : k_zc_out_reg_slots;
    for (std::uint32_t back = 0; back < scan; ++back)
    {
        const ZcOutRegEntry &slot = g_zc_out_reg[(written - 1 - back) % k_zc_out_reg_slots];
        if (slot.ptr.load(std::memory_order_acquire) != ptr)
            continue;
        out.fmt = slot.fmt.load(std::memory_order_relaxed);
        out.width = slot.width.load(std::memory_order_relaxed);
        out.height = slot.height.load(std::memory_order_relaxed);
        out.bind = slot.bind.load(std::memory_order_relaxed);
        out.misc = slot.misc.load(std::memory_order_relaxed);
        out.usage = slot.usage.load(std::memory_order_relaxed);
        out.cpu = slot.cpu.load(std::memory_order_relaxed);
        return true;
    }
    return false;
}

// 创建期候选探针：desc 撞上 display 尺寸且含 RENDER_TARGET 就立刻打一条（每进程最多 8 条、按指针去重）。
// 它能回答「游戏到底会不会自建 display 尺寸的 RT、有几张」—— 这是 Stage 2 可达性的直接证据。
// §五.6：条数闸门 = k_zc_out_cand_limit（不是按帧限频，因为纹理创建是低频事件）。
void zc_out_note_candidate(ID3D11Texture2D *texture, const D3D11_TEXTURE2D_DESC &desc)
{
    if (texture == nullptr)
        return;
    const std::uintptr_t ptr = reinterpret_cast<std::uintptr_t>(texture);
    const std::uint32_t used = g_zc_out_cand_used.load(std::memory_order_acquire);
    const std::uint32_t scan = used < k_zc_out_cand_limit ? used : k_zc_out_cand_limit;
    for (std::uint32_t i = 0; i < scan; ++i)
        if (g_zc_out_cand_ptrs[i].load(std::memory_order_acquire) == ptr)
            return; // 同址已打过；指针复用会让新纹理少打一条，属可接受的观测损失
    const std::uint32_t slot = g_zc_out_cand_used.fetch_add(1, std::memory_order_acq_rel);
    if (slot >= k_zc_out_cand_limit)
        return;
    g_zc_out_cand_ptrs[slot].store(ptr, std::memory_order_release);
    LOG_INFO(blog::cat::core, std::string("zc_out_cand ptr=") + hex64(ptr) +
        " fmt=" + format_string(desc.Format) +
        " size=" + std::to_string(desc.Width) + "x" + std::to_string(desc.Height) +
        " bind=" + hex64(desc.BindFlags) +
        " misc=" + hex64(desc.MiscFlags));
}

// 每次 dispatch 记一次输出指针；每满 k_zc_out_win_dispatch 次打一条并开新窗口。
// 用途：判断输出目标是否 2 张双缓冲交替 —— 同一窗口里出现 2 个不同指针 ⇒ 是。
void zc_out_note_window(ID3D11Texture2D *output)
{
    const std::uintptr_t ptr = reinterpret_cast<std::uintptr_t>(output);
    if (ptr != 0)
    {
        const std::uint32_t used = g_zc_out_win_used.load(std::memory_order_acquire);
        const std::uint32_t scan = used < k_zc_out_win_slots ? used : k_zc_out_win_slots;
        bool known = false;
        for (std::uint32_t i = 0; i < scan; ++i)
            if (g_zc_out_win_ptrs[i].load(std::memory_order_acquire) == ptr)
            {
                known = true;
                break;
            }
        if (!known)
        {
            const std::uint32_t slot = g_zc_out_win_used.fetch_add(1, std::memory_order_acq_rel);
            if (slot < k_zc_out_win_slots)
                g_zc_out_win_ptrs[slot].store(ptr, std::memory_order_release);
            else
                g_zc_out_win_overflow.store(true, std::memory_order_relaxed);
        }
    }
    const std::uint32_t count = g_zc_out_win_count.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (count % k_zc_out_win_dispatch != 0)
        return;
    // ⚠️ 必须先取快照再清表：本次 dispatch 的指针已在上面入表，开窗动作不能把它自己抹掉（§五.6）。
    const std::uint32_t used = g_zc_out_win_used.load(std::memory_order_acquire);
    const std::uint32_t distinct = used < k_zc_out_win_slots ? used : k_zc_out_win_slots;
    std::string line = std::string("zc_out_ptr_set window=") + std::to_string(k_zc_out_win_dispatch) +
        " distinct=" + std::to_string(distinct) +
        " total_dispatch=" + std::to_string(count); // 累计值，与 window= 区分（§五.6）
    static const char *const slot_names[4] = { " a=", " b=", " c=", " d=" };
    for (std::uint32_t i = 0; i < 4; ++i)
    {
        const std::uintptr_t one = i < distinct ? g_zc_out_win_ptrs[i].load(std::memory_order_acquire) : 0;
        line += std::string(slot_names[i]) + hex64(one);
    }
    if (distinct > 4)
        line += " more=" + std::to_string(distinct - 4);
    // 去重表被塞满过 ⇒ distinct 只是**下限**（实机输出目标不可能有 9 张，出现即说明判据要重看）。
    if (g_zc_out_win_overflow.load(std::memory_order_relaxed))
        line += " overflow=1";
    LOG_INFO(blog::cat::upscale, line);
    for (std::uint32_t i = 0; i < k_zc_out_win_slots; ++i)
        g_zc_out_win_ptrs[i].store(0, std::memory_order_relaxed);
    g_zc_out_win_used.store(0, std::memory_order_relaxed);
    g_zc_out_win_overflow.store(false, std::memory_order_relaxed);
}
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（zc_out_desc / zc_out_cand / zc_out_ptr_set —— 只喂日志）

// 只读诊断：在尝试安装任何 IL2CPP 相机 hook 前，记录目标函数的实际机器码。
// 这避免把历史版本的 RVA/序言假设直接带入运行中的渲染线程。
static void append_code_bytes(std::string &out, std::uint64_t address, std::size_t count)
{
    out += " bytes=";
    const auto *p = reinterpret_cast<const std::uint8_t *>(address);
    MEMORY_BASIC_INFORMATION mbi {};
    if (address == 0 || !VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        mbi.Protect == PAGE_NOACCESS || (mbi.Protect & PAGE_GUARD) != 0)
    {
        out += "unreadable";
        return;
    }
    static constexpr char k_hex[] = "0123456789ABCDEF";
    for (std::size_t i = 0; i < count; ++i)
    {
        const std::uint8_t value = p[i];
        out += k_hex[value >> 4];
        out += k_hex[value & 0x0F];
    }
}

// 诊断：staging 读回纹理，取 5 个采样点（四角+中心）或 9 点 3×3 网格（dense），
// 按格式解码追加到日志字符串。report_mvmax 时额外输出 R/G 通道 max|sgn|（motion 幅度诊断）。
// 仅诊断用（Ffx12Probe=1 时调用）；不做任何绑定/状态修改。
static void append_tex_samples(std::string &out, const char *tag,
                               ID3D11Texture2D *tex, ID3D11DeviceContext *ctx,
                               bool dense = false, bool report_mvmax = false)
{
    if (!tex || !ctx)
        return;
    // On12 shared-queue renderer（游戏 D3D11 设备是 D3D11On12）：下面的 staging
    // 读回（CreateTexture2D → CopySubresourceRegion → Flush → Map(READ)）是在游戏
    // draw 内发起的 CPU 同步等待，落在共享队列上可能永远不返回 → 游戏在进入渲染
    // 场景前整体无响应（日志精确断在 ffx12_pipeline 之后、
    // ffx12_backend_samples 之前）。采样仅为诊断，On12 路径一律跳过；
    // native-D3D11 CPU-bridge 路径（dx11on12=0）保持原行为。
    {
        bool dx11on12 = false, gpu_only = false;
        ffx12::interop_capabilities(dx11on12, gpu_only);
        if (dx11on12)
            return;
    }
    D3D11_TEXTURE2D_DESC td {};
    tex->GetDesc(&td);
    ID3D11Device *dev = nullptr;
    ctx->GetDevice(&dev);
    if (!dev)
        return;
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.BindFlags = 0;
    sd.MiscFlags = 0;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    ID3D11Texture2D *staging = nullptr;
    const HRESULT hr = dev->CreateTexture2D(&sd, nullptr, &staging);
    dev->Release();
    if (FAILED(hr) || !staging)
        return;
    ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, tex, 0, nullptr);
    ctx->Flush();
    D3D11_MAPPED_SUBRESOURCE mapped {};
    if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData)
    {
        staging->Release();
        return;
    }
    const std::size_t bpp = (td.Format == DXGI_FORMAT_R32G8X24_TYPELESS) ? 8u : 4u;
    const std::uint32_t mx = td.Width > 0 ? td.Width - 1 : 0u;
    const std::uint32_t my = td.Height > 0 ? td.Height - 1 : 0u;
    std::uint32_t pts[9][2] = {};
    int npts = 0;
    if (dense)
    {
        const std::uint32_t xs[3] = {0u, td.Width / 2, mx};
        const std::uint32_t ys[3] = {0u, td.Height / 2, my};
        for (int yy = 0; yy < 3; ++yy)
            for (int xx = 0; xx < 3; ++xx)
            {
                pts[npts][0] = xs[xx];
                pts[npts][1] = ys[yy];
                ++npts;
            }
    }
    else
    {
        pts[0][0] = 0u;            pts[0][1] = 0u;
        pts[1][0] = mx;            pts[1][1] = 0u;
        pts[2][0] = td.Width / 2;  pts[2][1] = td.Height / 2;
        pts[3][0] = 0u;            pts[3][1] = my;
        pts[4][0] = mx;            pts[4][1] = my;
        npts = 5;
    }
    out += ' ';
    out += tag;
    out += '=';
    float mvmax = 0.0f;
    for (int i = 0; i < npts; ++i)
    {
        const std::uint32_t x = pts[i][0];
        const std::uint32_t y = pts[i][1];
        const std::uint8_t *pixel =
            static_cast<const std::uint8_t *>(mapped.pData) +
            static_cast<std::size_t>(y) * mapped.RowPitch + static_cast<std::size_t>(x) * bpp;
        std::uint32_t raw = 0;
        std::memcpy(&raw, pixel, 4);
        out += "(" + std::to_string(x) + "," + std::to_string(y) + ")=";
        if (td.Format == DXGI_FORMAT_R10G10B10A2_TYPELESS ||
            td.Format == DXGI_FORMAT_R10G10B10A2_UNORM)
        {
            const float r = static_cast<float>(raw & 0x3FFu) / 1023.0f;
            const float g = static_cast<float>((raw >> 10) & 0x3FFu) / 1023.0f;
            const float b = static_cast<float>((raw >> 20) & 0x3FFu) / 1023.0f;
            const float sr = r * 2.0f - 1.0f;
            const float sg = g * 2.0f - 1.0f;
            if (report_mvmax)
            {
                const float a = sr * sr + sg * sg;
                if (a > mvmax)
                    mvmax = a;
            }
            out += hex64(raw) + " r=" + std::to_string(r) + " g=" + std::to_string(g) +
                " b=" + std::to_string(b) + " sgn=" + std::to_string(sr) + "," +
                std::to_string(sg) + "," + std::to_string(b * 2.0f - 1.0f);
        }
        else if (td.Format == DXGI_FORMAT_R32G8X24_TYPELESS || td.Format == DXGI_FORMAT_R32_FLOAT)
        {
            float d = 0.0f;
            std::memcpy(&d, pixel, 4);
            out += "d=" + std::to_string(d);
        }
        else
        {
            out += hex64(raw) + " fmt=" + std::to_string(static_cast<std::uint32_t>(td.Format));
        }
    }
    if (report_mvmax)
        out += " mvmax=" + std::to_string(std::sqrt(mvmax));
    ctx->Unmap(staging, 0);
    staging->Release();
}

// 诊断：把地址处内存按 float4 追加到日志（带 VirtualQuery 保护检查）。
static void append_mem_dump(std::string &out, const char *tag, std::uint64_t addr, int f4_count)
{
    out += ' ';
    out += tag;
    out += '=';
    if (addr == 0)
    {
        out += "null";
        return;
    }
    const std::uint8_t *base = reinterpret_cast<const std::uint8_t *>(addr);
    MEMORY_BASIC_INFORMATION mbi {};
    if (!VirtualQuery(base, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || mbi.Protect == PAGE_NOACCESS ||
        (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                        PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY)) == 0)
    {
        out += "unreadable";
        return;
    }
    const std::uintptr_t region_end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    const std::size_t avail = std::min<std::size_t>(region_end - static_cast<std::uintptr_t>(addr),
                                                    static_cast<std::size_t>(f4_count) * 16u);
    const int n = static_cast<int>(avail / 16u);
    for (int i = 0; i < n; ++i)
    {
        if (i > 0)
            out += ";";
        const float *f = reinterpret_cast<const float *>(base + i * 16);
        out += "f4[" + std::to_string(i) + "]=" + std::to_string(f[0]) + "," + std::to_string(f[1]) + "," +
               std::to_string(f[2]) + "," + std::to_string(f[3]);
    }
}

// 诊断：把地址处内存按 u64 指针追加（找 il2cpp 对象引用/非零指针字段）。
static void append_mem_u64(std::string &out, const char *tag, std::uint64_t addr, int qword_count)
{
    out += ' ';
    out += tag;
    out += '=';
    if (addr == 0)
    {
        out += "null";
        return;
    }
    const std::uint8_t *base = reinterpret_cast<const std::uint8_t *>(addr);
    MEMORY_BASIC_INFORMATION mbi {};
    if (!VirtualQuery(base, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || mbi.Protect == PAGE_NOACCESS ||
        (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                        PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY)) == 0)
    {
        out += "unreadable";
        return;
    }
    const std::uintptr_t region_end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    const std::size_t avail = std::min<std::size_t>(region_end - static_cast<std::uintptr_t>(addr),
                                                    static_cast<std::size_t>(qword_count) * 8u);
    const int n = static_cast<int>(avail / 8u);
    for (int i = 0; i < n; ++i)
    {
        std::uint64_t v = 0;
        std::memcpy(&v, base + i * 8, 8);
        if (v == 0)
            continue;
        if (out.size() > 0 && out.back() != '=' && out.back() != ' ')
            out += ",";
        out += std::to_string(i) + "=" + hex64(v);
    }
}

// sdk234 输出防覆盖：sdk234 dispatch 写过的输出指针（try_fsr2_translation_draw 内共享，
// 同输出后续 draw 跳过，防止转译层/原生覆盖 sdk234 的结果）。
static std::uint64_t g_sdk234_output_ptr = 0;
// sdk234 上次写输出的时间（cover-skip 过期保护：超过 300ms 未写则不再跳过同输出 draw，
// 防"切视图后 sdk234 停派发 → 同输出 draw 被永久跳过 → 视图冻结"——2026-08-25 日志实证
// cover_skip count 飙到 6144 且输出不再更新）。
static std::atomic_uint64_t g_sdk234_output_tick { 0 };

// P1 单实例接管（见 g_config.ffx12_single_instance）：
// ① "跳过预处理 pass"的**互锁**：置 1 ⇒ `fsr2_family_skip` 必须关闭。该跳过的前提是
//    "每次累积 pass 都被桥成功替换"；P1 只替换**一个**实例的累积 pass，放行给原生的
//    那一路仍需要自己的预处理 pass（其输出被族内的原生累积 pass 消费）。
//    ⚠️ 判据 = "**当前**确有多个活跃实例"（活性窗口 k_p1_live_ms 内被匹配到 ≥2 个实例）。
//    这里**刻意不用**粘性条件 `sdk234_inst_count > 1`（"本进程出现过第二个实例"）：
//    状态槽只增不减、场景/视图切换也不回收 ⇒ 一次为真、终生为真 ⇒ 单视图场景下这条互锁
//    永久关闭、且 `release_untagged_accumulate` 永久放行累积 draw ⇒ 本桥超分被大面积让给
//    游戏原生（实机回归 2026-09-28：普通场景超分大幅降低 + 静止抖动/锯齿 ✓ 已定案）。
//    为什么"当前活跃"不会让缺陷①复发（老实例掉出 3 秒窗 ⇒ 互锁松开 ⇒ 它永远回不来）：
//    交棒时对老实例做了**逐实例**处置（清残留 + notify_takeover_leave 解除跳过许可 +
//    native_until_tick 纯原生窗口）⇒ 它的原生路径是**被显式交还**的，不再依赖这个全局标记
//    兜底；标记回落不会夺走它已经拿回的原生路径。单实例场景（从未出现第二个实例）恒为 0
//    ⇒ 行为与引入 P1 之前**逐字相同** ✓
// ② 被放行给游戏原生上采样的累积 draw 次数（可观测性：证明 P1 真的在生效）。
static std::atomic_uint32_t g_sdk234_multi_instance { 0 };
static std::atomic_uint64_t g_sdk234_passthrough_count { 0 };
// 交棒后给"刚离开接管"的实例留一段**纯原生窗口**（毫秒）：窗口内绝不拦截它的累积
// draw，由游戏原生 FSR2 产出这一路画面。理由：它的 FSR2 历史在接管期间由桥推进、
// 交棒后又不再派发 ⇒ 已经过期，立刻重新接管会带一次 reset 跳变。取值与"接管空窗"
// 判据（500ms）一致。
constexpr std::uint64_t k_p1_native_release_ms = 500;
// 修复②的"接管者健康窗口"（毫秒）：只有在接管者**最近这么长时间内尝试过派发**（即
// last_dispatch_tick 仍是新鲜的）时才允许"多义 bootstrap 拒绝"。拒绝不刷新该时间戳 ⇒
// 连续拒绝最多持续这么久就会自动放行一次 ⇒ 拒绝**不可能**饿死接管者（实机教训：不加
// 这个上界会造成"超分完全停止"的死锁）。
constexpr std::uint64_t k_p1_bootstrap_health_ms = 500;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
// 【本批新增 · 问题 B】"另一个实例**仍在派发**"的时间窗（毫秒）：`ffx12_input_alias` 的
// 命中若落在这个窗内（或另一实例仍在活性表里）⇒ 算"真·两路并发共用同一组输入"；
// 否则只是**陈旧记录 / 指针复用**（时间序交替的两代实例、切场景重建后的老槽）。
// 取 100ms：一帧以上（远大于两路交替派发的间隔），又远小于账户切换/重建的秒级间隙。
// ⚠️ 它只服务 `ffx12_input_alias` 的"并发/陈旧"分类（**只喂日志**）⇒ 发布构建排除。
constexpr std::uint64_t k_input_alias_recent_ms = 100;
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（ffx12_input_alias 的分类窗口 —— 只喂日志）

#if defined(DX11FSRBRIDGE_FG_DXGI_DIAGNOSTICS)
std::string hex32(std::uint32_t value)
{
    std::ostringstream out;
    out << "0x" << std::uppercase << std::hex << value;
    return out.str();
}
#endif

std::wstring widen_ascii(std::string_view value)
{
    return std::wstring(value.begin(), value.end());
}

std::wstring calibrated_mode_name(int mode)
{
    switch (mode)
    {
    case 1:
        return L"FSR2 开启";
    case 2:
        return L"FSR2 关闭";
    case 3:
        return L"SMAA 开启";
    default:
        return L"未确定";
    }
}

std::string mode_label_ascii(int mode)
{
    switch (mode)
    {
    case 1:
        return "FSR_ON";
    case 2:
        return "FSR_OFF";
    case 3:
        return "SMAA";
    default:
        return "UNKNOWN";
    }
}

#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
std::filesystem::path similarity_path_for_label(const std::string &label);
void write_similarity_report_to_path_locked(const std::filesystem::path &path, const SimilarityStats &stats, const std::string &label);
void write_similarity_diff_locked();
void reset_similarity_locked();
#endif

void add_unique_feature(std::vector<std::string> &target, const std::string &feature)
{
    if (feature.empty())
        return;
    for (const std::string &existing : target)
    {
        if (existing == feature)
            return;
    }
    target.push_back(feature);
}

void add_limited_recent_feature(const std::string &feature)
{
    if (feature.empty())
        return;
    g_recent_mode_features.push_back(feature);
    constexpr std::size_t k_max_recent_features = 256;
    if (g_recent_mode_features.size() > k_max_recent_features)
        g_recent_mode_features.erase(g_recent_mode_features.begin(), g_recent_mode_features.begin() + (g_recent_mode_features.size() - k_max_recent_features));
}

std::vector<std::string> build_mode_features_from_state(UINT group_x, UINT group_y, UINT group_z)
{
    std::vector<std::string> features;
    std::uint64_t shader_hash = 0;
    std::size_t shader_size = 0;
    std::array<ResourceInfo, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> srvs {};
    std::array<ResourceInfo, D3D11_1_UAV_SLOT_COUNT> uavs {};
    std::array<BufferInfo, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT> cbs {};
    {
        std::lock_guard lock(g_state_mutex);
        shader_hash = g_state.current_cs_hash;
        shader_size = g_state.current_cs_size;
        srvs = g_state.cs_srvs;
        uavs = g_state.cs_uavs;
        cbs = g_state.cs_cbs;
    }

    if (shader_hash == 0)
        return features;

    const std::string cs = hex64(shader_hash);
    add_unique_feature(features, "cs:" + cs);
    add_unique_feature(features, "cs_size:" + cs + ":" + std::to_string(shader_size));
    add_unique_feature(features, "groups:" + cs + ":" + std::to_string(group_x) + "x" + std::to_string(group_y) + "x" + std::to_string(group_z));

    for (const BufferInfo &cb : cbs)
    {
        if (cb.resource_key == 0 || cb.byte_width == 0)
            continue;
        add_unique_feature(features, "cb_size:" + cs + ":" + std::to_string(cb.byte_width));
        if (cb.last_update_hash != 0)
            add_unique_feature(features, "cb_hash:" + cs + ":" + std::to_string(cb.byte_width) + ":" + hex64(cb.last_update_hash));
    }

    for (const ResourceInfo &srv : srvs)
    {
        if (srv.width == 0 || srv.height == 0)
            continue;
        add_unique_feature(features, "srv_fmt:" + cs + ":" + std::to_string(static_cast<std::uint32_t>(srv.format)));
    }

    for (const ResourceInfo &uav : uavs)
    {
        if (uav.width == 0 || uav.height == 0)
            continue;
        add_unique_feature(features, "uav_fmt:" + cs + ":" + std::to_string(static_cast<std::uint32_t>(uav.format)));
    }

    return features;
}

void append_features_to_mode_sample_locked(int mode, const std::vector<std::string> &features)
{
    if (mode == 0 || features.empty())
        return;

    std::vector<std::string> &sample = g_mode_samples[mode];
    for (const std::string &feature : features)
        add_unique_feature(sample, feature);
}

void toggle_recording_mode(int mode)
{
    std::wstring status;
    std::size_t sample_size = 0;
    bool started = false;
    bool stopped = false;
    bool switched = false;
    std::string archive_label = mode_label_ascii(mode);
    const std::string label = mode_label_ascii(mode);
    {
        std::lock_guard lock(g_mode_mutex);
        if (g_recording_mode == mode)
        {
            g_recording_mode = 0;
            sample_size = g_mode_samples[mode].size();
            g_mode_status = L"已停止记录 " + calibrated_mode_name(mode) + L" 样本: " + std::to_wstring(sample_size);
            stopped = true;
        }
        else
        {
            if (g_recording_mode != 0)
            {
                archive_label = mode_label_ascii(g_recording_mode);
                stopped = true;
                switched = true;
            }
            g_recording_mode = mode;
            append_features_to_mode_sample_locked(mode, g_recent_mode_features);
            sample_size = g_mode_samples[mode].size();
            started = true;
            g_mode_status = L"正在记录 " + calibrated_mode_name(mode) + L" 样本: " + std::to_wstring(sample_size);
        }
        status = g_mode_status;
    }

#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (started && g_config.reset_similarity_on_recording)
    {
        std::lock_guard lock(g_similarity_mutex);
        if (switched)
        {
            g_similarity_archives[archive_label] = g_similarity;
            write_similarity_report_to_path_locked(similarity_path_for_label(archive_label), g_similarity, archive_label);
            write_similarity_diff_locked();
            LOG_INFO(blog::cat::probe, "similarity_recording_saved label=" + archive_label + " dispatch=" + std::to_string(g_similarity.dispatch_count) +
                " draw=" + std::to_string(g_similarity.draw_count));
        }
        reset_similarity_locked();
        LOG_INFO(blog::cat::probe, "similarity_recording_reset label=" + label);
    }

    if (stopped && !switched)
    {
        std::lock_guard lock(g_similarity_mutex);
        g_similarity_archives[archive_label] = g_similarity;
        write_similarity_report_to_path_locked(similarity_path_for_label(archive_label), g_similarity, archive_label);
        write_similarity_report_to_path_locked(g_similarity_path, g_similarity, archive_label);
        write_similarity_diff_locked();
        LOG_INFO(blog::cat::probe, "similarity_recording_saved label=" + archive_label + " dispatch=" + std::to_string(g_similarity.dispatch_count) +
            " draw=" + std::to_string(g_similarity.draw_count));
    }
#endif

    LOG_INFO(blog::cat::core, std::string(started ? "mode_recording_started " : "mode_recording_stopped ") +
        "mode=" + narrow(calibrated_mode_name(mode)) + " features=" + std::to_string(sample_size));
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    set_osd_text(L"Dx11FsrBridge OSD\n" + status);
#endif
}

void clear_mode_samples()
{
    {
        std::lock_guard lock(g_mode_mutex);
        g_mode_samples.clear();
        g_recent_mode_features.clear();
        g_recording_mode = 0;
        g_mode_status = L"已清空样本";
    }
    {
        std::lock_guard lock(g_dispatch_signature_mutex);
        g_dispatch_signature_counts.clear();
        g_last_interesting_dispatch_tick = 0;
        g_dispatch_phase = 0;
    }
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    {
        std::lock_guard lock(g_similarity_mutex);
        reset_similarity_locked();
        g_similarity_archives.clear();
    }
#endif

#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    std::ofstream(g_frames_path, std::ios::trunc).close();
    {
        std::lock_guard lock(g_ps_trace_mutex);
        if (g_ps_trace_stream.is_open())
            g_ps_trace_stream.close();
        g_ps_trace_stream.open(g_ps_trace_path, std::ios::trunc);
    }
    g_ps_trace_count = 0;
    std::ofstream(g_similarity_path, std::ios::trunc).close();
    std::ofstream(g_module_dir / L"Dx11FsrBridge.similarity.diff.txt", std::ios::trunc).close();
    std::ofstream(similarity_path_for_label("FSR_ON"), std::ios::trunc).close();
    std::ofstream(similarity_path_for_label("FSR_OFF"), std::ios::trunc).close();
    std::ofstream(similarity_path_for_label("SMAA"), std::ios::trunc).close();
#endif

    LOG_INFO(blog::cat::core, "mode_calibration_and_similarity_cleared");
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    set_osd_text(L"Dx11FsrBridge OSD\n已清空全部记录");
#endif
}

void poll_mode_hotkeys()
{
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (g_config.trace_texture_creates && (GetAsyncKeyState(g_config.texture_trace_hotkey) & 1))
    {
        const ULONGLONG now = GetTickCount64();
        g_texture_trace_count.store(0, std::memory_order_relaxed);
        g_texture_trace_until_tick.store(now + g_config.texture_trace_duration_ms, std::memory_order_relaxed);
        LOG_INFO(blog::cat::probe, "texture_trace_started duration_ms=" + std::to_string(g_config.texture_trace_duration_ms) +
            " main_base=" + hex64(reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr))));
    }
#endif
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    if (GetAsyncKeyState(VK_F10) & 1)
    {
        clear_mode_samples();
        return;
    }
    if (GetAsyncKeyState(VK_F7) & 1)
        toggle_recording_mode(1);
    if (GetAsyncKeyState(VK_F8) & 1)
        toggle_recording_mode(2);
    if (GetAsyncKeyState(VK_F9) & 1)
        toggle_recording_mode(3);
#endif
}

ModeMatch classify_current_mode()
{
    std::lock_guard lock(g_mode_mutex);
    ModeMatch best {};
    if (g_recent_mode_features.empty() || g_mode_samples.empty())
    {
        best.name = L"未校准";
        best.total = static_cast<std::uint32_t>(g_recent_mode_features.size());
        return best;
    }

    std::unordered_set<std::string> recent(g_recent_mode_features.begin(), g_recent_mode_features.end());
    best.total = static_cast<std::uint32_t>(recent.size());
    std::uint32_t second_score = 0;
    int best_mode = 0;

    for (const auto &[mode, sample] : g_mode_samples)
    {
        std::uint32_t score = 0;
        for (const std::string &feature : sample)
        {
            if (recent.contains(feature))
                ++score;
        }
        if (score > best.score)
        {
            second_score = best.score;
            best.score = score;
            best_mode = mode;
        }
        else if (score > second_score)
        {
            second_score = score;
        }
    }

    if (best.score < 4 || best.score <= second_score + 1)
    {
        best.name = L"未确定";
        return best;
    }

    best.name = calibrated_mode_name(best_mode);
    return best;
}

std::uint64_t fnv1a64(const void *data, std::size_t size)
{
    constexpr std::uint64_t k_offset = 14695981039346656037ull;
    constexpr std::uint64_t k_prime = 1099511628211ull;
    std::uint64_t hash = k_offset;
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    for (std::size_t i = 0; i < size; ++i)
    {
        hash ^= bytes[i];
        hash *= k_prime;
    }
    return hash;
}

ShaderInfo lookup_compute_shader_info(ID3D11ComputeShader *shader)
{
    if (shader == nullptr)
        return {};

    std::lock_guard lock(g_shader_info_mutex);
    const auto it = g_compute_shader_info.find(reinterpret_cast<std::uint64_t>(shader));
    if (it == g_compute_shader_info.end())
        return {};
    return it->second;
}

ShaderInfo lookup_compute_shader_info_by_hash(std::uint64_t hash)
{
    if (hash == 0)
        return {};
    std::lock_guard lock(g_shader_info_mutex);
    const auto it = g_compute_shader_info_by_hash.find(hash);
    if (it == g_compute_shader_info_by_hash.end())
        return {};
    return it->second;
}

ShaderInfo lookup_vertex_shader_info(ID3D11VertexShader *shader)
{
    if (shader == nullptr)
        return {};

    std::lock_guard lock(g_shader_info_mutex);
    const auto it = g_vertex_shader_info.find(reinterpret_cast<std::uint64_t>(shader));
    if (it == g_vertex_shader_info.end())
        return {};
    return it->second;
}

ShaderInfo lookup_pixel_shader_info(ID3D11PixelShader *shader)
{
    if (shader == nullptr)
        return {};

    std::lock_guard lock(g_shader_info_mutex);
    const auto it = g_pixel_shader_info.find(reinterpret_cast<std::uint64_t>(shader));
    if (it == g_pixel_shader_info.end())
        return {};
    return it->second;
}

ShaderInfo reflect_compute_shader(std::uint64_t hash, const void *shader_bytecode, std::size_t bytecode_length)
{
    ShaderInfo info {};
    info.hash = hash;
    info.bytecode_size = bytecode_length;
    if (shader_bytecode == nullptr || bytecode_length == 0)
        return info;

    ID3D11ShaderReflection *reflection = nullptr;
    if (FAILED(D3DReflect(shader_bytecode, bytecode_length, __uuidof(ID3D11ShaderReflection), reinterpret_cast<void **>(&reflection))) || reflection == nullptr)
        return info;

    D3D11_SHADER_DESC desc {};
    if (SUCCEEDED(reflection->GetDesc(&desc)))
    {
        info.reflected = true;
        reflection->GetThreadGroupSize(&info.thread_x, &info.thread_y, &info.thread_z);
        for (UINT i = 0; i < desc.BoundResources; ++i)
        {
            D3D11_SHADER_INPUT_BIND_DESC bind {};
            if (FAILED(reflection->GetResourceBindingDesc(i, &bind)))
                continue;

            if (bind.Type == D3D_SIT_CBUFFER)
            {
                ++info.cb_count;
                continue;
            }
            if (bind.Type == D3D_SIT_SAMPLER)
            {
                ++info.sampler_count;
                continue;
            }

            const bool is_uav = bind.Type == D3D_SIT_UAV_RWTYPED ||
                bind.Type == D3D_SIT_UAV_RWSTRUCTURED ||
                bind.Type == D3D_SIT_UAV_RWBYTEADDRESS ||
                bind.Type == D3D_SIT_UAV_APPEND_STRUCTURED ||
                bind.Type == D3D_SIT_UAV_CONSUME_STRUCTURED ||
                bind.Type == D3D_SIT_UAV_RWSTRUCTURED_WITH_COUNTER;

            if (bind.Type == D3D_SIT_TEXTURE)
            {
                if (bind.Dimension == D3D_SRV_DIMENSION_TEXTURE2D || bind.Dimension == D3D_SRV_DIMENSION_TEXTURE2DARRAY)
                    ++info.srv_2d_count;
                else if (bind.Dimension == D3D_SRV_DIMENSION_TEXTURE3D)
                    ++info.srv_3d_count;
                else
                    ++info.srv_other_count;
            }
            else if (is_uav)
            {
                if (bind.Dimension == D3D_SRV_DIMENSION_TEXTURE2D || bind.Dimension == D3D_SRV_DIMENSION_TEXTURE2DARRAY)
                    ++info.uav_2d_count;
                else if (bind.Dimension == D3D_SRV_DIMENSION_TEXTURE3D)
                    ++info.uav_3d_count;
                else
                    ++info.uav_other_count;
            }
        }
    }

    reflection->Release();
    return info;
}

BufferInfo lookup_buffer_info(ID3D11Buffer *buffer)
{
    if (buffer == nullptr)
        return {};

    std::lock_guard lock(g_buffer_info_mutex);
    const auto it = g_buffer_info.find(reinterpret_cast<std::uint64_t>(buffer));
    if (it == g_buffer_info.end())
        return {};
    return it->second;
}

std::vector<std::uint8_t> lookup_buffer_snapshot(std::uint64_t resource_key)
{
    if (resource_key == 0)
        return {};
    std::lock_guard lock(g_buffer_info_mutex);
    const auto it = g_buffer_snapshots.find(resource_key);
    if (it == g_buffer_snapshots.end())
        return {};
    return it->second;
}

bool read_buffer_snapshot_bytes(std::uint64_t resource_key, std::size_t offset, void *destination, std::size_t size)
{
    if (resource_key == 0 || destination == nullptr || size == 0)
        return false;
    std::lock_guard lock(g_buffer_info_mutex);
    const auto it = g_buffer_snapshots.find(resource_key);
    if (it == g_buffer_snapshots.end() || it->second.size() < offset + size)
        return false;
    std::memcpy(destination, it->second.data() + offset, size);
    return true;
}

std::string bytes_to_hex(const std::vector<std::uint8_t> &bytes)
{
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string result;
    result.resize(bytes.size() * 2);
    for (std::size_t i = 0; i < bytes.size(); ++i)
    {
        result[i * 2] = digits[bytes[i] >> 4];
        result[i * 2 + 1] = digits[bytes[i] & 0x0F];
    }
    return result;
}

void update_constant_buffer_array(std::array<BufferInfo, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT> &target, UINT start_slot, UINT count, ID3D11Buffer *const *buffers)
{
    for (UINT i = 0; i < count && (start_slot + i) < target.size(); ++i)
    {
        BufferInfo info {};
        if (buffers != nullptr)
            info = lookup_buffer_info(buffers[i]);
        info.binding_slot = start_slot + i;
        target[start_slot + i] = info;
    }
}

std::vector<std::uint8_t> readback_buffer_bytes(ID3D11DeviceContext *context, std::uint64_t resource_key)
{
    if (context == nullptr || resource_key == 0)
        return {};

    auto *source = reinterpret_cast<ID3D11Buffer *>(resource_key);
    D3D11_BUFFER_DESC source_desc {};
    source->GetDesc(&source_desc);
    if (source_desc.ByteWidth == 0)
        return {};

    D3D11_BUFFER_DESC staging_desc {};
    staging_desc.ByteWidth = source_desc.ByteWidth;
    staging_desc.Usage = D3D11_USAGE_STAGING;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ID3D11Device *device = nullptr;
    context->GetDevice(&device);
    ID3D11Buffer *staging = nullptr;
    const HRESULT create_result = device != nullptr
        ? device->CreateBuffer(&staging_desc, nullptr, &staging)
        : E_POINTER;
    if (device != nullptr)
        device->Release();
    if (FAILED(create_result) || staging == nullptr)
        return {};

    context->CopyResource(staging, source);
    D3D11_MAPPED_SUBRESOURCE mapped {};
    const HRESULT map_result = context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(map_result) || mapped.pData == nullptr)
    {
        staging->Release();
        return {};
    }

    const auto *bytes = static_cast<const std::uint8_t *>(mapped.pData);
    std::vector<std::uint8_t> result(bytes, bytes + source_desc.ByteWidth);
    context->Unmap(staging, 0);
    staging->Release();
    return result;
}

void append_constant_buffer_list(std::ostringstream &out, const char *label, const std::array<BufferInfo, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT> &buffers)
{
    bool wrote_any = false;
    std::size_t emitted = 0;
    for (std::size_t i = 0; i < buffers.size() && emitted < 6; ++i)
    {
        const BufferInfo &info = buffers[i];
        if (info.resource_key == 0 || info.byte_width == 0)
            continue;

        if (!wrote_any)
        {
            out << " " << label << "=";
            wrote_any = true;
        }
        else
        {
            out << ",";
        }

        out << i << ":" << info.byte_width
            << "/h" << hex64(info.last_update_hash)
            << "/u" << info.last_update_size;
        ++emitted;
    }
}

// ---- shader 转储诊断（正式版不编译）----
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
// ⚠️ 2026-09-27：`dump_compute_shader_bytecode()` 与 `Config::dump_compute_shaders`
//   **已按死代码删除** —— 该开关**没有任何 ini 读取点**（没有对应的键），
//   所以它恒为 false、函数永不可达；同时删掉它唯一的调用点。
//   像素/顶点着色器 dump 仍保留（它们有 `DumpPixelShaders` 键，属诊断构建）。
void dump_pixel_shader_bytecode(std::uint64_t hash, const void *shader_bytecode, std::size_t bytecode_length)
{
    if (!g_config.dump_pixel_shaders || hash == 0 || shader_bytecode == nullptr || bytecode_length == 0)
        return;

    try
    {
        const std::filesystem::path dump_dir = g_module_dir / L"Dx11FsrBridge.pixel_shaders";
        std::filesystem::create_directories(dump_dir);
        const std::filesystem::path dump_path = dump_dir / (hex64(hash) + ".cso");
        if (std::filesystem::exists(dump_path))
            return;

        std::ofstream out(dump_path, std::ios::binary);
        out.write(static_cast<const char *>(shader_bytecode), static_cast<std::streamsize>(bytecode_length));
    }
    catch (...)
    {
    }
}

void dump_vertex_shader_bytecode(std::uint64_t hash, const void *shader_bytecode, std::size_t bytecode_length)
{
    if (!g_config.dump_pixel_shaders || hash == 0 || shader_bytecode == nullptr || bytecode_length == 0)
        return;

    try
    {
        const std::filesystem::path dump_dir = g_module_dir / L"Dx11FsrBridge.vertex_shaders";
        std::filesystem::create_directories(dump_dir);
        const std::filesystem::path dump_path = dump_dir / (hex64(hash) + ".cso");
        if (std::filesystem::exists(dump_path))
            return;

        std::ofstream out(dump_path, std::ios::binary);
        out.write(static_cast<const char *>(shader_bytecode), static_cast<std::streamsize>(bytecode_length));
    }
    catch (...)
    {
    }
}
#endif // shader 转储诊断

bool is_fullres_surface(const ResourceInfo &info, std::uint32_t output_width, std::uint32_t output_height)
{
    if (info.width == 0 || info.height == 0 || output_width == 0 || output_height == 0)
        return false;
    const std::uint32_t width_delta = info.width > output_width ? info.width - output_width : output_width - info.width;
    const std::uint32_t height_delta = info.height > output_height ? info.height - output_height : output_height - info.height;
    return width_delta <= 2 && height_delta <= 2;
}

bool is_lowres_surface(const ResourceInfo &info, std::uint32_t output_width, std::uint32_t output_height)
{
    if (info.width == 0 || info.height == 0 || output_width == 0 || output_height == 0)
        return false;
    if (is_fullres_surface(info, output_width, output_height))
        return false;
    if (info.width > output_width || info.height > output_height)
        return false;
    return info.width >= output_width / 3 && info.height >= output_height / 3;
}

bool is_fullres_viewport(const DispatchState &snapshot)
{
    if (snapshot.viewport_width == 0 || snapshot.viewport_height == 0 ||
        snapshot.backbuffer_width == 0 || snapshot.backbuffer_height == 0)
        return false;

    const std::uint32_t width_delta = snapshot.viewport_width > snapshot.backbuffer_width
        ? snapshot.viewport_width - snapshot.backbuffer_width
        : snapshot.backbuffer_width - snapshot.viewport_width;
    const std::uint32_t height_delta = snapshot.viewport_height > snapshot.backbuffer_height
        ? snapshot.viewport_height - snapshot.backbuffer_height
        : snapshot.backbuffer_height - snapshot.viewport_height;
    return width_delta <= 2 && height_delta <= 2;
}

bool is_depth_like_format(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_R16_UNORM:
        return true;
    default:
        return false;
    }
}

bool is_motion_like_format(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_UNORM:
        return true;
    default:
        return false;
    }
}

std::string resource_signature(const ResourceInfo &info)
{
    std::ostringstream out;
    out << info.width << "x" << info.height
        << "/f" << static_cast<std::uint32_t>(info.format)
        << "/rh" << hex64(info.resource_key);
    return out.str();
}

std::string resource_shape_signature(const ResourceInfo &info)
{
    std::ostringstream out;
    out << info.width << "x" << info.height
        << "/f" << static_cast<std::uint32_t>(info.format);
    return out.str();
}

template <std::size_t Count>
std::string limited_resource_shapes(const std::array<ResourceInfo, Count> &resources, std::size_t limit)
{
    std::ostringstream out;
    std::size_t emitted = 0;
    for (std::size_t i = 0; i < resources.size() && emitted < limit; ++i)
    {
        const ResourceInfo &info = resources[i];
        if (info.resource_key == 0 || info.width == 0 || info.height == 0)
            continue;
        if (emitted != 0)
            out << "|";
        out << i << ":" << resource_shape_signature(info);
        ++emitted;
    }
    if (emitted == 0)
        out << "none";
    return out.str();
}

void increment_string_counter(std::unordered_map<std::string, std::uint64_t> &map, const std::string &key)
{
    if (!key.empty())
        map[key]++;
}

template <typename Map>
std::string top_entries_string(const Map &map, std::size_t limit)
{
    std::vector<std::pair<typename Map::key_type, std::uint64_t>> entries;
    entries.reserve(map.size());
    for (const auto &[key, value] : map)
        entries.push_back({ key, value });
    std::sort(entries.begin(), entries.end(), [](const auto &a, const auto &b) {
        return a.second > b.second;
    });

    std::ostringstream out;
    for (std::size_t i = 0; i < entries.size() && i < limit; ++i)
    {
        if (i != 0)
            out << ", ";
        if constexpr (std::is_integral_v<typename Map::key_type>)
            out << hex64(static_cast<std::uint64_t>(entries[i].first));
        else
            out << entries[i].first;
        out << "=" << entries[i].second;
    }
    if (entries.empty())
        out << "none";
    return out.str();
}

std::string compute_shader_reflection_string(std::uint64_t hash)
{
    const ShaderInfo info = lookup_compute_shader_info_by_hash(hash);
    if (!info.reflected)
        return "reflect=none";

    std::ostringstream out;
    out << "tg=" << info.thread_x << "x" << info.thread_y << "x" << info.thread_z
        << "/srv2d=" << info.srv_2d_count
        << "/srv3d=" << info.srv_3d_count
        << "/srvO=" << info.srv_other_count
        << "/uav2d=" << info.uav_2d_count
        << "/uav3d=" << info.uav_3d_count
        << "/uavO=" << info.uav_other_count
        << "/cb=" << info.cb_count;
    return out.str();
}

bool is_compute_shader_2d_post_candidate(std::uint64_t hash)
{
    const ShaderInfo info = lookup_compute_shader_info_by_hash(hash);
    if (!info.reflected)
        return false;
    if (info.thread_z != 1)
        return false;
    if (info.srv_3d_count != 0 || info.uav_3d_count != 0)
        return false;
    return info.srv_2d_count >= 1 && info.uav_2d_count >= 1;
}

std::string top_compute_entries_with_reflection(const std::unordered_map<std::uint64_t, std::uint64_t> &map, std::size_t limit)
{
    std::vector<std::pair<std::uint64_t, std::uint64_t>> entries;
    entries.reserve(map.size());
    for (const auto &[key, value] : map)
        entries.push_back({ key, value });
    std::sort(entries.begin(), entries.end(), [](const auto &a, const auto &b) {
        return a.second > b.second;
    });

    std::ostringstream out;
    for (std::size_t i = 0; i < entries.size() && i < limit; ++i)
    {
        if (i != 0)
            out << ", ";
        out << hex64(entries[i].first) << "=" << entries[i].second
            << "(" << compute_shader_reflection_string(entries[i].first) << ")";
    }
    if (entries.empty())
        out << "none";
    return out.str();
}

// ---- similarity 对比诊断系统（正式版不编译：SDK 输出 vs 游戏输出对比报告）----
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
void note_resource_read(SimilarityStats &stats, const ResourceInfo &info, const char *reader)
{
    if (info.resource_key == 0)
        return;

    const auto writer_it = stats.resource_last_writer.find(info.resource_key);
    if (writer_it != stats.resource_last_writer.end())
    {
        stats.history_read_after_write_hits++;
        stats.resource_read_after_write_counts[info.resource_key]++;
        if (std::strstr(writer_it->second.c_str(), reader) == nullptr)
            stats.temporal_chain_hits++;
    }
}

void note_resource_write(SimilarityStats &stats, const ResourceInfo &info, const std::string &writer)
{
    if (info.resource_key == 0)
        return;
    stats.resource_last_writer[info.resource_key] = writer;
}

bool is_color_source_trace_surface(
    const ResourceInfo &info,
    std::uint32_t output_width,
    std::uint32_t output_height)
{
    if (info.resource_key == 0 || info.width == 0 || info.height == 0 ||
        output_width == 0 || output_height == 0)
    {
        return false;
    }
    if (info.width > output_width || info.height > output_height ||
        info.width < output_width / 3 || info.height < output_height / 3)
    {
        return false;
    }
    return !is_depth_like_format(info.format);
}

void record_color_source_call(
    const char *stage,
    std::uint32_t call_x,
    std::uint32_t call_y,
    std::uint32_t call_z)
{
    if (!g_config.fsr2_trace_color_producers || stage == nullptr)
        return;

    DispatchState snapshot {};
    {
        std::lock_guard lock(g_state_mutex);
        snapshot = g_state;
    }

    ColorSourceWrite write;
    write.sequence = g_color_source_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    write.stage = stage;
    write.call_x = call_x;
    write.call_y = call_y;
    write.call_z = call_z;
    write.viewport_width = snapshot.viewport_width;
    write.viewport_height = snapshot.viewport_height;

    std::vector<ResourceInfo> outputs;
    if (write.stage == "dispatch")
    {
        write.shader_hash = snapshot.current_cs_hash;
        write.shader_size = snapshot.current_cs_size;
        for (std::size_t slot = 0; slot < snapshot.cs_srvs.size() && slot < 32; ++slot)
        {
            if (snapshot.cs_srvs[slot].resource_key != 0)
                write.inputs.push_back(snapshot.cs_srvs[slot]);
        }
        for (const ResourceInfo &uav : snapshot.cs_uavs)
        {
            if (is_color_source_trace_surface(uav, snapshot.backbuffer_width, snapshot.backbuffer_height))
                outputs.push_back(uav);
        }
        for (const BufferInfo &buffer : snapshot.cs_cbs)
        {
            if (buffer.resource_key != 0)
                write.constant_buffers.push_back(buffer);
        }
    }
    else
    {
        write.shader_hash = snapshot.current_ps_hash;
        write.shader_size = snapshot.current_ps_size;
        write.vertex_shader_hash = snapshot.current_vs_hash;
        write.vertex_shader_size = snapshot.current_vs_size;
        for (std::size_t slot = 0; slot < snapshot.ps_srvs.size() && slot < 32; ++slot)
        {
            if (snapshot.ps_srvs[slot].resource_key != 0)
                write.inputs.push_back(snapshot.ps_srvs[slot]);
        }
        for (const ResourceInfo &rtv : snapshot.rtvs)
        {
            if (is_color_source_trace_surface(rtv, snapshot.backbuffer_width, snapshot.backbuffer_height))
                outputs.push_back(rtv);
        }
        for (const BufferInfo &buffer : snapshot.ps_cbs)
        {
            if (buffer.resource_key != 0)
                write.constant_buffers.push_back(buffer);
        }
        for (const BufferInfo &buffer : snapshot.vs_cbs)
        {
            if (buffer.resource_key != 0)
                write.vertex_constant_buffers.push_back(buffer);
        }
    }

    if (outputs.empty())
        return;

    std::lock_guard lock(g_color_source_mutex);
    for (const ResourceInfo &output : outputs)
    {
        auto &history = g_color_source_writes[output.resource_key];
        history.push_back(write);
        while (history.size() > 1024)
            history.pop_front();
    }
}

void record_color_source_copy(const ResourceInfo &destination, const ResourceInfo &source, const char *stage)
{
    if (!g_config.fsr2_trace_color_producers)
        return;
    std::uint32_t output_width = 0;
    std::uint32_t output_height = 0;
    {
        std::lock_guard lock(g_state_mutex);
        output_width = g_state.backbuffer_width;
        output_height = g_state.backbuffer_height;
    }
    if (!is_color_source_trace_surface(destination, output_width, output_height))
    {
        return;
    }

    ColorSourceWrite write;
    write.sequence = g_color_source_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    write.stage = stage != nullptr ? stage : "copy";
    if (source.resource_key != 0)
        write.inputs.push_back(source);

    std::lock_guard lock(g_color_source_mutex);
    auto &history = g_color_source_writes[destination.resource_key];
    history.push_back(std::move(write));
    while (history.size() > 1024)
        history.pop_front();
}

void write_color_source_record_json(std::ofstream &out, const ColorSourceWrite &write)
{
    out << "{\"sequence\":" << write.sequence
        << ",\"stage\":\"" << write.stage << "\""
        << ",\"shader\":\"" << hex64(write.shader_hash) << "\""
        << ",\"shader_size\":" << write.shader_size
        << ",\"vertex_shader\":\"" << hex64(write.vertex_shader_hash) << "\""
        << ",\"vertex_shader_size\":" << write.vertex_shader_size
        << ",\"call\":[" << write.call_x << "," << write.call_y << "," << write.call_z << "]"
        << ",\"viewport\":[" << write.viewport_width << "," << write.viewport_height << "]"
        << ",\"inputs\":[";
    for (std::size_t index = 0; index < write.inputs.size(); ++index)
    {
        if (index != 0)
            out << ",";
        const ResourceInfo &input = write.inputs[index];
        out << "{\"resource\":\"" << hex64(input.resource_key) << "\""
            << ",\"width\":" << input.width
            << ",\"height\":" << input.height
            << ",\"format\":" << static_cast<std::uint32_t>(input.format) << "}";
    }
    out << "],\"constant_buffers\":[";
    for (std::size_t index = 0; index < write.constant_buffers.size(); ++index)
    {
        if (index != 0)
            out << ",";
        const BufferInfo &buffer = write.constant_buffers[index];
        out << "{\"slot\":" << buffer.binding_slot
            << ",\"resource\":\"" << hex64(buffer.resource_key) << "\""
            << ",\"bytes\":" << buffer.byte_width
            << ",\"update_hash\":\"" << hex64(buffer.last_update_hash) << "\"}";
    }
    out << "],\"vertex_constant_buffers\":[";
    for (std::size_t index = 0; index < write.vertex_constant_buffers.size(); ++index)
    {
        if (index != 0)
            out << ",";
        const BufferInfo &buffer = write.vertex_constant_buffers[index];
        out << "{\"slot\":" << buffer.binding_slot
            << ",\"resource\":\"" << hex64(buffer.resource_key) << "\""
            << ",\"bytes\":" << buffer.byte_width
            << ",\"update_hash\":\"" << hex64(buffer.last_update_hash) << "\"}";
    }
    out << "]}";
}

void maybe_dump_source_history(
    ID3D11DeviceContext *context,
    std::uint64_t target_resource_key,
    const wchar_t *file_stem,
    const char *log_label,
    std::atomic_bool &dumped)
{
    if (!g_config.fsr2_trace_color_producers || target_resource_key == 0 || file_stem == nullptr ||
        log_label == nullptr ||
        (GetAsyncKeyState(VK_F6) & 0x8000) == 0 ||
        dumped.exchange(true, std::memory_order_relaxed))
    {
        return;
    }

    std::deque<ColorSourceWrite> target_writes;
    std::unordered_map<std::uint64_t, ColorSourceWrite> related_writes;
    {
        std::lock_guard lock(g_color_source_mutex);
        const auto target_it = g_color_source_writes.find(target_resource_key);
        if (target_it != g_color_source_writes.end())
            target_writes = target_it->second;
        for (const ColorSourceWrite &write : target_writes)
        {
            for (const ResourceInfo &input : write.inputs)
            {
                const auto input_it = g_color_source_writes.find(input.resource_key);
                if (input_it != g_color_source_writes.end() && !input_it->second.empty())
                    related_writes[input.resource_key] = input_it->second.back();
            }
        }
    }

    const std::filesystem::path output_path = g_module_dir / (std::wstring(file_stem) + L".json");
    std::ofstream out(output_path, std::ios::trunc);
    if (!out)
    {
        LOG_DEBUG(blog::cat::upscale, std::string("fsr2_") + log_label + "_dump_failed open=0");
        return;
    }

    out << "{\"target_resource\":\"" << hex64(target_resource_key) << "\",\"writes\":[";
    for (std::size_t index = 0; index < target_writes.size(); ++index)
    {
        if (index != 0)
            out << ",";
        write_color_source_record_json(out, target_writes[index]);
    }
    out << "],\"related_last_writes\":[";
    std::size_t related_index = 0;
    for (const auto &[resource_key, write] : related_writes)
    {
        if (related_index++ != 0)
            out << ",";
        out << "{\"resource\":\"" << hex64(resource_key) << "\",\"write\":";
        write_color_source_record_json(out, write);
        out << "}";
    }
    out << "],\"last_write_constant_buffers\":[";
    if (!target_writes.empty())
    {
        const ColorSourceWrite &last_write = target_writes.back();
        for (std::size_t index = 0; index < last_write.constant_buffers.size(); ++index)
        {
            if (index != 0)
                out << ",";
            const BufferInfo &buffer = last_write.constant_buffers[index];
            std::vector<std::uint8_t> snapshot = readback_buffer_bytes(context, buffer.resource_key);
            const char *source = "gpu_readback";
            if (snapshot.empty())
            {
                snapshot = lookup_buffer_snapshot(buffer.resource_key);
                source = "cpu_snapshot";
            }
            out << "{\"slot\":" << buffer.binding_slot
                << ",\"resource\":\"" << hex64(buffer.resource_key) << "\""
                << ",\"bytes\":" << buffer.byte_width
                << ",\"source\":\"" << source << "\""
                << ",\"data_hex\":\"" << bytes_to_hex(snapshot) << "\"}";
        }
    }
    out << "],\"last_write_vertex_constant_buffers\":[";
    if (!target_writes.empty())
    {
        const ColorSourceWrite &last_write = target_writes.back();
        for (std::size_t index = 0; index < last_write.vertex_constant_buffers.size(); ++index)
        {
            if (index != 0)
                out << ",";
            const BufferInfo &buffer = last_write.vertex_constant_buffers[index];
            std::vector<std::uint8_t> snapshot = readback_buffer_bytes(context, buffer.resource_key);
            const char *source = "gpu_readback";
            if (snapshot.empty())
            {
                snapshot = lookup_buffer_snapshot(buffer.resource_key);
                source = "cpu_snapshot";
            }
            out << "{\"slot\":" << buffer.binding_slot
                << ",\"resource\":\"" << hex64(buffer.resource_key) << "\""
                << ",\"bytes\":" << buffer.byte_width
                << ",\"source\":\"" << source << "\""
                << ",\"data_hex\":\"" << bytes_to_hex(snapshot) << "\"}";
        }
    }
    out << "]}";
    LOG_DEBUG(blog::cat::upscale, std::string("fsr2_") + log_label + "_dumped target=" + hex64(target_resource_key) +
        " writes=" + std::to_string(target_writes.size()) +
        " related=" + std::to_string(related_writes.size()));
}

void maybe_dump_color_source_history(ID3D11DeviceContext *context, std::uint64_t target_resource_key)
{
    maybe_dump_source_history(
        context,
        target_resource_key,
        L"Dx11FsrBridge.color_chain",
        "color_chain",
        g_fsr2_color_producers_dumped);
}

void maybe_dump_motion_source_history(ID3D11DeviceContext *context, std::uint64_t target_resource_key)
{
    maybe_dump_source_history(
        context,
        target_resource_key,
        L"Dx11FsrBridge.motion_chain",
        "motion_chain",
        g_fsr2_motion_producers_dumped);
}

void note_2d_post_context(SimilarityStats &stats, const DispatchState &snapshot, UINT group_x, UINT group_y, UINT group_z)
{
    if (snapshot.current_cs_hash == 0 || !is_compute_shader_2d_post_candidate(snapshot.current_cs_hash))
        return;

    std::ostringstream out;
    out << "cs=" << hex64(snapshot.current_cs_hash)
        << " groups=" << group_x << "x" << group_y << "x" << group_z
        << " out=" << snapshot.backbuffer_width << "x" << snapshot.backbuffer_height
        << " srv=" << limited_resource_shapes(snapshot.cs_srvs, 6)
        << " uav=" << limited_resource_shapes(snapshot.cs_uavs, 4)
        << " rtv=" << limited_resource_shapes(snapshot.rtvs, 4);
    increment_string_counter(stats.cs_2d_post_contexts, out.str());
}

void note_pixel_shader_post_context(SimilarityStats &stats, const DispatchState &snapshot, const char *kind, UINT element_count)
{
    if (snapshot.current_ps_hash == 0 || !is_fullres_viewport(snapshot))
        return;

    bool has_fullres_rtv = false;
    for (const ResourceInfo &rtv : snapshot.rtvs)
    {
        if (is_fullres_surface(rtv, snapshot.backbuffer_width, snapshot.backbuffer_height))
        {
            has_fullres_rtv = true;
            break;
        }
    }
    if (!has_fullres_rtv)
        return;

    bool has_lowres_srv = false;
    for (const ResourceInfo &srv : snapshot.ps_srvs)
    {
        if (is_lowres_surface(srv, snapshot.backbuffer_width, snapshot.backbuffer_height))
        {
            has_lowres_srv = true;
            break;
        }
    }

    if (element_count > 6 && !has_lowres_srv)
        return;

    stats.ps_post_hash_counts[snapshot.current_ps_hash]++;

    std::ostringstream out;
    out << "ps=" << hex64(snapshot.current_ps_hash)
        << " size=" << snapshot.current_ps_size
        << " kind=" << kind
        << " count=" << element_count
        << " vp=" << snapshot.viewport_width << "x" << snapshot.viewport_height
        << " out=" << snapshot.backbuffer_width << "x" << snapshot.backbuffer_height
        << " srv=" << limited_resource_shapes(snapshot.ps_srvs, 8)
        << " rtv=" << limited_resource_shapes(snapshot.rtvs, 4);
    if (snapshot.dsv.resource_key != 0)
        out << " dsv=" << resource_shape_signature(snapshot.dsv);
    else
        out << " dsv=none";
    increment_string_counter(stats.ps_post_contexts, out.str());
}

void note_similarity_event(SimilarityStats &stats)
{
    const ULONGLONG now = GetTickCount64();
    if (stats.first_event_tick == 0)
        stats.first_event_tick = now;
    stats.last_event_tick = now;
}

std::uint64_t similarity_duration_ms(const SimilarityStats &stats)
{
    if (stats.first_event_tick == 0 || stats.last_event_tick <= stats.first_event_tick)
        return 0;
    return stats.last_event_tick - stats.first_event_tick;
}

double similarity_rate(std::uint64_t count, const SimilarityStats &stats)
{
    const std::uint64_t duration_ms = similarity_duration_ms(stats);
    if (duration_ms == 0)
        return 0.0;
    return static_cast<double>(count) * 1000.0 / static_cast<double>(duration_ms);
}

template <std::size_t Count>
void append_resource_array_json(std::ostringstream &out, const char *name, const std::array<ResourceInfo, Count> &resources)
{
    out << "\"" << name << "\":[";
    bool first = true;
    for (std::size_t slot = 0; slot < resources.size(); ++slot)
    {
        const ResourceInfo &info = resources[slot];
        if (info.resource_key == 0)
            continue;
        if (!first)
            out << ",";
        first = false;
        out << "{\"slot\":" << slot
            << ",\"resource\":\"" << hex64(info.resource_key) << "\""
            << ",\"w\":" << info.width
            << ",\"h\":" << info.height
            << ",\"fmt\":" << static_cast<std::uint32_t>(info.format)
            << "}";
    }
    out << "]";
}

template <std::size_t Count>
void append_buffer_array_json(std::ostringstream &out, const char *name, const std::array<BufferInfo, Count> &buffers)
{
    out << "\"" << name << "\":[";
    bool first = true;
    for (std::size_t slot = 0; slot < buffers.size(); ++slot)
    {
        const BufferInfo &info = buffers[slot];
        if (info.resource_key == 0)
            continue;
        if (!first)
            out << ",";
        first = false;
        out << "{\"slot\":" << slot
            << ",\"resource\":\"" << hex64(info.resource_key) << "\""
            << ",\"bytes\":" << info.byte_width
            << ",\"update_hash\":\"" << hex64(info.last_update_hash) << "\""
            << ",\"update_size\":" << info.last_update_size;
        if (slot == 0)
        {
            const std::vector<std::uint8_t> snapshot = lookup_buffer_snapshot(info.resource_key);
            if (!snapshot.empty())
                out << ",\"data_hex\":\"" << bytes_to_hex(snapshot) << "\"";
        }
        out << "}";
    }
    out << "]";
}

void maybe_write_pixel_shader_trace(const DispatchState &snapshot, const char *kind, UINT element_count)
{
    if (!g_config.trace_pixel_shader_draws || g_config.trace_pixel_shader_hash == 0 ||
        snapshot.current_ps_hash != g_config.trace_pixel_shader_hash)
        return;

    const std::uint32_t trace_index = g_ps_trace_count.fetch_add(1);
    if (trace_index >= g_config.pixel_shader_trace_limit)
        return;

    if (snapshot.ps_cbs[0].resource_key != 0)
        g_trace_ps_cb0_key = snapshot.ps_cbs[0].resource_key;

    std::ostringstream line;
    line << "{\"index\":" << trace_index
        << ",\"tick\":" << GetTickCount64()
        << ",\"kind\":\"" << kind << "\""
        << ",\"count\":" << element_count
        << ",\"ps\":\"" << hex64(snapshot.current_ps_hash) << "\""
        << ",\"viewport\":[" << snapshot.viewport_width << "," << snapshot.viewport_height << "]"
        << ",\"output\":[" << snapshot.backbuffer_width << "," << snapshot.backbuffer_height << "]";
    line << ",";
    append_resource_array_json(line, "srvs", snapshot.ps_srvs);
    line << ",";
    append_resource_array_json(line, "rtvs", snapshot.rtvs);
    line << ",\"dsv\":";
    if (snapshot.dsv.resource_key != 0)
    {
        line << "{\"resource\":\"" << hex64(snapshot.dsv.resource_key) << "\""
            << ",\"w\":" << snapshot.dsv.width
            << ",\"h\":" << snapshot.dsv.height
            << ",\"fmt\":" << static_cast<std::uint32_t>(snapshot.dsv.format)
            << "}";
    }
    else
    {
        line << "null";
    }
    line << ",";
    append_buffer_array_json(line, "cbs", snapshot.ps_cbs);
    line << "}";

    std::lock_guard lock(g_ps_trace_mutex);
    if (!g_ps_trace_stream.is_open())
        g_ps_trace_stream.open(g_ps_trace_path, std::ios::app);
    if (g_ps_trace_stream)
    {
        g_ps_trace_stream << line.str() << "\n";
        if ((trace_index + 1) % 64 == 0 || trace_index + 1 == g_config.pixel_shader_trace_limit)
            g_ps_trace_stream.flush();
    }
}

std::string sanitize_label(std::string label)
{
    if (label.empty())
        return "UNLABELED";

    for (char &ch : label)
    {
        const bool keep = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        if (!keep)
            ch = '_';
    }
    return label;
}

std::filesystem::path similarity_path_for_label(const std::string &label)
{
    std::wstring file = L"Dx11FsrBridge.similarity.";
    file += widen_ascii(sanitize_label(label));
    file += L".txt";
    return g_module_dir / file;
}

void write_similarity_report_to_path_locked(const std::filesystem::path &path, const SimilarityStats &stats, const std::string &label)
{
    if (!g_config.enable_similarity_probe)
        return;

    std::ofstream out(path, std::ios::trunc);
    if (!out)
        return;

    int temporal_score = 0;
    if (stats.lowres_input_hits > 0)
        temporal_score += 20;
    if (stats.fullres_output_hits > 0)
        temporal_score += 15;
    if (stats.depth_input_hits > 0)
        temporal_score += 15;
    if (stats.motion_input_hits > 0)
        temporal_score += 20;
    if (stats.history_read_after_write_hits > 5)
        temporal_score += 20;
    if (stats.cs_hash_counts.size() >= 6 || stats.ps_hash_counts.size() >= 6)
        temporal_score += 10;

    int fsr2_score = 0;
    if (stats.lowres_input_hits > 0 && stats.fullres_output_hits > 0)
        fsr2_score += 20;
    if (stats.depth_input_hits > 0)
        fsr2_score += 20;
    if (stats.motion_input_hits > 0)
        fsr2_score += 30;
    if (stats.history_read_after_write_hits > 5 && stats.temporal_chain_hits > 5)
        fsr2_score += 20;
    if (stats.cs_hash_counts.size() >= 6 || stats.ps_hash_counts.size() >= 6)
        fsr2_score += 10;

    const char *temporal_verdict = "low";
    if (temporal_score >= 75)
        temporal_verdict = "high";
    else if (temporal_score >= 45)
        temporal_verdict = "medium";

    const char *fsr2_verdict = "unconfirmed";
    if (stats.motion_input_hits > 0)
    {
        if (fsr2_score >= 75)
            fsr2_verdict = "high";
        else if (fsr2_score >= 45)
            fsr2_verdict = "medium";
        else
            fsr2_verdict = "low";
    }

    out << "Dx11FsrBridge FSR-like similarity report\n";
    out << "run_label=" << (label.empty() ? "UNLABELED" : label) << "\n";
    out << "temporal_upscale_verdict=" << temporal_verdict << "\n";
    out << "temporal_upscale_score=" << temporal_score << "/100\n";
    out << "fsr2_specific_verdict=" << fsr2_verdict << "\n";
    out << "fsr2_specific_score=" << fsr2_score << "/100\n";
    out << "note=Temporal score detects generic temporal reconstruction/upscaling. Render scale below 1.0 can trigger lowres-to-window output even when the game mode is not FSR2. FSR2-specific evidence must be mode-specific and preferably include motion-vector input.\n";
    out << "output_size=" << stats.output_width << "x" << stats.output_height << "\n";
    out << "capture_duration_ms=" << similarity_duration_ms(stats) << "\n";
    out << "dispatch_count=" << stats.dispatch_count << "\n";
    out << "draw_count=" << stats.draw_count << "\n";
    out << std::fixed << std::setprecision(2);
    out << "dispatch_per_second=" << similarity_rate(stats.dispatch_count, stats) << "\n";
    out << "draw_per_second=" << similarity_rate(stats.draw_count, stats) << "\n";
    out << std::defaultfloat;
    out << "lowres_input_hits=" << stats.lowres_input_hits << "\n";
    out << "fullres_output_hits=" << stats.fullres_output_hits << "\n";
    out << "depth_input_hits=" << stats.depth_input_hits << "\n";
    out << "motion_input_hits=" << stats.motion_input_hits << "\n";
    out << "history_read_after_write_hits=" << stats.history_read_after_write_hits << "\n";
    out << "temporal_chain_hits=" << stats.temporal_chain_hits << "\n";
    out << "unique_cs_hashes=" << stats.cs_hash_counts.size() << "\n";
    out << "unique_ps_hashes=" << stats.ps_hash_counts.size() << "\n";
    out << "top_cs=" << top_entries_string(stats.cs_hash_counts, 12) << "\n";
    out << "top_cs_reflect=" << top_compute_entries_with_reflection(stats.cs_hash_counts, 12) << "\n";
    out << "top_ps=" << top_entries_string(stats.ps_hash_counts, 12) << "\n";
    out << "top_ps_post=" << top_entries_string(stats.ps_post_hash_counts, 16) << "\n";
    out << "lowres_candidates=" << top_entries_string(stats.lowres_candidates, 10) << "\n";
    out << "fullres_candidates=" << top_entries_string(stats.fullres_candidates, 10) << "\n";
    out << "depth_candidates=" << top_entries_string(stats.depth_candidates, 10) << "\n";
    out << "motion_candidates=" << top_entries_string(stats.motion_candidates, 10) << "\n";
    out << "history_candidates=" << top_entries_string(stats.resource_read_after_write_counts, 12) << "\n";
    out << "cs_2d_post_contexts=" << top_entries_string(stats.cs_2d_post_contexts, 16) << "\n";
    out << "ps_post_contexts=" << top_entries_string(stats.ps_post_contexts, 24) << "\n";

    out << "\ninterpretation:\n";
    out << "- temporal_upscale high: the frame graph strongly looks like temporal reconstruction/upscaling, not necessarily FSR2.\n";
    out << "- fsr2_specific unconfirmed: motion vectors were not identified, so do not call it FSR2-like yet.\n";
    out << "- Compare FSR_ON/FSR_OFF/SMAA reports; FSR_ON-only deltas matter more than one absolute score.\n";
}

void write_similarity_report_locked()
{
    std::string label;
    if (!g_config.run_label.empty())
        label = sanitize_label(narrow(g_config.run_label));

    write_similarity_report_to_path_locked(g_similarity_path, g_similarity, label);
    if (!label.empty())
        write_similarity_report_to_path_locked(similarity_path_for_label(label), g_similarity, label);
}

void reset_similarity_locked()
{
    g_similarity = {};
}

template <typename Key>
std::string format_delta_key(const Key &key)
{
    if constexpr (std::is_integral_v<Key>)
        return hex64(static_cast<std::uint64_t>(key));
    else
        return key;
}

template <typename Key>
std::string positive_delta_entries_string(
    const std::unordered_map<Key, std::uint64_t> &current,
    const std::unordered_map<Key, std::uint64_t> &baseline,
    std::size_t limit)
{
    std::vector<std::pair<Key, std::uint64_t>> entries;
    for (const auto &[key, value] : current)
    {
        const auto it = baseline.find(key);
        const std::uint64_t base_value = it == baseline.end() ? 0 : it->second;
        if (value <= base_value)
            continue;

        const std::uint64_t delta = value - base_value;
        if (delta < 8 && value < base_value * 2 + 8)
            continue;
        entries.emplace_back(key, delta);
    }

    std::sort(entries.begin(), entries.end(), [](const auto &left, const auto &right) {
        return left.second > right.second;
    });

    std::ostringstream out;
    for (std::size_t i = 0; i < entries.size() && i < limit; ++i)
    {
        if (i != 0)
            out << ", ";
        out << format_delta_key(entries[i].first) << "=+" << entries[i].second;
    }
    if (entries.empty())
        out << "none";
    return out.str();
}

std::string positive_compute_delta_entries_with_reflection(
    const std::unordered_map<std::uint64_t, std::uint64_t> &current,
    const std::unordered_map<std::uint64_t, std::uint64_t> &baseline,
    std::size_t limit,
    bool only_2d_post_candidates)
{
    std::vector<std::pair<std::uint64_t, std::uint64_t>> entries;
    for (const auto &[key, value] : current)
    {
        if (only_2d_post_candidates && !is_compute_shader_2d_post_candidate(key))
            continue;

        const auto it = baseline.find(key);
        const std::uint64_t base_value = it == baseline.end() ? 0 : it->second;
        if (value <= base_value)
            continue;

        const std::uint64_t delta = value - base_value;
        if (delta < 8 && value < base_value * 2 + 8)
            continue;
        entries.emplace_back(key, delta);
    }

    std::sort(entries.begin(), entries.end(), [](const auto &left, const auto &right) {
        return left.second > right.second;
    });

    std::ostringstream out;
    for (std::size_t i = 0; i < entries.size() && i < limit; ++i)
    {
        if (i != 0)
            out << ", ";
        out << hex64(entries[i].first) << "=+" << entries[i].second
            << "(" << compute_shader_reflection_string(entries[i].first) << ")";
    }
    if (entries.empty())
        out << "none";
    return out.str();
}

template <typename Key>
std::string positive_rate_delta_entries_string(
    const std::unordered_map<Key, std::uint64_t> &current,
    const SimilarityStats &current_stats,
    const std::unordered_map<Key, std::uint64_t> &baseline,
    const SimilarityStats &baseline_stats,
    std::size_t limit)
{
    struct Entry
    {
        Key key;
        double delta_rate = 0.0;
        double current_rate = 0.0;
        double baseline_rate = 0.0;
    };

    std::vector<Entry> entries;
    for (const auto &[key, value] : current)
    {
        const auto it = baseline.find(key);
        const std::uint64_t base_value = it == baseline.end() ? 0 : it->second;
        const double current_rate = similarity_rate(value, current_stats);
        const double baseline_rate = similarity_rate(base_value, baseline_stats);
        if (current_rate <= baseline_rate)
            continue;

        const double delta_rate = current_rate - baseline_rate;
        if (delta_rate < 1.0 && current_rate < baseline_rate * 2.0 + 1.0)
            continue;
        entries.push_back({ key, delta_rate, current_rate, baseline_rate });
    }

    std::sort(entries.begin(), entries.end(), [](const Entry &left, const Entry &right) {
        return left.delta_rate > right.delta_rate;
    });

    std::ostringstream out;
    out << std::fixed << std::setprecision(2);
    for (std::size_t i = 0; i < entries.size() && i < limit; ++i)
    {
        if (i != 0)
            out << ", ";
        out << format_delta_key(entries[i].key)
            << "=+" << entries[i].delta_rate << "/s"
            << "(on=" << entries[i].current_rate << "/s base=" << entries[i].baseline_rate << "/s)";
    }
    if (entries.empty())
        out << "none";
    return out.str();
}

void write_similarity_diff_locked()
{
    const auto on_it = g_similarity_archives.find("FSR_ON");
    if (on_it == g_similarity_archives.end())
        return;

    const std::filesystem::path diff_path = g_module_dir / L"Dx11FsrBridge.similarity.diff.txt";
    std::ofstream out(diff_path, std::ios::trunc);
    if (!out)
        return;

    const SimilarityStats &on = on_it->second;
    out << "Dx11FsrBridge mode differential report\n";
    out << "note=This compares recorded hotkey windows. It is intended to separate generic render-scale upscaling from FSR_ON-specific features.\n";
    out << "note_rates=Rate-normalized fields should be preferred when recording window durations differ.\n";
    out << "fsr_on_capture_duration_ms=" << similarity_duration_ms(on) << "\n";
    out << "fsr_on_dispatch_count=" << on.dispatch_count << "\n";
    out << "fsr_on_draw_count=" << on.draw_count << "\n";

    const auto write_compare = [&](const char *baseline_label) {
        const auto base_it = g_similarity_archives.find(baseline_label);
        if (base_it == g_similarity_archives.end())
            return;

        const SimilarityStats &base = base_it->second;
        out << "\n[FSR_ON minus " << baseline_label << "]\n";
        out << "baseline_capture_duration_ms=" << similarity_duration_ms(base) << "\n";
        out << "dispatch_delta=" << static_cast<std::int64_t>(on.dispatch_count) - static_cast<std::int64_t>(base.dispatch_count) << "\n";
        out << "draw_delta=" << static_cast<std::int64_t>(on.draw_count) - static_cast<std::int64_t>(base.draw_count) << "\n";
        out << std::fixed << std::setprecision(2);
        out << "dispatch_rate_delta_per_second=" << similarity_rate(on.dispatch_count, on) - similarity_rate(base.dispatch_count, base) << "\n";
        out << "draw_rate_delta_per_second=" << similarity_rate(on.draw_count, on) - similarity_rate(base.draw_count, base) << "\n";
        out << std::defaultfloat;
        out << "lowres_input_delta=" << static_cast<std::int64_t>(on.lowres_input_hits) - static_cast<std::int64_t>(base.lowres_input_hits) << "\n";
        out << "fullres_output_delta=" << static_cast<std::int64_t>(on.fullres_output_hits) - static_cast<std::int64_t>(base.fullres_output_hits) << "\n";
        out << "depth_input_delta=" << static_cast<std::int64_t>(on.depth_input_hits) - static_cast<std::int64_t>(base.depth_input_hits) << "\n";
        out << "motion_input_delta=" << static_cast<std::int64_t>(on.motion_input_hits) - static_cast<std::int64_t>(base.motion_input_hits) << "\n";
        out << "history_read_after_write_delta=" << static_cast<std::int64_t>(on.history_read_after_write_hits) - static_cast<std::int64_t>(base.history_read_after_write_hits) << "\n";
        out << "temporal_chain_delta=" << static_cast<std::int64_t>(on.temporal_chain_hits) - static_cast<std::int64_t>(base.temporal_chain_hits) << "\n";
        out << "cs_more_in_fsr_on=" << positive_delta_entries_string(on.cs_hash_counts, base.cs_hash_counts, 16) << "\n";
        out << "cs_more_in_fsr_on_reflect=" << positive_compute_delta_entries_with_reflection(on.cs_hash_counts, base.cs_hash_counts, 16, false) << "\n";
        out << "cs_2d_post_more_in_fsr_on=" << positive_compute_delta_entries_with_reflection(on.cs_hash_counts, base.cs_hash_counts, 16, true) << "\n";
        out << "ps_more_in_fsr_on=" << positive_delta_entries_string(on.ps_hash_counts, base.ps_hash_counts, 16) << "\n";
        out << "ps_rate_more_in_fsr_on=" << positive_rate_delta_entries_string(on.ps_hash_counts, on, base.ps_hash_counts, base, 20) << "\n";
        out << "ps_post_more_in_fsr_on=" << positive_delta_entries_string(on.ps_post_hash_counts, base.ps_post_hash_counts, 20) << "\n";
        out << "ps_post_rate_more_in_fsr_on=" << positive_rate_delta_entries_string(on.ps_post_hash_counts, on, base.ps_post_hash_counts, base, 20) << "\n";
        out << "lowres_more_in_fsr_on=" << positive_delta_entries_string(on.lowres_candidates, base.lowres_candidates, 12) << "\n";
        out << "fullres_more_in_fsr_on=" << positive_delta_entries_string(on.fullres_candidates, base.fullres_candidates, 12) << "\n";
        out << "depth_more_in_fsr_on=" << positive_delta_entries_string(on.depth_candidates, base.depth_candidates, 12) << "\n";
        out << "motion_more_in_fsr_on=" << positive_delta_entries_string(on.motion_candidates, base.motion_candidates, 12) << "\n";
        out << "history_more_in_fsr_on=" << positive_delta_entries_string(on.resource_read_after_write_counts, base.resource_read_after_write_counts, 12) << "\n";
        out << "cs_2d_post_contexts_more_in_fsr_on=" << positive_delta_entries_string(on.cs_2d_post_contexts, base.cs_2d_post_contexts, 20) << "\n";
        out << "ps_post_contexts_more_in_fsr_on=" << positive_delta_entries_string(on.ps_post_contexts, base.ps_post_contexts, 30) << "\n";
    };

    write_compare("FSR_OFF");
    write_compare("SMAA");
}

void maybe_write_similarity_report_locked()
{
    const ULONGLONG now = GetTickCount64();
    if (g_similarity.last_report_tick != 0 && now - g_similarity.last_report_tick < g_config.similarity_report_interval_ms)
        return;
    g_similarity.last_report_tick = now;
    write_similarity_report_locked();
}

void record_similarity_dispatch(UINT group_x, UINT group_y, UINT group_z)
{
    if (!g_config.enable_similarity_probe)
        return;

    DispatchState snapshot {};
    {
        std::lock_guard lock(g_state_mutex);
        snapshot = g_state;
    }

    std::lock_guard lock(g_similarity_mutex);
    SimilarityStats &stats = g_similarity;
    note_similarity_event(stats);
    stats.dispatch_count++;
    stats.output_width = snapshot.backbuffer_width;
    stats.output_height = snapshot.backbuffer_height;
    if (snapshot.current_cs_hash != 0)
        stats.cs_hash_counts[snapshot.current_cs_hash]++;
    note_2d_post_context(stats, snapshot, group_x, group_y, group_z);

    const std::string writer = "cs=" + hex64(snapshot.current_cs_hash) + " dispatch=" +
        std::to_string(group_x) + "x" + std::to_string(group_y) + "x" + std::to_string(group_z);

    for (const ResourceInfo &srv : snapshot.cs_srvs)
    {
        if (srv.resource_key == 0)
            continue;
        note_resource_read(stats, srv, "cs");
        if (is_lowres_surface(srv, snapshot.backbuffer_width, snapshot.backbuffer_height))
        {
            stats.lowres_input_hits++;
            increment_string_counter(stats.lowres_candidates, resource_signature(srv));
        }
        if (is_depth_like_format(srv.format))
        {
            stats.depth_input_hits++;
            increment_string_counter(stats.depth_candidates, resource_signature(srv));
        }
        if (is_motion_like_format(srv.format) && is_lowres_surface(srv, snapshot.backbuffer_width, snapshot.backbuffer_height))
        {
            stats.motion_input_hits++;
            increment_string_counter(stats.motion_candidates, resource_signature(srv));
        }
    }

    for (const ResourceInfo &uav : snapshot.cs_uavs)
    {
        if (uav.resource_key == 0)
            continue;
        if (is_fullres_surface(uav, snapshot.backbuffer_width, snapshot.backbuffer_height))
        {
            stats.fullres_output_hits++;
            increment_string_counter(stats.fullres_candidates, resource_signature(uav));
        }
        note_resource_write(stats, uav, writer);
    }

    for (const ResourceInfo &rtv : snapshot.rtvs)
    {
        if (rtv.resource_key == 0)
            continue;
        if (is_fullres_surface(rtv, snapshot.backbuffer_width, snapshot.backbuffer_height))
        {
            stats.fullres_output_hits++;
            increment_string_counter(stats.fullres_candidates, resource_signature(rtv));
        }
        note_resource_write(stats, rtv, writer + " rtv");
    }

    if (snapshot.dsv.resource_key != 0)
    {
        stats.depth_input_hits++;
        increment_string_counter(stats.depth_candidates, resource_signature(snapshot.dsv));
    }

    maybe_write_similarity_report_locked();
}

void record_similarity_draw(const char *kind, UINT element_count)
{
    const bool trace_target = g_config.trace_pixel_shader_draws &&
        g_config.trace_pixel_shader_hash != 0 &&
        g_current_ps_hash.load(std::memory_order_relaxed) == g_config.trace_pixel_shader_hash;
    if (!g_config.enable_similarity_probe && !trace_target)
        return;

    DispatchState snapshot {};
    {
        std::lock_guard lock(g_state_mutex);
        snapshot = g_state;
    }

    if (trace_target)
        maybe_write_pixel_shader_trace(snapshot, kind, element_count);

    if (!g_config.enable_similarity_probe)
        return;

    std::lock_guard lock(g_similarity_mutex);
    SimilarityStats &stats = g_similarity;
    note_similarity_event(stats);
    stats.draw_count++;
    stats.output_width = snapshot.backbuffer_width;
    stats.output_height = snapshot.backbuffer_height;
    if (snapshot.current_ps_hash != 0)
        stats.ps_hash_counts[snapshot.current_ps_hash]++;
    note_pixel_shader_post_context(stats, snapshot, kind, element_count);

    const std::string writer = std::string(kind) + " ps=" + hex64(snapshot.current_ps_hash);

    for (const ResourceInfo &srv : snapshot.ps_srvs)
    {
        if (srv.resource_key == 0)
            continue;
        note_resource_read(stats, srv, "ps");
        if (is_lowres_surface(srv, snapshot.backbuffer_width, snapshot.backbuffer_height))
        {
            stats.lowres_input_hits++;
            increment_string_counter(stats.lowres_candidates, resource_signature(srv));
        }
        if (is_depth_like_format(srv.format))
        {
            stats.depth_input_hits++;
            increment_string_counter(stats.depth_candidates, resource_signature(srv));
        }
        if (is_motion_like_format(srv.format) && is_lowres_surface(srv, snapshot.backbuffer_width, snapshot.backbuffer_height))
        {
            stats.motion_input_hits++;
            increment_string_counter(stats.motion_candidates, resource_signature(srv));
        }
    }

    for (const ResourceInfo &rtv : snapshot.rtvs)
    {
        if (rtv.resource_key == 0)
            continue;
        if (is_fullres_surface(rtv, snapshot.backbuffer_width, snapshot.backbuffer_height))
        {
            stats.fullres_output_hits++;
            increment_string_counter(stats.fullres_candidates, resource_signature(rtv));
        }
        note_resource_write(stats, rtv, writer);
    }

    if (snapshot.dsv.resource_key != 0)
    {
        stats.depth_input_hits++;
        increment_string_counter(stats.depth_candidates, resource_signature(snapshot.dsv));
    }

    maybe_write_similarity_report_locked();
}
#endif // similarity 诊断系统（!DX11FSRBRIDGE_RELEASE_RUNTIME）

bool is_relevant_surface(const ResourceInfo &info, std::uint32_t output_width, std::uint32_t output_height)
{
    if (info.width == 0 || info.height == 0 || output_width == 0 || output_height == 0)
        return false;
    if (info.width > output_width || info.height > output_height)
        return false;
    return info.width >= output_width / 4 || info.height >= output_height / 4;
}

void append_resource_list(std::ostringstream &out, const char *label, const auto &resources, std::uint32_t output_width, std::uint32_t output_height)
{
    bool wrote_any = false;
    std::size_t emitted = 0;
    for (std::size_t i = 0; i < resources.size() && emitted < 6; ++i)
    {
        const ResourceInfo &info = resources[i];
        if (!is_relevant_surface(info, output_width, output_height))
            continue;

        if (!wrote_any)
        {
            out << " " << label << "=";
            wrote_any = true;
        }
        else
        {
            out << ",";
        }

        out << i << ":" << info.width << "x" << info.height << "/f" << static_cast<std::uint32_t>(info.format);
        ++emitted;
    }
}

bool should_log_interesting_dispatch(UINT group_x, UINT group_y, UINT group_z)
{
    if (group_z != 1)
        return false;

    std::lock_guard lock(g_state_mutex);
    const std::uint32_t output_width = g_state.backbuffer_width;
    const std::uint32_t output_height = g_state.backbuffer_height;
    if (output_width == 0 || output_height == 0)
        return false;

    for (const ResourceInfo &info : g_state.cs_srvs)
    {
        if (is_relevant_surface(info, output_width, output_height))
            return true;
    }
    for (const ResourceInfo &info : g_state.cs_uavs)
    {
        if (is_relevant_surface(info, output_width, output_height))
            return true;
    }

    return false;
}

void log_interesting_dispatch_details(UINT group_x, UINT group_y, UINT group_z)
{
    std::ostringstream signature;
    std::ostringstream message;
    {
        std::lock_guard lock(g_state_mutex);
        const std::uint64_t shader_identity = g_state.current_cs_hash != 0 ? g_state.current_cs_hash : g_state.current_cs_shader;
        signature << hex64(shader_identity) << "|" << group_x << "x" << group_y << "x" << group_z
                  << "|" << g_state.backbuffer_width << "x" << g_state.backbuffer_height;
        message << "dispatch_detail cs=" << hex64(g_state.current_cs_shader)
                << " cs_hash=" << hex64(g_state.current_cs_hash)
                << " cs_size=" << g_state.current_cs_size
                << " groups=" << group_x << "x" << group_y << "x" << group_z
                << " output=" << g_state.backbuffer_width << "x" << g_state.backbuffer_height;

        append_resource_list(message, "srv", g_state.cs_srvs, g_state.backbuffer_width, g_state.backbuffer_height);
        append_resource_list(message, "uav", g_state.cs_uavs, g_state.backbuffer_width, g_state.backbuffer_height);
        append_resource_list(message, "rtv", g_state.rtvs, g_state.backbuffer_width, g_state.backbuffer_height);
        append_constant_buffer_list(message, "cb", g_state.cs_cbs);

        for (const ResourceInfo &info : g_state.cs_srvs)
        {
            if (is_relevant_surface(info, g_state.backbuffer_width, g_state.backbuffer_height))
                signature << "|s:" << info.width << "x" << info.height << "/" << static_cast<std::uint32_t>(info.format);
        }
        for (const ResourceInfo &info : g_state.cs_uavs)
        {
            if (is_relevant_surface(info, g_state.backbuffer_width, g_state.backbuffer_height))
                signature << "|u:" << info.width << "x" << info.height << "/" << static_cast<std::uint32_t>(info.format);
        }
    }

    bool should_emit = false;
    bool phase_reset = false;
    std::uint32_t phase = 0;
    {
        std::lock_guard lock(g_dispatch_signature_mutex);
        const ULONGLONG now = GetTickCount64();
        if (g_last_interesting_dispatch_tick != 0 && now >= g_last_interesting_dispatch_tick &&
            now - g_last_interesting_dispatch_tick >= g_config.interesting_dispatch_phase_gap_ms)
        {
            g_dispatch_signature_counts.clear();
            ++g_dispatch_phase;
            phase_reset = true;
        }
        g_last_interesting_dispatch_tick = now;
        phase = g_dispatch_phase;

        if (g_dispatch_signature_counts.size() < g_config.interesting_dispatch_log_limit || g_dispatch_signature_counts.contains(signature.str()))
        {
            std::uint32_t &count = g_dispatch_signature_counts[signature.str()];
            if (count < 2)
            {
                ++count;
                should_emit = true;
            }
        }
    }

    if (phase_reset)
        LOG_INFO(blog::cat::core, "dispatch_phase phase=" + std::to_string(phase));

    if (should_emit)
    {
        const std::string prefix = "dispatch_detail";
        std::string text = message.str();
        if (text.starts_with(prefix))
            text.insert(prefix.size(), " phase=" + std::to_string(phase));
        LOG_INFO(blog::cat::core, text);
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
        update_osd_from_dispatch(phase, group_x, group_y, group_z);
#endif
    }
}


// ---------------------------------------------------------------------------
// 日志等级推断（**已废弃**，仅保留供兼容模式参考）
//
// 旧方案按消息内容猜等级：error_terms/info_terms/debug_terms 三张词表，未命中返回 3。
// 这个设计的根本问题是**不可预测**：新增一行日志若没人记得往词表里加，它就会静默消失
// 为此白排查两轮）。现在等级由调用点经 LOG_* 宏显式声明，此函数不再参与过滤。
// 兼容模式下（[Log] compat_prefix=1）由 blog::write_compat_line 负责前缀归类，
// 旧的 log_line_level_compat 已删除（它返回的等级从未被任何路径读取）。
// ---------------------------------------------------------------------------

void log_line(const std::string &line)
{
    if (!g_logging_enabled.load(std::memory_order_relaxed))
        return;
    // ⚠️ 2026-09-23（`[待办 1]` ①）：本文件的 **28 处调用点已全部迁移**到 `LOG_*` 宏
    // （分类按内容显式声明，等级一律保持 INFO —— 改等级会让诊断行在默认阈值下消失）。
    // 因此这里**不再是**"未迁移调用点"的兜底入口，而是**唯一剩下的一个用途**：
    //   `initialize_render_scale_menu(module, &log_line, …)` 把它作为**回调**传给
    //   RenderScaleMenu —— 该模块只有 `void(const std::string&)` 这一种回调形态，
    //   携带不了分类，故仍走本函数。
    //
    // `[Log] compat_prefix=1` 时改走前缀归类路径（hdr_/fsr2_/render_scale_menu 等进对应分类），
    // 就是为这条回调路径服务的。**要移除 `compat_prefix`，必须先改回调签名**
    // （带上 Level/Category）并迁移 `RenderScaleMenu.cpp` 的 18 处调用 —— 属独立一批。
    if (blog::compat_prefix_enabled())
    {
        blog::write_compat_line(line);
        return;
    }
    blog::write(blog::Level::Info, blog::cat::core, line);
}

void reset_log()
{
    // 日志器自带"启动清空/轮转"，这里不再直接截断文件。
    // 保留函数以兼容既有调用点；如需清空请重建日志器。
    if (!g_logging_enabled.load(std::memory_order_relaxed))
        return;
    blog::write(blog::Level::Info, blog::cat::core, "log_reset_requested (由日志器统一管理轮转/清空)");
}

// 焦点区域行——核心状态（INFO 级），用于分隔线/空行/关键信息框（启动/接管结果焦点区）。
void log_focus_line(const std::string &line)
{
    if (!g_logging_enabled.load(std::memory_order_relaxed))
        return;
    blog::write(blog::Level::Info, blog::cat::core, line);
}

// 接管信息焦点框——显卡型号 / 后端 / FFX SDK 路径 / FFX 实际版本 相邻输出，
// 空行 + 分隔线制造明显焦点区域（排版参考：[ffx] Upscaler Version 风格）。
//
// 2026-11-14（焦点块在 ngx 模式下撒谎）：本块只描述 FFX 直连路径，但它的两个调用点
//   （try_fsr2_translation_draw 里"首次派发成功"与"首次失败"两处，用行号会随本文件增删
//   漂移，故只写位置）在 **ngx 模式同样可达** —— ffx12::dispatch() 在 ngx 分支里把结果
//   透传给 ngx::dispatch() 后照样返回 true。实测 backend=ngx 的会话打出：
//     GPU : NVIDIA GeForce RTX 4070 SUPER (vendor=0x10DE)
//     SDK : ...\payload\AMD\amd_fidelityfx_upscaler_dx12.dll
//     FSR : FSR?  [OK]
//   而同一份日志的 ngx_core provider resolved=nvidia_registry 说明真正上屏的是 DLSS。
//   这不是"缺信息"，是**主动误导**：排查者会顺着 AMD SDK 路径查下去。
//   ⇒ ① 先加 BACKEND 行回答"谁在超分"；② ngx 模式下 FFX 两行明确标 unused，
//      不再让"AMD 的 SDK + 未知版本 FSR + [OK]"冒充当前实现。
// ⚠️ 2026-11-14（审查：说法与事实不符，更正）：本改动**对 native 模式也有影响** ——
//   BACKEND 行是**无条件**打印的（不只在 ngx 分支），且 SDK :→FFX SDK :、FSR :→FFX :
//   两个改名同样作用于 native。所以 native 下的块从 3 行变 4 行、两行改了名。
//   原提交信息与文档曾写"native 输出不变"，那是错的。
static void log_focus_block(const char *state)
{
    // 2026-11-14（跨线程读路由摘要）：快照指针 acquire 一次，四个字段都从这一份快照取 ——
    //   ① 同一行里的"型号 + vendor"必然同源，不会出现跨字段混合值（旧写法逐字段读裸全局）；
    //   ② 快照不可变且不释放，故读到的指针在整个块内有效，不需要锁、不需要回收协议；
    //   ③ 这是 draw 路径：只有一次原子读，没有新增 I/O / 拼接 / 计时探针（§二.5）。
    //   快照未发布（nullptr）时保持原行为：型号与 SDK 打 unknown、note 为空。
    const RouteSnapshot *const route = g_route_snapshot.load(std::memory_order_acquire);
    const std::string gpu =
        (route == nullptr || route->gpu_name.empty()) ? std::string("unknown") : route->gpu_name;
    const std::string sdk =
        (route == nullptr || route->sdk_path.empty()) ? std::string("unknown") : route->sdk_path;
    const std::string vendor_label = route != nullptr ? route->vendor_label : std::string();
    // 后端取 ffx12::backend() 的真值（实现在 Ffx12Backend.cpp 的 set_backend/backend 一对），
    // 不按 ini 字面量判 —— Ffx12Backend=auto 时 ini 里写的是 auto，实际落位由型号决定。
    // backend_auto_note 只在"写了 auto 且已落位"时非空（由 record_adapter_info 随快照发布），
    // 直接附上即为 auto 的决策依据，不再造第二套摘要口径。
    const bool ngx_backend = ffx12::backend() == ffx12::BackendKind::Ngx;
    std::string backend_text = ngx_backend ? "ngx" : "native";
    if (route != nullptr && !route->backend_auto_note.empty())
        backend_text += "  (" + route->backend_auto_note + ")";
    log_focus_line("");
    log_focus_line("====================================================");
    log_focus_line("  GPU : " + gpu + " (vendor=" + vendor_label + ")");
    log_focus_line("  BACKEND : " + backend_text);
    // native：FFX 路径就是当前实现，保持原有三行语义不变。
    // ngx：SDK 路径与 FSR 版本与实际上屏实现无关，必须写 unused —— 保留原值等于继续误导。
    if (ngx_backend)
    {
        log_focus_line("  FFX SDK : (unused, backend=ngx)");
        log_focus_line("  FFX : (unused, backend=ngx)");
    }
    else
    {
        log_focus_line("  FFX SDK : " + sdk);
        log_focus_line("  FFX : FSR" + std::string(ffx12::matched_version_name()) +
                       "  [" + state + "]  queue=" + ffx12::queue_type_name());
    }
    log_focus_line("====================================================");
    log_focus_line("");
}

std::string module_path_from_address(void *address)
{
    HMODULE module = nullptr;
    if (address == nullptr || !GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCSTR>(address),
            &module))
    {
        return "unknown";
    }

    char path[MAX_PATH] {};
    const DWORD length = GetModuleFileNameA(module, path, static_cast<DWORD>(std::size(path)));
    return length != 0 ? std::string(path, length) : "unknown";
}

// 2026-12-06：device 创建钩子的作用域 —— 只处理「游戏自己创建」的 device。
//
// 背景：本组件的 vtable 包装依赖全局宿主状态（host / FSR2 实例 / CB0 追踪 / PS 影子表）。
//   对**不是游戏创建**的 device 也整表克隆，等于把这套状态机挂到别人的调用链上 ——
//   而那条链的生命周期与调用约定都不归我们管。实测多出来的调用方是 NVIDIA 的
//   NvCamera64.dll / NvPresent64.dll（后者是驱动级帧生成的呈现模块）。
//
// 判据：黑名单而非白名单 —— 某些启动路径下游戏 device 由中间 DLL 代转创建，白名单会漏接，
//   代价是整桥失效；黑名单漏判的代价只是回到修复前行为（照旧接管）。
// ★ 前置主模块守卫：调用方就是本进程主模块时无条件放行，避免黑名单误伤游戏自己的 device。
static bool caller_is_driver_or_overlay_module(void *caller_address)
{
    if (caller_address == nullptr)
        return false;

    // ① 主模块正向守卫：宁可多接管，不可误跳过。
    HMODULE caller_module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(caller_address), &caller_module) &&
        caller_module != nullptr && caller_module == GetModuleHandleW(nullptr))
    {
        return false;
    }

    // ② 其余按完整路径判定。module_path_from_address 取不到时返回 "unknown"，
    //   它既不含 \DriverStore\ 也不等于任何基名 ⇒ 自然走「不跳过」分支。
    std::string path = module_path_from_address(caller_address);
    if (path == "unknown")
        return false;
    std::transform(path.begin(), path.end(), path.begin(),
                   [](char ch) { return static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); });

    // ③ 驱动存储目录下的一律视为外部（NvCamera64 / NvPresent64 / nvspcap64 …）。
    if (path.find("\\driverstore\\") != std::string::npos)
        return true;

    // ④ 已知覆盖层/采集模块的基名。
    const std::size_t slash = path.find_last_of("\\/");
    const std::string base = (slash == std::string::npos) ? path : path.substr(slash + 1);
    static const char *const kOverlayModules[] = {
        "nvpresent64.dll", "nvcamera64.dll", "nvspcap64.dll", "nvcontainer.exe",
    };
    for (const char *name : kOverlayModules)
    {
        if (base == name)
            return true;
    }
    return false;
}

#if defined(DX11FSRBRIDGE_FG_DXGI_DIAGNOSTICS)
std::string describe_dxgi_swapchain_device(IUnknown *device)
{
    if (device == nullptr)
        return "null";

    std::ostringstream out;
    out << "ptr=" << hex64(reinterpret_cast<std::uintptr_t>(device));

    ID3D12CommandQueue *queue = nullptr;
    if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D12CommandQueue), reinterpret_cast<void **>(&queue))) && queue != nullptr)
    {
        const D3D12_COMMAND_QUEUE_DESC desc = queue->GetDesc();
        ID3D12Device *d3d12_device = nullptr;
        const HRESULT device_hr = queue->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void **>(&d3d12_device));
        out << " kind=d3d12_queue type=" << static_cast<unsigned>(desc.Type)
            << " priority=" << desc.Priority
            << " flags=" << hex32(static_cast<std::uint32_t>(desc.Flags))
            << " node_mask=" << desc.NodeMask
            << " get_device_hr=" << hex32(static_cast<std::uint32_t>(device_hr));
        if (d3d12_device != nullptr)
        {
            const LUID luid = d3d12_device->GetAdapterLuid();
            out << " adapter_luid=" << hex32(static_cast<std::uint32_t>(luid.HighPart))
                << ":" << hex32(luid.LowPart);
            d3d12_device->Release();
        }
        queue->Release();
        return out.str();
    }

    ID3D12Device *d3d12_device = nullptr;
    if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D12Device), reinterpret_cast<void **>(&d3d12_device))) && d3d12_device != nullptr)
    {
        const LUID luid = d3d12_device->GetAdapterLuid();
        out << " kind=d3d12_device adapter_luid=" << hex32(static_cast<std::uint32_t>(luid.HighPart))
            << ":" << hex32(luid.LowPart);
        d3d12_device->Release();
        return out.str();
    }

    ID3D11Device *d3d11_device = nullptr;
    if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D11Device), reinterpret_cast<void **>(&d3d11_device))) && d3d11_device != nullptr)
    {
        out << " kind=d3d11_device feature_level=" << hex32(static_cast<std::uint32_t>(d3d11_device->GetFeatureLevel()))
            << " creation_flags=" << hex32(d3d11_device->GetCreationFlags());
        d3d11_device->Release();
        return out.str();
    }

    return out.str() + " kind=unknown";
}

std::string describe_dxgi_swapchain_desc(const DXGI_SWAP_CHAIN_DESC1 *desc)
{
    if (desc == nullptr)
        return "desc=null";

    std::ostringstream out;
    out << "size=" << desc->Width << "x" << desc->Height
        << " format=" << static_cast<unsigned>(desc->Format)
        << " sample=" << desc->SampleDesc.Count << "/" << desc->SampleDesc.Quality
        << " usage=" << hex32(desc->BufferUsage)
        << " buffers=" << desc->BufferCount
        << " scaling=" << static_cast<unsigned>(desc->Scaling)
        << " swap_effect=" << static_cast<unsigned>(desc->SwapEffect)
        << " alpha=" << static_cast<unsigned>(desc->AlphaMode)
        << " flags=" << hex32(desc->Flags)
        << " stereo=" << (desc->Stereo ? 1 : 0);
    return out.str();
}

std::string describe_dxgi_swapchain_desc(const DXGI_SWAP_CHAIN_DESC *desc)
{
    if (desc == nullptr)
        return "desc=null";

    std::ostringstream out;
    out << "size=" << desc->BufferDesc.Width << "x" << desc->BufferDesc.Height
        << " format=" << static_cast<unsigned>(desc->BufferDesc.Format)
        << " refresh=" << desc->BufferDesc.RefreshRate.Numerator << "/" << desc->BufferDesc.RefreshRate.Denominator
        << " sample=" << desc->SampleDesc.Count << "/" << desc->SampleDesc.Quality
        << " usage=" << hex32(desc->BufferUsage)
        << " buffers=" << desc->BufferCount
        << " windowed=" << (desc->Windowed ? 1 : 0)
        << " swap_effect=" << static_cast<unsigned>(desc->SwapEffect)
        << " flags=" << hex32(desc->Flags)
        << " output_window=" << hex64(reinterpret_cast<std::uintptr_t>(desc->OutputWindow));
    return out.str();
}

std::string describe_dxgi_fullscreen_desc(const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *desc)
{
    if (desc == nullptr)
        return "fullscreen=null";

    std::ostringstream out;
    out << "fullscreen_windowed=" << (desc->Windowed ? 1 : 0)
        << " refresh=" << desc->RefreshRate.Numerator << "/" << desc->RefreshRate.Denominator
        << " scanline=" << static_cast<unsigned>(desc->ScanlineOrdering)
        << " scaling=" << static_cast<unsigned>(desc->Scaling);
    return out.str();
}

std::string describe_dxgi_window(HWND hwnd)
{
    if (hwnd == nullptr)
        return "hwnd=null";

    RECT client {};
    RECT window {};
    GetClientRect(hwnd, &client);
    GetWindowRect(hwnd, &window);
    std::ostringstream out;
    out << "hwnd=" << hex64(reinterpret_cast<std::uintptr_t>(hwnd))
        << " client=" << (client.right - client.left) << "x" << (client.bottom - client.top)
        << " window=" << (window.right - window.left) << "x" << (window.bottom - window.top)
        << " style=" << hex64(static_cast<std::uint64_t>(GetWindowLongPtrW(hwnd, GWL_STYLE)))
        << " exstyle=" << hex64(static_cast<std::uint64_t>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE)));
    return out.str();
}
#endif

const char *dxgi_format_name(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_UNKNOWN: return "UNKNOWN";
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT";
    case DXGI_FORMAT_R16G16B16A16_UNORM: return "R16G16B16A16_UNORM";
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10G10B10A2_UNORM";
    case DXGI_FORMAT_R11G11B10_FLOAT: return "R11G11B10_FLOAT";
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "R8G8B8A8_UNORM_SRGB";
    case DXGI_FORMAT_R16G16_FLOAT: return "R16G16_FLOAT";
    case DXGI_FORMAT_R32_TYPELESS: return "R32_TYPELESS";
    case DXGI_FORMAT_R32_FLOAT: return "R32_FLOAT";
    case DXGI_FORMAT_R32G8X24_TYPELESS: return "R32G8X24_TYPELESS";
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return "D32_FLOAT_S8X24_UINT";
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return "R32_FLOAT_X8X24_TYPELESS";
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT: return "X32_TYPELESS_G8X24_UINT";
    case DXGI_FORMAT_D32_FLOAT: return "D32_FLOAT";
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return "D24_UNORM_S8_UINT";
    case DXGI_FORMAT_D16_UNORM: return "D16_UNORM";
    case DXGI_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return "B8G8R8A8_UNORM_SRGB";
    default: return "OTHER";
    }
}

std::string describe_dxgi_format(DXGI_FORMAT format)
{
    return std::to_string(static_cast<unsigned>(format)) + "/" + dxgi_format_name(format);
}

const char *color_space_name(DXGI_COLOR_SPACE_TYPE color_space)
{
    switch (color_space)
    {
    case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709: return "RGB_FULL_G22_NONE_P709";
    case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709: return "RGB_FULL_G10_NONE_P709";
    case DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709: return "RGB_STUDIO_G22_NONE_P709";
    case DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P2020: return "RGB_STUDIO_G22_NONE_P2020";
    case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020: return "RGB_FULL_G2084_NONE_P2020";
    case DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020: return "RGB_STUDIO_G2084_NONE_P2020";
    case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020: return "RGB_FULL_G22_NONE_P2020";
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_GHLG_TOPLEFT_P2020: return "YCBCR_STUDIO_GHLG_TOPLEFT_P2020";
    case DXGI_COLOR_SPACE_YCBCR_FULL_GHLG_TOPLEFT_P2020: return "YCBCR_FULL_GHLG_TOPLEFT_P2020";
    default: return "OTHER";
    }
}

const char *hdr_metadata_type_name(DXGI_HDR_METADATA_TYPE type)
{
    switch (type)
    {
    case DXGI_HDR_METADATA_TYPE_NONE: return "NONE";
    case DXGI_HDR_METADATA_TYPE_HDR10: return "HDR10";
    default: return "OTHER";
    }
}

DXGI_FORMAT shader_resource_view_format(ID3D11ShaderResourceView *view)
{
    if (view == nullptr)
        return DXGI_FORMAT_UNKNOWN;
    D3D11_SHADER_RESOURCE_VIEW_DESC desc {};
    view->GetDesc(&desc);
    return desc.Format;
}

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
void set_osd_text(const std::wstring &text)
{
    if (!g_config.show_osd)
        return;

    {
        std::lock_guard lock(g_osd_mutex);
        g_osd_text = text;
    }

    HWND window = g_osd_window.load(std::memory_order_acquire);
    if (window != nullptr)
        InvalidateRect(window, nullptr, TRUE);
}

// OSD：显示桥内 FSR 路径的生效状态（用户据此确认当前运行模式与传输，
// 悬浮文本窗口方式呈现，不干涉游戏画面——替代画面内版本标记）。
static void update_osd_sdk234(std::uint64_t count, std::uint32_t rw, std::uint32_t rh,
                              std::uint32_t dw, std::uint32_t dh)
{
    if (!g_config.show_osd)
        return;
    std::wostringstream out;
    out << L"Dx11FsrBridge OSD\n";
    out << L"FSR " << widen_ascii(ffx12::selected_version_name())
        << L" ACTIVE  disp=" << count << L"\n";
    {
        bool on12 = false, gpu_only = false;
        ffx12::interop_capabilities(on12, gpu_only);
        const bool gpu_ready = ffx12::gpu_interop_ready();
        out << L"transport=" << (on12 ? L"d3d11on12" : (gpu_ready ? L"gpu-shared(NT)" : L"cpu-staging"))
            << (gpu_only ? L"  gpu_only" : L"") << L"\n";
    }
    out << L"render=" << rw << L"x" << rh << L"  display=" << dw << L"x" << dh << L"\n";
    set_osd_text(out.str());
}

// OSD 悬浮窗跟随同进程游戏主窗口左上角，并强制置顶。
// 解决无边框/串流（GameViewer）场景独立桌面窗口被游戏画面覆盖的问题。
static void osd_anchor_to_game_window(HWND osd)
{
    if (osd == nullptr)
        return;
    HWND best = nullptr;
    for (HWND w = GetTopWindow(nullptr); w != nullptr; w = GetWindow(w, GW_HWNDNEXT))
    {
        if (!IsWindowVisible(w))
            continue;
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        if (pid != GetCurrentProcessId())
            continue;
        wchar_t cls[64] {};
        GetClassNameW(w, cls, 63);
        if (wcscmp(cls, L"UnityWndClass") == 0)
        {
            best = w;
            break;
        }
        if (best == nullptr)
            best = w;
    }
    if (best == nullptr)
        return;
    RECT r {};
    if (!GetWindowRect(best, &r))
        return;
    SetWindowPos(osd, HWND_TOPMOST, r.left + 12, r.top + 12, 0, 0,
                 SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

LRESULT CALLBACK osd_window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    switch (message)
    {
    case WM_TIMER:
        poll_mode_hotkeys();
        osd_anchor_to_game_window(hwnd);
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    case WM_PAINT:
    {
        PAINTSTRUCT ps {};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rect {};
        GetClientRect(hwnd, &rect);

        HBRUSH background = CreateSolidBrush(RGB(16, 18, 20));
        FillRect(dc, &rect, background);
        DeleteObject(background);

        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(232, 238, 245));
        HFONT font = CreateFontW(
            18, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
            DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
        HFONT old_font = static_cast<HFONT>(SelectObject(dc, font));

        RECT text_rect { 12, 10, rect.right - 12, rect.bottom - 10 };
        std::wstring text;
        {
            std::lock_guard lock(g_osd_mutex);
            text = g_osd_text;
        }
        DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &text_rect, DT_LEFT | DT_TOP | DT_NOPREFIX | DT_WORDBREAK);

        SelectObject(dc, old_font);
        DeleteObject(font);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_DESTROY:
        KillTimer(hwnd, 1);
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }
}

DWORD WINAPI osd_thread_proc(LPVOID)
{
    const wchar_t *class_name = L"Dx11FsrBridgeOsdWindow";
    WNDCLASSEXW wc {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = osd_window_proc;
    wc.hInstance = g_module;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = class_name;
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW,
        class_name,
        L"Dx11FsrBridge OSD",
        WS_POPUP,
        24, 24, 560, 170,
        nullptr,
        nullptr,
        g_module,
        nullptr);

    if (hwnd == nullptr)
    {
        UnregisterClassW(class_name, g_module);
        return 0;
    }

    g_osd_window.store(hwnd, std::memory_order_release);
    SetLayeredWindowAttributes(hwnd, 0, 220, LWA_ALPHA);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    SetTimer(hwnd, 1, 250, nullptr);

    MSG msg {};
    while (g_osd_running && GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_osd_window.store(nullptr, std::memory_order_release);
    if (IsWindow(hwnd))
        DestroyWindow(hwnd);
    UnregisterClassW(class_name, g_module);
    return 0;
}

void start_osd()
{
    if (!g_config.show_osd || g_osd_running)
        return;

    g_osd_running = true;
    g_osd_thread = CreateThread(nullptr, 0, osd_thread_proc, nullptr, 0, nullptr);
    if (g_osd_thread == nullptr)
        g_osd_running = false;
}

void update_osd_from_dispatch(std::uint32_t phase, UINT group_x, UINT group_y, UINT group_z)
{
    if (!g_config.show_osd)
        return;

    const std::vector<std::string> features = build_mode_features_from_state(group_x, group_y, group_z);
    {
        std::lock_guard lock(g_mode_mutex);
        for (const std::string &feature : features)
            add_limited_recent_feature(feature);
        if (g_recording_mode != 0)
        {
            append_features_to_mode_sample_locked(g_recording_mode, features);
            g_mode_status = L"正在记录 " + calibrated_mode_name(g_recording_mode) + L" 样本: " + std::to_wstring(g_mode_samples[g_recording_mode].size());
        }
    }
    poll_mode_hotkeys();
    const ModeMatch match = classify_current_mode();
    std::wstring mode_status;
    int recording_mode = 0;
    {
        std::lock_guard lock(g_mode_mutex);
        mode_status = g_mode_status;
        recording_mode = g_recording_mode;
    }

    std::uint64_t shader_hash = 0;
    std::size_t shader_size = 0;
    std::uint32_t output_width = 0;
    std::uint32_t output_height = 0;
    std::vector<BufferInfo> cbs;
    {
        std::lock_guard lock(g_state_mutex);
        shader_hash = g_state.current_cs_hash;
        shader_size = g_state.current_cs_size;
        output_width = g_state.backbuffer_width;
        output_height = g_state.backbuffer_height;
        for (const BufferInfo &cb : g_state.cs_cbs)
        {
            if (cb.resource_key != 0 && cb.byte_width != 0)
                cbs.push_back(cb);
            if (cbs.size() >= 3)
                break;
        }
    }

    std::wostringstream out;
    out << L"Dx11FsrBridge OSD\n";
    out << L"当前模式: " << match.name << L"    匹配=" << match.score << L"/" << match.total << L"    phase=" << phase << L"\n";
    out << L"输出分辨率: " << output_width << L"x" << output_height
        << L"    dispatch=" << group_x << L"x" << group_y << L"x" << group_z << L"\n";
    out << L"CS: " << widen_ascii(hex64(shader_hash)) << L"    size=" << shader_size << L"\n";
    out << L"CB: ";
    if (cbs.empty())
    {
        out << L"未捕获";
    }
    else
    {
        for (std::size_t i = 0; i < cbs.size(); ++i)
        {
            if (i != 0)
                out << L" | ";
            out << cbs[i].byte_width << L"/" << widen_ascii(hex64(cbs[i].last_update_hash));
        }
    }
    out << L"\n" << mode_status;
    if (recording_mode != 0)
        out << L"    REC=" << calibrated_mode_name(recording_mode);
    out << L"\nF7=FSR2开/停 F8=FSR2关/停 F9=SMAA/停 F10=清空全部";

    set_osd_text(out.str());
}
#endif

void load_config()
{
    const std::filesystem::path config_path = g_module_dir / L"Dx11FsrBridge.ini";
    g_config.enabled = GetPrivateProfileIntW(L"Dx11FsrBridge", L"Enabled", 1, config_path.c_str()) != 0;
    // ⚠️ 2026-09-23（用户要求）：**不再读旧键 `EnableLogging`**。
    // 日志开关改由 `[Log] level` 派生（`level=off` 即关闭），见下方 [Log] 段。
    // 这里只给**保守初值**：在 [Log] 段解析完成前保持开启，避免早期日志被丢。
    g_config.enable_logging = true;
    g_logging_enabled.store(true, std::memory_order_relaxed);
    g_config.dlssg_dxgi_workaround =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"DlssgDxgiWorkaround", -1, config_path.c_str());
    // ---- 【诊断】HDR / 输出路径（native-LDR）/ D3D11On12 / 元数据抓取 整块 ----
    // 归属判定（按"读取点 + 消费者"实证，不按名字猜）：
    //   - `HdrEnvironmentProbe` / `HdrOutputDescProbe` / `HdrCompositeProbe*` 是**只读观测**，
    //     源码注释本身就写着 "never changes the returned display state" ⇒ 纯诊断；
    //   - `HdrSwapchainSpoof` / `HdrSwapchainForce` / `HdrOutputDescSpoof` / `HdrSdrToneMap*` /
    //     `NativeLdr*` / `Dx11On12Swapchain` 是 "HDR / 输出路径" **实验装置**
    //     （伪装 HDR 能力再压回 SDR、改写交换链格式），发布 ini 模板里**一个键都没有**；
    //     发布的 HDR 通路是 `Ffx12Hdr` / `Ffx12PqChain` / `Ffx12NonLinear`，**不在本块内**；
    //     ini 模板头部已把"HDR 与输出路径探针"划归**开发构建专属**；
    //   - `CaptureMetadataOnly` 在读取点之外**没有任何消费者** ⇒ 幻影键 ⇒ 一并排除。
    // ⇒ 整块只在诊断构建里读取；发布构建连键名字符串都不进产物。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    g_config.hdr_swapchain_spoof =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"HdrSwapchainSpoof", 0, config_path.c_str()) != 0;
    g_config.hdr_swapchain_force =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"HdrSwapchainForce", 0, config_path.c_str()) != 0;
    g_config.hdr_environment_probe =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"HdrEnvironmentProbe", 0, config_path.c_str()) != 0;
    g_config.hdr_output_desc_probe =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"HdrOutputDescProbe", 0, config_path.c_str()) != 0;
    g_config.hdr_output_desc_spoof =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"HdrOutputDescSpoof", 0, config_path.c_str()) != 0;
    g_config.native_ldr_swapchain_unorm =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"NativeLdrSwapchainUnorm", 0, config_path.c_str()) != 0;
    g_config.dx11_on12_swapchain =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Dx11On12Swapchain", 0, config_path.c_str()) != 0;
    g_config.native_ldr_final_target_unorm =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"NativeLdrFinalTargetUnorm", 0, config_path.c_str()) != 0;
    g_config.hdr_sdr_tone_map =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"HdrSdrToneMap", 0, config_path.c_str()) != 0;
    g_config.hdr_sdr_tone_map_pq_input =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"HdrSdrToneMapPqInput", 1, config_path.c_str()) != 0;
    g_config.hdr_sdr_tone_map_paper_white = std::clamp<std::uint32_t>(
        static_cast<std::uint32_t>(GetPrivateProfileIntW(
            L"Dx11FsrBridge", L"HdrSdrToneMapPaperWhite", 80, config_path.c_str())),
        1u,
        1000u);
    g_config.hdr_sdr_tone_map_peak = std::clamp<std::uint32_t>(
        static_cast<std::uint32_t>(GetPrivateProfileIntW(
            L"Dx11FsrBridge", L"HdrSdrToneMapPeak", 100, config_path.c_str())),
        1u,
        10000u);
    g_config.hdr_composite_probe =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"HdrCompositeProbe", 0, config_path.c_str()) != 0;
    g_config.hdr_composite_probe_limit = std::clamp<std::uint32_t>(
        static_cast<std::uint32_t>(GetPrivateProfileIntW(
            L"Dx11FsrBridge", L"HdrCompositeProbeLimit", 32, config_path.c_str())),
        1u,
        512u);
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（HDR / native-LDR / D3D11On12）
    // FSR2 输入纹理转储（诊断，默认关）。放在无条件区，避免被下面的 #if 吞掉。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    fsr2dump::configure(config_path.c_str());
    // 2026-12-18（NPC 名牌拖影取证）：注册诊断探针的回调（自己封装 lookup 表与日志）。
    nameplate_probe::configure(
        config_path.c_str(),
        g_module_dir.c_str(),
        [](ID3D11PixelShader *ps) -> nameplate_probe::ShaderLookupInfo
        {
            const ShaderInfo info = lookup_pixel_shader_info(ps);
            return nameplate_probe::ShaderLookupInfo { info.hash, info.bytecode_size };
        },
        [](ID3D11VertexShader *vs) -> nameplate_probe::ShaderLookupInfo
        {
            const ShaderInfo info = lookup_vertex_shader_info(vs);
            return nameplate_probe::ShaderLookupInfo { info.hash, info.bytecode_size };
        },
        [](const std::string &line)
        {
            LOG_INFO(blog::cat::probe, line);
        });
#endif
    // 2026-12-19（自适应负 MipLODBias 与强制各向异性过滤）：刻意置于 EXPERIMENTAL 宏之外，
    // 确保无论构建开关如何，发布/开发构型均严格读取 MipLodBias 与 ForceAnisotropy。
    {
        wchar_t mlb_buf[64] {};
        const DWORD mlb_len = GetPrivateProfileStringW(
            L"Dx11FsrBridge", L"MipLodBias", L"off", mlb_buf,
            static_cast<DWORD>(std::size(mlb_buf)), config_path.c_str());
        const auto mlb_parsed = sampler_mip_bias::parse_mip_lod_bias(
            mlb_buf, static_cast<std::size_t>(mlb_len), std::size(mlb_buf));
        if (!mlb_parsed.ok)
        {
            g_config.sampler_mip_bias_cfg.bias_mode = sampler_mip_bias::BiasMode::Off;
            g_config.sampler_mip_bias_cfg.manual_bias = 0.0f;
            // load_config() 跑在 blog::init() 之前，直接写日志会被丢弃，故写入 pending_warnings 延迟回放。
            g_config.logging.pending_warnings.emplace_back(
                "mip_lod_bias config_warn invalid_value fallback=off");
        }
        else
        {
            g_config.sampler_mip_bias_cfg.bias_mode = mlb_parsed.mode;
            g_config.sampler_mip_bias_cfg.manual_bias = mlb_parsed.manual_bias;
        }
    }
    {
        wchar_t fa_buf[64] {};
        const DWORD fa_len = GetPrivateProfileStringW(
            L"Dx11FsrBridge", L"ForceAnisotropy", L"0", fa_buf,
            static_cast<DWORD>(std::size(fa_buf)), config_path.c_str());
        const auto fa_parsed = sampler_mip_bias::parse_force_anisotropy(
            fa_buf, static_cast<std::size_t>(fa_len), std::size(fa_buf));
        if (!fa_parsed.ok)
        {
            g_config.sampler_mip_bias_cfg.force_anisotropy = 0;
            g_config.logging.pending_warnings.emplace_back(
                "force_anisotropy config_warn invalid_value fallback=0");
        }
        else
        {
            g_config.sampler_mip_bias_cfg.force_anisotropy = fa_parsed.value;
        }
    }
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    // 2026-12-24（路线 A 生产化）：仅 NGX 后端生效，默认 0（关）；置 1 时将 motion/color 共享池升格为 R16G16B16A16_UNORM。
    g_config.ngx_mv_precision_upgrade =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"NgxMvPrecisionUpgrade", 0, config_path.c_str()) != 0;
#endif
#if defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
    // ⚠️ 2026-09-27：ini 键 `EnableFsr2GetProcAddressShim` 的读取点与
    //   `Config::enable_fsr2_get_proc_address_shim` 字段**已删除** —— 它是**幻影键**：
    //   读取点之外没有任何消费者（`fsr2_get_proc_address_shim_query_mask()` 走的是
    //   `DX11FSRBRIDGE_SERVER_DEBUG_RUNTIME` 构建宏，与本 ini 键无关）⇒ 用户设了等于没设。
    g_config.fsr2_translation_mode = static_cast<std::uint32_t>(
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Fsr2TranslationMode", 2, config_path.c_str()));
    g_config.fsr2_mode2_on_demand_state =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Fsr2Mode2OnDemandState", 1, config_path.c_str()) != 0;
    g_config.fsr2_motion_vectors_jittered =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Fsr2MotionVectorsJittered", 0, config_path.c_str()) != 0;
    g_config.fsr2_positive_motion_vector_scale =
        // 2026-08-25（AA 修复，依据游戏 accumulate 反汇编）：游戏原生重投影 = UV − mv_g
        // （mv_g=+sign·4d² 正向、UV 空间）；FSR2 期望 historyUV = UV + scale·mv_sample。
        // 我们的解码 mv_sample = −mv_g（反向），故 scale 必须为 +renderSize（cb scale=+1）
        // → 有效运动 = −mv_g ✓ 与游戏一致。旧默认 0（−renderSize）把运动再翻转回 +mv_g
        // → 历史重投影方向全反 → 运动中历史每帧被拒/错位 → AA 退化为单帧放大（锯齿）。
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Fsr2MotionVectorScaleMode", 1, config_path.c_str()) == 1;
    g_config.fsr2_use_reactive_mask =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Fsr2UseReactiveMask", 1, config_path.c_str()) != 0;
    g_config.fsr2_use_transparency_mask =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Fsr2UseTransparencyMask", 0, config_path.c_str()) != 0;
    g_config.fsr2_jitter_mode = static_cast<std::uint32_t>(
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Fsr2JitterMode", 3, config_path.c_str()));
    // ⚠️ 2026-09-27：ini 键 `Fsr2Hdr10PqColor` 的读取点与字段**已删除**（幻影键：
    //   声明 + 读取点之外无任何消费者）。
    g_config.fsr2_use_native_exposure =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Fsr2UseNativeExposure", 1, config_path.c_str()) != 0;
    // ⚠️ 2026-09-27：ini 键 `Fsr2FastMetadataCopy` 的读取点与字段**已删除**（幻影键同上）。
    g_config.fsr2_compact_linear_output =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Fsr2CompactLinearOutput", 1, config_path.c_str()) != 0;
    g_config.fsr2_lock_color_producer_shader =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Fsr2LockColorProducerShader", 1, config_path.c_str()) != 0;
    g_config.fsr2_reset_on_color_path_change =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Fsr2ResetOnColorPathChange", 1, config_path.c_str()) != 0;
    g_config.block_dx11_on12_upscalers =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"BlockDx11On12Upscalers", 0, config_path.c_str()) != 0;
    g_config.fsr2_family_skip =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Fsr2FamilySkip", 0, config_path.c_str()) != 0;
    g_config.fsr2_family_expire_ms = std::clamp<std::uint32_t>(
        static_cast<std::uint32_t>(GetPrivateProfileIntW(
            L"Dx11FsrBridge", L"Fsr2FamilyExpireMs", 500, config_path.c_str())),
        100u,
        5000u);
    g_config.fsr2_il2cpp_hook =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Fsr2Il2CppHook", 0, config_path.c_str()) != 0;
    g_config.fsr2_il2cpp_skip_render =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Fsr2Il2CppSkipRender", 0, config_path.c_str()) != 0;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    // 【诊断】相机/投影观测钩子（只读抓取游戏侧矩阵用于对照）——
    // 发布的相机参数走**静态 ini 值**（Ffx12CameraNear / Ffx12CameraFar / Ffx12FovScale），
    // 不依赖这三个钩子 ⇒ 归 B 组，只在诊断构建里读取。
    g_config.ffx12_probe_camera =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12ProbeCamera", 0, config_path.c_str()) != 0;
    g_config.ffx12_camera_hook =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12CameraHook", 0, config_path.c_str()) != 0;
    g_config.ffx12_projection_hook =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12ProjectionHook", 0, config_path.c_str()) != 0;
#endif
    // 【正式功能】透明队列抖动修复（TransparentJitter，默认 **1 = 修复生效**）。
    // ⚠️ 键名/段位必须与发布 ini 一致：段必须是 `[Dx11FsrBridge]`（放错段读不到，
    // 本项目踩过），且必须在**生产分支**读取（load_config 无条件执行，不受
    // DX11FSRBRIDGE_RELEASE_RUNTIME 影响）。
    //
    // ⚠️ 2026-09-27：**旧键兼容层已整体删除** —— `JitterFlagProbe` / `JitterFlagForce` /
    // `JitterFlagProbeFrames` / `JitterFlagHotkey` 的读取、旧语义折算（probe && force）、
    // 以及三条迁移告警串（`legacy_transparent_jitter_keys_ignored` /
    // `legacy_transparent_jitter_keys_deprecated` / `removed_transparent_jitter_keys_present`）
    // 全部移除。依据：发布更新方式是**覆盖安装**，不需要为旧版 ini 保留兼容；
    // 留兼容层只会造成"两个键都生效、谁也说不清谁管用"。
    // ⇒ 现在 `TransparentJitter` 是**唯一权威**，四个旧键**彻底不存在**（写了也无任何反应）。
    g_config.transparent_jitter =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"TransparentJitter", 1, config_path.c_str()) != 0;
    const auto read_hex_rva = [&](const wchar_t *key, std::uint32_t fallback) {
        wchar_t buf[32] {};
        GetPrivateProfileStringW(L"Dx11FsrBridge", key, L"", buf, static_cast<DWORD>(std::size(buf)),
                                 config_path.c_str());
        const std::wstring text(buf);
        if (text.empty())
            return fallback;
        try
        {
            return static_cast<std::uint32_t>(std::stoul(text, nullptr, 0));
        }
        catch (...)
        {
            return fallback;
        }
    };
    // 2026-12-16（跨版本语义适配）：默认兜底 RVA 归零，仅保留作显式 ini 手工覆盖口。
    g_config.fsr2_il2cpp_render_rva = read_hex_rva(L"Fsr2Il2CppRenderRva", 0);
    g_config.fsr2_il2cpp_ucb_rva = read_hex_rva(L"Fsr2Il2CppUcbRva", 0);
    g_config.ffx12_camera_rva = read_hex_rva(L"Ffx12CameraRva", 0);
    g_config.ffx12_projection_setter_rva =
        read_hex_rva(L"Ffx12ProjectionSetterRva", 0);
    {
        wchar_t exe_path[MAX_PATH] {};
        if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) > 0)
        {
            std::wstring exe_name = std::filesystem::path(exe_path).filename().wstring();
            for (wchar_t &ch : exe_name)
                ch = static_cast<wchar_t>(towlower(ch));
            if (exe_name.find(L"genshinimpact") != std::wstring::npos ||
                exe_name.find(L"global") != std::wstring::npos)
            {
                g_config.fsr2_il2cpp_render_rva = read_hex_rva(L"Fsr2Il2CppRenderRvaGlobal", 0);
                g_config.fsr2_il2cpp_ucb_rva = read_hex_rva(L"Fsr2Il2CppUcbRvaGlobal", 0);
                g_config.ffx12_camera_rva = read_hex_rva(L"Ffx12CameraRvaGlobal", 0);
            }
        }
    }
    g_config.ffx12 =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12", 0, config_path.c_str()) != 0;
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    g_config.ffx12_probe =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12Probe", 0, config_path.c_str()) != 0;
#endif
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    g_config.optiscaler_bridge_probe =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"OptiScalerBridgeProbe", 0, config_path.c_str()) != 0;
#endif
    g_config.ffx12_jitter_mode = static_cast<std::uint32_t>(
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12JitterMode", 3, config_path.c_str()));
    g_config.ffx12_depth_inverted =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12DepthInverted", 1, config_path.c_str()) != 0;
    g_config.ffx12_decode_motion =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12MotionDecode", 1, config_path.c_str()) != 0;
    g_config.ffx12_jitter_delay =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12JitterDelay", 0, config_path.c_str()) != 0;
    g_config.ffx12_force_reset =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12ForceReset", 0, config_path.c_str()) != 0;
    g_config.ffx12_hdr_input =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12Hdr", 1, config_path.c_str()) != 0;
    g_config.ffx12_auto_exposure =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12AutoExposure", 1, config_path.c_str()) != 0;
    g_config.ffx12_non_linear =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12NonLinear", 1, config_path.c_str()) != 0;
    ffx12::set_use_pq_chain(
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12PqChain", 1, config_path.c_str()) != 0);
    g_config.ffx12_velocity_factor = std::clamp<float>(
        static_cast<float>(GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12VelocityFactor", 50, config_path.c_str())) / 100.0f,
        0.0f, 1.0f);
    {
        wchar_t motion_scale_buf[32] {};
        GetPrivateProfileStringW(L"Dx11FsrBridge", L"Ffx12MotionScale", L"1.0",
                                 motion_scale_buf, static_cast<DWORD>(std::size(motion_scale_buf)),
                                 config_path.c_str());
    g_config.ffx12_motion_scale = std::clamp<float>(
            std::wcstof(motion_scale_buf, nullptr), 0.0f, 4.0f);
    }
    g_config.ffx12_reuse_same_generation =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12ReuseSameGeneration", 0,
                              config_path.c_str()) != 0;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    // 【诊断】`Ffx12OutputMark`：源码注释即"输出标记（诊断：验证画面来源是否 ffx12）"，
    // 且消费点 `ffx12::set_output_mark()` 本身就在 `!RELEASE_RUNTIME` 内
    // ⇒ 发布构建里它连消费者都没有（幻影）⇒ 归 B 组。
    g_config.ffx12_output_mark =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12OutputMark", 0, config_path.c_str()) != 0;
#endif
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    ffx12::set_output_mark(g_config.ffx12_output_mark);
#endif
    {
        wchar_t fov_buf[32] {};
        GetPrivateProfileStringW(L"Dx11FsrBridge", L"Ffx12FovScale", L"1.0", fov_buf,
                                 static_cast<DWORD>(std::size(fov_buf)), config_path.c_str());
        g_config.ffx12_fov_scale = std::clamp<float>(std::wcstof(fov_buf, nullptr), 0.1f, 3.0f);
    }
    {
        wchar_t near_buf[32] {}, far_buf[32] {};
        GetPrivateProfileStringW(L"Dx11FsrBridge", L"Ffx12CameraNear", L"0.25", near_buf,
                                 static_cast<DWORD>(std::size(near_buf)), config_path.c_str());
        GetPrivateProfileStringW(L"Dx11FsrBridge", L"Ffx12CameraFar", L"6000.0", far_buf,
                                 static_cast<DWORD>(std::size(far_buf)), config_path.c_str());
        g_config.ffx12_camera_near = std::clamp<float>(std::wcstof(near_buf, nullptr), 0.001f, 100.0f);
        g_config.ffx12_camera_far = std::clamp<float>(std::wcstof(far_buf, nullptr), 10.0f, 100000.0f);
    }
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    // 键归属（此前两行都写同一个 setter，第一行被第二行覆盖，等于死代码）：
    //   Ffx12DecodeTest       -> g_decode_test（输出标记/解码测试）
    //   Ffx12MotionDecodeTest -> g_motion_decode_test（motion 解码单独测试）
    // 两者是后端里两个独立标志，不要再让其中一个写两次。
    ffx12::set_decode_test(
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12DecodeTest", 0, config_path.c_str()) != 0);
    ffx12::set_motion_decode_test(
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12MotionDecodeTest", 0, config_path.c_str()) != 0);
    ffx12::set_debug_layer(
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12DebugLayer", 0, config_path.c_str()) != 0);
#endif
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    // 【诊断】`Ffx12MotionDeadzone`：已实测**无效**的 motion 死区实验键
    // （审查矩阵：102 轮实测 motion<0.0005UV 归零无效果）⇒ 归 B 组，不再进发布构建。
    ffx12::set_motion_deadzone(
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12MotionDeadzone", 0, config_path.c_str()) != 0);
#endif
    ffx12::set_depth_inverted(g_config.ffx12_depth_inverted);
    ffx12::set_decode_motion(g_config.ffx12_decode_motion);
    ffx12::set_motion_vectors_jittered(g_config.fsr2_motion_vectors_jittered);
    g_config.ffx12_gpu_interop =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12GpuInterop", 1, config_path.c_str()) != 0;
    ffx12::set_gpu_interop(g_config.ffx12_gpu_interop);
    // 异步交叠（async upscale）：默认开启——dispatch 只提交 FFX，Present 前
    // 完成交接，FFX 与游戏后续渲染并行（消除每帧硬停 → GPU 满载）。
    // 设 0 回退旧同步行为（dispatch 内等待+拷贝）。
    ffx12::set_async_upscale(
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12AsyncUpscale", 1, config_path.c_str()) != 0);
    // 2026-12-04（选项 B，Ffx12ComputeQueue，2026-12-19 默认 1）：1 = D3D12_COMMAND_LIST_TYPE_COMPUTE
    // 异步计算队列（创建失败或同步模式下自动回退 DIRECT）；0 = DIRECT。仅异步模式启用。
    // ★ 无条件读取（发布版生效），默认值 1 与 Dx11FsrBridge.package.ini 一致。
    ffx12::set_compute_queue(
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12ComputeQueue", 1, config_path.c_str()) != 0);
    // 2026-12-20（Phase 1 DX11 帧生成前置）：1 = 用共享 BackBuffer 的 D3D12 Flip SwapChain 代理输出，
    // 0（默认）= 原生 D3D11 SwapChain。按 §二.7 与 package.ini / Deploy-Bridge.ps1 同步。
    g_config.ffx12_d3d12_swapchain =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12D3D12SwapChain", 0, config_path.c_str()) != 0;
    // 2026-12-20（Phase 2A DX11 原生帧生成）：1 = 原生接入 FidelityFX Frame Generation（隐含启用
    // D3D12 交换链代理），0（默认）= 关。按 §二.7 与 package.ini / Deploy-Bridge.ps1 同步。
    g_config.ffx12_frame_gen =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12FrameGen", 0, config_path.c_str()) != 0;
    // 2026-12-20（Phase 2B 真 4K HUD-less 抓帧）：仅在 Ffx12FrameGen=1 时生效；1（默认）= 开启，
    // 0 = 关闭（便于单变量 A/B 对比 UI 边缘清晰度与帧率）。
    g_config.ffx12_frame_gen_hudless =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12FrameGenHudless", 1, config_path.c_str()) != 0;
    // 输入颜色零拷贝（2026-11-28，L2 #24② Stage 1）：1 = 游戏颜色纹理直接跨 API 共享、
    // 跳过输入 CopyResource；0（默认）= 完全走既有拷贝路径（与改动前逐字节一致）。
    // 默认值必须与发布 ini（Dx11FsrBridge.package.ini 的 Ffx12ZeroCopy=0）一致。
    // ★ 无条件读取（不放进 #if DIAGNOSTICS）：这是发布版也要生效的键。
    g_config.ffx12_zero_copy =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12ZeroCopy", 0, config_path.c_str()) != 0;
    ffx12::set_zero_copy(g_config.ffx12_zero_copy);
    // 输出零拷贝（2026-11-28，L2 Stage 2）：1 = 让 FFX 的 UAV 直接写游戏自己的输出 RT，
    // 跳过每帧一次 display 分辨率的 D3D11 CopyResource；0（默认）= 完全走既有拷贝路径。
    // 默认值必须与发布 ini（Dx11FsrBridge.package.ini 的 Ffx12ZeroCopyOutput=0）一致。
    // ★ 依赖 Ffx12ZeroCopy=1：厂商门禁与注入判据都只在输入键=1 的块里求值 —— 单开本键
    //   不会有任何注入（语义如此，不是故障；ini 注释同口径）。
    // ★ 无条件读取（不放进 #if DIAGNOSTICS）：这是发布版也要生效的键。
    g_config.ffx12_zero_copy_output =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12ZeroCopyOutput", 0, config_path.c_str()) != 0;
    // 2026-11-28（审核 P1-1）：请求位必须与「钩子会不会装」同源 —— 钩子安装谓词
    // need_create_texture_hook() 依赖输入键，单开输出键时本进程根本不会注入；若请求位仍为 1，
    // 后端会把「本进程不会注入」误读成「请求了但本帧没命中」，默认异步下每帧 reason=async、
    // 非异步下 reason=not_shared ⇒ 白白打出 4 条 zc_out_fallback 并让累计计数一直涨，
    // 与「单开输出键=未请求，不是故障」的口径自相矛盾（§五.1 判据与动作同源）。
    // 故与输入键相与：输入键=0 ⇒ 输出请求位=0 ⇒ 后端 reason 恒 off。
    ffx12::set_zero_copy_output(g_config.ffx12_zero_copy && g_config.ffx12_zero_copy_output);
    ffx12::set_hdr_input(g_config.ffx12_hdr_input);
        // ---- D13 十键读取（SDS §3.13.1）+ 键 11 NgxCrossKeyReuse + 键 12 NgxZeroCopy + 键 13
    //      NgxRefuseUnsupported：紧邻 Ffx12Hdr 的读取点 ----
    // 此处 blog::init() 尚未执行 ⇒ 13 个 setter 只存值、一行日志都不打；
    // 唯一需要输出的是非法值告警，它先进 pending_warnings，由 initialize() 回放。
    //
    // ⚠️ Ffx12Backend 只接受**精确小写**的 auto / native / ngx：不 tolower、不 trim。
    //    缺键（lpDefault=L"auto"，与发布模板一致，见 AGENTS.md §二.7）与显式 auto 等效：
    //    先按 native 落位，等首个适配器信息到手再按型号判（resolve_backend_auto）；
    //    显式 native ⇒ native 且不告警；
    //    显式空值 / NGX / Native / 拼错 ⇒ native + backend_invalid 告警。
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    // ---- 键 1：Ffx12Backend（唯一走 ffx12 命名空间的键——不存在 ngx::set_backend）----
    wchar_t backend_buf[64] {};
    GetPrivateProfileStringW(L"Dx11FsrBridge", L"Ffx12Backend", L"auto",
                             backend_buf, static_cast<DWORD>(std::size(backend_buf)),
                             config_path.c_str());
    const std::wstring backend_value(backend_buf);
    const bool ngx_mode = (backend_value == L"ngx");
    const bool native_mode = (backend_value == L"native");
    const bool auto_mode = (backend_value == L"auto");
    if (!ngx_mode && !native_mode && !auto_mode)
        g_config.logging.pending_warnings.emplace_back(
            "ngx_core backend=native config_warn bits=backend_invalid");
    // auto：此刻还没有适配器信息（设备还没创建），先按 native 落位；
    // 真正的判定发生在 route_from_d3d11_device -> resolve_backend_auto（设备创建 hook 内，
    // 早于 swapchain_hook_needed() 的求值）。
    g_backend_auto_requested = auto_mode;
    ffx12::set_backend(ngx_mode ? ffx12::BackendKind::Ngx : ffx12::BackendKind::Native);

    // ---- 键 2：NgxApplicationId（uint64；0 → 1337，warn 位由 set_ 内部记）----
    wchar_t appid_buf[32] {};
    GetPrivateProfileStringW(L"Dx11FsrBridge", L"NgxApplicationId", L"1337",
                             appid_buf, static_cast<DWORD>(std::size(appid_buf)),
                             config_path.c_str());
    const unsigned long long appid =
        static_cast<unsigned long long>(_wcstoui64(appid_buf, nullptr, 10));
    ngx::set_application_id(appid);
    ngx12::set_application_id(appid);

    // ---- 键 3：NgxFeatureDirs（分号分隔；空 = 自动探测）----
    wchar_t dirs_buf[2048] {};
    GetPrivateProfileStringW(L"Dx11FsrBridge", L"NgxFeatureDirs", L"",
                             dirs_buf, static_cast<DWORD>(std::size(dirs_buf)),
                             config_path.c_str());
    std::vector<std::wstring> ngx_dirs;   // 空 vector = 让 ensure_init 走自动探测
    if (dirs_buf[0] != L'\0')
    {
        const std::wstring all(dirs_buf);
        std::size_t pos = 0;
        while (pos <= all.size())
        {
            const std::size_t sep = all.find(L';', pos);
            const std::size_t end = (sep == std::wstring::npos) ? all.size() : sep;
            if (end > pos) ngx_dirs.emplace_back(all, pos, end - pos);
            if (sep == std::wstring::npos) break;
            pos = sep + 1;
        }
    }
    ngx::set_feature_dirs(ngx_dirs);
    ngx12::set_feature_dirs(ngx_dirs);
#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    for (const std::wstring &d : ngx_dirs)
        ngx_dlssg::add_extra_plugin_dir(d.c_str());
#endif

    // ---- 键 4：NgxHdr（非 PQ 链路径下的手动两态：1 = 强制 HDR / 0 = 强制 SDR；默认 0）----
    // 2026-12-20（同步 5253d08 后的语义）：NgxPqChain=1（默认）在真实 HDR10 交换链（G2084 +
    //   R10G10B10A2）下已自动把 PQ 解码为线性 FP16 并强制开启 IsHDR | AutoExposure（覆盖本键），
    //   SDR 自动旁路。本键现仅在 pq_linear 未激活时生效（手动两态，不跟随游戏状态）；保持默认 0
    //   可避免 SDR 误置 IsHDR（以及 NgxPqChain=0 直喂 PQ 码值时置 IsHDR 引发拖影）。
    // 2026-12-01（两态化）：auto 四级探测链已整段删除；旧配置里的 auto / 空 / 无法识别
    //   一律映射为 0（强制 SDR）并记 config_warn 位 hdr_mode_invalid，原始串随快照打印。
    {
        wchar_t hdr_buf[32] {};
        GetPrivateProfileStringW(L"Dx11FsrBridge", L"NgxHdr", L"0",
                                 hdr_buf, static_cast<DWORD>(std::size(hdr_buf)),
                                 config_path.c_str());
        std::wstring hdr_s(hdr_buf);
        // trim 两侧空白
        const auto b = hdr_s.find_first_not_of(L" \t");
        const auto e = hdr_s.find_last_not_of(L" \t");
        hdr_s = (b == std::wstring::npos) ? std::wstring() : hdr_s.substr(b, e - b + 1);
        for (auto &ch : hdr_s) ch = static_cast<wchar_t>(towlower(ch));
        int hdr_mode = 0;
        bool hdr_invalid = false;
        if (hdr_s == L"1" || hdr_s == L"true" || hdr_s == L"on")
            hdr_mode = 1;
        else if (hdr_s == L"0" || hdr_s == L"false" || hdr_s == L"off")
            hdr_mode = 0;
        else
            hdr_invalid = true;
        ngx::set_hdr_mode(hdr_mode, hdr_s.c_str(), hdr_invalid);
        ngx12::set_hdr_mode(hdr_mode, hdr_s.c_str(), hdr_invalid);
    }

    // ---- 键 5：NgxRenderPreset（P-11：默认 0 = 不设 preset，跟随 NGX 自身规则）----
    // 0 = 六个 preset 参数一个都不设，由 NGX 按性能档自行决定（与 OptiScaler 的
    // RenderPresetForAll=0 同义）。合法值 5..15 可显式指定档位。
    const int ngx_preset =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"NgxRenderPreset", 0, config_path.c_str());
    ngx::set_render_preset(ngx_preset);
    ngx12::set_render_preset(ngx_preset);

    // ---- 键 6：NgxSetFrameTimeDelta（默认 1）----
    const int ngx_dt =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"NgxSetFrameTimeDelta", 1, config_path.c_str());
    ngx::set_frame_time_delta(ngx_dt != 0);
    ngx12::set_frame_time_delta(ngx_dt != 0);

    // ---- 键 7：NgxUseReactiveMask（默认 0）----
    const int ngx_react =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"NgxUseReactiveMask", 0, config_path.c_str());
    ngx::set_use_reactive_mask(ngx_react != 0);
    ngx12::set_use_reactive_mask(ngx_react != 0);

    // ---- 键 7b：NgxDepthScale（2026-11-17 增，PR A / A3；默认 1.0）----
    // 深度提取 CS 的值域归一化倍数（b0.x）。默认 1.0 = 与改动前**逐字节等价**。
    // 此前 NGX 路径把它硬编码成 1.0，而 shader 本体支持相乘、FFX 侧也有 setter ——
    // 只有 NGX 分支没用上。原神 reverse-z、原始值域约 [0, 0.03]，不放大时前后景
    // 在数值上几乎不可分。
    // ⚠️ 要不要非 1.0 必须实机 A/B 决定（关/开各跑一次，看 dlss_depth_extract_skipped
    //    与画面拖影），本键只负责把旋钮接出来，不预设答案。
    {
        wchar_t ds_buf[64] {};
        const DWORD ds_len = GetPrivateProfileStringW(L"Dx11FsrBridge", L"NgxDepthScale", L"1.0", ds_buf,
                                                      static_cast<DWORD>(std::size(ds_buf)), config_path.c_str());
        // 上下界与 ngx::set_depth_scale 内部校验一致（>0 且 <=64），这里不重复 clamp 上限，
        // 由 setter 统一裁决；非法值时它记 depth_scale_invalid 位，告警随 ensure_init 的
        // "ngx_core config_warn bits=…" 一行输出 —— **不是**在这里或 setter 里打，
        // 因为本函数跑在 blog::init() 之前，此刻任何日志都会被丢弃。
        // 2026-12-06：接住 ds_len 并走纯 ASCII + std::from_chars 解析，以拦截尾随垃圾、缓冲区截断、
        // 十六进制及非 C locale 误拒；解析失败时传 0.0f 触发 setter 的 depth_scale_invalid 告警。
        const ngx_config::FloatParseResult ds_parsed =
            ngx_config::parse_ini_decimal_float(ds_buf, static_cast<std::size_t>(ds_len), std::size(ds_buf));
        ngx::set_depth_scale(ds_parsed.ok ? ds_parsed.value : 0.0f);
        ngx12::set_depth_scale(ds_parsed.ok ? ds_parsed.value : 0.0f);
    }

    // ---- 键 8：NgxLogLevel（默认 1；0=全关 1=error 2=info 3=debug）----
    const int ngx_lv =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"NgxLogLevel", 1, config_path.c_str());
    ngx::set_log_level(ngx_lv);
    ngx12::set_log_level(ngx_lv);

    // ---- 键 9：NgxPassthrough（默认 0）----
    const int ngx_pt =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"NgxPassthrough", 0, config_path.c_str());
    ngx::set_passthrough(ngx_pt != 0);
    ngx12::set_passthrough(ngx_pt != 0);

    // ---- 键 10：NgxProvider（2026-11-10 增，B154；默认 auto）----
    // 只接受**精确小写**的 auto / nvidia / external：与 Ffx12Backend 同风格（不 tolower、不 trim）。
    // 其它取值（显式空值 / 拼错 / ngx / NVIDIA）⇒ auto + provider_invalid 告警（位由 setter 记），
    // 因为"拼错"与"故意用默认"在日志里必须能区分开。
    {
        wchar_t provider_buf[32] {};
        GetPrivateProfileStringW(L"Dx11FsrBridge", L"NgxProvider", L"auto",
                                 provider_buf, static_cast<DWORD>(std::size(provider_buf)),
                                 config_path.c_str());
        const std::wstring provider_value(provider_buf);
        int provider_mode = -1;   // -1 = 非法（交给 set_provider_mode 记位并回 auto）
        if (provider_value == L"auto")
            provider_mode = 0;
        else if (provider_value == L"nvidia")
            provider_mode = 1;
        else if (provider_value == L"external")
            provider_mode = 2;
        ngx::set_provider_mode(provider_mode);
        ngx12::set_provider_mode(provider_mode);
    }
    // ---- 键 11：NgxCrossKeyReuse（默认 1）----
    // 1 = instance_key 变化但尺寸/格式全等时复用现有资源池与 feature（消除进出角色界面
    //     ~500ms 卡顿 + 短暂黑屏：根因是 destroy_instance() 的 g_release(feature)，实测 502ms）；
    // 0 = 每次 key 变化都销毁重建，与引入本键之前**逐字节同一条路径**。
    // ★ 语义是 int -> bool 折叠（!= 0），与上面 8 个二分开关一致：非 0 即开。
    const int ngx_ckr =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"NgxCrossKeyReuse", 1, config_path.c_str());
    ngx::set_cross_key_reuse(ngx_ckr != 0);
    ngx12::set_cross_key_reuse(ngx_ckr != 0);

    // ---- 键 12：NgxZeroCopy（2026-11-28 增；**2026-12-07 起默认 1**）----
    // 1 = NGX 的 Color 直接指向游戏的 in.color、Output 直接指向游戏的 in.output_target，
    //     省掉每帧两次整纹理 CopyResource（实机诊断构建实测中位合计 64.7 µs/帧 = 153 fps 下 0.99%，
    //     输入 13.3 µs @1080p / 输出 51.4 µs @4K）；
    // 0 = 与引入本键之前**逐字节同一条路径**（池纹理 + 两次拷贝）。
    // ★ 只在 Ffx12Backend=ngx 且未 passthrough 时可能生效：判据读的是**解析后的**后端
    //   （ffx12::backend()），不是本文件读到的 ini 原文 ⇒ 后端=native 时键=1 也一律退回拷贝。
    // ★ 2026-12-07 改默认值（用户裁决）：此前默认 0，理由是「游戏纹理能不能直接喂 NGX」
    //   （格式/绑定/尺寸/OM 状态全满足）这个前提**尚未实机验证**，而失败形态是静默错图、不是报错。
    //   改为默认 1 后，该前提仍**未经 A/B 验证**（三项未验：发布构建下的 PresentMon 键 0/1 A/B、
    //   AMD/Intel 平台、Ffx12ZeroCopy=1 时的 MiscFlags=0x802 组合）⇒ 上面 64.7 µs/帧 的收益属
    //   **诊断构型旧测量，不能当作本默认值的性能依据**。
    //   出错时的取证与回退：壳侧 `ngx_zero_copy used_in=… reason_in=…` 与 `ngx_zero_copy fail rc=…`
    //   均为 Error 级（默认 NgxLogLevel=1 可见）；判据不满足时纯函数返回 off，必然退回拷贝路径；
    //   若观察到错图，把 ini 的 NgxZeroCopy 显式写 0 即可回到旧路径。
    // ★ 与 Ffx12ZeroCopy 的关系：那个键是**创建期**给游戏纹理注入 SHARED|SHARED_NTHANDLE，
    //   会让本键的 MiscFlags 判据看到 0x802 而不是 0 —— 判据已按该组合放行（不是子集判定，
    //   而是只允许 0 或恰好 0x802），两个键可以同开。
    const int ngx_zc =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"NgxZeroCopy", 1, config_path.c_str());
    ngx::set_zero_copy(ngx_zc != 0);

    // 2026-12-19：NGX 后端的 HDR10 门控 GPU PQ↔FP16 线性链（默认 1，与 Ffx12PqChain 同口径；SDR 自动旁路）。
    const int ngx_pq_chain =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"NgxPqChain", 1, config_path.c_str());
    ngx::set_pq_chain(ngx_pq_chain != 0);
    ngx12::set_pq_chain(ngx_pq_chain != 0);

    // ---- 键 13：NgxRefuseUnsupported（2026-11-29 增；默认 0）----
    // 1 = NGX 初始化**之前**按 GetFeatureRequirements 的答案拒绝「架构不支持 / OS 版本过低」的能力：
    //     这一局不创建超分实例，按既有 fail-open 交回原生上采样（判定在 NgxFeatureGate.h）；
    // 0 = 与引入本键之前**行为等价**（初始化前只观测、不参与判定；键=0 时多两次 bool 判断与短路）。
    // ★ 默认 0（§F 7.4：默认值必须等于改动前行为）：判定所依赖的反向命题「厂商答 raw∈{4,8}
    //   ⇒ Init 必然失败」在现场**零样本**（本机只有一块 RTX 4070、raw 恒为 0，触发条件造不出来）
    //   ⇒ 先以「可开启的实验键」交付，默认不改任何人的行为；待首例「raw∈{4,8} 且 init ok=0」样本
    //   到手后，由**另一次**改动把默认值改为 1（届时须重新审核）。
    // ★ 只在 NGX 编进本产物时读（下面这个 #if 分支内）：#else 分支的产物里没有任何消费者，
    //   读进来只会变成一个「有键名、无行为」的假开关。
    const int ngx_refuse =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"NgxRefuseUnsupported", 0, config_path.c_str());
    ngx::set_refuse_unsupported(ngx_refuse != 0);
    ngx12::set_refuse_unsupported(ngx_refuse != 0);

    // ---- NgxReflex（2026-12-20 增；2026-12-23 默认 on）：NVIDIA Reflex 低延迟（仅 NGX 后端）----
    // 缺键走默认 L"on"（不告警）；显式空值/非法值/超长截断回退 off 并写入 pending_warnings。
    {
        wchar_t reflex_buf[64] {};
        const DWORD reflex_len = GetPrivateProfileStringW(
            L"Dx11FsrBridge", L"NgxReflex", L"on", reflex_buf,
            static_cast<DWORD>(std::size(reflex_buf)), config_path.c_str());
        const bool reflex_truncated =
            static_cast<std::size_t>(reflex_len) >= std::size(reflex_buf) - 1;
        const ngx_reflex::ModeParseResult reflex_parsed = ngx_reflex::parse_mode(
            reflex_buf, static_cast<std::size_t>(reflex_len), std::size(reflex_buf));
        ngx_reflex::set_mode(reflex_parsed.mode);
        if (reflex_parsed.invalid || reflex_truncated)
        {
            // load_config() 跑在 blog::init() 之前，直接写日志会被丢弃，故写入 pending_warnings 延迟回放。
            g_config.logging.pending_warnings.emplace_back(
                "ngx_reflex config_warn reason=mode_invalid raw=" + narrow(reflex_buf));
        }
    }
    ngx_reflex::set_conflict_probe(&optiscaler_reflex_conflict_probe);

    // ---- NgxDlssg（2026-12-20 增；默认 off）：NVIDIA DLSS-G 帧生成（仅 NGX 后端 + NVIDIA RTX）----
    // 2026-12-23：按 Streamline v2.14.16 官方规范放开 MFG（on/1/2x、3x..6x、dynamic、dynamic:<FPS>），
    // 真 MFG 能力与动态倍率统一由运行期 slDLSSGGetState() 探测钳制/回退 2x。
    // 缺键走默认 L"off"（不告警）；显式空值/非法值/超长截断回退 off 并写入 pending_warnings。
    // parse_mode 为纯内联函数（4 构型均可编译）；运行期回调仅在 NGX && DLSSG 双宏下注册。
    {
        wchar_t dlssg_buf[64] {};
        const DWORD dlssg_len = GetPrivateProfileStringW(
            L"Dx11FsrBridge", L"NgxDlssg", L"off", dlssg_buf,
            static_cast<DWORD>(std::size(dlssg_buf)), config_path.c_str());
        const bool dlssg_truncated =
            static_cast<std::size_t>(dlssg_len) >= std::size(dlssg_buf) - 1;
        const ngx_dlssg::ModeParseResult dlssg_parsed = ngx_dlssg::parse_mode(
            dlssg_buf, static_cast<std::size_t>(dlssg_len), std::size(dlssg_buf));
        const bool dlssg_requested = (dlssg_parsed.mode != ngx_dlssg::Mode::Off);
        if (dlssg_parsed.invalid || dlssg_truncated)
        {
            // load_config() 跑在 blog::init() 之前，直接写日志会被丢弃，故写入 pending_warnings 延迟回放。
            g_config.logging.pending_warnings.emplace_back(
                "ngx_dlssg config_warn reason=mode_invalid raw=" + narrow(dlssg_buf));
        }
#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
        g_config.ngx_dlssg_on = dlssg_requested;
        ngx::set_dlssg_shared_input(g_config.ngx_dlssg_on);
        ngx_dlssg::MfgConfig mfg_cfg {};
        mfg_cfg.mode = dlssg_parsed.mode;
        mfg_cfg.num_frames_to_generate = dlssg_parsed.num_frames_to_generate;
        mfg_cfg.dynamic_target_fps = dlssg_parsed.dynamic_target_fps;
        ngx_dlssg::set_mfg_config(mfg_cfg);
        ngx_dlssg::set_pool_exporter(&dlssg_pool_export_adapter, nullptr);
        ngx_dlssg::set_completed_fence_getter(&dlssg_completed_fence_adapter, nullptr);
        ngx_dlssg::set_on_activated_callback(&dlssg_on_activated_adapter);
        ngx_dlssg::set_conflict_probe(&ngx_dlssg_conflict_probe);
        ngx_dlssg::set_log_callback(&dlssg_log_adapter);
        ngx::set_dlssg_pre_overlay_notify(&ngx_dlssg::on_post_dispatch_pre_overlay);
#else
        // 2026-12-20（Stage B，SDS §3.4）：NGX ON 但 DLSS-G 未编入：on 仅告警并保持关闭，
        // 不引用任何 ngx_dlssg:: 运行期符号（避免 LNK2019 与空转共享纹理）。
        g_config.ngx_dlssg_on = false;
        ngx::set_dlssg_shared_input(false);
        if (dlssg_requested)
        {
            g_config.logging.pending_warnings.emplace_back(
                "ngx_dlssg config_warn reason=dlssg_not_compiled");
        }
#endif
    }
#else
    // ---- REQ-08：NGX 未编译进本产物 ----
    // 十三个键里只有 Ffx12Backend 有消费者（后端选择器归 ffx12），其余 12 个 NGX 键在 OFF
    // 构型下没有任何消费者，故不读（键 13 NgxRefuseUnsupported 也不读：#if 分支里才有消费者）。缺键（lpDefault=L"auto"）/ 显式 auto ⇒ 交给
    // resolve_backend_auto 按型号判；显式 native ⇒ 静默 native（不告警）；
    // 精确 ngx 与非法值 ⇒ 强制 Native + 一条固定告警。
    {
        wchar_t backend_buf[64] {};
        GetPrivateProfileStringW(L"Dx11FsrBridge", L"Ffx12Backend", L"auto",
                                 backend_buf, static_cast<DWORD>(std::size(backend_buf)),
                                 config_path.c_str());
        // auto 在本构型下**合法**、不告警：型号判为 RTX 时才有必要提示"想走 ngx 但没编进来"，
        // 而那时才拿得到适配器信息（由 resolve_backend_auto 打这一行）。
        const std::wstring backend_value(backend_buf);
        g_backend_auto_requested = (backend_value == L"auto");
        if (backend_value != L"native" && !g_backend_auto_requested)
            g_config.logging.pending_warnings.emplace_back(
                "ngx_core backend=native config_warn bits=ngx_not_compiled");
        ffx12::set_backend(ffx12::BackendKind::Native);
    }
#endif
    ffx12::set_auto_exposure(g_config.ffx12_auto_exposure);
    ffx12::set_non_linear(g_config.ffx12_non_linear);
    ffx12::set_velocity_factor(g_config.ffx12_velocity_factor);
    // 【正式功能】P1 单实例接管（默认**关** = 全量接管）——段必须是 `[Dx11FsrBridge]`。
    // 它读在诊断守卫之外：这是**功能键**（消费者改变行为），发布构建必须保留。
    // 缺省 0 必须与发布模板一致（Dx11FsrBridge.package.ini）：FFX 后端的共享层已按实例隔离
    // （f9e52b3），全量接管才是分屏场景的正确值；NGX 后端无视本键、一律按 1 处理
    // （见 single_instance_takeover_effective()）。
    g_config.ffx12_single_instance =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12SingleInstance", 0, config_path.c_str()) != 0;
    // 2026-12-18（NPC 名牌拖影根治）：默认 1（开）；置 0 恢复原行为（用于 A/B 对比与故障隔离）。
    g_config.nameplate_overlay_split =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"NameplateOverlaySplit", 1, config_path.c_str()) != 0;
    g_config.nameplate_overlay_hires =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"NameplateOverlayHiRes", 1, config_path.c_str()) != 0;
    {
        wchar_t ows_buf[64] {};
        const DWORD ows_len = GetPrivateProfileStringW(
            L"Dx11FsrBridge", L"OutlineWidthScale", L"1.0", ows_buf,
            static_cast<DWORD>(std::size(ows_buf)), config_path.c_str());
        if (std::wstring_view(ows_buf, static_cast<std::size_t>(ows_len)) == L"auto")
        {
            g_config.outline_width_auto = true;
            g_config.outline_width_scale = 1.0f;
        }
        else
        {
            const ngx_config::FloatParseResult ows_parsed =
                ngx_config::parse_ini_decimal_float(ows_buf, static_cast<std::size_t>(ows_len), std::size(ows_buf));
            if (!ows_parsed.ok || !outline_patcher::is_valid_scale(ows_parsed.value))
            {
                g_config.outline_width_auto = false;
                g_config.outline_width_scale = 1.0f;
                // load_config() 跑在 blog::init() 之前，直接写日志会被丢弃，故写入 pending_warnings 延迟回放。
                g_config.logging.pending_warnings.emplace_back(
                    "outline_width_scale config_warn invalid_value fallback=1.0");
            }
            else
            {
                g_config.outline_width_auto = false;
                g_config.outline_width_scale = ows_parsed.value;
            }
        }
    }
    {
        wchar_t ozs_buf[64] {};
        const DWORD ozs_len = GetPrivateProfileStringW(
            L"Dx11FsrBridge", L"OutlineZOffsetScale", L"auto", ozs_buf,
            static_cast<DWORD>(std::size(ozs_buf)), config_path.c_str());
        if (std::wstring_view(ozs_buf, static_cast<std::size_t>(ozs_len)) == L"auto")
        {
            g_config.outline_z_offset_auto = true;
            g_config.outline_z_offset_scale = 1.0f;
        }
        else
        {
            const ngx_config::FloatParseResult ozs_parsed =
                ngx_config::parse_ini_decimal_float(ozs_buf, static_cast<std::size_t>(ozs_len), std::size(ozs_buf));
            if (!ozs_parsed.ok || !outline_patcher::is_valid_z_offset_scale(ozs_parsed.value))
            {
                g_config.outline_z_offset_auto = true;
                g_config.outline_z_offset_scale = 1.0f;
                // load_config() 跑在 blog::init() 之前，直接写日志会被丢弃，故写入 pending_warnings 延迟回放。
                g_config.logging.pending_warnings.emplace_back(
                    "outline_z_offset_scale config_warn invalid_value fallback=auto");
            }
            else
            {
                g_config.outline_z_offset_auto = false;
                g_config.outline_z_offset_scale = ozs_parsed.value;
            }
        }
    }
    // 2026-12-18（PS5 体积云解锁）：默认 1（开）；置 0 关闭（见 VolumetricCloudUnlock.h）。
    g_config.volumetric_cloud_unlock =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"VolumetricCloudUnlock", 1, config_path.c_str()) != 0;
    // 2026-12-19（4K 1.0 上限解锁独立开关）：默认 1（开）；置 0 关闭（不安装 ApplyRenderScale 钳制解锁补丁）。
    g_config.render_scale_cap_unlock =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"RenderScaleCapUnlock", 1, config_path.c_str()) != 0;
    // 2026-12-19（方案 B）：自定义 9 档；留空或非法时回退默认并写 pending_warnings（不阻断启动）。
    {
        wchar_t scales_buf[256] {};
        GetPrivateProfileStringW(L"Dx11FsrBridge", L"RenderScaleScales", L"", scales_buf,
                                 static_cast<DWORD>(std::size(scales_buf)), config_path.c_str());
        std::wstring scales_raw(scales_buf);
        const auto is_blank = [](const std::wstring &s)
        {
            for (const wchar_t ch : s)
            {
                if (ch != L' ' && ch != L'\t' && ch != L'\r' && ch != L'\n' && ch != 0x3000)
                    return false;
            }
            return true;
        };
        if (is_blank(scales_raw))
        {
            g_config.render_scale_scales = k_default_render_scales;
        }
        else
        {
            std::array<float, 9> parsed_scales {};
            if (parse_render_scale_scales(scales_raw, parsed_scales))
            {
                g_config.render_scale_scales = parsed_scales;
            }
            else
            {
                g_config.render_scale_scales = k_default_render_scales;
                g_config.logging.pending_warnings.push_back(
                    "render_scale_scales_invalid fallback=default raw=" + narrow(scales_raw));
            }
        }
    }
    g_config.ffx12_single_instance_pick = std::clamp<std::uint32_t>(
        static_cast<std::uint32_t>(GetPrivateProfileIntW(
            L"Dx11FsrBridge", L"Ffx12SingleInstancePick", 0, config_path.c_str())),
        0u,
        2u);
    // P2 追加：诊断 + 两个默认关的实验开关（同样是**功能键**，读在诊断守卫之外）。
    g_config.ffx12_single_instance_diag =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12SingleInstanceDiag", 0, config_path.c_str()) != 0;
    g_config.ffx12_single_instance_sticky =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12SingleInstanceSticky", 0, config_path.c_str()) != 0;
    g_config.ffx12_single_instance_hold_ms = std::clamp<std::uint32_t>(
        static_cast<std::uint32_t>(GetPrivateProfileIntW(
            L"Dx11FsrBridge", L"Ffx12SingleInstanceHoldMs", 10000, config_path.c_str())),
        3000u,
        60000u);
    g_config.ffx12_single_instance_strict =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12SingleInstanceStrictMatch", 0, config_path.c_str()) != 0;
    // 后端侧同开关：池重建 / context 重建留痕（默认关；见 Ffx12Backend.h 的说明）
    ffx12::set_instance_diag(g_config.ffx12_single_instance_diag);
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    ffx12::set_dump_frames(static_cast<std::uint32_t>(
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12DumpFrames", 0, config_path.c_str())));
#endif
    {
        wchar_t ver_buf[32] {};
        // 默认请求最高版本前缀（4.x）——provider 的 GET_VERSIONS 按 GPU
        // 能力过滤，降级链 4→3→2 自动兜底；无需按显卡分类强制降级。
        GetPrivateProfileStringW(L"Dx11FsrBridge", L"Ffx12Version", L"ffx12-fsr4.x", ver_buf,
                                 static_cast<DWORD>(std::size(ver_buf)), config_path.c_str());
        ffx12::set_sdk_version(narrow(ver_buf).c_str());
    }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    // 【诊断】像素着色器 dump（把 .cso 落盘）。消费者 `dump_pixel_shader_bytecode` /
    // `dump_vertex_shader_bytecode` 本身都在 `!RELEASE_RUNTIME` 内 ⇒ 归 B 组。
    // 诊断 shader dump 也必须在 RELEASE 分支读取（非 RELEASE 分支的读取不生效）
    g_config.dump_pixel_shaders = GetPrivateProfileIntW(L"Dx11FsrBridge", L"DumpPixelShaders", 0, config_path.c_str()) != 0;
#endif
    // 后端输出读回采样（诊断，默认关）。开启会引入同步 GPU 等待 → 掉帧，仅排查用。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    // 【诊断】`Ffx12ReadbackProbes`：**本项目唯一持续 GPU 同步读回点**
    // （Begin/End + GetData；源码注释即"开启会引入同步 GPU 等待 → 掉帧，仅排查用"）
    // ⇒ 归 B 组，发布构建整块不参与编译。
    g_config.ffx12_readback_probes =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12ReadbackProbes", 0, config_path.c_str()) != 0;
#endif
    // ⚠️ Fsr2FastStateTracking —— 生产构建下**必须读**，且默认开启（=1）。
    //
    // 该键门控的是**状态镜像钩子的整体旁路**，共 11 处：
    //   PSSetShaderResources / PSSetConstantBuffers / OMSetRenderTargets / RSSetViewports
    //   在"已学到目标 PS hash"后**整钩子直接透传**，不再做每调用的资源内省；
    //   PSSetShader 只记一个 hash；inspect_target_upscaler_draw 走廉价预筛。
    //
    // 而它在旧代码里**只在非 RELEASE 分支被读取**（生产构建定义
    // DX11FSRBRIDGE_RELEASE_RUNTIME=1 → 恒为默认 false）→ 这些旁路**从未生效**，
    // 每次资源绑定都执行 read_resource_info（GetResource/GetType/QueryInterface/
    // GetDesc + AddRef/Release）。实测后果（用户报告，9800X3D）：
    //   - 单核占用最高 80%（单线程热点）、GPU 空转（CPU 喂不上）
    //   - 渲染精度 0.2 与 0.5 帧数无差别（瓶颈不在像素吞吐）
    //   - 角色模型精度越高帧数越低（绑定调用数随 draw 数增长）
    // 默认值取 1：这是该开关的设计意图（学到目标后旁路），也是发布配置期望的行为。
    g_config.fsr2_fast_state_tracking =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Fsr2FastStateTracking", 1, config_path.c_str()) != 0;
    // ---- 【诊断束】呈现探针 / 着色器与纹理追踪 / 像素着色器替换 ----
    // 归属判定（读取点 + 消费者）：
    //   - `Ffx12PresentProbe` 只 LOG present 参数与帧间隔（源码注释：仅记录）；
    //   - `TracePixelShaderDraws` + `PixelShaderTraceLimit` + `TargetPixelShaderHash` +
    //     `PixelShaderReplacementMode` + `DumpPixelShaders` 是同一支"目标 PS 追踪/替换"实验
    //     （消费者只写 JSON 追踪流与替换 shader，不参与发布通路）；
    //   - `TraceTextureCreates` + `TextureTrace*`（热键触发的限时纹理创建追踪）同理。
    // ⇒ 整束归 B 组，只在诊断构建里读取。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    // Present 参数/帧间隔诊断（默认关）。仅记录 sync_interval/flags/帧间隔/前台状态。
    g_config.ffx12_present_probe =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12PresentProbe", 0, config_path.c_str()) != 0;
    g_config.trace_pixel_shader_draws =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"TracePixelShaderDraws", 0, config_path.c_str()) != 0;
    // 纹理创建追踪（热键触发的限时追踪）
    g_config.trace_texture_creates =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"TraceTextureCreates", 0, config_path.c_str()) != 0;
    g_config.texture_trace_hotkey = static_cast<std::uint32_t>(
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"TextureTraceHotkey", VK_F11, config_path.c_str()));
    g_config.texture_trace_duration_ms = static_cast<std::uint32_t>(std::max<INT>(
        1, GetPrivateProfileIntW(L"Dx11FsrBridge", L"TextureTraceDurationMs", 10000, config_path.c_str())));
    g_config.texture_trace_limit = static_cast<std::uint32_t>(std::max<INT>(
        1, GetPrivateProfileIntW(L"Dx11FsrBridge", L"TextureTraceLimit", 128, config_path.c_str())));
    // 像素着色器替换（target hash 为 16 进制字符串）
    {
        wchar_t hash_buf[32] {};
        GetPrivateProfileStringW(L"Dx11FsrBridge", L"TargetPixelShaderHash", L"78057A29AF6C2D99", hash_buf,
                                 static_cast<DWORD>(std::size(hash_buf)), config_path.c_str());
        wchar_t *hash_end = nullptr;
        const unsigned long long parsed = std::wcstoull(hash_buf, &hash_end, 16);
        if (hash_end != hash_buf)
            g_config.target_pixel_shader_hash = parsed;
        g_config.pixel_shader_replacement_mode = static_cast<std::uint32_t>(
            GetPrivateProfileIntW(L"Dx11FsrBridge", L"PixelShaderReplacementMode", 0, config_path.c_str()));
    }
    g_config.pixel_shader_trace_limit = static_cast<std::uint32_t>(std::max<INT>(
        1, GetPrivateProfileIntW(L"Dx11FsrBridge", L"PixelShaderTraceLimit", 512, config_path.c_str())));
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（呈现探针 / PS+纹理追踪 / PS 替换）
    // FSR2 锐化：**此前只在非 RELEASE 分支读取**，导致 sdk_in.enable_sharpening 那处
    // "日志撒谎修复"在生产里拿到的永远是默认 0 —— 等于该功能从未生效。
    g_config.fsr2_sharpness_percent = static_cast<std::uint32_t>(std::clamp<INT>(
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Fsr2SharpnessPercent", 0, config_path.c_str()), 0, 100));
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    // ---- 【诊断束】色彩产出者追踪 / 早输出探针（`Fsr2GpuTiming` 整支已按死代码删除）----
    //   - `Fsr2TraceColorProducers`：色彩产出者写历史追踪（F6 手动落盘）；
    //   - `Fsr2EarlyOutputProbe(+Frames)`：早输出探针。
    g_config.fsr2_trace_color_producers =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Fsr2TraceColorProducers", 0, config_path.c_str()) != 0;
    g_config.fsr2_early_output_probe =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Fsr2EarlyOutputProbe", 0, config_path.c_str()) != 0;
    g_config.fsr2_early_output_probe_frames = static_cast<std::uint32_t>(std::max<INT>(
        1, GetPrivateProfileIntW(L"Dx11FsrBridge", L"Fsr2EarlyOutputProbeFrames", 60, config_path.c_str())));
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（色彩产出者追踪 / 早输出探针）
    {
        wchar_t buf[520] {};
        GetPrivateProfileStringW(L"Dx11FsrBridge", L"Ffx12DllPath", L"", buf,
                                 static_cast<DWORD>(std::size(buf)), config_path.c_str());
        g_config.ffx12_dll_path = buf;
        if (g_config.ffx12_dll_path.empty())
            // 默认指向 Bridge 目录自身副本（不再依赖 OptiScaler 目录布局——
            // OptiScaler 更新后其 SDK DLL 移入子目录，外路径失配导致 LoadLibrary 失败 → 黑屏）。
            // 正式版 SDK 统一放上一级 payload\AMD（Bridge 目录只留桥本体）。
            g_config.ffx12_dll_path = g_module_dir.parent_path() / L"AMD" / L"amd_fidelityfx_upscaler_dx12.dll";
        ffx12::set_sdk_dll_path(g_config.ffx12_dll_path.c_str());
    }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    // 【诊断】`Ffx12FailClosed`：源码注释即"禁止回退原生（测试/故障显式暴露）"——
    // 它把 dispatch 失败从"回退原生"改成"直接失败"（=黑屏式故障注入）。
    // 审查文档也把它记为 fail-closed 诊断 ⇒ 归 B 组，发布构建不再读取。
    g_config.ffx12_fail_closed =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12FailClosed", 0, config_path.c_str()) != 0;
#endif
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    // 2026-11-09（PR #12 审查次要项 10）：`NgxPassthrough=1` 与 `Ffx12FailClosed=1` 的
    // **代码级互斥**。AGENTS.md §二.7 要求评估「两个『关闭/接管』语义的开关同时开启
    // 是否互相吞掉」—— 这一对恰好是其中最坏的一种：
    //   ① NgxPassthrough=1 ⇒ ngx::dispatch 在第 0 步就 return false（不超分）；
    //   ② 该 false 传回 ffx12::dispatch ⇒ 走到 draw 钩子的派发失败分支；
    //   ③ Ffx12FailClosed=1 ⇒ 该分支 return true = **吞掉这次 draw 且不产出任何图**。
    //   ⇒ 不超分 + 不回退 + draw 被吞 = **每帧黑屏**（不崩不冻，最难排查的一类）。
    //
    // 处理方向：**强制关掉 Ffx12FailClosed**，而不是关 passthrough。
    //   理由：passthrough 是用户显式要的观测手段（SDS 判据 14 依赖它），关掉它等于
    //   让用户「设了没反应」；而 fail_closed 是**故障注入式诊断**（源码注释即「禁止
    //   回退原生（测试/故障显式暴露）」），它的正确语义本就是「暴露失败」，
    //   不是「制造黑屏」。两者冲突时保留用户的观测意图、放弃故障注入，方向更安全。
    //
    // ★ 位置硬约束：必须在**两个键都读完**之后（NgxPassthrough 在键 9、Ffx12FailClosed
    //   在本块上方）且在任何消费者之前（唯一消费者是 draw 钩子的派发失败分支）。
    // ★ 为什么用 pending_warnings 而不是 LOG_WARN：load_config() 跑在 blog::init() 之前，
    //   此时直接写日志会被丢弃（见本文件 §logging 的说明与 pending_warnings 的回放点）。
    //
    // ★ 为什么用 ngx::passthrough() 而不是就地重读 ini，也不用局部变量 ngx_pt：
    //   · 不重读 ini：一次 GetPrivateProfileIntW 有文件解析开销，且会与键 9 形成
    //     **两个解析点**——两处若哪天改了一处默认值就会静默不一致。
    //   · 不用 ngx_pt：它虽然在同一函数作用域内可见（:4196，`#endif` 不关闭 C++ 作用域），
    //     但 ngx::passthrough() 返回的正是 4198 行 set_passthrough 存进去的那个值，
    //     也就是**下游消费者读到的同一个值** ⇒ 本互斥的判据与消费者同源，
    //     不会出现「互斥按 ini 判、消费者按全局判」的两套口径。
    //
    // ⚠️ 适用范围（如实记录）：`Ffx12FailClosed` 的**读取点**本身在
    //   `#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)` 内 ⇒ 发布构建里
    //   g_config.ffx12_fail_closed 恒为 false，本互斥在发布构建中**永不触发**。
    //   也就是说这对组合只在诊断构建里能凑出来 —— 但它恰恰是诊断构建最容易踩的组合
    //   （排查黑屏时同时开「直通」与「失败关闭」来定位到底哪一段吞了图），必须挡住。
    if (ngx::passthrough() && g_config.ffx12_fail_closed)
    {
        g_config.ffx12_fail_closed = false;
        g_config.logging.pending_warnings.emplace_back(
            "config_mutex key=Ffx12FailClosed forced=0 reason=NgxPassthrough=1 "
            "why=passthrough_plus_failclosed_black_screen");
    }
#endif
    // -----------------------------------------------------------------------
    // 日志配置。新方案：显式等级 + 分类过滤（[Log] 段），不做内容推断。
    // `[Log] level` 是**唯一权威**（缺省 info）。
    //
    // ⚠️ 2026-09-27：旧键存在性探测（`LogLevel` / `Ffx12FullLogging` / `EnableLogging`）
    // 与 `legacy_log_keys_ignored` 迁移告警**已删除** —— 发布更新方式是**覆盖安装**，
    // 不为旧版 ini 保留兼容。旧键现在**彻底不存在**（写了也不会有任何反应，
    // 也不会再污染"已废弃键"的告警噪声）。
    // -----------------------------------------------------------------------
    {
        wchar_t level_text[32] {};
        GetPrivateProfileStringW(L"Log", L"level", L"info", level_text,
                                 static_cast<DWORD>(std::size(level_text)), config_path.c_str());
        blog::Level parsed {};
        if (!blog::parse_level(narrow(level_text).c_str(), parsed))
        {
            // 解析失败也回落 info（而非 TRACE）—— 与"默认 info"一致
            parsed = blog::Level::Info;
            g_config.logging.pending_warnings.push_back(
                std::string("log_level_unparsed value=") + narrow(level_text) + " fallback=info");
        }
        g_config.logging.level = parsed;

        // 日志开关由等级派生：`level=off` 即关闭
        g_config.enable_logging = (parsed != blog::Level::Off);
        g_logging_enabled.store(g_config.enable_logging, std::memory_order_relaxed);

        g_config.logging.to_debugger =
            GetPrivateProfileIntW(L"Log", L"to_debugger", 0, config_path.c_str()) != 0;
        g_config.logging.to_file =
            GetPrivateProfileIntW(L"Log", L"to_file", 1, config_path.c_str()) != 0;
        g_config.logging.truncate_on_start =
            GetPrivateProfileIntW(L"Log", L"truncate_on_start", 1, config_path.c_str()) != 0;
        g_config.logging.compat_prefix_categories =
            GetPrivateProfileIntW(L"Log", L"compat_prefix", 0, config_path.c_str()) != 0;
        g_config.logging.max_file_kb = std::clamp<std::uint32_t>(
            static_cast<std::uint32_t>(
                GetPrivateProfileIntW(L"Log", L"max_file_kb", 16384, config_path.c_str())),
            0u, 4u * 1024u * 1024u);
        g_config.logging.rotate_keep = std::clamp<std::uint32_t>(
            static_cast<std::uint32_t>(
                GetPrivateProfileIntW(L"Log", L"rotate_keep", 2, config_path.c_str())),
            0u, 8u);
        g_config.logging.queue_capacity = std::clamp<std::uint32_t>(
            static_cast<std::uint32_t>(
                GetPrivateProfileIntW(L"Log", L"queue_capacity", 8192, config_path.c_str())),
            1024u, 262144u);
        // 定期 flush 间隔（ms）。默认 500；**0 = 关闭**（回退到旧行为），非 0 钳到 [200, 10000]。
        //
        // ⚠️ 三条都不能省（实现差异见下方三条注释）：
        //  ① `0` 必须在钳制**之前**短路 —— 若写成 `clamp(v, 200, 10000)`，用户写 0 会被
        //     静默夹成 200，于是"关掉定期 flush"的回退路径与负对照判据**同时失效**，
        //     而现象是"看着已关闭、其实每 200ms 还在 flush"，没有任何报错。
        //  ② 不用 GetPrivateProfileIntW：它对无法解析的值返回 0（实测：`abc` ⇒ 0），
        //     而 0 在本键里**是有语义的值** ⇒ 手滑写错会被静默解读成"关闭本功能"。
        //     改用 GetPrivateProfileStringW + 严格解析，解析失败回落 500 并走既有
        //     pending_warnings 范式（同型先例 log_level_unparsed）。
        //  ③ 用 wcstoul 而不是 std::stoul：本文件在**发布构建里没有 /EHsc**（见 CMakeLists），
        //     stoul 抛出的 std::invalid_argument 会直接 terminate —— 一个手写的 ini 值就能
        //     把游戏打死。wcstoul 不抛异常。
        //
        // 语义分界（**推算，未实测**；下列分界由解析规则直接推得，不是实测结论）：
        //   · 键缺失              ⇒ 静默 500（ini 里不写这个键是合法的，发布模板会写）
        //   · 纯十进制、0         ⇒ 0（关闭）
        //   · 纯十进制、1..199    ⇒ 200
        //   · 纯十进制、200..10000 ⇒ 原值
        //   · 纯十进制、10001..999999999 ⇒ 10000（格式正确、仅超范围 ⇒ 钳制而非回落；
        //     这里是"能确信读全了"的超范围，所以钳制。>9 位则是"可能没读全"，见下）
        //   · 纯十进制、>9 位（含被缓冲截断的前缀）⇒ 500 +
        //     `log_flush_interval_too_long` 告警（见下）
        //   · 其它（空/符号/abc/x10/尾随垃圾）⇒ 500 + `log_flush_interval_unparsed` 告警
        //
        // ⚠️ 为什么 >9 位不按"钳到 10000"处理：本键合法值最多 5 位（10000）。9 位以上
        //   只可能是手滑或刻意塞长串，而且**无法区分它是写太长还是被缓冲截断** ——
        //   截断后的前缀可能整段是 '0'（如 66 个 '0' + "500"：缓冲只留前 63 个字符，
        //   恰好全是 '0'，无需真的读到第 66 位就足以判坏），照用会静默把间隔改成 0
        //   = 关闭本功能。宁可告警 + 回落，也不猜。
        {
            // 哨兵用不可能出现在 ini 里的控制字符：区分"键缺失"（正常，静默用默认）与
            // "键存在但值为空"（写了没填，属手滑，值得告警）。两者若都用默认值判定，
            // 空值要么被静默吞掉、要么把"没写这个键"也一起报警。
            const wchar_t *const k_missing = L"\x01";
            wchar_t flush_text[64] {};
            GetPrivateProfileStringW(L"Log", L"flush_interval_ms", k_missing, flush_text,
                                     static_cast<DWORD>(std::size(flush_text)), config_path.c_str());
            const std::wstring flush_value(flush_text);
            // 超长值检测 —— **不能**用"返回值是否达到缓冲上限"来判断：
            // GetPrivateProfileStringW 返回值是"已复制的字符数"，而"恰好 63 字符"与
            // "≥64 字符被截断到 63"两种情况**返回同一个 63**（已实测：63/64 字符的值
            // 在 64 缓冲下都返回 63），二者无法区分 ⇒ 会把合法值误判成超长。
            // 改用位数上限：本键合法值只有 0..10000（最多 5 位），任何 9 位以上的数字
            // 都不可能是有效输入，按解析失败处理即可。这样判断不依赖缓冲大小。
            // 不检测的后果（原缺陷）：超长但数字合法的写法会被截成前缀数字后**照用**，
            // 既不告警也不回落 —— 用户改了值却不知道没生效。
            constexpr std::size_t k_max_ini_digits = 9;
            const bool flush_too_long = (flush_value.size() > k_max_ini_digits);
            std::uint32_t parsed_interval = 500;
            if (flush_value != k_missing)
            {
                // 只接受纯十进制数字：空串、"abc"、"500ms"、"0x10"、"-1"、" 500" 一律算解析失败。
                // （wcstoul 会接受符号与前导空白，故先用字符集把这类输入挡掉，再交给它做数值转换。）
                const bool all_digits =
                    !flush_value.empty() &&
                    std::all_of(flush_value.begin(), flush_value.end(),
                                [](wchar_t c) { return c >= L'0' && c <= L'9'; });
                if (!all_digits || flush_too_long)
                {
                    // 归因按**成因**而不是按条件优先级：一个"又长又非纯数字"的值（如 20 个
                    // 'x'）真正的成因是内容非法，不是长度 —— 报 too_long 会把人引到
                    // "写短一点就好了"的错误方向。故内容非法优先。
                    g_config.logging.pending_warnings.push_back(
                        std::string(!all_digits ? "log_flush_interval_unparsed value="
                                                : "log_flush_interval_too_long value=") +
                        narrow(flush_value) + " fallback=500");
                }
                else
                {
                    wchar_t *end = nullptr;
                    const unsigned long raw = std::wcstoul(flush_value.c_str(), &end, 10);
                    // 走到这里的值必然 ≤9 位纯数字（更长的在上面的 flush_too_long 就拦下了），
                    // 而 9 位十进制最大 999999999，不会溢出 unsigned long ⇒ wcstoul 的
                    // ERANGE 分支在此**已不可达**（历史上 32 位缓冲时可能触发，现由位数判据覆盖）。
                    // 与 10001 同样按上限钳制，而不是当成垃圾值回落默认。
                    parsed_interval = static_cast<std::uint32_t>(raw > 10000ul ? 10000ul : raw);
                }
            }
            // 0 = 关闭，原样保留；非 0 才钳制。
            g_config.logging.flush_interval_ms =
                (parsed_interval == 0) ? 0u : std::clamp<std::uint32_t>(parsed_interval, 200u, 10000u);
        }

        // 分类覆盖：[Log.Categories] 段，每行 category=level
        wchar_t section[4096] {};
        const DWORD section_len = GetPrivateProfileSectionW(
            L"Log.Categories", section, static_cast<DWORD>(std::size(section)), config_path.c_str());
        g_config.logging.categories.clear();
        // 不按 section_len 迭代：缓冲区不足时 GetPrivateProfileSectionW 返回 nSize-2，
        // 按该值推进可能踩到未写入区域。直接以双 NUL 结尾为准，天然不会越界。
        for (const wchar_t *cursor = section; *cursor != L'\0';)
        {
            const std::wstring row(cursor);
            cursor += row.size() + 1;
            if (row.empty())
                continue;
            const std::size_t eq = row.find(L'=');
            if (eq == std::wstring::npos || eq == 0)
                continue;
            const std::wstring key = row.substr(0, eq);
            const std::wstring value = row.substr(eq + 1);
            blog::Level cat_level {};
            if (blog::parse_level(narrow(value).c_str(), cat_level))
                g_config.logging.categories.emplace_back(narrow(key), cat_level);
        }
        // 段被缓冲区截断时必须显式暴露：否则表现为"某个分类覆盖静默不生效"。
        if (section_len >= static_cast<DWORD>(std::size(section)) - 2)
        {
            g_config.logging.pending_warnings.push_back("log_categories_section_truncated buffer=" +
                std::to_string(std::size(section)) + " parsed=" +
                std::to_string(g_config.logging.categories.size()));
        }
        // 旧字段（已无任何读取点）：按**新等级**回填，避免留下过期值。
        g_bridge_log_level =
            (parsed == blog::Level::Trace) ? 3 :
            (parsed == blog::Level::Debug) ? 2 :
            (parsed == blog::Level::Off || parsed == blog::Level::Error) ? 0 : 1;
    }

    // 渲染精度 hook 总开关（**正式版必须在此读取**——非正式版分支另有一份同样的读取，
    // 只写一边会让该开关在正式版静默失效；历史上 trace 键正是这样失效过）。
    g_config.render_scale_menu =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"RenderScaleMenu", 1, config_path.c_str()) != 0;
#endif
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    g_config.show_osd = GetPrivateProfileIntW(L"Dx11FsrBridge", L"ShowOSD", 0, config_path.c_str()) != 0;
#endif
    g_config.ffx12_feature_fallback =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"Ffx12FeatureFallback", 1, config_path.c_str()) != 0;
    // ⚠️ 2026-09-27：ini 键 `AssumePhaseOrder` 的读取点与字段**已删除**，同时删除其
    //   唯一（死）消费者 `mode_name_for_phase()` —— 该函数全仓没有任何调用点，
    //   读到的值不改变任何行为（幻影键）。
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    g_config.enable_similarity_probe = GetPrivateProfileIntW(L"Dx11FsrBridge", L"EnableSimilarityProbe", 0, config_path.c_str()) != 0;
    g_config.reset_similarity_on_recording = GetPrivateProfileIntW(L"Dx11FsrBridge", L"ResetSimilarityOnRecording", 1, config_path.c_str()) != 0;
#endif
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    // 【诊断束】候选上限 + 有趣 dispatch 的日志节流参数。
    //   - `CandidateLimitPerFrame`：唯一消费者是 `maybe_track_fsr2_color_candidate`
    //     （每帧候选记录上限），消费者本身与色彩产出者追踪同属诊断观测；
    //   - `InterestingDispatch*`：只控制"有趣 dispatch"日志的条数与相位间隔 ⇒ 日志节流参数。
    g_config.candidate_limit_per_frame = static_cast<std::uint32_t>(GetPrivateProfileIntW(L"Dx11FsrBridge", L"CandidateLimitPerFrame", 64, config_path.c_str()));
    g_config.interesting_dispatch_log_limit = static_cast<std::uint32_t>(GetPrivateProfileIntW(L"Dx11FsrBridge", L"InterestingDispatchLogLimit", 256, config_path.c_str()));
    g_config.interesting_dispatch_phase_gap_ms = static_cast<std::uint32_t>(GetPrivateProfileIntW(L"Dx11FsrBridge", L"InterestingDispatchPhaseGapMs", 1500, config_path.c_str()));
#endif
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    g_config.similarity_report_interval_ms = static_cast<std::uint32_t>(GetPrivateProfileIntW(L"Dx11FsrBridge", L"SimilarityReportIntervalMs", 2000, config_path.c_str()));
#endif
    wchar_t label_buffer[128] {};
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    GetPrivateProfileStringW(L"Dx11FsrBridge", L"RunLabel", L"", label_buffer, static_cast<DWORD>(std::size(label_buffer)), config_path.c_str());
    g_config.run_label = label_buffer;
#endif

    // 【诊断】分段性能探针（默认关）。⚠️ 三个键只在这里读一次（配置读取本身
    // 就是被怀疑的对象之一：`GetPrivateProfile*` 是文件/注册表 IO，
    // **绝不允许出现在每帧路径上** —— 本探针会把它计数并证明它不在热路径）。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    g_config.perf_probe =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"PerfProbe", 0, config_path.c_str()) != 0;
    g_config.perf_probe_interval_ms = static_cast<std::uint32_t>(
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"PerfProbeIntervalMs", 1000, config_path.c_str()));
    g_config.perf_probe_draw_sample = static_cast<std::uint32_t>(
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"PerfProbeDrawSample", 32, config_path.c_str()));
#endif

    // 【正式功能】入口级过滤（B109）——**段必须是 `[Dx11FsrBridge]`**（放错段读不到，
    // 本项目踩过这个坑）。⚠️ 它与 `PerfProbe` 总开关**无关**：探针关着它照样生效
    // （保险的告警行也照样会打出来 —— 它走的是无条件注入的 sink）。
    //
    // `DrawEntryFilter=1`（默认）= 在调用入口用 `element_count == 3` 早退；
    // `=0` = 关闭，一切走原路径（保险触发后用户也可以手动关）。
    g_config.draw_entry_filter =
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"DrawEntryFilter", 1, config_path.c_str()) != 0;
    // canary 抽样步长（保险的探针，见 PerfProbe.h）：0 = 不放行；1 = 全部放行；N = 每 N 个 1 个。
    g_config.draw_entry_filter_canary = static_cast<std::uint32_t>(
        GetPrivateProfileIntW(L"Dx11FsrBridge", L"DrawEntryFilterCanary", 64, config_path.c_str()));
}

bool process_matches()
{
    if (!g_config.enabled)
        return false;
    if (g_config.target_process_id != 0 && GetCurrentProcessId() != g_config.target_process_id)
        return false;
    if (!g_config.target_process_name.empty())
    {
        std::wstring current = current_process_name();
        if (_wcsicmp(current.c_str(), g_config.target_process_name.c_str()) != 0)
            return false;
    }
    return true;
}

bool read_resource_info(ID3D11View *view, const wchar_t *kind, ResourceInfo &out_info); // 定义见下（cached 版本在其后调用）

// 从 ID3D11Resource 填充"资源级"字段（2026-09-19：消除两套实现的重复）。
//
// `read_resource_info`（视图入口）与 `read_resource_info_from_resource`（资源入口）
// 此前各写了一份 Texture2D 的 GetDesc + 字段填充，后者是前者的**真子集**：
//   - 共有：resource_key / width / height / format
//   - 仅视图版：bind_flags / misc_flags / view_format
// 抽成本函数后两边共用同一段填充逻辑，避免将来只改一处导致字段不一致。
bool fill_resource_info_from_texture2d(ID3D11Resource *resource, ResourceInfo &out_info)
{
    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    resource->GetType(&dimension);
    if (dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return false;

    ID3D11Texture2D *texture = nullptr;
    if (FAILED(resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&texture))) ||
        texture == nullptr)
        return false;

    D3D11_TEXTURE2D_DESC desc {};
    texture->GetDesc(&desc);
    out_info.resource_key = reinterpret_cast<std::uint64_t>(resource);
    out_info.width = desc.Width;
    out_info.height = desc.Height;
    out_info.format = desc.Format;
    out_info.bind_flags = desc.BindFlags;
    out_info.misc_flags = desc.MiscFlags;
    texture->Release();
    return true;
}

bool read_resource_info(ID3D11View *view, const wchar_t *kind, ResourceInfo &out_info)
{
    out_info = {};
    if (view == nullptr)
        return false;

    ID3D11Resource *resource = nullptr;
    view->GetResource(&resource);
    if (resource == nullptr)
        return false;

    if (!fill_resource_info_from_texture2d(resource, out_info))
    {
        resource->Release();
        return false;
    }

    ID3D11ShaderResourceView *srv = nullptr;
    if (SUCCEEDED(view->QueryInterface(__uuidof(ID3D11ShaderResourceView), reinterpret_cast<void **>(&srv))) && srv != nullptr)
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC view_desc {};
        srv->GetDesc(&view_desc);
        out_info.view_format = view_desc.Format;
        srv->Release();
    }
    else
    {
        ID3D11RenderTargetView *rtv = nullptr;
        if (SUCCEEDED(view->QueryInterface(__uuidof(ID3D11RenderTargetView), reinterpret_cast<void **>(&rtv))) && rtv != nullptr)
        {
            D3D11_RENDER_TARGET_VIEW_DESC view_desc {};
            rtv->GetDesc(&view_desc);
            out_info.view_format = view_desc.Format;
            rtv->Release();
        }
    }
    resource->Release();
    return true;
}

bool read_resource_info_from_resource(ID3D11Resource *resource, const wchar_t *kind, ResourceInfo &out_info)
{
    out_info = {};
    if (resource == nullptr)
        return false;
    // 注意：本函数**有意**只填资源级字段，不填 view_format（调用方给的是资源而非视图）。
    // 共享助手会顺带填 bind_flags/misc_flags —— 对本函数的调用方是无害的增量信息。
    return fill_resource_info_from_texture2d(resource, out_info);
}

// SEH 保护读取：渲染线程 draw 时视图可能被游戏释放（竞态）——无效视图
// GetDesc/QueryInterface 崩溃 → 捕获返回 false（info 空——识别跳过，不崩溃）
bool safe_read_resource_info(ID3D11View *view, const wchar_t *kind, ResourceInfo &out_info)
{
    if (view == nullptr)
        return false;
    __try
    {
        return read_resource_info(view, kind, out_info);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        out_info = {};
        return false;
    }
}

// 【诊断】B106：`safe_read_resource_info` 的"内省路径"包装 —— 顺带记工作量
// （`perf_probe::note_view_read`，用于回答"优化到底少读了多少个视图"）。
//
// 等价性：相对 `safe_read_resource_info` 只多做**一次计数器自增**（探针关时是一个可预测的
// 空分支），读取的视图、SEH 保护、返回语义**一字未改**；空指针一次也不计
// （`safe_read_resource_info` 对空指针直接返回 false，不做任何 COM 调用）。
bool safe_read_resource_info_counted(ID3D11View *view, const wchar_t *kind, ResourceInfo &out_info)
{
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    if (view != nullptr)
        perf_probe::note_view_read();
#endif
    return safe_read_resource_info(view, kind, out_info);
}

#if defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
std::uint32_t format_bytes_per_pixel(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
        return 8;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        return 16;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        return 8;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
        return 4;
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
        return 2;
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
        return 1;
    default:
        return 0;
    }
}

bool dump_fsr2_input_texture(
    ID3D11DeviceContext *context,
    ID3D11ShaderResourceView *view,
    UINT slot,
    const std::wstring &file_stem = {})
{
    if (context == nullptr || view == nullptr)
        return false;

    D3D11_SHADER_RESOURCE_VIEW_DESC view_desc {};
    view->GetDesc(&view_desc);
    if (view_desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
    {
        LOG_DEBUG(blog::cat::upscale, "fsr2_input_dump_unsupported slot=" + std::to_string(slot) +
            " view_dimension=" + std::to_string(static_cast<std::uint32_t>(view_desc.ViewDimension)));
        return false;
    }

    ID3D11Resource *resource = nullptr;
    view->GetResource(&resource);
    if (resource == nullptr)
        return false;

    ID3D11Texture2D *texture = nullptr;
    const HRESULT query_result = resource->QueryInterface(
        __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&texture));
    resource->Release();
    if (FAILED(query_result) || texture == nullptr)
        return false;

    D3D11_TEXTURE2D_DESC source_desc {};
    texture->GetDesc(&source_desc);
    const UINT source_mip = view_desc.Texture2D.MostDetailedMip;
    const std::uint32_t width = std::max(1u, source_desc.Width >> source_mip);
    const std::uint32_t height = std::max(1u, source_desc.Height >> source_mip);
    const std::uint32_t bytes_per_pixel = format_bytes_per_pixel(source_desc.Format);
    if (bytes_per_pixel == 0 || source_desc.SampleDesc.Count != 1)
    {
        LOG_DEBUG(blog::cat::upscale, "fsr2_input_dump_unsupported slot=" + std::to_string(slot) +
            " resource_format=" + std::to_string(static_cast<std::uint32_t>(source_desc.Format)) +
            " view_format=" + std::to_string(static_cast<std::uint32_t>(view_desc.Format)) +
            " samples=" + std::to_string(source_desc.SampleDesc.Count));
        texture->Release();
        return false;
    }

    D3D11_TEXTURE2D_DESC staging_desc {};
    staging_desc.Width = width;
    staging_desc.Height = height;
    staging_desc.MipLevels = 1;
    staging_desc.ArraySize = 1;
    staging_desc.Format = source_desc.Format;
    staging_desc.SampleDesc.Count = 1;
    staging_desc.Usage = D3D11_USAGE_STAGING;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ID3D11Device *device = nullptr;
    context->GetDevice(&device);
    ID3D11Texture2D *staging = nullptr;
    HRESULT result = device != nullptr ? device->CreateTexture2D(&staging_desc, nullptr, &staging) : E_POINTER;
    if (device != nullptr)
        device->Release();
    if (FAILED(result) || staging == nullptr)
    {
        LOG_DEBUG(blog::cat::upscale, "fsr2_input_dump_create_failed slot=" + std::to_string(slot) +
            " hr=" + std::to_string(static_cast<long>(result)));
        texture->Release();
        return false;
    }

    const UINT source_subresource = D3D11CalcSubresource(source_mip, 0, source_desc.MipLevels);
    context->CopySubresourceRegion(staging, 0, 0, 0, 0, texture, source_subresource, nullptr);
    texture->Release();

    D3D11_MAPPED_SUBRESOURCE mapped {};
    result = context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(result))
    {
        LOG_DEBUG(blog::cat::upscale, "fsr2_input_dump_map_failed slot=" + std::to_string(slot) +
            " hr=" + std::to_string(static_cast<long>(result)));
        staging->Release();
        return false;
    }

    const std::filesystem::path dump_dir = g_module_dir / L"Dx11FsrBridge.inputs";
    std::error_code directory_error;
    std::filesystem::create_directories(dump_dir, directory_error);
    const std::wstring output_stem = file_stem.empty()
        ? L"t" + std::to_wstring(slot)
        : file_stem;
    const std::filesystem::path raw_path = dump_dir / (output_stem + L".raw");
    std::ofstream raw(raw_path, std::ios::binary | std::ios::trunc);
    const std::size_t row_bytes = static_cast<std::size_t>(width) * bytes_per_pixel;
    if (raw)
    {
        for (std::uint32_t y = 0; y < height; ++y)
        {
            const auto *row = static_cast<const std::uint8_t *>(mapped.pData) +
                static_cast<std::size_t>(y) * mapped.RowPitch;
            raw.write(reinterpret_cast<const char *>(row), row_bytes);
        }
    }
    context->Unmap(staging, 0);
    staging->Release();

    const std::filesystem::path json_path = dump_dir / (output_stem + L".json");
    std::ofstream metadata(json_path, std::ios::trunc);
    if (metadata)
    {
        metadata << "{\"name\":\"" << narrow(output_stem) << "\""
            << ",\"slot\":" << slot
            << ",\"width\":" << width
            << ",\"height\":" << height
            << ",\"resource_format\":" << static_cast<std::uint32_t>(source_desc.Format)
            << ",\"view_format\":" << static_cast<std::uint32_t>(view_desc.Format)
            << ",\"bytes_per_pixel\":" << bytes_per_pixel
            << ",\"row_bytes\":" << row_bytes << "}";
    }

    LOG_DEBUG(blog::cat::upscale, "fsr2_input_dumped slot=" + std::to_string(slot) +
        " name=" + narrow(output_stem) +
        " size=" + std::to_string(width) + "x" + std::to_string(height) +
        " resource_format=" + std::to_string(static_cast<std::uint32_t>(source_desc.Format)) +
        " view_format=" + std::to_string(static_cast<std::uint32_t>(view_desc.Format)) +
        " bytes_per_pixel=" + std::to_string(bytes_per_pixel));
    return raw.good();
}

bool dump_fsr2_render_target_texture(
    ID3D11DeviceContext *context,
    ID3D11RenderTargetView *render_target,
    UINT slot,
    const std::wstring &file_stem = {})
{
    if (context == nullptr || render_target == nullptr)
        return false;

    D3D11_RENDER_TARGET_VIEW_DESC render_target_desc {};
    render_target->GetDesc(&render_target_desc);
    if (render_target_desc.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D)
    {
        LOG_DEBUG(blog::cat::upscale, "fsr2_output_dump_unsupported slot=" + std::to_string(slot) +
            " view_dimension=" +
            std::to_string(static_cast<std::uint32_t>(render_target_desc.ViewDimension)));
        return false;
    }

    ID3D11Resource *resource = nullptr;
    render_target->GetResource(&resource);
    if (resource == nullptr)
        return false;

    ID3D11Texture2D *texture = nullptr;
    const HRESULT query_result = resource->QueryInterface(
        __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&texture));
    resource->Release();
    if (FAILED(query_result) || texture == nullptr)
        return false;

    D3D11_TEXTURE2D_DESC texture_desc {};
    texture->GetDesc(&texture_desc);
    D3D11_SHADER_RESOURCE_VIEW_DESC shader_resource_desc {};
    shader_resource_desc.Format = render_target_desc.Format;
    shader_resource_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    shader_resource_desc.Texture2D.MostDetailedMip = render_target_desc.Texture2D.MipSlice;
    shader_resource_desc.Texture2D.MipLevels = 1;

    ID3D11Device *device = nullptr;
    context->GetDevice(&device);
    ID3D11ShaderResourceView *view = nullptr;
    const HRESULT create_result = device != nullptr
        ? device->CreateShaderResourceView(texture, &shader_resource_desc, &view)
        : E_POINTER;
    if (device != nullptr)
        device->Release();
    texture->Release();
    if (FAILED(create_result) || view == nullptr)
    {
        LOG_DEBUG(blog::cat::upscale, "fsr2_output_dump_view_failed slot=" + std::to_string(slot) +
            " hr=" + std::to_string(static_cast<long>(create_result)));
        return false;
    }

    const bool dumped = dump_fsr2_input_texture(context, view, slot, file_stem);
    view->Release();
    return dumped;
}

bool write_fsr2_constant_buffer_dump(
    const std::uint8_t *data,
    std::size_t size,
    std::uint64_t resource_key,
    const char *source)
{
    const std::filesystem::path dump_dir = g_module_dir / L"Dx11FsrBridge.inputs";
    std::error_code directory_error;
    std::filesystem::create_directories(dump_dir, directory_error);

    const std::filesystem::path raw_path = dump_dir / L"cb0.raw";
    std::ofstream raw(raw_path, std::ios::binary | std::ios::trunc);
    if (raw)
        raw.write(reinterpret_cast<const char *>(data), static_cast<std::streamsize>(size));

    const std::filesystem::path json_path = dump_dir / L"cb0.json";
    std::ofstream metadata(json_path, std::ios::trunc);
    if (metadata)
    {
        metadata << "{\"byte_count\":" << size
            << ",\"float_count\":" << size / sizeof(float)
            << ",\"source\":\"" << source << "\"}";
    }

    LOG_DEBUG(blog::cat::upscale, "fsr2_input_dumped_cb0 bytes=" + std::to_string(size) +
        " resource=" + hex64(resource_key) + " source=" + source);
    return raw.good();
}

bool dump_fsr2_constant_buffer(std::uint64_t resource_key)
{
    const std::vector<std::uint8_t> snapshot = lookup_buffer_snapshot(resource_key);
    if (snapshot.empty())
    {
        LOG_DEBUG(blog::cat::upscale, "fsr2_input_dump_cb0_missing resource=" + hex64(resource_key));
        return false;
    }
    return write_fsr2_constant_buffer_dump(
        snapshot.data(), snapshot.size(), resource_key, "cpu_snapshot");
}

bool dump_fsr2_bound_constant_buffer(
    ID3D11DeviceContext *context,
    ID3D11Buffer *constant_buffer)
{
    if (context == nullptr || constant_buffer == nullptr)
        return false;

    D3D11_BUFFER_DESC source_desc {};
    constant_buffer->GetDesc(&source_desc);

    D3D11_BUFFER_DESC staging_desc {};
    staging_desc.ByteWidth = source_desc.ByteWidth;
    staging_desc.Usage = D3D11_USAGE_STAGING;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ID3D11Device *device = nullptr;
    context->GetDevice(&device);
    ID3D11Buffer *staging = nullptr;
    HRESULT result = device != nullptr ? device->CreateBuffer(&staging_desc, nullptr, &staging) : E_POINTER;
    if (device != nullptr)
        device->Release();
    if (FAILED(result) || staging == nullptr)
    {
        LOG_DEBUG(blog::cat::upscale, "fsr2_input_dump_cb0_create_failed bytes=" + std::to_string(source_desc.ByteWidth) +
            " hr=" + std::to_string(static_cast<long>(result)));
        return false;
    }

    context->CopyResource(staging, constant_buffer);
    D3D11_MAPPED_SUBRESOURCE mapped {};
    result = context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(result))
    {
        LOG_DEBUG(blog::cat::upscale, "fsr2_input_dump_cb0_map_failed bytes=" + std::to_string(source_desc.ByteWidth) +
            " hr=" + std::to_string(static_cast<long>(result)));
        staging->Release();
        return false;
    }

    const std::uint64_t resource_key = reinterpret_cast<std::uint64_t>(constant_buffer);
    const bool dumped = write_fsr2_constant_buffer_dump(
        static_cast<const std::uint8_t *>(mapped.pData),
        source_desc.ByteWidth,
        resource_key,
        "gpu_readback");
    context->Unmap(staging, 0);
    staging->Release();
    return dumped;
}

void maybe_dump_color_candidate_inputs(ID3D11DeviceContext *context, UINT element_count)
{
    if (context == nullptr || element_count != 3 || (GetAsyncKeyState(VK_F6) & 0x8000) == 0)
    {
        return;
    }
    const std::optional<Fsr2DynamicColorTarget> target = match_fsr2_dynamic_color_producer();
    if (!target ||
        g_fsr2_candidate_producer_output_resource.load(std::memory_order_acquire) != target->resource_key ||
        g_fsr2_color_candidate_dumped.exchange(true, std::memory_order_relaxed))
    {
        return;
    }

    std::array<ID3D11ShaderResourceView *, 7> views {};
    context->PSGetShaderResources(0, static_cast<UINT>(views.size()), views.data());
    ResourceInfo candidate_color {};
    read_resource_info(views[0], L"fsr2_color_candidate", candidate_color);
    if (views[0] != nullptr)
    {
        views[0]->AddRef();
        std::lock_guard lock(g_fsr2_candidate_color_view_mutex);
        if (g_fsr2_candidate_color_view != nullptr)
            g_fsr2_candidate_color_view->Release();
        g_fsr2_candidate_color_view = views[0];
    }
    for (UINT slot = 0; slot < views.size(); ++slot)
    {
        dump_fsr2_input_texture(context, views[slot], slot);
        if (views[slot] != nullptr)
            views[slot]->Release();
    }

    ID3D11Buffer *constant_buffer = nullptr;
    context->PSGetConstantBuffers(0, 1, &constant_buffer);
    if (constant_buffer != nullptr)
    {
        if (!dump_fsr2_bound_constant_buffer(context, constant_buffer))
        {
            const BufferInfo info = lookup_buffer_info(constant_buffer);
            dump_fsr2_constant_buffer(info.resource_key);
        }
        constant_buffer->Release();
    }
    else
    {
        LOG_DEBUG(blog::cat::upscale, "fsr2_input_dump_cb0_unbound");
    }
    g_fsr2_candidate_color_resource.store(candidate_color.resource_key, std::memory_order_relaxed);
    g_fsr2_candidate_sequence.store(g_color_source_sequence.load(std::memory_order_relaxed), std::memory_order_relaxed);
    g_fsr2_same_frame_capture_pending.store(true, std::memory_order_release);
    g_fsr2_early_output_probe_frames_remaining.store(
        g_config.fsr2_early_output_probe ? g_config.fsr2_early_output_probe_frames : 0,
        std::memory_order_release);
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    maybe_dump_color_source_history(context, candidate_color.resource_key);
#endif
    LOG_DEBUG(blog::cat::upscale, "fsr2_color_candidate_dumped shader=" +
        hex64(g_current_ps_hash.load(std::memory_order_relaxed)) +
        " output=" + hex64(target->resource_key));
}
#endif

template <typename ViewType>
void update_view_array(std::array<ResourceInfo, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> &target, UINT start_slot, UINT count, ViewType *const *views, const wchar_t *kind)
{
    for (UINT i = 0; i < count && (start_slot + i) < target.size(); ++i)
    {
        ResourceInfo info {};
        if (views != nullptr)
            read_resource_info(views[i], kind, info);
        target[start_slot + i] = info;
    }
}

void update_uav_array(std::array<ResourceInfo, D3D11_1_UAV_SLOT_COUNT> &target, UINT start_slot, UINT count, ID3D11UnorderedAccessView *const *views)
{
    for (UINT i = 0; i < count && (start_slot + i) < target.size(); ++i)
    {
        ResourceInfo info {};
        if (views != nullptr)
            read_resource_info(views[i], L"uav", info);
        target[start_slot + i] = info;
    }
}

// ---- 遗留 OptiScaler 候选桥路径（frames.jsonl 记录，诊断；正式版不编译）----
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
void write_candidate_packet(const OptiScalerBridgePacket &packet, UINT group_x, UINT group_y, UINT group_z)
{
    std::ofstream out(g_frames_path, std::ios::app);
    out << "{";
    out << "\"frame\":" << packet.frame_index << ",";
    out << "\"path\":\"" << narrow(packet.path) << "\",";
    out << "\"dispatch\":[" << group_x << "," << group_y << "," << group_z << "],";
    out << "\"render_size\":[" << packet.render_width << "," << packet.render_height << "],";
    out << "\"output_size\":[" << packet.output_width << "," << packet.output_height << "],";
    out << "\"compute_shader\":\"" << hex64(packet.compute_shader) << "\",";
    out << "\"color\":{\"w\":" << packet.color.width << ",\"h\":" << packet.color.height << ",\"fmt\":" << static_cast<std::uint32_t>(packet.color.format) << "},";
    out << "\"motion\":{\"w\":" << packet.motion.width << ",\"h\":" << packet.motion.height << ",\"fmt\":" << static_cast<std::uint32_t>(packet.motion.format) << "},";
    out << "\"depth\":{\"w\":" << packet.depth.width << ",\"h\":" << packet.depth.height << ",\"fmt\":" << static_cast<std::uint32_t>(packet.depth.format) << "},";
    out << "\"output\":{\"w\":" << packet.output.width << ",\"h\":" << packet.output.height << ",\"fmt\":" << static_cast<std::uint32_t>(packet.output.format) << "}";
    out << "}\n";
}

std::optional<OptiScalerBridgePacket> build_dispatch_candidate(UINT group_x, UINT group_y, UINT group_z)
{
    if (!g_config.optiscaler_bridge_probe)
        return std::nullopt;
    std::lock_guard lock(g_state_mutex);

    if (g_state.candidate_count >= g_config.candidate_limit_per_frame)
        return std::nullopt;
    if (g_state.backbuffer_width == 0 || g_state.backbuffer_height == 0)
        return std::nullopt;

    OptiScalerBridgePacket packet {};
    packet.frame_index = g_state.frame_index;
    packet.output_width = g_state.backbuffer_width;
    packet.output_height = g_state.backbuffer_height;
    packet.compute_shader = g_state.current_cs_shader;
    packet.compute_shader_hash = g_state.current_cs_hash;

    for (const ResourceInfo &uav : g_state.cs_uavs)
    {
        if (uav.width == g_state.backbuffer_width && uav.height == g_state.backbuffer_height)
        {
            packet.output = uav;
            break;
        }
    }

    for (const ResourceInfo &srv : g_state.cs_srvs)
    {
        if (srv.width == 0 || srv.height == 0)
            continue;
        if (packet.render_width == 0 && srv.width <= g_state.backbuffer_width && srv.height <= g_state.backbuffer_height)
        {
            packet.render_width = srv.width;
            packet.render_height = srv.height;
            packet.color = srv;
            continue;
        }

        const auto fmt = static_cast<std::uint32_t>(srv.format);
        if (packet.motion.width == 0 && (fmt == DXGI_FORMAT_R8G8_UNORM || fmt == DXGI_FORMAT_R16G16_FLOAT))
        {
            packet.motion = srv;
            continue;
        }

        if (packet.depth.width == 0 && (fmt == DXGI_FORMAT_R32_FLOAT || fmt == DXGI_FORMAT_R24_UNORM_X8_TYPELESS || fmt == DXGI_FORMAT_R16_UNORM))
            packet.depth = srv;
    }

    if (packet.output.width == 0 || packet.color.width == 0)
        return std::nullopt;
    if (packet.output.width == packet.color.width && packet.output.height == packet.color.height)
        return std::nullopt;

    g_state.candidate_count++;
    write_candidate_packet(packet, group_x, group_y, group_z);
    return packet;
}
#endif // OptiScaler 候选桥探测

// IAT 打补丁过程中被跳过的次数（2026-09-22）。
//
// 为什么需要这个计数：原实现遇到任何异常都只是静默 `return false`，
// 于是"有多少模块没能打上钩子"完全不可见 —— 这次实机崩溃能定位，
// 靠的还是 TextureLoader 的 VEH 恰好记录了栈，纯属侥幸。
// 计数会并入 `iat_scan` 汇总行，让失败变得可观测。
//
// ⚠️ 2026-09-22（第二次实机）：必须**按原因拆分**。实测到
// `patch_skipped=1` 而 `iat_write_fault` 未打印 —— 说明那一次是
// "写之前就被守卫拦下"，不是"写失败"。合成一个计数无法区分这两种
// 截然不同的情况，也就无法定案。故拆成三个：
//   not_writable —— `VirtualProtect` 后 `VirtualQuery` 仍报不可写（写前拦下）
//   write_fault  —— 写动作本身触发 ACCESS_VIOLATION（`__try` 内接住）
//   exception    —— 其它异常冒泡到 `hook_iat` 外层 `__except`
std::atomic<std::size_t> g_iat_skip_not_writable{0};
std::atomic<std::size_t> g_iat_skip_write_fault{0};
std::atomic<std::size_t> g_iat_skip_exception{0};

std::size_t iat_skip_total()
{
    return g_iat_skip_not_writable.load(std::memory_order_relaxed) +
           g_iat_skip_write_fault.load(std::memory_order_relaxed) +
           g_iat_skip_exception.load(std::memory_order_relaxed);
}

// 取包含 rva 的节（有效范围取 VirtualSize 与 SizeOfRawData 的较大者）。
// 找不到返回 nullptr。
//
// 为什么需要（2026-09-22 实机崩溃）：原实现只用 `SizeOfImage` 给 thunk 遍历
// 做上界，而 IAT（.idata）通常只占几百字节~几 KB。上界过宽意味着
// `thunk_index` 可以越出真实 IAT 节、落进后续节，然后对那里执行写操作。
const IMAGE_SECTION_HEADER *find_section_for_rva(const IMAGE_NT_HEADERS *nt, std::size_t rva)
{
    // 节表紧跟可选头：Signature(4) + FileHeader(20) + SizeOfOptionalHeader。
    // 用 SizeOfOptionalHeader 而不是 sizeof(IMAGE_OPTIONAL_HEADER64)，
    // 这样即便遇到可选头长度异常的模块也能算对节表起点。
    const auto *section = reinterpret_cast<const IMAGE_SECTION_HEADER *>(
        reinterpret_cast<const std::uint8_t *>(nt) + 4 + sizeof(IMAGE_FILE_HEADER) +
        nt->FileHeader.SizeOfOptionalHeader);
    const std::size_t count = nt->FileHeader.NumberOfSections;
    for (std::size_t i = 0; i < count; ++i)
    {
        const std::size_t start = section[i].VirtualAddress;
        const std::size_t size = std::max<std::size_t>(section[i].Misc.VirtualSize,
                                                       section[i].SizeOfRawData);
        if (size != 0 && rva >= start && rva < start + size)
            return &section[i];
    }
    return nullptr;
}

std::size_t section_end_rva(const IMAGE_SECTION_HEADER *section)
{
    return static_cast<std::size_t>(section->VirtualAddress) +
           std::max<std::size_t>(section->Misc.VirtualSize, section->SizeOfRawData);
}

// 记录一次 IAT 补丁跳过（2026-09-22 建，2026-09-23 扩）。
//
// 为什么需要：实测到 `VirtualProtect` 返回 TRUE、`VirtualQuery` 也报告页面可写，
// 但对同一地址的写仍然 ACCESS_VIOLATION。机制在用户态无法定论，
// 所以把**现场**记下来（模块名 + VirtualQuery 的真实字段 + 错误码）。
//
// ⚠️ 2026-09-23：**两条跳过路径都要记**。此前只有"写失败"会记，
// 而"写前被守卫拦下"（`not_writable`）只计数不记模块名 ——
// 于是看到 `not_writable=10` 时**无法知道跳过了哪些模块**，
// 也就无法判断是否丢掉了我们真正需要的钩子（例如会加载 d3d11 的那个模块）。
// 这是"静默失败"的另一种形态，必须一并消除。
// 只记前若干次，避免刷屏。
void log_iat_skip(const char *reason, HMODULE module, const void *slot, std::size_t index, DWORD detail)
{
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) >= 16)
        return;

    char module_name[MAX_PATH] = {};
    GetModuleFileNameA(module, module_name, static_cast<DWORD>(std::size(module_name)));

    MEMORY_BASIC_INFORMATION mbi{};
    const SIZE_T got = VirtualQuery(slot, &mbi, sizeof(mbi));
    const bool valid = got == sizeof(mbi);

    char buf[512];
    std::snprintf(buf, sizeof(buf),
        "iat_skip reason=%s module=%s index=%zu addr=%p vq=%zu state=0x%lX protect=0x%lX alloc=0x%lX type=0x%lX detail=%lu",
        reason,
        module_name[0] != '\0' ? module_name : "?",
        index,
        slot,
        static_cast<std::size_t>(got),
        static_cast<unsigned long>(valid ? mbi.State : 0),
        static_cast<unsigned long>(valid ? mbi.Protect : 0),
        static_cast<unsigned long>(valid ? mbi.AllocationProtect : 0),
        static_cast<unsigned long>(valid ? mbi.Type : 0),
        static_cast<unsigned long>(detail));
    LOG_INFO(blog::cat::core, buf);
}

bool hook_iat_unchecked(HMODULE module, const char *import_name, const char *function_name, void *replacement, void **original)
{
    const auto *base = reinterpret_cast<const std::uint8_t *>(module);
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0)
        return false;

    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return false;

    // ⚠️ 2026-09-22（实机崩溃）：必须确认是 **64 位** PE 才能继续。
    //
    // 本函数用 `IMAGE_NT_HEADERS`（= 64 位布局）解析，而
    // `enumerate_process_modules()` 用的是
    // `TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32` —— 在 **64 位进程**里
    // `TH32CS_SNAPMODULE32` 会把 **32 位模块也列进来**（MSDN 明载）。
    //
    // 32 位 PE 被按 64 位布局解析时：
    //   - `SizeOfImage` 偏移恰好相同（+56）→ `image_size` 是对的，所以
    //     下面的 `>= image_size` 检查**不会**拦住它；
    //   - 但 **`DataDirectory` 偏移不同**（32 位 @96 / 64 位 @112）→
    //     读到的其实是 32 位模块的 `DataDirectory[3]`（EXCEPTION，即 `.pdata`）。
    // 结果是**把异常表当成导入表遍历**，进而对任意 RVA 执行写操作。
    if (nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        return false;

    const std::size_t image_size = nt->OptionalHeader.SizeOfImage;
    const std::size_t nt_offset = static_cast<std::size_t>(dos->e_lfanew);
    if (image_size < sizeof(IMAGE_DOS_HEADER) || nt_offset > image_size - sizeof(IMAGE_NT_HEADERS))
        return false;

    const IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (dir.VirtualAddress == 0 || dir.VirtualAddress >= image_size ||
        dir.Size < sizeof(IMAGE_IMPORT_DESCRIPTOR) || dir.Size > image_size - dir.VirtualAddress)
        return false;

    auto *descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(const_cast<std::uint8_t *>(base) + dir.VirtualAddress);
    const std::size_t descriptor_count = dir.Size / sizeof(IMAGE_IMPORT_DESCRIPTOR);
    for (std::size_t descriptor_index = 0; descriptor_index < descriptor_count && descriptor[descriptor_index].Name != 0; ++descriptor_index)
    {
        auto &current_descriptor = descriptor[descriptor_index];
        if (current_descriptor.Name >= image_size || current_descriptor.FirstThunk >= image_size)
            continue;
        const char *name = reinterpret_cast<const char *>(base + current_descriptor.Name);
        if (_stricmp(name, import_name) != 0)
            continue;

        // 定位 IAT 与查找表各自所在的节（2026-09-22）。
        // 原来只判断 `offset < image_size`（整个镜像），现在要求两者都
        // 落在**真实存在的节**内 —— 这是把遍历限制在节内的前提。
        const DWORD lookup_rva = current_descriptor.OriginalFirstThunk != 0
            ? current_descriptor.OriginalFirstThunk
            : current_descriptor.FirstThunk;
        const IMAGE_SECTION_HEADER *lookup_section = find_section_for_rva(nt, lookup_rva);
        const IMAGE_SECTION_HEADER *iat_section = find_section_for_rva(nt, current_descriptor.FirstThunk);
        if (lookup_section == nullptr || iat_section == nullptr)
            continue;

        auto *lookup = reinterpret_cast<IMAGE_THUNK_DATA *>(
            const_cast<std::uint8_t *>(base) + lookup_rva);
        auto *iat = reinterpret_cast<IMAGE_THUNK_DATA *>(const_cast<std::uint8_t *>(base) + current_descriptor.FirstThunk);
        const std::size_t lookup_offset = reinterpret_cast<const std::uint8_t *>(lookup) - base;
        const std::size_t iat_offset = reinterpret_cast<const std::uint8_t *>(iat) - base;
        if (lookup_offset >= image_size || iat_offset >= image_size)
            continue;

        // ⚠️ 2026-09-22（实机崩溃）：遍历上界必须是**节内**，不是整个镜像。
        //
        // 原实现用 `(image_size - offset) / 8`。IAT 只占几百字节~几 KB，
        // 而 image_size 是数 MB —— 于是当查找表比 IAT 长（畸形/加壳模块，
        // 或上面那类被误判的 32 位模块）时，`iat[thunk_index]` 会越出
        // 真实 IAT 节，落到后续节上，然后在那里执行写操作。
        const std::size_t lookup_section_end = section_end_rva(lookup_section);
        const std::size_t iat_section_end = section_end_rva(iat_section);
        if (lookup_offset >= lookup_section_end || iat_offset >= iat_section_end)
            continue;
        const std::size_t thunk_count = std::min(
            (lookup_section_end - lookup_offset) / sizeof(IMAGE_THUNK_DATA),
            (iat_section_end - iat_offset) / sizeof(IMAGE_THUNK_DATA));
        for (std::size_t thunk_index = 0; thunk_index < thunk_count && lookup[thunk_index].u1.AddressOfData != 0; ++thunk_index)
        {
            if (IMAGE_SNAP_BY_ORDINAL(lookup[thunk_index].u1.Ordinal))
                continue;

            if (lookup[thunk_index].u1.AddressOfData >= image_size - sizeof(IMAGE_IMPORT_BY_NAME))
                continue;
            auto *import = reinterpret_cast<IMAGE_IMPORT_BY_NAME *>(
                const_cast<std::uint8_t *>(base) + lookup[thunk_index].u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char *>(import->Name), function_name) != 0)
                continue;

            DWORD old_protect = 0;
            if (!perf_probe::virtual_protect_counted(&iat[thunk_index].u1.Function, sizeof(std::uintptr_t), PAGE_READWRITE, &old_protect))
                return false;

            // ⚠️ 2026-09-22（实机崩溃）：**不能只信 VirtualProtect 的返回值**。
            //
            // 实测（AMD RX 9070 XT / Win11 26H1，附后反汇编与寄存器）：
            //   - 对同一地址的**读**成功（`mov rcx,[rbx]`，取到 KERNEL32!LoadLibraryExW）
            //   - `VirtualProtect` 返回 **TRUE**（`test eax,eax / je` 未跳转）
            //   - 紧随其后的**写**仍然 ACCESS_VIOLATION
            //     → `hook_iat_unchecked+0x219` = `mov [rbx],r8`
            // 即"报成功但实际没放开写权限"。
            //
            // 这里用 `VirtualQuery` 复核**真实**保护位；不可写就还原并跳过。
            // 为什么必须跳过而不是硬写：崩溃虽被 `hook_iat` 的 `__try/__except`
            // 接住（所以非致命），但**若目标页恰好可写，就会静默把钩子指针
            // 写进无关内存** —— 那比崩溃更难查。
            MEMORY_BASIC_INFORMATION mbi{};
            const DWORD protect = (VirtualQuery(&iat[thunk_index].u1.Function, &mbi, sizeof(mbi)) == sizeof(mbi))
                ? (mbi.Protect & 0xFF)
                : 0;
            const bool writable = protect == PAGE_READWRITE || protect == PAGE_WRITECOPY ||
                                  protect == PAGE_EXECUTE_READWRITE || protect == PAGE_EXECUTE_WRITECOPY;
            if (!writable || (mbi.Protect & PAGE_GUARD) != 0)
            {
                perf_probe::virtual_protect_counted(&iat[thunk_index].u1.Function, sizeof(std::uintptr_t), old_protect, &old_protect);
                g_iat_skip_not_writable.fetch_add(1, std::memory_order_relaxed);
                // 2026-09-23：这条路径同样要记模块名 —— 只计数的话，
                // 看到 not_writable=N 时无法判断跳过了哪些模块、是否丢了关键钩子。
                log_iat_skip("not_writable", module, &iat[thunk_index].u1.Function, thunk_index,
                             static_cast<DWORD>(mbi.Protect));
                continue;
            }

            void *current = reinterpret_cast<void *>(iat[thunk_index].u1.Function);
            if (current == replacement)
            {
                perf_probe::virtual_protect_counted(&iat[thunk_index].u1.Function, sizeof(std::uintptr_t), old_protect, &old_protect);
                return true;
            }

            // ⚠️ 2026-09-23：改用 `WriteProcessMemory`，**不再直接赋值**。
            //
            // 实机证据（`iat_write_fault` 诊断行，Bridge `E0979019`）：
            //   module=amd_fidelityfx_framegeneration_dx12.dll index=39
            //   addr=0x7FFF9A56E138
            //   state=0x1000 (MEM_COMMIT) protect=0x4 (PAGE_READWRITE)
            //   alloc=0x80 (PAGE_EXECUTE_WRITECOPY) type=0x1000000 (MEM_IMAGE)
            // 交叉核对 PE 头：该 DLL 的 IAT RVA = 0x10E000，`.rdata` 也从
            // 0x10E000 开始 → index 39 落在 0x10E000+39*8 = **0x10E138**，
            // 与故障地址完全吻合（真实 IAT 项，不是算错地址）。
            //
            // 结论：**页面已提交、是模块映像、用户态查询显示 PAGE_READWRITE**，
            // 而直接赋值仍然 ACCESS_VIOLATION。也就是说拒绝发生在用户态看不到的
            // 层（内核组件 / 节属性），靠 `VirtualProtect` + `VirtualQuery`
            // **无法预判** —— 前两版据此设计的守卫再严密也拦不住。
            //
            // `WriteProcessMemory` 走 `NtWriteVirtualMemory`：拷贝由内核完成，
            // 失败时**返回错误码而不是抛异常**。于是：
            //   - 能写就写（行为不变）
            //   - 不能写就干净地失败 → **不再产生 first-chance 异常**
            //     → TextureLoader 的 VEH 不再记录 → 日志里那条"崩溃"消失
            // 本函数只在打钩子时跑一次（非热路径），用一次系统调用换掉一次
            // 异常派发是划算的。
            //
            // 为什么不加"失败则退回直接赋值"的兜底：直接赋值正是会违例的那条路，
            // 兜底只会把异常重新引回来；且若 `WriteProcessMemory` 在
            // MEM_COMMIT + PAGE_READWRITE 的自身进程页上都失败，直接赋值更无可能成功。
            const ULONGLONG new_value = reinterpret_cast<ULONGLONG>(replacement);
            bool write_ok = false;
            DWORD write_error = 0;
            __try
            {
                // __try 仅作最后一道防线（API 本身不应抛异常）；
                // 真正的"不抛异常"保障来自 WriteProcessMemory 的错误码语义。
                write_ok = WriteProcessMemory(GetCurrentProcess(),
                                              &iat[thunk_index].u1.Function,
                                              &new_value, sizeof(new_value), nullptr) != FALSE;
                if (!write_ok)
                    write_error = GetLastError(); // 必须在此刻取，还原保护位会覆盖它
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                write_ok = false;
                write_error = GetExceptionCode();
            }
            perf_probe::virtual_protect_counted(&iat[thunk_index].u1.Function, sizeof(std::uintptr_t), old_protect, &old_protect);

            if (!write_ok)
            {
                g_iat_skip_write_fault.fetch_add(1, std::memory_order_relaxed);
                log_iat_skip("write_fault", module, &iat[thunk_index].u1.Function, thunk_index, write_error);
                continue;
            }

            // 只有**真正写入成功**才登记原始函数指针。
            if (original != nullptr && *original == nullptr)
                *original = current;
            return true;
        }
    }

    return false;
}

bool hook_iat(HMODULE module, const char *import_name, const char *function_name, void *replacement, void **original)
{
    if (module == nullptr)
        return false;

    MEMORY_BASIC_INFORMATION memory {};
    if (VirtualQuery(module, &memory, sizeof(memory)) != sizeof(memory) ||
        memory.State != MEM_COMMIT || memory.Type != MEM_IMAGE || memory.AllocationBase != module)
    {
        return false;
    }

    __try
    {
        return hook_iat_unchecked(module, import_name, function_name, replacement, original);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        // 2026-09-22：计数而不是静默吞掉。原实现只 `return false`，
        // 于是"哪些模块因异常被跳过"完全不可见（实机崩溃能定位纯属侥幸
        // —— 是 TextureLoader 的 VEH 恰好记了栈）。计数并入 iat_scan 汇总行。
        g_iat_skip_exception.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
}

std::vector<HMODULE> enumerate_process_modules()
{
    std::vector<HMODULE> modules;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
    if (snapshot == INVALID_HANDLE_VALUE)
        return modules;

    MODULEENTRY32W entry {};
    entry.dwSize = sizeof(entry);
    if (Module32FirstW(snapshot, &entry))
    {
        do
        {
            modules.push_back(entry.hModule);
        }
        while (Module32NextW(snapshot, &entry));
    }

    CloseHandle(snapshot);
    return modules;
}

void capture_runtime_snapshot_if_requested()
{
    if ((GetAsyncKeyState(VK_F12) & 1) == 0)
        return;

    if (g_config.trace_texture_creates)
    {
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
        const ULONGLONG now = GetTickCount64();
        g_texture_trace_count.store(0, std::memory_order_relaxed);
        g_texture_trace_until_tick.store(now + g_config.texture_trace_duration_ms, std::memory_order_relaxed);
#endif
        LOG_INFO(blog::cat::probe, "texture_trace_started source=F12 duration_ms=" + std::to_string(g_config.texture_trace_duration_ms) +
            " main_base=" + hex64(reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr))));
    }

    DispatchState snapshot {};
    {
        std::lock_guard lock(g_state_mutex);
        snapshot = g_state;
    }

    std::size_t dynamic_color_targets = 0;
    std::size_t latest_producer_generations = 0;
    std::size_t consumed_producer_generations = 0;
    std::size_t late_path_states = 0;
#if defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
    {
        std::lock_guard lock(g_fsr2_dynamic_color_path_mutex);
        dynamic_color_targets = g_fsr2_dynamic_color_targets.size();
        latest_producer_generations = g_fsr2_latest_producer_write_generations.size();
        consumed_producer_generations = g_fsr2_consumed_producer_generations.size();
        late_path_states = g_fsr2_late_path_states.size();
    }
#endif

    SYSTEMTIME st {};
    GetLocalTime(&st);
    const std::filesystem::path path = g_module_dir / L"Dx11FsrBridge.runtime.snapshots.log";
    std::ofstream out(path, std::ios::app);
    out << "snapshot_begin time="
        << st.wYear << "-" << st.wMonth << "-" << st.wDay << "T"
        << st.wHour << ":" << st.wMinute << ":" << st.wSecond << "." << st.wMilliseconds
        << " pid=" << GetCurrentProcessId() << " tick=" << GetTickCount64() << "\n";
    out << "bridge active=" << g_active.load(std::memory_order_relaxed)
        << " translation_mode=" << g_config.fsr2_translation_mode
        << " fast_state_tracking=" << g_config.fsr2_fast_state_tracking
        << " reactive_mask=" << g_config.fsr2_use_reactive_mask
        << " transparency_mask=" << g_config.fsr2_use_transparency_mask
        << " jitter_mode=" << g_config.fsr2_jitter_mode
        << " native_exposure=" << g_config.fsr2_use_native_exposure
        << " compact_output=" << g_config.fsr2_compact_linear_output
        << " lock_color_producer=" << g_config.fsr2_lock_color_producer_shader
        << " reset_on_color_change=" << g_config.fsr2_reset_on_color_path_change << "\n";
    out << "render frame=" << snapshot.frame_index
        << " output=" << snapshot.backbuffer_width << "x" << snapshot.backbuffer_height
        << " viewport=" << snapshot.viewport_width << "x" << snapshot.viewport_height
        << " candidates=" << snapshot.candidate_count
        << " cs=" << hex64(snapshot.current_cs_hash)
        << " ps=" << hex64(snapshot.current_ps_hash)
        << " vs=" << hex64(snapshot.current_vs_hash) << "\n";
#if defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
    out << "translation dispatches=" << g_fsr2_translation_dispatch_count.load(std::memory_order_relaxed)
        << " failures=" << g_fsr2_translation_failure_count.load(std::memory_order_relaxed)
        << " late_composed=" << g_fsr2_late_composed_dispatch_count.load(std::memory_order_relaxed)
        << " stale_fallback=" << g_fsr2_stale_producer_fallback_count.load(std::memory_order_relaxed)
        << " color_replays=" << g_fsr2_color_replay_count.load(std::memory_order_relaxed)
        << " color_path_switches=" << g_fsr2_color_path_switch_count.load(std::memory_order_relaxed)
        << " rejected_producers=" << g_fsr2_rejected_color_producer_count.load(std::memory_order_relaxed)
        << " locked_producer=" << hex64(g_fsr2_locked_color_producer_ps_hash.load(std::memory_order_relaxed))
        << " dynamic_targets=" << dynamic_color_targets
        << " producer_generations=" << latest_producer_generations
        << " consumed_generations=" << consumed_producer_generations
        << " late_path_states=" << late_path_states << "\n";
#endif
    std::string create_scan_copy;
    std::string loader_scan_copy;
    {
        std::lock_guard hook_scan_lock(g_hook_scan_mutex);
        create_scan_copy = g_last_create_hook_scan;
        loader_scan_copy = g_last_loader_hook_scan;
    }
    out << "hooks create_scan=" << create_scan_copy
        << " loader_scan=" << loader_scan_copy << "\n";

    const std::vector<HMODULE> modules = enumerate_process_modules();
    out << "modules count=" << modules.size() << "\n";
    for (HMODULE module : modules)
    {
        wchar_t module_path[MAX_PATH] {};
        const DWORD length = GetModuleFileNameW(module, module_path, MAX_PATH);
        if (length != 0)
            out << "module base=" << hex64(reinterpret_cast<std::uintptr_t>(module))
                << " path=" << narrow(std::wstring(module_path, module_path + length)) << "\n";
    }
    out << "snapshot_end\n\n";
    out.flush();
}

bool is_d3d11_module(HMODULE module)
{
    if (module == nullptr)
        return false;
    // 2026-12-20：缓存 d3d11.dll 模块句柄，热路径 (GetProcAddress) 单指针比较，
    // 冷路径直接扫描全路径尾段文件名，不再构造 wstring / filesystem::path。
    static std::atomic<HMODULE> g_cached_d3d11_module { nullptr };
    const HMODULE cached = g_cached_d3d11_module.load(std::memory_order_acquire);
    if (cached != nullptr)
        return module == cached;

    wchar_t path[MAX_PATH] {};
    const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
    if (length == 0)
        return false;

    const wchar_t *file_part = path;
    for (const wchar_t *p = path; *p != L'\0'; ++p)
    {
        if (*p == L'\\' || *p == L'/')
            file_part = p + 1;
    }
    if (_wcsicmp(file_part, L"d3d11.dll") == 0)
    {
        g_cached_d3d11_module.store(module, std::memory_order_release);
        return true;
    }
    return false;
}

bool is_user32_module(HMODULE module)
{
    if (module == nullptr)
        return false;

    wchar_t path[MAX_PATH] {};
    const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
    if (length == 0)
        return false;

    const std::wstring file_name = std::filesystem::path(std::wstring(path, path + length)).filename().wstring();
    return _wcsicmp(file_name.c_str(), L"user32.dll") == 0;
}

void install_hdr_environment_probe_for_loaded_modules()
{
#if !defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    // 发布构建：HDR 环境探针整块不参与编译 ⇒ 本安装点保留为**空实现**
    //（调用点 `on_module_activity` / `initialize` 无需改动）。
    return;
#else
    if (!g_config.hdr_environment_probe && !g_config.hdr_output_desc_spoof)
        return;

    std::size_t get_hook_count = 0;
    std::size_t set_hook_count = 0;
    for (HMODULE module : enumerate_process_modules())
    {
        if (hook_iat(module, "USER32.dll", "DisplayConfigGetDeviceInfo",
                reinterpret_cast<void *>(&hooked_display_config_get_device_info),
                reinterpret_cast<void **>(&g_original_display_config_get_device_info)))
        {
            ++get_hook_count;
        }
        if (hook_iat(module, "USER32.dll", "DisplayConfigSetDeviceInfo",
                reinterpret_cast<void *>(&hooked_display_config_set_device_info),
                reinterpret_cast<void **>(&g_original_display_config_set_device_info)))
        {
            ++set_hook_count;
        }
    }

    const std::string summary = "hdr_environment_probe get_iat_hooks=" + std::to_string(get_hook_count) +
        " set_iat_hooks=" + std::to_string(set_hook_count);
    bool summary_changed = false;
    {
        std::lock_guard lock(g_hook_scan_mutex);
        if (summary != g_last_hdr_environment_hook_scan)
        {
            g_last_hdr_environment_hook_scan = summary;
            summary_changed = true;
        }
    }
    if (summary_changed)
        LOG_INFO(blog::cat::hdr, summary);
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（HDR 环境探针）
}

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
HRESULT STDMETHODCALLTYPE hooked_output_get_desc1(IDXGIOutput6 *output, DXGI_OUTPUT_DESC1 *desc)
{
    const HRESULT result = g_original_output_get_desc1 != nullptr
        ? g_original_output_get_desc1(output, desc)
        : E_FAIL;

    const bool spoof = g_config.hdr_output_desc_spoof && SUCCEEDED(result) && desc != nullptr;
    const DXGI_COLOR_SPACE_TYPE physical_color_space = spoof ? desc->ColorSpace : DXGI_COLOR_SPACE_CUSTOM;
    if (spoof)
        desc->ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;

    if (!g_config.hdr_output_desc_probe && !spoof)
        return result;

    constexpr std::uint32_t k_log_limit = 32;
    const std::uint32_t call_index = g_hdr_output_desc_probe_call_count.fetch_add(1, std::memory_order_relaxed);
    if (call_index >= k_log_limit)
    {
        if (!g_hdr_output_desc_probe_suppressed_logged.exchange(true, std::memory_order_relaxed))
            LOG_DEBUG(blog::cat::probe, "hdr_output_desc_probe query log limit reached");
        return result;
    }

    std::ostringstream out;
    out << "hdr_output_desc_probe result=" << hex64(static_cast<std::uint32_t>(result));
    if (SUCCEEDED(result) && desc != nullptr)
    {
        out << " color_space=" << static_cast<std::uint32_t>(desc->ColorSpace)
            << " bits_per_color=" << desc->BitsPerColor
            << " min_luminance=" << desc->MinLuminance
            << " max_luminance=" << desc->MaxLuminance
            << " max_full_frame_luminance=" << desc->MaxFullFrameLuminance;
        if (spoof)
            out << " physical_color_space=" << static_cast<std::uint32_t>(physical_color_space)
                << " spoof=1";
    }
    else
    {
        out << " response=unavailable";
    }
    LOG_INFO(blog::cat::hdr, out.str());
    return result;
}

void install_hdr_output_desc_probe_from_adapter(IDXGIAdapter *adapter)
{
    if ((!g_config.hdr_output_desc_probe && !g_config.hdr_output_desc_spoof) || adapter == nullptr)
        return;

    bool expected = false;
    if (!g_hdr_output_desc_probe_install_started.compare_exchange_strong(expected, true, std::memory_order_relaxed))
        return;

    IDXGIOutput *output = nullptr;
    const HRESULT enum_result = adapter->EnumOutputs(0, &output);
    if (FAILED(enum_result) || output == nullptr)
    {
        LOG_DEBUG(blog::cat::probe, "hdr_output_desc_probe install_failed stage=EnumOutputs hr=" +
            hex64(static_cast<std::uint32_t>(enum_result)));
        return;
    }

    IDXGIOutput6 *output6 = nullptr;
    const HRESULT query_result = output->QueryInterface(
        __uuidof(IDXGIOutput6), reinterpret_cast<void **>(&output6));
    output->Release();
    if (FAILED(query_result) || output6 == nullptr)
    {
        LOG_DEBUG(blog::cat::probe, "hdr_output_desc_probe install_failed stage=QueryInterface hr=" +
            hex64(static_cast<std::uint32_t>(query_result)));
        return;
    }

    void **const vtable = *reinterpret_cast<void ***>(output6);
    g_original_output_get_desc1 = reinterpret_cast<output_get_desc1_fn>(vtable[k_idx_output6_get_desc1]);
    output6->Release();
    if (g_original_output_get_desc1 == nullptr)
    {
        LOG_DEBUG(blog::cat::probe, "hdr_output_desc_probe install_failed stage=vtable");
        return;
    }

    LONG status = DetourTransactionBegin();
    if (status == NO_ERROR)
        status = DetourUpdateThread(GetCurrentThread());
    if (status == NO_ERROR)
        status = DetourAttach(reinterpret_cast<PVOID *>(&g_original_output_get_desc1),
            reinterpret_cast<PVOID>(&hooked_output_get_desc1));
    if (status == NO_ERROR)
        status = DetourTransactionCommit();
    else
        DetourTransactionAbort();

    if (status == NO_ERROR)
    {
        LOG_DEBUG(blog::cat::probe, "hdr_output_desc_probe installed method=IDXGIOutput6.GetDesc1");
    }
    else
    {
        LOG_DEBUG(blog::cat::probe, "hdr_output_desc_probe install_failed stage=Detours error=" + std::to_string(status));
        g_original_output_get_desc1 = nullptr;
    }
}
#else
// 发布构建：HDR 输出描述探针 / 伪装整块不参与编译 ⇒
// 安装点保留为空实现（`hooked_output_get_desc1` 只在本安装点里被挂钩）。
void install_hdr_output_desc_probe_from_adapter(IDXGIAdapter *adapter)
{
    static_cast<void>(adapter);
}
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（HDR 输出描述探针 / 伪装）

void install_create_hooks_for_loaded_modules()
{
    std::size_t swapchain_hooks = 0;
    std::size_t device_hooks = 0;

    for (HMODULE module : enumerate_process_modules())
    {
        if (hook_iat(module, "d3d11.dll", "D3D11CreateDeviceAndSwapChain",
                reinterpret_cast<void *>(&hooked_create_device_and_swapchain),
                reinterpret_cast<void **>(&g_original_create_device_and_swapchain)))
        {
            ++swapchain_hooks;
        }

        if (hook_iat(module, "d3d11.dll", "D3D11CreateDevice",
                reinterpret_cast<void *>(&hooked_create_device),
                reinterpret_cast<void **>(&g_original_create_device)))
        {
            ++device_hooks;
        }
    }

    const std::string summary = "iat_scan create_device_and_swapchain_hooks=" + std::to_string(swapchain_hooks) +
        " create_device_hooks=" + std::to_string(device_hooks);
    bool summary_changed = false;
    {
        std::lock_guard lock(g_hook_scan_mutex);
        if (summary != g_last_create_hook_scan)
        {
            g_last_create_hook_scan = summary;
            summary_changed = true;
        }
    }
    if (summary_changed)
    {
        LOG_INFO(blog::cat::core, summary);
        if (swapchain_hooks == 0 && device_hooks == 0)
        {
            LOG_WARN(blog::cat::core, "warning no d3d11 create import hooks found; possible reasons: already-created device, GetProcAddress path, or module loaded later");
        }
    }
}

void install_loader_hooks_for_loaded_modules()
{
    std::size_t load_library_a_hooks = 0;
    std::size_t load_library_w_hooks = 0;
    std::size_t load_library_ex_a_hooks = 0;
    std::size_t load_library_ex_w_hooks = 0;
    std::size_t get_proc_address_hooks = 0;

    for (HMODULE module : enumerate_process_modules())
    {
        if (hook_iat(module, "KERNEL32.dll", "LoadLibraryA",
                reinterpret_cast<void *>(&hooked_load_library_a),
                reinterpret_cast<void **>(&g_original_load_library_a)))
        {
            ++load_library_a_hooks;
        }
        if (hook_iat(module, "KERNEL32.dll", "LoadLibraryW",
                reinterpret_cast<void *>(&hooked_load_library_w),
                reinterpret_cast<void **>(&g_original_load_library_w)))
        {
            ++load_library_w_hooks;
        }
        if (hook_iat(module, "KERNEL32.dll", "LoadLibraryExA",
                reinterpret_cast<void *>(&hooked_load_library_ex_a),
                reinterpret_cast<void **>(&g_original_load_library_ex_a)))
        {
            ++load_library_ex_a_hooks;
        }
        if (hook_iat(module, "KERNEL32.dll", "LoadLibraryExW",
                reinterpret_cast<void *>(&hooked_load_library_ex_w),
                reinterpret_cast<void **>(&g_original_load_library_ex_w)))
        {
            ++load_library_ex_w_hooks;
        }
        if (hook_iat(module, "KERNEL32.dll", "GetProcAddress",
                reinterpret_cast<void *>(&hooked_get_proc_address),
                reinterpret_cast<void **>(&g_original_get_proc_address)))
        {
            ++get_proc_address_hooks;
        }
    }

    const std::string summary = "iat_scan loader_hooks"
        " loadlibrarya=" + std::to_string(load_library_a_hooks) +
        " loadlibraryw=" + std::to_string(load_library_w_hooks) +
        " loadlibraryexa=" + std::to_string(load_library_ex_a_hooks) +
        " loadlibraryexw=" + std::to_string(load_library_ex_w_hooks) +
        " getprocaddress=" + std::to_string(get_proc_address_hooks) +
        // 2026-09-22：把"被跳过的 IAT 补丁"按**原因**暴露出来。此前合成一个
        // 计数无法区分"写前被守卫拦下"与"写失败" —— 而这两者指向完全不同的
        // 结论（前者说明守卫有效，后者说明存在保护位被并发改回之类的竞态）。
        " patch_skipped=" + std::to_string(iat_skip_total()) +
        " (not_writable=" + std::to_string(g_iat_skip_not_writable.load(std::memory_order_relaxed)) +
        " write_fault=" + std::to_string(g_iat_skip_write_fault.load(std::memory_order_relaxed)) +
        " exception=" + std::to_string(g_iat_skip_exception.load(std::memory_order_relaxed)) + ")";
    // ⚠️ 2026-09-22：`patch_skipped` 必须**无条件可见**。
    //
    // 原先这条汇总挂在 `g_config.log_loader_activity` 上，而它**默认 false**
    // （见该字段定义处）—— 于是新加的计数在默认配置下永远不打印，等于没加。
    // 现在：汇总内容变化仍按原门槛（受 log_loader_activity 控制，避免刷屏），
    // 但**计数一旦变化就打印** —— 因为它代表"有钩子没打上"，属于必须知道的事。
    const std::size_t patch_skipped = iat_skip_total();
    bool summary_changed = false;
    bool skipped_changed = false;
    {
        std::lock_guard lock(g_hook_scan_mutex);
        if (summary != g_last_loader_hook_scan)
        {
            g_last_loader_hook_scan = summary;
            summary_changed = true;
        }
        if (patch_skipped != g_last_iat_patch_skipped)
        {
            g_last_iat_patch_skipped = patch_skipped;
            skipped_changed = true;
        }
    }
    if ((summary_changed && g_config.log_loader_activity) || skipped_changed)
        LOG_INFO(blog::cat::core, summary);
}

#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
// 2026-12-21（退出崩溃修复）：宿主 ExitProcess 在进入 LdrShutdownProcess 之前钩出，
// 在 loader lock 尚未持有时按序释放 D3D12/Streamline/NGX 资源并调用 slShutdown()，
// 避免 nvngx_dlssg.dll 先于 sl.dlss_g.dll 执行静态析构导致 NVSDK_NGX_D3D12_ReleaseFeature
// 访问已销毁单例（AV=0x48）并死锁崩溃处理器。
using ExitProcessFn = VOID(WINAPI *)(UINT);
std::atomic<ExitProcessFn> g_original_exit_process { nullptr };
std::mutex g_exit_process_cleanup_mutex;
std::atomic<bool> g_exit_process_hook_installed { false };
std::atomic<bool> g_exit_process_cleanup_done { false };

VOID WINAPI hooked_exit_process(UINT exit_code)
{
    {
        // 2026-12-21（并发退出串行化）：此时尚未进入 LdrShutdownProcess，loader lock 未持有；
        // 多线程同时调 ExitProcess 时，非首个线程必须等清理完成后再进入系统停机，
        // 防止与 DllMain(DETACH) 的 detach_on_process_exit 并发竞态。
        std::lock_guard<std::mutex> lock(g_exit_process_cleanup_mutex);
        if (!g_exit_process_cleanup_done.load(std::memory_order_acquire) &&
            ngx_dlssg::is_streamline_loaded())
        {
            LOG_INFO(blog::cat::fg, "ngx_dlssg pre_exit_shutdown begin code=" + std::to_string(exit_code));
            // 2026-12-21（Streamline 关停顺序）：先完成 on_suspend_pre / wait_idle / on_destroy /
            // cb.on_destroy（清空外部 D3D12 设备引用并释放 ngx12 feature），再在 D3D12 设备与
            // 交换链仍存活时调用 ngx12::detach_on_process_exit() 与 slShutdown()，最后释放代理
            // D3D12/DXGI 资源。若在释放设备后再调 slShutdown，会触发 0xc0000374 堆损坏。
            d3d12_proxy::shutdown_before_process_exit([]() {
                ngx12::detach_on_process_exit();
                ngx_dlssg::shutdown_streamline_before_exit();
            });
            // 以下为兜底：若活跃代理已被宿主提前释放（g_active_proxy == nullptr），
            // 仍保证清理 ffx12 / ngx12 / ngx_dlssg 侧资源并调用 slShutdown()；均已幂等。
            ffx12::set_external_d3d12_device(nullptr);
            ngx12::set_external_d3d12_device(nullptr);
            ngx12::detach_on_process_exit();
            ngx_dlssg::on_destroy();
            ngx_dlssg::shutdown_streamline_before_exit();
            g_exit_process_cleanup_done.store(true, std::memory_order_release);
            LOG_INFO(blog::cat::fg, "ngx_dlssg pre_exit_shutdown done");
        }
    }
    ExitProcessFn orig = g_original_exit_process.load(std::memory_order_acquire);
    if (orig != nullptr)
        orig(exit_code);
    else
        ::ExitProcess(exit_code);
}

void install_exit_process_hook()
{
    if (g_exit_process_hook_installed.load(std::memory_order_acquire))
        return;
    if (!g_config.ngx_dlssg_on)
        return;
    HMODULE main_mod = GetModuleHandleW(nullptr);
    if (main_mod == nullptr)
        return;
    ExitProcessFn orig = nullptr;
    if (hook_iat(main_mod, "KERNEL32.dll", "ExitProcess",
                 reinterpret_cast<void *>(&hooked_exit_process),
                 reinterpret_cast<void **>(&orig)))
    {
        g_original_exit_process.store(orig, std::memory_order_release);
        g_exit_process_hook_installed.store(true, std::memory_order_release);
        LOG_INFO(blog::cat::hook, "exit_process_iat_hook installed=1");
    }
    else
    {
        LOG_WARN(blog::cat::hook, "exit_process_iat_hook installed=0");
    }
}

void uninstall_exit_process_hook()
{
    if (!g_exit_process_hook_installed.exchange(false, std::memory_order_acq_rel))
        return;
    ExitProcessFn orig = g_original_exit_process.load(std::memory_order_acquire);
    if (orig == nullptr)
        return;
    HMODULE main_mod = GetModuleHandleW(nullptr);
    if (main_mod == nullptr)
        return;
    (void)hook_iat(main_mod, "KERNEL32.dll", "ExitProcess",
                   reinterpret_cast<void *>(orig), nullptr);
}
#endif

// 原 vtable 的**实际**可达长度（连续「指向可执行内存」的项数），下限为 public_method_count。
//
// 为什么必须这么做（2026-11-20，issue #19 实机崩溃的根因）：
// 公开接口的项数（IDXGISwapChain4 = 41）只是**基类前缀**的长度。DXGI 返回的实际对象是
// 内部实现类，vtable 远长于此 —— 本机实测（连续「指向可执行内存」的槽数，三次复跑一致）：
// swapchain 242、device 173、device context 302、factory2 103。
// 按公开项数克隆会得到一张**截断的替身 vtable**：
// VirtualAlloc 按 4KB 页提交且零填充，于是槽 [public_count, ...) 全是 0，而不是原函数。
//
// 实测证据（独立探针 EXE，单变量对照：同一对象、同一路径，只改克隆长度）：
//   克隆 41 槽 → Release 交换链时 RIP=0、info={0x8,0x0}、RBP=0x100000001、[rsp]=dxgi+0x3A23B
//   克隆 64 槽 → 存活
//   克隆 128 槽 → 存活
// 崩溃路径（dxgi.dll+0x3A215）：mov rax,[rax+0x160] 即读 vptr[44]，读到 0 后 call 0。
// 槽 44 不在 IDXGISwapChain4Vtbl 里，只在内部实现类的 vtable 里 —— 原版有，克隆体没有。
// 这与 issue #19 用户 dump 逐字段一致（RCX=交换链、RBP=0x0000000100000001、[rsp]=dxgi+0x3A23B）。
//
// 判据只要求「指针落在已提交的可执行页内」，不要求「在同一个模块」—— 其它 overlay 把自己的
// 函数挂进 vtable 是合法且常见的，那类项同样必须被完整拷贝，否则同样会变成 0。
//
// 2026-11-20（下限校验）：public_method_count 是**调用方断言**的项数，此前从未被验证 ——
// 循环只从它往上探，若它大于原 vtable 真实长度，克隆时的 memcpy 就会越过 vtable 末尾读取。
// 因此先在 [0, public_method_count) 上逐槽校验可读性，并把下限收窄到第一个不可读槽位。
// ★ 必须**逐槽**判，不能用「VirtualQuery(source) 所在区域的剩余空间」一次性算 ——
//   vtable 可以跨多个连续已提交区域，那样会过度收窄，重新制造 issue #19（克隆体被截短）。
//   「过度收窄」比「多读一点」危险得多：少拷的槽位在克隆体里是 0，被调用即 call 0。
// ★ 判据与下方的探测循环**完全同一套**（同一个 lambda，正反两个方向），不另立口径。
// ★ 已知局限（诚实记录）：本判据只能识别「槽位本身不可读」。若对象的真实 vtable 短于
//   调用方的下限、而紧随其后的内存仍可读（例如整条 vtable 落在一张已提交的堆页里），
//   收窄不会发生，memcpy 仍会多读若干字节 —— 读的是可读内存，不会立即访问违例，
//   但拷进克隆体的是 vtable 之外的数据。VirtualQuery 无法区分「属于 vtable」与
//   「紧邻的其它数据」，故不追求消除这一项，只用补丁边界守卫（见 clone_and_patch_vtable）
//   拦住真正会写坏内存的那部分。
// ★ 只在安装期跑一次，最多 512 次 VirtualQuery，不在热路径，不做性能优化。
// ★ what：调用方的安装路径名，只用于日志归因。**共 6 条**，与 install_* 一一对应：
//   context / device / device_extended（ID3D11Device1..5 的扩展 QI 路径）/ swapchain /
//   factory / factory2。
//   2026-11-21：此前这里写「6 条安装路径」却只列了 5 个名字，差额就是 device_extended ——
//   它原本与主 device 路径共用 "device"，导致同一实例的两条路径在 WARN 里无法区分。
//   同一个实例可能有 6 条安装路径，只打裸指针时几条 WARN 无法区分是谁触发的；
//   值由调用方以字符串字面量传入，本函数不保存、不比较它。
static std::size_t cloned_vtable_capacity(void **source, std::size_t public_method_count, const char *what)
{
    constexpr std::size_t k_max_probe = 512; // 上限只为防越界；实测最大值 302（device context）
    constexpr DWORD k_exec_mask = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;

    // 槽位可读的判据（**唯一来源**，两处循环共用）。为什么先验证再读：包装型实现会自建
    // vtable（new void*[41]），越过末尾就是未映射内存；先读 source[i] 会在安装期直接崩，
    // 症状与本函数要修的崩溃同类。按 AGENTS.md §二.3，读未知内存一律先验证再读。
    const auto slot_readable = [](void **base, std::size_t index)
    {
        MEMORY_BASIC_INFORMATION mbi {};
        if (VirtualQuery(&base[index], &mbi, sizeof(mbi)) != sizeof(mbi))
            return false;
        if (mbi.State != MEM_COMMIT)
            return false;
        // PAGE_GUARD 页可读一次即失效；PAGE_EXECUTE 单独出现时不可读 —— 两种都不能解引用。
        if ((mbi.Protect & PAGE_GUARD) != 0)
            return false;
        if ((mbi.Protect & (PAGE_NOACCESS | PAGE_EXECUTE)) != 0)
            return false;
        return true;
    };

    // ---- 下限校验：[0, public_method_count) 逐槽验证，遇到第一个不可读槽就收窄 ----
    // 只用**槽位自身**的可读性（不要求槽内指针指向可执行页）：下限是调用方报的项数，
    // 它只可能因为「调用方多报了」而错，多报只会让 memcpy 越过表尾多读。
    const std::size_t caller_lower_bound = public_method_count;
    std::size_t count = public_method_count;
    bool narrowed = false;
    for (std::size_t i = 0; i < public_method_count; ++i)
    {
        if (!slot_readable(source, i))
        {
            count = i;
            narrowed = true;
            break;
        }
    }
    if (narrowed)
    {
        // 2026-11-20：此前这里写 "memory source="（悬空单词，且 source= 在本仓库既有用法里是
        // 事件来源，如 source=ResizeBuffers），而这里打的是**表的地址** ⇒ 改为 vtable=。
        // 2026-11-21：补 action= 与另两条 vtable 告警（vtable_probe_truncated /
        // vtable_patch_out_of_range）统一尾部键。动作确实是「把下限收窄后继续」——
        // 收窄只是把 memcpy 长度降到可读范围内，克隆照常进行，不是放弃安装。
        LOG_WARN(blog::cat::hook, std::string("vtable_lower_bound_narrowed what=") + what +
            " vtable=" + hex64(reinterpret_cast<std::uintptr_t>(source)) +
            " caller_lower_bound=" + std::to_string(caller_lower_bound) +
            " readable_slots=" + std::to_string(count) + " reason=caller_lower_bound_beyond_readable" +
            " action=narrow_lower_bound");
    }

    // ---- 向上探测实际长度 ----
    // ⚠ 未验证：上限被走满时只说明真实长度「可能」大于上限，不是已证明。本机实测最大
    //   302（device context），离 512 尚远，生产里没有触发条件。
    bool hit_probe_cap = true;
    for (std::size_t i = count; i < k_max_probe; ++i)
    {
        if (!slot_readable(source, i))
        {
            hit_probe_cap = false;
            break;
        }
        void *entry = source[i];
        if (entry == nullptr)
        {
            hit_probe_cap = false;
            break;
        }
        MEMORY_BASIC_INFORMATION target {};
        if (VirtualQuery(entry, &target, sizeof(target)) != sizeof(target))
        {
            hit_probe_cap = false;
            break;
        }
        if (target.State != MEM_COMMIT)
        {
            hit_probe_cap = false;
            break;
        }
        if ((target.Protect & k_exec_mask) == 0)
        {
            hit_probe_cap = false;
            break;
        }
        count = i + 1;
    }
    // 走到这里仍为 true 只有两种情形：① 一路可读直到撞上上限；② 调用方下限已不小于上限，
    // 循环一次都没跑。两种都属于「克隆体可能被截断」，同一口径告警。
    if (hit_probe_cap)
    {
        LOG_WARN(blog::cat::hook, std::string("vtable_probe_truncated what=") + what +
            " probe_cap=" + std::to_string(k_max_probe) +
            " cloned_slots=" + std::to_string(count) +
            " caller_lower_bound=" + std::to_string(caller_lower_bound) +
            " reason=probe_cap_reached action=clone_may_be_truncated");
    }
    return count;
}

// what：安装路径名（context / device / device_extended / swapchain / factory / factory2），
// 仅用于本函数与 cloned_vtable_capacity 的 WARN 归因 —— 同一实例可能有 6 条安装路径，
// 裸指针无法区分；device_extended 指 ID3D11Device1..5 的扩展 QI 路径（与 device 分开归因）。
bool clone_and_patch_vtable(void *instance, std::size_t method_count,
    const std::vector<std::pair<std::size_t, void *>> &patches, const char *what)
{
    // 2026-11-22（消除取证盲区）：issue #19 报告者（Ffx12Backend=ngx）超分完全不生效，
    // 且日志里 draw_indexed_hook_active 恒 0 命中；而 context / device 两条安装路径
    // **成功时没有任何日志，收到 nullptr 时静默 return**，于是「钩子没装上」与
    // 「钩子装上了但没走到」这两条根因分支无法区分。
    // 下面这条 vtable_clone_result 是**统一对账出口**：每次调用恰好产出 1 条（含全部
    // 提前返回路径），字段顺序固定且全部出现，据此可对账每个实例的每条安装路径。
    // ⚠ 这里在日志等级闸门之前求值 instance_text：本函数只在设备/交换链创建期被调用
    // （每进程个位数次），不在每帧/每 draw 热路径上，故不触发 AGENTS.md §三 #9 的热路径代价。
    const char *what_text = what != nullptr ? what : "unknown";
    const std::size_t requested_slots = method_count;
    const std::string instance_text = instance == nullptr
        ? std::string("null")
        : hex64(reinterpret_cast<std::uintptr_t>(instance));
    std::size_t detected_slots = 0;
    std::size_t patch_count = 0;

    if (instance == nullptr)
    {
        LOG_WARN(blog::cat::hook, std::string("vtable_clone_result what=") + what_text +
            " instance=" + instance_text +
            " requested_slots=" + std::to_string(requested_slots) +
            " detected_slots=0 patches=0 action=skip_no_instance");
        return false;
    }

    std::lock_guard lock(g_vtable_mutex);
    if (g_cloned_vtables.contains(instance))
    {
        LOG_INFO(blog::cat::hook, std::string("vtable_clone_result what=") + what_text +
            " instance=" + instance_text +
            " requested_slots=" + std::to_string(requested_slots) +
            " detected_slots=0 patches=0 action=skip_already_cloned");
        return true;
    }

    void ***object = reinterpret_cast<void ***>(instance);
    void **source = *object;
    // 按**原 vtable 实际长度**克隆，而不是按公开接口项数 —— 见 cloned_vtable_capacity 注释。
    method_count = cloned_vtable_capacity(source, method_count, what);
    detected_slots = method_count;
    patch_count = patches.size();

    // 2026-11-20（补丁越界）：克隆长度现在是**探测**出来的，可能比调用方以为的短 ——
    // 探测在「目标指针不指向可执行页」处就停（vtable 里出现数据指针、或包装实现自建的短表）。
    // 此前 patches 的应用没有任何边界检查，长度一旦短于最大补丁槽位就是**越界写**，
    // 而且是悄悄写坏相邻内存、随后才以别处崩溃的形式暴露。这里按「不装」处理并留痕。
    // 2026-11-20（影响面修正）：此前这里写「这些槽位全部是『加上去更容易崩』的诊断/接管钩子，
    // 装不上等于退回原函数」—— 前半句的**结论**（不装是安全侧）对，后半句的**影响面**是错的。
    // 代码本身没错：本路径在 `*object = clone` 之前 return false，对象仍指向**原** vtable，故**进程安全**；
    // 但被它拦下的 patches 里包含**主功能钩子**，不是「少一条诊断」：
    //   · install_context_hooks：draw / draw_indexed / om_set_render_targets / copy_resource 等；
    //   · install_device_hooks：create_buffer / create_pixel_shader 等；
    //   · install_swapchain_hooks：Present / ResizeBuffers 等。
    // 2026-11-21（影响面修正）：此前这里把影响面写成「桥就**完全透传**」「整桥静默降级」——
    // **过头了**。守卫是**按调用点**生效的：clone_and_patch_vtable 每次独立调用，return false
    // 只回滚**本次**这一条安装路径，不会连带回滚别处已装好的 install_*。
    // 准确表述：
    //   · 被跳过的是**该安装路径上的全部钩子**（context / device / device_extended /
    //     swapchain / factory / factory2 各自独立），其它路径不受影响；
    //   · 只有当被拦的是 **context 或 device 路径** 时，渲染接管才整体失效
    //     （draw / copy / create_* 这些主功能钩子都在这两条路径上）；
    //   · 若拦的是 swapchain 路径，context 上的 draw / copy 钩子仍会装上 ——
    //     此时只剩色空间 / 呈现相关能力缺失，不是「整桥透传」。
    // ⇒ 看到本行时按 what= 判断到底降级到哪一步，**不要**一律读成整桥失效；
    //   除这条 WARN 外没有别的信号，故 WARN 已带 what= 区分安装路径。
    std::size_t patch_high_water = 0;
    for (const auto &patch : patches)
    {
        if (patch.first + 1 > patch_high_water)
            patch_high_water = patch.first + 1;
    }
    if (patch_high_water > method_count)
    {
        // 现有 WARN 原样保留：patch_high_water 是定位「哪个补丁越界」的唯一信号，不动它。
        // 下面再补一条 vtable_clone_result 作为统一对账出口（每次调用恰好 1 行），两者并存。
        LOG_WARN(blog::cat::hook, std::string("vtable_patch_out_of_range what=") + what +
            " instance=" + hex64(reinterpret_cast<std::uintptr_t>(instance)) +
            " detected_slots=" + std::to_string(method_count) +
            " patch_high_water=" + std::to_string(patch_high_water) +
            " action=skip_clone");
        LOG_WARN(blog::cat::hook, std::string("vtable_clone_result what=") + what_text +
            " instance=" + instance_text +
            " requested_slots=" + std::to_string(requested_slots) +
            " detected_slots=" + std::to_string(detected_slots) +
            " patches=" + std::to_string(patch_count) +
            " action=skip_patch_out_of_range");
        return false;
    }

    void **clone = reinterpret_cast<void **>(VirtualAlloc(nullptr, sizeof(void *) * method_count, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (clone == nullptr)
    {
        // VirtualAlloc 失败此前只有「返回 false」这一个外部可见行为，与「补丁越界」在调用方看来
        // 完全一样；对账出口必须把这两种放弃安装的原因区分开，否则日志无法归因。
        LOG_WARN(blog::cat::hook, std::string("vtable_clone_result what=") + what_text +
            " instance=" + instance_text +
            " requested_slots=" + std::to_string(requested_slots) +
            " detected_slots=" + std::to_string(detected_slots) +
            " patches=" + std::to_string(patch_count) +
            " action=skip_alloc_failed");
        return false;
    }

    std::memcpy(clone, source, sizeof(void *) * method_count);
    for (const auto &[index, value] : patches)
        clone[index] = value;

    *object = clone;
    g_cloned_vtables[instance] = clone;
    g_original_vtables[instance] = source;
    LOG_INFO(blog::cat::hook, std::string("vtable_clone_result what=") + what_text +
        " instance=" + instance_text +
        " requested_slots=" + std::to_string(requested_slots) +
        " detected_slots=" + std::to_string(detected_slots) +
        " patches=" + std::to_string(patch_count) +
        " action=installed");
    return true;
}

std::size_t context_vtable_size(ID3D11DeviceContext *context)
{
    if (context == nullptr)
        return k_context_vtable_size;

    ID3D11DeviceContext4 *context4 = nullptr;
    const HRESULT result = context->QueryInterface(__uuidof(ID3D11DeviceContext4), reinterpret_cast<void **>(&context4));
    if (FAILED(result) || context4 == nullptr)
        return k_context_vtable_size;

    const bool shared_instance = static_cast<ID3D11DeviceContext *>(context4) == context;
    context4->Release();
    return shared_instance ? k_context4_vtable_size : k_context_vtable_size;
}

bool set_cloned_vtable_enabled(void *instance, bool enabled)
{
    if (instance == nullptr)
        return false;

    std::lock_guard lock(g_vtable_mutex);
    const auto cloned = g_cloned_vtables.find(instance);
    const auto original = g_original_vtables.find(instance);
    if (cloned == g_cloned_vtables.end() || original == g_original_vtables.end())
        return false;

    void ***object = reinterpret_cast<void ***>(instance);
    *object = enabled ? cloned->second : original->second;
    return true;
}

class ScopedContextVtableBypass
{
  public:
    explicit ScopedContextVtableBypass(ID3D11DeviceContext *context)
        : context_(context), active_(set_cloned_vtable_enabled(context, false))
    {
    }

    ~ScopedContextVtableBypass()
    {
        if (active_)
            set_cloned_vtable_enabled(context_, true);
    }

    ScopedContextVtableBypass(const ScopedContextVtableBypass &) = delete;
    ScopedContextVtableBypass &operator=(const ScopedContextVtableBypass &) = delete;

  private:
    ID3D11DeviceContext *context_ = nullptr;
    bool active_ = false;
};

#if defined(DX11FSRBRIDGE_FINAL_SCENE_PROBE)
void update_final_scene_probe_backbuffers(IDXGISwapChain *swapchain)
{
    if ((!g_config.final_scene_probe && !g_config.final_scene_snapshot) ||
        swapchain == nullptr)
        return;

    DXGI_SWAP_CHAIN_DESC desc {};
    if (FAILED(swapchain->GetDesc(&desc)) || desc.BufferCount == 0)
        return;

    std::unordered_set<std::uint64_t> backbuffers;
    for (UINT index = 0; index < desc.BufferCount; ++index)
    {
        ID3D11Texture2D *buffer = nullptr;
        if (SUCCEEDED(swapchain->GetBuffer(index, IID_PPV_ARGS(&buffer))) && buffer != nullptr)
        {
            backbuffers.insert(reinterpret_cast<std::uint64_t>(buffer));
            buffer->Release();
        }
    }

    std::lock_guard lock(g_final_scene_probe_mutex);
    g_final_scene_probe_backbuffers = std::move(backbuffers);
}

bool matches_final_scene_boundary(
    UINT element_count,
    bool indexed,
    std::uint64_t &frame_index)
{
    if (!g_config.final_scene_snapshot || !indexed ||
        element_count != 3 || g_internal_bridge_dispatch)
        return false;

    ResourceInfo target {};
    std::uint64_t pixel_shader_hash = 0;
    std::uint64_t vertex_shader_hash = 0;
    std::uint32_t viewport_width = 0;
    std::uint32_t viewport_height = 0;
    {
        std::lock_guard lock(g_state_mutex);
        target = g_state.rtvs[0];
        pixel_shader_hash = g_state.current_ps_hash;
        vertex_shader_hash = g_state.current_vs_hash;
        viewport_width = g_state.viewport_width;
        viewport_height = g_state.viewport_height;
        frame_index = g_state.frame_index + 1;
    }

    constexpr std::uint64_t k_final_scene_ps = 0x773B7BD7A2C6971Full;
    constexpr std::uint64_t k_final_scene_vs = 0x778E7E69BB2060F5ull;
    bool is_backbuffer = false;
    {
        std::lock_guard lock(g_final_scene_probe_mutex);
        is_backbuffer = g_final_scene_probe_backbuffers.contains(target.resource_key);
    }

    // 特征识别（版本无关）：final scene = 已知 backbuffer 资源 + 输出尺寸==viewport。
    // 样本兜底（fallback=1 时）：已知 ps/vs shader hash 匹配也接受（版本特定——仅诊断确认）。
    const bool feature_matches = target.resource_key != 0 && target.width != 0 && target.height != 0 &&
        target.width == viewport_width && target.height == viewport_height && is_backbuffer;
    const bool sample_matches = g_config.ffx12_feature_fallback &&
        pixel_shader_hash == k_final_scene_ps && vertex_shader_hash == k_final_scene_vs;
    return (feature_matches || sample_matches) &&
        frame_index % g_config.final_scene_snapshot_interval_frames == 0;
}

bool final_scene_snapshot_desc_matches(const D3D11_TEXTURE2D_DESC &desc)
{
    return g_final_scene_snapshot.texture != nullptr &&
        g_final_scene_snapshot.width == desc.Width &&
        g_final_scene_snapshot.height == desc.Height &&
        g_final_scene_snapshot.format == desc.Format;
}

void queue_final_scene_snapshot(ID3D11DeviceContext *context, std::uint64_t frame_index)
{
    if (context == nullptr)
        return;

    ID3D11RenderTargetView *render_target = nullptr;
    context->OMGetRenderTargets(1, &render_target, nullptr);
    if (render_target == nullptr)
        return;

    ID3D11Resource *resource = nullptr;
    render_target->GetResource(&resource);
    render_target->Release();
    ID3D11Texture2D *source = nullptr;
    const HRESULT source_result = resource != nullptr
        ? resource->QueryInterface(IID_PPV_ARGS(&source))
        : E_POINTER;
    if (resource != nullptr)
        resource->Release();
    if (FAILED(source_result) || source == nullptr)
    {
        LOG_INFO(blog::cat::probe, "final_scene_snapshot_source_failed hr=" +
            std::to_string(static_cast<std::uint32_t>(source_result)));
        return;
    }

    D3D11_TEXTURE2D_DESC source_desc {};
    source->GetDesc(&source_desc);
    if (source_desc.Width == 0 || source_desc.Height == 0)
    {
        source->Release();
        return;
    }

    std::lock_guard lock(g_final_scene_snapshot_mutex);
    if (g_final_scene_snapshot.pending)
    {
        source->Release();
        return;
    }

    if (!final_scene_snapshot_desc_matches(source_desc))
    {
        if (g_final_scene_snapshot.texture != nullptr)
        {
            g_final_scene_snapshot.texture->Release();
            g_final_scene_snapshot.texture = nullptr;
        }
        if (g_final_scene_snapshot.completion_query != nullptr)
        {
            g_final_scene_snapshot.completion_query->Release();
            g_final_scene_snapshot.completion_query = nullptr;
        }

        D3D11_TEXTURE2D_DESC snapshot_desc = source_desc;
        snapshot_desc.BindFlags = 0;
        snapshot_desc.CPUAccessFlags = 0;
        snapshot_desc.MiscFlags = 0;
        snapshot_desc.Usage = D3D11_USAGE_DEFAULT;
        ID3D11Device *device = nullptr;
        context->GetDevice(&device);
        const HRESULT texture_result = device != nullptr
            ? device->CreateTexture2D(&snapshot_desc, nullptr, &g_final_scene_snapshot.texture)
            : E_POINTER;
        if (SUCCEEDED(texture_result) && device != nullptr)
        {
            const D3D11_QUERY_DESC query_desc { D3D11_QUERY_EVENT, 0 };
            const HRESULT query_result = device->CreateQuery(&query_desc, &g_final_scene_snapshot.completion_query);
            if (FAILED(query_result))
            {
                g_final_scene_snapshot.texture->Release();
                g_final_scene_snapshot.texture = nullptr;
                LOG_INFO(blog::cat::probe, "final_scene_snapshot_query_create_failed hr=" +
                    std::to_string(static_cast<std::uint32_t>(query_result)));
            }
        }
        if (device != nullptr)
            device->Release();
        if (FAILED(texture_result) || g_final_scene_snapshot.texture == nullptr ||
            g_final_scene_snapshot.completion_query == nullptr)
        {
            LOG_INFO(blog::cat::probe, "final_scene_snapshot_texture_create_failed hr=" +
                std::to_string(static_cast<std::uint32_t>(texture_result)));
            source->Release();
            return;
        }
        g_final_scene_snapshot.width = source_desc.Width;
        g_final_scene_snapshot.height = source_desc.Height;
        g_final_scene_snapshot.format = source_desc.Format;
        LOG_INFO(blog::cat::probe, "final_scene_snapshot_resources_created size=" +
            std::to_string(source_desc.Width) + "x" + std::to_string(source_desc.Height) +
            " format=" + std::to_string(static_cast<std::uint32_t>(source_desc.Format)));
    }

    {
        ScopedInternalBridgeDispatch internal_dispatch_scope;
        ScopedContextVtableBypass context_vtable_bypass(context);
        context->CopyResource(g_final_scene_snapshot.texture, source);
        context->End(g_final_scene_snapshot.completion_query);
    }
    source->Release();

    g_final_scene_snapshot.queued_frame = frame_index;
    g_final_scene_snapshot.queued_count++;
    g_final_scene_snapshot.pending = true;
    LOG_INFO(blog::cat::probe, "final_scene_snapshot_queued frame=" + std::to_string(frame_index) +
        " count=" + std::to_string(g_final_scene_snapshot.queued_count) +
        " source=post_scene_pre_ui");
}

// 【B130 清理】原 `submit_final_scene_to_optiscaler()`（把最终场景 RTV 经
// `OptiScalerSubmitFinalSceneD3D11` 交给 OptiScaler 当 OptiFG 输入）已删除：OptiScaler v10 的
// 946 个导出里没有任何 `OptiScaler*` 名字 ⇒ 该导出【必然取不到】，而原逻辑取不到就跳过 ⇒ 删除
// 不改变任何行为；`final_scene_optifg_input` 开关与判据函数里的 OptiFG 分支已一并移除。

void poll_final_scene_snapshot(IDXGISwapChain *swapchain)
{
    if (!g_config.final_scene_snapshot || swapchain == nullptr)
        return;

    {
        std::lock_guard lock(g_final_scene_snapshot_mutex);
        if (!g_final_scene_snapshot.pending || g_final_scene_snapshot.completion_query == nullptr)
            return;
    }

    ID3D11Device *device = nullptr;
    if (FAILED(swapchain->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr)
        return;
    ID3D11DeviceContext *context = nullptr;
    device->GetImmediateContext(&context);
    device->Release();
    if (context == nullptr)
        return;

    std::lock_guard lock(g_final_scene_snapshot_mutex);
    if (g_final_scene_snapshot.pending && g_final_scene_snapshot.completion_query != nullptr &&
        context->GetData(g_final_scene_snapshot.completion_query, nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK)
    {
        g_final_scene_snapshot.pending = false;
        g_final_scene_snapshot.completed_count++;
        LOG_INFO(blog::cat::probe, "final_scene_snapshot_complete frame=" +
            std::to_string(g_final_scene_snapshot.queued_frame) +
            " queued=" + std::to_string(g_final_scene_snapshot.queued_count) +
            " completed=" + std::to_string(g_final_scene_snapshot.completed_count));
    }
    context->Release();
}

void flush_final_scene_probe(std::uint64_t frame_index)
{
    if (!g_config.final_scene_probe)
        return;

    FinalSceneProbeFrame frame {};
    bool should_log = false;
    {
        std::lock_guard lock(g_final_scene_probe_mutex);
        if (g_final_scene_probe_frame.frame_index != frame_index)
            return;
        frame = g_final_scene_probe_frame;
        g_final_scene_probe_frame = {};

        std::uint64_t signature = 1469598103934665603ull;
        const auto mix_signature = [&](std::uint64_t value)
        {
            signature ^= value;
            signature *= 1099511628211ull;
        };
        mix_signature(frame.display_target_draws);
        mix_signature(frame.backbuffer_draws);
        mix_signature(frame.candidate_count);
        mix_signature(frame.tail_candidate_count);
        const auto mix_candidate = [&](const FinalSceneProbeCandidate &candidate)
        {
            mix_signature(candidate.pixel_shader_hash);
            mix_signature(candidate.pixel_shader_size);
            mix_signature(candidate.vertex_shader_hash);
            mix_signature(candidate.vertex_shader_size);
            mix_signature(candidate.source0.width);
            mix_signature(candidate.source0.height);
            mix_signature(static_cast<std::uint32_t>(candidate.source0.format));
            mix_signature(candidate.width);
            mix_signature(candidate.height);
            mix_signature(static_cast<std::uint32_t>(candidate.format));
            mix_signature(candidate.viewport_width);
            mix_signature(candidate.viewport_height);
            mix_signature(candidate.render_target_count);
            mix_signature(candidate.element_count);
            mix_signature(candidate.indexed ? 1u : 0u);
            mix_signature(candidate.backbuffer ? 1u : 0u);
            mix_signature(candidate.display_draw_ordinal);
            mix_signature(candidate.backbuffer_draw_ordinal);
        };
        for (std::uint32_t index = 0; index < frame.candidate_count; ++index)
        {
            mix_candidate(frame.candidates[index]);
        }
        if (frame.display_target_draws > frame.candidate_count)
        {
            for (std::uint32_t index = 0; index < frame.tail_candidate_count; ++index)
                mix_candidate(frame.tail_candidates[index]);
        }
        if (g_final_scene_probe_signatures.size() < g_config.final_scene_probe_signature_limit)
            should_log = g_final_scene_probe_signatures.insert(signature).second;
    }

    if (!should_log)
        return;

    std::ostringstream out;
    out << "final_scene_probe frame=" << frame.frame_index
        << " display_target_draws=" << frame.display_target_draws
        << " backbuffer_draws=" << frame.backbuffer_draws
        << " recorded=" << frame.candidate_count
        << " tail_recorded=" << frame.tail_candidate_count;
    const auto append_candidate = [&](const char *label, std::uint32_t index, const FinalSceneProbeCandidate &candidate)
    {
        out << " " << label << index
            << "={draw=" << (candidate.indexed ? "indexed" : "nonindexed")
            << ",elements=" << candidate.element_count
            << ",target=" << hex64(candidate.resource_key)
            << ",srv0=" << hex64(candidate.source0.resource_key)
            << ",srv0_size=" << candidate.source0.width << "x" << candidate.source0.height
            << ",srv0_format=" << format_string(candidate.source0.format)
            << ",ps=" << hex64(candidate.pixel_shader_hash)
            << ",ps_size=" << candidate.pixel_shader_size
            << ",vs=" << hex64(candidate.vertex_shader_hash)
            << ",vs_size=" << candidate.vertex_shader_size
            << ",size=" << candidate.width << "x" << candidate.height
            << ",format=" << format_string(candidate.format)
            << ",viewport=" << candidate.viewport_width << "x" << candidate.viewport_height
            << ",rtvs=" << candidate.render_target_count
            << ",backbuffer=" << (candidate.backbuffer ? 1 : 0)
            << ",display_order=" << candidate.display_draw_ordinal
            << ",backbuffer_order=" << candidate.backbuffer_draw_ordinal << "}";
    };
    for (std::uint32_t index = 0; index < frame.candidate_count; ++index)
    {
        append_candidate("candidate", index, frame.candidates[index]);
    }
    if (frame.display_target_draws > frame.candidate_count)
    {
        for (std::uint32_t index = 0; index < frame.tail_candidate_count; ++index)
            append_candidate("tail", index, frame.tail_candidates[index]);
    }
    LOG_INFO(blog::cat::probe, out.str());
}

void record_final_scene_probe_draw(UINT element_count, bool indexed)
{
    if (!g_config.final_scene_probe || g_internal_bridge_dispatch)
        return;

    FinalSceneProbeCandidate candidate {};
    std::uint64_t frame_index = 0;
    {
        std::lock_guard state_lock(g_state_mutex);
        const ResourceInfo &target = g_state.rtvs[0];
        if (target.resource_key == 0 || target.width == 0 || target.height == 0 ||
            g_state.backbuffer_width == 0 || g_state.backbuffer_height == 0 ||
            target.width != g_state.backbuffer_width || target.height != g_state.backbuffer_height)
        {
            return;
        }

        candidate.resource_key = target.resource_key;
        candidate.source0 = g_state.ps_srvs[0];
        candidate.pixel_shader_hash = g_state.current_ps_hash;
        candidate.pixel_shader_size = g_state.current_ps_size;
        candidate.vertex_shader_hash = g_state.current_vs_hash;
        candidate.vertex_shader_size = g_state.current_vs_size;
        candidate.width = target.width;
        candidate.height = target.height;
        candidate.format = target.format;
        candidate.viewport_width = g_state.viewport_width;
        candidate.viewport_height = g_state.viewport_height;
        candidate.element_count = element_count;
        candidate.indexed = indexed;
        for (const ResourceInfo &rtv : g_state.rtvs)
        {
            if (rtv.resource_key != 0)
                ++candidate.render_target_count;
        }
        frame_index = g_state.frame_index + 1;
    }

    std::lock_guard probe_lock(g_final_scene_probe_mutex);
    candidate.backbuffer = g_final_scene_probe_backbuffers.contains(candidate.resource_key);
    if (g_final_scene_probe_frame.frame_index != frame_index)
        g_final_scene_probe_frame = { .frame_index = frame_index };

    candidate.display_draw_ordinal = ++g_final_scene_probe_frame.display_target_draws;
    if (candidate.backbuffer)
        candidate.backbuffer_draw_ordinal = ++g_final_scene_probe_frame.backbuffer_draws;
    if (g_final_scene_probe_frame.candidate_count < g_config.final_scene_probe_limit)
        g_final_scene_probe_frame.candidates[g_final_scene_probe_frame.candidate_count++] = candidate;
    if (g_final_scene_probe_frame.tail_candidate_count < g_config.final_scene_probe_limit)
    {
        g_final_scene_probe_frame.tail_candidates[g_final_scene_probe_frame.tail_candidate_count++] = candidate;
    }
    else
    {
        std::move(g_final_scene_probe_frame.tail_candidates.begin() + 1,
            g_final_scene_probe_frame.tail_candidates.begin() + g_config.final_scene_probe_limit,
            g_final_scene_probe_frame.tail_candidates.begin());
        g_final_scene_probe_frame.tail_candidates[g_config.final_scene_probe_limit - 1] = candidate;
    }
}
#endif

bool is_known_swapchain_backbuffer(std::uint64_t resource_key)
{
    if (resource_key == 0)
        return false;
    std::lock_guard lock(g_swapchain_backbuffer_mutex);
    return g_swapchain_backbuffer_resources.contains(resource_key);
}

void record_hdr_composite_candidate(UINT element_count, bool indexed)
{
    if (!g_config.hdr_composite_probe || g_internal_bridge_dispatch)
        return;

    ResourceInfo target {};
    ResourceInfo source {};
    std::uint64_t pixel_shader_hash = 0;
    std::uint64_t vertex_shader_hash = 0;
    std::uint32_t viewport_width = 0;
    std::uint32_t viewport_height = 0;
    std::uint32_t backbuffer_width = 0;
    std::uint32_t backbuffer_height = 0;
    std::uint64_t frame_index = 0;
    {
        std::lock_guard lock(g_state_mutex);
        target = g_state.rtvs[0];
        source = g_state.ps_srvs[0];
        pixel_shader_hash = g_state.current_ps_hash;
        vertex_shader_hash = g_state.current_vs_hash;
        viewport_width = g_state.viewport_width;
        viewport_height = g_state.viewport_height;
        backbuffer_width = g_state.backbuffer_width;
        backbuffer_height = g_state.backbuffer_height;
        frame_index = g_state.frame_index;
    }

    if (target.resource_key == 0 || target.width == 0 || target.height == 0 ||
        (target.format != DXGI_FORMAT_R10G10B10A2_UNORM &&
            target.format != DXGI_FORMAT_R8G8B8A8_UNORM &&
            target.format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) ||
        target.width != backbuffer_width || target.height != backbuffer_height)
        return;

    const bool full_resolution_source = source.resource_key != 0 && source.resource_key != target.resource_key &&
        source.width == target.width && source.height == target.height;
    const bool full_resolution_viewport = viewport_width == target.width && viewport_height == target.height;

    std::uint64_t signature = pixel_shader_hash;
    signature ^= vertex_shader_hash + 0x9E3779B97F4A7C15ull + (signature << 6) + (signature >> 2);
    signature ^= static_cast<std::uint64_t>(element_count) << 32 | (indexed ? 1u : 0u);
    signature ^= source.resource_key + 0x9E3779B97F4A7C15ull + (signature << 6) + (signature >> 2);
    signature ^= static_cast<std::uint64_t>(source.format) << 32 | static_cast<std::uint32_t>(target.format);
    {
        std::lock_guard lock(g_hdr_composite_probe_mutex);
        if (g_hdr_composite_probe_signatures.size() >= g_config.hdr_composite_probe_limit ||
            !g_hdr_composite_probe_signatures.insert(signature).second)
        {
            return;
        }
    }

    const std::uint32_t index = g_hdr_composite_probe_count.fetch_add(1, std::memory_order_relaxed) + 1;
    LOG_DEBUG(blog::cat::probe, "hdr_composite_candidate index=" + std::to_string(index) +
        " frame=" + std::to_string(frame_index) +
        " draw=" + std::string(indexed ? "indexed" : "nonindexed") +
        " elements=" + std::to_string(element_count) +
        " ps=" + hex64(pixel_shader_hash) +
        " vs=" + hex64(vertex_shader_hash) +
        " source=" + hex64(source.resource_key) +
        " source_size=" + std::to_string(source.width) + "x" + std::to_string(source.height) +
        " source_format=" + describe_dxgi_format(source.format) +
        " source_view_format=" + describe_dxgi_format(source.view_format) +
        " source_bind_flags=" + hex64(source.bind_flags) +
        " source_misc_flags=" + hex64(source.misc_flags) +
        " target=" + hex64(target.resource_key) +
        " target_format=" + describe_dxgi_format(target.format) +
        " target_view_format=" + describe_dxgi_format(target.view_format) +
        " target_bind_flags=" + hex64(target.bind_flags) +
        " size=" + std::to_string(target.width) + "x" + std::to_string(target.height) +
        " full_source=" + std::to_string(full_resolution_source ? 1 : 0) +
        " full_viewport=" + std::to_string(full_resolution_viewport ? 1 : 0));
}

void record_hdr_composite_copy(const ResourceInfo &destination, const ResourceInfo &source, const char *kind)
{
    if (!g_config.hdr_composite_probe || !is_known_swapchain_backbuffer(destination.resource_key))
        return;

    std::uint64_t signature = destination.resource_key;
    signature ^= source.resource_key + 0x9E3779B97F4A7C15ull + (signature << 6) + (signature >> 2);
    signature ^= static_cast<std::uint64_t>(destination.format) << 32 | static_cast<std::uint32_t>(source.format);
    {
        std::lock_guard lock(g_hdr_composite_probe_mutex);
        if (g_hdr_composite_probe_signatures.size() >= g_config.hdr_composite_probe_limit ||
            !g_hdr_composite_probe_signatures.insert(signature).second)
        {
            return;
        }
    }

    const std::uint32_t index = g_hdr_composite_probe_count.fetch_add(1, std::memory_order_relaxed) + 1;
    LOG_DEBUG(blog::cat::probe, "hdr_composite_copy index=" + std::to_string(index) +
        " kind=" + kind +
        " source=" + hex64(source.resource_key) +
        " source_size=" + std::to_string(source.width) + "x" + std::to_string(source.height) +
        " source_format=" + describe_dxgi_format(source.format) +
        " target_format=" + describe_dxgi_format(destination.format) +
        " size=" + std::to_string(destination.width) + "x" + std::to_string(destination.height));
}

void record_hdr_composite_target_bind(const ResourceInfo &target)
{
    if (!g_config.hdr_composite_probe || target.resource_key == 0 || target.width == 0 || target.height == 0)
        return;

    std::uint32_t output_width = 0;
    std::uint32_t output_height = 0;
    {
        std::lock_guard lock(g_state_mutex);
        output_width = g_state.backbuffer_width;
        output_height = g_state.backbuffer_height;
    }
    if (target.width != output_width || target.height != output_height)
        return;

    std::uint64_t signature = target.resource_key;
    signature ^= static_cast<std::uint64_t>(target.format) << 32;
    {
        std::lock_guard lock(g_hdr_composite_probe_mutex);
        if (g_hdr_composite_probe_signatures.size() >= g_config.hdr_composite_probe_limit ||
            !g_hdr_composite_probe_signatures.insert(signature).second)
        {
            return;
        }
    }

    const std::uint32_t index = g_hdr_composite_probe_count.fetch_add(1, std::memory_order_relaxed) + 1;
    LOG_DEBUG(blog::cat::probe, "hdr_composite_target_bind index=" + std::to_string(index) +
        " target=" + hex64(target.resource_key) +
        " format=" + describe_dxgi_format(target.format) +
        " size=" + std::to_string(target.width) + "x" + std::to_string(target.height) +
        " swapchain_backbuffer=" + std::to_string(is_known_swapchain_backbuffer(target.resource_key) ? 1 : 0));
}

// HDR→SDR tone-map 的「保存/恢复立即上下文状态」助手。
//
// 为什么需要它：tone-map 有两条入口（swapchain 后处理 tone_map_hdr_backbuffer_to_sdr、
// 合成 draw 拦截 try_hdr_sdr_tone_map_draw），两条都手工保存/恢复同一组十几个状态，
// 逐行重复约 50 行，且**两处已经不一致**：
//   - 后处理入口用 `VSGetShader(..., instances, &count)` 连 class instance 一起存/恢复；
//   - draw 入口用 `VSGetShader(..., nullptr, nullptr)` 只存 shader，恢复时同样丢 instances。
//     一旦游戏在该 PS/VS 上绑了 class instance，拦截后就会被静默清掉。
// 现在统一由本结构保存并恢复（含 class instances），并顺带修掉泄漏：
// 旧 draw 入口保存了 viewport/blend/depth/rasterizer 却只 Release 了其中一部分。
struct ToneMapContextState
{
    ID3D11RenderTargetView *rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] {};
    ID3D11DepthStencilView *dsv = nullptr;
    D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] {};
    UINT viewport_count = static_cast<UINT>(std::size(viewports));
    ID3D11InputLayout *layout = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11VertexShader *vs = nullptr;
    std::array<ID3D11ClassInstance *, 256> vs_instances {};
    UINT vs_instance_count = static_cast<UINT>(vs_instances.size());
    ID3D11PixelShader *ps = nullptr;
    std::array<ID3D11ClassInstance *, 256> ps_instances {};
    UINT ps_instance_count = static_cast<UINT>(ps_instances.size());
    ID3D11ShaderResourceView *srv0 = nullptr;
    ID3D11SamplerState *sampler0 = nullptr;
    ID3D11Buffer *cb0 = nullptr;
    ID3D11BlendState *blend = nullptr;
    FLOAT blend_factor[4] {};
    UINT sample_mask = 0;
    ID3D11DepthStencilState *depth = nullptr;
    UINT stencil_ref = 0;
    ID3D11RasterizerState *rasterizer = nullptr;

    ToneMapContextState() = default;
    ToneMapContextState(const ToneMapContextState &) = delete;
    ToneMapContextState &operator=(const ToneMapContextState &) = delete;
    ~ToneMapContextState() { release(); }

    void release()
    {
        for (ID3D11RenderTargetView *rtv : rtvs)
            if (rtv != nullptr)
                rtv->Release();
        for (ID3D11ClassInstance *instance : vs_instances)
            if (instance != nullptr)
                instance->Release();
        for (ID3D11ClassInstance *instance : ps_instances)
            if (instance != nullptr)
                instance->Release();
        if (dsv != nullptr) dsv->Release();
        if (layout != nullptr) layout->Release();
        if (vs != nullptr) vs->Release();
        if (ps != nullptr) ps->Release();
        if (srv0 != nullptr) srv0->Release();
        if (sampler0 != nullptr) sampler0->Release();
        if (cb0 != nullptr) cb0->Release();
        if (blend != nullptr) blend->Release();
        if (depth != nullptr) depth->Release();
        if (rasterizer != nullptr) rasterizer->Release();
        dsv = nullptr; layout = nullptr; vs = nullptr; ps = nullptr;
        srv0 = nullptr; sampler0 = nullptr; cb0 = nullptr;
        blend = nullptr; depth = nullptr; rasterizer = nullptr;
        for (ID3D11RenderTargetView *&rtv : rtvs) rtv = nullptr;
        for (ID3D11ClassInstance *&instance : vs_instances) instance = nullptr;
        for (ID3D11ClassInstance *&instance : ps_instances) instance = nullptr;
    }

    void save(ID3D11DeviceContext *context)
    {
        context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
        context->RSGetViewports(&viewport_count, viewports);
        context->IAGetInputLayout(&layout);
        context->IAGetPrimitiveTopology(&topology);
        context->VSGetShader(&vs, vs_instances.data(), &vs_instance_count);
        context->PSGetShader(&ps, ps_instances.data(), &ps_instance_count);
        context->PSGetShaderResources(0, 1, &srv0);
        context->PSGetSamplers(0, 1, &sampler0);
        context->PSGetConstantBuffers(0, 1, &cb0);
        context->OMGetBlendState(&blend, blend_factor, &sample_mask);
        context->OMGetDepthStencilState(&depth, &stencil_ref);
        context->RSGetState(&rasterizer);
    }

    // 恢复时优先走已缓存的原始 vtable 函数（ScopedContextVtableBypass 期间直接调用
    // context->X() 会被自己的钩子再拦一次）。
    void restore(ID3D11DeviceContext *context) const
    {
        if (g_original_om_set_render_targets != nullptr)
            g_original_om_set_render_targets(context, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
        else
            context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
        if (viewport_count != 0)
        {
            if (g_original_rs_set_viewports != nullptr)
                g_original_rs_set_viewports(context, viewport_count, viewports);
            else
                context->RSSetViewports(viewport_count, viewports);
        }
        context->IASetInputLayout(layout);
        context->IASetPrimitiveTopology(topology);
        if (g_original_vs_set_shader != nullptr)
            g_original_vs_set_shader(context, vs, vs_instances.data(), vs_instance_count);
        else
            context->VSSetShader(vs, vs_instances.data(), vs_instance_count);
        if (g_original_ps_set_shader != nullptr)
            g_original_ps_set_shader(context, ps, ps_instances.data(), ps_instance_count);
        else
            context->PSSetShader(ps, ps_instances.data(), ps_instance_count);
        ID3D11ShaderResourceView *views[1] = { srv0 };
        if (g_original_ps_set_shader_resources != nullptr)
            g_original_ps_set_shader_resources(context, 0, 1, views);
        else
            context->PSSetShaderResources(0, 1, views);
        if (g_original_ps_set_samplers != nullptr)
            g_original_ps_set_samplers(context, 0, 1, &sampler0);
        else
            context->PSSetSamplers(0, 1, &sampler0);
        context->PSSetConstantBuffers(0, 1, &cb0);
        context->OMSetBlendState(blend, blend_factor, sample_mask);
        context->OMSetDepthStencilState(depth, stencil_ref);
        context->RSSetState(rasterizer);
    }
};

// 绑定 tone-map 的输入/输出并画全屏三角，然后恢复传入的上下文状态。
// 两条入口共用同一段绑定序列——这正是此前逐行重复、容易只改一边的部分。
void tone_map_bind_and_draw(ID3D11DeviceContext *context, const HdrSdrToneMapResources &resources,
                            const ToneMapContextState &state)
{
    const D3D11_VIEWPORT viewport {
        0.0f, 0.0f,
        static_cast<float>(resources.width), static_cast<float>(resources.height),
        0.0f, 1.0f,
    };
    struct ToneMapConstants
    {
        float paper_white;
        float peak;
        float pq_input;
        float padding;
    } constants {
        static_cast<float>(g_config.hdr_sdr_tone_map_paper_white),
        static_cast<float>(std::max(g_config.hdr_sdr_tone_map_peak, g_config.hdr_sdr_tone_map_paper_white)),
        g_config.hdr_sdr_tone_map_pq_input ? 1.0f : 0.0f,
        0.0f,
    };

    if (g_original_om_set_render_targets != nullptr)
        g_original_om_set_render_targets(context, 1, &resources.target_view, nullptr);
    else
        context->OMSetRenderTargets(1, &resources.target_view, nullptr);
    if (g_original_rs_set_viewports != nullptr)
        g_original_rs_set_viewports(context, 1, &viewport);
    else
        context->RSSetViewports(1, &viewport);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    if (g_original_vs_set_shader != nullptr)
        g_original_vs_set_shader(context, resources.vertex_shader, nullptr, 0);
    else
        context->VSSetShader(resources.vertex_shader, nullptr, 0);
    if (g_original_ps_set_shader != nullptr)
        g_original_ps_set_shader(context, resources.pixel_shader, nullptr, 0);
    else
        context->PSSetShader(resources.pixel_shader, nullptr, 0);
    if (g_original_ps_set_shader_resources != nullptr)
        g_original_ps_set_shader_resources(context, 0, 1, &resources.source_view);
    else
        context->PSSetShaderResources(0, 1, &resources.source_view);
    if (g_original_ps_set_samplers != nullptr)
        g_original_ps_set_samplers(context, 0, 1, &resources.sampler);
    else
        context->PSSetSamplers(0, 1, &resources.sampler);
    context->UpdateSubresource(resources.constants, 0, nullptr, &constants, 0, 0);
    context->PSSetConstantBuffers(0, 1, &resources.constants);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
    context->OMSetDepthStencilState(nullptr, 0);
    context->RSSetState(nullptr);
    if (g_original_draw != nullptr)
        g_original_draw(context, 3, 0);
    else
        context->Draw(3, 0);
    // 解绑 SRV0：tone-map 的源纹理马上可能被上层复用为渲染目标，
    // 留着绑定会触发 D3D11 的 "resource still bound" 警告并阻止后续写。
    ID3D11ShaderResourceView *null_view = nullptr;
    if (g_original_ps_set_shader_resources != nullptr)
        g_original_ps_set_shader_resources(context, 0, 1, &null_view);
    else
        context->PSSetShaderResources(0, 1, &null_view);
    state.restore(context);
}

bool is_hdr_sdr_tone_map_composite_draw(UINT element_count)
{
    if (!g_config.hdr_sdr_tone_map || !g_config.hdr_swapchain_spoof || element_count != 3 ||
        g_internal_bridge_dispatch)
    {
        return false;
    }

    ResourceInfo target {};
    ResourceInfo source {};
    std::uint32_t viewport_width = 0;
    std::uint32_t viewport_height = 0;
    std::uint32_t backbuffer_width = 0;
    std::uint32_t backbuffer_height = 0;
    {
        std::lock_guard lock(g_state_mutex);
        target = g_state.rtvs[0];
        source = g_state.ps_srvs[0];
        viewport_width = g_state.viewport_width;
        viewport_height = g_state.viewport_height;
        backbuffer_width = g_state.backbuffer_width;
        backbuffer_height = g_state.backbuffer_height;
    }

    return target.format == DXGI_FORMAT_R10G10B10A2_UNORM &&
        target.width == backbuffer_width && target.height == backbuffer_height &&
        source.resource_key != 0 && source.resource_key != target.resource_key &&
        source.format == DXGI_FORMAT_R8G8B8A8_TYPELESS &&
        source.width == target.width && source.height == target.height &&
        viewport_width == target.width && viewport_height == target.height;
}

bool hdr_sdr_tone_map_format_supported(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return true;
    default:
        return false;
    }
}

void release_hdr_sdr_tone_map_resources_locked()
{
    auto release = [](auto *&resource)
    {
        if (resource != nullptr)
        {
            resource->Release();
            resource = nullptr;
        }
    };
    release(g_hdr_sdr_tone_map_resources.source_copy);
    release(g_hdr_sdr_tone_map_resources.source_view);
    release(g_hdr_sdr_tone_map_resources.source_target_view);
    release(g_hdr_sdr_tone_map_resources.target_view);
    release(g_hdr_sdr_tone_map_resources.target_texture);
    release(g_hdr_sdr_tone_map_resources.vertex_shader);
    release(g_hdr_sdr_tone_map_resources.pixel_shader);
    release(g_hdr_sdr_tone_map_resources.sampler);
    release(g_hdr_sdr_tone_map_resources.constants);
    release(g_hdr_sdr_tone_map_resources.device);
    g_hdr_sdr_tone_map_resources = {};
    g_hdr_sdr_tone_map_shader_create_failed = false;
}

bool compile_hdr_sdr_tone_map_shaders_locked()
{
    if (g_hdr_sdr_tone_map_shader_compile_attempted)
        return !g_hdr_sdr_tone_map_vs_bytecode.empty() && !g_hdr_sdr_tone_map_ps_bytecode.empty();

    g_hdr_sdr_tone_map_shader_compile_attempted = true;
    static constexpr char vertex_source[] = R"(
struct VertexOutput
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

VertexOutput main(uint vertex_id : SV_VertexID)
{
    VertexOutput output;
    const float2 position = float2((vertex_id << 1) & 2, vertex_id & 2);
    output.uv = position;
    output.position = float4(position * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return output;
}
)";
    static constexpr char pixel_source[] = R"(
cbuffer ToneMapConstants : register(b0)
{
    float paper_white_nits;
    float peak_nits;
    float pq_input;
    float padding;
};

Texture2D<float4> SourceColor : register(t0);
SamplerState LinearSampler : register(s0);

float3 pq_to_nits(float3 value)
{
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 32.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 128.0;
    const float c3 = 2392.0 / 128.0;
    const float3 powered = pow(max(value, 0.0), 1.0 / m2);
    return pow(max(powered - c1, 0.0) / max(c2 - c3 * powered, 1e-5), 1.0 / m1) * 10000.0;
}

float3 bt2020_to_bt709(float3 value)
{
    return float3(
        dot(value, float3(1.660491, -0.587641, -0.072850)),
        dot(value, float3(-0.124551, 1.132900, -0.008349)),
        dot(value, float3(-0.018151, -0.100579, 1.118730)));
}

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    const float3 sampled = max(SourceColor.SampleLevel(LinearSampler, uv, 0.0).rgb, 0.0);
    float3 scene_linear = sampled;
    if (pq_input > 0.5)
    {
        // The spoofed SDR path still carries the game's HDR10 signal in a
        // 10-bit UNORM target: decode ST.2084, convert its Rec.2020 gamut,
        // then normalize against the SDR paper white before encoding gamma.
        const float3 scene_nits = pq_to_nits(sampled);
        // The engine advertises a P2020 swapchain, but the copied composite
        // already carries display-referred RGB primaries. Treating it as
        // P2020 here applies a second gamut conversion and desaturates the
        // SDR result, so retain the composite's native RGB basis.
        scene_linear = scene_nits / max(paper_white_nits, 1.0);

        // Compress against the configured content peak. This leaves headroom
        // above scene paper white instead of hard-clipping the whole HDR
        // range at that anchor.
        const float white_point = max(peak_nits / max(paper_white_nits, 1.0), 1.0);
        const float white_point_sq = white_point * white_point;
        const float scene_luma = dot(scene_linear, float3(0.2126, 0.7152, 0.0722));
        const float mapped_luma = scene_luma * (1.0 + scene_luma / white_point_sq) /
            (1.0 + scene_luma);
        const float chroma_scale = mapped_luma / max(scene_luma, 1e-5);
        scene_linear *= chroma_scale;
    }
    return float4(pow(saturate(scene_linear), 1.0 / 2.2), 1.0);
}
)";

    const auto compile = [](const char *source, const char *name, const char *entry, const char *target,
        std::vector<std::uint8_t> &output) -> bool
    {
        ID3DBlob *bytecode = nullptr;
        ID3DBlob *errors = nullptr;
        const HRESULT result = D3DCompile(
            source,
            std::strlen(source),
            name,
            nullptr,
            nullptr,
            entry,
            target,
            D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3,
            0,
            &bytecode,
            &errors);
        if (FAILED(result) || bytecode == nullptr)
        {
            std::string message = std::string("hdr_sdr_tone_map_shader_compile_failed stage=") + name +
                " hr=" + std::to_string(static_cast<long>(result));
            if (errors != nullptr && errors->GetBufferPointer() != nullptr)
                message += " error=" + std::string(static_cast<const char *>(errors->GetBufferPointer()), errors->GetBufferSize());
            LOG_ERROR(blog::cat::hdr, message);
            if (errors != nullptr)
                errors->Release();
            if (bytecode != nullptr)
                bytecode->Release();
            return false;
        }
        const auto *begin = static_cast<const std::uint8_t *>(bytecode->GetBufferPointer());
        output.assign(begin, begin + bytecode->GetBufferSize());
        if (errors != nullptr)
            errors->Release();
        bytecode->Release();
        return true;
    };

    return compile(vertex_source, "Dx11FsrBridgeHdrSdrToneMapVS", "main", "vs_5_0", g_hdr_sdr_tone_map_vs_bytecode) &&
        compile(pixel_source, "Dx11FsrBridgeHdrSdrToneMapPS", "main", "ps_5_0", g_hdr_sdr_tone_map_ps_bytecode);
}

// ⚠️ 2026-09-27：`HdrSdrToneMapDrawResources` / `g_hdr_sdr_tone_map_draw_resources` /
//   `release_hdr_sdr_tone_map_draw_resources_locked()` /
//   `acquire_hdr_sdr_tone_map_draw_resources()` **已按死代码删除** ——
//   这一组"draw 入口色调映射"资源从未被接线：`acquire_...` 全仓只有定义、没有调用点。

bool ensure_hdr_sdr_tone_map_resources_locked(
    ID3D11Device *device,
    ID3D11Texture2D *target_texture,
    ID3D11RenderTargetView *target_view)
{
    if (device == nullptr || target_texture == nullptr || target_view == nullptr)
        return false;

    D3D11_TEXTURE2D_DESC target_desc {};
    target_texture->GetDesc(&target_desc);
    if (target_desc.Width == 0 || target_desc.Height == 0 || target_desc.SampleDesc.Count != 1 ||
        !hdr_sdr_tone_map_format_supported(target_desc.Format))
        return false;

    const std::uint64_t target_key = reinterpret_cast<std::uint64_t>(target_texture);
    auto &resources = g_hdr_sdr_tone_map_resources;
    const bool device_changed = resources.device != device;
    const bool size_changed = resources.width != target_desc.Width || resources.height != target_desc.Height ||
        resources.format != target_desc.Format;
    if (device_changed || size_changed)
    {
        release_hdr_sdr_tone_map_resources_locked();
        device->AddRef();
        resources.device = device;
        resources.width = target_desc.Width;
        resources.height = target_desc.Height;
        resources.format = target_desc.Format;

        if (!compile_hdr_sdr_tone_map_shaders_locked())
            return false;

        D3D11_TEXTURE2D_DESC source_desc = target_desc;
        source_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        source_desc.CPUAccessFlags = 0;
        source_desc.MiscFlags = 0;
        source_desc.Usage = D3D11_USAGE_DEFAULT;
        HRESULT result = device->CreateTexture2D(&source_desc, nullptr, &resources.source_copy);
        if (FAILED(result) || resources.source_copy == nullptr)
        {
            LOG_DEBUG(blog::cat::hdr, "hdr_sdr_tone_map_source_create_failed hr=" + std::to_string(static_cast<long>(result)) +
                " format=" + describe_dxgi_format(target_desc.Format));
            release_hdr_sdr_tone_map_resources_locked();
            return false;
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC view_desc {};
        view_desc.Format = target_desc.Format;
        view_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        view_desc.Texture2D.MostDetailedMip = 0;
        view_desc.Texture2D.MipLevels = 1;
        result = device->CreateShaderResourceView(resources.source_copy, &view_desc, &resources.source_view);
        if (FAILED(result) || resources.source_view == nullptr)
        {
            LOG_DEBUG(blog::cat::hdr, "hdr_sdr_tone_map_srv_create_failed hr=" + std::to_string(static_cast<long>(result)));
            release_hdr_sdr_tone_map_resources_locked();
            return false;
        }

        D3D11_RENDER_TARGET_VIEW_DESC target_view_desc {};
        target_view_desc.Format = target_desc.Format;
        target_view_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        target_view_desc.Texture2D.MipSlice = 0;
        result = device->CreateRenderTargetView(resources.source_copy, &target_view_desc, &resources.source_target_view);
        if (FAILED(result) || resources.source_target_view == nullptr)
        {
            LOG_DEBUG(blog::cat::hdr, "hdr_sdr_tone_map_intermediate_rtv_create_failed hr=" + std::to_string(static_cast<long>(result)));
            release_hdr_sdr_tone_map_resources_locked();
            return false;
        }

        result = device->CreateVertexShader(
            g_hdr_sdr_tone_map_vs_bytecode.data(), g_hdr_sdr_tone_map_vs_bytecode.size(), nullptr,
            &resources.vertex_shader);
        if (SUCCEEDED(result))
        {
            result = device->CreatePixelShader(
                g_hdr_sdr_tone_map_ps_bytecode.data(), g_hdr_sdr_tone_map_ps_bytecode.size(), nullptr,
                &resources.pixel_shader);
        }
        if (FAILED(result) || resources.vertex_shader == nullptr || resources.pixel_shader == nullptr)
        {
            LOG_DEBUG(blog::cat::hdr, "hdr_sdr_tone_map_shader_create_failed hr=" + std::to_string(static_cast<long>(result)));
            release_hdr_sdr_tone_map_resources_locked();
            return false;
        }

        D3D11_SAMPLER_DESC sampler_desc {};
        sampler_desc.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler_desc.MinLOD = 0.0f;
        sampler_desc.MaxLOD = D3D11_FLOAT32_MAX;
        result = device->CreateSamplerState(&sampler_desc, &resources.sampler);
        if (SUCCEEDED(result))
        {
            D3D11_BUFFER_DESC buffer_desc {};
            buffer_desc.ByteWidth = 16;
            buffer_desc.Usage = D3D11_USAGE_DEFAULT;
            buffer_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            result = device->CreateBuffer(&buffer_desc, nullptr, &resources.constants);
        }
        if (FAILED(result) || resources.sampler == nullptr || resources.constants == nullptr)
        {
            LOG_DEBUG(blog::cat::hdr, "hdr_sdr_tone_map_state_create_failed hr=" + std::to_string(static_cast<long>(result)));
            release_hdr_sdr_tone_map_resources_locked();
            return false;
        }

        LOG_DEBUG(blog::cat::hdr, "hdr_sdr_tone_map_resources_created size=" +
            std::to_string(target_desc.Width) + "x" + std::to_string(target_desc.Height) +
            " format=" + describe_dxgi_format(target_desc.Format));
    }

    if (resources.target_key != target_key)
    {
        if (resources.target_view != nullptr)
            resources.target_view->Release();
        if (resources.target_texture != nullptr)
            resources.target_texture->Release();
        target_texture->AddRef();
        target_view->AddRef();
        resources.target_texture = target_texture;
        resources.target_view = target_view;
        resources.target_key = target_key;
    }
    return resources.source_copy != nullptr && resources.source_view != nullptr &&
        resources.target_view != nullptr && resources.vertex_shader != nullptr &&
        resources.pixel_shader != nullptr && resources.sampler != nullptr && resources.constants != nullptr;
}

// 2026-12-19：交换链重建为 8-bit SDR 后缓冲时清除 PQ 链门控。
// 不凭 R10G10B10A2 判 HDR：原神 SDR 的 pre-FSR2 颜色缓冲同样是 fmt 23。
bool is_sdr_8bit_swapchain_format(DXGI_FORMAT format);

void tone_map_hdr_backbuffer_to_sdr(IDXGISwapChain *swapchain, std::uint64_t frame_index)
{
    if (!g_config.hdr_sdr_tone_map || !g_config.hdr_swapchain_spoof || swapchain == nullptr || g_internal_bridge_dispatch)
        return;

    ID3D11Device *device = nullptr;
    if (FAILED(swapchain->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr)
        return;
    ID3D11DeviceContext *context = nullptr;
    device->GetImmediateContext(&context);
    if (context == nullptr)
    {
        device->Release();
        return;
    }

    ID3D11RenderTargetView *bound_target = nullptr;
    context->OMGetRenderTargets(1, &bound_target, nullptr);
    if (bound_target == nullptr)
    {
        context->Release();
        device->Release();
        return;
    }
    ID3D11Resource *target_resource = nullptr;
    bound_target->GetResource(&target_resource);
    ID3D11Texture2D *target_texture = nullptr;
    if (target_resource != nullptr)
        target_resource->QueryInterface(IID_PPV_ARGS(&target_texture));
    if (target_resource != nullptr)
        target_resource->Release();
    if (target_texture == nullptr)
    {
        bound_target->Release();
        context->Release();
        device->Release();
        return;
    }

    DXGI_SWAP_CHAIN_DESC swapchain_desc {};
    bool is_swapchain_target = SUCCEEDED(swapchain->GetDesc(&swapchain_desc));
    if (is_swapchain_target)
    {
        is_swapchain_target = false;
        for (UINT index = 0; index < swapchain_desc.BufferCount; ++index)
        {
            ID3D11Texture2D *buffer = nullptr;
            if (SUCCEEDED(swapchain->GetBuffer(index, IID_PPV_ARGS(&buffer))) && buffer != nullptr)
            {
                is_swapchain_target = buffer == target_texture;
                buffer->Release();
                if (is_swapchain_target)
                    break;
            }
        }
    }
    if (!is_swapchain_target)
    {
        target_texture->Release();
        bound_target->Release();
        context->Release();
        device->Release();
        return;
    }

    std::lock_guard tone_map_lock(g_hdr_sdr_tone_map_mutex);
    if (!ensure_hdr_sdr_tone_map_resources_locked(device, target_texture, bound_target))
    {
        target_texture->Release();
        bound_target->Release();
        context->Release();
        device->Release();
        return;
    }

    auto &resources = g_hdr_sdr_tone_map_resources;
    ToneMapContextState state;
    state.save(context);

    {
        ScopedInternalBridgeDispatch internal_dispatch_scope;
        ScopedContextVtableBypass context_vtable_bypass(context);
        // 后处理入口没有「游戏 draw 要落到源纹理」这一步：直接把后备缓冲拷进 source_copy。
        if (g_original_om_set_render_targets != nullptr)
            g_original_om_set_render_targets(context, 0, nullptr, nullptr);
        else
            context->OMSetRenderTargets(0, nullptr, nullptr);
        if (g_original_copy_resource != nullptr)
            g_original_copy_resource(context, resources.source_copy, target_texture);
        else
            context->CopyResource(resources.source_copy, target_texture);
        tone_map_bind_and_draw(context, resources, state);
    }
    // 析构释放所有保存的引用（含 class instances、viewport/blend/depth/rasterizer）。

    if (!g_hdr_sdr_tone_map_logged.exchange(true, std::memory_order_relaxed))
    {
        LOG_DEBUG(blog::cat::hdr, "hdr_sdr_tone_map_active frame=" + std::to_string(frame_index) +
            " paper_white=" + std::to_string(g_config.hdr_sdr_tone_map_paper_white) +
            " peak=" + std::to_string(g_config.hdr_sdr_tone_map_peak) +
            " pq_input=" + std::to_string(g_config.hdr_sdr_tone_map_pq_input ? 1 : 0));
    }

    target_texture->Release();
    bound_target->Release();
    context->Release();
    device->Release();
}

static void **current_original_vtable_key(void *instance)
{
    if (instance == nullptr)
        return nullptr;
    // 2026-12-07（M-11）：交换链不再调用 clone_and_patch_vtable，实例首字段即原 vtable；
    // 不查 g_original_vtables，避免其他已销毁对象地址复用时命中陈旧记录。
    return *reinterpret_cast<void ***>(instance);
}

static present_fn original_present_for_passthrough(void *instance)
{
    void **const key = current_original_vtable_key(instance);
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        if (attempt > 0)
        {
            // 2026-12-07（M-11）：慢路径屏障，消除 DetourTransactionCommit 已生效但跳板尚未入表的可见性窗口。
            std::lock_guard detour_lock(g_swapchain_detours_mutex);
        }
        std::lock_guard lock(g_swapchain_present_mutex);
        if (key != nullptr)
        {
            const auto vtable_it = g_original_present_by_vtable.find(key);
            if (vtable_it != g_original_present_by_vtable.end())
                return vtable_it->second;
        }
        const auto inst_it = g_original_present_by_instance.find(instance);
        if (inst_it != g_original_present_by_instance.end())
            return inst_it->second;
        if (g_original_present != nullptr)
            return g_original_present;
    }
    return nullptr;
}

HRESULT STDMETHODCALLTYPE hooked_present(IDXGISwapChain *swapchain, UINT sync_interval, UINT flags)
{
    // 2026-12-07（M-11）：外源交换链（如 NvPresent64.dll 内部交换链）在 PerfProbe 之前直接透传，零状态污染。
    if (!is_hooked_game_swapchain(swapchain))
    {
        const present_fn original = original_present_for_passthrough(swapchain);
        return original != nullptr ? original(swapchain, sync_interval, flags) : E_FAIL;
    }
    // 【诊断】PerfProbe：Present 钩子整体 + 帧边界。
    // ⚠️ 本机 ffx12 直连模式下 `swapchain_present_hook_needed()` 默认**为假**
    // （见该函数：只有 hook_present / final_scene_* / hdr_composite_probe /
    // ffx12_present_probe，或 2026-12-20 NGX Reflex Phase 1 的 NgxReflex=on/boost &&
    // backend==Ngx 才需要 Present 钩子）⇒ 默认会话日志里会是 `present=0`，
    // 那本身就是一条结论："Present 路径上的每帧工作不可能是元凶"。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_probe::Scope perf_scope(perf_probe::Segment::present);
    perf_probe::note_frame(perf_probe::FrameSource::present);
    perf_probe::maybe_flush();
#endif
#if defined(DX11FSRBRIDGE_SERVER_DEBUG_RUNTIME) && defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
    static std::uint32_t last_fsr2_query_mask = UINT32_MAX;
    const std::uint32_t fsr2_query_mask = fsr2_get_proc_address_shim_query_mask();
    if (fsr2_query_mask != last_fsr2_query_mask)
    {
        last_fsr2_query_mask = fsr2_query_mask;
        LOG_INFO(blog::cat::core, "server_debug_fsr2_queries mask=" + hex64(fsr2_query_mask) +
            " create=" + std::to_string((fsr2_query_mask & (1u << 0)) != 0) +
            " dispatch=" + std::to_string((fsr2_query_mask & (1u << 1)) != 0) +
            " destroy=" + std::to_string((fsr2_query_mask & (1u << 2)) != 0) +
            " ratio=" + std::to_string((fsr2_query_mask & (1u << 3)) != 0) +
            " resolution=" + std::to_string((fsr2_query_mask & (1u << 4)) != 0) +
            " jitter=" + std::to_string((fsr2_query_mask & (1u << 5)) != 0));
    }
#endif
#if defined(DX11FSRBRIDGE_FINAL_SCENE_PROBE)
    update_final_scene_probe_backbuffers(swapchain);
#endif
    DXGI_SWAP_CHAIN_DESC desc {};
    const bool desc_available = SUCCEEDED(swapchain->GetDesc(&desc));
    std::uint64_t frame_index = 0;
    std::uint32_t backbuffer_width = 0;
    std::uint32_t backbuffer_height = 0;
    {
        std::lock_guard lock(g_state_mutex);
        if (desc_available)
        {
            g_state.backbuffer_width = desc.BufferDesc.Width;
            g_state.backbuffer_height = desc.BufferDesc.Height;
            g_state.frame_index++;
            g_state.candidate_count = 0;
        }
        frame_index = g_state.frame_index;
        backbuffer_width = g_state.backbuffer_width;
        backbuffer_height = g_state.backbuffer_height;
    }

    // ---- 透明队列抖动修复（TransparentJitter）在安装期一次性生效 ----
    // 刻意**没有**热键轮询：`JitterFlagHotkey` 在游戏里被游戏吃掉（用户实测按 F3 无反应），
    // 而 A/B 已在调查期完成 ⇒ 正式版不再留一个"看起来能用、实际按不动"的热键
    // （见 TransparentJitterHook.h 的说明）。要关掉修复就在 ini 里写 TransparentJitter=0。

#if defined(DX11FSRBRIDGE_FINAL_SCENE_PROBE)
    flush_final_scene_probe(frame_index);
    poll_final_scene_snapshot(swapchain);
#endif

    // 2026-12-04（OPEN-ISSUES §9）：present frame= 补计数闸门（前 4 帧 + 每 1024 帧一次），
    // 避免诊断构建启用 Present 钩子时每帧构造字符串并写 INFO 日志（曾 4 分钟产出 35,102 条 /
    // 2.78 MB，违反 AGENTS.md §二.5 热路径红线与 §五.6 计数闸门约定）。
    if (g_logging_enabled.load(std::memory_order_relaxed) &&
        (frame_index <= 4 || (frame_index % 1024u) == 0))
        LOG_INFO(blog::cat::core, "present frame=" + std::to_string(frame_index) +
            " size=" + std::to_string(backbuffer_width) + "x" + std::to_string(backbuffer_height));
    // ---- Present 参数与帧间隔诊断（Ffx12PresentProbe=1）----
    //
    // 目的：判定"焦点窗口下帧数降低、失焦恢复"是否来自呈现路径被限速。
    // 记录三项只读信息，**不改变任何行为**：
    //   sync_interval / flags —— 游戏请求的垂直同步与呈现标志（焦点切换时若变化，
    //                            说明游戏自己改了呈现模式，与桥无关）
    //   dt_ms                —— 与上一次 Present 的间隔（直接反映限速）
    //   focused              —— 本进程窗口是否为前台窗口（对照用）
    // 全部按 500ms 限流，避免自身成为日志负担。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    if (g_config.ffx12_present_probe)
    {
        static std::atomic_uint64_t last_probe_tick { 0 };
        static std::uint64_t last_present_tick = 0;
        const ULONGLONG probe_now = GetTickCount64();
        std::uint64_t last_probe = last_probe_tick.load(std::memory_order_relaxed);
        if (probe_now - last_probe >= 500 &&
            last_probe_tick.compare_exchange_strong(last_probe, probe_now, std::memory_order_relaxed))
        {
            const double dt_ms = last_present_tick != 0
                ? static_cast<double>(probe_now - last_present_tick)
                : 0.0;
            const HWND foreground = GetForegroundWindow();
            const DWORD foreground_pid = foreground != nullptr
                ? GetWindowThreadProcessId(foreground, nullptr)
                : 0;
            char flags_buf[16] {};
            std::snprintf(flags_buf, sizeof(flags_buf), "0x%08X", static_cast<unsigned>(flags));
            LOG_INFO(blog::cat::core, "present_probe frame=" + std::to_string(frame_index) +
                " sync_interval=" + std::to_string(sync_interval) +
                " flags=" + flags_buf +
                " dt_ms=" + std::to_string(dt_ms) +
                " focused=" + std::to_string(foreground_pid == GetCurrentProcessId() ? 1 : 0) +
                " async=" + std::to_string(ffx12::async_upscale_enabled() ? 1 : 0));
        }
        last_present_tick = probe_now;
    }
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（Ffx12PresentProbe）
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME) && defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
    static std::atomic_uint64_t last_runtime_status_tick { 0 };
    const ULONGLONG now = GetTickCount64();
    std::uint64_t last_tick = last_runtime_status_tick.load(std::memory_order_relaxed);
    if (now - last_tick >= 5000 &&
        last_runtime_status_tick.compare_exchange_strong(last_tick, now, std::memory_order_relaxed))
    {
        LOG_DEBUG(blog::cat::upscale, "fsr2_runtime_status frame=" + std::to_string(frame_index) +
            " candidates=" + std::to_string(g_fsr2_translation_candidate_count.load(std::memory_order_relaxed)) +
            " dispatches=" + std::to_string(g_fsr2_translation_dispatch_count.load(std::memory_order_relaxed)) +
            " failures=" + std::to_string(g_fsr2_translation_failure_count.load(std::memory_order_relaxed))); // 旧 shim 已移除
    }
#endif
    tone_map_hdr_backbuffer_to_sdr(swapchain, frame_index);
    // 异步交叠（async upscale）：Present 前完成挂起的 FFX——等待输出就绪并
    // 拷贝回游戏目标。FFX 与游戏本帧后续渲染已在 GPU 上并行（消除每帧硬停）。
    // 无挂起时零开销（单锁内布尔检查）。
    if (ffx12::async_upscale_enabled())
        ffx12::finish_pending();
    // 2026-11-21（Refs #19，**遗留未修**）：本处仍是「按对象地址 → 全局」两级，顺序**有意未改**。
    //   风险：g_original_present_by_instance 只增不减，交换链销毁后对象地址被异类对象复用时，
    //   这里会取到旧类的函数体 ⇒ 用新类的 this 跑旧类的实现（即本提交修掉的那种跨类尾调）。
    //   为什么不动：这是**每帧**路径，改查找顺序属热路径改动，必须先有帧数采样数据
    //   （本项目有过热路径计时探针吃掉 7~8% 帧数的先例），不能凭「看起来更快」下手。
    //   修它要做的：用无诊断探针的构建采「两级查找 vs 仅按类查找」的帧数，数据支持后再换序。
    // 2026-12-07（M-11，MAJOR-1）：保持「按实例 → 全局」查找顺序不变，但将 g_original_present 兜底读
    // 移入 g_swapchain_present_mutex 锁内消除数据竞争；仅当锁内查表为 nullptr 时才走慢路径屏障。
    present_fn original_present = nullptr;
    {
        std::lock_guard lock(g_swapchain_present_mutex);
        const auto it = g_original_present_by_instance.find(swapchain);
        original_present = it != g_original_present_by_instance.end() ? it->second : g_original_present;
    }
    if (original_present == nullptr)
    {
        {
            std::lock_guard detour_lock(g_swapchain_detours_mutex);
        }
        std::lock_guard lock(g_swapchain_present_mutex);
        const auto it = g_original_present_by_instance.find(swapchain);
        original_present = it != g_original_present_by_instance.end() ? it->second : g_original_present;
    }
    if (original_present == nullptr)
        return E_FAIL;
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    // 2026-12-20（NGX Reflex Phase 1）：必须在 original_present 判空之后、调用原 Present 之前；
    // 避免无原函数时留下未闭合帧。外源交换链早退已在本函数开头处理。
    // 仅在 NGX 后端调用：诊断 Present 探针也可能让非 NGX 构型装上本钩子，不能触发 Reflex 激活。
    const bool reflex_backend = ffx12::backend() == ffx12::BackendKind::Ngx;
    if (reflex_backend)
        ngx_reflex::on_present_pre(swapchain);
#endif
    const HRESULT present_hr = original_present(swapchain, sync_interval, flags);
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    if (reflex_backend)
        ngx_reflex::on_present_post(swapchain, static_cast<std::int32_t>(present_hr));
#endif
    // 2026-12-23（P1 多实例活性改用 Present 帧级）：仅真实完成一次呈现才推进帧计数。
    // DXGI_PRESENT_TEST 只查询可用性、不产出新画面；失败返回同样没有完成帧 ⇒ 都不计入，
    // 否则停帧/失败期间活性会被错误刷新，已停渲实例会继续霸占接管权。
    if ((flags & DXGI_PRESENT_TEST) == 0 && SUCCEEDED(present_hr))
        g_p1_present_epoch.fetch_add(1, std::memory_order_relaxed);
    return present_hr;
}

// ---------------------------------------------------------------------------
// 2026-11-21（跨类尾调缺陷，Refs #19）：回调侧按 vtable 查「本类自己的原函数」。
//
// 为什么不能在回调里直接用全局 g_original_*：它们是**裸全局**、安装处以 `== nullptr` 作
//   判据 ⇒ 只有第一个交换链会写入。钩子若装到第二个、**属于另一个类**的交换链上（实测：
//   原生 dxgi 交换链 + 包装交换链），回调就会拿 B 的 this 去跑 A 的函数体，A 的实现按自己的
//   内部布局读 this 的字段 ⇒ 读到 B 的无关内存（issue #19 的崩溃就是这么来的：
//   mov rcx,[rcx+8] 取到 0，随后 mov rax,[rcx] 读零页）。
//
// 死锁分析（为什么不会嵌套死锁）—— 采用「**先取键、再查表**」这两段式，锁不嵌套：
//   ① `original_vtable_of_instance(this)` 内部会**自己**取 g_vtable_mutex 并在返回前释放
//      （见其函数体的 `std::lock_guard lock(g_vtable_mutex);`，存活范围只到该函数结束）；
//   ② 本组查询另用**另一把** g_swapchain_vtable_originals_mutex，且**只在 ① 返回之后**才取。
//   ⇒ 任一时刻每个线程最多持有一把锁，不存在 A→B / B→A 的环，也没有同一把锁的递归获取。
//   ⚠ 反例（本实现**刻意没有**这样写）：不要写成「先取 g_swapchain_vtable_originals_mutex，
//     再在里面调 original_vtable_of_instance」—— 那样虽然仍不构成环（两把锁方向固定），
//     但只要以后有人把某处改成先取 g_vtable_mutex 再取本组的锁，就会与这个方向对撞成死锁；
//     而「键先算好、锁范围只覆盖一次哈希查询」本身也更短，热路径更好。
//
// 热路径代价：一次原表反查（g_vtable_mutex + 一次 unordered_map 查找）加一次本组查找。
//   本组查询只在槽被调用时发生（ResizeBuffers / SetColorSpace1 等），这些调用是
//   「游戏切换分辨率 / 色空间 / 全屏」级别的低频事件，**不在每帧、更不在每 draw 路径**上；
//   唯一沾每帧的 is Present，而 Present 走的是按对象为键的既有表（本次未改其查找方式）。
//   ⚠ 未验证：没有为这两次哈希查找做单独的采样测量（本改动不是性能改动，且所在路径低频）；
//   若日后要在 Present 上也套用本组表，必须先按 §二.5 测量再定。
//
// 兜底链（七个回调统一，逐函数见各自函数体）—— 2026-11-21（Refs #19）**顺序已反转**：
//   ① 按**vtable**为键的表（按类）—— 键是原 vtable 首地址，正常情形指向模块 .rdata、
//      进程内稳定；但它**不是无条件稳定**，限定条件与缺口见下方「类键的限定条件」；
//   ② 按**对象**为键的表（present / resize_buffers 各有一张）—— 只在 ① 拿不到键（key == nullptr）
//      或 ① 未命中时兜底。它更「具体」，但对象地址会随交换链销毁被复用，复用给另一个类时
//      就会用新类的 this 跑旧类的函数体（issue #19 的崩溃形态）；
//   ③ 全局 g_original_*（首个交换链写下的那份）—— 兼容既有行为；
//   ④ 都没有 ⇒ 返回各回调原有的错误码（不 dereference 空指针）。
// ⇒ 注意：七个槽里只有 present 与 resize_buffers 有 ②；其余五个是 ①→③→④。
//   present 的查找顺序本次**未改**（见 hooked_present）：它的键同样是对象地址、同样有复用
//   风险，但它在每帧路径上，改查找顺序需要先给出帧数采样数据；逐条理由与修法见文件头部
//   「present 的两处真实风险」。present 的**安装期缓存值**本次已改为取原表（不在逐帧路径）。
//
// 类键的限定条件（2026-11-21 补记，**本次不改逻辑**，写清楚是为了不被当成无条件结论读）：
//   · 「vtable 为键」的稳定性来自「键指向模块 .rdata 里按类归并的表」这一**前提**，
//     而不是「键是 vtable」这个形式本身。
//   · 缺口（已知、未修）：键是由 original_vtable_of_instance 按**对象地址**从
//     g_original_vtables 查出来的，而该表**只增不减**（对象销毁后条目保留）。
//     交换链 A 销毁、其地址被 B 复用时，只要 A 的条目还在，这里返回的就是 **A 的陈旧记录**，
//     键从一开始就不是「B 的类」。配套后果：clone_and_patch_vtable 会因
//     g_cloned_vtables.contains(B) 为真而直接 return true、**静默不克隆**
//     ⇒ 该交换链一条钩子都不装，且没有任何告警。
//     要修需要：给 g_original_vtables / g_cloned_vtables 加**对象销毁时的移除**
//     （目前没有可用的 DXGI 销毁回调能可靠触发移除），或改用不依赖对象地址的类标识
//     （如从 vtable 内容反查模块与槽位指纹）。两者都不是本提交的范围。
//   · 另一个限定：上面前提「表按类归并在模块 .rdata」只对**模块内的类**成立。
//     包装类若为**每个实例**各 VirtualAlloc 一张 vtable（构造这种包装类是很容易的，验收
//     跨类尾调时用的就是这一形态），则每实例各占一条记录，键的稳定性退化为**堆分配的
//     寿命** —— 实例释放后该地址可能被别的分配复用，与按对象为键者同病。
//     ⚠ 未验证：生产里是否真有包装实现按实例自建 vtable，尚未在实机确认；
//     本条只说明「类键的稳定性有前提」，不主张该前提在线上总成立。
// ---------------------------------------------------------------------------

// 取键：返回 nullptr 表示「拿不到这个对象的类键」，调用点据此继续下一级兜底。
// 只有一种情形返回 nullptr —— 该实例已被克隆、却查不到它的原表记录（不应出现，见
//   original_vtable_of_instance 的 ③）。此时**不能**退而解引用当前 vptr 顶上：那通常是克隆体，
//   槽上是钩子自己（把它当键 ⇒ 永远查不到；把它当值 ⇒ 自递归）。
// 2026-12-07（M-11）：current_original_vtable_key 已移至 hooked_present 之前共用；
// 本组查表均在各自互斥锁保护下读取全局兜底，首次为 nullptr 时执行锁外 g_swapchain_detours_mutex 慢路径屏障。
// 锁序严格固定为 g_swapchain_detours_mutex -> {g_swapchain_present_mutex | g_swapchain_resize_mutex | g_swapchain_vtable_originals_mutex}。
template <typename Fn>
static Fn lookup_swapchain_vtable_original(
    void *instance,
    const std::unordered_map<void **, Fn> &table,
    const Fn &fallback)
{
    void **const key = current_original_vtable_key(instance);
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        if (attempt > 0)
        {
            std::lock_guard detour_lock(g_swapchain_detours_mutex);
        }
        std::lock_guard lock(g_swapchain_vtable_originals_mutex);
        if (key != nullptr)
        {
            const auto it = table.find(key);
            if (it != table.end())
                return it->second;
        }
        if (fallback != nullptr)
            return fallback;
    }
    return nullptr;
}

static resize_buffers_fn original_resize_buffers_for(void *instance)
{
    void **const key = current_original_vtable_key(instance);
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        if (attempt > 0)
        {
            std::lock_guard detour_lock(g_swapchain_detours_mutex);
        }
        if (key != nullptr)
        {
            std::lock_guard lock(g_swapchain_vtable_originals_mutex);
            const auto it = g_original_resize_buffers_by_vtable.find(key);
            if (it != g_original_resize_buffers_by_vtable.end())
                return it->second;
        }
        {
            std::lock_guard lock(g_swapchain_resize_mutex);
            const auto it = g_original_resize_buffers_by_instance.find(instance);
            if (it != g_original_resize_buffers_by_instance.end())
                return it->second;
            if (g_original_resize_buffers != nullptr)
                return g_original_resize_buffers;
        }
    }
    return nullptr;
}

static set_fullscreen_state_fn original_set_fullscreen_state_for(void *instance)
{
    return lookup_swapchain_vtable_original(
        instance, g_original_set_fullscreen_state_by_vtable, g_original_set_fullscreen_state);
}

static get_fullscreen_state_fn original_get_fullscreen_state_for(void *instance)
{
    return lookup_swapchain_vtable_original(
        instance, g_original_get_fullscreen_state_by_vtable, g_original_get_fullscreen_state);
}

static resize_target_fn original_resize_target_for(void *instance)
{
    return lookup_swapchain_vtable_original(
        instance, g_original_resize_target_by_vtable, g_original_resize_target);
}

static check_color_space_support_fn original_check_color_space_support_for(void *instance)
{
    return lookup_swapchain_vtable_original(
        instance, g_original_check_color_space_support_by_vtable, g_original_check_color_space_support);
}

static set_color_space1_fn original_set_color_space1_for(void *instance)
{
    return lookup_swapchain_vtable_original(
        instance, g_original_set_color_space1_by_vtable, g_original_set_color_space1);
}

static set_hdr_metadata_fn original_set_hdr_metadata_for(void *instance)
{
    return lookup_swapchain_vtable_original(
        instance, g_original_set_hdr_metadata_by_vtable, g_original_set_hdr_metadata);
}

HRESULT STDMETHODCALLTYPE hooked_set_fullscreen_state(IDXGISwapChain *swapchain, BOOL fullscreen, IDXGIOutput *target)
{
    if (!is_hooked_game_swapchain(swapchain))
    {
        const set_fullscreen_state_fn original = original_set_fullscreen_state_for(swapchain);
        return original != nullptr ? original(swapchain, fullscreen, target) : DXGI_ERROR_INVALID_CALL;
    }
    if (!fullscreen && dlssg_dxgi_workaround_active())
    {
        static std::atomic_uint64_t skip_count = 0;
        const std::uint64_t count = skip_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count == 1 || count % 16 == 0)
        {
            LOG_INFO(blog::cat::coexist, "dlssg_dxgi_workaround skip_set_fullscreen_state fullscreen=0 count=" +
                std::to_string(count) + " target=" + hex64(reinterpret_cast<std::uint64_t>(target)));
        }
        return S_OK;
    }

    // 兜底链（2026-11-21，Refs #19）：按 vtable 查本类的原函数 → 全局 → DXGI_ERROR_INVALID_CALL。
    // 本槽没有「按对象为键」的表（那是 present / resize_buffers 独有的更细粒度机制）。
    const set_fullscreen_state_fn original = original_set_fullscreen_state_for(swapchain);
    return original != nullptr
        ? original(swapchain, fullscreen, target)
        : DXGI_ERROR_INVALID_CALL;
}

HRESULT STDMETHODCALLTYPE hooked_get_fullscreen_state(IDXGISwapChain *swapchain, BOOL *fullscreen, IDXGIOutput **target)
{
    if (!is_hooked_game_swapchain(swapchain))
    {
        const get_fullscreen_state_fn original = original_get_fullscreen_state_for(swapchain);
        return original != nullptr ? original(swapchain, fullscreen, target) : DXGI_ERROR_INVALID_CALL;
    }
    // 兜底链同 hooked_set_fullscreen_state：按 vtable → 全局 → DXGI_ERROR_INVALID_CALL。
    const get_fullscreen_state_fn original = original_get_fullscreen_state_for(swapchain);
    return original != nullptr
        ? original(swapchain, fullscreen, target)
        : DXGI_ERROR_INVALID_CALL;
}

HRESULT STDMETHODCALLTYPE hooked_resize_buffers(
    IDXGISwapChain *swapchain,
    UINT buffer_count,
    UINT width,
    UINT height,
    DXGI_FORMAT format,
    UINT flags)
{
    if (!is_hooked_game_swapchain(swapchain))
    {
        const resize_buffers_fn original = original_resize_buffers_for(swapchain);
        return original != nullptr
            ? original(swapchain, buffer_count, width, height, format, flags)
            : DXGI_ERROR_INVALID_CALL;
    }
    DXGI_FORMAT effective_format = format;
    if (g_config.native_ldr_swapchain_unorm && format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
    {
        effective_format = DXGI_FORMAT_R8G8B8A8_UNORM;
        LOG_INFO(blog::cat::core, "native_ldr_resize_buffers_format from=29/R8G8B8A8_UNORM_SRGB to=28/R8G8B8A8_UNORM");
    }
    if (dlssg_dxgi_workaround_active() && swapchain != nullptr)
    {
        DXGI_SWAP_CHAIN_DESC current {};
        if (SUCCEEDED(swapchain->GetDesc(&current)))
        {
            const bool unchanged =
                (buffer_count == 0 || buffer_count == current.BufferCount) &&
                (width == 0 || width == current.BufferDesc.Width) &&
                (height == 0 || height == current.BufferDesc.Height) &&
                (format == DXGI_FORMAT_UNKNOWN || format == current.BufferDesc.Format) &&
                flags == current.Flags;
            if (unchanged)
            {
                static std::atomic_uint64_t skip_count = 0;
                const std::uint64_t count = skip_count.fetch_add(1, std::memory_order_relaxed) + 1;
                if (count == 1 || count % 16 == 0)
                {
                    LOG_INFO(blog::cat::coexist, "dlssg_dxgi_workaround skip_noop_resize_buffers count=" +
                        std::to_string(count) + " request=" +
                        std::to_string(buffer_count) + "/" + std::to_string(width) + "x" +
                        std::to_string(height) + " fmt=" + std::to_string(static_cast<UINT>(format)) +
                        " flags=" + std::to_string(flags));
                }
                return S_OK;
            }
        }
    }

    // 兜底链（2026-11-21，Refs #19；同日修正**顺序**，理由见下）：
    //   ① g_original_resize_buffers_by_vtable（按类 / 原 vtable）—— 优先
    //   ② g_original_resize_buffers_by_instance（按对象）—— 只在 ① 拿不到键或未命中时
    //   ③ g_original_resize_buffers（全局，首个交换链写下的那份）
    //
    // 为什么把「按对象」降到第二级：上一版让它优先，理由是「对象比类更具体」。在本仓库里这个
    //   理由**是错的** —— 更具体的代价是**键会被复用**。交换链销毁后对象地址会被复用，若复用给
    //   **另一个类**的新交换链，② 会命中旧类的函数体、配上新类的 this，正是 issue #19 的崩溃
    //   形态；而本提交同时把 ② 的登记条件放宽到「每条交换链一条」，等于把这条路的流量从
    //   「几乎为零」放大到「每链一条」，因此本处必须把它移出第一级。
    //   vtable 指针正常指向模块 .rdata 里按类归并的表，因此**不受对象地址复用影响**
    //   （限定条件与已知缺口见回调侧「类键的限定条件」那段：键是从按对象地址的表里查出来的，
    //   对象销毁后该表不清理 ⇒ 极端情形下会拿到陈旧记录；包装类自建 vtable 时每实例一张表，
    //   稳定性退化为堆分配寿命）。本处只调整查找顺序，未处理这两个缺口。
    // 为什么 ② 仍然保留（不删）：它是 key 拿不到时唯一的按实例兜底 —— 见
    //   current_original_vtable_key 的返回 nullptr 分支（已克隆却查不到原表，不应出现）。
    const resize_buffers_fn original_resize = original_resize_buffers_for(swapchain);

    const HRESULT result = original_resize != nullptr
        ? original_resize(swapchain, buffer_count, width, height, effective_format, flags)
        : DXGI_ERROR_INVALID_CALL;
    if (SUCCEEDED(result))
    {
        update_swapchain_backbuffer_resources(swapchain);
        apply_hdr_swapchain_force(swapchain);
        // 2026-12-19：ResizeBuffers 成功后重读后缓冲格式：
        //   ① 8-bit SDR 后缓冲 → 清零 ffx12 PQ 链的 HDR10 门控（NGX=OFF 构型也必须生效）；
        //   ② 交给 ngx 侧刷新格式（G10 判据依赖后缓冲格式；必须留在 ENABLE_NGX 守卫内，
        //      OFF 构型没有 NgxBackend.cpp，否则 LNK2019）。
        if (swapchain != nullptr)
        {
            // 2026-12-20（NGX Reflex Phase 1）：成功 resize 后通知 Reflex 重绑设备并丢弃未闭合帧；
            // 放在 GetDesc 成功块之外，避免 GetDesc 失败时漏掉 Reflex 重绑。
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
            ngx_reflex::on_resize(swapchain);
#endif
            DXGI_SWAP_CHAIN_DESC resized {};
            if (SUCCEEDED(swapchain->GetDesc(&resized)))
            {
                if (is_sdr_8bit_swapchain_format(resized.BufferDesc.Format))
                    ffx12::set_swapchain_hdr(false);
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
                if (is_sdr_8bit_swapchain_format(resized.BufferDesc.Format))
                {
                    ngx::set_swapchain_hdr(false);
                    ngx12::set_swapchain_hdr(false);
                }
                ngx::set_swapchain_format(resized.BufferDesc.Format);
                LOG_DEBUG(blog::cat::hdr, "ngx_swapchain_format_refresh source=ResizeBuffers format=" +
                    describe_dxgi_format(resized.BufferDesc.Format) +
                    " size=" + std::to_string(resized.BufferDesc.Width) + "x" +
                    std::to_string(resized.BufferDesc.Height));
#endif
            }
        }
    }
    return result;
}

HRESULT STDMETHODCALLTYPE hooked_resize_target(IDXGISwapChain *swapchain, const DXGI_MODE_DESC *target_parameters)
{
    if (!is_hooked_game_swapchain(swapchain))
    {
        const resize_target_fn original = original_resize_target_for(swapchain);
        return original != nullptr ? original(swapchain, target_parameters) : DXGI_ERROR_INVALID_CALL;
    }
    if (dlssg_dxgi_workaround_active())
    {
        static std::atomic_uint64_t skip_count = 0;
        const std::uint64_t count = skip_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count == 1 || count % 16 == 0)
        {
            std::string detail = "null";
            if (target_parameters != nullptr)
            {
                detail = std::to_string(target_parameters->Width) + "x" +
                    std::to_string(target_parameters->Height) + " fmt=" +
                    std::to_string(static_cast<UINT>(target_parameters->Format));
            }
            LOG_INFO(blog::cat::coexist, "dlssg_dxgi_workaround skip_resize_target count=" +
                std::to_string(count) + " target=" + detail);
        }
        return S_OK;
    }

    // 兜底链（2026-11-21，Refs #19）：按 vtable → 全局 → DXGI_ERROR_INVALID_CALL。
    const resize_target_fn original = original_resize_target_for(swapchain);
    return original != nullptr
        ? original(swapchain, target_parameters)
        : DXGI_ERROR_INVALID_CALL;
}

bool hdr_swapchain_spoof_active()
{
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    return g_config.hdr_swapchain_spoof;
#else
    // 发布构建：HDR 交换链伪装整块不参与编译 ⇒ 判据恒为假（键也不再读取）
    return false;
#endif
}

bool hdr_swapchain_force_active()
{
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    return g_config.hdr_swapchain_force;
#else
    // 发布构建：HDR 线性色彩空间强制整块不参与编译 ⇒ 判据恒为假（键也不再读取）
    return false;
#endif
}

bool is_sdr_8bit_swapchain_format(DXGI_FORMAT format)
{
    // 2026-12-19：交换链重建为 8-bit SDR 后缓冲时清除 PQ 链门控。
    // 不凭 R10G10B10A2 判 HDR：原神 SDR 的 pre-FSR2 颜色缓冲同样是 fmt 23。
    return format == DXGI_FORMAT_R8G8B8A8_UNORM ||
           format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
           format == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
           format == DXGI_FORMAT_B8G8R8A8_UNORM ||
           format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
           format == DXGI_FORMAT_B8G8R8A8_TYPELESS;
}

bool is_hdr10_color_space(DXGI_COLOR_SPACE_TYPE color_space)
{
    // PQ（G2084）本身即 HDR 传输函数，无条件成立。
    if (color_space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
        color_space == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020)
        return true;

    // G10（scRGB）需要额外条件：**假定**必须配合 FP16 后缓冲，才按 HDR 处理。
    //   ★ 2026-11-09（PR #12 审查 A-3）：不能无条件把 G10 判成 HDR。
    //     DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709（值 1）**正是 Windows 在
    //     「自动管理颜色」(ACM) 开启但显示器为 SDR 时对 SDR 交换链使用的标准值**
    //     ⇒ 无条件判 HDR 会把 SDR 内容喂成 IsHDR=1，违反本仓库既有裁决
    //     「宁可判 SDR 也不误报 HDR」（package.ini 的 NgxHdr 段 / NgxBackend.cpp 的
    //     resolve_is_hdr 上方「2026-12-01（NgxHdr 两态化）」段、NgxDecisions.h 的
    //     hdr_source_name —— 搜「invalid-fallback」，非法值一律回退 0；
    //     **按内容定位，不写绝对行号** —— 行号随改动漂移，写了必然过期）。
    //
    //   ★★ 「SDR 不会是 FP16」是**假设**，不是定理，不得当确定前提用。
    //      本仓库自己就有反例（就地引用）：
    //        · 颜色侧 2026-11-08 实测：SDR 会话给的是 R8G8B8A8_TYPELESS(27)，旧映射漏了它 ⇒ 不出图；
    //          同一处还列出 SDR 半浮点 R16G16B16A16_UNORM(11) / _SNORM(13) 为「真会出现」的格式
    //          （详见 NgxDepthSrvFmt.h 头部注释里的两条硬结论）
    //        · 真正撑住本判据的是**取值范围**，不是位深：真 scRGB HDR 需要用 >1.0
    //          表示超出 SDR 白点的亮度，只有 FLOAT(10) 有这个扩展范围；UNORM(11) 钳在
    //          [0,1]、SNORM(13) 钳在 [-1,1]，装不下超白点 ⇒ 它们即便 16-bit 也只能是 SDR。
    //          判据因此**刻意**只收 FLOAT(10) / TYPELESS(9)（可被当作 FLOAT 建视图），
    //          不收 UNORM(11)/SNORM(13)。
    //        · 证据等级：**E0**（读本仓库源码 + Windows SDK 头 dxgiformat.h:22-26/:37）。
    //          未做过「UNORM/SNORM 后缓冲 + G10 色空间」的实机组合实测 ⇒ 本判据是
    //          **未经 E2 证实的假设**，不是已验证结论。
    //        · 因此本判据只提供**充分性**（命中即判 HDR），不提供必要性（未命中不排除 HDR）。
    //
    //   ★★ **对本项目唯一目标程序，本分支实质不可达**。
    //      实机日志（2026-11-09 实机运行；SDR/HDR 各两份独立会话，逐字一致）：
    //        HDR 会话：ngx_hdr_decision is_hdr=1 src=swapchain mode=0 sw_known=1
    //                  sw_hdr=1 sw_fmt=24 color_fmt=23 depth_inv=1 flags=0xB
    //        SDR 会话：ngx_hdr_decision is_hdr=0 src=swapchain_format mode=0 sw_known=0
    //                  sw_hdr=0 sw_fmt=29 color_fmt=27 depth_inv=1 flags=0xA
    //      出处（实机运行日志；日志文件不入库，以下逐字行即证据本体）：
    //        HDR 会话：两份独立会话各命中 1 行，逐字一致（2026-11-09 实机）
    //        SDR 会话：两份独立会话各命中 2 行，逐字一致（2026-11-09 实机）
    //        （三行结论与上方逐字行一一对应，无需外部文件即可复核）
    //      ★ 2026-12-01（NgxHdr 两态化）：上面是**历史格式**的逐字引用，保留不改 ——
    //        sw_known / sw_hdr 两个字段已随 auto 四级探测链删除，当前格式见
    //        NgxBackend.cpp 的 build_create_flags 发射点（搜「ngx_hdr_decision is_hdr=」）。
    //        当前样例（两态，src 三值之一）：
    //        ngx_hdr_decision is_hdr=1 src=forced-on mode=1 sw_fmt=24 color_fmt=23 depth_inv=1 flags=0xB
    //        ngx_hdr_decision is_hdr=0 src=forced-off mode=0 sw_fmt=29 color_fmt=27 depth_inv=1 flags=0xA
    //      ★ 与 VERIFY_T8 的关系（勿再误判为「照 schema 补全」）：
    //        docs/agent/evidence/VERIFY_T8_NGXHDR_AUTODETECT.md 的帧率表只摘了 9 个字段
    //        中的 5 个（is_hdr / src / sw_fmt / color_fmt / flags），未列
    //        mode / sw_known / sw_hdr / depth_inv。那是**摘录省略**，不是字段不存在；
    //        以原始日志为准，两处**不矛盾**。本注释是逐字引用，未按 schema 补全。
    //      sw_fmt=24 = DXGI_FORMAT_R10G10B10A2_UNORM（dxgiformat.h:37），
    //      sw_fmt=29 = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB（dxgiformat.h:42）；
    //      而本分支要求 R16G16B16A16_FLOAT(10) / TYPELESS(9)（dxgiformat.h:22-23）。
    //      ⇒ 目标游戏后缓冲只有 8-bit(29) 与 10-bit(24) 两种形态，**均非 FP16**
    //        ⇒ 本分支恒为 false，是**死分支**。
    //      ⇒ 净效果 = **撤销 C 项（G10 支持），G10 一律判 SDR**；
    //        而不是「scRGB 已可判 HDR」。维护者不得据此认为该通路已可用。
    //      ⇒ 旁证（E2 日志 + E0 代码推理）：同一日志里 sw_hdr=1 与 sw_fmt=24 并存
    //        ⇒ 命中者只可能是上方 PQ(G2084) 分支（G10 分支在非 FP16 格式下恒 false；
    //        唯一例外是 SetColorSpace1 那一刻后缓冲恰为 16F，而全部实机日志中
    //        从未出现过 10/9）。即目标游戏的 HDR 走 PQ，不走 G10。
    //      ⇒ 只有「16F 后缓冲 + G10 色空间」的程序才会走到 true（目标游戏不在其列）。
    //      ⇒ 逃生舱：NgxHdr=1 强制 HDR（见 package.ini 的 NgxHdr 说明）。
    //
    //   ⇒ 判据 = G10 色空间 **且** 后缓冲格式为 R16G16B16A16_FLOAT(_TYPELESS)。
    //   ★ G10 在 dxgicommon.h 的 DXGI_COLOR_SPACE_TYPE 里只有一个成员：
    //     DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 = 1（即 scRGB，线性、P709 基色）。
    //     没有 STUDIO_G10，**也没有 G10_NONE_P2020 这个成员** —— 臆造它会让 MSVC 报
    //     C2065（2026-11-10 修复：合并后的 main 因此在 NGX ON 构型下编译失败）。
    if (color_space == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709)
    {
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
        const DXGI_FORMAT fmt = ngx::swapchain_format();
        return fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ||
               fmt == DXGI_FORMAT_R16G16B16A16_TYPELESS;
#else
        // NGX 关闭时无法读取后缓冲格式 ⇒ 保守判 SDR（不误报）。
        return false;
#endif
    }

    return false;
}

HRESULT STDMETHODCALLTYPE hooked_check_color_space_support(
    IDXGISwapChain3 *swapchain,
    DXGI_COLOR_SPACE_TYPE color_space,
    UINT *support)
{
    if (!is_hooked_game_swapchain(swapchain))
    {
        const check_color_space_support_fn original = original_check_color_space_support_for(swapchain);
        return original != nullptr ? original(swapchain, color_space, support) : DXGI_ERROR_INVALID_CALL;
    }
    void *const caller = _ReturnAddress();
    // 兜底链（2026-11-21，Refs #19）：按 vtable → 全局 → DXGI_ERROR_INVALID_CALL。
    // ★ 本槽**不能**像 hooked_set_hdr_metadata 那样在 spoof 为真时短路跳过原函数：
    //   它的原函数负责把 *support 填上（本函数随后只对 spoof 命中项 OR 标志位），
    //   先算 spoof 再跳过原函数会让 *support 保持调用方传入的旧值 ⇒ 调用方读到垃圾。
    //   这里「先调原函数、后算 spoof」是有意的顺序，不是遗漏。
    const check_color_space_support_fn original = original_check_color_space_support_for(swapchain);
    const HRESULT physical_hr = original != nullptr
        ? original(swapchain, color_space, support)
        : DXGI_ERROR_INVALID_CALL;
    const bool spoof = hdr_swapchain_spoof_active() && is_hdr10_color_space(color_space);
    if (spoof && support != nullptr)
        *support |= DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT;

#if defined(DX11FSRBRIDGE_COLOR_DIAGNOSTICS)
    const bool should_log = true;
#else
    const bool should_log = spoof;
#endif
    if (should_log)
    {
        LOG_DEBUG(blog::cat::hook, "dxgi_color_check swapchain=" + hex64(reinterpret_cast<std::uintptr_t>(swapchain)) +
            " caller=" + module_path_from_address(caller) +
            " requested=" + std::to_string(static_cast<unsigned>(color_space)) + "/" + color_space_name(color_space) +
            " physical_hr=" + hex64(static_cast<std::uint32_t>(physical_hr)) +
            " support=" + (support != nullptr ? hex64(*support) : std::string("null")) +
            " spoof=" + std::to_string(spoof ? 1 : 0));
    }
    return spoof ? S_OK : physical_hr;
}

HRESULT STDMETHODCALLTYPE hooked_set_color_space1(
    IDXGISwapChain3 *swapchain,
    DXGI_COLOR_SPACE_TYPE color_space)
{
    if (!is_hooked_game_swapchain(swapchain))
    {
        const set_color_space1_fn original = original_set_color_space1_for(swapchain);
        return original != nullptr ? original(swapchain, color_space) : DXGI_ERROR_INVALID_CALL;
    }
    void *const caller = _ReturnAddress();
    // 原实现在本调用点对 is_hdr10_color_space(color_space) **求值两次**
    //   （① spoof 判据、② ngx::set_swapchain_hdr 的实参）。该函数内部读
    //   ngx::swapchain_format()（atomic），两次求值之间可能被写方翻转
    //   ⇒「放行/拦截的判定」与「告诉 NGX 的状态」可能不是同一个结论。
    //   改为**一次求值、两处复用**：spoof 与 NGX 侧看到同一结果。
    const bool hdr10 = is_hdr10_color_space(color_space);
    const bool spoof = hdr_swapchain_spoof_active() && hdr10;
    ffx12::set_swapchain_hdr(hdr10);
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    // T-8：把 swapchain 的 HDR 状态告诉 NGX（本游戏 HDR 由注册表在启动时决定，不运行时切换）
    ngx::set_swapchain_hdr(hdr10);
    ngx12::set_swapchain_hdr(hdr10);
#endif
    const DXGI_COLOR_SPACE_TYPE physical_color_space = spoof
        ? DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709
        : color_space;
    // 兜底链（2026-11-21，Refs #19）：按 vtable → 全局 → DXGI_ERROR_INVALID_CALL。
    const set_color_space1_fn original = original_set_color_space1_for(swapchain);
    const HRESULT physical_hr = original != nullptr
        ? original(swapchain, physical_color_space)
        : DXGI_ERROR_INVALID_CALL;

#if defined(DX11FSRBRIDGE_COLOR_DIAGNOSTICS)
    const bool should_log = true;
#else
    const bool should_log = spoof;
#endif
    if (should_log)
    {
        LOG_DEBUG(blog::cat::hook, "dxgi_color_set swapchain=" + hex64(reinterpret_cast<std::uintptr_t>(swapchain)) +
            " caller=" + module_path_from_address(caller) +
            " requested=" + std::to_string(static_cast<unsigned>(color_space)) + "/" + color_space_name(color_space) +
            " physical=" + std::to_string(static_cast<unsigned>(physical_color_space)) + "/" + color_space_name(physical_color_space) +
            " physical_hr=" + hex64(static_cast<std::uint32_t>(physical_hr)) +
            " spoof=" + std::to_string(spoof ? 1 : 0));
    }
    return spoof ? S_OK : physical_hr;
}

HRESULT STDMETHODCALLTYPE hooked_set_hdr_metadata(
    IDXGISwapChain4 *swapchain,
    DXGI_HDR_METADATA_TYPE type,
    UINT size,
    void *metadata)
{
    if (!is_hooked_game_swapchain(swapchain))
    {
        const set_hdr_metadata_fn original = original_set_hdr_metadata_for(swapchain);
        return original != nullptr ? original(swapchain, type, size, metadata) : DXGI_ERROR_INVALID_CALL;
    }
    void *const caller = _ReturnAddress();
    const bool spoof = hdr_swapchain_spoof_active() && type == DXGI_HDR_METADATA_TYPE_HDR10;
    // 兜底链（2026-11-21，Refs #19）：按 vtable → 全局 → DXGI_ERROR_INVALID_CALL。
    // 注意 spoof 分支仍然最先短路（spoof 为真时**不调用**原函数），这与兜底链无关。
    const set_hdr_metadata_fn original = spoof ? nullptr : original_set_hdr_metadata_for(swapchain);
    const HRESULT physical_hr = spoof
        ? S_OK
        : (original != nullptr
            ? original(swapchain, type, size, metadata)
            : DXGI_ERROR_INVALID_CALL);

#if defined(DX11FSRBRIDGE_COLOR_DIAGNOSTICS)
    const bool should_log = true;
#else
    const bool should_log = spoof;
#endif
    // 发布构建下 should_log 恒为假：拼串整体下沉进 if，避免每帧白做格式化与模块扫描
    if (should_log)
    {
        std::ostringstream message;
        message << "dxgi_hdr_metadata swapchain=" << hex64(reinterpret_cast<std::uintptr_t>(swapchain))
            << " caller=" << module_path_from_address(caller)
            << " type=" << static_cast<unsigned>(type) << "/" << hdr_metadata_type_name(type)
            << " size=" << size
            << " physical_hr=" << hex64(static_cast<std::uint32_t>(physical_hr))
            << " spoof=" << (spoof ? 1 : 0);
        if (type == DXGI_HDR_METADATA_TYPE_HDR10 && metadata != nullptr && size >= sizeof(DXGI_HDR_METADATA_HDR10))
        {
            const auto &hdr10 = *static_cast<const DXGI_HDR_METADATA_HDR10 *>(metadata);
            message << " red=" << hdr10.RedPrimary[0] << "," << hdr10.RedPrimary[1]
                << " green=" << hdr10.GreenPrimary[0] << "," << hdr10.GreenPrimary[1]
                << " blue=" << hdr10.BluePrimary[0] << "," << hdr10.BluePrimary[1]
                << " white=" << hdr10.WhitePoint[0] << "," << hdr10.WhitePoint[1]
                << " max_mastering=" << hdr10.MaxMasteringLuminance
                << " min_mastering=" << hdr10.MinMasteringLuminance
                << " max_cll=" << hdr10.MaxContentLightLevel
                << " max_fall=" << hdr10.MaxFrameAverageLightLevel;
        }
        LOG_INFO(blog::cat::hdr, message.str());
    }
    return spoof ? S_OK : physical_hr;
}

void apply_hdr_swapchain_force(IDXGISwapChain *swapchain)
{
    if (!hdr_swapchain_force_active() || swapchain == nullptr)
        return;

    IDXGISwapChain3 *swapchain3 = nullptr;
    if (FAILED(swapchain->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void **>(&swapchain3))) ||
        swapchain3 == nullptr)
    {
        LOG_DEBUG(blog::cat::hdr, "dxgi_hdr_force unavailable reason=no_IDXGISwapChain3");
        return;
    }

    constexpr DXGI_COLOR_SPACE_TYPE requested_color_space = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    UINT support = 0;
    const HRESULT check_hr = swapchain3->CheckColorSpaceSupport(requested_color_space, &support);
    HRESULT set_hr = S_FALSE;
    if (SUCCEEDED(check_hr) && (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) != 0)
        set_hr = swapchain3->SetColorSpace1(requested_color_space);

    LOG_DEBUG(blog::cat::hdr, "dxgi_hdr_force requested=" + std::to_string(static_cast<unsigned>(requested_color_space)) + "/" +
        color_space_name(requested_color_space) +
        " check_hr=" + hex64(static_cast<std::uint32_t>(check_hr)) +
        " support=" + hex64(support) +
        " set_hr=" + hex64(static_cast<std::uint32_t>(set_hr)));
    swapchain3->Release();
}

void STDMETHODCALLTYPE hooked_ps_set_shader_resources(ID3D11DeviceContext *context, UINT start_slot, UINT count, ID3D11ShaderResourceView *const *views)
{
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (g_config.fsr2_translation_mode == 2 && g_config.fsr2_mode2_on_demand_state)
    {
        g_original_ps_set_shader_resources(context, start_slot, count, views);
        return;
    }
    if (g_config.fsr2_fast_state_tracking && g_config.fsr2_translation_mode == 2 &&
        g_mode2_fast_target_ps_hash.load(std::memory_order_relaxed) != 0)
    {
        g_original_ps_set_shader_resources(context, start_slot, count, views);
        return;
    }
    constexpr UINT tracked_slot_count = 7;
    if (start_slot < tracked_slot_count)
    {
        const UINT tracked_count = std::min(count, tracked_slot_count - start_slot);
        std::lock_guard lock(g_state_mutex);
        update_view_array(g_state.ps_srvs, start_slot, tracked_count, views, L"ps_srv");
    }
#else
    {
        std::lock_guard lock(g_state_mutex);
        update_view_array(g_state.ps_srvs, start_slot, count, views, L"ps_srv");
    }
#endif
    g_original_ps_set_shader_resources(context, start_slot, count, views);
}

void STDMETHODCALLTYPE hooked_vs_set_shader(ID3D11DeviceContext *context, ID3D11VertexShader *shader, ID3D11ClassInstance *const *class_instances, UINT class_instances_count)
{
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (g_config.fsr2_translation_mode == 2 && g_config.fsr2_mode2_on_demand_state)
    {
        g_original_vs_set_shader(context, shader, class_instances, class_instances_count);
        return;
    }
#endif
    const ShaderInfo shader_info = lookup_vertex_shader_info(shader);
    {
        std::lock_guard lock(g_state_mutex);
        g_state.current_vs_shader = reinterpret_cast<std::uint64_t>(shader);
        g_state.current_vs_hash = shader_info.hash;
        g_state.current_vs_size = shader_info.bytecode_size;
    }
    g_original_vs_set_shader(context, shader, class_instances, class_instances_count);
}

void STDMETHODCALLTYPE hooked_vs_set_constant_buffers(ID3D11DeviceContext *context, UINT start_slot, UINT count, ID3D11Buffer *const *buffers)
{
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (g_config.fsr2_translation_mode == 2 && g_config.fsr2_mode2_on_demand_state)
    {
        g_original_vs_set_constant_buffers(context, start_slot, count, buffers);
        return;
    }
#endif
    {
        std::lock_guard lock(g_state_mutex);
        update_constant_buffer_array(g_state.vs_cbs, start_slot, count, buffers);
    }
    g_original_vs_set_constant_buffers(context, start_slot, count, buffers);
}

void STDMETHODCALLTYPE hooked_ps_set_shader(ID3D11DeviceContext *context, ID3D11PixelShader *shader, ID3D11ClassInstance *const *class_instances, UINT class_instances_count)
{
    // 2026-12-04（CPU 热路径去锁）：无条件记录当前绑定的 PS 指针（1 次 relaxed store），
    // 供 on-demand PS 门控与 fsr2_family_should_skip_draw 无锁快查共用（所有构建构型一致）。
    // ⚠️ 已知局限（未验证）：这是全局影子，若多 immediate context 交替驱动，抓取可能读到
    //    另一 context 的 PS（与原 PS 门控同一权衡；本游戏实机未观测到多 immediate context）。
    g_on_demand_ps_key.store(reinterpret_cast<std::uint64_t>(shader), std::memory_order_relaxed);
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (g_config.fsr2_translation_mode == 2 && g_config.fsr2_mode2_on_demand_state)
    {
        g_original_ps_set_shader(context, shader, class_instances, class_instances_count);
        return;
    }
    const std::uint64_t fast_target_hash = g_mode2_fast_target_ps_hash.load(std::memory_order_relaxed);
    if (g_config.fsr2_fast_state_tracking && g_config.fsr2_translation_mode == 2 && fast_target_hash != 0)
    {
        const std::uint64_t shader_key = reinterpret_cast<std::uint64_t>(shader);
        const std::uint64_t target_key = g_mode2_fast_target_ps_key.load(std::memory_order_relaxed);
        g_current_ps_hash.store(shader_key == target_key ? fast_target_hash : 0, std::memory_order_relaxed);
        g_original_ps_set_shader(context, shader, class_instances, class_instances_count);
        return;
    }
#endif
    const ShaderInfo shader_info = lookup_pixel_shader_info(shader);
    g_current_ps_hash.store(shader_info.hash, std::memory_order_relaxed);
    {
        std::lock_guard lock(g_state_mutex);
        g_state.current_ps_shader = reinterpret_cast<std::uint64_t>(shader);
        g_state.current_ps_hash = shader_info.hash;
        g_state.current_ps_size = shader_info.bytecode_size;
    }
    g_original_ps_set_shader(context, shader, class_instances, class_instances_count);
}

void STDMETHODCALLTYPE hooked_ps_set_constant_buffers(ID3D11DeviceContext *context, UINT start_slot, UINT count, ID3D11Buffer *const *buffers)
{
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (g_config.fsr2_translation_mode == 2 && g_config.fsr2_mode2_on_demand_state)
    {
        g_original_ps_set_constant_buffers(context, start_slot, count, buffers);
        return;
    }
    if (g_config.fsr2_fast_state_tracking && g_config.fsr2_translation_mode == 2 &&
        g_mode2_fast_target_ps_hash.load(std::memory_order_relaxed) != 0)
    {
        g_original_ps_set_constant_buffers(context, start_slot, count, buffers);
        return;
    }
    if (start_slot == 0 && count != 0)
    {
        std::lock_guard lock(g_state_mutex);
        update_constant_buffer_array(g_state.ps_cbs, 0, 1, buffers);
    }
#else
    {
        std::lock_guard lock(g_state_mutex);
        update_constant_buffer_array(g_state.ps_cbs, start_slot, count, buffers);
    }
#endif
    g_original_ps_set_constant_buffers(context, start_slot, count, buffers);
}

void STDMETHODCALLTYPE hooked_cs_set_shader_resources(ID3D11DeviceContext *context, UINT start_slot, UINT count, ID3D11ShaderResourceView *const *views)
{
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (g_config.fsr2_translation_mode == 2 && g_config.fsr2_mode2_on_demand_state)
    {
        g_original_cs_set_shader_resources(context, start_slot, count, views);
        return;
    }
#endif
    {
        std::lock_guard lock(g_state_mutex);
        update_view_array(g_state.cs_srvs, start_slot, count, views, L"cs_srv");
    }
    g_original_cs_set_shader_resources(context, start_slot, count, views);
}

void STDMETHODCALLTYPE hooked_cs_set_uavs(ID3D11DeviceContext *context, UINT start_slot, UINT count, ID3D11UnorderedAccessView *const *views, const UINT *initial_counts)
{
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (g_config.fsr2_translation_mode == 2 && g_config.fsr2_mode2_on_demand_state)
    {
        g_original_cs_set_uavs(context, start_slot, count, views, initial_counts);
        return;
    }
#endif
    {
        std::lock_guard lock(g_state_mutex);
        update_uav_array(g_state.cs_uavs, start_slot, count, views);
    }
    g_original_cs_set_uavs(context, start_slot, count, views, initial_counts);
}

void STDMETHODCALLTYPE hooked_cs_set_shader(ID3D11DeviceContext *context, ID3D11ComputeShader *shader, ID3D11ClassInstance *const *class_instances, UINT class_instances_count)
{
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (g_config.fsr2_translation_mode == 2 && g_config.fsr2_mode2_on_demand_state)
    {
        g_original_cs_set_shader(context, shader, class_instances, class_instances_count);
        return;
    }
#endif
    const ShaderInfo shader_info = lookup_compute_shader_info(shader);
    {
        std::lock_guard lock(g_state_mutex);
        g_state.current_cs_shader = reinterpret_cast<std::uint64_t>(shader);
        g_state.current_cs_hash = shader_info.hash;
        g_state.current_cs_size = shader_info.bytecode_size;
    }
    g_original_cs_set_shader(context, shader, class_instances, class_instances_count);
}

void STDMETHODCALLTYPE hooked_cs_set_constant_buffers(ID3D11DeviceContext *context, UINT start_slot, UINT count, ID3D11Buffer *const *buffers)
{
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (g_config.fsr2_translation_mode == 2 && g_config.fsr2_mode2_on_demand_state)
    {
        g_original_cs_set_constant_buffers(context, start_slot, count, buffers);
        return;
    }
#endif
    {
        std::lock_guard lock(g_state_mutex);
        update_constant_buffer_array(g_state.cs_cbs, start_slot, count, buffers);
    }
    g_original_cs_set_constant_buffers(context, start_slot, count, buffers);
}

// 纹理钩子安装的统一谓词（2026-11-28，L2 #24② Stage 1）。
// 为什么必须收敛成一个函数：旧实现在 3 处各写一遍条件（install_device_hooks 两处 +
// ensure_context_device_texture_hook 一处）—— AGENTS.md §二.6 点名的历史 bug 就是
// "外层放行、内层 return ⇒ 钩子静默不装"。而 trace_texture_creates 与
// native_ldr_final_target_unorm 只在诊断构建里被读取（RELEASE_RUNTIME 下恒 false），
// 于是发布版从来没装过 CreateTexture2D 钩子；零拷贝（Ffx12ZeroCopy）要在发布版生效，
// 谓词里必须包含这个发布版读得到的键。
bool need_create_texture_hook()
{
    return g_config.trace_texture_creates || g_config.native_ldr_final_target_unorm ||
        g_config.ffx12_zero_copy
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
        || g_config.ngx_mv_precision_upgrade
#endif
        ;
}

// 2026-12-24（路线 A 生产化）：仅 NgxMvPrecisionUpgrade=1 时补挂 CreateSRV/UAV/RTV 槽位（7/8/9），
// 默认 0 时零额外 vtable 补丁，与改动前行为逐字节等价。
bool need_mv_precision_view_hooks()
{
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    return g_config.ngx_mv_precision_upgrade;
#else
    return false;
#endif
}

// 2026-12-04（CPU 热路径精简）：cb0 快照链（CreateBuffer / Map / Unmap / UpdateSubresource +
// register_cb0_for_jitter）安装的统一谓词。全仓审计证实 target_jitter_pixels 已为 0 调用者
// （抖动统一走 Fsr2Il2CppHook），其余 g_buffer_info / g_buffer_snapshots 读者全部位于非 Release
// 诊断转储或 g_config.ffx12_probe 下 ⇒ Release on-demand 默认模式无需 patch 这四个高频槽位。
// 说明（诚实记录）：帧数收益尚未经无诊断构建 + PresentMon 实测。
bool need_cb0_tracking_hooks()
{
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    return !(g_config.fsr2_translation_mode == 2 && g_config.fsr2_mode2_on_demand_state);
#else
    return true;
#endif
}

// 2026-12-18（角色描边倍率调节）：仅在非纯发布构建（需 dump / shader info）或显式启用
// 描边缩放（含 OutlineWidthScale=auto）时才挂 CreateVertexShader 钩子；默认 1.0 + z=auto 下纯 Release 保持零挂钩。
bool need_create_vertex_shader_hook()
{
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME) || defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    return true;
#else
    return outline_patcher::should_install_vs_hook(
        g_config.outline_width_auto,
        g_config.outline_width_scale,
        g_config.outline_z_offset_auto,
        g_config.outline_z_offset_scale);
#endif
}

bool need_create_sampler_hook()
{
    return sampler_mip_bias::need_create_sampler_hook();
}

bool need_ps_set_samplers_hook()
{
    return sampler_mip_bias::need_ps_set_samplers_hook();
}

bool need_device_extra_hooks()
{
    return need_create_texture_hook() || need_create_sampler_hook();
}

void ensure_context_device_texture_hook(ID3D11DeviceContext *context)
{
    if (!need_device_extra_hooks() || context == nullptr)
        return;

    // 2026-12-04（CPU 热路径去锁）：同一 context 已装过设备纹理钩子时直接返回，
    // 消除 Ffx12ZeroCopy=1 下每次 OMSetRenderTargets 的 GetDevice + 锁 + 哈希集合查找。
    const std::uintptr_t context_bits = reinterpret_cast<std::uintptr_t>(context);
    if (g_context_device_hook_fast_ctx.load(std::memory_order_acquire) == context_bits)
        return;

    ID3D11Device *device = nullptr;
    context->GetDevice(&device);
    if (device == nullptr)
        return;

    const std::uint64_t device_key = reinterpret_cast<std::uint64_t>(device);
    bool first_attempt = false;
    {
        std::lock_guard lock(g_context_device_hook_mutex);
        first_attempt = g_context_device_hook_attempts.insert(device_key).second;
    }
    if (first_attempt)
    {
        void **device_vtable = *reinterpret_cast<void ***>(device);
        LOG_INFO(blog::cat::core, "device_create_texture_entry device=" + hex64(device_key) +
            " entry=" + hex64(reinterpret_cast<std::uintptr_t>(device_vtable[k_idx_device_create_texture_2d])) +
            " expected=" + hex64(reinterpret_cast<std::uintptr_t>(&hooked_create_texture_2d)));
        install_device_hooks(device);
        LOG_DEBUG(blog::cat::hook, "context_device_texture_hook device=" + hex64(device_key));
    }
    g_context_device_hook_fast_ctx.store(context_bits, std::memory_order_release);
    device->Release();
}

void STDMETHODCALLTYPE hooked_om_set_blend_state(
    ID3D11DeviceContext *context,
    ID3D11BlendState *blend_state,
    const FLOAT blend_factor[4],
    UINT sample_mask)
{
    if (d3d12_proxy::is_sdr_ui_redirect_active())
    {
        d3d12_proxy::on_sdr_om_set_blend_state(context, blend_state, blend_factor, sample_mask);
        return;
    }
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    // 3D 阶段仅 1 次原子 load 早退；激活期交由 on_sdr_om_set_blend_state 唯一一次转发原函数。
    if (ngx_dlssg::is_sdr_ui_phase_active())
    {
        ngx_dlssg::on_sdr_om_set_blend_state(context, blend_state, blend_factor, sample_mask);
        return;
    }
#endif
    if (g_original_om_set_blend_state != nullptr)
        g_original_om_set_blend_state(context, blend_state, blend_factor, sample_mask);
}

void STDMETHODCALLTYPE hooked_om_set_render_targets(ID3D11DeviceContext *context, UINT count, ID3D11RenderTargetView *const *rtvs, ID3D11DepthStencilView *dsv)
{
    ensure_context_device_texture_hook(context);
    // 2026-12-18（NPC 名牌分流）：必须在 release_on_demand 早退之前同步当前 RTV[0] 归属。
    if (g_config.nameplate_overlay_split)
        nameplate_overlay::on_om_set_render_targets(count, rtvs, dsv);
    if (d3d12_proxy::is_sdr_ui_redirect_active())
    {
        d3d12_proxy::on_sdr_om_set_render_targets(context, count, rtvs, dsv);
        return;
    }
    // 2026-12-20（Phase 2B 真 4K HUD-less 抓帧）：同步追踪代理后缓冲绑定（未启用时仅一次原子读）。
    if (d3d12_proxy::is_hudless_enabled())
        d3d12_proxy::on_om_set_render_targets(count, rtvs);
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    // 2026-12-21（SDR UIAlpha 方法 A）：必须在 RELEASE_RUNTIME 早退前跟踪 RT 切离/切回后缓冲。
    if (ngx_dlssg::is_sdr_ui_phase_active())
    {
        ngx_dlssg::on_sdr_om_set_render_targets(
            context, count, reinterpret_cast<void *const *>(rtvs),
            d3d12_proxy::get_backbuffer_d11_raw(), false);
    }
#endif
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (g_config.fsr2_translation_mode == 2 && g_config.fsr2_mode2_on_demand_state)
    {
        g_original_om_set_render_targets(context, count, rtvs, dsv);
        return;
    }
    if (g_config.fsr2_fast_state_tracking && g_config.fsr2_translation_mode == 2 &&
        g_mode2_fast_target_ps_hash.load(std::memory_order_relaxed) != 0)
    {
        g_original_om_set_render_targets(context, count, rtvs, dsv);
        return;
    }
#endif
    ResourceInfo first_target {};
    {
        std::lock_guard lock(g_state_mutex);
        for (std::size_t i = 0; i < g_state.rtvs.size(); ++i)
            g_state.rtvs[i] = {};
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
        for (UINT i = 0; i < count && i < 2; ++i)
            read_resource_info(rtvs[i], L"rtv", g_state.rtvs[i]);
#else
        for (UINT i = 0; i < count && i < g_state.rtvs.size(); ++i)
            read_resource_info(rtvs[i], L"rtv", g_state.rtvs[i]);
        read_resource_info(dsv, L"dsv", g_state.dsv);
#endif
        first_target = g_state.rtvs[0];
    }
    record_hdr_composite_target_bind(first_target);
    g_original_om_set_render_targets(context, count, rtvs, dsv);
}

void STDMETHODCALLTYPE hooked_om_set_render_targets_and_uavs(
    ID3D11DeviceContext *context,
    UINT render_target_count,
    ID3D11RenderTargetView *const *render_targets,
    ID3D11DepthStencilView *depth_stencil,
    UINT uav_start_slot,
    UINT uav_count,
    ID3D11UnorderedAccessView *const *unordered_access_views,
    const UINT *uav_initial_counts)
{
    ensure_context_device_texture_hook(context);
    if (g_config.nameplate_overlay_split)
        nameplate_overlay::on_om_set_render_targets(render_target_count, render_targets, depth_stencil);
    if (d3d12_proxy::is_sdr_ui_redirect_active())
    {
        d3d12_proxy::on_sdr_om_set_render_targets_and_uavs(
            context, render_target_count, render_targets, depth_stencil,
            uav_start_slot, uav_count, unordered_access_views, uav_initial_counts);
        return;
    }
    if (d3d12_proxy::is_hudless_enabled())
        d3d12_proxy::on_om_set_render_targets(render_target_count, render_targets);
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    if (ngx_dlssg::is_sdr_ui_phase_active())
    {
        ngx_dlssg::on_sdr_om_set_render_targets(
            context, render_target_count, reinterpret_cast<void *const *>(render_targets),
            d3d12_proxy::get_backbuffer_d11_raw(),
            render_target_count == static_cast<UINT>(-1));
    }
#endif
    if (g_config.dx11_on12_swapchain)
    {
        ResourceInfo first_target {};
        {
            std::lock_guard lock(g_state_mutex);
            for (std::size_t i = 0; i < g_state.rtvs.size(); ++i)
                g_state.rtvs[i] = {};
            for (UINT i = 0; i < render_target_count && i < g_state.rtvs.size(); ++i)
                read_resource_info(render_targets[i], L"rtv_uav", g_state.rtvs[i]);
            read_resource_info(depth_stencil, L"dsv_uav", g_state.dsv);
            first_target = g_state.rtvs[0];
        }
        record_hdr_composite_target_bind(first_target);
    }
    g_original_om_set_render_targets_and_uavs(
        context,
        render_target_count,
        render_targets,
        depth_stencil,
        uav_start_slot,
        uav_count,
        unordered_access_views,
        uav_initial_counts);
}

void STDMETHODCALLTYPE hooked_dispatch(ID3D11DeviceContext *context, UINT group_x, UINT group_y, UINT group_z)
{
    if (g_internal_bridge_dispatch)
    {
        // 桥自己发起的 dispatch 不算游戏侧开销（且它已在 upscale 段内被计入）。
        g_original_dispatch(context, group_x, group_y, group_z);
        return;
    }

    // 【诊断】PerfProbe：compute dispatch 钩子整体（**抽样**计时）。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_probe::SampledScope perf_scope(perf_probe::Segment::dispatch_hook,
                                        perf_probe::dispatch_call_counter(),
                                        perf_probe::dispatch_sample_counter(),
                                        perf_probe::draw_sample_stride());
    perf_probe::maybe_flush();
#endif

#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    record_color_source_call("dispatch", group_x, group_y, group_z);
#endif

    if (g_config.log_all_dispatch)
        LOG_INFO(blog::cat::core, "dispatch groups=" + std::to_string(group_x) + "x" + std::to_string(group_y) + "x" + std::to_string(group_z));

    if (g_config.log_interesting_dispatch_details && should_log_interesting_dispatch(group_x, group_y, group_z))
        log_interesting_dispatch_details(group_x, group_y, group_z);

#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (const auto candidate = build_dispatch_candidate(group_x, group_y, group_z))
    {
        LOG_INFO(blog::cat::core, "fsr_candidate frame=" + std::to_string(candidate->frame_index) +
            " render=" + std::to_string(candidate->render_width) + "x" + std::to_string(candidate->render_height) +
            " output=" + std::to_string(candidate->output_width) + "x" + std::to_string(candidate->output_height) +
            " cs=" + hex64(candidate->compute_shader) +
            " color=" + hex64(candidate->color.resource_key) +
            " motion=" + hex64(candidate->motion.resource_key) +
            " depth=" + hex64(candidate->depth.resource_key) +
            " out=" + hex64(candidate->output.resource_key));
    }
#endif

#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    record_similarity_dispatch(group_x, group_y, group_z);
#endif
    g_original_dispatch(context, group_x, group_y, group_z);
}

struct TargetUpscalerDrawInfo
{
    std::uint32_t render_width = 0;
    std::uint32_t render_height = 0;
    std::uint32_t output_width = 0;
    std::uint32_t output_height = 0;
    std::uint64_t constant_buffer_key = 0;
    std::uint64_t color_resource_key = 0;
    std::uint64_t motion_resource_key = 0;
    std::uint32_t color_srv_slot = 0;
    std::uint32_t depth_srv_slot = 2;
    std::uint32_t motion_srv_slot = 3;
    std::uint32_t transparency_srv_slot = UINT_MAX;
    std::uint32_t output_rtv_slot = 1;
};

// 接管路径指纹缓存（正缓存）：缓存"识别成功"的资源特征指纹 → 布局。
// 键 = 特征值（尺寸/格式/槽位组合，非指针）——UI 切换/视图地址复用无关。
// 命中：按缓存布局读少量视图验证指纹 → 直接构造 info（省 9 视图完整读取）。
struct UpscalerPathCacheEntry
{
    std::uint32_t color_slot = 0;
    std::uint32_t depth_slot = 2;
    std::uint32_t motion_slot = 3;
    std::uint32_t transparency_slot = UINT_MAX;
    std::uint32_t output_rtv_slot = 1;
    std::uint32_t output_w = 0;
    std::uint32_t output_h = 0;
    std::uint32_t output_fmt = 0;
};

// 2026-11-27（热路径去锁）：正缓存从「unordered_map + 每-draw 加锁遍历」改成
//   **写侧定长数组 + 读侧 TLS 副本**：
//   - 写侧只在**识别成功**时重建（每帧至多一次），持 `g_upscaler_path_cache_mutex`；
//     写完把 `g_upscaler_path_cache_version` +1（release）作为发布信号。
//   - 读侧（快路径）先比版本号，**相等就直接用本线程副本**——零锁、零原子竞争；
//     只有版本变了才取一次锁刷新副本（每线程、每次重建一次）。
//   为什么这样是安全的：副本里存的是"布局 + 值指纹"，命中后仍要用当前实际的 RTV/SRV
//   重新算指纹并比对（见 `try_upscaler_path_cache_fast`）⇒ 读到旧副本最多是**未命中**，
//   不会把错误的布局当成命中。
constexpr std::size_t k_upscaler_path_cache_slots = 8;
struct UpscalerPathCacheSlot
{
    std::uint64_t fingerprint = 0;
    UpscalerPathCacheEntry entry;
};
std::mutex g_upscaler_path_cache_mutex;   // 只保护写侧与读侧刷新（不在每-draw 路径上）
UpscalerPathCacheSlot g_upscaler_path_cache[k_upscaler_path_cache_slots] {};
std::uint32_t g_upscaler_path_cache_count = 0;    // 写侧计数（持锁访问）
std::uint32_t g_upscaler_path_cache_cursor = 0;   // 淘汰游标（FIFO，见写侧注释）
std::atomic<std::uint64_t> g_upscaler_path_cache_version { 0 };

struct UpscalerPathCacheSnapshot
{
    std::uint64_t version = 0;
    std::uint32_t count = 0;
    UpscalerPathCacheSlot slots[k_upscaler_path_cache_slots] {};
};
thread_local UpscalerPathCacheSnapshot t_upscaler_path_cache;

// 取锁刷新本线程副本（只在版本变化时调用一次）。
// ★ 顺序：**先读版本、再拷内容**。反过来（拷完再读版本）可能把"比实际内容更新"的版本号
//   写进副本 ⇒ 下一轮版本相等、不再刷新，副本就永远落后一次写入（只会造成未命中，
//   但属于"能修就修"的自证不一致）。先读版本最坏是下一轮多刷一次，方向安全。
void refresh_upscaler_path_cache_snapshot()
{
    std::lock_guard lock(g_upscaler_path_cache_mutex);
    const std::uint64_t version = g_upscaler_path_cache_version.load(std::memory_order_relaxed);
    t_upscaler_path_cache.count = g_upscaler_path_cache_count;
    for (std::uint32_t i = 0; i < g_upscaler_path_cache_count; ++i)
        t_upscaler_path_cache.slots[i] = g_upscaler_path_cache[i];
    t_upscaler_path_cache.version = version;
}

std::uint64_t upscaler_path_fingerprint(
    const std::array<ResourceInfo, 7> &inputs,
    const std::array<ResourceInfo, 2> &outputs,
    const TargetUpscalerDrawInfo &info)
{
    std::uint64_t h = 14695981039346656037ull;
    const auto mix = [&h](std::uint64_t v) { h ^= v; h *= 1099511628211ull; };
    const auto mix_info = [&mix](const ResourceInfo &r)
    {
        mix(static_cast<std::uint64_t>(r.width));
        mix(static_cast<std::uint64_t>(r.height));
        mix(static_cast<std::uint64_t>(r.format));
    };
    mix(static_cast<std::uint64_t>(info.color_srv_slot));
    mix(static_cast<std::uint64_t>(info.motion_srv_slot));
    mix(static_cast<std::uint64_t>(info.depth_srv_slot));
    mix(static_cast<std::uint64_t>(info.output_rtv_slot));
    mix_info(inputs[info.color_srv_slot]);
    mix_info(inputs[info.motion_srv_slot]);
    mix_info(inputs[info.depth_srv_slot]);
    mix_info(outputs[0]);
    mix_info(outputs[1]);
    return h;
}

// 快速路径：正缓存命中（output 特征匹配 + 按缓存布局读 3 SRV 指纹验证）→ 直接构造 info。
//
// ⚠️ 2026-09-27（B106）：新增出参 `out0_info`。理由与等价性：
//   本函数**本来就必须**先读一次 RTV[0]（output 特征匹配的前提），而调用方在"快路径未命中"
//   之后**还要**再读**同一个** RTV[0] 作为 `outputs[0]`。同一个视图对象在同一次调用内
//   读取两次，字段逐位相同（`read_resource_info` 是纯读：视图→资源在创建后不可变，
//   `kind` 形参本身未被使用；读失败时两次都得到空 info）⇒ 把第一次的结果交回调用方复用，
//   **不改变任何判定**，只是少付一次 `GetResource+GetType+QI+GetDesc+QI+GetDesc`。
std::optional<TargetUpscalerDrawInfo> try_upscaler_path_cache_fast(
    ID3D11RenderTargetView *const *render_targets,
    ID3D11ShaderResourceView *const *shader_resources,
    ResourceInfo &out0_info)
{
    ResourceInfo out0 {};
    // ⚠️ B106：用 `safe_read_resource_info_counted`（只多记一次工作量计数）——
    // 本函数在内省路径上，读的视图数正是"优化到底少做了多少工作"要对比的量。
    safe_read_resource_info_counted(render_targets[0], L"fsr2_path_out", out0);
    out0_info = out0; // 交回调用方（见上：等价性论证）
    if (out0.resource_key == 0)
        return std::nullopt;

    // 2026-11-27：热路径**不加锁**——版本号没变就直接读本线程副本（见缓存声明处的说明）。
    const std::uint64_t cache_version = g_upscaler_path_cache_version.load(std::memory_order_acquire);
    if (t_upscaler_path_cache.version != cache_version)
        refresh_upscaler_path_cache_snapshot();

    for (std::uint32_t slot_index = 0; slot_index < t_upscaler_path_cache.count; ++slot_index)
    {
        const UpscalerPathCacheSlot &slot = t_upscaler_path_cache.slots[slot_index];
        const UpscalerPathCacheEntry &entry = slot.entry;
        if (entry.output_w != out0.width || entry.output_h != out0.height ||
            entry.output_fmt != static_cast<std::uint32_t>(out0.format))
            continue; // output 段不匹配：跳过（避免按旧布局读 SRV）

        ResourceInfo color {}, motion {}, depth {};
        safe_read_resource_info_counted(shader_resources[entry.color_slot], L"fsr2_path_color", color);
        safe_read_resource_info_counted(shader_resources[entry.motion_slot], L"fsr2_path_motion", motion);
        safe_read_resource_info_counted(shader_resources[entry.depth_slot], L"fsr2_path_depth", depth);
        if (color.resource_key == 0 || motion.resource_key == 0 || depth.resource_key == 0)
            continue;

        ResourceInfo out1 {};
        if (entry.output_rtv_slot < 2)
            safe_read_resource_info_counted(render_targets[entry.output_rtv_slot], L"fsr2_path_out1", out1);

        std::uint64_t h = 14695981039346656037ull;
        const auto mix = [&h](std::uint64_t v) { h ^= v; h *= 1099511628211ull; };
        const auto mix_info = [&mix](const ResourceInfo &r)
        {
            mix(static_cast<std::uint64_t>(r.width));
            mix(static_cast<std::uint64_t>(r.height));
            mix(static_cast<std::uint64_t>(r.format));
        };
        mix(static_cast<std::uint64_t>(entry.color_slot));
        mix(static_cast<std::uint64_t>(entry.motion_slot));
        mix(static_cast<std::uint64_t>(entry.depth_slot));
        mix(static_cast<std::uint64_t>(entry.output_rtv_slot));
        mix_info(color);
        mix_info(motion);
        mix_info(depth);
        mix_info(out0);
        mix_info(out1);
        if (h != slot.fingerprint)
            continue;

        TargetUpscalerDrawInfo info;
        info.render_width = color.width;
        info.render_height = color.height;
        info.output_width = out0.width;
        info.output_height = out0.height;
        info.color_srv_slot = entry.color_slot;
        info.depth_srv_slot = entry.depth_slot;
        info.motion_srv_slot = entry.motion_slot;
        info.transparency_srv_slot = entry.transparency_slot;
        info.output_rtv_slot = entry.output_rtv_slot;
        info.color_resource_key = color.resource_key;
        info.motion_resource_key = motion.resource_key;
        // 命中不再回写 `last_hit_tick`：读的是线程副本，写回传不回写侧。淘汰策略因此
        // 明确为 FIFO（见写侧注释），不再假装是 LRU。
        return info;
    }
    return std::nullopt;
}

// cb0 注册（jitter map/unmap 快照链自愈）——完整识别与快速路径共用
void register_cb0_for_jitter(ID3D11Buffer *constant_buffer)
{
    if (!need_cb0_tracking_hooks() || constant_buffer == nullptr)
        return;
    D3D11_BUFFER_DESC desc {};
    constant_buffer->GetDesc(&desc);
    const std::uint64_t key = reinterpret_cast<std::uint64_t>(constant_buffer);
    g_trace_ps_cb0_key.store(key, std::memory_order_relaxed);
    if (key != 0 && desc.ByteWidth != 0)
    {
        std::lock_guard lock(g_buffer_info_mutex);
        BufferInfo &registered = g_buffer_info[key];
        if (registered.resource_key == 0)
        {
            registered.resource_key = key;
            registered.byte_width = desc.ByteWidth;
            registered.bind_flags = desc.BindFlags;
            registered.usage = desc.Usage;
            LOG_DEBUG(blog::cat::upscale, "mode2_on_demand_cb0_registered key=" + hex64(key) +
                " bytes=" + std::to_string(desc.ByteWidth));
        }
    }
}

DXGI_FORMAT resource_view_or_format(const ResourceInfo &info)
{
    return info.view_format != DXGI_FORMAT_UNKNOWN ? info.view_format : info.format;
}

bool fsr_feature_depth(const ResourceInfo &info)
{
    switch (resource_view_or_format(info))
    {
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        return true;
    default:
        return info.format == DXGI_FORMAT_R32G8X24_TYPELESS;
    }
}

bool fsr_feature_color(const ResourceInfo &info)
{
    switch (resource_view_or_format(info))
    {
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_UNORM: // 路线 A 升格后的 16-bit 颜色池
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
        return true;
    default:
        return false;
    }
}

bool fsr_feature_motion(const ResourceInfo &info)
{
    switch (resource_view_or_format(info))
    {
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM: // Genshin's square-encoded MV surface
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_UNORM: // 路线 A 升格后的 16-bit motion 池
        return true;
    default:
        return false;
    }
}

bool fsr_feature_transparency(const ResourceInfo &info)
{
    switch (resource_view_or_format(info))
    {
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
        return true;
    default:
        return false;
    }
}

template <std::size_t SrvCount, std::size_t RtvCount>
std::optional<TargetUpscalerDrawInfo> identify_target_upscaler_resources(
    const std::array<ResourceInfo, SrvCount> &srvs,
    const std::array<ResourceInfo, RtvCount> &rtvs,
    std::uint32_t viewport_width, std::uint32_t viewport_height,
    std::uint32_t cb0_bytes, std::uint64_t cb0_key)
{
    if (cb0_bytes < 464 || viewport_width == 0 || viewport_height == 0)
        return std::nullopt;

    int output_slot = -1;
    int output_score = -1;
    for (std::size_t i = 0; i < RtvCount; ++i)
    {
        const ResourceInfo &candidate = rtvs[i];
        if (candidate.resource_key == 0 || candidate.width != viewport_width ||
            candidate.height != viewport_height || !fsr_feature_color(candidate))
            continue;
        int score = 1;
        const DXGI_FORMAT format = resource_view_or_format(candidate);
        if (format == DXGI_FORMAT_R10G10B10A2_UNORM || format == DXGI_FORMAT_R11G11B10_FLOAT ||
            format == DXGI_FORMAT_R16G16B16A16_FLOAT)
            score += 4;
        if (score > output_score)
        {
            output_slot = static_cast<int>(i);
            output_score = score;
        }
    }
    if (output_slot < 0)
        return std::nullopt;
    const ResourceInfo &output = rtvs[output_slot];

    int weight_count = 0;
    for (const ResourceInfo &srv : srvs)
    {
        weight_count += srv.resource_key != 0 && srv.width == 16 && srv.height == 16 ? 1 : 0;
    }
    if (weight_count == 0)
        return std::nullopt;

    int depth_slot = -1;
    for (std::size_t i = 0; i < SrvCount; ++i)
    {
        if (srvs[i].resource_key != 0 && fsr_feature_depth(srvs[i]))
        {
            depth_slot = static_cast<int>(i);
            break;
        }
    }
    if (depth_slot < 0)
        return std::nullopt;
    const ResourceInfo &depth = srvs[depth_slot];

    int color_slot = -1, motion_slot = -1, transparency_slot = -1;
    int color_score = -1, motion_score = -1, transparency_score = -1;
    for (std::size_t i = 0; i < SrvCount; ++i)
    {
        const ResourceInfo &candidate = srvs[i];
        if (candidate.resource_key == 0 || candidate.width != depth.width ||
            candidate.height != depth.height || static_cast<int>(i) == depth_slot ||
            (candidate.width == 16 && candidate.height == 16))
            continue;
        if (fsr_feature_color(candidate))
        {
            int score = 1;
            const DXGI_FORMAT format = resource_view_or_format(candidate);
            if (format == DXGI_FORMAT_R11G11B10_FLOAT || format == DXGI_FORMAT_R16G16B16A16_FLOAT)
                score += 4;
            if (i == 0) score += 2; // known layout is only a tie-breaker, never a requirement
            if (score > color_score) { color_score = score; color_slot = static_cast<int>(i); }
        }
        if (fsr_feature_motion(candidate))
        {
            int score = 1;
            const DXGI_FORMAT format = resource_view_or_format(candidate);
            if (format == DXGI_FORMAT_R16G16_FLOAT || format == DXGI_FORMAT_R16G16_SNORM ||
                format == DXGI_FORMAT_R32G32_FLOAT) score += 4;
            if (i == 3) score += 2; // tie-breaker for the observed game layout
            if (score > motion_score) { motion_score = score; motion_slot = static_cast<int>(i); }
        }
        if (fsr_feature_transparency(candidate))
        {
            int score = 1;
            if (i == 4) score += 2; // observed layout only breaks ties
            if (score > transparency_score)
            {
                transparency_score = score;
                transparency_slot = static_cast<int>(i);
            }
        }
    }
    if (color_slot < 0 || motion_slot < 0 || color_slot == motion_slot)
        return std::nullopt;
    const ResourceInfo &color = srvs[color_slot];
    // 2026-12-19（1.0 黑屏根因修复）：动态兜底签名仅服务严格超分（render < output）。
    // 实机 1.0 日志 fsr2_id_sig 证明无关全分辨率 pass（by=dynamic slots=4/0/1/0
    // fmts=c23/d19/m48/o0_26/o1_39）会抢走每帧唯一 Render token，导致真实累积 pass
    // （by=fixed slots=0/2/3/1）拿到 NO_TOKEN 被 fail-closed 吞掉而黑屏；
    // 1:1 Native AA 实际由 fixed_slot_identify 精确命中，故此处只放行严格超分。
    if ((color.width >= output.width && color.height >= output.height) ||
        color.width > output.width || color.height > output.height)
        return std::nullopt;

    // 2026-12-19（1.0 黑屏 / 0.9 崩溃根因修复）：render == output 时，color/depth/motion/transparency
    // 自身也等于 output 尺寸；旧实现在选槽前统计 history_count，导致无历史纹理的 render-size 非累积
    // pass（实机 out_fmt=26）被误判为 FSR2 累积 pass 并抢走 Render token。现在只计独立历史槽位。
    int history_count = 0;
    for (std::size_t i = 0; i < SrvCount; ++i)
    {
        const int idx = static_cast<int>(i);
        if (idx == depth_slot || idx == color_slot || idx == motion_slot || idx == transparency_slot)
            continue;
        const ResourceInfo &srv = srvs[i];
        if (srv.resource_key != 0 && !(srv.width == 16 && srv.height == 16) &&
            srv.width == output.width && srv.height == output.height)
        {
            ++history_count;
        }
    }
    if (history_count < 2)
        return std::nullopt;

    return TargetUpscalerDrawInfo {
        color.width, color.height, output.width, output.height, cb0_key,
        color.resource_key, srvs[motion_slot].resource_key,
        static_cast<std::uint32_t>(color_slot), static_cast<std::uint32_t>(depth_slot),
        static_cast<std::uint32_t>(motion_slot),
        transparency_slot >= 0 ? static_cast<std::uint32_t>(transparency_slot) : UINT_MAX,
        static_cast<std::uint32_t>(output_slot)};
}

std::optional<TargetUpscalerDrawInfo> inspect_target_upscaler_draw(UINT element_count)
{
    if (element_count != 3)
        return std::nullopt;
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    const std::uint64_t fast_target_hash = g_mode2_fast_target_ps_hash.load(std::memory_order_relaxed);
    if (g_config.fsr2_fast_state_tracking && g_config.fsr2_translation_mode == 2 && fast_target_hash != 0 &&
        g_current_ps_hash.load(std::memory_order_relaxed) != fast_target_hash)
    {
        return std::nullopt;
    }
#endif

    std::lock_guard lock(g_state_mutex);
    if (g_state.current_ps_hash == 0)
        return std::nullopt;

    const auto identified = identify_target_upscaler_resources(
        g_state.ps_srvs, g_state.rtvs, g_state.viewport_width, g_state.viewport_height,
        g_state.ps_cbs[0].byte_width, g_state.ps_cbs[0].resource_key);
    if (!identified)
        return std::nullopt;

    if (g_state.current_ps_hash != g_config.target_pixel_shader_hash)
    {
        static std::atomic_bool fallback_shader_logged { false };
        if (!fallback_shader_logged.load(std::memory_order_relaxed) &&
            !fallback_shader_logged.exchange(true, std::memory_order_relaxed))
        {
            LOG_DEBUG(blog::cat::upscale, "target_upscaler_signature_fallback ps=" + hex64(g_state.current_ps_hash) +
                " configured=" + hex64(g_config.target_pixel_shader_hash));
        }
    }

    g_trace_ps_cb0_key.store(g_state.ps_cbs[0].resource_key, std::memory_order_relaxed);
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (g_config.fsr2_fast_state_tracking && g_config.fsr2_translation_mode == 2 && fast_target_hash == 0)
    {
        g_mode2_fast_target_ps_hash.store(g_state.current_ps_hash, std::memory_order_relaxed);
        g_mode2_fast_target_ps_key.store(g_state.current_ps_shader, std::memory_order_relaxed);
        LOG_DEBUG(blog::cat::upscale, "mode2_fast_target_learned ps=" + hex64(g_state.current_ps_hash));
    }
#endif

    // 【B109 保险】识别成功点 ④（g_state 镜像路径）：这条路径**代码上**在本函数第一行就
    // 拒绝了非 3（`element_count != 3 ⇒ nullopt`）⇒ 检查在此**必然成立**；它与另外三处
    // 一起构成"所有识别成功路径都检查过"的完整覆盖（将来若有人放宽上面那个判据，
    // 这里就会立刻把入口过滤器自我证伪掉，而不是静默缩小识别集合）。
    perf_probe::note_draw_identified_element_count(element_count, perf_probe::DrawEntryKind::mirror,
                                                   false);

    return identified;
}

#if defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
// mode 2 的按需识别路径：不依赖 Set 钩子维护的 g_state 镜像，在候选 draw 现场直接查询
// 状态并做完整签名校验。两段式：先用"双 RTV"预筛掉绝大多数 draw（TAAU 签名要求
// 同时绑定 output_metadata 与 output_color 两个 RTV），再对剩余候选做全量内省。
// ⚠️ **B109 更正（原文：`element_count` 不硬性要求 3）**：本函数体**从头到尾不读**
// `element_count`（两套签名也不吃它）⇒ 识别结果只取决于当时的 D3D 状态；但真机
// 元素数直方图证明"`count == 3` 是唯一有 hits 的桶"（`outside_hits = 0`）⇒ 因此
// **入口处**加了 `element_count != 3` 的早退（见下方入口级过滤那一大段注释）。
// 它不是代码级等价（上面那句"不硬性要求 3"就是证据）⇒ 配套**自我证伪保险 + canary**。
// 双 RTV 预筛前置（任意 draw 低成本 2 COM），单 RTV 直接拒绝（安全）。
// 不做任何 shader hash 过滤，因此技能等使用不同 shader 的 TAAU 路径同样能被识别。
std::optional<TargetUpscalerDrawInfo> inspect_target_upscaler_draw_on_demand(
    ID3D11DeviceContext *context,
    UINT element_count,
    const perf_probe::DrawShapeMarkArmed &draw_shape_mark = perf_probe::DrawShapeMarkArmed {},
    const perf_probe::DrawEntryAdmit *prechecked_entry_admit = nullptr)
{
    // 【诊断】B106 漏斗（默认关，跟 `PerfProbe` 总开关）：给这条函数的**每一道判定**
    // 之后"还剩多少"记一个抽样计数 ⇒ 才能回答"哪一道最便宜且最有区分度"。
    //   - 一次采样的决定在这里定死，之后每个阶段只在这个决定为真时自增
    //     ⇒ 各阶段必然来自同一批调用，相邻两级相减就是这一道拦下的量；
    //   - 漏斗的**形状与判定顺序无关**（每个阶段计的是"满足前 k 条纯谓词的 draw 数"）
    //     ⇒ 本轮的漏斗读数和旧顺序下的漏斗读数**是同一批集合**；
    //   - 探针关时：构造里只有一次 relaxed 读，`mark()` 是可预测的空分支（不加原子操作）。
    // 见 `PerfProbe.h` 的 `FunnelStage` / `FunnelScope`。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_probe::FunnelScope perf_funnel;
    perf_funnel.mark(perf_probe::FunnelStage::entry);
#endif

    // =======================================================================
    // 【正式功能】B109 入口级过滤：**在进内省之前**用调用实参淘汰。
    //
    //   判据：`element_count != 3` ⇒ 直接 `return std::nullopt`（**零 COM 调用**）。
    //         `element_count` 就是两个钩子入口传进来的实参 —— 索引绘制是 `IndexCount`
    //         （`hooked_draw_indexed`）、非索引绘制是 `VertexCount`（`hooked_draw`）。
    //
    //   真机依据（用户实测 `perf_probe_draw_shape_draw` 第 4 行元素数直方图）：
    //     `elem_ix 3: 2490/249` 与 `elem_dr 3: 6997/250` 是**唯一有 hits 的两个桶**
    //     （calls/hits），其余区间（6 / 12 / 17-31 / 32-63 / … / 32768+）hits **全为 0**
    //     ⇒ 样本内约 6000 次识别**全部**满足 `count == 3`（`outside_hits = 0`）；
    //     ⇒ 每区间约 121,100 次调用里约 111,613 次可拒（**92.2%**）
    //     ⇒ 省 `0.45 µs × 490 draws/帧 × 92.2% ≈ 203 µs/帧`（正是那 ~10 fps 的量级）。
    //
    //   ⚠️ **等价性（代码级，必须说清）**：`element_count` 在本函数体内**一次都没被读**
    //      （它只是形参；下面两套签名 `fixed_slot_identify` /
    //      `identify_target_upscaler_resources` 都**不检查**它，函数上方注释也明说
    //      "不硬性要求 3"）⇒ 一次绘制的识别结果**只取决于当时的 D3D 状态**
    //      （RTV/SRV/cb0/视口/正缓存），与它的元素数**无因果关系**。
    //      ⇒ 本条判据**不是**代码级等价：它拒掉的调用在**代码上不排除**"状态恰好也匹配"
    //      的可能（真机 `outside_hits = 0` 是唯一的经验支撑）。
    //      ⇒ 所以它必须带**自我证伪保险**（见下方两处识别成功点的
    //      `note_draw_identified_element_count`）与 **canary 抽样放行**
    //      （`DrawEntryFilterCanary`，默认 64 ⇒ 保险可观测）。两者都在 `PerfProbe.h`。
    //
    //   ⚠️ 位置刻意在 `FunnelStage::entry` 之后、`context` 判空之前：
    //      - 漏斗行的 `calls=` / `sampled=` / `entry=` 口径与 B106/B108 **逐位不变**
    //        （仍 = "钩子调用内省的次数"）⇒ 跨版本 A/B 可比，且 `views_per_call` 会因为
    //        `views` 少了 92% 而**明显下降**（这正是"少做了工作"的硬证据）；
    //      - 判据本身只有一次比较，放在最前面没有任何额外代价。
    //
    //   状态（是否被自我证伪、拒掉多少、canary 放行多少）由 `perf_probe` 输出：
    //     汇总行 `… | entry_filter=on|off|disabled`；
    //     漏斗行 `… | entry_filter=… stride=… skip=… canary=… non3_id=… disable_ec=… disable_entry=…`。
    // =======================================================================
    const perf_probe::DrawEntryAdmit entry_admit =
        prechecked_entry_admit != nullptr
            ? *prechecked_entry_admit
            : perf_probe::draw_entry_filter_admit(element_count);
    if (!entry_admit.admitted)
        return std::nullopt;
    // 【诊断】B107 形状分桶：`hooked_draw_*` 已经在钩子入口用**调用实参**算好了形状
    // （`DrawShapeMarkArmed`），这里只在识别成功处**再记一笔 hits**
    // ⇒ 输出里每条形状都有 `calls/hits` 两列，才能看出"目标形状是否高度集中"。
    // ⚠️ 这里**不读**任何 D3D 状态（拓扑要额外一次 `IAGetPrimitiveTopology` COM 调用）；
    // 探针关时 `draw_shape_mark.armed == false` ⇒ 整段是可预测的空分支。
    if (context == nullptr)
        return std::nullopt;

    // =======================================================================
    // 【正式功能】PS 门控（2026-11-27）：**在任何 COM 调用之前**用当前绑定的 Pixel Shader
    //   指针淘汰"从未被识别成功过"的 Pass。
    //
    //   为什么这一级能省大钱：下面紧接着的 `OMGetRenderTargets(2)`、`PSGetShaderResources(0,7)`、
    //   `PSGetConstantBuffers(0,1)` 与 RTV[0] 的 `GetResource+QI+GetDesc` 是每帧 ~数百次
    //   的真实开销；而它们之前的判据只有 `element_count == 3`（B109）。本门控只花
    //   一次 acquire 读 + 至多 8 次指针比较，就能把绝大多数非目标 Pass 挡在这里。
    //
    //   判据来源是**学习**而不是硬编码哈希：本函数所在的 on-demand 路径有一条明确的设计
    //   约束（见本函数头"不做任何 shader hash 过滤"）——技能等场景会用**不同的** shader
    //   跑同一套 TAAU 参数，硬门控会直接砍掉它们。学习型门控只拒绝"从未成功过"的 PS；
    //   没见过的 PS 按 canary 抽样放行，一旦成功立刻进白名单（详见 PerfProbe.h 的 PS 门控段）。
    //
    //   fail-open 三处：拿不到当前 PS（key==0）、门控已停用、白名单为空（冷启动）⇒ 一律放行。
    // =======================================================================
    const std::uint64_t on_demand_ps_key = g_on_demand_ps_key.load(std::memory_order_relaxed);
    const perf_probe::PsGateAdmit ps_admit = perf_probe::ps_gate_admit(on_demand_ps_key);
    if (!ps_admit.admitted)
        return std::nullopt;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_funnel.mark(perf_probe::FunnelStage::after_ps_gate);
#endif

    // 诊断：候选 draw（3 顶点）识别失败限量记录（5s 一次），定位 UI 切换后桥接掉线环节
    //
    // ⚠️ 2026-09-27（B105 性能修复）：**先过闸门，再拼字符串**。
    // 旧写法把这个 lambda 的实参直接写成
    //   `std::string("stage=prescreen rtv0=") + ... + " rtv1=" + ...`
    // 而实参在**调用前**就求值 —— 于是**每一次被预筛拒绝的 draw**（B104 自述"绝大多数
    // draw 都是单 RTV"）都要付 4 次堆分配 + 4 次释放（MSVC 的 SSO 只有 15 字符，
    // 这条消息 ≈29 字符），而字符串 99.9% 的时候被这里的 5s 限流直接丢掉。
    // 这是一条**每-draw 的堆流量**，且它是 B104 那个离线微基准（170 ns，
    // 只建模了 OMGetRenderTargets + Release）**没有复刻**的部分。
    // 日志内容、触发时机、限流状态与旧写法**逐条等价**（闸门副作用完全一致）。
    //
    // ⚠️ 诚实标注（B105 离线微基准，本机 /O2、真机 D3D11 硬件设备，取 7 轮最小值）：
    // 这条被丢掉的字符串实测只有 **36.2 ns（单线程）/ 46.2 ns（另开 3 线程压同一个
    // CRT 堆）**，而同机 `OMGetRenderTargets(2)+Release` = **2.4 ns**。
    // ⇒ 它是**真实存在的浪费**（且是预筛拒绝路径上唯一的堆流量），但**不足以**解释
    //   B104 记录的"微基准 170 ns vs 真机 2.2 µs"那 13 倍差（46×13≈600 ns，仍差量级）✗。
    // ⇒ 13 倍差的主因**仍未查明**；B105 之后最站得住的解释是"那 2.2 µs 根本不是内省的
    //   耗时，而是**整个钩子体**（含游戏自己的 DrawIndexed 提交）" —— 这正是 B105
    //   收窄 `draw_inspect` 口径要回答的问题（见 PerfProbe.h 的槽口径说明）。
    static std::atomic_uint64_t on_demand_fail_tick { 0 };
    const auto fail_log_open = []() -> bool {
        if (!BLOG_ENABLED(blog::Level::Debug, blog::cat::upscale))
            return false;
        const ULONGLONG now = GetTickCount64();
        ULONGLONG last = on_demand_fail_tick.load(std::memory_order_relaxed);
        if (now - last < 5000)
            return false;
        return on_demand_fail_tick.compare_exchange_strong(last, now, std::memory_order_relaxed);
    };
    const auto fail_log = [](std::string &&detail) {
        LOG_DEBUG(blog::cat::upscale, "fsr2_on_demand_identify_fail " + detail);
    };

    std::array<ID3D11RenderTargetView *, 2> render_targets {};
    context->OMGetRenderTargets(static_cast<UINT>(render_targets.size()), render_targets.data(), nullptr);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_funnel.mark(perf_probe::FunnelStage::after_om);
#endif

    // ⚠️ 双 RTV 预筛必须放在**最前面**——它只是两个指针判空，是整个函数最便宜的检查。
    //
    // 旧实现的顺序是反的：先 safe_read_resource_info(rtv0)（内部 GetResource +
    // GetType + QueryInterface + GetDesc，约 4~5 次 COM 调用），再在 <3840 时做
    // PSGetShaderResources + 7×read_resource_info 的低分辨率诊断，**最后**才做
    // 这个指针判空。而实测绝大多数 draw 都是单 RTV（rtv1=0）→ 它们付出完整内省
    // 代价后才被拒绝。
    //
    // 说明（诚实记录）：本次重排**未测出可观察的帧数收益**。当时用 Ffx12DrawProbe
    // 测到 avg_ns 2591→2600（无变化），据此一度推断"该路径不是瓶颈"——但那个
    // 探针数字后来被证明**几乎全是探针自身开销**（分段计时显示钩子实际逻辑约 1ns）。
    // 也就是说：这条路径本来就很便宜，重排它是**正确但收益微小**的整理，不是性能修复。
    // 保留重排的理由：判空确实应该先于昂贵的资源内省，这是正确的顺序。
    //
    // ⚠️ 2026-09-27（B105 更正）✗：上面"这条路径本来就很便宜"这句**已被证伪**，
    // 但**下面的 B105 修复也不是那 13 倍差的答案**：
    //   - 证伪依据：那次 `avg_ns 2591→2600` 的探针本身不可信（给纳秒级函数加微秒级探针），
    //     给纳秒级函数加微秒级探针），不能用来支持"便宜"；
    //   - 而 B105 修掉的那条 `std::string` 实测只有 36~46 ns（见上），量级不够；
    //   - ⇒ 剩下的候选是"2.2 µs 量的是**整个钩子体**（含游戏自己的 draw 提交）"，
    //     B105 已把 `draw_inspect` 收窄到只包住内省调用，真机直方图即可判定。
    if (render_targets[0] == nullptr || render_targets[1] == nullptr)
    {
        // ⚠️ 字符串只在闸门通过后才拼（见 fail_log_open 的说明）。
        if (fail_log_open())
        {
            fail_log(std::string("stage=prescreen rtv0=") + (render_targets[0] != nullptr ? "1" : "0") +
                " rtv1=" + (render_targets[1] != nullptr ? "1" : "0"));
        }
        for (ID3D11RenderTargetView *render_target : render_targets)
        {
            if (render_target != nullptr)
                render_target->Release();
        }
        return std::nullopt;
    }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_funnel.mark(perf_probe::FunnelStage::after_prescreen);
#endif

    // 低分辨率候选 draw 诊断（TAAU 渲染精度 <1 时应出现低分辨率 rtv0）——
    // 记录其 RTV/SRV 特征判断国际服 TAAU 布局（前 12 次）。
    // 放在预筛之后：只有真正双 RTV 的候选 draw（极少）才值得付这个代价。
    //
    // ⚠️ 2026-09-27（B105）：12 次预算检查**前置**到读取之前。
    // `safe_read_resource_info` 要付 GetResource+GetType+QueryInterface+GetDesc
    // （B104 微基准 ≈53 ns/次），而计数器**只在下面这个块里自增**
    // ⇒ 预算用完后这条诊断**永远不会再输出**，旧写法却让此后每个双 RTV 候选 draw
    // 白读一次 rtv0。判定条件、记录内容、计数器的语义完全不变。
    {
        static std::atomic_uint32_t lowres_diag_count { 0 };
        if (lowres_diag_count.load(std::memory_order_relaxed) < 12)
        {
            ResourceInfo rtv0_info {};
            safe_read_resource_info(render_targets[0], L"fsr2_diag_rtv0", rtv0_info);
            if (rtv0_info.resource_key != 0 && rtv0_info.width < 3840)
            {
                if (lowres_diag_count.fetch_add(1, std::memory_order_relaxed) < 12)
                {
                    std::array<ID3D11ShaderResourceView *, 7> diag_srvs {};
                    context->PSGetShaderResources(0, static_cast<UINT>(diag_srvs.size()), diag_srvs.data());
                    std::ostringstream diag;
                    diag << "fsr2_on_demand_lowres rtv0=" << rtv0_info.width << "x" << rtv0_info.height
                         << "f" << static_cast<std::uint32_t>(rtv0_info.format)
                         << " rtv1=" << (render_targets[1] != nullptr ? "1" : "0")
                         << " srvs=";
                    for (std::size_t i = 0; i < diag_srvs.size(); ++i)
                    {
                        ResourceInfo info {};
                        read_resource_info(diag_srvs[i], L"fsr2_diag_srv", info);
                        diag << i << ":" << (info.resource_key
                            ? (std::to_string(info.width) + "x" + std::to_string(info.height) + "f" + std::to_string(static_cast<std::uint32_t>(info.format)))
                            : "0") << " ";
                        if (diag_srvs[i] != nullptr)
                            diag_srvs[i]->Release();
                    }
                    LOG_INFO(blog::cat::upscale, diag.str());
                }
            }
        }
    }
    // 阶段日志（崩溃定位）：到达此处的 draw 已是双 RTV 候选（预筛已在上方完成）
    //
    // ⚠️ 2026-09-27（B105）：形参 `std::string &&` → `const char *`。
    // 旧写法每次双 RTV 候选都要先把字面量拼成 `std::string`（这几条 17~25 字符，
    // 超过 MSVC 的 15 字符 SSO ⇒ 一次堆分配），而这条日志**只在前 16 次**输出。
    // `on_demand_stage_count.fetch_add` 仍照旧**每次都执行**（计数语义不变），
    // 只是不再拼字符串。
    static std::atomic_uint32_t on_demand_stage_count { 0 };
    const auto stage_log = [](const char *msg) {
        if (!BLOG_ENABLED(blog::Level::Debug, blog::cat::upscale))
            return;
        if (on_demand_stage_count.load(std::memory_order_relaxed) >= 16)
            return;
        if (on_demand_stage_count.fetch_add(1, std::memory_order_relaxed) >= 16)
            return;
        LOG_DEBUG(blog::cat::upscale, "fsr2_stage " + std::string(msg));
    };
    stage_log("identify_begin dual_rtv=1");

    std::array<ID3D11ShaderResourceView *, 7> shader_resources {};
    ID3D11Buffer *constant_buffer = nullptr;
    context->PSGetShaderResources(0, static_cast<UINT>(shader_resources.size()), shader_resources.data());
    const bool track_cb0 = need_cb0_tracking_hooks();
    if (track_cb0)
        context->PSGetConstantBuffers(0, 1, &constant_buffer);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_funnel.mark(perf_probe::FunnelStage::after_ps_query);
#endif

    // 统一的释放（B106：下面新增了两条早退路径 ⇒ 用一处 lambda 消灭"失败返回漏 Release"
    // 这一类错）。释放对象与顺序与旧实现**逐条一致**（SRV → RTV → cb）。
    const auto release_bound_views = [&]()
    {
        for (ID3D11ShaderResourceView *view : shader_resources)
        {
            if (view != nullptr)
                view->Release();
        }
        for (ID3D11RenderTargetView *render_target : render_targets)
        {
            if (render_target != nullptr)
                render_target->Release();
        }
        if (constant_buffer != nullptr)
            constant_buffer->Release();
    };

    // 快速路径：正缓存命中直接构造接管（省 9 视图完整读取——只读 RTV[0] + 布局 3 SRV 验证指纹）
    //
    // ⚠️ 2026-09-27（B106）：这个调用**必须留在下面两条便宜判据之前**。
    // `try_upscaler_path_cache_fast` 的判据里**完全不含 cb0，也不看视口**
    // （只看 RTV[0] 的 output 尺寸/格式 + 缓存布局上的 3 个 SRV + out1 指纹）。
    // 若把它挪到便宜判据之后，原本能命中快路径的 draw 会走不到 ⇒ **缩小识别集合** ✗。
    // `output_metadata_info` 是它已经读过的那份 RTV[0]（见该函数的出参说明）。
    ResourceInfo output_metadata_info {};
    if (const auto fast_info = try_upscaler_path_cache_fast(
            render_targets.data(), shader_resources.data(), output_metadata_info))
    {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
        perf_funnel.mark(perf_probe::FunnelStage::fast_hit);
#endif
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
        perf_probe::mark_draw_shape_identified(draw_shape_mark);
#endif
        // 【B109 保险】识别成功点 ①（正缓存快路径命中）：检查本次绘制的 `element_count`。
        // 正常情形（`== 3`）立即返回、零原子操作；一旦出现非 3 ⇒ 一次性停用入口过滤器
        // 并打 `draw_entry_filter_disabled …` 告警（fail-open 回原路径）。
        // ⚠️ **不能**只放在下面那一处：这条快路径是 `return` 出去的另一条识别成功路径。
        perf_probe::note_draw_identified_element_count(element_count, draw_shape_mark,
                                                       entry_admit.canary);
        // B108：漏斗层的**非抽样**识别计数（与形状层那只手交叉核对，见 flush 的自洽断言）
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
        perf_probe::note_identified_total();
#endif
        // PS 门控：这条快路径也是"识别成功"⇒ 把当前 PS 记进白名单。返回 true 表示
        // 白名单刚被挤爆、门控已停用（一次性告警，之后一律走原路径）。
        if (perf_probe::ps_gate_note_identified(on_demand_ps_key, ps_admit.canary))
        {
            LOG_DEBUG(blog::cat::upscale, "ps_gate_disabled reason=overflow key=" +
                hex64(on_demand_ps_key) + " learned=" +
                std::to_string(perf_probe::read_ps_gate().learned));
        }
        register_cb0_for_jitter(constant_buffer);
        release_bound_views();
        return fast_info;
    }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_funnel.mark(perf_probe::FunnelStage::after_fast_path);
#endif

    // ---- 便宜判据①（B106 前移）：cb0 为空或 ByteWidth < 464 ⇒ 两套签名都不可能识别 ----
    //
    // 等价性（逐条对照代码）：
    //   - 第一签名 `fixed_slot_identify`：`constant_buffer_description.ByteWidth < 464` ⇒ 直接拒绝；
    //   - 第二签名 `identify_target_upscaler_resources`：首行
    //     `if (cb0_bytes < 464 || viewport_width == 0 || viewport_height == 0) return std::nullopt;`
    //     （调用处传的正是 `constant_buffer_description.ByteWidth`）；
    //   - `constant_buffer == nullptr` ⇒ desc 保持零初始化 ⇒ ByteWidth = 0 < 464 ⇒ 同上被拒。
    // ⇒ 不满足本条判据的 draw 在两套签名下**都必被拒** ⇒ 前移不改变任何 draw 的最终结果。
    // 收益：省掉 `RSGetViewports` + 读 2 个 RTV + 读 7 个 SRV（把 `GetDesc` 提前，总次数不变）。
    // 2026-12-04：!track_cb0 时在正缓存快路径未命中后才补查 cb0，省掉每帧快路径上的 PSGetConstantBuffers + Release。
    if (!track_cb0)
        context->PSGetConstantBuffers(0, 1, &constant_buffer);
    D3D11_BUFFER_DESC constant_buffer_description {};
    if (constant_buffer != nullptr)
        constant_buffer->GetDesc(&constant_buffer_description);
    if (constant_buffer_description.ByteWidth < 464)
    {
        release_bound_views();
        return std::nullopt;
    }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_funnel.mark(perf_probe::FunnelStage::after_cb);
#endif

    // ---- 便宜判据②（B106 前移）：视口可用 + 存在 RTV 输出候选 ----
    //
    // 等价性（本条是"两套签名并集的必要条件"，刻意取更弱的形式）：
    //   - 第一签名要求 outputs[0](rtv0)/outputs[1](rtv1) 都非空、两者尺寸相等，
    //     且 `viewport_count != 0 && 视口尺寸 == outputs[1] 尺寸`
    //     （`resources_present` + `output_dimensions_match`）⇒ 蕴含**第一支**
    //     （`rtv1 非空 && 尺寸 == 视口`，**不加格式判断**：第一签名刻意不做格式过滤）；
    //   - 第二签名要求 `viewport_width/height != 0` 且存在 i：`rtv[i] 非空 && 尺寸 == 视口
    //     && fsr_feature_color(rtv[i])`（调用处把 `viewport_count == 0` 映射成 0）⇒ 覆盖**两支**；
    //   - 视口尺寸为 0（或 `viewport_count == 0`）同样被两套签名拒绝（真实 Texture2D 尺寸不可能为 0）。
    // ⇒ 不满足它的 draw 必被拒 ⇒ 前移不改变结果。
    // 收益：这条拒绝发生在读 7 个 SRV **之前** ⇒ 省 7 次视图读取。
    // ⚠️ 同样必须在快路径之后（快路径只看 rtv0 的 output 特征，不看视口）✗。
    D3D11_VIEWPORT viewport {};
    UINT viewport_count = 1;
    context->RSGetViewports(&viewport_count, &viewport);

    std::array<ResourceInfo, 2> outputs {};
    outputs[0] = output_metadata_info; // 复用快路径已读的 RTV[0]（同一次调用内同值，见该函数出参）
    safe_read_resource_info_counted(render_targets[1], L"fsr2_on_demand_rtv", outputs[1]);

    const bool viewport_usable = viewport_count != 0 && viewport.Width != 0 && viewport.Height != 0;
    if (!viewport_usable)
    {
        release_bound_views();
        return std::nullopt;
    }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_funnel.mark(perf_probe::FunnelStage::after_viewport);
#endif

    const auto rtv_matches_viewport = [&](const ResourceInfo &info)
    {
        return info.resource_key != 0 && info.width == static_cast<std::uint32_t>(viewport.Width) &&
            info.height == static_cast<std::uint32_t>(viewport.Height);
    };
    const bool output_candidate = rtv_matches_viewport(outputs[1]) ||
        (rtv_matches_viewport(outputs[0]) && fsr_feature_color(outputs[0]));
    if (!output_candidate)
    {
        release_bound_views();
        return std::nullopt;
    }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_funnel.mark(perf_probe::FunnelStage::after_output);
#endif

    std::array<ResourceInfo, 7> inputs {};
    for (std::size_t index = 0; index < shader_resources.size(); ++index)
        safe_read_resource_info_counted(shader_resources[index], L"fsr2_on_demand_srv", inputs[index]);

    const std::uint64_t constant_buffer_key =
        reinterpret_cast<std::uint64_t>(constant_buffer);

    // 与旧实现一致：签名判据只用副本（inputs/outputs）⇒ 读完即可释放。
    release_bound_views();

    // 第一签名：固定槽位（1.1.5/1.2.3 兼容——国际服实测匹配 render=2304x1296
    // output=3840x2160）。inputs[0..6]/outputs[0..1] 固定布局，无格式过滤。
    const auto fixed_slot_identify = [&]() -> std::optional<TargetUpscalerDrawInfo> {
        const ResourceInfo &color = inputs[0];
        const ResourceInfo &weights = inputs[1];
        const ResourceInfo &depth = inputs[2];
        const ResourceInfo &motion = inputs[3];
        const ResourceInfo &flags = inputs[4];
        const ResourceInfo &history_metadata = inputs[5];
        const ResourceInfo &history_color = inputs[6];
        const ResourceInfo &output_metadata = outputs[0];
        const ResourceInfo &output_color = outputs[1];
        const bool resources_present = color.resource_key != 0 && weights.resource_key != 0 &&
            depth.resource_key != 0 && motion.resource_key != 0 && flags.resource_key != 0 &&
            history_metadata.resource_key != 0 && history_color.resource_key != 0 &&
            output_metadata.resource_key != 0 && output_color.resource_key != 0;
        const bool input_dimensions_match = depth.width == color.width && depth.height == color.height &&
            motion.width == color.width && motion.height == color.height &&
            flags.width == color.width && flags.height == color.height;
        const bool output_dimensions_match =
            output_metadata.width == output_color.width && output_metadata.height == output_color.height &&
            history_metadata.width == output_color.width && history_metadata.height == output_color.height &&
            history_color.width == output_color.width && history_color.height == output_color.height &&
            viewport_count != 0 && static_cast<std::uint32_t>(viewport.Width) == output_color.width &&
            static_cast<std::uint32_t>(viewport.Height) == output_color.height;
        if (!resources_present || !input_dimensions_match || !output_dimensions_match ||
            weights.width != 16 || weights.height != 16 ||
            color.width == 0 || color.height == 0 ||
            output_color.width == 0 || output_color.height == 0 ||
            constant_buffer_description.ByteWidth < 464)
        {
            // 2026-12-19（超采样 1:1 AA）：移除 color > output 原先的拒绝。
            // 2K 1.5 实机日志 fsr2_il2cpp_size render=3840x2160 display=2560x1440 证实游戏仍走同一
            // 固定槽位 FSR2 累积 pass；超分器契约 render <= display 由 FFX12 后端先按 render -> render (1.00x)
            // 派发再做 D3D11 Lanczos2 下采样回 output 解决（动态兜底 identify_target_upscaler_resources 保持严格超分不变）。
            // 只记录 4K TAAU 输出（output=3840x2160——1.1.5 识别的国际服 TAAU 特征）
            if (output_color.width == 3840 || output_color.height == 2160)
            {
                static std::atomic_uint32_t fixed_slot_diag_count { 0 };
                if (fixed_slot_diag_count.fetch_add(1, std::memory_order_relaxed) < 12)
                {
                    std::ostringstream diag;
                    diag << "fsr2_fixed_slot_fail"
                         << " res=" << (resources_present ? 1 : 0)
                         << " in_dim=" << (input_dimensions_match ? 1 : 0)
                         << " out_dim=" << (output_dimensions_match ? 1 : 0)
                         << " w=" << weights.width << "x" << weights.height
                         << " color=" << color.width << "x" << color.height
                         << " out=" << output_color.width << "x" << output_color.height
                         << " outm=" << output_metadata.width << "x" << output_metadata.height
                         << " hm=" << history_metadata.width << "x" << history_metadata.height
                         << " hc=" << history_color.width << "x" << history_color.height
                         << " vp=" << (viewport_count != 0 ? static_cast<std::uint32_t>(viewport.Width) : 0)
                         << "x" << (viewport_count != 0 ? static_cast<std::uint32_t>(viewport.Height) : 0)
                         << " cb0=" << constant_buffer_description.ByteWidth;
                    LOG_INFO(blog::cat::upscale, diag.str());
                }
            }
            return std::nullopt;
        }
        TargetUpscalerDrawInfo info;
        info.render_width = color.width;
        info.render_height = color.height;
        info.output_width = output_color.width;
        info.output_height = output_color.height;
        info.constant_buffer_key = constant_buffer_key;
        info.color_resource_key = color.resource_key;
        info.motion_resource_key = motion.resource_key;
        info.color_srv_slot = 0;
        info.depth_srv_slot = 2;
        info.motion_srv_slot = 3;
        info.output_rtv_slot = 1;
        return info;
    };

    std::optional<TargetUpscalerDrawInfo> identified = fixed_slot_identify();
    const bool matched_fixed = identified.has_value();
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    if (identified)
        perf_funnel.mark(perf_probe::FunnelStage::fixed_ok);
#endif
    if (!identified)
    {
        // 第二签名：动态槽位评分（国服技能等不同 shader 的 TAAU 路径）
        identified = identify_target_upscaler_resources(
            inputs, outputs,
            viewport_count != 0 ? static_cast<std::uint32_t>(viewport.Width) : 0,
            viewport_count != 0 ? static_cast<std::uint32_t>(viewport.Height) : 0,
            constant_buffer_description.ByteWidth, constant_buffer_key);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
        if (identified)
            perf_funnel.mark(perf_probe::FunnelStage::dynamic_ok);
#endif
    }
    if (!identified)
    {
        // ⚠️ 先过闸门再拼字符串（B105）：`std::ostringstream` 的构造成本远高于
        // 一条 std::string，而这段只在 5s 限流窗口内才真的输出。
        if (fail_log_open())
        {
            std::ostringstream detail;
            detail << "stage=identify"
                   << " out0=" << outputs[0].width << "x" << outputs[0].height
                   << " fmt=" << static_cast<std::uint32_t>(outputs[0].format)
                   << " out1=" << outputs[1].width << "x" << outputs[1].height
                   << " srv0=" << inputs[0].width << "x" << inputs[0].height
                   << " srv1=" << inputs[1].width << "x" << inputs[1].height
                   << " vp=" << static_cast<std::uint32_t>(viewport.Width) << "x"
                   << static_cast<std::uint32_t>(viewport.Height);
            fail_log(detail.str());
        }
        stage_log("identify_end fail");
        return std::nullopt;
    }
    {
        std::uint64_t sig = 14695981039346656037ull;
        const auto mix = [&sig](std::uint64_t v) { sig ^= v; sig *= 1099511628211ull; };
        mix(identified->render_width);
        mix(identified->render_height);
        mix(identified->output_width);
        mix(identified->output_height);
        mix(static_cast<std::uint32_t>(outputs[0].format));
        mix(static_cast<std::uint32_t>(outputs[1].format));
        mix(static_cast<std::uint32_t>(inputs[identified->color_srv_slot].format));
        mix(matched_fixed ? 1u : 0u);
        mix(identified->color_srv_slot);
        mix(identified->depth_srv_slot);
        mix(identified->motion_srv_slot);
        mix(identified->output_rtv_slot);
        static std::atomic_uint64_t last_id_sig { 0 };
        const bool sig_changed =
            last_id_sig.load(std::memory_order_relaxed) != sig &&
            last_id_sig.exchange(sig, std::memory_order_relaxed) != sig;
        if (sig_changed)
        {
            LOG_INFO(blog::cat::upscale, "fsr2_id_sig by=" + std::string(matched_fixed ? "fixed" : "dynamic") +
                " render=" + std::to_string(identified->render_width) + "x" + std::to_string(identified->render_height) +
                " out=" + std::to_string(identified->output_width) + "x" + std::to_string(identified->output_height) +
                " slots=" + std::to_string(identified->color_srv_slot) + "/" +
                std::to_string(identified->depth_srv_slot) + "/" +
                std::to_string(identified->motion_srv_slot) + "/" +
                std::to_string(identified->output_rtv_slot) +
                " fmts=c" + std::to_string(static_cast<std::uint32_t>(inputs[identified->color_srv_slot].format)) +
                "/d" + std::to_string(static_cast<std::uint32_t>(inputs[identified->depth_srv_slot].format)) +
                "/m" + std::to_string(static_cast<std::uint32_t>(inputs[identified->motion_srv_slot].format)) +
                "/o0_" + std::to_string(static_cast<std::uint32_t>(outputs[0].format)) +
                "/o1_" + std::to_string(static_cast<std::uint32_t>(outputs[1].format)));
        }
    }
    stage_log("identify_end ok");
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_funnel.mark(perf_probe::FunnelStage::identified);
#endif
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_probe::mark_draw_shape_identified(draw_shape_mark);
#endif
    // 【B109 保险】识别成功点 ②（两套签名之一成功）：同 ①，检查 `element_count`。
    // `entry_admit.canary == true` 说明这次是"非 3 的 canary 抽样放行" ——
    // 它一旦被识别，就证明 `count == 3` **不是**目标绘制的必要条件 ⇒ 立刻停用过滤器。
    perf_probe::note_draw_identified_element_count(element_count, draw_shape_mark,
                                                   entry_admit.canary);
    // B108：漏斗层的**非抽样**识别计数（与上面那只手成对；缺一个就等不到自洽）
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_probe::note_identified_total();
#endif
    // PS 门控：完整识别成功 = 这个 PS 也算目标（含"技能等不同 shader"那种变体）。
    if (perf_probe::ps_gate_note_identified(on_demand_ps_key, ps_admit.canary))
    {
        LOG_DEBUG(blog::cat::upscale, "ps_gate_disabled reason=overflow key=" +
            hex64(on_demand_ps_key) + " learned=" +
            std::to_string(perf_probe::read_ps_gate().learned));
    }

    g_trace_ps_cb0_key.store(constant_buffer_key, std::memory_order_relaxed);
    register_cb0_for_jitter(constant_buffer);

    // 正缓存写入（仅识别成功路径——值语义指纹，UI 切换/地址复用无关）。
    // 2026-11-27：写侧是**唯一事实源**；重建完把版本号 +1（release）发布给读侧，
    // 各线程下次调用时刷新自己的 TLS 副本（见缓存声明处）。
    {
        std::lock_guard lock(g_upscaler_path_cache_mutex);
        UpscalerPathCacheEntry entry;
        entry.color_slot = identified->color_srv_slot;
        entry.depth_slot = identified->depth_srv_slot;
        entry.motion_slot = identified->motion_srv_slot;
        entry.transparency_slot = identified->transparency_srv_slot;
        entry.output_rtv_slot = identified->output_rtv_slot;
        entry.output_w = outputs[0].width;
        entry.output_h = outputs[0].height;
        entry.output_fmt = static_cast<std::uint32_t>(outputs[0].format);
        const std::uint64_t fingerprint = upscaler_path_fingerprint(inputs, outputs, *identified);
        bool replaced = false;
        for (std::uint32_t i = 0; i < g_upscaler_path_cache_count; ++i)
        {
            if (g_upscaler_path_cache[i].fingerprint != fingerprint)
                continue;
            g_upscaler_path_cache[i].entry = entry;
            replaced = true;
            break;
        }
        if (!replaced)
        {
            if (g_upscaler_path_cache_count < k_upscaler_path_cache_slots)
            {
                g_upscaler_path_cache[g_upscaler_path_cache_count].fingerprint = fingerprint;
                g_upscaler_path_cache[g_upscaler_path_cache_count].entry = entry;
                ++g_upscaler_path_cache_count;
            }
            else
            {
                // 满了：FIFO 覆盖。原实现按 `last_hit_tick` 淘汰（近似 LRU），但命中路径
                // 已不再回写时间戳（读侧是线程副本，写回传不回写侧）⇒ 那个字段只剩
                // "写入时刻"的语义，继续按它选只是变相的 FIFO，故显式改成 FIFO。
                const std::uint32_t victim =
                    g_upscaler_path_cache_cursor % k_upscaler_path_cache_slots;
                g_upscaler_path_cache[victim].fingerprint = fingerprint;
                g_upscaler_path_cache[victim].entry = entry;
                ++g_upscaler_path_cache_cursor;
            }
        }
        g_upscaler_path_cache_version.fetch_add(1, std::memory_order_release);
    }

    static std::atomic_bool identified_logged { false };
    if (!identified_logged.load(std::memory_order_relaxed) &&
        !identified_logged.exchange(true, std::memory_order_relaxed))
    {
        LOG_DEBUG(blog::cat::upscale, "mode2_on_demand_target_identified render=" +
            std::to_string(identified->render_width) + "x" + std::to_string(identified->render_height) +
            " output=" + std::to_string(identified->output_width) + "x" + std::to_string(identified->output_height) +
            " cb0=" + hex64(constant_buffer_key));
    }

    return identified;
}
#endif

std::optional<TargetUpscalerDrawInfo> inspect_target_upscaler_draw(
    ID3D11DeviceContext *context,
    UINT element_count,
    const perf_probe::DrawShapeMarkArmed &draw_shape_mark = perf_probe::DrawShapeMarkArmed {},
    const perf_probe::DrawEntryAdmit *prechecked_entry_admit = nullptr)
{
#if defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
    if (g_config.fsr2_translation_mode == 2 && g_config.fsr2_mode2_on_demand_state)
        return inspect_target_upscaler_draw_on_demand(context, element_count, draw_shape_mark, prechecked_entry_admit);
#endif
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    const std::uint64_t fast_target_hash = g_mode2_fast_target_ps_hash.load(std::memory_order_relaxed);
    if (g_config.fsr2_fast_state_tracking && g_config.fsr2_translation_mode == 2 && fast_target_hash != 0)
    {
        if (context == nullptr || element_count != 3 ||
            g_current_ps_hash.load(std::memory_order_relaxed) != fast_target_hash)
        {
            return std::nullopt;
        }

        std::array<ID3D11ShaderResourceView *, 7> shader_resources {};
        std::array<ID3D11RenderTargetView *, 2> render_targets {};
        ID3D11Buffer *constant_buffer = nullptr;
        context->PSGetShaderResources(0, static_cast<UINT>(shader_resources.size()), shader_resources.data());
        context->OMGetRenderTargets(static_cast<UINT>(render_targets.size()), render_targets.data(), nullptr);
        context->PSGetConstantBuffers(0, 1, &constant_buffer);

        D3D11_VIEWPORT viewport {};
        UINT viewport_count = 1;
        context->RSGetViewports(&viewport_count, &viewport);

        std::array<ResourceInfo, 7> inputs {};
        std::array<ResourceInfo, 2> outputs {};
        for (std::size_t index = 0; index < shader_resources.size(); ++index)
            read_resource_info(shader_resources[index], L"fsr2_fast_srv", inputs[index]);
        for (std::size_t index = 0; index < render_targets.size(); ++index)
            read_resource_info(render_targets[index], L"fsr2_fast_rtv", outputs[index]);

        D3D11_BUFFER_DESC constant_buffer_description {};
        if (constant_buffer != nullptr)
            constant_buffer->GetDesc(&constant_buffer_description);
        const std::uint64_t constant_buffer_key =
            reinterpret_cast<std::uint64_t>(constant_buffer);

        for (ID3D11ShaderResourceView *view : shader_resources)
        {
            if (view != nullptr)
                view->Release();
        }
        for (ID3D11RenderTargetView *render_target : render_targets)
        {
            if (render_target != nullptr)
                render_target->Release();
        }
        if (constant_buffer != nullptr)
            constant_buffer->Release();

        const auto identified = identify_target_upscaler_resources(
            inputs, outputs,
            viewport_count != 0 ? static_cast<std::uint32_t>(viewport.Width) : 0,
            viewport_count != 0 ? static_cast<std::uint32_t>(viewport.Height) : 0,
            constant_buffer_description.ByteWidth, constant_buffer_key);
        if (!identified)
            return std::nullopt;

        g_trace_ps_cb0_key.store(constant_buffer_key, std::memory_order_relaxed);
        // 【诊断】B108：这条"快速状态跟踪"路径**也是一次识别成功**，此前漏记 ⇒
        // 形状行与漏斗行的 `identified` 会与真实识别次数不符（自洽断言会直接报出来）。
        // 这里只补两笔纯计数（形状层 + 漏斗层），**判定逻辑一行未动**。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
        perf_probe::mark_draw_shape_identified(draw_shape_mark);
#endif
        // 【B109 保险】识别成功点 ③（"快速状态跟踪"路径，B108 补记过的那一条）：
        // 这条路径**代码上**要求 `element_count == 3`（本分支开头就拒绝非 3）
        // ⇒ 检查在此**必然成立**，它是"防止将来有人放宽上面那个判据"的护栏。
        perf_probe::note_draw_identified_element_count(element_count, draw_shape_mark, false);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
        perf_probe::note_identified_total();
#endif
        return identified;
    }
#endif
    return inspect_target_upscaler_draw(element_count);
}

void maybe_dump_target_color_chain(ID3D11DeviceContext *context, UINT element_count)
{
    if (!g_config.fsr2_trace_color_producers)
        return;
    const auto draw_info = inspect_target_upscaler_draw(element_count);
    if (draw_info)
    {
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
        maybe_dump_color_source_history(context, draw_info->color_resource_key);
        maybe_dump_motion_source_history(context, draw_info->motion_resource_key);
#endif
    }
}

std::wstring lower_wstring(std::wstring value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t character)
        {
            return static_cast<wchar_t>(std::towlower(character));
        });
    return value;
}

std::vector<std::filesystem::path> optiscaler_ini_candidates()
{
    std::vector<std::filesystem::path> paths;
    auto add_path = [&](const std::filesystem::path &path)
    {
        if (path.empty())
            return;
        if (std::find(paths.begin(), paths.end(), path) == paths.end())
            paths.push_back(path);
    };

    wchar_t process_path[MAX_PATH] {};
    const DWORD length = GetModuleFileNameW(nullptr, process_path, static_cast<DWORD>(std::size(process_path)));
    if (length != 0)
        add_path(std::filesystem::path(std::wstring(process_path, process_path + length)).parent_path() / L"OptiScaler.ini");

    add_path(g_module_dir / L"OptiScaler.ini");
    if (!g_module_dir.empty())
    {
        add_path(g_module_dir.parent_path() / L"OptiScaler.ini");
        add_path(g_module_dir.parent_path() / L"OptiScaler" / L"OptiScaler.ini");
    }

    return paths;
}

// 2026-12-23（独立 UI 合成）：OptiScaler 启用 FGInput=FSRFG 接管 FFX FG 时不消费
// RegisterUiResourceDX12；此时回退 Phase 2B（完整后缓冲 + 纯 3D HUDLessColor）。
bool optiscaler_fg_input_is_fsrfg()
{
    if (GetModuleHandleW(L"OptiScaler.dll") == nullptr)
        return false;
    wchar_t buf[64] {};
    for (const std::filesystem::path &ini_path : optiscaler_ini_candidates())
    {
        std::error_code error;
        if (!std::filesystem::exists(ini_path, error))
            continue;
        const DWORD len = GetPrivateProfileStringW(
            L"FrameGen", L"FGInput", L"", buf,
            static_cast<DWORD>(std::size(buf)), ini_path.c_str());
        if (len == 0 || len >= std::size(buf))
            continue;
        std::wstring val(buf, buf + len);
        const std::size_t first = val.find_first_not_of(L" \t\r\n");
        if (first == std::wstring::npos)
            continue;
        const std::size_t last = val.find_last_not_of(L" \t\r\n");
        val = lower_wstring(val.substr(first, last - first + 1));
        if (val == L"fsrfg" || val == L"fsr")
            return true;
    }
    return false;
}

#if defined(DX11FSRBRIDGE_ENABLE_NGX)
// 2026-12-20（NGX Reflex Phase 1）：仅首次激活时由 NgxReflex 运行时调用一次，不在每帧热路径
// 做文件 I/O。2026-12-23（NgxReflex 默认挂载）：仅 Streamline 存在时退让；
// OptiScaler 的 FG / FGOutput / FramerateLimit 不再退让，以便 fakenvapi 截获 Reflex 标记与休眠。
ngx_reflex::ConflictProbe optiscaler_reflex_conflict_probe()
{
    ngx_reflex::ConflictProbe probe;
    probe.streamline_present =
        GetModuleHandleW(L"sl.dlss_g.dll") != nullptr ||
        GetModuleHandleW(L"sl.reflex.dll") != nullptr;
    return probe;
}
#endif

#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
// 2026-12-20（Stage B，NGX DLSS-G Phase 1）：回调解耦适配器（由 load_config 注册到 NgxDlssG）。
bool dlssg_pool_export_adapter(void *user, void *snapshot_out)
{
    (void)user;
    if (snapshot_out == nullptr)
        return false;
    // 2026-12-20：共享 D3D12 设备路由激活时，depth/motion 池快照来自 Ngx12Backend。
    if (ngx12::is_routed())
        return ngx12::export_dlssg_pool_snapshot(*static_cast<ngx::DlssgPoolSnapshot *>(snapshot_out));
    return ngx::export_pool_snapshot(*static_cast<ngx::DlssgPoolSnapshot *>(snapshot_out));
}

bool dlssg_completed_fence_adapter(void *user, std::uint64_t &out)
{
    (void)user;
    return d3d12_proxy::get_d12_completed_value(out);
}

void dlssg_on_activated_adapter()
{
    ngx_reflex::set_yielded();
}

void dlssg_log_adapter(int level, const char *msg)
{
    if (msg == nullptr)
        return;
    const std::string line(msg);
    if (level <= 1)
        LOG_ERROR(blog::cat::fg, line);
    else if (level == 2)
        LOG_WARN(blog::cat::fg, line);
    else
        LOG_INFO(blog::cat::fg, line);
}

// 2026-12-20（Stage B）：NgxDlssg 预检输入探测（仅首次预检调用一次，不在热路径）。
// in.enabled 必须由本探针填写（NgxDlssG::evaluate_precheck 不覆盖它）。
ngx_dlssg::PrecheckInput ngx_dlssg_conflict_probe()
{
    ngx_dlssg::PrecheckInput in {};
    in.enabled = g_config.ngx_dlssg_on;
    in.backend_is_ngx = (ffx12::backend() == ffx12::BackendKind::Ngx);
    in.vendor_nvidia =
        (g_adapter_vendor.load(std::memory_order_relaxed) == k_zc_vendor_nvidia);

    // 探测外部 Streamline：排除自身随包候选目录下的模块（与 NgxDlssG.cpp 候选目录同源），
    // 避免把随包 payload\OptiScaler\Streamline 误判为外部 Streamline。
    std::vector<std::wstring> own_dirs;
    auto add_own_dir = [&own_dirs](const std::wstring &raw)
    {
        if (raw.empty())
            return;
        std::wstring tmp = raw;
        for (wchar_t &ch : tmp)
        {
            if (ch == L'/')
                ch = L'\\';
        }
        while (!tmp.empty() && tmp.back() == L'\\')
            tmp.pop_back();
        tmp += L'\\';
        own_dirs.push_back(std::move(tmp));
    };
    if (!g_module_dir.empty())
    {
        const std::wstring bridge = g_module_dir.wstring();
        add_own_dir((g_module_dir.parent_path() / L"NVIDIA" / L"Streamline").wstring());
        add_own_dir((g_module_dir.parent_path() / L"OptiScaler" / L"Streamline").wstring());
        add_own_dir((g_module_dir / L"Streamline").wstring());
        const HMODULE opti_mod = GetModuleHandleW(L"OptiScaler.dll");
        if (opti_mod != nullptr)
        {
            wchar_t opti_path[MAX_PATH * 4] {};
            const DWORD n = GetModuleFileNameW(
                opti_mod, opti_path, static_cast<DWORD>(std::size(opti_path)));
            if (n > 0 && n < static_cast<DWORD>(std::size(opti_path)))
            {
                std::filesystem::path opti_dir = std::filesystem::path(opti_path).parent_path();
                add_own_dir((opti_dir / L"Streamline").wstring());
                add_own_dir(opti_dir.wstring());
            }
        }
        (void)bridge;
    }
    const wchar_t *const streamline_dlls[] = {
        L"sl.interposer.dll",
        L"sl.dlss_g.dll",
        L"sl.reflex.dll",
    };
    for (const wchar_t *dll_name : streamline_dlls)
    {
        HMODULE mod = GetModuleHandleW(dll_name);
        if (mod == nullptr)
            continue;
        wchar_t path[MAX_PATH * 4] {};
        const DWORD len = GetModuleFileNameW(mod, path, static_cast<DWORD>(std::size(path)));
        if (len == 0 || len >= static_cast<DWORD>(std::size(path)))
        {
            in.external_streamline = true;
            break;
        }
        std::wstring full(path, len);
        for (wchar_t &ch : full)
        {
            if (ch == L'/')
                ch = L'\\';
        }
        bool is_own = false;
        for (const std::wstring &own_dir : own_dirs)
        {
            if (!own_dir.empty() && full.size() >= own_dir.size() &&
                _wcsnicmp(full.c_str(), own_dir.c_str(), own_dir.size()) == 0)
            {
                is_own = true;
                break;
            }
        }
        if (!is_own)
        {
            in.external_streamline = true;
            break;
        }
    }

    // 2026-12-23：NgxDlssG 不再按 OptiScaler.ini 的 Enabled/FGOutput/FramerateLimit 退让，
    // 仅按自身 NgxDlssg 开关、NGX 后端、NVIDIA 厂商与外部 Streamline 等客观条件挂载；
    // 避免 FGInput=auto/nofg 时残留 FGOutput=DLSSG 导致预检持续退让、停掉桥的 DLSS-G 后
    // OptiScaler 菜单无法识别而无法切回（死锁）。保留 FGInput=dlssg|nukems 检测用于
    // 非 NVIDIA 显卡经 OptiScaler StreamlineSpoofing 透传；用户若改用 OptiScaler 自有
    // OptiFG 或手动启用 FGOutput=DLSSG（双 Streamline 嵌套），自行将 NgxDlssg 设为 off。
    if (GetModuleHandleW(L"OptiScaler.dll") != nullptr)
    {
        wchar_t buf[64] {};
        for (const std::filesystem::path &ini_path : optiscaler_ini_candidates())
        {
            std::error_code error;
            if (!std::filesystem::exists(ini_path, error))
                continue;

            DWORD len = GetPrivateProfileStringW(
                L"FrameGen", L"FGInput", L"", buf, static_cast<DWORD>(std::size(buf)),
                ini_path.c_str());
            if (ngx_dlssg::parse_optiscaler_fg_input_dlssg(
                    buf, static_cast<std::size_t>(len), std::size(buf)))
                in.optiscaler_fg_input_dlssg = true;
        }
    }
    if (in.optiscaler_fg_input_dlssg)
    {
        LOG_INFO(blog::cat::fg, "ngx_dlssg optiscaler_input_passthrough fg_input=dlssg_or_nukems");
    }
    return in;
}
#endif

bool optiscaler_framegen_value_is_dlssg(const std::wstring &value)
{
    const std::wstring lower = lower_wstring(value);
    return lower == L"dlssg" || lower == L"dlssgwithnvngx";
}

bool dlssg_framegen_selected()
{
    // 【诊断】PerfProbe：本函数是**带文件 IO 的 250 ms 限流轮询**
    // （`std::filesystem::exists` + `GetPrivateProfileStringW`，且持锁）。
    // 它只可能在交换链控制钩子里被调到 —— 这一段用来**证明**它不在帧路径上。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_probe::Scope perf_scope(perf_probe::Segment::config_io);
#endif
    static std::mutex mutex;
    static ULONGLONG last_check_tick = 0;
    static bool cached_result = false;
    static bool logged_active = false;
    const ULONGLONG now = GetTickCount64();

    std::lock_guard lock(mutex);
    if (now - last_check_tick < 250)
        return cached_result;
    last_check_tick = now;

    cached_result = false;
    for (const std::filesystem::path &ini_path : optiscaler_ini_candidates())
    {
        std::error_code error;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
        perf_probe::count(perf_probe::Counter::file_probe);
#endif
        if (!std::filesystem::exists(ini_path, error))
            continue;

        wchar_t output_buffer[64] {};
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
        perf_probe::count(perf_probe::Counter::config_read);
#endif
        GetPrivateProfileStringW(
            L"FrameGen",
            L"FGOutput",
            L"",
            output_buffer,
            static_cast<DWORD>(std::size(output_buffer)),
            ini_path.c_str());

        const std::wstring output = output_buffer;
        if (!optiscaler_framegen_value_is_dlssg(output))
            continue;

        cached_result = true;
        if (!logged_active)
        {
            logged_active = true;
            LOG_INFO(blog::cat::coexist, "dlssg_dxgi_workaround auto_enabled optiscaler_ini=" +
                narrow(ini_path.wstring()) + " fg_output=" + narrow(output));
        }
        break;
    }

    return cached_result;
}

bool dlssg_dxgi_workaround_active()
{
    if (g_config.dlssg_dxgi_workaround > 0)
        return true;
    if (g_config.dlssg_dxgi_workaround == 0)
        return false;
    return dlssg_framegen_selected();
}

#if defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
void maybe_dump_same_frame_fsr2_inputs(ID3D11DeviceContext *context, UINT element_count)
{
    if (context == nullptr || !g_fsr2_same_frame_capture_pending.load(std::memory_order_acquire))
        return;

    const auto draw_info = inspect_target_upscaler_draw(element_count);
    if (!draw_info || !g_fsr2_same_frame_capture_pending.exchange(false, std::memory_order_acq_rel))
        return;

    std::array<ID3D11ShaderResourceView *, 5> views {};
    context->PSGetShaderResources(0, static_cast<UINT>(views.size()), views.data());
    for (UINT slot = 2; slot <= 4; ++slot)
        dump_fsr2_input_texture(context, views[slot], slot);

    ID3D11Buffer *constant_buffer = nullptr;
    context->PSGetConstantBuffers(0, 1, &constant_buffer);
    if (constant_buffer != nullptr)
    {
        if (!dump_fsr2_bound_constant_buffer(context, constant_buffer))
            dump_fsr2_constant_buffer(draw_info->constant_buffer_key);
        constant_buffer->Release();
    }

    for (ID3D11ShaderResourceView *view : views)
    {
        if (view != nullptr)
            view->Release();
    }

    LOG_DEBUG(blog::cat::upscale, "fsr2_same_frame_inputs_dumped raw_color=" +
        hex64(g_fsr2_candidate_color_resource.load(std::memory_order_relaxed)) +
        " late_color=" + hex64(draw_info->color_resource_key) +
        " sequence_begin=" + std::to_string(g_fsr2_candidate_sequence.load(std::memory_order_relaxed)) +
        " sequence_end=" + std::to_string(g_color_source_sequence.load(std::memory_order_relaxed)));
}

// 返回 nullopt 表示"jitter 不可用"（快照缺失或数据非法），调用方必须区分
// 该情形与真实零抖动：用 (0,0) 或坏数据 dispatch 会让 FSR2 历史累积错位。
std::optional<std::pair<float, float>> target_jitter_pixels(const TargetUpscalerDrawInfo &draw_info)
{
    constexpr std::size_t jitter_offset = 28 * sizeof(float) * 4;
    float normalized_jitter[2] {};
    if (!read_buffer_snapshot_bytes(
            draw_info.constant_buffer_key, jitter_offset, normalized_jitter, sizeof(normalized_jitter)))
        return std::nullopt;
    if (!std::isfinite(normalized_jitter[0]) || !std::isfinite(normalized_jitter[1]))
        return std::nullopt;

    float jitter_x = normalized_jitter[0] * static_cast<float>(draw_info.render_width) - 0.5f;
    float jitter_y = normalized_jitter[1] * static_cast<float>(draw_info.render_height) - 0.5f;
    // TAA jitter 换算成像素后必然落在亚像素范围（约 ±0.5px）内；超出说明 cb0
    // 偏移 448 处并非 jitter（识别到布局不同的 pass 或快照内容错位），此时放弃
    // 本帧翻译比把数百像素的"jitter"喂给 FSR2 安全得多。
    constexpr float k_max_jitter_pixels = 0.6f;
    if (std::abs(jitter_x) > k_max_jitter_pixels || std::abs(jitter_y) > k_max_jitter_pixels)
        return std::nullopt;
    switch (g_config.fsr2_jitter_mode)
    {
    case 1:
        jitter_x = -jitter_x;
        break;
    case 2:
        jitter_y = -jitter_y;
        break;
    case 3:
        jitter_x = -jitter_x;
        jitter_y = -jitter_y;
        break;
    case 4:
        jitter_x = 0.0f;
        jitter_y = 0.0f;
        break;
    default:
        break;
    }
    return std::pair<float, float> { jitter_x, jitter_y };
}

bool unsafe_dx11_on12_backend_selected()
{
    if (!g_config.block_dx11_on12_upscalers)
        return false;

    static std::mutex mutex;
    static ULONGLONG last_check_tick = 0;
    static bool cached_result = false;
    const ULONGLONG now = GetTickCount64();
    std::lock_guard lock(mutex);
    if (now - last_check_tick < 250)
        return cached_result;
    last_check_tick = now;

    wchar_t process_path[MAX_PATH] {};
    const DWORD length = GetModuleFileNameW(nullptr, process_path, static_cast<DWORD>(std::size(process_path)));
    if (length == 0)
    {
        cached_result = false;
        return false;
    }

    const std::filesystem::path ini_path =
        std::filesystem::path(std::wstring(process_path, process_path + length)).parent_path() / L"OptiScaler.ini";
    wchar_t backend_buffer[64] {};
    GetPrivateProfileStringW(
        L"Upscalers",
        L"Dx11Upscaler",
        L"",
        backend_buffer,
        static_cast<DWORD>(std::size(backend_buffer)),
        ini_path.c_str());
    std::wstring backend = backend_buffer;
    std::transform(backend.begin(), backend.end(), backend.begin(), [](wchar_t value)
        {
            return static_cast<wchar_t>(std::towlower(value));
        });
    cached_result = backend.ends_with(L"_12") || backend.find(L"on12") != std::wstring::npos;
    return cached_result;
}

ID3D11ShaderResourceView *acquire_fsr2_candidate_color_view(
    std::uint64_t producer_output_resource_key = 0,
    std::uint64_t producer_generation = 0)
{
    std::lock_guard lock(g_fsr2_candidate_color_view_mutex);
    if (producer_output_resource_key != 0 &&
        g_fsr2_candidate_producer_output_resource.load(std::memory_order_acquire) !=
            producer_output_resource_key)
    {
        return nullptr;
    }
    if (producer_generation != 0 &&
        g_fsr2_candidate_producer_generation.load(std::memory_order_acquire) != producer_generation)
    {
        return nullptr;
    }
    if (g_fsr2_candidate_color_view != nullptr)
        g_fsr2_candidate_color_view->AddRef();
    return g_fsr2_candidate_color_view;
}

bool is_linear_scene_color_format(DXGI_FORMAT format)
{
    return format == DXGI_FORMAT_R11G11B10_FLOAT ||
        format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
        format == DXGI_FORMAT_R32G32B32A32_FLOAT;
}

bool is_single_channel_float_format(DXGI_FORMAT format)
{
    return format == DXGI_FORMAT_R16_FLOAT || format == DXGI_FORMAT_R32_FLOAT;
}

void release_fsr2_color_replay_state(Fsr2ColorReplayState &state);
bool acquire_fsr2_color_replay_state(Fsr2ColorReplayState &state);

void invalidate_fsr2_dynamic_color_path()
{
    g_fsr2_locked_color_producer_ps_hash.store(0, std::memory_order_relaxed);
    {
        std::lock_guard lock(g_fsr2_candidate_color_view_mutex);
        if (g_fsr2_candidate_color_view != nullptr)
            g_fsr2_candidate_color_view->Release();
        g_fsr2_candidate_color_view = nullptr;
    }
    g_fsr2_candidate_color_resource.store(0, std::memory_order_relaxed);
    g_fsr2_candidate_producer_output_resource.store(0, std::memory_order_release);
    g_fsr2_candidate_producer_generation.store(0, std::memory_order_release);
    {
        std::lock_guard lock(g_fsr2_color_replay_mutex);
        release_fsr2_color_replay_state(g_fsr2_color_replay_state);
    }
    {
        std::lock_guard lock(g_fsr2_dynamic_color_path_mutex);
        g_fsr2_latest_producer_write_generations.clear();
        g_fsr2_consumed_producer_generations.clear();
        g_fsr2_late_path_states.clear();
    }
}

void observe_fsr2_dynamic_color_target(const TargetUpscalerDrawInfo &draw_info)
{
    bool dimensions_changed = false;
    {
        std::lock_guard lock(g_fsr2_dynamic_color_path_mutex);
        const auto existing = std::find_if(
            g_fsr2_dynamic_color_targets.begin(),
            g_fsr2_dynamic_color_targets.end(),
            [&](const Fsr2DynamicColorTarget &target)
            {
                return target.resource_key == draw_info.color_resource_key;
            });
        if (existing != g_fsr2_dynamic_color_targets.end())
        {
            dimensions_changed = existing->render_width != draw_info.render_width ||
                existing->render_height != draw_info.render_height ||
                existing->output_width != draw_info.output_width ||
                existing->output_height != draw_info.output_height;
            g_fsr2_dynamic_color_targets.erase(existing);
        }
        g_fsr2_dynamic_color_targets.push_back(Fsr2DynamicColorTarget {
            draw_info.color_resource_key,
            draw_info.render_width,
            draw_info.render_height,
            draw_info.output_width,
            draw_info.output_height,
        });
        while (g_fsr2_dynamic_color_targets.size() > 8)
            g_fsr2_dynamic_color_targets.pop_front();
    }

    if (dimensions_changed)
    {
        invalidate_fsr2_dynamic_color_path();
        LOG_DEBUG(blog::cat::upscale, "fsr2_dynamic_color_path_invalidated reason=dimensions_changed render=" +
            std::to_string(draw_info.render_width) + "x" + std::to_string(draw_info.render_height) +
            " output=" + std::to_string(draw_info.output_width) + "x" +
            std::to_string(draw_info.output_height));
    }
}

std::optional<Fsr2DynamicColorTarget> match_fsr2_dynamic_color_producer()
{
    DispatchState snapshot {};
    {
        std::lock_guard lock(g_state_mutex);
        snapshot = g_state;
    }

    std::lock_guard lock(g_fsr2_dynamic_color_path_mutex);
    for (const ResourceInfo &render_target : snapshot.rtvs)
    {
        if (render_target.resource_key == 0)
            continue;
        const auto target = std::find_if(
            g_fsr2_dynamic_color_targets.rbegin(),
            g_fsr2_dynamic_color_targets.rend(),
            [&](const Fsr2DynamicColorTarget &candidate)
            {
                return candidate.resource_key == render_target.resource_key &&
                    candidate.render_width == render_target.width &&
                    candidate.render_height == render_target.height;
            });
        if (target != g_fsr2_dynamic_color_targets.rend())
            return *target;
    }
    return std::nullopt;
}

std::uint64_t note_fsr2_dynamic_producer_write(std::uint64_t producer_output_resource_key)
{
    const std::uint64_t generation =
        g_fsr2_dynamic_producer_generation.fetch_add(1, std::memory_order_relaxed) + 1;
    std::lock_guard lock(g_fsr2_dynamic_color_path_mutex);
    g_fsr2_latest_producer_write_generations[producer_output_resource_key] = generation;
    return generation;
}

struct Fsr2FreshProducerPath
{
    bool has_fresh_write = false;
    bool has_fresh_linear_color = false;
    std::uint64_t linear_generation = 0;
};

Fsr2FreshProducerPath consume_fsr2_fresh_producer_path(
    std::uint64_t producer_output_resource_key)
{
    if (producer_output_resource_key == 0)
        return {};

    std::lock_guard lock(g_fsr2_dynamic_color_path_mutex);
    const auto latest = g_fsr2_latest_producer_write_generations.find(producer_output_resource_key);
    if (latest == g_fsr2_latest_producer_write_generations.end())
        return {};
    std::uint64_t &consumed = g_fsr2_consumed_producer_generations[producer_output_resource_key];
    if (latest->second <= consumed)
        return {};

    Fsr2FreshProducerPath path;
    path.has_fresh_write = true;
    const std::uint64_t linear_generation =
        g_fsr2_candidate_producer_generation.load(std::memory_order_acquire);
    path.has_fresh_linear_color =
        g_fsr2_candidate_producer_output_resource.load(std::memory_order_acquire) ==
            producer_output_resource_key &&
        linear_generation > consumed && linear_generation <= latest->second;
    path.linear_generation = path.has_fresh_linear_color ? linear_generation : 0;
    consumed = latest->second;
    return path;
}

bool update_fsr2_late_path_state(std::uint64_t producer_output_resource_key, bool late_path)
{
    std::lock_guard lock(g_fsr2_dynamic_color_path_mutex);
    const auto existing = g_fsr2_late_path_states.find(producer_output_resource_key);
    const bool changed = existing == g_fsr2_late_path_states.end() || existing->second != late_path;
    g_fsr2_late_path_states[producer_output_resource_key] = late_path;
    return changed;
}

UINT infer_fsr2_exposure_slot(const std::array<ID3D11ShaderResourceView *, 7> &shader_resources)
{
    UINT best_slot = UINT_MAX;
    std::uint64_t best_score = UINT64_MAX;
    for (UINT slot = 1; slot < shader_resources.size(); ++slot)
    {
        ResourceInfo info {};
        if (!read_resource_info(shader_resources[slot], L"fsr2_dynamic_exposure", info) ||
            info.width == 0 || info.height == 0 || info.width > 4 || info.height > 4 ||
            is_depth_like_format(info.format))
        {
            continue;
        }
        const std::uint64_t area = static_cast<std::uint64_t>(info.width) * info.height;
        const std::uint64_t score = area * 2 + (is_single_channel_float_format(info.format) ? 0 : 1);
        if (score < best_score)
        {
            best_score = score;
            best_slot = slot;
        }
    }
    return best_slot;
}

void poll_fsr2_transient_capture_hotkey()
{
    const bool key_down = (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
    const bool was_down = g_fsr2_transient_capture_key_down.exchange(key_down, std::memory_order_relaxed);
    if (!key_down || was_down)
        return;

    const std::uint32_t session =
        g_fsr2_transient_capture_session.fetch_add(1, std::memory_order_relaxed) + 1;
    g_fsr2_transient_capture_sample.store(0, std::memory_order_relaxed);
    g_fsr2_transient_capture_frames_remaining.store(90, std::memory_order_release);
    LOG_DEBUG(blog::cat::probe, "fsr2_transient_capture_started session=" + std::to_string(session) +
        " samples=90 snapshot_interval=10 hotkey=F11");
}

std::filesystem::path fsr2_transient_capture_path(std::uint32_t session)
{
    const std::filesystem::path directory = g_module_dir / L"Dx11FsrBridge.inputs";
    std::error_code directory_error;
    std::filesystem::create_directories(directory, directory_error);
    return directory / (L"transient_" + std::to_wstring(GetCurrentProcessId()) + L"_s" +
        std::to_wstring(session) + L".jsonl");
}

void write_fsr2_transient_resource(std::ofstream &out, const ResourceInfo &info)
{
    out << "{\"key\":\"" << hex64(info.resource_key) << "\""
        << ",\"width\":" << info.width
        << ",\"height\":" << info.height
        << ",\"format\":" << static_cast<std::uint32_t>(info.format) << "}";
}

std::string escape_fsr2_transient_json(std::string_view value)
{
    std::string escaped;
    escaped.reserve(value.size());
    for (const char character : value)
    {
        if (character == '\\' || character == '"')
            escaped.push_back('\\');
        if (character == '\n')
        {
            escaped += "\\n";
            continue;
        }
        if (character == '\r')
            continue;
        escaped.push_back(character);
    }
    return escaped;
}

void record_fsr2_transient_producer(
    const Fsr2DynamicColorTarget &target,
    const ResourceInfo &input,
    bool accepted,
    const char *reason,
    UINT exposure_slot)
{
    if (g_fsr2_transient_capture_frames_remaining.load(std::memory_order_acquire) == 0)
        return;
    const std::uint32_t session = g_fsr2_transient_capture_session.load(std::memory_order_relaxed);
    std::lock_guard lock(g_fsr2_transient_capture_mutex);
    std::ofstream out(fsr2_transient_capture_path(session), std::ios::app);
    if (!out)
        return;
    out << "{\"event\":\"producer\",\"session\":" << session
        << ",\"tick_ms\":" << GetTickCount64()
        << ",\"ps\":\"" << hex64(g_current_ps_hash.load(std::memory_order_relaxed)) << "\""
        << ",\"output\":\"" << hex64(target.resource_key) << "\""
        << ",\"input\":";
    write_fsr2_transient_resource(out, input);
    out << ",\"accepted\":" << (accepted ? 1 : 0)
        << ",\"reason\":\"" << (reason != nullptr ? reason : "") << "\""
        << ",\"exposure_slot\":";
    if (exposure_slot == UINT_MAX)
        out << "null";
    else
        out << exposure_slot;
    out << "}\n";
}

bool begin_fsr2_transient_capture(
    ID3D11DeviceContext *context,
    const TargetUpscalerDrawInfo &draw_info)
{
    g_fsr2_transient_capture_current_session = 0;
    g_fsr2_transient_capture_current_sample = 0;
    g_fsr2_transient_capture_snapshot = false;
    g_fsr2_transient_capture_result_recorded = false;

    std::uint32_t remaining =
        g_fsr2_transient_capture_frames_remaining.load(std::memory_order_acquire);
    while (remaining != 0 &&
        !g_fsr2_transient_capture_frames_remaining.compare_exchange_weak(
            remaining, remaining - 1, std::memory_order_acq_rel, std::memory_order_relaxed))
    {
    }
    if (remaining == 0)
        return false;

    const std::uint32_t session = g_fsr2_transient_capture_session.load(std::memory_order_relaxed);
    const std::uint32_t sample =
        g_fsr2_transient_capture_sample.fetch_add(1, std::memory_order_relaxed) + 1;
    g_fsr2_transient_capture_current_session = session;
    g_fsr2_transient_capture_current_sample = sample;
    g_fsr2_transient_capture_snapshot = sample == 1 || sample % 10 == 0 || remaining == 1;

    DispatchState snapshot {};
    {
        std::lock_guard lock(g_state_mutex);
        snapshot = g_state;
    }
    Fsr2ColorReplayState replay_state;
    const bool replay_available = acquire_fsr2_color_replay_state(replay_state);
    std::deque<Fsr2DynamicColorTarget> targets;
    {
        std::lock_guard lock(g_fsr2_dynamic_color_path_mutex);
        targets = g_fsr2_dynamic_color_targets;
    }

    {
        std::lock_guard lock(g_fsr2_transient_capture_mutex);
        std::ofstream out(fsr2_transient_capture_path(session), std::ios::app);
        if (out)
        {
            out << "{\"event\":\"target\",\"session\":" << session
                << ",\"sample\":" << sample
                << ",\"tick_ms\":" << GetTickCount64()
                << ",\"game_frame\":" << snapshot.frame_index
                << ",\"ps\":\"" << hex64(snapshot.current_ps_hash) << "\""
                << ",\"render_size\":[" << draw_info.render_width << "," << draw_info.render_height << "]"
                << ",\"output_size\":[" << draw_info.output_width << "," << draw_info.output_height << "]"
                << ",\"target_color\":\"" << hex64(draw_info.color_resource_key) << "\""
                << ",\"candidate_color\":\""
                << hex64(g_fsr2_candidate_color_resource.load(std::memory_order_relaxed)) << "\""
                << ",\"candidate_output\":\""
                << hex64(g_fsr2_candidate_producer_output_resource.load(std::memory_order_acquire)) << "\""
                << ",\"replay_available\":" << (replay_available ? 1 : 0);
            if (replay_available)
            {
                out << ",\"replay_output\":\"" << hex64(replay_state.producer_output_resource_key) << "\""
                    << ",\"replay_render_size\":[" << replay_state.render_width << ","
                    << replay_state.render_height << "]"
                    << ",\"exposure_slot\":";
                if (replay_state.exposure_slot == UINT_MAX)
                    out << "null";
                else
                    out << replay_state.exposure_slot;
            }
            out << ",\"srvs\":[";
            for (std::size_t slot = 0; slot < 7; ++slot)
            {
                if (slot != 0)
                    out << ",";
                write_fsr2_transient_resource(out, snapshot.ps_srvs[slot]);
            }
            out << "],\"rtvs\":[";
            for (std::size_t slot = 0; slot < 2; ++slot)
            {
                if (slot != 0)
                    out << ",";
                write_fsr2_transient_resource(out, snapshot.rtvs[slot]);
            }
            out << "],\"learned_targets\":[";
            for (std::size_t index = 0; index < targets.size(); ++index)
            {
                if (index != 0)
                    out << ",";
                out << "{\"key\":\"" << hex64(targets[index].resource_key) << "\""
                    << ",\"render_size\":[" << targets[index].render_width << ","
                    << targets[index].render_height << "]"
                    << ",\"output_size\":[" << targets[index].output_width << ","
                    << targets[index].output_height << "]}";
            }
            out << "]}\n";
        }
    }
    if (replay_available)
        release_fsr2_color_replay_state(replay_state);

    if (g_fsr2_transient_capture_snapshot && context != nullptr)
    {
        std::wostringstream stem;
        stem << L"transient_" << GetCurrentProcessId() << L"_s" << session << L"_"
            << std::setw(3) << std::setfill(L'0') << sample;
        ID3D11ShaderResourceView *early_color = acquire_fsr2_candidate_color_view(draw_info.color_resource_key);
        dump_fsr2_input_texture(context, early_color, 0, stem.str() + L"_early");
        if (early_color != nullptr)
            early_color->Release();
        ID3D11ShaderResourceView *late_color = nullptr;
        context->PSGetShaderResources(0, 1, &late_color);
        dump_fsr2_input_texture(context, late_color, 0, stem.str() + L"_late");
        if (late_color != nullptr)
            late_color->Release();
    }

    if (remaining == 1)
        LOG_DEBUG(blog::cat::probe, "fsr2_transient_capture_target_sequence_complete session=" + std::to_string(session));
    return true;
}

void record_fsr2_transient_capture_result(
    bool dispatch_succeeded,
    bool hook_entry_detected,
    bool color_replayed,
    bool skip_original_draw,
    std::uint32_t error_code,
    const std::string &error)
{
    if (g_fsr2_transient_capture_current_session == 0)
        return;
    std::lock_guard lock(g_fsr2_transient_capture_mutex);
    std::ofstream out(
        fsr2_transient_capture_path(g_fsr2_transient_capture_current_session), std::ios::app);
    if (out)
    {
        out << "{\"event\":\"result\",\"session\":" << g_fsr2_transient_capture_current_session
            << ",\"sample\":" << g_fsr2_transient_capture_current_sample
            << ",\"tick_ms\":" << GetTickCount64()
            << ",\"dispatch_succeeded\":" << (dispatch_succeeded ? 1 : 0)
            << ",\"hook_entry_detected\":" << (hook_entry_detected ? 1 : 0)
            << ",\"color_replayed\":" << (color_replayed ? 1 : 0)
            << ",\"skip_original_draw\":" << (skip_original_draw ? 1 : 0)
            << ",\"error_code\":" << error_code
            << ",\"error\":\"" << escape_fsr2_transient_json(error) << "\"}\n";
    }
    g_fsr2_transient_capture_result_recorded = true;
}

void finish_fsr2_transient_capture_fallback()
{
    if (g_fsr2_transient_capture_current_session != 0 &&
        !g_fsr2_transient_capture_result_recorded)
    {
        record_fsr2_transient_capture_result(false, false, false, false, 0, "fallback_before_dispatch");
    }
    g_fsr2_transient_capture_current_session = 0;
    g_fsr2_transient_capture_current_sample = 0;
    g_fsr2_transient_capture_snapshot = false;
    g_fsr2_transient_capture_result_recorded = false;
}

void release_fsr2_color_replay_state(Fsr2ColorReplayState &state)
{
    if (state.pixel_shader != nullptr)
        state.pixel_shader->Release();
    for (ID3D11ShaderResourceView *view : state.shader_resources)
    {
        if (view != nullptr)
            view->Release();
    }
    if (state.constant_buffer != nullptr)
        state.constant_buffer->Release();
    for (ID3D11SamplerState *sampler : state.samplers)
    {
        if (sampler != nullptr)
            sampler->Release();
    }
    state = {};
}

bool acquire_fsr2_color_replay_state(Fsr2ColorReplayState &state)
{
    std::lock_guard lock(g_fsr2_color_replay_mutex);
    if (g_fsr2_color_replay_state.pixel_shader == nullptr ||
        g_fsr2_color_replay_state.constant_buffer == nullptr)
    {
        return false;
    }

    state = g_fsr2_color_replay_state;
    state.pixel_shader->AddRef();
    for (ID3D11ShaderResourceView *view : state.shader_resources)
    {
        if (view != nullptr)
            view->AddRef();
    }
    state.constant_buffer->AddRef();
    for (ID3D11SamplerState *sampler : state.samplers)
    {
        if (sampler != nullptr)
            sampler->AddRef();
    }
    return true;
}

ID3D11ShaderResourceView *acquire_fsr2_color_replay_exposure_view(
    std::uint64_t producer_output_resource_key,
    std::uint64_t producer_generation,
    std::uint32_t render_width,
    std::uint32_t render_height)
{
    std::lock_guard lock(g_fsr2_color_replay_mutex);
    if (g_fsr2_color_replay_state.producer_output_resource_key != producer_output_resource_key ||
        g_fsr2_color_replay_state.producer_generation != producer_generation ||
        g_fsr2_color_replay_state.render_width != render_width ||
        g_fsr2_color_replay_state.render_height != render_height ||
        g_fsr2_color_replay_state.exposure_slot >= g_fsr2_color_replay_state.shader_resources.size())
    {
        return nullptr;
    }
    const UINT exposure_slot = g_fsr2_color_replay_state.exposure_slot;
    ID3D11ShaderResourceView *exposure = g_fsr2_color_replay_state.shader_resources[exposure_slot];
    if (exposure != nullptr)
        exposure->AddRef();
    return exposure;
}

bool acquire_fsr2_color_replay_output(
    ID3D11DeviceContext *context,
    std::uint32_t width,
    std::uint32_t height,
    DXGI_FORMAT format,
    ID3D11Resource **output,
    ID3D11ShaderResourceView **output_view)
{
    if (context == nullptr || output == nullptr || output_view == nullptr)
        return false;

    *output = nullptr;
    *output_view = nullptr;
    ID3D11Device *device = nullptr;
    context->GetDevice(&device);
    if (device == nullptr)
        return false;

    std::lock_guard lock(g_fsr2_color_replay_mutex);
    const bool recreate =
        g_fsr2_color_replay_device != device || g_fsr2_color_replay_output == nullptr ||
        g_fsr2_color_replay_output_width != width || g_fsr2_color_replay_output_height != height ||
        g_fsr2_color_replay_output_format != format;
    if (recreate)
    {
        if (g_fsr2_color_replay_output_view != nullptr)
            g_fsr2_color_replay_output_view->Release();
        if (g_fsr2_color_replay_output != nullptr)
            g_fsr2_color_replay_output->Release();
        if (g_fsr2_color_replay_device != nullptr)
            g_fsr2_color_replay_device->Release();
        g_fsr2_color_replay_device = device;
        g_fsr2_color_replay_output = nullptr;
        g_fsr2_color_replay_output_view = nullptr;
        g_fsr2_color_replay_output_width = 0;
        g_fsr2_color_replay_output_height = 0;
        g_fsr2_color_replay_output_format = DXGI_FORMAT_UNKNOWN;

        D3D11_TEXTURE2D_DESC description {};
        description.Width = width;
        description.Height = height;
        description.MipLevels = 1;
        description.ArraySize = 1;
        description.Format = format;
        description.SampleDesc.Count = 1;
        description.Usage = D3D11_USAGE_DEFAULT;
        description.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        HRESULT result = device->CreateTexture2D(&description, nullptr, &g_fsr2_color_replay_output);
        if (SUCCEEDED(result))
        {
            result = device->CreateShaderResourceView(
                g_fsr2_color_replay_output, nullptr, &g_fsr2_color_replay_output_view);
        }
        if (FAILED(result) || g_fsr2_color_replay_output == nullptr ||
            g_fsr2_color_replay_output_view == nullptr)
        {
            if (g_fsr2_color_replay_output_view != nullptr)
            {
                g_fsr2_color_replay_output_view->Release();
                g_fsr2_color_replay_output_view = nullptr;
            }
            if (g_fsr2_color_replay_output != nullptr)
            {
                g_fsr2_color_replay_output->Release();
                g_fsr2_color_replay_output = nullptr;
            }
            LOG_DEBUG(blog::cat::upscale, "fsr2_color_replay_output_create_failed hr=" +
                std::to_string(static_cast<long>(result)));
            return false;
        }
        g_fsr2_color_replay_output_width = width;
        g_fsr2_color_replay_output_height = height;
        g_fsr2_color_replay_output_format = format;
        LOG_DEBUG(blog::cat::upscale, "fsr2_color_replay_output_created size=" + std::to_string(width) + "x" +
            std::to_string(height) + " format=" + std::to_string(static_cast<std::uint32_t>(format)));
    }
    else
    {
        device->Release();
    }

    g_fsr2_color_replay_output->AddRef();
    g_fsr2_color_replay_output_view->AddRef();
    *output = g_fsr2_color_replay_output;
    *output_view = g_fsr2_color_replay_output_view;
    return true;
}

ID3D11ShaderResourceView *acquire_fsr2_neutral_exposure_view(ID3D11DeviceContext *context)
{
    if (context == nullptr)
        return nullptr;
    ID3D11Device *device = nullptr;
    context->GetDevice(&device);
    if (device == nullptr)
        return nullptr;

    std::lock_guard lock(g_fsr2_neutral_exposure_mutex);
    if (g_fsr2_neutral_exposure_device != device || g_fsr2_neutral_exposure_view == nullptr)
    {
        if (g_fsr2_neutral_exposure_view != nullptr)
            g_fsr2_neutral_exposure_view->Release();
        if (g_fsr2_neutral_exposure_texture != nullptr)
            g_fsr2_neutral_exposure_texture->Release();
        if (g_fsr2_neutral_exposure_device != nullptr)
            g_fsr2_neutral_exposure_device->Release();
        g_fsr2_neutral_exposure_device = device;
        g_fsr2_neutral_exposure_texture = nullptr;
        g_fsr2_neutral_exposure_view = nullptr;

        D3D11_TEXTURE2D_DESC description {};
        description.Width = 1;
        description.Height = 1;
        description.MipLevels = 1;
        description.ArraySize = 1;
        description.Format = DXGI_FORMAT_R32_FLOAT;
        description.SampleDesc.Count = 1;
        description.Usage = D3D11_USAGE_IMMUTABLE;
        description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const float neutral_exposure = 1.0f;
        D3D11_SUBRESOURCE_DATA initial_data {};
        initial_data.pSysMem = &neutral_exposure;
        initial_data.SysMemPitch = sizeof(neutral_exposure);
        HRESULT result = device->CreateTexture2D(
            &description, &initial_data, &g_fsr2_neutral_exposure_texture);
        if (SUCCEEDED(result))
        {
            result = device->CreateShaderResourceView(
                g_fsr2_neutral_exposure_texture, nullptr, &g_fsr2_neutral_exposure_view);
        }
        if (FAILED(result) || g_fsr2_neutral_exposure_view == nullptr)
        {
            if (g_fsr2_neutral_exposure_view != nullptr)
            {
                g_fsr2_neutral_exposure_view->Release();
                g_fsr2_neutral_exposure_view = nullptr;
            }
            if (g_fsr2_neutral_exposure_texture != nullptr)
            {
                g_fsr2_neutral_exposure_texture->Release();
                g_fsr2_neutral_exposure_texture = nullptr;
            }
            LOG_DEBUG(blog::cat::upscale, "fsr2_neutral_exposure_create_failed hr=" +
                std::to_string(static_cast<long>(result)));
            return nullptr;
        }
        LOG_DEBUG(blog::cat::upscale, "fsr2_neutral_exposure_created value=1");
    }
    else
    {
        device->Release();
    }

    g_fsr2_neutral_exposure_view->AddRef();
    return g_fsr2_neutral_exposure_view;
}

void maybe_track_fsr2_color_candidate(ID3D11DeviceContext *context, UINT element_count)
{
    if (g_config.fsr2_translation_mode < 3 || context == nullptr || element_count != 3)
        return;

    const std::optional<Fsr2DynamicColorTarget> target = match_fsr2_dynamic_color_producer();
    if (!target)
        return;
    const std::uint64_t producer_write_generation =
        note_fsr2_dynamic_producer_write(target->resource_key);

    std::array<ID3D11ShaderResourceView *, 7> shader_resources {};
    const UINT resource_count = g_config.fsr2_translation_mode >= 4
        ? static_cast<UINT>(shader_resources.size())
        : 1u;
    context->PSGetShaderResources(0, resource_count, shader_resources.data());
    if (shader_resources[0] == nullptr)
    {
        for (ID3D11ShaderResourceView *view : shader_resources)
        {
            if (view != nullptr)
                view->Release();
        }
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
        record_fsr2_transient_producer(*target, {}, false, "t0_unbound", UINT_MAX);
#endif
        return;
    }

    ResourceInfo candidate_color {};
    if (!read_resource_info(shader_resources[0], L"fsr2_color_candidate", candidate_color) ||
        candidate_color.width != target->render_width ||
        candidate_color.height != target->render_height ||
        !is_linear_scene_color_format(candidate_color.format))
    {
        for (ID3D11ShaderResourceView *view : shader_resources)
        {
            if (view != nullptr)
                view->Release();
        }
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
        record_fsr2_transient_producer(*target, candidate_color, false, "non_linear_or_size_mismatch", UINT_MAX);
#endif
        return;
    }
    if (g_config.fsr2_translation_mode >= 4 && g_config.fsr2_lock_color_producer_shader)
    {
        const std::uint64_t producer_shader_hash =
            g_current_ps_hash.load(std::memory_order_relaxed);
        std::uint64_t locked_shader_hash =
            g_fsr2_locked_color_producer_ps_hash.load(std::memory_order_relaxed);
        if (locked_shader_hash == 0 && producer_shader_hash != 0)
        {
            g_fsr2_locked_color_producer_ps_hash.compare_exchange_strong(
                locked_shader_hash,
                producer_shader_hash,
                std::memory_order_relaxed);
            locked_shader_hash = g_fsr2_locked_color_producer_ps_hash.load(std::memory_order_relaxed);
            if (locked_shader_hash == producer_shader_hash)
                LOG_DEBUG(blog::cat::upscale, "fsr2_color_producer_shader_locked ps=" + hex64(producer_shader_hash));
        }
        if (locked_shader_hash != 0 && producer_shader_hash != locked_shader_hash)
        {
            for (ID3D11ShaderResourceView *view : shader_resources)
            {
                if (view != nullptr)
                    view->Release();
            }
            const std::uint64_t rejected_count =
                g_fsr2_rejected_color_producer_count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (rejected_count <= 8 || rejected_count % 1024 == 0)
            {
                LOG_DEBUG(blog::cat::upscale, "fsr2_color_producer_shader_rejected count=" +
                    std::to_string(rejected_count) + " ps=" + hex64(producer_shader_hash) +
                    " locked=" + hex64(locked_shader_hash));
            }
            return;
        }
    }
    shader_resources[0]->AddRef();
    {
        std::lock_guard lock(g_fsr2_candidate_color_view_mutex);
        if (g_fsr2_candidate_color_view != nullptr)
            g_fsr2_candidate_color_view->Release();
        g_fsr2_candidate_color_view = shader_resources[0];
    }
    const std::uint64_t producer_generation = producer_write_generation;
    g_fsr2_candidate_color_resource.store(candidate_color.resource_key, std::memory_order_relaxed);
    g_fsr2_candidate_producer_output_resource.store(target->resource_key, std::memory_order_release);
    g_fsr2_candidate_producer_generation.store(producer_generation, std::memory_order_release);

    const UINT inferred_exposure_slot = g_config.fsr2_translation_mode >= 4
        ? infer_fsr2_exposure_slot(shader_resources)
        : UINT_MAX;
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    record_fsr2_transient_producer(
        *target, candidate_color, true, "matched", inferred_exposure_slot);
#endif

    if (g_config.fsr2_translation_mode >= 4)
    {
        Fsr2ColorReplayState state;
        context->PSGetShader(&state.pixel_shader, nullptr, nullptr);
        state.shader_resources = shader_resources;
        state.exposure_slot = inferred_exposure_slot;
        state.producer_output_resource_key = target->resource_key;
        state.producer_generation = producer_generation;
        state.render_width = target->render_width;
        state.render_height = target->render_height;
        context->PSGetConstantBuffers(0, 1, &state.constant_buffer);
        context->PSGetSamplers(0, static_cast<UINT>(state.samplers.size()), state.samplers.data());
        if (state.pixel_shader == nullptr || state.constant_buffer == nullptr)
        {
            release_fsr2_color_replay_state(state);
            return;
        }
        {
            std::lock_guard lock(g_fsr2_color_replay_mutex);
            release_fsr2_color_replay_state(g_fsr2_color_replay_state);
            g_fsr2_color_replay_state = state;
        }
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
        static std::atomic_uint64_t last_logged_output { 0 };
        const std::uint64_t previous_output = last_logged_output.exchange(
            target->resource_key, std::memory_order_relaxed);
        if (previous_output != target->resource_key)
        {
            LOG_DEBUG(blog::cat::upscale, "fsr2_dynamic_color_path_learned ps=" +
                hex64(g_current_ps_hash.load(std::memory_order_relaxed)) +
                " output=" + hex64(target->resource_key) +
                " input=" + hex64(candidate_color.resource_key) +
                " render=" + std::to_string(target->render_width) + "x" +
                std::to_string(target->render_height) +
                " exposure_slot=" +
                (state.exposure_slot == UINT_MAX ? std::string("none") : std::to_string(state.exposure_slot)));
        }
#endif
    }
    else
    {
        for (ID3D11ShaderResourceView *view : shader_resources)
        {
            if (view != nullptr)
                view->Release();
        }
    }
}


template <typename DrawCall>
bool replay_fsr2_color_processing(
    ID3D11DeviceContext *context,
    ID3D11ShaderResourceView *fsr_output_view,
    ID3D11RenderTargetView *final_render_target,
    const std::array<ID3D11RenderTargetView *, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> &restore_render_targets,
    ID3D11DepthStencilView *restore_depth_stencil,
    std::uint64_t producer_output_resource_key,
    std::uint64_t producer_generation,
    std::uint32_t render_width,
    std::uint32_t render_height,
    std::uint32_t output_width,
    std::uint32_t output_height,
    DrawCall &&draw_call)
{
    if (context == nullptr || fsr_output_view == nullptr || final_render_target == nullptr)
        return false;

    Fsr2ColorReplayState replay_state;
    if (!acquire_fsr2_color_replay_state(replay_state))
        return false;
    if (replay_state.producer_output_resource_key != producer_output_resource_key ||
        replay_state.producer_generation != producer_generation ||
        replay_state.render_width != render_width || replay_state.render_height != render_height)
    {
        release_fsr2_color_replay_state(replay_state);
        return false;
    }

    ID3D11PixelShader *restore_pixel_shader = nullptr;
    std::array<ID3D11ShaderResourceView *, 7> restore_shader_resources {};
    ID3D11Buffer *restore_constant_buffer = nullptr;
    std::array<ID3D11SamplerState *, 6> restore_samplers {};
    std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> restore_viewports {};
    UINT restore_viewport_count = static_cast<UINT>(restore_viewports.size());
    context->PSGetShader(&restore_pixel_shader, nullptr, nullptr);
    context->PSGetShaderResources(
        0, static_cast<UINT>(restore_shader_resources.size()), restore_shader_resources.data());
    context->PSGetConstantBuffers(0, 1, &restore_constant_buffer);
    context->PSGetSamplers(0, static_cast<UINT>(restore_samplers.size()), restore_samplers.data());
    context->RSGetViewports(&restore_viewport_count, restore_viewports.data());

    std::array<ID3D11ShaderResourceView *, 7> replay_shader_resources = replay_state.shader_resources;
    replay_shader_resources[0] = fsr_output_view;
    D3D11_VIEWPORT replay_viewport {};
    replay_viewport.Width = static_cast<float>(output_width);
    replay_viewport.Height = static_cast<float>(output_height);
    replay_viewport.MinDepth = 0.0f;
    replay_viewport.MaxDepth = 1.0f;

    if (g_original_om_set_render_targets != nullptr)
        g_original_om_set_render_targets(context, 1, &final_render_target, nullptr);
    else
        context->OMSetRenderTargets(1, &final_render_target, nullptr);
    if (g_original_rs_set_viewports != nullptr)
        g_original_rs_set_viewports(context, 1, &replay_viewport);
    else
        context->RSSetViewports(1, &replay_viewport);
    if (g_original_ps_set_shader != nullptr)
        g_original_ps_set_shader(context, replay_state.pixel_shader, nullptr, 0);
    else
        context->PSSetShader(replay_state.pixel_shader, nullptr, 0);
    if (g_original_ps_set_constant_buffers != nullptr)
        g_original_ps_set_constant_buffers(context, 0, 1, &replay_state.constant_buffer);
    else
        context->PSSetConstantBuffers(0, 1, &replay_state.constant_buffer);
    if (g_original_ps_set_samplers != nullptr)
        g_original_ps_set_samplers(context, 0, static_cast<UINT>(replay_state.samplers.size()), replay_state.samplers.data());
    else
        context->PSSetSamplers(0, static_cast<UINT>(replay_state.samplers.size()), replay_state.samplers.data());
    if (g_original_ps_set_shader_resources != nullptr)
    {
        g_original_ps_set_shader_resources(
            context, 0, static_cast<UINT>(replay_shader_resources.size()), replay_shader_resources.data());
    }
    else
    {
        context->PSSetShaderResources(
            0, static_cast<UINT>(replay_shader_resources.size()), replay_shader_resources.data());
    }

    std::forward<DrawCall>(draw_call)();

    std::array<ID3D11ShaderResourceView *, 7> null_shader_resources {};
    if (g_original_ps_set_shader_resources != nullptr)
        g_original_ps_set_shader_resources(
            context, 0, static_cast<UINT>(null_shader_resources.size()), null_shader_resources.data());
    else
        context->PSSetShaderResources(
            0, static_cast<UINT>(null_shader_resources.size()), null_shader_resources.data());
    if (g_original_om_set_render_targets != nullptr)
    {
        g_original_om_set_render_targets(
            context,
            static_cast<UINT>(restore_render_targets.size()),
            restore_render_targets.data(),
            restore_depth_stencil);
    }
    else
    {
        context->OMSetRenderTargets(
            static_cast<UINT>(restore_render_targets.size()),
            restore_render_targets.data(),
            restore_depth_stencil);
    }
    if (g_original_rs_set_viewports != nullptr)
        g_original_rs_set_viewports(context, restore_viewport_count, restore_viewports.data());
    else
        context->RSSetViewports(restore_viewport_count, restore_viewports.data());
    if (g_original_ps_set_shader != nullptr)
        g_original_ps_set_shader(context, restore_pixel_shader, nullptr, 0);
    else
        context->PSSetShader(restore_pixel_shader, nullptr, 0);
    if (g_original_ps_set_constant_buffers != nullptr)
        g_original_ps_set_constant_buffers(context, 0, 1, &restore_constant_buffer);
    else
        context->PSSetConstantBuffers(0, 1, &restore_constant_buffer);
    if (g_original_ps_set_samplers != nullptr)
        g_original_ps_set_samplers(context, 0, static_cast<UINT>(restore_samplers.size()), restore_samplers.data());
    else
        context->PSSetSamplers(0, static_cast<UINT>(restore_samplers.size()), restore_samplers.data());
    if (g_original_ps_set_shader_resources != nullptr)
    {
        g_original_ps_set_shader_resources(
            context, 0, static_cast<UINT>(restore_shader_resources.size()), restore_shader_resources.data());
    }
    else
    {
        context->PSSetShaderResources(
            0, static_cast<UINT>(restore_shader_resources.size()), restore_shader_resources.data());
    }

    if (restore_pixel_shader != nullptr)
        restore_pixel_shader->Release();
    for (ID3D11ShaderResourceView *view : restore_shader_resources)
    {
        if (view != nullptr)
            view->Release();
    }
    if (restore_constant_buffer != nullptr)
        restore_constant_buffer->Release();
    for (ID3D11SamplerState *sampler : restore_samplers)
    {
        if (sampler != nullptr)
            sampler->Release();
    }
    release_fsr2_color_replay_state(replay_state);

#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    const std::uint64_t replay_index = g_fsr2_color_replay_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (replay_index == 1 || replay_index % 1024 == 0)
        LOG_DEBUG(blog::cat::upscale, "fsr2_color_replay_succeeded count=" + std::to_string(replay_index));
#endif
    return true;
}

bool copy_fsr2_history_metadata(
    ID3D11DeviceContext *context,
    ID3D11ShaderResourceView *history_metadata_view,
    ID3D11RenderTargetView *output_metadata_view,
    const std::array<ID3D11RenderTargetView *, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> &restore_render_targets,
    ID3D11DepthStencilView *restore_depth_stencil)
{
    if (context == nullptr || history_metadata_view == nullptr || output_metadata_view == nullptr)
        return false;

    ResourceInfo history_info {};
    ResourceInfo output_info {};
    if (!read_resource_info(history_metadata_view, L"fsr2_history_metadata", history_info) ||
        !read_resource_info(output_metadata_view, L"fsr2_output_metadata", output_info) ||
        history_info.width != output_info.width || history_info.height != output_info.height ||
        history_info.format != output_info.format)
    {
        return false;
    }

    ID3D11Resource *history_resource = nullptr;
    ID3D11Resource *output_resource = nullptr;
    history_metadata_view->GetResource(&history_resource);
    output_metadata_view->GetResource(&output_resource);
    if (history_resource == nullptr || output_resource == nullptr || history_resource == output_resource)
    {
        if (history_resource != nullptr)
            history_resource->Release();
        if (output_resource != nullptr)
            output_resource->Release();
        return false;
    }

    ID3D11ShaderResourceView *null_view = nullptr;
    if (g_original_ps_set_shader_resources != nullptr)
        g_original_ps_set_shader_resources(context, 5, 1, &null_view);
    else
        context->PSSetShaderResources(5, 1, &null_view);
    if (g_original_om_set_render_targets != nullptr)
        g_original_om_set_render_targets(context, 0, nullptr, nullptr);
    else
        context->OMSetRenderTargets(0, nullptr, nullptr);

    if (g_original_copy_resource != nullptr)
        g_original_copy_resource(context, output_resource, history_resource);
    else
        context->CopyResource(output_resource, history_resource);

    if (g_original_ps_set_shader_resources != nullptr)
        g_original_ps_set_shader_resources(context, 5, 1, &history_metadata_view);
    else
        context->PSSetShaderResources(5, 1, &history_metadata_view);
    if (g_original_om_set_render_targets != nullptr)
    {
        g_original_om_set_render_targets(
            context,
            static_cast<UINT>(restore_render_targets.size()),
            restore_render_targets.data(),
            restore_depth_stencil);
    }
    else
    {
        context->OMSetRenderTargets(
            static_cast<UINT>(restore_render_targets.size()),
            restore_render_targets.data(),
            restore_depth_stencil);
    }

    history_resource->Release();
    output_resource->Release();
    return true;
}

// ⚠️ 2026-09-27：`Fsr2GpuTiming`（GPU timestamp 分段计时）整支**已删除** ——
//   实测全仓**无任何调用点**：`begin_fsr2_gpu_timing()` / `end_fsr2_gpu_timing()`
//   只被彼此引用，没有任何外部调用者，也不出现在函数指针表 / 宏展开 / 条件编译分支里
//   ⇒ 纯死代码。随之一并删除：`Fsr2GpuTimingSlot`、`g_fsr2_gpu_timing_*` 全局、
//   `release_fsr2_gpu_timing_queries()`、`collect_fsr2_gpu_timing_slot()`，
//   以及 ini 键 `Fsr2GpuTiming` 的读取点与 `Config::fsr2_gpu_timing` 字段。
bool consume_fsr2_optiscaler_config_reset()
{
    if (!g_config.fsr2_reset_on_optiscaler_config_change)
        return false;

    const ULONGLONG now = GetTickCount64();
    std::uint64_t next_poll = g_fsr2_optiscaler_config_next_poll_tick.load(std::memory_order_relaxed);
    if (now >= next_poll &&
        g_fsr2_optiscaler_config_next_poll_tick.compare_exchange_strong(
            next_poll,
            now + 250,
            std::memory_order_relaxed))
    {
        WIN32_FILE_ATTRIBUTE_DATA attributes {};
        const std::filesystem::path optiscaler_config =
            g_module_dir.parent_path() / L"OptiScaler" / L"OptiScaler.ini";
        if (GetFileAttributesExW(
                optiscaler_config.c_str(),
                GetFileExInfoStandard,
                &attributes) != 0)
        {
            ULARGE_INTEGER last_write {};
            last_write.LowPart = attributes.ftLastWriteTime.dwLowDateTime;
            last_write.HighPart = attributes.ftLastWriteTime.dwHighDateTime;
            const std::uint64_t previous_write = g_fsr2_optiscaler_config_last_write.exchange(
                last_write.QuadPart,
                std::memory_order_relaxed);
            if (previous_write != 0 && previous_write != last_write.QuadPart)
            {
                g_fsr2_optiscaler_config_reset_frames_remaining.store(
                    g_config.fsr2_optiscaler_config_reset_frames,
                    std::memory_order_release);
                LOG_INFO(blog::cat::coexist, "fsr2_optiscaler_config_changed reset_frames=" +
                    std::to_string(g_config.fsr2_optiscaler_config_reset_frames));
            }
        }
    }

    std::uint32_t remaining =
        g_fsr2_optiscaler_config_reset_frames_remaining.load(std::memory_order_acquire);
    while (remaining != 0)
    {
        if (g_fsr2_optiscaler_config_reset_frames_remaining.compare_exchange_weak(
                remaining,
                remaining - 1,
                std::memory_order_acq_rel))
        {
            return true;
        }
    }
    return false;
}

bool should_reset_for_optiscaler_log_activity()
{
    if (!g_config.fsr2_reset_on_optiscaler_log_change)
        return false;

    const ULONGLONG now = GetTickCount64();
    std::uint64_t next_poll = g_fsr2_optiscaler_log_next_poll_tick.load(std::memory_order_relaxed);
    if (now >= next_poll &&
        g_fsr2_optiscaler_log_next_poll_tick.compare_exchange_strong(
            next_poll,
            now + 100,
            std::memory_order_relaxed))
    {
        WIN32_FILE_ATTRIBUTE_DATA attributes {};
        const std::filesystem::path optiscaler_log =
            g_module_dir.parent_path() / L"OptiScaler" / L"OptiScaler.log";
        if (GetFileAttributesExW(optiscaler_log.c_str(), GetFileExInfoStandard, &attributes) != 0)
        {
            ULARGE_INTEGER last_write {};
            last_write.LowPart = attributes.ftLastWriteTime.dwLowDateTime;
            last_write.HighPart = attributes.ftLastWriteTime.dwHighDateTime;
            const std::uint64_t previous_write = g_fsr2_optiscaler_log_last_write.exchange(
                last_write.QuadPart,
                std::memory_order_relaxed);
            if (previous_write != 0 && previous_write != last_write.QuadPart)
            {
                const ULONGLONG reset_until = now + g_config.fsr2_optiscaler_log_reset_duration_ms;
                g_fsr2_optiscaler_log_reset_until_tick.store(reset_until, std::memory_order_release);
                LOG_INFO(blog::cat::coexist, "fsr2_optiscaler_log_activity reset_duration_ms=" +
                    std::to_string(g_config.fsr2_optiscaler_log_reset_duration_ms));
            }
        }
    }

    return now < g_fsr2_optiscaler_log_reset_until_tick.load(std::memory_order_acquire);
}

// SEH 保护的进程内浮点转储（读取游戏内存；仅用于诊断，指针无效时安全返回 0）。
static std::size_t read_game_floats_seh(std::uint64_t ptr, float *out, std::size_t count)
{
    if (ptr == 0)
        return 0;
    __try
    {
        std::memcpy(out, reinterpret_cast<const void *>(ptr), count * sizeof(float));
        return count;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}

// sdk234 未接管原因的低频诊断（2026-09-19：从 try_fsr2_translation_draw
// 内抽出，该函数原约 1800 行）。
//
// **只读**：不修改任何状态机状态，只写自己的静态节流计数器 —— 因此可安全抽出，
// 不会影响 dispatch/gate 语义。
// 双入口第二次进入（同代次、刚派发过）不算异常，过滤掉。
void log_sdk234_skip_reason(
    const void *inst_state,
    std::uint64_t match_inst,
    std::uint64_t draw_out_ptr,
    std::uint64_t sdk234_now,
    std::uint64_t last_dispatch_tick,
    std::uint32_t render_width,
    std::uint32_t render_height)
{
    static std::atomic_uint64_t sdk234_skip_count { 0 };
    static std::atomic_uint64_t sdk234_skip_next { 1 };
    const bool second_entry_like =
        inst_state != nullptr && last_dispatch_tick != 0 &&
        sdk234_now - last_dispatch_tick <= 50;
    if (second_entry_like)
        return;

    const std::uint64_t sc = sdk234_skip_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (sc != 1 && sc != sdk234_skip_next.load(std::memory_order_relaxed))
        return;

    sdk234_skip_next.store(sc * 8 + 1, std::memory_order_relaxed);
    const std::string reason = match_inst == 0 ? "NO_TOKEN" : "GATE_STALE";
    const std::uint64_t ago_ms =
        inst_state != nullptr && last_dispatch_tick != 0 ? sdk234_now - last_dispatch_tick : 0;
    // 已知实例代次/帧状态：判断"实例 Render 未被捕获"（:g 远离 glob）还是
    // "代次在推进但 bridge 门控异常"（:g 接近 glob 却仍 gate_stale）。
    std::string insts_state;
    {
        std::uint64_t insts[8] {};
        std::size_t inst_n = 0;
        il2cpp_callsite::known_instances(insts, 8, inst_n);
        for (std::size_t i = 0; i < inst_n; ++i)
        {
            il2cpp_callsite::CapturedParams ip {};
            std::uint64_t ig = 0;
            il2cpp_callsite::last_params_for(insts[i], ip, ig);
            if (i > 0)
                insts_state += ",";
            insts_state += hex64(insts[i] & 0xFFFFFFFFull) +
                ":g" + std::to_string(ig) +
                ":f" + std::to_string(ip.frame_index);
        }
    }
    LOG_DEBUG(blog::cat::upscale, "ffx12_skip count=" + std::to_string(sc) +
        " rc=" + reason +
        " inst=" + hex64(match_inst & 0xFFFFFFFFull) +
        " out=" + hex64(draw_out_ptr) +
        " sdk234_out=" + hex64(g_sdk234_output_ptr) +
        " ago_ms=" + std::to_string(ago_ms) +
        " render=" + std::to_string(render_width) + "x" +
        std::to_string(render_height) +
        " glob=" + std::to_string(il2cpp_callsite::params_generation()) +
        " insts=" + insts_state);
}

// 一次性原生参数探测（诊断用，Ffx12Probe=1 时启用；正式版不编译）。
//
// 2026-09-19：从 try_fsr2_translation_draw 内抽出（该函数原约 1800 行）。
// **纯诊断**：已逐项核实对 g_sdk234_output_ptr / g_sdk234_output_tick / st-> / g_config.
// 的写入均为 **0 处** —— 只写自己的静态节流计数器与 dump 文件，不影响 dispatch 语义。
// 整个函数体在 !RELEASE_RUNTIME 下才编译，故对发布版是**编译期无操作**。
//
// 外部依赖仅 5 个：context、call_params，以及 color/depth/motion 三张纹理（用于记录格式）。
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
void probe_native_params_once(
    ID3D11DeviceContext *context,
    const il2cpp_callsite::CapturedParams &call_params,
    ID3D11Texture2D *color_tex,
    ID3D11Texture2D *depth_tex,
    ID3D11Texture2D *motion_tex)
{
    if (g_config.ffx12_probe)
    {
    static std::atomic_uint32_t sdk234_probe_round { 0 };
    static std::atomic_bool sdk234_cb0_done { false };
    const std::uint32_t probe_round = sdk234_probe_round.fetch_add(1, std::memory_order_relaxed) + 1;
    const bool probe_full = probe_round == 1;
    const bool probe_cb0 = !sdk234_cb0_done.load(std::memory_order_relaxed) && probe_round <= 32;
    if (probe_full || probe_cb0)
    {
        std::string probe;
        if (probe_full)
            probe = "ffx12_probe";
        else
            probe = "ffx12_probe_cb0";
        if (probe_full)
        {
            ID3D11PixelShader *ps = nullptr;
            context->PSGetShader(&ps, nullptr, nullptr);
            if (ps)
            {
                const ShaderInfo si = lookup_pixel_shader_info(ps);
                probe += " ps_hash=" + hex64(si.hash);
                ps->Release();
            }
            ID3D11ShaderResourceView *psrvs[8] = {};
            context->PSGetShaderResources(0, 8, psrvs);
            for (int i = 0; i < 8; ++i)
            {
                if (!psrvs[i])
                    continue;
                ID3D11Resource *res = nullptr;
                psrvs[i]->GetResource(&res);
                if (res)
                {
                    ID3D11Texture2D *tex = nullptr;
                    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D),
                                                      reinterpret_cast<void **>(&tex))))
                    {
                        D3D11_TEXTURE2D_DESC td {};
                        tex->GetDesc(&td);
                        probe += " s" + std::to_string(i) + "=" + std::to_string(td.Format) + "x" +
                            std::to_string(td.Width) + "x" + std::to_string(td.Height);
                        tex->Release();
                    }
                    res->Release();
                }
                psrvs[i]->Release();
            }
            ID3D11RenderTargetView *prtvs[4] = {};
            ID3D11DepthStencilView *pdsv = nullptr;
            context->OMGetRenderTargets(4, prtvs, &pdsv);
            for (int i = 0; i < 4; ++i)
            {
                if (!prtvs[i])
                    continue;
                ID3D11Resource *res = nullptr;
                prtvs[i]->GetResource(&res);
                if (res)
                {
                    ID3D11Texture2D *tex = nullptr;
                    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D),
                                                      reinterpret_cast<void **>(&tex))))
                    {
                        D3D11_TEXTURE2D_DESC td {};
                        tex->GetDesc(&td);
                        probe += " r" + std::to_string(i) + "=" + std::to_string(td.Format) + "x" +
                            std::to_string(td.Width) + "x" + std::to_string(td.Height);
                        tex->Release();
                    }
                    res->Release();
                }
                prtvs[i]->Release();
            }
            if (pdsv)
                pdsv->Release();
        }
        std::uint8_t cb0[512] {};
        std::size_t cb0_size = 0;
        {
            ID3D11Buffer *bound_cb = nullptr;
            context->PSGetConstantBuffers(0, 1, &bound_cb);
            if (bound_cb)
            {
                const std::uint64_t cb_key = reinterpret_cast<std::uint64_t>(bound_cb);
                g_trace_ps_cb0_key.store(cb_key, std::memory_order_relaxed);
                const auto snap_it = g_buffer_snapshots.find(cb_key);
                if (snap_it != g_buffer_snapshots.end())
                {
                    cb0_size = snap_it->second.size();
                    std::memcpy(cb0, snap_it->second.data(),
                                cb0_size < sizeof(cb0) ? cb0_size : sizeof(cb0));
                }
                bound_cb->Release();
            }
        }
        probe += " cb0_size=" + std::to_string(cb0_size);
        if (cb0_size > 0)
        {
            sdk234_cb0_done.store(true, std::memory_order_relaxed);
            probe += " cb0=";
            const std::size_t floats = cb0_size / 4;
            for (std::size_t i = 0; i < floats; ++i)
            {
                probe += std::to_string(reinterpret_cast<const float *>(cb0)[i]);
                if (i + 1 < floats)
                    probe += ",";
            }
        }
        LOG_INFO(blog::cat::probe, probe);
    }
    // ---- 输入内容采样（前 3 轮 + 每 64 轮；motion 3×3 网格 + mvmax） ----
    if (probe_round <= 3 || probe_round % 64 == 0)
    {
        std::string samples = "ffx12_samples round=" + std::to_string(probe_round);
        append_tex_samples(samples, "color", color_tex, context);
        append_tex_samples(samples, "depth", depth_tex, context);
        append_tex_samples(samples, "motion", motion_tex, context, true, true);
        bool last_reset = false;
        std::uint64_t ctx_recreates = 0;
        ffx12::debug_state(last_reset, ctx_recreates);
        samples += " reset=" + std::to_string(last_reset ? 1 : 0) +
            " recreates=" + std::to_string(ctx_recreates);
        LOG_INFO(blog::cat::upscale, samples);
    }
    // ---- cb0 逐帧跟踪（前 32 轮）：jitter/frame/instance 与 cb0 tail 的对应 ----
    if (probe_round <= 32)
    {
        std::string track = "ffx12_cb0_track round=" + std::to_string(probe_round) +
            " inst=" + hex64(call_params.instance & 0xFFFFFFFFull) +
            " frame=" + std::to_string(call_params.frame_index) +
            " jit_norm=" + std::to_string(call_params.jitter_x) + "," +
            std::to_string(call_params.jitter_y);
        ID3D11Buffer *bound_cb = nullptr;
        context->PSGetConstantBuffers(0, 1, &bound_cb);
        if (bound_cb)
        {
            const std::uint64_t cb_key = reinterpret_cast<std::uint64_t>(bound_cb);
            g_trace_ps_cb0_key.store(cb_key, std::memory_order_relaxed);
            const auto snap_it = g_buffer_snapshots.find(cb_key);
            if (snap_it != g_buffer_snapshots.end() && snap_it->second.size() >= 464)
            {
                const float *f = reinterpret_cast<const float *>(snap_it->second.data());
                track += " cb0_96_115=";
                for (int i = 96; i < 116; ++i)
                {
                    track += std::to_string(f[i]);
                    if (i < 115)
                        track += ",";
                }
            }
            else
            {
                track += " cb0_snap_missing";
            }
            bound_cb->Release();
        }
        LOG_INFO(blog::cat::upscale, track);
    }
    // ---- 一次性实例/上下文内存 dump（前 2 轮；找原生 near/far/fov/exposure 等参数） ----
    if (probe_round <= 2)
    {
        std::string mem = "ffx12_mem_dump round=" + std::to_string(probe_round);
        append_mem_dump(mem, "inst", call_params.instance, 32);
        append_mem_u64(mem, "inst_ptr", call_params.instance, 32);
        append_mem_dump(mem, "ctx", call_params.context, 16);
        append_mem_u64(mem, "ctx_ptr", call_params.context, 32);
        LOG_INFO(blog::cat::probe, mem);
        // 原生参数全量转储（日志截断放不下；第 1 轮写文件，供离线分析 fov/near/far）：
        // 实例前 8KB + 上下文前 4KB + cb0 全量（496B）
        if (probe_round == 1)
        {
            FILE *f = nullptr;
            if (fopen_s(&f, "sdk234_native_dump.bin", "wb") == 0 && f)
            {
                if (call_params.instance)
                    fwrite(reinterpret_cast<const void *>(call_params.instance), 1, 8192, f);
                if (call_params.context)
                    fwrite(reinterpret_cast<const void *>(call_params.context), 1, 4096, f);
                // cb0 全量（含实例字段的 render/display/jitter 段）：快照钩子可能缺失，
                // 用 staging 直读兜底（CopyResource + Map）
                {
                    ID3D11Buffer *bound_cb = nullptr;
                    context->PSGetConstantBuffers(0, 1, &bound_cb);
                    if (bound_cb)
                    {
                        D3D11_BUFFER_DESC bd {};
                        bound_cb->GetDesc(&bd);
                        const UINT cb_size = bd.ByteWidth > 4096 ? 4096 : bd.ByteWidth;
                        D3D11_BUFFER_DESC sd {};
                        sd.ByteWidth = cb_size;
                        sd.Usage = D3D11_USAGE_STAGING;
                        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                        ID3D11Buffer *staging_cb = nullptr;
                        ID3D11Device *dev = nullptr;
                        context->GetDevice(&dev);
                        if (dev &&
                            SUCCEEDED(dev->CreateBuffer(&sd, nullptr, &staging_cb)) &&
                            staging_cb != nullptr)
                        {
                            context->CopyResource(staging_cb, bound_cb);
                            context->Flush();
                            D3D11_MAPPED_SUBRESOURCE m {};
                            if (SUCCEEDED(context->Map(staging_cb, 0,
                                                       D3D11_MAP_READ, 0, &m)) &&
                                m.pData)
                            {
                                fwrite(m.pData, 1, cb_size, f);
                                context->Unmap(staging_cb, 0);
                            }
                            staging_cb->Release();
                        }
                        if (dev)
                            dev->Release();
                        bound_cb->Release();
                    }
                }
                fclose(f);
                LOG_DEBUG(blog::cat::upscale, "ffx12_native_dump written=sdk234_native_dump.bin");
            }
        }
    }
    } // if (g_config.ffx12_probe)
}
#endif // !DX11FSRBRIDGE_RELEASE_RUNTIME

// 2026-12-17（多机位斜切分屏串台）：禁止做成模板函数——此前未使用的 DrawCall 模板参数
// 让 hooked_draw_indexed 与 hooked_draw 各自实例化了一份 try_fsr2_translation_draw，
// 导致内部 sdk234_insts[8] 等 29 个 static 状态分裂成两套互不可见的副本，跨 Draw/DrawIndexed
// 的多机位场景下不同机位画面被送进同一个 ffxContext。
bool try_fsr2_translation_draw(
    ID3D11DeviceContext *context,
    UINT element_count,
    const std::optional<TargetUpscalerDrawInfo> &inspected_draw_info)
{
    const std::uint32_t translation_mode = g_config.fsr2_translation_mode;
    if (translation_mode == 0 || context == nullptr)
        return false;

    // 旧翻译层上下文重置（upscaler_stall 恢复）已移除——新架构仅 ffx12 链路。

    if (unsafe_dx11_on12_backend_selected())
    {
        if (!g_fsr2_dx11on12_block_logged.load(std::memory_order_relaxed) &&
            !g_fsr2_dx11on12_block_logged.exchange(true, std::memory_order_relaxed))
            LOG_WARN(blog::cat::upscale, "fsr2_translation_blocked unsafe_dx11_on12_backend=1 fallback=original_draw");
        return false;
    }
    if (g_fsr2_dx11on12_block_logged.load(std::memory_order_relaxed))
        g_fsr2_dx11on12_block_logged.store(false, std::memory_order_relaxed);

    // 两个调用点（hooked_draw / hooked_draw_indexed）都已在本帧对该 draw inspect
    // 过一次并传入结果；这里不再回退重查，避免按需查询模式下的重复内省。
    const std::optional<TargetUpscalerDrawInfo> &draw_info = inspected_draw_info;
    if (!draw_info)
        return false;
    // 2026-12-19（超采样 1:1 AA）：移除 render > output 拒绝，改由 FFX12 后端按 render -> render (1.00x)
    // Native AA 派发后 D3D11 下采样回 output；仅保留零尺寸保护（NGX 超采样暂在 ffx12::dispatch 拒绝并 fail-open）。
    if (draw_info->render_width == 0 || draw_info->render_height == 0 ||
        draw_info->output_width == 0 || draw_info->output_height == 0)
        return false;

    const std::uint64_t candidate_index =
        g_fsr2_translation_candidate_count.fetch_add(1, std::memory_order_relaxed) + 1;
    const std::uint64_t packed_dims =
        (static_cast<std::uint64_t>(draw_info->render_width & 0xFFFFu) << 48) |
        (static_cast<std::uint64_t>(draw_info->render_height & 0xFFFFu) << 32) |
        (static_cast<std::uint64_t>(draw_info->output_width & 0xFFFFu) << 16) |
        static_cast<std::uint64_t>(draw_info->output_height & 0xFFFFu);
    static std::atomic_uint64_t last_candidate_dims { 0 };
    const bool dims_changed =
        last_candidate_dims.load(std::memory_order_relaxed) != packed_dims &&
        last_candidate_dims.exchange(packed_dims, std::memory_order_relaxed) != packed_dims;
    if (candidate_index == 1 || dims_changed)
    {
        LOG_INFO(blog::cat::upscale, "fsr2_translation_candidate render=" +
            std::to_string(draw_info->render_width) + "x" + std::to_string(draw_info->render_height) +
            " output=" + std::to_string(draw_info->output_width) + "x" + std::to_string(draw_info->output_height) +
            " mode=" + std::to_string(translation_mode));
    }

    // ---- Phase 2: 调用点驱动的 FSR2 2.3.4 后端（不经 OptiScaler、不经 cb0 jitter） ----
    // il2cpp 必须激活（RVA 特征识别对齐后——国际服通过 Ffx12Il2CppRvaAutoScan 自动定位）
    //
    // 修复①(b)：本 draw 是"认得出是累积 draw、却认不出属于哪个实例"的那一类，且在
    // P1 多实例局面下 ⇒ 由函数末的收尾 gate 放行游戏原生（而不是吞掉它）。为什么需要
    // 一个外层变量：收尾 gate 在下面这个大 if 之外（见 try_fsr2_translation_draw 末尾）。
    bool release_untagged_accumulate = false;
    if (g_config.ffx12 && il2cpp_callsite::active())
    {
        // 2026-08-25（多实例修复）：状态按实例隔离。旧实现 = 全局代次门控 + 全局参数：
        // UI/次实例的 Render 会抬升全局代次并覆写全局参数 → 主 accumulate draw 偶发
        // 用错实例（jitter/frame/context key）或 gate 提前命中 → 原生帧漏出（无蓝框）+ 闪烁。
        // 现在：hook 侧按实例存参数/代次；draw→实例 用"输出关联"（该实例写过的双缓冲
        // 输出指针 r1a/r1b，确定性；实例重建后输出纹理复用，按"最新 Render 代次"裁决）
        // + "尺寸+最新代次"bootstrap；每实例代次门控（每 Render 一次派发）。
        struct Sdk234InstState
        {
            std::uint64_t instance = 0;
            std::uint64_t last_gen = 0;           // 已消费代次
            // 仅诊断：Render generation 与游戏 frame_index 不是同一概念。若同一
            // frame_index 被多个新 generation 推进 SDK history，记录事实但不改变
            // dispatch 行为，避免在未证实前把正常多视图渲染误判为重复帧。
            std::uint32_t last_dispatched_frame = 0;
            std::uint64_t last_dispatched_frame_gen = 0;
            std::uint64_t duplicate_frame_count = 0;
            std::uint64_t last_dispatch_tick = 0; // 接管空窗检测
            std::uint64_t last_frame_tick = 0;    // 帧间隔测量
            // 帧时间步：高精度 + 游戏帧号门控——
            // 同帧多次 dispatch（alternate 双缓冲/多视图）共享同一时间步；
            // 不同帧间 dt = QPC 实测真实帧间隔。
            std::uint64_t last_frame_index = 0;
            std::uint64_t last_dispatch_us = 0;
            std::uint64_t last_gap_log_tick = 0;
            std::uint64_t out_a = 0, out_b = 0;   // 该实例写过的输出（双缓冲）
            std::uint64_t out_a_tick = 0, out_b_tick = 0; // 各输出上次派发时间（每输出 gate）
            ID3D11Texture2D *last_sdk_output = nullptr; // 当前 Render generation 的首个 SDK 输出（持有引用）
            std::uint64_t last_sdk_output_gen = 0;
            std::uint64_t last_repair_gen = 0; // 每个 canonical generation 至多修复一次 alternate
            // direct-only 故障恢复：失败 token 绝不能在 TTL 内反复推进或复用旧输出；
            // 下一枚有效 token 必须以 reset 重新建立 history。
            bool reset_next = false;
            std::uint64_t invalidated_gen = 0;
            std::uint64_t invalidation_count = 0;
            float prev_jx = 0.0f, prev_jy = 0.0f; // jdelay 上一帧 jitter
            // 2026-08-25（AA 修复）：cb0 jitter 槽位自适应——不同视图/着色器变体的 jitter
            // 可能在不同槽位（[28].xy / [27].zw / [26].zw，probe 实证布局）。探测两帧后
            // **锁定**首个逐帧变化的槽（每帧重选会弹跳混入恒定槽零抖动帧 → 破坏累积相位）。
            float jit_probe[3][2] {}; // 首帧各槽探测值
            int jit_state = 0;        // 0=首帧探测, 1=已锁定
            bool jit_locked = false;
            int jit_slot = 0;
            // P1 单实例裁决用的三个字段（只读语义，不参与本实例的 dispatch 行为）：
            std::uint64_t render_area = 0;       // 该实例的 render 面积（裁决主键）
            std::uint64_t first_seen_seq = 0;    // 首次出现次序（裁决次键，越小越早）
            std::uint64_t p1_last_seen_tick = 0; // 最近一次被本函数匹配到的时刻（活性判据）
            // 2026-12-23（P1 多实例活性改用 Present 帧级 + 同帧次序交棒）：
            //   记录匹配时的 Present 帧计数与本帧内匹配次序，才能按"真实完成帧"
            //   判断实例是否还在出画，并在同帧次序允许时完成 0 帧交棒。默认 0
            //   由 `Sdk234InstState{}` 归零；它们不是接管残留（交棒释放时刻意保留，
            //   否则老实例的活性/次序记忆会被抹掉）。
            std::uint64_t p1_last_seen_present = 0; // 最近一次匹配时观察到的 Present 帧计数
            std::uint64_t p1_last_frame_order = 0;  // 该 Present 帧内的匹配次序（1 起）
            std::uint64_t p1_prev_seen_present = 0; // 上一帧匹配时的 Present 帧计数
            std::uint64_t p1_prev_frame_order = 0;  // 上一帧内的匹配次序
            bool p1_was_taker = false;           // 诊断：上一轮是否持接管权（判"交棒"事件用）
            // 修复①：本实例"离开接管"（交棒给别人）的次数 + 交棒后纯原生窗口的截止 tick
            // （窗口内绝不拦截它的累积 draw，见下方 k_p1_native_release_ms）。
            std::uint64_t takeover_leave_count = 0;
            std::uint64_t native_until_tick = 0;
            std::uint64_t native_window_count = 0;
            // 诊断（Ffx12SingleInstanceDiag=1 才写）：本实例最近一次真正派发时用的
            // 输入纹理对。用于检测"同一组 color/depth 被两个实例先后使用"=
            // 视图↔实例 归属错配（两路 render 尺寸相同 ⇒ (instance,w,h) 过滤器区分不了）。
            std::uint64_t dbg_color = 0;
            std::uint64_t dbg_depth = 0;
            // ---- 【功能 · B124】本实例**上一次真正派发**用的 color 采样来源（输入归属证据）----
            // 消费者是**决策**、不是日志：路径 2 的候选选择（"来源命中 ⇒ 首选" /
            // "来源不同且记忆新鲜 ⇒ 排除"）与多义拒绝的豁免判据 `claim_input_owned` 都读它
            // ⇒ 属于 B124 的归属修法（修左右 1:1 分屏的可见抖动）⇒ 发布构建**必须保留**。
            // ⚠️ 口径：只在**派发成功**时更新（"上次派发用的那张"才有归属含义）。
            std::uint64_t acc_in_color = 0;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
            // ---- 【仅诊断 · B123】本实例的累积 draw"去向"分布（纯计数，不做任何决策）----
            // 为什么必须有：单实例接管下**被选中**那一路"没进 dispatch"的 draw 此前没有计数器
            //   （`ffx12_single_instance_passthrough` 只统计**未选中**那一路；fail-closed 那一类
            //   完全不可见）⇒ 实机出现"被选中实例只派发 2 次 / 另一路 passthrough 6656 次"却
            //   答不出"那 6654 个 draw 去哪了"。
            // 口径（与 `fsr2_family_takeover::classify_accumulate_destination` 逐条一致）：
            //   acc_seen = 本实例被认领的累积 draw 总数；下面各桶之和应等于它（可对账）。
            std::uint64_t acc_seen = 0;
            std::uint64_t acc_dispatch = 0;            // ① 进了 dispatch
            std::uint64_t acc_dispatch_repair = 0;      // ①' 输出修复拷贝
            std::uint64_t acc_dispatch_reuse = 0;       // ①'' 同代次复用拷贝
            std::uint64_t acc_pass_not_taker = 0;       // ② 未被选中 ⇒ 放行原生
            std::uint64_t acc_pass_refuse = 0;          // ② 多义拒绝 ⇒ 放行原生
            std::uint64_t acc_pass_native_window = 0;   // ② 交棒后的纯原生窗口
            std::uint64_t acc_pass_strict = 0;          // ② E2 严格匹配
            std::uint64_t acc_fail_closed = 0;          // ③ 被 fail-closed 吞掉（既不派发也不放行）
            std::uint64_t acc_dispatch_failed = 0;      // ⑤ 其它：派发失败（fail-open）
            std::uint64_t acc_texture_missing = 0;      // ⑤ 其它：纹理取不到
            // ---- 【仅诊断 · B123/B125】本实例**上一次真正派发**时的输入/输出资源键 ----
            // 用途：让"每一路各自的输入资源键"成为可读事实（两路同键时直接看得见），
            //   并给 `ffx12_input_alias` 的"并发 / 陈旧记录"分类提供那条记录的时刻。
            // ⚠️ `acc_in_color` **不在本门控内**（它是 B124 的功能证据，见上）。
            std::uint64_t acc_in_depth = 0;
            std::uint64_t acc_in_motion = 0;
            std::uint64_t acc_in_out = 0;
            std::uint64_t acc_in_tick = 0;   // 上面这组指针的记录时刻（GetTickCount64）
            std::uint32_t acc_in_frame = 0;  // 最近一次派发的游戏帧号
            std::uint32_t acc_in_match_path = 0; // 该 draw 是怎么被认领的（1/2/3）
            std::uint32_t acc_in_slots = 0;      // 打包的槽位（color|depth<<8|motion<<16|out<<24）
            std::uint64_t acc_log_tick = 0;      // 本实例上一行对账日志的时刻（限频用）
            // ---- 【仅诊断 · B125】**喂进去**的抖动 + 它的新鲜度（纯诊断）----
            // 为什么需要：本场实机（`ffx12_dispatch` 的 `jitter_px=`）显示，进程最初几帧之后
            //   每个实例的抖动**恒定不变**（分屏那一路 13/13、另一路 108/108 次采样同值）
            //   ⇒ FSR 时域累积失去亚像素采样多样性（本仓记录："抖动冻结 → 无 AA"），
            //   与"画面偏软 + 边缘闪"同形。这里只记录**实际喂进去**的那一对值，
            //   以及"与上一帧逐位相同"的连续帧数（判据本体在纯函数里，可离线单测）。
            float acc_in_jit_x = 0.0f;
            float acc_in_jit_y = 0.0f;
            std::uint32_t acc_in_jit_frozen = 0; // 连续"与上一帧相同"的帧数（0 = 本帧有变化）
            float jit_last_x = 0.0f;             // 上一帧喂进去的抖动（本实例独立）
            float jit_last_y = 0.0f;
            bool jit_last_valid = false;
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（去向计数 + 输入/输出键 + 抖动新鲜度 —— 只喂日志）
        };
        static Sdk234InstState sdk234_insts[8] {};
        static std::size_t sdk234_inst_count = 0;
        static std::uint64_t sdk234_inst_seq = 0;
        // P1：**当前接管者**（每轮裁决都会刷新；未裁决时保持上一次的值）。
        // 放在函数层静态是为了让下方的"strict match"实验块也能读到它。
        static std::uint64_t sdk234_take_cur = 0;
        // 2026-12-23（P1 同帧次序记录）：每个新 Present 帧把帧内次序从 0 重新计起。
        // 与 sdk234_take_cur/sdk234_insts 同一线程约定（非原子）；放函数层静态是为了
        // 跨调用保存"上一帧匹配次序"的比较基准。
        static std::uint64_t sdk234_order_seq = 0;
        static std::uint64_t sdk234_order_present = 0;
        // 诊断：交棒总次数（**单调计数**，与日志行是否被丢弃无关）。
        static std::atomic_uint64_t sdk234_flip_total { 0 };
        static std::atomic_uint64_t sdk234_dispatch_count { 0 };
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
        // 【仅诊断 · B123】"没被匹配到任何实例"（untagged）的累积 draw 总数。
        // 为什么放在函数层：对账行（`ffx12_accum_dest`）要在**认领完成处**就报出第 ④ 类，
        // 而原来的计数点在其后（`match_inst == 0` 分支内的局部 static）⇒ 这里提升为作用域内
        // 单一定义，两个位置共用同一个来源（避免两套口径）。
        // ⚠️ 它只服务那一行日志（`untagged_total=`）⇒ 发布构建排除。
        static std::atomic_uint64_t sdk234_untagged_total { 0 };
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（ffx12_accum_dest 的 untagged_total= —— 只喂日志）
        static std::atomic_uint64_t sdk234_inst_log_tick { 0 };

        // ---- 修复①(c)：释放一个实例的"接管残留状态"（交棒时对老接管者调用）----
        // 为什么必须在**交棒瞬间**清、而**不能**在每个 passthrough draw 上清：
        //   out_a/out_b 是 draw→实例 的**确定性归属依据**（match_path=1/3）；每次
        //   passthrough 都清，等于把放行实例的归属记忆永久抹掉 ⇒ 它只能靠 token
        //   bootstrap 认领（match_path=2，无归属校验）= 缺陷②的温床。交棒是**事件**，
        //   只发生一次，清一次即可；此后它的 out_a/out_b 由它自己重新写回。
        // 语义是"不留接管残留"，不是"把字段一律置 0"：
        //   · out_a/out_b/last_sdk_output/last_repair_gen + 帧时间基准 → 清（残留）；
        //   · reset_next → **置 1**（它下次接管必须以 reset 重建历史；置 0 恰恰会让
        //     它沿用"接管期遗留的历史"，那才是要清掉的残留）；
        //   · last_dispatch_tick → 清 0（使 sdk234_output_duplicate 的 50ms 修复拷贝
        //     与"接管空窗"判据都不可能命中旧时间戳）；
        //   · last_gen 保留（同代次门控必须继续有效，否则同一代次会被派发两次）。
        auto p1_release_instance_state = [](Sdk234InstState &state, std::uint64_t now) -> std::uint64_t
        {
            const std::uint64_t dispatch_age =
                state.last_dispatch_tick != 0 ? now - state.last_dispatch_tick : 0;
            state.out_a = state.out_b = 0;
            state.out_a_tick = state.out_b_tick = 0;
            if (state.last_sdk_output != nullptr)
            {
                state.last_sdk_output->Release();
                state.last_sdk_output = nullptr;
            }
            state.last_sdk_output_gen = 0;
            state.last_repair_gen = 0;
            state.reset_next = true;
            state.last_dispatch_tick = 0;
            state.last_frame_tick = 0;
            state.last_dispatch_us = 0;
            state.last_frame_index = 0;
            state.last_dispatched_frame = 0;
            state.last_dispatched_frame_gen = 0;
            state.dbg_color = 0;
            state.dbg_depth = 0;
            return dispatch_age;
        };

        // 1) 当前 draw 的输出指针（draw→实例 输出关联；与 cover-skip 同源同值）
        ID3D11RenderTargetView *bind_rtvs[4] {};
        ID3D11DepthStencilView *bind_dsv = nullptr;
        context->OMGetRenderTargets(4, bind_rtvs, &bind_dsv);
        ID3D11Resource *draw_out_res = nullptr;
        const UINT draw_output_slot = draw_info->output_rtv_slot;
        if (draw_output_slot < std::size(bind_rtvs) && bind_rtvs[draw_output_slot] != nullptr)
            bind_rtvs[draw_output_slot]->GetResource(&draw_out_res);
        for (int i = 0; i < 4; ++i)
            if (bind_rtvs[i] != nullptr)
                bind_rtvs[i]->Release();
        if (bind_dsv != nullptr)
            bind_dsv->Release();
        const std::uint64_t draw_out_ptr = reinterpret_cast<std::uint64_t>(draw_out_res);
        if (draw_out_res != nullptr)
            draw_out_res->Release();

        // 1b) 当前 draw 的**采样来源**（color SRV 上的资源指针）—— 【本批 2026-09-29 新增】
        // 为什么必须有它（**左右 1:1 分屏实机定案**，B123 的 `ffx12_accum_dest` 直接给出）：
        //   两路 render 尺寸相同时，(instance,render_w,render_h) 与"token 代次最新"都分不出
        //   这个 draw 属于哪一路 ⇒ 实测接管者 seen=17561 / disp=2393（13.6%）/ pass_refuse=15119
        //   （86%）⇒ 那半屏在 FSR4 与游戏原生之间来回切 = 用户看到的**可见抖动**。
        //   而"采样来源"是每一路视图自己的 G-buffer（实机 56 秒内同一路 111 行读数完全一致）
        //   ⇒ 它是**与输出归属并列**的一等归属证据，同时用于两处：
        //     ① draw→实例 归属（下面第 2 步：优先认给"来源命中"的实例）；
        //     ② "多义拒绝"的豁免（本 draw 采的就是我们自己的 ⇒ 不是猜测，是真帧）。
        // 成本：每个**被识别出的**累积 draw 一次 `PSGetShaderResources(1)` + 1 次 GetResource
        //   （实机量级 ~620 次/秒；同一路径里的 OMGetRenderTargets(4) + 识别本身都比它重）。
        //   ⚠️ 与派发时记录 `acc_in_color` 的口径**同一来源**（都用 color_srv_slot）⇒ 可比。
        std::uint64_t claim_color_ptr = 0;
        {
            ID3D11ShaderResourceView *claim_srv = nullptr;
            context->PSGetShaderResources(draw_info->color_srv_slot, 1, &claim_srv);
            if (claim_srv != nullptr)
            {
                ID3D11Resource *claim_res = nullptr;
                if ((claim_srv->GetResource(&claim_res), claim_res != nullptr))
                {
                    claim_color_ptr = reinterpret_cast<std::uint64_t>(claim_res);
                    claim_res->Release();
                }
                claim_srv->Release();
            }
        }

        // 2) draw→实例 匹配
        il2cpp_callsite::CapturedParams call_params {};
        std::uint64_t call_gen = 0;
        std::uint64_t match_inst = 0;
        // A draw may legitimately use the alternate FSR output buffer without
        // entering Render again.  Keep this association separate from a fresh
        // token: it is only eligible for a bounded canonical-output repair,
        // never for another temporal dispatch.
        std::uint64_t output_associated_inst = 0;
        bool output_association_ambiguous = false;
        // 诊断：本 draw 是**怎么**被认领的（0=无 1=输出关联 2=bootstrap 仅 token 3=输出关联兜底）。
        // 用途：两路视图 render 尺寸相同时，(instance,render_w,render_h) 过滤器**无法区分**
        // 视图归属 —— 若接管者的 draw 实际只靠 token bootstrap 认领（2），那一帧就可能
        // 把"另一路视图"的帧喂进接管者的 FSR 历史（跟随剪影的短暂覆盖层）。日志可定案。
        std::uint32_t match_path = 0;
        std::uint32_t match_token_candidates = 0; // bootstrap 时"仍有未消费 token 且**当前活跃**"的实例数
        std::uint32_t match_token_ghosts = 0;     // 诊断：有未消费 token 但**已经不再画**的实例数
        // ---- P1 活性判据（**非粘性**）：某个实例**当前**是否真在画目标累积 draw ----
        // 纯函数 `fsr2_family_takeover::p1_candidate_is_live`（输入 `P1LivenessInput`，可离线单测）定义口径；
        // 下面建一张查询表，供本次匹配（token 候选计数）与后续所有"多实例/多义"判据（拒绝认领、
        // 放行无归属 draw）**共用同一个**活性语义 —— 避免出现"裁决说只有一个活跃实例、认领判据
        // 却认为有两个"的自相矛盾。
        //
        // 活性 = 按 Present 帧计数/同帧次序判断该实例仍在画（无计数时回落最近 k_p1_live_ms 内被匹配到）。
        // 2026-12-23（P1 活性改用 Present 帧级）：判据带 Present 帧计数与同帧次序；
        // 无 Present 计数或计数回退时仍回落上述 k_p1_live_ms 墙钟窗口。
        // 反例（幽灵实例）：曾经画过、但早已沉默，却仍被游戏调用 Render（FSR2 上下文尚未销毁）
        // ⇒ 每帧都有一枚新鲜的 250ms token、却**不再产画面**。它**不得**参与任何"多义/多实例"
        // 裁决，否则单视图场景里接管者会被永久拒绝（实机回归 2026-09-28：
        // `ffx12_ambiguous_bootstrap` 每帧命中一次、涨到 5376，而另一路的 :g 代次已冻住 54 秒
        // ⇒ 桥超分隔帧推进 ⇒ 静止边缘抖动/锯齿）。
        constexpr std::uint64_t k_p1_live_ms = 200;
        // 2026-12-23（P1 多实例活性改用 Present 帧级）：stale_cap_ms 仅在候选落后 1 个
        // 完成帧时作墙钟兜底；落后 0 帧直接保活，落后 >1 帧直接失活。
        constexpr std::uint64_t k_p1_stale_cap_ms = 2000;
        // 每个候选 draw 只读一次 Present 帧计数：活性表、选举、幽灵诊断与转储必须
        // 基于同一个快照，否则同一 draw 内会出现互相矛盾的活跃结论。
        const std::uint64_t p1_present_snap =
            g_p1_present_epoch.load(std::memory_order_relaxed);
        std::uint64_t p1_liveness_inst[8] {};
        std::uint32_t p1_liveness_n = 0;
        {
            std::uint64_t all_insts[8] {};
            std::size_t all_n = 0;
            il2cpp_callsite::known_instances(all_insts, 8, all_n);
            const std::uint64_t live_now = GetTickCount64();
            for (std::size_t k = 0; k < all_n && p1_liveness_n < 8; ++k)
            {
                if (all_insts[k] == 0)
                    continue;
                const Sdk234InstState *cand = nullptr;
                for (std::size_t j = 0; j < sdk234_inst_count; ++j)
                {
                    if (sdk234_insts[j].instance == all_insts[k])
                    {
                        cand = &sdk234_insts[j];
                        break;
                    }
                }
                // 匹配前尚无本次认领实例的 self 上下文 ⇒ 不启用同帧次序交棒；
                // 候选是否活跃只看它自己的帧计数/次序与当前 Present 快照。
                fsr2_family_takeover::P1LivenessInput liveness {};
                liveness.now_ms = live_now;
                liveness.live_ms = k_p1_live_ms;
                liveness.stale_cap_ms = k_p1_stale_cap_ms;
                liveness.cur_present = p1_present_snap;
                liveness.cand_last_seen_ms = cand != nullptr ? cand->p1_last_seen_tick : 0;
                liveness.cand_last_present = cand != nullptr ? cand->p1_last_seen_present : 0;
                liveness.cand_last_order = cand != nullptr ? cand->p1_last_frame_order : 0;
                liveness.has_self_order = false;
                liveness.cand_is_current_taker = false;
                if (fsr2_family_takeover::p1_candidate_is_live(liveness))
                {
                    p1_liveness_inst[p1_liveness_n] = all_insts[k];
                    ++p1_liveness_n;
                }
            }
        }
        // 查询：inst 是否**当前活跃**（= 它确实还在画这一路的累积 draw）。
        const auto p1_instance_is_live = [&](std::uint64_t inst) -> bool
        {
            for (std::uint32_t k = 0; k < p1_liveness_n; ++k)
            {
                if (p1_liveness_inst[k] == inst)
                    return true;
            }
            return false;
        };
        // "除 inst 之外，**当前**是否还有另一个活跃实例" —— P1 多实例/多义判据的唯一入口。
        const auto p1_other_instance_live = [&](std::uint64_t inst) -> bool
        {
            for (std::uint32_t k = 0; k < p1_liveness_n; ++k)
            {
                if (p1_liveness_inst[k] != inst)
                    return true;
            }
            return false;
        };
        // 【本批 2026-09-29】按实例取状态槽（只读）：draw→实例 归属要看"它记过的采样来源/
        // 输出"，而这一步发生在 `st`（本次认领的槽）解析之前 ⇒ 需要一个只读查表入口。
        const auto p1_state_for = [&](std::uint64_t inst) -> const Sdk234InstState *
        {
            if (inst == 0)
                return nullptr;
            for (std::size_t j = 0; j < sdk234_inst_count; ++j)
            {
                if (sdk234_insts[j].instance == inst)
                    return &sdk234_insts[j];
            }
            return nullptr;
        };
        // 诊断：是否存在"画过但早已沉默"的幽灵实例（不参与任何裁决，只用于验收探针）。
        // 这里顺手把纯函数跑一遍（生产路径也覆盖它，避免实现漂移只在单测里被发现）。
        // 2026-12-20：该计算唯一消费者是 ffx12_single_instance_diag 门控日志，仅开启该诊断键时执行，
        // 消除 Release 下每帧额外的 known_instances 加锁与 GetTickCount64。
        bool p1_ghost_instance_present = false;
        if (g_config.ffx12_single_instance_diag)
        {
            std::uint64_t all_insts[8] {};
            std::size_t all_n = 0;
            il2cpp_callsite::known_instances(all_insts, 8, all_n);
            for (std::size_t k = 0; k < all_n; ++k)
            {
                if (all_insts[k] == 0 || p1_instance_is_live(all_insts[k]))
                    continue;
                // 它自己不在活性表里 ⇒ 复用同一张活性表确认"确实没有别的活跃实例"
                // （2026-12-23：改走 p1_other_instance_live，口径与选举/认领共源）。
                const bool others_live = p1_other_instance_live(all_insts[k]);
                if (others_live)
                    continue;
                bool ever_matched = false;
                for (std::size_t j = 0; j < sdk234_inst_count; ++j)
                {
                    if (sdk234_insts[j].instance == all_insts[k] &&
                        sdk234_insts[j].p1_last_seen_tick != 0)
                    {
                        ever_matched = true;
                        break;
                    }
                }
                if (ever_matched)
                    p1_ghost_instance_present = true;
            }
        }
        {
            std::uint64_t insts[8] {};
            std::size_t inst_n = 0;
            il2cpp_callsite::known_instances(insts, 8, inst_n);
            // A) 输出关联只作为候选提示。候选必须仍有未消费的 Render
            // token；旧实例虽然可能复用同一 output 指针，但没有 pending
            // token 时绝不能再次认领当前 draw。
            {
                std::uint64_t best_gen = 0;
                for (std::size_t i = 0; i < inst_n; ++i)
                {
                    bool out_match = false;
                    for (std::size_t j = 0; j < sdk234_inst_count; ++j)
                    {
                        if (sdk234_insts[j].instance == insts[i] &&
                            ((sdk234_insts[j].out_a != 0 && sdk234_insts[j].out_a == draw_out_ptr) ||
                             (sdk234_insts[j].out_b != 0 && sdk234_insts[j].out_b == draw_out_ptr)))
                        {
                            out_match = true;
                            break;
                        }
                    }
                    if (!out_match)
                        continue;
                    if (output_associated_inst == 0)
                    {
                        output_associated_inst = insts[i];
                    }
                    else if (output_associated_inst != insts[i])
                    {
                        output_association_ambiguous = true;
                    }
                    il2cpp_callsite::RenderToken token {};
                    if (!il2cpp_callsite::latest_pending_render_token_for(
                            insts[i], draw_info->render_width, draw_info->render_height, token,
                            draw_info->output_width, draw_info->output_height))
                        continue;
                    if (token.generation > best_gen)
                    {
                        best_gen = token.generation;
                        match_inst = insts[i];
                        call_gen = token.generation;
                        call_params = token.params;
                        match_path = 1; // 输出关联 + token 双重确认（最可靠）
                    }
                }
            }
            if (output_association_ambiguous)
                output_associated_inst = 0;
            // B) bootstrap：仅从尚未消费的 token 选取最新 Render。不能再
            // 用每实例的 latest snapshot 猜测，否则切界面后旧实例会永久
            // 把已消费 generation 认领为当前 draw。
            if (match_inst == 0)
            {
                std::uint64_t best_gen = 0;
                // 【本批 2026-09-29 · 分屏】两条**不依赖 token 代次**的备选（都只在读到
                // 采样来源 `claim_color_ptr` 时才可能成立）：
                //   `best_gen_src`  —— 本 draw 采样的 color **就是**该实例上次派发用的那张
                //                     ⇒ 正面证据："这个 draw 是它的"（首选，与代次顺序无关）；
                //   `best_gen_keep` —— 该实例**没有**采样来源记忆（例如从未派发过的另一路），
                //                     或它的记忆可能已过期 ⇒ 不排除（次选，按代次最新）。
                //   被**排除**的形态 = "记忆是新的、且确与本 draw 的来源不同" ⇒ 这个 draw
                //   不是它的（实机：另一路的累积 draw 因"token 代次最新"被误认给接管者，
                //   既让接管者的 `seen` 混进别人的 draw，也白占一次拒绝计数）。
                std::uint64_t best_gen_src = 0, best_gen_keep = 0;
                std::uint64_t pick_src_inst = 0, pick_keep_inst = 0;
                il2cpp_callsite::RenderToken pick_src_token {}, pick_keep_token {};
                std::uint64_t cand_now = 0;
                bool cand_now_valid = false;
                for (std::size_t i = 0; i < inst_n; ++i)
                {
                    il2cpp_callsite::RenderToken token {};
                    if (!il2cpp_callsite::latest_pending_render_token_for(
                            insts[i], draw_info->render_width, draw_info->render_height, token,
                            draw_info->output_width, draw_info->output_height))
                        continue;
                    // 诊断/拒绝判据共用的"竞争性候选"计数：**必须**排除"有未消费 token、但早已
                    // 不再画这个累积 draw"的实例（下称幽灵实例）。
                    // ⚠️ 实机回归（2026-09-28，用户报告"普通场景超分大幅降低 + 静止抖动/锯齿"）：
                    //   旧实现在这里只按"token 是否存在且未过期"计数 ⇒ 幽灵实例只要还在被游戏
                    //   调用 Render（它的 FSR2 上下文仍未销毁，即使这一路早已不产画面），就会有
                    //   一枚 250ms 内的新 token ⇒ 计数**长期恒为 2** ⇒ 下游"多义认领拒绝"永久
                    //   命中 ⇒ 接管者**每一个**累积 draw 都被放行给游戏原生（实测每帧命中一次：
                    //   `ffx12_ambiguous_bootstrap count` 从 1 涨到 5376，而
                    //   `ffx12_election cand=[...(pass,g=3610...)]` 里那个"pass"实例的 :g 已冻住
                    //   54 秒）⇒ 桥的超分时域累积变成隔帧推进 ⇒ 静止画面边缘也抖动/锯齿。
                    //   判据与 `g_sdk234_multi_instance` 的活性判据保持**同一个**语义：实例必须
                    //   最近 k_p1_live_ms 内真的被本函数匹配到（= 它确实还在画）。幽灵实例永远
                    //   不再"活跃"，因此永远不会再有能力否掉接管者的认领 ✓
                    //   ⇒ 单实例场景（本进程从未出现过第二个实例）行为与修复②之前**逐字相同** ✓
                    if (p1_instance_is_live(insts[i]))
                        ++match_token_candidates;
                    else
                        ++match_token_ghosts;  // 诊断：只计数，不参与裁决
                    if (token.generation > best_gen)
                    {
                        best_gen = token.generation;
                        match_inst = insts[i];
                        call_gen = token.generation;
                        call_params = token.params;
                        match_path = 2; // 仅靠 token bootstrap：**没有输出归属校验**
                    }
                    if (claim_color_ptr != 0)
                    {
                        const Sdk234InstState *cand = p1_state_for(insts[i]);
                        const std::uint64_t cand_color = cand != nullptr ? cand->acc_in_color : 0;
                        const bool cand_color_known = cand_color != 0;
                        const bool cand_color_matches = cand_color_known && cand_color == claim_color_ptr;
                        bool cand_memory_fresh = false;
                        if (cand_color_known && cand != nullptr)
                        {
                            if (!cand_now_valid)
                            {
                                cand_now = GetTickCount64();
                                cand_now_valid = true;
                            }
                            cand_memory_fresh = cand->last_dispatch_tick != 0 &&
                                cand_now >= cand->last_dispatch_tick &&
                                cand_now - cand->last_dispatch_tick <= k_p1_bootstrap_health_ms;
                        }
                        if (cand_color_matches)
                        {
                            // 正面：来源命中（首选）
                            if (token.generation > best_gen_src)
                            {
                                best_gen_src = token.generation;
                                pick_src_inst = insts[i];
                                pick_src_token = token;
                            }
                        }
                        else if (!fsr2_family_takeover::p1_exclude_candidate_by_source(
                                     cand_color_known, cand_color_matches, cand_memory_fresh))
                        {
                            // 没有来源记忆 / 记忆可能过期 ⇒ 不排除（次选）
                            if (token.generation > best_gen_keep)
                            {
                                best_gen_keep = token.generation;
                                pick_keep_inst = insts[i];
                                pick_keep_token = token;
                            }
                        }
                        // else：记忆是新的、且确实不是本 draw 的来源 ⇒ **排除**这个候选
                    }
                }
                // 覆盖旧规则的**唯一**条件（旧规则仍保留为兜底：既有单测/既有场景不变）：
                //   · 有来源命中 ⇒ 认给命中者（与代次顺序无关 ⇒ 两路交错渲染下也稳定）；
                //   · 否则若有"未被排除"的候选 ⇒ 认给其中代次最新者；
                //   · 一个都没有 ⇒ 退回旧规则（**绝不出现"无人认领"** ⇒ 不可能因此饿死接管者）。
                if (best_gen_src != 0)
                {
                    match_inst = pick_src_inst;
                    call_gen = pick_src_token.generation;
                    call_params = pick_src_token.params;
                    match_path = 2;
                }
                else if (best_gen_keep != 0)
                {
                    match_inst = pick_keep_inst;
                    call_gen = pick_keep_token.generation;
                    call_params = pick_keep_token.params;
                    match_path = 2;
                }
            }
            // No pending token means this is not a new temporal input.  It
            // can nevertheless be the paired write to an alternate output
            // buffer immediately after the current SDK dispatch.
            if (match_inst == 0 && output_associated_inst != 0)
            {
                match_inst = output_associated_inst;
                match_path = 3; // 输出关联兜底（无 token，只允许 repair，不推进历史）
            }
        }

        // 3) 每实例状态槽
        Sdk234InstState *st = nullptr;
        if (match_inst != 0)
        {
            std::size_t slot = sdk234_inst_count;
            for (std::size_t j = 0; j < sdk234_inst_count; ++j)
            {
                if (sdk234_insts[j].instance == match_inst)
                {
                    slot = j;
                    break;
                }
            }
            if (slot == sdk234_inst_count)
            {
                if (sdk234_inst_count < 8)
                {
                    slot = sdk234_inst_count++;
                }
                else
                {
                    std::size_t oldest = 0;
                    for (std::size_t j = 1; j < 8; ++j)
                        if (sdk234_insts[j].last_dispatch_tick < sdk234_insts[oldest].last_dispatch_tick)
                            oldest = j;
                    slot = oldest;
                }
                sdk234_insts[slot] = Sdk234InstState {};
                sdk234_insts[slot].instance = match_inst;
                // P1 裁决键：首次出现次序（次键）。面积在下方补写。
                sdk234_insts[slot].first_seen_seq = ++sdk234_inst_seq;
                LOG_INFO(blog::cat::upscale, "ffx12_instance_new inst=" + hex64(match_inst & 0xFFFFFFFFull) +
                    " frame=" + std::to_string(call_params.frame_index) +
                    " render=" + std::to_string(call_params.render_w) + "x" +
                    std::to_string(call_params.render_h));
            }
            st = &sdk234_insts[slot];
        }

        // P1：补写裁决主键（render 面积）。只在"还没记到有效面积"时补一次——
        // 配对 draw / 输出关联路径下 call_params 可能全 0；而一旦记下就不再改，
        // 避免分辨率抖动引起接管权切换。
        if (st != nullptr && st->render_area == 0)
        {
            const std::uint64_t p1_area =
                static_cast<std::uint64_t>(call_params.render_w) *
                static_cast<std::uint64_t>(call_params.render_h);
            if (p1_area != 0)
                st->render_area = p1_area;
        }

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
        // ---- 【仅诊断 · B123/B125】逐实例"累积 draw 去向"对账 + 各路输入资源键（限频、只读）----
        // 位置：认领完成之后、本函数**任何** return 之前 ⇒ 本实例的每一个被认领的累积 draw 都
        //   计入 `acc_seen`，无论它最终①进 dispatch、②放行原生、③被 fail-closed 吞掉。
        //   这修掉的正是"被选中实例只派发 2 次、其余 draw 去向无处可查"的那个盲区
        //   （`ffx12_single_instance_passthrough` 只统计**未选中**那一路）。
        // 只写日志、不改任何决策；`Ffx12SingleInstanceDiag=1` 才写（默认关，≤1 行/实例/2 秒）。
        if (st != nullptr)
        {
            ++st->acc_seen;
            if (g_config.ffx12_single_instance_diag)
            {
                constexpr std::uint64_t k_acc_log_interval_ms = 2000;
                const std::uint64_t dest_now = GetTickCount64();
                if (st->acc_log_tick == 0 || dest_now - st->acc_log_tick >= k_acc_log_interval_ms)
                {
                    st->acc_log_tick = dest_now;
                    const std::uint64_t acc_sum = st->acc_dispatch + st->acc_dispatch_repair +
                        st->acc_dispatch_reuse + st->acc_pass_not_taker + st->acc_pass_refuse +
                        st->acc_pass_native_window + st->acc_pass_strict + st->acc_fail_closed +
                        st->acc_dispatch_failed;
                    // ⚠️ `acc_texture_missing` **刻意不进这个和**：它是 fail_closed 的**子原因标签**
                    // （同一个 draw 既算 fail_closed 又打标签）⇒ 计入会让 `dest_gap` 恒无意义。
                    // "两路同键"直接指认：找出另一个实例，它的**上次派发**用的是同一组
                    // (color,depth)（或同一个输出）⇒ 连同它自己的归属路径/槽位一起打出，
                    // 这样"同键是哪个决策点造成的"不必再从别处推。
                    std::uint64_t same_in_other = 0, same_out_other = 0;
                    std::uint32_t same_in_other_mp = 0, same_in_other_slots = 0;
                    // 【本批 2026-09-29 · B125】"两路共用几何输入"的**指认**（只读、只进日志）：
                    //   `sh_other` = 那个**在线**的另一路实例；`sh_geom` = 共用了什么。
                    // 判据本体在纯函数 `classify_shared_geometry` 里（含两条排除：陈旧记录不算、
                    // color 相同的"同一路"不算）⇒ 该字段可以直接当"游戏是否把 depth/motion
                    // 绑给了两路"的机器可读证据，不必再从 `in=` 手工比对推断。
                    std::uint64_t sh_other = 0;
                    fsr2_family_takeover::SharedGeometryKind sh_kind =
                        fsr2_family_takeover::SharedGeometryKind::None;
                    std::uint32_t same_out_other_live = 0;
                    for (std::size_t j = 0; j < sdk234_inst_count; ++j)
                    {
                        const Sdk234InstState &o = sdk234_insts[j];
                        if (o.instance == 0 || o.instance == match_inst || o.acc_in_tick == 0)
                            continue;
                        if (same_in_other == 0 && st->acc_in_color != 0 &&
                            o.acc_in_color == st->acc_in_color && o.acc_in_depth == st->acc_in_depth)
                        {
                            same_in_other = o.instance;
                            same_in_other_mp = o.acc_in_match_path;
                            same_in_other_slots = o.acc_in_slots;
                        }
                        if (same_out_other == 0 && st->acc_in_out != 0 &&
                            o.acc_in_out == st->acc_in_out)
                        {
                            same_out_other = o.instance;
                            // 那条记录是不是来自**仍在画**的实例（0 = 陈旧记录/已销毁）
                            same_out_other_live = p1_instance_is_live(o.instance) ? 1u : 0u;
                        }
                        if (sh_other == 0)
                        {
                            fsr2_family_takeover::SharedGeometryFacts sh_facts {};
                            sh_facts.self_color = st->acc_in_color;
                            sh_facts.self_depth = st->acc_in_depth;
                            sh_facts.self_motion = st->acc_in_motion;
                            sh_facts.other_color = o.acc_in_color;
                            sh_facts.other_depth = o.acc_in_depth;
                            sh_facts.other_motion = o.acc_in_motion;
                            sh_facts.other_currently_live = p1_instance_is_live(o.instance);
                            const fsr2_family_takeover::SharedGeometryKind k =
                                fsr2_family_takeover::classify_shared_geometry(sh_facts);
                            if (k != fsr2_family_takeover::SharedGeometryKind::None)
                            {
                                sh_other = o.instance;
                                sh_kind = k;
                            }
                        }
                    }
                    LOG_INFO(blog::cat::upscale, "ffx12_accum_dest inst=" +
                        hex64(match_inst & 0xFFFFFFFFull) +
                        " role=" + std::string(match_inst == sdk234_take_cur ? "take" : "pass") +
                        " seen=" + std::to_string(st->acc_seen) +
                        // ① 进 dispatch（含不推进历史的两种拷贝）
                        " disp=" + std::to_string(st->acc_dispatch) +
                        " repair=" + std::to_string(st->acc_dispatch_repair) +
                        " reuse=" + std::to_string(st->acc_dispatch_reuse) +
                        // ② 走了 passthrough（按放行原因分桶）
                        " pass_not_taker=" + std::to_string(st->acc_pass_not_taker) +
                        " pass_refuse=" + std::to_string(st->acc_pass_refuse) +
                        " pass_native=" + std::to_string(st->acc_pass_native_window) +
                        " pass_strict=" + std::to_string(st->acc_pass_strict) +
                        // ③ fail-closed 吞掉（**此前完全不可见**的那一类）
                        " fail_closed=" + std::to_string(st->acc_fail_closed) +
                        // ⑤ 其它
                        " disp_failed=" + std::to_string(st->acc_dispatch_failed) +
                        " tex_missing=" + std::to_string(st->acc_texture_missing) +
                        // 对账：各桶之和 == seen ⇒ 没有"去向不明"的 draw（缺口即桶不全）
                        " dest_gap=" + std::to_string(
                            st->acc_seen >= acc_sum ? st->acc_seen - acc_sum : 0) +
                        " untagged_total=" + std::to_string(
                            sdk234_untagged_total.load(std::memory_order_relaxed)) +
                        // 本路**自己的**输入/输出资源键（是否真的与另一路不同，一眼可判）
                        " in=" + hex64(st->acc_in_color) + "/" + hex64(st->acc_in_depth) + "/" +
                        hex64(st->acc_in_motion) + "/" + hex64(st->acc_in_out) +
                        " in_age_ms=" + std::to_string(
                            st->acc_in_tick != 0 && dest_now >= st->acc_in_tick
                                ? dest_now - st->acc_in_tick : 0) +
                        " in_frame=" + std::to_string(st->acc_in_frame) +
                        " in_path=" + std::to_string(st->acc_in_match_path) +
                        " in_slots=" + std::to_string((st->acc_in_slots >> 24) & 0xFFu) + "/" +
                        std::to_string((st->acc_in_slots >> 16) & 0xFFu) + "/" +
                        std::to_string((st->acc_in_slots >> 8) & 0xFFu) + "/" +
                        std::to_string(st->acc_in_slots & 0xFFu) +
                        // 两路同键/同输出的**指认**（0 = 没有）
                        " same_in_other=" + hex64(same_in_other & 0xFFFFFFFFull) +
                        " same_in_other_path=" + std::to_string(same_in_other_mp) +
                        " same_in_other_slots=" + std::to_string((same_in_other_slots >> 24) & 0xFFu) + "/" +
                        std::to_string((same_in_other_slots >> 16) & 0xFFu) + "/" +
                        std::to_string((same_in_other_slots >> 8) & 0xFFu) + "/" +
                        std::to_string(same_in_other_slots & 0xFFu) +
                        " same_out_other=" + hex64(same_out_other & 0xFFFFFFFFull) +
                        // 【本批 2026-09-29 · B125】那条"同输出"记录是不是来自**仍在画**的实例
                        //   （0 = 陈旧记录 ⇒ 不是"两路写同一输出"）
                        " same_out_other_live=" + std::to_string(same_out_other_live) +
                        // 【本批 2026-09-29 · B125】"两路共用几何输入"的指认 + 分类
                        //   （none / depth_only / motion_only / depth_and_motion；见纯函数说明）
                        " sh_geom=" + std::string(
                            fsr2_family_takeover::shared_geometry_kind_name(sh_kind)) +
                        " sh_other=" + hex64(sh_other & 0xFFFFFFFFull) +
                        // 【本批 2026-09-29 · B125】本帧**实际喂进去**的抖动 + 连续冻结帧数
                        //   （判据：与上一帧逐位相同 ⇒ 冻结；抖动恒定 = 没有亚像素采样多样性）
                        " in_jit=" + std::to_string(st->acc_in_jit_x) + "," +
                        std::to_string(st->acc_in_jit_y) +
                        " jit_frozen=" + std::to_string(st->acc_in_jit_frozen));
                }
            }
        }
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（ffx12_accum_dest 对账行 + 去向计数 + 共享几何/抖动字段）

        // ---- P1：多实例裁决（只接管一个实例，其余放行游戏原生上采样） ----
        // 判据（全序 ⇒ 天然粘滞，不逐帧漂移）：① render 面积大者优先；② 面积相同取
        // **最早出现**的实例。候选只在"最近 k_p1_live_ms 内仍被匹配到"的实例间产生，
        // 已退场的实例不会长期占着接管权。理由见交付说明，Ffx12SingleInstancePick 可覆盖。
        if (single_instance_takeover_effective() && st != nullptr)
        {
            constexpr std::uint64_t k_p1_live_ms = 200;
            const std::uint64_t p1_now = GetTickCount64();
            st->p1_last_seen_tick = p1_now;
            // 2026-12-23（P1 同帧次序记录）：必须在选举循环构造候选输入之前轮转，
            // 这样本次循环看到的是"上一帧的 self 次序"与"本帧候选次序"。
            // 同一 Present 帧内的二次/配对匹配不覆写上一帧次序与首次匹配次序。
            if (p1_present_snap != 0 && st->p1_last_seen_present != p1_present_snap)
            {
                if (sdk234_order_present != p1_present_snap)
                {
                    sdk234_order_seq = 0;
                    sdk234_order_present = p1_present_snap;
                }
                st->p1_prev_seen_present = st->p1_last_seen_present;
                st->p1_prev_frame_order = st->p1_last_frame_order;
                st->p1_last_seen_present = p1_present_snap;
                st->p1_last_frame_order = ++sdk234_order_seq;
            }
            std::uint64_t take_inst = 0;
            std::uint64_t take_area = 0;
            std::uint64_t take_seq = 0;
            std::uint32_t p1_live = 0;
            for (std::size_t j = 0; j < sdk234_inst_count; ++j)
            {
                const Sdk234InstState &c = sdk234_insts[j];
                if (c.instance == 0 || c.p1_last_seen_tick == 0)
                    continue;
                // 2026-12-23（P1 活性改用 Present 帧级 + 同帧次序交棒）：
                // 原有 200 ms 墙钟判据会把已停渲实例继续算作活跃；改用统一快照，
                // 无 Present 计数/计数回退时仍回落同一墙钟窗口。
                fsr2_family_takeover::P1LivenessInput liveness {};
                liveness.now_ms = p1_now;
                liveness.live_ms = k_p1_live_ms;
                liveness.stale_cap_ms = k_p1_stale_cap_ms;
                liveness.cur_present = p1_present_snap;
                liveness.cand_last_seen_ms = c.p1_last_seen_tick;
                liveness.cand_last_present = c.p1_last_seen_present;
                liveness.cand_last_order = c.p1_last_frame_order;
                liveness.self_prev_present = st->p1_prev_seen_present;
                liveness.self_prev_order = st->p1_prev_frame_order;
                liveness.has_self_order = true;
                liveness.cand_is_current_taker =
                    c.p1_last_seen_present != 0 && c.instance == sdk234_take_cur;
                if (!fsr2_family_takeover::p1_candidate_is_live(liveness))
                    continue;
                ++p1_live;
                bool better = take_inst == 0;
                if (!better)
                {
                    if (g_config.ffx12_single_instance_pick == 1)
                        better = c.first_seen_seq < take_seq;
                    else if (g_config.ffx12_single_instance_pick == 2)
                        better = c.first_seen_seq > take_seq;
                    else
                        better = c.render_area > take_area ||
                            (c.render_area == take_area && c.first_seen_seq < take_seq);
                }
                if (better)
                {
                    take_inst = c.instance;
                    take_area = c.render_area;
                    take_seq = c.first_seen_seq;
                }
            }
            const std::uint64_t p1_natural_take = take_inst; // 诊断：粘滞覆盖前的"自然胜者"
            // ---- 粘滞覆盖（Ffx12SingleInstanceSticky=1，**默认关**）----
            // 只要**上一任接管者**仍在 hold_ms 内被匹配到，就不换人。用于 A/B 判定
            // "闪烁是否由交棒本身引起"：把换人频率压下来看闪烁是否随之消失。
            // 注意 hold_ms 必须 > 候选窗 3000ms 才有意义（否则自然裁决本来就更粘）；
            // 代价是"接管者短暂静默"期间没人被超分（放行原生），最长多 hold_ms-3000ms。
            if (g_config.ffx12_single_instance_sticky && sdk234_take_cur != 0 &&
                sdk234_take_cur != take_inst)
            {
                for (std::size_t j = 0; j < sdk234_inst_count; ++j)
                {
                    const Sdk234InstState &c = sdk234_insts[j];
                    if (c.instance != sdk234_take_cur || c.p1_last_seen_tick == 0)
                        continue;
                    if (p1_now - c.p1_last_seen_tick <= g_config.ffx12_single_instance_hold_ms)
                    {
                        take_inst = c.instance; // 保持原接管者
                        take_area = c.render_area;
                        take_seq = c.first_seen_seq;
                    }
                    break;
                }
            }
            // ⚠️ 判据 = "**当前**确有多个活跃实例"（p1_live > 1，活性窗口与上方裁决同一个），
            // **不是**"历史上出现过第二个实例"（`sdk234_inst_count > 1`）。后者是**粘性**的
            // （状态槽只增不减、场景/视图切换也不回收）⇒ 一次为真、终生为真。
            // 实机回归（2026-09-28，用户报告"普通场景超分大幅降低 + 静止抖动/锯齿"）：粘性判据
            // 让下面这个标记永久为 1，于是本进程**只剩一路活跃视图**时，那条 "认不出归属的累积
            // draw 一律放行" 的分支仍永久生效 ⇒ 桥超分被大面积让给游戏原生。
            // 为什么"当前活跃"不会让缺陷①复发（老实例掉出 3 秒窗 ⇒ 互锁松开 ⇒ 它永远回不来）：
            //   老实例"离开接管"时已被**逐实例**处置（p1_release_instance_state +
            //   notify_takeover_leave + native_until_tick 纯原生窗口），它的原生路径是**被显式
            //   交还**的，不再依赖这个全局标记来兜底 ⇒ 标记回落不会夺走它已经拿回的原生路径。
            g_sdk234_multi_instance.store(p1_live > 1 ? 1u : 0u, std::memory_order_relaxed);
            // ---- 诊断 D2：交棒事件 + 原因（独立于下方"变更即打"的去重逻辑）----
            // prev_age_ms > k_p1_live_ms ⇒ 交棒是"上一任静默掉出候选窗"导致的（活跃度）；
            // prev_present=0 ⇒ 它连状态槽都没了（槽位被复用/实例重建 = 键变化）；
            // 若 prev 仍然很新却交棒了 ⇒ 原因不是活跃度，而是裁决键本身变了（seq/area）。
            if (g_config.ffx12_single_instance_diag && take_inst != 0 && take_inst != sdk234_take_cur)
            {
                sdk234_flip_total.fetch_add(1, std::memory_order_relaxed);
                std::uint64_t prev_age = 0;
                std::uint32_t prev_present = 0;
                std::uint64_t prev_seq = 0;
                const Sdk234InstState *prev_state = nullptr;
                for (std::size_t j = 0; j < sdk234_inst_count; ++j)
                {
                    const Sdk234InstState &c = sdk234_insts[j];
                    if (sdk234_take_cur != 0 && c.instance == sdk234_take_cur)
                    {
                        prev_present = 1;
                        prev_seq = c.first_seen_seq;
                        prev_age = c.p1_last_seen_tick != 0 ? p1_now - c.p1_last_seen_tick : 0;
                        prev_state = &c;
                        break;
                    }
                }
                // 2026-12-23（交棒诊断）：prev_pdiff / prev_ord 给出上一任交棒时的
                // 帧差与帧内次序，self_pord 给出当前实例上一帧的匹配次序 ⇒ 可直接
                // 区分"0 帧次序交棒"与"1 帧迟滞交棒"。
                const std::uint64_t prev_ord =
                    prev_state != nullptr ? prev_state->p1_last_frame_order : 0;
                const std::uint64_t self_pord = st->p1_prev_frame_order;
                const std::uint64_t prev_pdiff =
                    (prev_state != nullptr && p1_present_snap >= prev_state->p1_last_seen_present)
                        ? p1_present_snap - prev_state->p1_last_seen_present
                        : 0;
                LOG_INFO(blog::cat::upscale, "ffx12_election_flip prev=" +
                    hex64(sdk234_take_cur & 0xFFFFFFFFull) + " now=" +
                    hex64(take_inst & 0xFFFFFFFFull) +
                    " prev_present=" + std::to_string(prev_present) +
                    " prev_age_ms=" + std::to_string(prev_age) +
                    " prev_seq=" + std::to_string(prev_seq) +
                    " now_seq=" + std::to_string(take_seq) +
                    " natural=" + hex64(p1_natural_take & 0xFFFFFFFFull) +
                    " sticky=" + std::to_string(g_config.ffx12_single_instance_sticky ? 1 : 0) +
                    " live=" + std::to_string(p1_live) +
                    " match_path=" + std::to_string(match_path) +
                    " prev_pdiff=" + std::to_string(prev_pdiff) +
                    " prev_ord=" + std::to_string(prev_ord) +
                    " self_pord=" + std::to_string(self_pord));
            }
            // ---- 修复①：交棒瞬间显式让"老接管者"离开接管 ----
            // 实机现象（定案）：`ffx12_takeover_leave` **恒 0 次**、一个机位冻住、另一个
            // 实时（两者叠成残影）。机制：
            //   老实例 A 被接管期间，它的原生累积 pass 由桥替代；交棒给 B 后本桥不再
            //   dispatch A，而**没有任何一步**恢复 A 的原生路径 —— ①family skip 的
            //   **全局单份**许可仍开着 ⇒ A 的 4 个预处理 pass 继续被跳过（原生 FSR2
            //   输入缺失）；②A 还留着上一轮接管的 out_a/out_b/last_sdk_output 残留。
            // 处置（三步，全部无条件执行，不受诊断开关影响）：
            //   ① 清残留（p1_release_instance_state）；
            //   ② 解除 family skip 许可（notify_takeover_leave）；
            //   ③ 给 A 一段纯原生窗口（native_until_tick），交棒后它这一路先由游戏原生
            //      FSR2 产出，保证"有人产出画面"且不引入 history reset 跳变。
            // 关于 leave=0：旧的 D6 探针是 **draw 驱动**的（要靠 A 的 draw 再次被匹配到
            // 才会打 leave），而 A 恰恰因为原生路径被破坏而不再被匹配 ⇒ 那条 leave 永远
            // 打不出来。这里改成**裁决驱动**（交棒事件本身），所以它必然非 0。
            const std::uint64_t p1_prev_take = sdk234_take_cur;
            if (take_inst != 0)
                sdk234_take_cur = take_inst;
            if (p1_prev_take != 0 && p1_prev_take != sdk234_take_cur)
            {
                Sdk234InstState *prev_state = nullptr;
                for (std::size_t j = 0; j < sdk234_inst_count; ++j)
                {
                    if (sdk234_insts[j].instance == p1_prev_take)
                    {
                        prev_state = &sdk234_insts[j];
                        break;
                    }
                }
                fsr2_family_takeover::notify_takeover_leave(); // 功能：无条件解除跳过许可
                std::uint64_t prev_dispatch_age = 0;
                std::uint64_t prev_out_a = 0;
                std::uint64_t prev_out_b = 0;
                if (prev_state != nullptr)
                {
                    prev_out_a = prev_state->out_a;
                    prev_out_b = prev_state->out_b;
                    prev_dispatch_age = p1_release_instance_state(*prev_state, p1_now);
                    prev_state->p1_was_taker = false; // 与 D6 的 draw 驱动事件去重
                    prev_state->native_until_tick = p1_now + k_p1_native_release_ms;
                    ++prev_state->takeover_leave_count;
                }
                if (g_config.ffx12_single_instance_diag)
                {
                    LOG_INFO(blog::cat::upscale, "ffx12_takeover_leave inst=" +
                        hex64(p1_prev_take & 0xFFFFFFFFull) +
                        " reason=handoff now=" + hex64(sdk234_take_cur & 0xFFFFFFFFull) +
                        " prev_present=" + std::to_string(prev_state != nullptr ? 1 : 0) +
                        " prev_dispatch_age_ms=" + std::to_string(prev_dispatch_age) +
                        " prev_out_a=" + hex64(prev_out_a) +
                        " prev_out_b=" + hex64(prev_out_b) +
                        " cleared=out_a,out_b,last_sdk_output,frame_timing reset_next=1" +
                        " family_skip_released=1" +
                        " native_window_ms=" + std::to_string(k_p1_native_release_ms) +
                        " leave_total=" + std::to_string(
                            fsr2_family_takeover::takeover_leave_count()) +
                        " flips=" + std::to_string(
                            sdk234_flip_total.load(std::memory_order_relaxed)) +
                        " live=" + std::to_string(p1_live));
                }
            }
            // ---- 诊断 D1：裁决输入全量倾倒（≤1Hz）----
            // 逐实例给出 age_ms / seq / area / 是否接管者 ⇒ 直接判定"活跃度抖动"是否成立。
            if (g_config.ffx12_single_instance_diag)
            {
                static std::uint64_t sdk234_election_log_tick = 0;
                if (p1_now - sdk234_election_log_tick >= 1000)
                {
                    sdk234_election_log_tick = p1_now;
                    // flips 是**独立单调计数**：即使个别日志行被异步队列丢掉
                    // （BridgeLogger 队列满时丢最旧一条且不报数），这条 1Hz 行里的
                    // 计数仍能给出交棒总次数 ⇒ 与"闪烁次数"的量级可直接对比。
                    std::string dump;
                    for (std::size_t j = 0; j < sdk234_inst_count; ++j)
                    {
                        const Sdk234InstState &c = sdk234_insts[j];
                        if (c.instance == 0 || c.p1_last_seen_tick == 0)
                            continue;
                        if (!dump.empty())
                            dump += " ";
                        // 追加该实例在 il2cpp 钩子侧的状态（:g=Render 代次 :f=游戏帧号 :r=它报的
                        // render 尺寸）。用途（验收关键）：区分"我们不再匹配它"与"游戏不再渲染它"——
                        //   · 它的 age 一直涨、但 :g 仍在推进 ⇒ 游戏还在渲染，是**我们**漏掉了它
                        //     （正是缺陷①要修的那一类：本行修复后必须自愈，age 回落、live=2）；
                        //   · :g 冻住不动 ⇒ 游戏自己停了这一路的 FSR2（桥侧无责，另有上游原因）；
                        //   · :r 与 draw 尺寸不一致 ⇒ token 的尺寸过滤器认不出它（匹配问题）。
                        il2cpp_callsite::CapturedParams dump_params {};
                        std::uint64_t dump_gen = 0;
                        il2cpp_callsite::last_params_for(c.instance, dump_params, dump_gen);
                        // 2026-12-23：pd=本候选当前 Present 帧差，ord=其帧内匹配次序
                        // （与交棒诊断的 prev_pdiff/prev_ord/self_pord 对齐）。
                        dump += hex64(c.instance & 0xFFFFFFFFull) +
                            "(age=" + std::to_string(p1_now - c.p1_last_seen_tick) +
                            ",seq=" + std::to_string(c.first_seen_seq) +
                            ",area=" + std::to_string(c.render_area) +
                            (c.instance == take_inst ? ",TAKE" : ",pass") +
                            ",g=" + std::to_string(dump_gen) +
                            ",f=" + std::to_string(dump_params.frame_index) +
                            ",r=" + std::to_string(dump_params.render_w) + "x" +
                            std::to_string(dump_params.render_h) +
                            ",pd=" + std::to_string(
                                p1_present_snap >= c.p1_last_seen_present
                                    ? p1_present_snap - c.p1_last_seen_present
                                    : 0) +
                            ",ord=" + std::to_string(c.p1_last_frame_order) + ")";
                    }
                    LOG_INFO(blog::cat::upscale, "ffx12_election take=" +
                        hex64(take_inst & 0xFFFFFFFFull) +
                        " live=" + std::to_string(p1_live) +
                        " flips=" +
                        std::to_string(sdk234_flip_total.load(std::memory_order_relaxed)) +
                        " win=" + std::to_string(k_p1_live_ms) +
                        " hold=" + std::to_string(g_config.ffx12_single_instance_hold_ms) +
                        " pick=" + std::to_string(g_config.ffx12_single_instance_pick) +
                        " cand=[" + dump + "]");
                }
            }
            // ---- 诊断 D6：接管权进入/退出（每实例一次事件）----
            if (g_config.ffx12_single_instance_diag)
            {
                const bool now_taker = (take_inst != 0 && take_inst == match_inst);
                if (now_taker != st->p1_was_taker)
                {
                    st->p1_was_taker = now_taker;
                    LOG_INFO(blog::cat::upscale, "ffx12_takeover_" +
                        std::string(now_taker ? "enter" : "leave") +
                        " inst=" + hex64(match_inst & 0xFFFFFFFFull) +
                        " last_dispatch_age_ms=" +
                        std::to_string(st->last_dispatch_tick != 0
                                           ? p1_now - st->last_dispatch_tick
                                           : 0) +
                        " out_a=" + hex64(st->out_a) + " out_b=" + hex64(st->out_b) +
                        " match_path=" + std::to_string(match_path));
                }
            }
            // 接管权变更（含首次裁决）或存活实例集合变化时打一行：接管了哪个、放行哪些。
            static std::uint64_t sdk234_take_inst = 0;
            static std::uint32_t sdk234_take_live = 0;
            if (take_inst != 0 && (take_inst != sdk234_take_inst || p1_live != sdk234_take_live))
            {
                sdk234_take_inst = take_inst;
                sdk234_take_live = p1_live;
                std::string p1_all;
                for (std::size_t j = 0; j < sdk234_inst_count; ++j)
                {
                    const Sdk234InstState &c = sdk234_insts[j];
                    if (c.instance == 0 || c.p1_last_seen_tick == 0)
                        continue;
                    // 2026-12-23（P1 活性改用 Present 帧级）：与上方选举使用同一上下文
                    // 与同一快照，保证 all= 与 live= 口径一致（cand_is_current_taker
                    // 对齐选举时的 sdk234_take_cur，即本块的 p1_prev_take）。
                    fsr2_family_takeover::P1LivenessInput liveness {};
                    liveness.now_ms = p1_now;
                    liveness.live_ms = k_p1_live_ms;
                    liveness.stale_cap_ms = k_p1_stale_cap_ms;
                    liveness.cur_present = p1_present_snap;
                    liveness.cand_last_seen_ms = c.p1_last_seen_tick;
                    liveness.cand_last_present = c.p1_last_seen_present;
                    liveness.cand_last_order = c.p1_last_frame_order;
                    liveness.self_prev_present = st->p1_prev_seen_present;
                    liveness.self_prev_order = st->p1_prev_frame_order;
                    liveness.has_self_order = true;
                    liveness.cand_is_current_taker =
                        c.p1_last_seen_present != 0 && c.instance == p1_prev_take;
                    if (!fsr2_family_takeover::p1_candidate_is_live(liveness))
                        continue;
                    if (!p1_all.empty())
                        p1_all += ",";
                    p1_all += hex64(c.instance & 0xFFFFFFFFull) +
                        (c.instance == take_inst ? "(take)" : "(pass)");
                }
                LOG_INFO(blog::cat::upscale, "ffx12_single_instance_take take=" +
                    hex64(take_inst & 0xFFFFFFFFull) +
                    " area=" + std::to_string(take_area) +
                    " live=" + std::to_string(p1_live) +
                    " pick=" + std::to_string(g_config.ffx12_single_instance_pick) +
                    " all=" + p1_all +
                    " passthrough_total=" +
                    std::to_string(g_sdk234_passthrough_count.load(std::memory_order_relaxed)));
            }
            // 非接管实例：**必须返回 false**（放行游戏原生上采样）；返回 true 会吞掉这一路
            // 的累积 draw ⇒ 画面冻住。同时消费它这一代的 token：本函数不再为它推进历史，
            // 未消费 token 在 250ms 内一直有效，留着会污染后续的 draw→实例匹配。
            if (take_inst != 0 && take_inst != match_inst)
            {
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
                // 2026-12-24（重叠期 UIAlpha 捕获）：把非接管实例本帧输出记为同一 Present 帧内的可接受备选，
                // 避免切场景重叠期丢弃 UIAlpha 导致 Streamline 反复切 Preset；无 D3D 调用、不增配置键。
                ngx_dlssg::note_passthrough_output(
                    reinterpret_cast<const void *>(static_cast<std::uintptr_t>(draw_out_ptr)));
#endif
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                ++st->acc_pass_not_taker; // 【仅诊断】② 未被选中 ⇒ 放行原生（按实例记账）
#endif
                const bool p1_consumed =
                    call_gen != 0 && il2cpp_callsite::consume_render_token_for(match_inst, call_gen);
                const std::uint64_t pc =
                    g_sdk234_passthrough_count.fetch_add(1, std::memory_order_relaxed) + 1;
                if (pc <= 8 || pc % 512 == 0)
                {
                    LOG_INFO(blog::cat::upscale, "ffx12_single_instance_passthrough count=" +
                        std::to_string(pc) +
                        " inst=" + hex64(match_inst & 0xFFFFFFFFull) +
                        " take=" + hex64(take_inst & 0xFFFFFFFFull) +
                        " live=" + std::to_string(p1_live) +
                        " token_consumed=" + std::to_string(p1_consumed ? 1 : 0) +
                        // 验收证据：leaves>0 ⇒ 本实例曾"离开接管"，现在它的累积 draw 正被
                        // 放行给游戏原生（native_ms 是交棒后纯原生窗口的剩余毫秒）。
                        " leaves=" + std::to_string(st->takeover_leave_count) +
                        " native_ms=" + std::to_string(
                            st->native_until_tick > p1_now ? st->native_until_tick - p1_now : 0) +
                        " frame=" + std::to_string(call_params.frame_index));
                }
                return false;
            }
        }

        // ---- 修复①(d)：交棒后"刚离开接管"的实例先走一段**纯原生**窗口 ----
        // 位置刻意放在选举/活性记账**之后**：p1_last_seen_tick 与接管权裁决都照常更新，
        // 这里只决定"这一 draw 由谁产出"。窗口内的实例我们完全不拦截 ⇒ 由游戏原生
        // FSR2 产出它这一路画面。作用（两条）：
        //   · 交棒瞬间它这一路**必然有人产出**（不再出现"没人产出 ⇒ 冻在最后一帧"）；
        //   · 它的 FSR2 历史已过期，先用原生跑几百毫秒，避免"立刻重新接管 + reset"的跳变。
        // 说明：非接管实例本来就由上面的 passthrough 分支先放行，所以本窗口实际只在
        // "老接管者马上又被裁决回来"（flap）时才起作用 —— 那正是最需要兜底的情形。
        if (single_instance_takeover_effective() && st != nullptr && match_inst != 0 &&
            st->native_until_tick != 0 && GetTickCount64() < st->native_until_tick)
        {
            const bool nw_consumed =
                call_gen != 0 && il2cpp_callsite::consume_render_token_for(match_inst, call_gen);
            // 窗口内**所有**该实例的累积 draw 都放行（不逐个判代次）：整段窗口内这一路
            // 完全由游戏原生 FSR2 产出，避免"一帧原生 + 一帧我们"在同一双缓冲里交替。
            const std::uint64_t nw_count = ++st->native_window_count;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
            ++st->acc_pass_native_window; // 【仅诊断】② 交棒后的纯原生窗口 ⇒ 放行原生
#endif
            if (g_config.ffx12_single_instance_diag && (nw_count <= 8 || nw_count % 256 == 0))
            {
                LOG_INFO(blog::cat::upscale, "ffx12_native_window count=" +
                    std::to_string(nw_count) +
                    " inst=" + hex64(match_inst & 0xFFFFFFFFull) +
                    " take=" + hex64(sdk234_take_cur & 0xFFFFFFFFull) +
                    " remaining_ms=" + std::to_string(st->native_until_tick - GetTickCount64()) +
                    " token_consumed=" + std::to_string(nw_consumed ? 1 : 0) +
                    " frame=" + std::to_string(call_params.frame_index) +
                    " action=passthrough_native");
            }
            return false;
        }

        // ---- 修复①(b)：认得出、却认不出归属的累积 draw —— 状态必须可见 + P1 多实例下放行原生 ----
        // 这类 draw 会走到函数末的 fail-closed 收尾（`return true`）⇒ **既不派发也不放行**
        // ⇒ 那一路输出永远没人产出 ⇒ 视图冻在最后一帧。这就是"没有一步恢复它的原生路径"
        // 的代码位置：`放行` 只在"匹配到了、且不是接管者"时才发生（上面的 passthrough
        // 分支），**匹配不到**时是吞掉。
        // ⚠️ 可达性（上一轮实机 `ffx12_untagged_release=0` 引出的疑问 ⇒ 这里是代码级答案）：
        //   最典型的触发者就是"**被交棒释放的老实例**的同代第二次累积 draw"：
        //     ① 它这一代的第一次 draw 已被 passthrough 分支放行，**token 被消费掉**；
        //     ② ①(c) 又在交棒时清掉了它的 out_a/out_b；
        //     ⇒ 第二次 draw **既无未消费 token、又无输出归属** ⇒ match_inst == 0 ⇒ 走到这里。
        //   也就是说：没有这条放行，"放行"只覆盖每代第一次 draw，第二次仍会被 fail-closed
        //   吞掉（= 老实例被冻结的机制之一）。为了"到底有没有触发"能在实机日志里直接判读，
        //   这里对**所有** match_inst == 0 的累积 draw 打一行（含 released= / multi= / action=）。
        if (match_inst == 0)
        {
            const Sdk234InstState *taker_state = nullptr;
            if (sdk234_take_cur != 0)
            {
                for (std::size_t j = 0; j < sdk234_inst_count; ++j)
                {
                    if (sdk234_insts[j].instance == sdk234_take_cur)
                    {
                        taker_state = &sdk234_insts[j];
                        break;
                    }
                }
            }
            // 纯诊断：这一 draw 是否写的就是接管者的双缓冲（用于判断"放行有没有误伤接管者"）
            const bool writes_taker_buffer = taker_state != nullptr &&
                (taker_state->out_a == draw_out_ptr || taker_state->out_b == draw_out_ptr);
            // ⚠️ 放行前提必须是"**当前**确有另一个活跃实例"（非粘性）。见 g_sdk234_multi_instance
            // 的判据注释：用"历史上出现过第二个实例"会让这条放行在单视图场景长期生效 ⇒ 本桥的
            // 超分被大面积让给游戏原生（实机回归的直接机制之一）。
            const bool release_now = single_instance_takeover_effective() &&
                g_sdk234_multi_instance.load(std::memory_order_relaxed) != 0 &&
                p1_other_instance_live(match_inst);
            if (release_now)
                release_untagged_accumulate = true;
            static std::atomic_uint64_t sdk234_untagged_draw_count { 0 };
            static std::atomic_uint64_t sdk234_untagged_release_count { 0 };
            // 【本批新增 · 问题 A】同一个事实的第二处记账：函数层总数（供对账行输出）。
            // 增量点与下面 `ur` 完全同步 ⇒ 两个读数口径一致。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
            sdk234_untagged_total.fetch_add(1, std::memory_order_relaxed);
#endif
            const std::uint64_t ur =
                sdk234_untagged_draw_count.fetch_add(1, std::memory_order_relaxed) + 1;
            const std::uint64_t released_total = release_now
                ? sdk234_untagged_release_count.fetch_add(1, std::memory_order_relaxed) + 1
                : sdk234_untagged_release_count.load(std::memory_order_relaxed);
            if (g_config.ffx12_single_instance_diag && (ur <= 8 || ur % 256 == 0))
            {
                LOG_INFO(blog::cat::upscale, "ffx12_untagged_release count=" +
                    std::to_string(ur) +
                    " released=" + std::to_string(released_total) +
                    " single_instance=" + std::to_string(g_config.ffx12_single_instance ? 1 : 0) +
                    " multi=" + std::to_string(
                        g_sdk234_multi_instance.load(std::memory_order_relaxed)) +
                    " take=" + hex64(sdk234_take_cur & 0xFFFFFFFFull) +
                    " out=" + hex64(draw_out_ptr) +
                    " taker_out_a=" + hex64(taker_state != nullptr ? taker_state->out_a : 0) +
                    " taker_out_b=" + hex64(taker_state != nullptr ? taker_state->out_b : 0) +
                    " writes_taker_buffer=" + std::to_string(writes_taker_buffer ? 1 : 0) +
                    " frame=" + std::to_string(call_params.frame_index) +
                    " action=" + std::string(release_now ? "passthrough_native" : "fail_closed"));
            }
            // 诊断：这次"认不出归属"的累积 draw 是不是因为**幽灵实例**（只调 Render、早就不画）
            // 才不再放行的。这是 2026-09-28 回归修复的**验收探针**：
            //   修复前 ⇒ 幽灵存在时这里 `release=1`、`ghost=1`；
            //   修复后 ⇒ `release=0`（幽灵不再算"当前活跃实例"），且 `ghost=1` 仍为 1
            //   ⇒ 两行一起看即可确认"放行确实只由活跃实例触发" ✓
            if (g_config.ffx12_single_instance_diag && p1_ghost_instance_present &&
                (ur <= 8 || ur % 512 == 0))
            {
                LOG_INFO(blog::cat::upscale, "ffx12_untagged_ghost count=" +
                    std::to_string(ur) +
                    " release=" + std::to_string(release_now ? 1 : 0) +
                    " token_ghosts=" + std::to_string(match_token_ghosts) +
                    " multi=" + std::to_string(
                        g_sdk234_multi_instance.load(std::memory_order_relaxed)) +
                    " take=" + hex64(sdk234_take_cur & 0xFFFFFFFFull) +
                    " action=" + std::string(release_now ? "passthrough_native" : "fail_closed"));
            }
        }

        // 该路径保持 direct-only：失败也不能让原生 FSR2 覆盖输出。不过不能保留
        // 旧 token/旧 canonical output，否则下一 draw 会重试同一历史或复制陈旧帧。
        auto invalidate_direct_attempt = [&](const char *reason)
        {
            if (st == nullptr || call_gen == 0)
                return;
            st->reset_next = true;
            st->invalidated_gen = call_gen;
            ++st->invalidation_count;
            st->last_dispatch_tick = 0;
            st->last_frame_tick = 0;
            // 帧时间基准一并失效：失败后的下一次 dispatch 重新以 16.7 兜底起步
            st->last_dispatch_us = 0;
            st->last_frame_index = 0;
            // ⚠️ 修复②(d)：**不再**清 out_a/out_b。
            // 旧实现每次失败都抹掉"输出归属记忆" ⇒ 失败之后的每一个 draw 都只能走
            // token bootstrap（match_path=2，**没有归属校验**），这正是"视图↔实例 归属
            // 错配"（ffx12_input_alias=143 / ffx12_match_unverified=18，样本 match_path=2）
            // 的温床：失败越多 ⇒ 未命中越多 ⇒ 越容易把另一路视图的帧喂进本实例历史。
            // 保留它们**不会**复活陈旧帧：下面同时清空了 last_sdk_output（paired draw 的
            // 修复拷贝要求它非空）与 last_dispatch_tick（sdk234_output_duplicate 要求它
            // 在 50ms 内）⇒ 两条"复制旧帧"的消费者都已关闭；而 path 1（输出关联）仍要求
            // 该实例有**未消费的 Render token** 才成立 ⇒ 它只用于把 draw 正确归属到实例。
            st->out_a_tick = st->out_b_tick = 0;
            if (st->last_sdk_output != nullptr)
            {
                st->last_sdk_output->Release();
                st->last_sdk_output = nullptr;
            }
            st->last_sdk_output_gen = 0;
            const bool consumed = il2cpp_callsite::consume_render_token_for(match_inst, call_gen);
            // 2026-12-04（OPEN-ISSUES §17 第 6 点）：补计数闸门（与相邻 ffx12_failed 同口径：前 8 次 +
            // 每 256 次），避免 NGX/FFX 整局 fail-open 放手时每帧构造字符串刷数万条 INFO 日志（§五.6）。
            static std::atomic_uint64_t invalidate_log_count { 0 };
            const std::uint64_t ic = invalidate_log_count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (ic <= 8 || (ic % 256u) == 0)
            {
                LOG_INFO(blog::cat::upscale, "ffx12_result rc=" + std::string(reason) +
                    " count=" + std::to_string(ic) +
                    " gen=" + std::to_string(call_gen) +
                    " inst=" + hex64(match_inst & 0xFFFFFFFFull) +
                    " frame=" + std::to_string(call_params.frame_index) +
                    " token_consumed=" + std::to_string(consumed ? 1 : 0) +
                    " action=invalidate_reset");
            }
        };

        // 4) 每实例 gate：只允许新 Render generation 推进 temporal history。
        //    hooked_draw/hooked_draw_indexed 双入口的第二次进入 = 同代次 → 由下方 cover-skip
        //    （同输出跳过）拦截。
        //    旧的按输出 5ms 兜底会把同一个 generation 的旧 color/depth/motion 再次 dispatch。
        //    这等价于错误地额外推进一次 FSR history，会形成方向性残影；无法证明新帧时
        //    必须回退原生路径，不能用时间阈值猜测。
        const std::uint64_t sdk234_now = GetTickCount64();
        const bool sdk234_gen_fresh = st != nullptr && call_gen != 0 && call_gen != st->last_gen;
        const bool sdk234_duplicate_game_frame = sdk234_gen_fresh &&
            st->last_dispatched_frame_gen != 0 &&
            call_params.frame_index == st->last_dispatched_frame;
        if (sdk234_duplicate_game_frame)
        {
            ++st->duplicate_frame_count;
            LOG_DEBUG(blog::cat::upscale, "ffx12_duplicate_render_frame inst=" +
                hex64(match_inst & 0xFFFFFFFFull) +
                " frame=" + std::to_string(call_params.frame_index) +
                " gen=" + std::to_string(call_gen) +
                " previous_gen=" + std::to_string(st->last_dispatched_frame_gen) +
                " out=" + hex64(draw_out_ptr) +
                " count=" + std::to_string(st->duplicate_frame_count));
        }
        // 仅允许“无 token + 输出明确属于该实例双缓冲 + canonical 输出确实对应
        // 最近已消费 generation”的 paired draw 做 repair。不能只凭时间窗猜测，
        // 否则普通 draw 会把上一帧复制到当前缓冲并造成旧帧闪烁。
        const bool output_belongs_to_instance = st != nullptr && draw_out_ptr != 0 &&
            ((st->out_a != 0 && st->out_a == draw_out_ptr) ||
             (st->out_b != 0 && st->out_b == draw_out_ptr));
        // ---- P2 诊断 D5：视图↔实例 归属错配探针（Ffx12SingleInstanceDiag=1）----
        // 两路视图的 render 尺寸相同 ⇒ bootstrap 的 (instance,render_w,render_h)
        // 过滤器区分不了 draw 属于哪一路。若某一 draw 只靠 token bootstrap 认领
        // （match_path==2）**且**它的输出不属于该实例曾经写过的双缓冲，则这一帧
        // 有实打实的风险：把另一路视图的帧喂进本实例的 FSR 历史（跟随剪影的短暂
        // 覆盖层）。这里只**记录**，不改行为（要改行为用 Ffx12SingleInstanceStrictMatch）。
        if (g_config.ffx12_single_instance_diag && st != nullptr && match_inst != 0 &&
            match_path == 2 && !output_belongs_to_instance &&
            match_inst == sdk234_take_cur)
        {
            static std::atomic_uint64_t sdk234_unverified_count { 0 };
            const std::uint64_t uc = sdk234_unverified_count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (uc <= 16 || uc % 256 == 0)
            {
                LOG_INFO(blog::cat::upscale, "ffx12_match_unverified count=" + std::to_string(uc) +
                    " inst=" + hex64(match_inst & 0xFFFFFFFFull) +
                    " out=" + hex64(draw_out_ptr) +
                    " out_a=" + hex64(st->out_a) + " out_b=" + hex64(st->out_b) +
                    " token_cands=" + std::to_string(match_token_candidates) +
                    " gen=" + std::to_string(call_gen) +
                    " frame=" + std::to_string(call_params.frame_index));
            }
        }
        // ---- 修复②：归属不可证的 bootstrap 认领 —— **只在"拒绝也饿不死接管者"时才拒绝** ----
        // 风险（实机证据）：`ffx12_input_alias=143` + `ffx12_match_unverified=18`（样本
        //   match_path=2）⇒ 接管者的 draw 只靠"同尺寸未消费 token"被认领时，可能把**另一路
        //   视图**的帧喂进本实例的 FSR2 历史（跟随剪影的覆盖层）。
        //
        // ⚠️⚠️ 第一版修法（只要 `match_token_candidates > 1` 就拒绝）**造成严重回归**，
        //   实机：`ffx12_ambiguous_bootstrap=3072`、`inst == take`、`out_a=out_b=0x0`、
        //   `ffx12_result` 只有 14 条后归零 ⇒ 双实例场景下**超分完全停止**。
        //   根因是**鸡生蛋**：接管者的 out_a/out_b 是**第一次成功 dispatch 时才建立**的，
        //   而这条判据在 bootstrap 之前就把那一次拒了 ⇒ 归属永远建立不起来 ⇒ 死锁。
        //   两条教训（直接写进判据）：
        //     ① `token_cands > 1` **不能**单独作为"这 draw 属于别人"的证据：两路 render
        //        尺寸相同时它恒为 2（实机 match_unverified 与 ambiguous 同步增长即此）——
        //        它只能当"**没有正面证据**说明这 draw 是我们的"。
        //     ② 任何拒绝都必须**不可能饿死接管者** ⇒ 只在下面两个前提**同时**成立时拒绝：
        //        · `out_a/out_b` 非 0：接管者**已经有归属记忆**（归属为空 ⇒ 必须放行这次
        //          bootstrap 去建立它，这正是死锁的出口）；
        //        · 最近 `k_p1_bootstrap_health_ms` 内**尝试过派发**（健康）：拒绝**不会**
        //          刷新 last_dispatch_tick（见下方派发点）⇒ 连续拒绝最多持续
        //          `k_p1_bootstrap_health_ms` 就会自动放行一次 ⇒ **自愈，不存在死锁**。
        //   为什么不用"接管者一律豁免"（等价于让这条判据变成死代码）：非接管实例在下面的
        //   passthrough 分支就返回了，能走到这里的**只有接管者** ⇒ 豁免它 = 这条判据永不触发。
        //   现在这样既保留了唯一的负面证据，又把最坏情况限制为"接管者最多 500ms 走原生"。
        //   更严的一格仍是 E2（`Ffx12SingleInstanceStrictMatch=1`：连唯一的 bootstrap 认领
        //   也拒绝，默认关，用于 A/B）。
        //   判据本体已抽成纯函数 `fsr2_family_takeover::p1_refuse_token_only_claim`
        //   （见 Fsr2FamilyTakeover.h/.cpp）：两条"不可饿死"不变式由离线单测钉住，
        //   这里只负责把"事实"填进去。
        // ---- P1（本批 2026-09-29）：输入归属 —— "本 draw 采样的 color 就是我们自己的" ----
        // （采样来源 `claim_color_ptr` 已在第 1b 步读到，这里只做判定，不再重复读 SRV。）
        // 判据口径：认领者上一次**成功派发**时用的 color（`acc_in_color`）== 本 draw 现场
        //   在 color_srv_slot 上取到的 color 指针 ⇒ 这是同一路视图的帧。
        //   ⚠️ 只比 color、**刻意不比 depth**：派发时记录的 depth 是"DSV 覆盖后"的那张
        //   （见上方 ffx12_depth_dsv 分支），而这里现场只能拿到 SRV 槽位上的那张 ——
        //   两者在实机上并不总是同一张 ⇒ 比 depth 会假阴性。color 没有这个覆盖问题。
        const bool claim_input_owned = st != nullptr && match_path == 2 &&
            !output_belongs_to_instance && st->acc_in_color != 0 &&
            st->acc_in_color == claim_color_ptr;
        fsr2_family_takeover::TokenOnlyClaimFacts p2_facts {};
        p2_facts.single_instance_takeover = single_instance_takeover_effective();
        // ⚠️ 必须用"**当前**确有另一个活跃实例"（非粘性），而不是"历史上出现过第二个实例"。
        // 实机回归（2026-09-28）：粘性版本 + `token_cands` 把幽灵实例也计入 ⇒ 接管者**每一个**
        // 累积 draw 都被拒（`ffx12_ambiguous_bootstrap` 涨到 5376，而另一路 :g 已冻住 54 秒）
        // ⇒ 普通单视图场景超分大幅降低、静止边缘抖动/锯齿。
        p2_facts.second_instance_present =
            g_sdk234_multi_instance.load(std::memory_order_relaxed) != 0;
        p2_facts.other_instance_currently_live = p1_other_instance_live(match_inst);
        p2_facts.claimer_is_current_taker = match_inst != 0 && match_inst == sdk234_take_cur;
        p2_facts.claimed_by_token_only = match_path == 2;
        p2_facts.output_belongs_to_claimer = output_belongs_to_instance;
        p2_facts.input_belongs_to_claimer = claim_input_owned;
        p2_facts.claim_has_generation = call_gen != 0;
        p2_facts.same_size_token_candidates = match_token_candidates;
        p2_facts.claimer_has_ownership = st != nullptr && (st->out_a != 0 || st->out_b != 0);
        p2_facts.claimer_recently_dispatched = st != nullptr && st->last_dispatch_tick != 0 &&
            sdk234_now - st->last_dispatch_tick <= k_p1_bootstrap_health_ms;
        if (match_inst != 0 && st != nullptr &&
            fsr2_family_takeover::p1_refuse_token_only_claim(p2_facts))
        {
            // ★★ 本批（2026-09-29）关键改动：拒绝时**不再消费 token**。
            // 为什么（实机 86% 被拒的机制，代码 + 数据逐条对齐）：
            //   拒绝的语义是"这次认领**不是本实例自己的**"（既无输出归属、也无输入归属）——
            //   那么 `call_gen` 指向的那个代次就**不是**这次认领的"已用掉"的代次，而是
            //   **认领者自己那一帧的 Render 代次**。它被这里消费掉之后，同一帧内紧接着的
            //   "本实例自己的那个累积 draw"就再也认不出自己（路径 1 要求有未消费 token，
            //   路径 2 的"代次最新"此时已落到**另一路**）⇒ 被误派给另一路放行原生
            //   ⇒ 本路整帧走原生（实机：接管者 86% 的累积 draw 走了 pass_refuse，两路之间的
            //   交错使那半屏在 FSR4 / 原生之间来回切 = 可见抖动）。
            //   不消费之后：那一帧的 Render 代次仍然属于本实例自己的 draw（它认领到即消费）；
            //   而外来 draw 每次认领它都会走到这里（照旧放行原生，不消费）⇒ 语义更准确：
            //   **拒绝 = 放行这一 draw，但不动我们的 Render 代次**。
            //   （代价：外来 draw 每次都会再命中一次本判据 —— 与现在同样的日志/计数节奏；
            //     另一路的 token 环可能因此攒到 4 槽上限（`pending_overflow` 会涨），
            //     但另一路**本来就不消费**这些代次（它从不派发）⇒ 无功能影响。）
            //
            // 记下这次拒绝没有退休代次（现场可读：老读数 = 旧语义，新读数 = 本批语义）。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
            ++st->acc_pass_refuse; // 【仅诊断】② 多义拒绝 ⇒ 放行原生（按实例记账）
#endif
            static std::atomic_uint64_t sdk234_ambiguous_count { 0 };
            const std::uint64_t ac =
                sdk234_ambiguous_count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (g_config.ffx12_single_instance_diag && (ac <= 8 || ac % 256 == 0))
            {
                // 【仅诊断 · B124】双方输入键：直接看出"这个 draw 采的是**别人**的 G-buffer"
                //   （`token_kept=1` 是"拒绝不再消费认领者代次"的现场标识）。
                // ⚠️ 不能把 `#if` 直接写在 LOG_INFO 的实参表里（C2121：宏实参内不允许预处理指令）
                //   ⇒ 先在这里拼成一段**可空**的字段串，发布构建里它是空串 ⇒ 该行与基线逐字相同。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                const std::string refuse_evidence_fields = " claim_color=" + hex64(claim_color_ptr) +
                    " claimer_color=" + hex64(st->acc_in_color) + " token_kept=1";
#else
                const std::string refuse_evidence_fields;
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（多义拒绝行的双方输入键 —— 只喂日志）
                LOG_INFO(blog::cat::upscale, "ffx12_ambiguous_bootstrap count=" + std::to_string(ac) +
                    " inst=" + hex64(match_inst & 0xFFFFFFFFull) +
                    " take=" + hex64(sdk234_take_cur & 0xFFFFFFFFull) +
                    " token_cands=" + std::to_string(match_token_candidates) +
                    " token_ghosts=" + std::to_string(match_token_ghosts) +
                    " out=" + hex64(draw_out_ptr) +
                    " out_a=" + hex64(st->out_a) + " out_b=" + hex64(st->out_b) +
                    refuse_evidence_fields +
                    " dispatch_age_ms=" + std::to_string(sdk234_now - st->last_dispatch_tick) +
                    " frame=" + std::to_string(call_params.frame_index) +
                    " action=passthrough_native");
            }
            return false;
        }
        // ---- P2 实验开关 E2：严格匹配（Ffx12SingleInstanceStrictMatch=1，**默认关**）----
        // 与上面 D5 同判据，但**真的不接管**这一 draw：消费 token 后放行游戏原生
        // （fail-open，最多损失那一帧的超分，不会污染 FSR 历史）。
        // 用途：A/B 判定"残留闪烁是否由 视图↔实例 归属错配引起"。
        // ⚠️ 注意它**没有**修复②的两个安全前提（归属/健康）：打开它就可能重现"第一次
        //   bootstrap 被拒 ⇒ 归属建立不起来 ⇒ 超分停止"的死锁（实机见过一次）。
        //   ⇒ 只用于 A/B 取证，不要长期打开；真要长期用它，请先看日志里
        //   `ffx12_strict_skip` 与 `ffx12_result` 是否同时在增长。
        if (g_config.ffx12_single_instance_strict && single_instance_takeover_effective() &&
            st != nullptr && match_inst != 0 && match_path == 2 && !output_belongs_to_instance &&
            match_inst == sdk234_take_cur && call_gen != 0)
        {
            il2cpp_callsite::consume_render_token_for(match_inst, call_gen);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
            ++st->acc_pass_strict; // 【仅诊断】② E2 严格匹配 ⇒ 放行原生（按实例记账）
#endif
            static std::atomic_uint64_t sdk234_strict_skip_count { 0 };
            const std::uint64_t sc = sdk234_strict_skip_count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (sc <= 8 || sc % 256 == 0)
            {
                LOG_INFO(blog::cat::upscale, "ffx12_strict_skip count=" + std::to_string(sc) +
                    " inst=" + hex64(match_inst & 0xFFFFFFFFull) +
                    " out=" + hex64(draw_out_ptr) +
                    " token_cands=" + std::to_string(match_token_candidates) +
                    " frame=" + std::to_string(call_params.frame_index) +
                    " action=passthrough_native");
            }
            return false;
        }
        const bool sdk234_output_duplicate = st != nullptr && call_gen == 0 &&
            output_associated_inst == match_inst && output_belongs_to_instance &&
            st->last_sdk_output != nullptr && st->last_gen != 0 &&
            st->last_sdk_output_gen == st->last_gen && st->last_dispatch_tick != 0 &&
            st->last_repair_gen != st->last_gen &&
            sdk234_now - st->last_dispatch_tick <= 50;
        if (match_inst != 0 && st != nullptr && (sdk234_gen_fresh || sdk234_output_duplicate))
        {
            // 记录 sdk234 拦截的 draw 的 ps hash（确认是否游戏 accumulate 0x78057A29AF6C2D99）
            {
                static std::atomic_uint64_t sdk234_enter_count { 0 };
                const std::uint64_t ec = sdk234_enter_count.fetch_add(1, std::memory_order_relaxed) + 1;
                if (ec <= 4 || ec % 1024 == 0)
                {
                    std::uint64_t ps_h = 0;
                    {
                        std::lock_guard lock(g_state_mutex);
                        ps_h = g_state.current_ps_hash;
                    }
                    LOG_DEBUG(blog::cat::upscale, "ffx12_enter count=" + std::to_string(ec) +
                        " ps_hash=" + hex64(ps_h) +
                        " inst=" + hex64(match_inst & 0xFFFFFFFFull) +
                        " frame=" + std::to_string(call_params.frame_index));
                }
            }
            // 现场查询当前 accumulate draw 的绑定。角色和尺寸均由 draw 特征识别决定；
            // 不假定 t0/t2/t3 或 RTV1，也不把窗口尺寸当作 render size。
            ID3D11ShaderResourceView *bound_srvs[8] {};
            context->PSGetShaderResources(0, 8, bound_srvs);
            ID3D11RenderTargetView *bound_rtvs[4] {};
            ID3D11DepthStencilView *bound_dsv = nullptr;
            context->OMGetRenderTargets(4, bound_rtvs, &bound_dsv);
            ID3D11Texture2D *color_tex = nullptr;
            ID3D11Texture2D *depth_tex = nullptr;
            ID3D11Texture2D *motion_tex = nullptr;
            ID3D11Texture2D *transparency_tex = nullptr;
            ID3D11Texture2D *output_tex = nullptr;
            ID3D11Resource *sdk234_out_res = nullptr;
            ID3D11Resource *res = nullptr;
            const UINT color_slot = draw_info->color_srv_slot;
            const UINT depth_slot = draw_info->depth_srv_slot;
            const UINT motion_slot = draw_info->motion_srv_slot;
            const UINT transparency_slot = draw_info->transparency_srv_slot;
            const UINT output_slot = draw_info->output_rtv_slot;
            if (color_slot < std::size(bound_srvs) && bound_srvs[color_slot] &&
                (bound_srvs[color_slot]->GetResource(&res), res))
            {
                res->QueryInterface(IID_PPV_ARGS(&color_tex));
                res->Release();
            }
            if (depth_slot < std::size(bound_srvs) && bound_srvs[depth_slot] &&
                (bound_srvs[depth_slot]->GetResource(&res), res))
            {
                res->QueryInterface(IID_PPV_ARGS(&depth_tex));
                res->Release();
            }
            if (motion_slot < std::size(bound_srvs) && bound_srvs[motion_slot] &&
                (bound_srvs[motion_slot]->GetResource(&res), res))
            {
                res->QueryInterface(IID_PPV_ARGS(&motion_tex));
                res->Release();
            }
            if (transparency_slot < std::size(bound_srvs) && bound_srvs[transparency_slot] &&
                (bound_srvs[transparency_slot]->GetResource(&res), res))
            {
                res->QueryInterface(IID_PPV_ARGS(&transparency_tex));
                res->Release();
            }
            if (output_slot < std::size(bound_rtvs) && bound_rtvs[output_slot] &&
                (bound_rtvs[output_slot]->GetResource(&res), res))
            {
                sdk234_out_res = res; // 记录 GetResource 原始指针（防覆盖比较用，与转译层 output 同一来源）
                res->QueryInterface(IID_PPV_ARGS(&output_tex));
                res->Release();
            }
            for (int i = 0; i < 8; ++i)
                if (bound_srvs[i]) bound_srvs[i]->Release();
            for (int i = 0; i < 4; ++i)
                if (bound_rtvs[i]) bound_rtvs[i]->Release();
            if (bound_dsv) bound_dsv->Release();
            // The un-tokened paired draw must not run the native upscaler and
            // must not advance FSR history a second time.  Refresh only its
            // alternate output from the SDK result produced moments ago; this
            // prevents a stale buffer from flashing between two valid frames.
            if (sdk234_output_duplicate && output_tex != nullptr)
            {
                D3D11_TEXTURE2D_DESC source_desc {};
                D3D11_TEXTURE2D_DESC target_desc {};
                st->last_sdk_output->GetDesc(&source_desc);
                output_tex->GetDesc(&target_desc);
                const bool copy_compatible = source_desc.Width == target_desc.Width &&
                    source_desc.Height == target_desc.Height && source_desc.Format == target_desc.Format &&
                    source_desc.MipLevels == target_desc.MipLevels &&
                    source_desc.ArraySize == target_desc.ArraySize &&
                    source_desc.SampleDesc.Count == target_desc.SampleDesc.Count &&
                    source_desc.SampleDesc.Quality == target_desc.SampleDesc.Quality;
                if (copy_compatible)
                {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    ++st->acc_dispatch_repair; // 【仅诊断】①' 输出修复拷贝（不推进历史）
#endif
                    const bool same_output = st->last_sdk_output == output_tex;
                    if (!same_output)
                        context->CopyResource(output_tex, st->last_sdk_output);
                    static std::atomic_uint64_t sdk234_output_repair_count { 0 };
                    const std::uint64_t repair_count =
                        sdk234_output_repair_count.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (repair_count <= 8 || repair_count % 1024 == 0)
                    {
                        LOG_DEBUG(blog::cat::upscale, "ffx12_output_repair count=" + std::to_string(repair_count) +
                            " inst=" + hex64(match_inst & 0xFFFFFFFFull) +
                            " age_ms=" + std::to_string(sdk234_now - st->last_dispatch_tick) +
                            " same_output=" + std::to_string(same_output ? 1 : 0) +
                            " src=" + hex64(reinterpret_cast<std::uint64_t>(st->last_sdk_output)) +
                            " dst=" + hex64(reinterpret_cast<std::uint64_t>(output_tex)));
                    }
                    st->last_repair_gen = st->last_gen;
                    g_sdk234_output_ptr = reinterpret_cast<std::uint64_t>(sdk234_out_res);
                    g_sdk234_output_tick.store(GetTickCount64(), std::memory_order_relaxed);
                    if (st->out_a == 0 || st->out_a == draw_out_ptr)
                    {
                        st->out_a = draw_out_ptr;
                        st->out_a_tick = GetTickCount64();
                    }
                    else if (st->out_b == 0 || st->out_b == draw_out_ptr)
                    {
                        st->out_b = draw_out_ptr;
                        st->out_b_tick = GetTickCount64();
                    }
                    else
                    {
                        st->out_b = st->out_a;
                        st->out_b_tick = st->out_a_tick;
                        st->out_a = draw_out_ptr;
                        st->out_a_tick = GetTickCount64();
                    }
                    if (color_tex) color_tex->Release();
                    if (depth_tex) depth_tex->Release();
                    if (motion_tex) motion_tex->Release();
                    if (transparency_tex) transparency_tex->Release();
                    output_tex->Release();
                    return true;
                }
            }
            if (!sdk234_output_duplicate && color_tex && depth_tex && motion_tex && output_tex)
            {
                // 双缓冲/双入口可能在同一游戏 Render generation 再次命中 accumulate。
                // 旧逻辑在每输出超过 5ms 时再次 ffxDispatch，导致一套 color/depth/motion
                // 连续推进同一 FSR2 history 两次，形成多帧叠影。这里将首个 SDK 结果复制到
                // 第二输出，仍拦截原生 draw，但不再推进 temporal history。
                if (!sdk234_gen_fresh && g_config.ffx12_reuse_same_generation &&
                    st->last_sdk_output != nullptr && st->last_sdk_output_gen == call_gen)
                {
                    D3D11_TEXTURE2D_DESC prior_desc {};
                    D3D11_TEXTURE2D_DESC target_desc {};
                    st->last_sdk_output->GetDesc(&prior_desc);
                    output_tex->GetDesc(&target_desc);
                    const bool copy_compatible = prior_desc.Width == target_desc.Width &&
                        prior_desc.Height == target_desc.Height && prior_desc.Format == target_desc.Format &&
                        prior_desc.MipLevels == target_desc.MipLevels &&
                        prior_desc.ArraySize == target_desc.ArraySize &&
                        prior_desc.SampleDesc.Count == target_desc.SampleDesc.Count &&
                        prior_desc.SampleDesc.Quality == target_desc.SampleDesc.Quality;
                    if (copy_compatible)
                    {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                        ++st->acc_dispatch_reuse; // 【仅诊断】①'' 同代次复用拷贝（不推进历史）
#endif
                        const bool same_output = st->last_sdk_output == output_tex;
                        if (!same_output)
                            context->CopyResource(output_tex, st->last_sdk_output);
                        static std::atomic_uint64_t sdk234_reuse_count { 0 };
                        const std::uint64_t rc = sdk234_reuse_count.fetch_add(1, std::memory_order_relaxed) + 1;
                        if (rc <= 8 || rc % 1024 == 0)
                        {
                            LOG_DEBUG(blog::cat::upscale, "ffx12_reuse_generation count=" + std::to_string(rc) +
                                " inst=" + hex64(match_inst & 0xFFFFFFFFull) +
                                " frame=" + std::to_string(call_params.frame_index) +
                                " same_output=" + std::to_string(same_output ? 1 : 0) +
                                " src=" + hex64(reinterpret_cast<std::uint64_t>(st->last_sdk_output)) +
                                " dst=" + hex64(reinterpret_cast<std::uint64_t>(output_tex)));
                        }
                        g_sdk234_output_ptr = reinterpret_cast<std::uint64_t>(sdk234_out_res);
                        g_sdk234_output_tick.store(GetTickCount64(), std::memory_order_relaxed);
                        if (st->out_a == 0 || st->out_a == draw_out_ptr)
                        {
                            st->out_a = draw_out_ptr;
                            st->out_a_tick = GetTickCount64();
                        }
                        else if (st->out_b == 0 || st->out_b == draw_out_ptr)
                        {
                            st->out_b = draw_out_ptr;
                            st->out_b_tick = GetTickCount64();
                        }
                        else
                        {
                            st->out_b = st->out_a;
                            st->out_b_tick = st->out_a_tick;
                            st->out_a = draw_out_ptr;
                            st->out_a_tick = GetTickCount64();
                        }
                        color_tex->Release();
                        depth_tex->Release();
                        motion_tex->Release();
                        if (transparency_tex) transparency_tex->Release();
                        output_tex->Release();
                        return true;
                    }
                }
                // 2026-08-24：切断原生 FSR2，全部实例接管，只允许 FSR2.3.4 SDK。
                // 每实例独立 FSR2 context（后端按 instance_key 隔离历史）；实例重建 = 新 key = 隐式 reset。
                // 实例切换日志（低频）：记录实例集合变化供诊断。
                {
                    const std::uint64_t now_tick = GetTickCount64();
                    const std::uint64_t last_log = sdk234_inst_log_tick.load(std::memory_order_relaxed);
                    if (last_log == 0 || now_tick - last_log > 10000)
                    {
                        sdk234_inst_log_tick.store(now_tick, std::memory_order_relaxed);
                        LOG_INFO(blog::cat::upscale, "ffx12_instance inst=" +
                            hex64(call_params.instance & 0xFFFFFFFFull) +
                            " frame=" + std::to_string(call_params.frame_index) +
                            " render=" + std::to_string(call_params.render_w) + "x" +
                            std::to_string(call_params.render_h));
                    }
                }
                {
                // 绑定深度（slot2 SRV）实测内容全 0（bits3x3 全 00000000）——
                // 非游戏真实深度缓冲。改用当前 draw 的 DSV 资源（场景深度缓冲本体）：
                // 只要 accumulate 时 DSV 仍绑定则优先替代，否则回退原绑定纹理。
                {
                    ID3D11DepthStencilView *cur_dsv = nullptr;
                    ID3D11RenderTargetView *cur_rtvs[4] = {};
                    context->OMGetRenderTargets(4, cur_rtvs, &cur_dsv);
                    for (auto *r : cur_rtvs)
                        if (r) r->Release();
                    if (cur_dsv != nullptr)
                    {
                        ID3D11Resource *dsv_res = nullptr;
                        cur_dsv->GetResource(&dsv_res);
                        if (dsv_res != nullptr)
                        {
                            ID3D11Texture2D *dsv_tex = nullptr;
                            if (SUCCEEDED(dsv_res->QueryInterface(__uuidof(ID3D11Texture2D),
                                                                  reinterpret_cast<void **>(&dsv_tex))))
                            {
                                D3D11_TEXTURE2D_DESC dtd {};
                                dsv_tex->GetDesc(&dtd);
                                if (dtd.Format != DXGI_FORMAT_UNKNOWN)
                                {
                                    static std::atomic_uint64_t dsv_switch_log { 0 };
                                    const std::uint64_t dsl =
                                        dsv_switch_log.fetch_add(1, std::memory_order_relaxed) + 1;
                                    const std::uint32_t dsv_fmt =
                                        static_cast<std::uint32_t>(dtd.Format);
                                    if (depth_tex != dsv_tex)
                                    {
                                        dsv_tex->AddRef(); // depth_tex 接管一个引用
                                        depth_tex->Release();
                                        depth_tex = dsv_tex;
                                        if (dsl <= 4 || dsl % 256 == 0)
                                            LOG_DEBUG(blog::cat::upscale, "ffx12_depth_dsv switch fmt=" +
                                                std::to_string(dsv_fmt) +
                                                " size=" + std::to_string(dtd.Width) + "x" +
                                                std::to_string(dtd.Height));
                                    }
                                }
                                dsv_tex->Release();
                            }
                            dsv_res->Release();
                        }
                        cur_dsv->Release();
                    }
                }
                ffx12::FrameInput sdk_in {};
                sdk_in.color = color_tex;
                sdk_in.depth = depth_tex;
                sdk_in.motion = motion_tex;
                sdk_in.transparency = transparency_tex;
                sdk_in.output_target = output_tex;
                sdk_in.reset = g_config.ffx12_force_reset || st->reset_next;
                sdk_in.use_reactive_mask = g_config.fsr2_use_reactive_mask;
                sdk_in.use_transparency_mask = g_config.fsr2_use_transparency_mask;
                // RCAS 锐化：此前 `Fsr2SharpnessPercent` 只被读取、**从不使用**（与
                // mv_decode / transparency / 硬编码 flags 同类的"配置存在但从未接线"死键）。
                // 默认 0 ⇒ enable_sharpening=false，行为与现状一致；设 >0 才真正打开。
                sdk_in.enable_sharpening = g_config.fsr2_sharpness_percent > 0;
                sdk_in.sharpness = static_cast<float>(g_config.fsr2_sharpness_percent) / 100.0f;
                // 接管空窗检测（2026-08-24 实证）：UI 全屏/场景切换由另一实例或原生接管，
                // 距上次 dispatch 超 500ms（= 其他路径接管期）→ 恢复时强制 FSR2 reset，清历史残留。
                {
                    const std::uint64_t now_tick = GetTickCount64();
                    if (st->last_dispatch_tick != 0 && now_tick - st->last_dispatch_tick > 500)
                    {
                        sdk_in.reset = true;
                        if (st->last_gap_log_tick == 0 || now_tick - st->last_gap_log_tick > 5000)
                        {
                            st->last_gap_log_tick = now_tick;
                            LOG_DEBUG(blog::cat::upscale, "ffx12_reset reason=takeover_gap ms=" +
                                std::to_string(now_tick - st->last_dispatch_tick) +
                                " inst=" + hex64(match_inst & 0xFFFFFFFFull));
                        }
                    }
                    st->last_dispatch_tick = now_tick; // 本帧尝试接管即刷新（无论成败，防连续触发）
                }
                sdk_in.render_w = draw_info->render_width;
                sdk_in.render_h = draw_info->render_height;
                sdk_in.display_w = draw_info->output_width;
                sdk_in.display_h = draw_info->output_height;
                if (call_params.render_w != sdk_in.render_w || call_params.render_h != sdk_in.render_h ||
                    call_params.display_w != sdk_in.display_w || call_params.display_h != sdk_in.display_h)
                {
                    static std::atomic_uint64_t resource_dimension_mismatch_count { 0 };
                    const std::uint64_t mismatch_count =
                        resource_dimension_mismatch_count.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (mismatch_count <= 8 || mismatch_count % 1024 == 0)
                    {
                        LOG_DEBUG(blog::cat::upscale, "ffx12_resource_dimensions count=" + std::to_string(mismatch_count) +
                            " render=" + std::to_string(sdk_in.render_w) + "x" + std::to_string(sdk_in.render_h) +
                            " output=" + std::to_string(sdk_in.display_w) + "x" + std::to_string(sdk_in.display_h) +
                            " call_render=" + std::to_string(call_params.render_w) + "x" + std::to_string(call_params.render_h) +
                            " call_output=" + std::to_string(call_params.display_w) + "x" + std::to_string(call_params.display_h));
                    }
                }
                sdk_in.jitter_x = call_params.jitter_x;
                sdk_in.jitter_y = call_params.jitter_y;
                // Render token 与当前 accumulate draw 已严格配对。当前日志证明 Render
                // jitter 每帧变化，而 cb0[28].xy 在当前 draw 中落后一个 token：frame 3
                // 的 Render jitter 会在下一 draw 的 cb0 才出现。若把它当作当前 jitter，
                // color/motion/history 相位会错一帧，运动时便持续拒绝 history。优先使用
                // 当前 Render jitter；只有字段无效时才以 cb0 为兼容回退。
                float jit_src_x = call_params.jitter_x;
                float jit_src_y = call_params.jitter_y;
                const bool render_jitter_valid = std::isfinite(jit_src_x) && std::isfinite(jit_src_y) &&
                    jit_src_x >= 0.0f && jit_src_x < 1.0f && jit_src_y >= 0.0f && jit_src_y < 1.0f;
                const char *jit_src_name = "render";
                // 直接 staging 读回当前 draw 的 cb0，三候选槽自适应选"逐帧变化"的 jitter：
                //   槽0 = cb0[28].xy（第一视图实证逐帧变化 = halton）
                //   槽1 = cb0[27].zw、槽2 = cb0[26].zw（其他着色器变体可能在此）
                // 选变化槽：避免某视图槽位冻结导致 jitter 冻结 → 无 AA（第 16 轮 0x25FCE520 实证）。
                // 都不变 = 该视图无相机抖动 → 无 AA 可累积（游戏原生同此）。
                if (!render_jitter_valid)
                {
                    ID3D11Buffer *bound_cb = nullptr;
                    context->PSGetConstantBuffers(0, 1, &bound_cb);
                    if (bound_cb != nullptr)
                    {
                        D3D11_BUFFER_DESC bd {};
                        bound_cb->GetDesc(&bd);
                        if (bd.ByteWidth >= 464 && (bd.BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0)
                        {
                            ID3D11Device *dev = nullptr;
                            context->GetDevice(&dev);
                            if (dev != nullptr)
                            {
                                D3D11_BUFFER_DESC sd {};
                                sd.ByteWidth = bd.ByteWidth;
                                sd.Usage = D3D11_USAGE_STAGING;
                                sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                                ID3D11Buffer *staging_cb = nullptr;
                                if (SUCCEEDED(dev->CreateBuffer(&sd, nullptr, &staging_cb)) &&
                                    staging_cb != nullptr)
                                {
                                    context->CopyResource(staging_cb, bound_cb);
                                    context->Flush();
                                    D3D11_MAPPED_SUBRESOURCE m {};
                                    if (SUCCEEDED(context->Map(staging_cb, 0, D3D11_MAP_READ, 0, &m)) &&
                                        m.pData != nullptr)
                                    {
                                        const float *f = static_cast<const float *>(m.pData);
                                        // 候选槽（归一化 jitter ∈ (0,1)；0 视为未写入，≥1 视为脏数据）
                                        // 兜底模式（fallback=1）：样本槽优先（cb0[28].xy / [27].zw / [26].zw）
                                        // 纯特征模式（fallback=0）：扫描全 cb0（0..127 float 对）取前 3 个合理对
                                        float cb[3][2] {};
                                        bool ok[3] = {false, false, false};
                                        int idx[3][2] = {{112, 113}, {110, 111}, {106, 107}};
                                        if (!g_config.ffx12_feature_fallback)
                                        {
                                            int found = 0;
                                            for (int i = 0; i < 128 && found < 3; ++i)
                                            {
                                                const float a = f[i * 2], b = f[i * 2 + 1];
                                                if ((a != 0.0f || b != 0.0f) && a < 1.0f && b < 1.0f)
                                                {
                                                    idx[found][0] = i * 2;
                                                    idx[found][1] = i * 2 + 1;
                                                    ++found;
                                                }
                                            }
                                            // 无合理对：保留样本槽兜底（全冻结视图——锁定后无抖动累积，同原生）
                                        }
                                        for (int s = 0; s < 3; ++s)
                                        {
                                            const float a = f[idx[s][0]], b = f[idx[s][1]];
                                            if ((a != 0.0f || b != 0.0f) && a < 1.0f && b < 1.0f)
                                            {
                                                cb[s][0] = a;
                                                cb[s][1] = b;
                                                ok[s] = true;
                                            }
                                        }
                                        // 锁定式槽位选择：首帧记录探测值；次帧起选首个变化的槽并锁定
                                        if (st->jit_state == 0)
                                        {
                                            for (int s = 0; s < 3; ++s)
                                                if (ok[s])
                                                {
                                                    st->jit_probe[s][0] = cb[s][0];
                                                    st->jit_probe[s][1] = cb[s][1];
                                                }
                                            st->jit_state = 1;
                                        }
                                        else if (!st->jit_locked)
                                        {
                                            for (int s = 0; s < 3; ++s)
                                            {
                                                if (ok[s] &&
                                                    (cb[s][0] != st->jit_probe[s][0] || cb[s][1] != st->jit_probe[s][1]))
                                                {
                                                    st->jit_slot = s;
                                                    break;
                                                }
                                            }
                                            st->jit_locked = true; // 全冻结也锁定（默认槽 0 = 无抖动视图）
                                            static std::atomic_uint64_t jit_slot_log_count { 0 };
                                            const std::uint64_t jc = jit_slot_log_count.fetch_add(1, std::memory_order_relaxed) + 1;
                                            if (jc <= 16)
                                            {
                                                LOG_DEBUG(blog::cat::upscale, "ffx12_jit_slot inst=" + hex64(match_inst & 0xFFFFFFFFull) +
                                                    " slot=" + std::to_string(st->jit_slot) +
                                                    " v=(" + std::to_string(cb[st->jit_slot][0]) + "," +
                                                    std::to_string(cb[st->jit_slot][1]) + ")");
                                            }
                                        }
                                        const int pick = st->jit_locked ? st->jit_slot : 0;
                                        if (ok[pick])
                                        {
                                            jit_src_x = cb[pick][0];
                                            jit_src_y = cb[pick][1];
                                            jit_src_name = pick == 0 ? "cb0_fallback" :
                                                (pick == 1 ? "cb27_fallback" : "cb26_fallback");
                                        }
                                        else
                                        {
                                            // 锁定槽失效：本帧回退任一有效槽（锁定保持不变）
                                            for (int s = 0; s < 3; ++s)
                                            {
                                                if (ok[s])
                                                {
                                                    jit_src_x = cb[s][0];
                                                    jit_src_y = cb[s][1];
                                                    jit_src_name = s == 0 ? "cb0_fallback" :
                                                        (s == 1 ? "cb27_fallback" : "cb26_fallback");
                                                    break;
                                                }
                                            }
                                        }
                                        context->Unmap(staging_cb, 0);
                                    }
                                    staging_cb->Release();
                                }
                                dev->Release();
                            }
                        }
                        bound_cb->Release();
                    }
                }
                // ---- A 阶段（2026-11-10）：模式换算搬进纯函数 NgxParamMap.cpp ----
                // ★ 逐位等价：六种模式的公式与重构前 switch **逐字相同**（含 mode 2 的
                //   "原样"语义、mode 5 的恒 0、以及 default 兜住一切非法值）。
                //   对照 oracle（重构前 switch 另抄一份）在 NgxParamMapTest.cpp 第 [2][3][4] 节。
                // ★ 传进去的 norm 是 jit_src_x（= 旧代码 use_jx 的来源），delay 由纯函数内部选；
                //   旧代码的 use_jx/use_jy 三元表达式因此整条搬进了 map_jitter。
                // ★ 单次读取模式：旧代码 switch 只读一次 g_config.ffx12_jitter_mode，
                //   本段也必须只读一次；分两次读（填 ji.mode 一次 + !=2 判据一次）会在
                //   配置热重载场景下出现“填模式”与“是否回写”读到不同值的窗口。
                const std::uint32_t jit_mode = g_config.ffx12_jitter_mode;
                ngx_param_map::JitterInput ji {};
                ji.norm_x = jit_src_x;
                ji.norm_y = jit_src_y;
                ji.render_w = sdk_in.render_w;
                ji.render_h = sdk_in.render_h;
                ji.mode = jit_mode;
                ji.delay_one_frame = g_config.ffx12_jitter_delay;
                ji.prev_norm_x = st->prev_jx;
                ji.prev_norm_y = st->prev_jy;
                const ngx_param_map::JitterOutput jit_out = ngx_param_map::map_jitter(ji);
                // ★★ mode 2 必须**不回写**：旧代码 case 2 是 `break;`，sdk_in.jitter_x/y
                //   保留 switch **之前**的赋值（:12437 = call_params.jitter_x/y）。
                //   纯函数在 mode 2 返回的是 jit_src_x，与 call_params 在 cb0 回退路径上
                //   可能不同 ⇒ 这里显式跳过赋值，才与重构前逐位一致。
                if (jit_mode != 2)
                {
                    sdk_in.jitter_x = jit_out.px;
                    sdk_in.jitter_y = jit_out.py;
                }
                st->prev_jx = jit_src_x;
                st->prev_jy = jit_src_y;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                // 【仅诊断 · B125】记录**本帧实际喂进去**的抖动 + 它的新鲜度。
                // 判据本体是纯函数 `classify_jitter_freshness`（可离线单测），
                // 这里只更新计数与两行日志字段，**不改任何决策**（抖动来源、模式、数值全不变）。
                {
                    const fsr2_family_takeover::JitterFreshness jitter_fresh =
                        fsr2_family_takeover::classify_jitter_freshness(
                            sdk_in.jitter_x, sdk_in.jitter_y,
                            st->jit_last_x, st->jit_last_y, st->jit_last_valid,
                            st->acc_in_jit_frozen);
                    st->acc_in_jit_x = sdk_in.jitter_x;
                    st->acc_in_jit_y = sdk_in.jitter_y;
                    st->acc_in_jit_frozen = jitter_fresh.frozen_frames;
                    st->jit_last_x = sdk_in.jitter_x;
                    st->jit_last_y = sdk_in.jitter_y;
                    st->jit_last_valid = true;
                }
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（in_jit= / jit_frozen= 的读数 —— 只喂日志）
                // OptiScaler 输出定向修复——XeSS/DLSS 的 jitter 需 ≤±0.5
                // （xessD3D12Execute 报 Invalid Argument：jitterOffset 超界）。仅 XeSS/DLSS
                // 激活时把像素 jitter 夹紧到 ±0.5（子像素），FSR 输出保持原样（互不干扰）。
                const OptiOutput opti_out = opti_output_current();
                const bool xess_or_dlss = opti_out == OptiOutput::XeSS || opti_out == OptiOutput::Dlss;
                // XeSS/DLSS 定向——jitter 夹紧 ±0.5（xessD3D12Execute 校验，
                // 静态 AA 生效）；motion 方向/缩放/depth 归一化均实测无效果（OptiScaler 的
                // XeSS 输出链路内部限制）→ 全部回退默认。FSR 输出完全不读取此分支（参数隔离）。
                //
                // 回退默认值由**后端初值**承担（Ffx12Backend.cpp: g_motion_flip/g_depth_scale
                // 均 = 1.0f，且全工程只有这里写过它们）。旧实现在此处每帧无条件调用
                // set_motion_flip(1.0)/set_depth_scale(1.0)，是恒等于默认值的空转；
                // 真正需要省的开销（b0 每帧 UpdateSubresource）已在后端按"值未变则跳过上传"处理。
                if (xess_or_dlss)
                {
                    // XeSS/DLSS 定向——jitter 需 ≤±0.5（xessD3D12Execute 校验）。
                    // FSR 输出完全不读取此分支（参数隔离：opti_out 判定限频 500ms，切换后快速跟随）。
                    auto clamp_half = [](float v) -> float {
                        if (v > 0.5f) return 0.5f;
                        if (v < -0.5f) return -0.5f;
                        return v;
                    };
                    sdk_in.jitter_x = clamp_half(sdk_in.jitter_x);
                    sdk_in.jitter_y = clamp_half(sdk_in.jitter_y);
                }
                // motion scale：FSR2 约定 = ±render 尺寸，符号 = 游戏原生运动方向约定。
                // 2026-08-25 依据游戏 accumulate 反汇编（history_uv = UV − mv_g, mv_g=正向）：
                // FSR2 需要反向运动 → 本桥 −sign 解码已反向 → scale 必须 +renderSize（Fsr2MotionVectorScaleMode=1）。
                // ---- A 阶段（2026-11-10）：MV scale 搬进纯函数 NgxParamMap.cpp ----
                // ★ 逐位等价：mv_sign 与 (sign*W)*scale 的左结合顺序**逐字保留**。
                //   对照 oracle（重构前两行另抄一份）在 NgxParamMapTest.cpp 第 [6] 节。
                // ★ motionScale 口径不变：FSR2/DLSS/XeSS 均按 render 尺寸
                //   （输入分辨率像素；display 尺寸已试无变化）。
                ngx_param_map::MvScaleInput mi {};
                mi.positive_scale = g_config.fsr2_positive_motion_vector_scale;
                mi.motion_scale = g_config.ffx12_motion_scale;
                mi.render_w = sdk_in.render_w;
                mi.render_h = sdk_in.render_h;
                const ngx_param_map::MvScaleOutput mv_out = ngx_param_map::map_mv_scale(mi);
                sdk_in.motion_scale_x = mv_out.x;
                sdk_in.motion_scale_y = mv_out.y;
                // 相机参数：先用 OptiScaler 路径已验证值（原生值待 PRE cb0 探测）。
                // FovScale 配置：AA 重投影依赖 FOV，缩放可快速验证 FOV 是否为 AA 失效元凶。
                sdk_in.camera_near = g_config.ffx12_camera_near;
                sdk_in.camera_far = g_config.ffx12_camera_far;
                sdk_in.camera_fov_vertical =
                    0.7853981634f * g_config.ffx12_fov_scale;
                // 2026-12-21（FSR 4.0.2 MLFI 帧锁定位姿 + 真实 near/far）：优先消费主线程 RenderToken 快照的
                // camera_pose，保证与本帧 jitter/depth/mv 严格同帧且无跨线程撕裂；并采用投影矩阵解析出的真实
                // near/far（原神实测 0.25 / 6000.0，避免 INI 0.5 造成 MLFI invProj 深度 2 倍偏差）。
                {
                    il2cpp_callsite::CameraPose pose {};
                    const bool have_pose = call_params.camera_pose.valid
                        ? ((pose = call_params.camera_pose), true)
                        : il2cpp_callsite::latest_camera_pose(pose);
                    if (have_pose)
                    {
                        std::memcpy(sdk_in.camera_position, pose.position, sizeof(sdk_in.camera_position));
                        std::memcpy(sdk_in.camera_up, pose.up, sizeof(sdk_in.camera_up));
                        std::memcpy(sdk_in.camera_right, pose.right, sizeof(sdk_in.camera_right));
                        std::memcpy(sdk_in.camera_forward, pose.forward, sizeof(sdk_in.camera_forward));
                        sdk_in.camera_pose_valid = true;
                        sdk_in.camera_fov_vertical = pose.fov_y * g_config.ffx12_fov_scale;
                        if (pose.near_plane > 0.0f && pose.far_plane > pose.near_plane)
                        {
                            sdk_in.camera_near = pose.near_plane;
                            sdk_in.camera_far = pose.far_plane;
                        }
                    }
                }
                // 2026-12-22（DLSS-G 真实相机矩阵）：不改动超分链路 sdk_in.camera_near/far/fov_vertical；
                // 仅将主线程 on_render_enter 捕获的原生相机快照透传至 DLSS-G，并显式做度→弧度转换
                // （Unity m_FieldOfView 为角度制，实证 45° 对应 1/tan(45°/2)=2.41421）。
                if (call_params.camera.valid)
                {
                    sdk_in.camera_pose.valid = true;
                    sdk_in.camera_pose.orthographic = call_params.camera.orthographic;
                    sdk_in.camera_pose.camera_id = call_params.camera.camera_id;
                    std::memcpy(sdk_in.camera_pose.w2c, call_params.camera.w2c,
                                sizeof(sdk_in.camera_pose.w2c));
                    sdk_in.camera_pose.fov_v_rad =
                        call_params.camera.fov_deg * (3.14159265358979323846f / 180.0f);
                    sdk_in.camera_pose.aspect = call_params.camera.aspect;
                    sdk_in.camera_pose.near_z = call_params.camera.near_clip;
                    sdk_in.camera_pose.far_z = call_params.camera.far_clip;
                    // 2026-12-23（纯超分补齐相机裁剪面）：未装 projection_setter 钩子时上方无投影矩阵位姿，
                    // 同步用逐帧原生相机快照的真实 near/far/fov，避免回落 INI 默认 near=0.5 造成深度线性化偏差。
                    if (!sdk_in.camera_pose_valid &&
                        call_params.camera.near_clip > 0.0f &&
                        call_params.camera.far_clip > call_params.camera.near_clip &&
                        call_params.camera.fov_deg > 1.0f && call_params.camera.fov_deg < 179.0f)
                    {
                        sdk_in.camera_near = call_params.camera.near_clip;
                        sdk_in.camera_far = call_params.camera.far_clip;
                        sdk_in.camera_fov_vertical =
                            sdk_in.camera_pose.fov_v_rad * g_config.ffx12_fov_scale;
                    }
                }
                // 帧时间：FSR 语义 = 游戏帧时长（运动矢量按帧归一化的时间步）。
                // 旧实现按"两次 dispatch"的 GetTickCount64 墙钟间隔：同帧多 dispatch
                // 得 ~0ms（clamp 1），跨帧又受 15.6ms 分辨率量化（1/15/47/100 跳变），
                // 稳定段 dt 从未等于帧时长 → 运动时 temporal 权重错 → 动态 AA 失效。
                // 现按游戏帧号变化用 QPC 高精度计时；同帧重复 dispatch 沿用上次 dt
                // （同一时间步），并只在帧号变化时推进计时基准。
                {
                    static const std::int64_t k_qpc_freq = []() -> std::int64_t {
                        LARGE_INTEGER f {};
                        QueryPerformanceFrequency(&f);
                        return f.QuadPart;
                    }();
                    LARGE_INTEGER qpc_now {};
                    QueryPerformanceCounter(&qpc_now);
                    const std::uint64_t now_us =
                        k_qpc_freq > 0 ? static_cast<std::uint64_t>(qpc_now.QuadPart) *
                                             1000000ull / static_cast<std::uint64_t>(k_qpc_freq)
                                       : 0ull;
                    const std::uint64_t now_frame = call_params.frame_index;
                    if (st->last_dispatch_us == 0)
                    {
                        sdk_in.frame_time_delta_ms = 16.7f; // 首帧兜底
                    }
                    else if (now_frame != st->last_frame_index)
                    {
                        const std::uint64_t delta_us =
                            now_us > st->last_dispatch_us ? now_us - st->last_dispatch_us : 0ull;
                        sdk_in.frame_time_delta_ms =
                            delta_us != 0 ? static_cast<float>(delta_us) / 1000.0f : 16.7f;
                    }
                    // 同帧多 dispatch：沿用上次 dt（时间步不变）
                    sdk_in.frame_time_delta_ms = std::clamp(sdk_in.frame_time_delta_ms, 1.0f, 100.0f);
                    if (st->last_dispatch_us == 0 || now_frame != st->last_frame_index)
                    {
                        st->last_dispatch_us = now_us;
                        st->last_frame_index = now_frame;
                    }
                    st->last_frame_tick = GetTickCount64();
                }

                // 一次性原生参数探测（诊断用）—— 已抽为独立函数，见上方
                // probe_native_params_once；纯诊断、不改状态。
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
                probe_native_params_once(context, call_params, color_tex, depth_tex, motion_tex);
#endif // !DX11FSRBRIDGE_RELEASE_RUNTIME

                // FSR2 输入纹理转储（诊断，默认关；Fsr2InputDump=1 才启用）。
                // **必须无条件调用**：热键/延时触发要在里面轮询，若先判"已启用"再调用，
                // 开关关闭时永远不会进入 ⇒ 热键永远武装不上。关闭时内部走一次原子读即返回。
                // 只在这里喂参数与纹理，读回由模块跨帧延迟完成——不在本 draw 内做 CPU 同步。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                // 声明上移到块外：下面 dispatch 之后的后置抓帧（on_dispatch_post）也要用同一个
                // 谓词，而它不在本块的 { } 内。三个使用点（声明 / pre / post）全在同一诊断宏内。
                bool dump_dx11on12 = false, dump_gpu_only = false;
                {
                    ffx12::interop_capabilities(dump_dx11on12, dump_gpu_only);
                    fsr2dump::FrameDesc dump_desc;
                    dump_desc.color = color_tex;
                    dump_desc.depth = depth_tex;
                    dump_desc.motion = motion_tex;
                    dump_desc.transparency = transparency_tex;
                    dump_desc.output = output_tex;
                    dump_desc.render_w = sdk_in.render_w;
                    dump_desc.render_h = sdk_in.render_h;
                    dump_desc.display_w = sdk_in.display_w;
                    dump_desc.display_h = sdk_in.display_h;
                    dump_desc.jitter_x = sdk_in.jitter_x;
                    dump_desc.jitter_y = sdk_in.jitter_y;
                    dump_desc.motion_scale_x = sdk_in.motion_scale_x;
                    dump_desc.motion_scale_y = sdk_in.motion_scale_y;
                    dump_desc.frame_time_delta_ms = sdk_in.frame_time_delta_ms;
                    dump_desc.use_reactive_mask = sdk_in.use_reactive_mask;
                    dump_desc.use_transparency_mask = sdk_in.use_transparency_mask;
                    dump_desc.enable_sharpening = sdk_in.enable_sharpening;
                    dump_desc.sharpness = sdk_in.sharpness;
                    dump_desc.reset = sdk_in.reset;
                    dump_desc.frame_index = call_params.frame_index;
                    dump_desc.instance = call_params.instance;
                    {
                        std::uint32_t dfc = 0, dfd = 0, dfm = 0, dfo = 0;
                        ffx12::input_formats(dfc, dfd, dfm, dfo);
                        dump_desc.fmt_color = dfc;
                        dump_desc.fmt_depth = dfd;
                        dump_desc.fmt_motion = dfm;
                        dump_desc.fmt_output = dfo;
                    }
                    fsr2dump::on_dispatch(context, dump_desc, !dump_dx11on12);
                }
                // 2026-12-18（NPC 名牌拖影取证）：单帧 ColorRT 写入抓录 + 热键轮询。
                // 与 fsr2dump 同源：在 dispatch 前调用，收尾落盘使用同一对 color/depth/motion/output。
                nameplate_probe::on_fsr_dispatch(color_tex, depth_tex, motion_tex, output_tex,
                                                 sdk_in.render_w, sdk_in.render_h,
                                                 sdk_in.display_w, sdk_in.display_h,
                                                 call_params.frame_index);
#endif

                // ---- P2 诊断 D5b：输入纹理归属别名检测（Ffx12SingleInstanceDiag=1）----
                // ⚠️ 判据本体（本批**补全口径**，不改行为）：只比较**两个裸指针**——
                //    `另一个实例上次派发记下的 (color,depth)` == `本 draw 现场绑定的 (color,depth)`。
                //    它**没有**活性/新鲜度条件：那条记录可以来自**早已停止派发**（甚至已被游戏
                //    销毁）的老实例 ⇒ 同一路视图在**场景/视图切换后重建实例**（新指针 + 复用输入
                //    纹理）也会命中。因此它**不能**单独作为"两路在共用同一份输入纹理"的证据。
                // 本批：把命中分成"另一实例**仍在派发**"（真·并发共用）与"只是一条**陈旧记录**"
                //   两类，并把两边的输入/输出指针、两条记录的时刻与归属路径一起打出来 ⇒
                //   一次实机即可判定"同键是哪个决策点造成的"。仍然只记录、不改行为。
                if (g_config.ffx12_single_instance_diag && st != nullptr)
                {
                    const std::uint64_t c_ptr = reinterpret_cast<std::uint64_t>(color_tex);
                    const std::uint64_t d_ptr = reinterpret_cast<std::uint64_t>(depth_tex);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    // 【仅诊断 · B123】"并发 / 陈旧分类"要读另一实例那条记录的时刻（只喂日志）。
                    const std::uint64_t alias_now = GetTickCount64();
#endif
                    for (std::size_t j = 0; j < sdk234_inst_count; ++j)
                    {
                        const Sdk234InstState &c = sdk234_insts[j];
                        if (c.instance == 0 || c.instance == match_inst || c.dbg_color == 0)
                            continue;
                        if (c.dbg_color == c_ptr && c.dbg_depth == d_ptr)
                        {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                            // 【仅诊断 · B123】"另一实例仍在派发"的两条证据：活性表口径 + 它的
                            // 上一条记录的时刻；判据本体在纯函数 `classify_input_alias` 里。
                            const bool other_live = p1_instance_is_live(c.instance);
                            const std::uint64_t other_age = c.acc_in_tick != 0 && alias_now >= c.acc_in_tick
                                ? alias_now - c.acc_in_tick : 0;
                            fsr2_family_takeover::InputAliasFacts alias_facts {};
                            alias_facts.current_color = c_ptr;
                            alias_facts.current_depth = d_ptr;
                            alias_facts.other_color = c.dbg_color;
                            alias_facts.other_depth = c.dbg_depth;
                            alias_facts.other_record_tick = c.acc_in_tick;
                            alias_facts.now_ms = alias_now;
                            alias_facts.recent_ms = k_input_alias_recent_ms;
                            alias_facts.other_currently_live = other_live;
                            const fsr2_family_takeover::InputAliasKind kind =
                                fsr2_family_takeover::classify_input_alias(alias_facts);
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（并发/陈旧分类 —— 只喂日志）
                            static std::atomic_uint64_t sdk234_alias_count { 0 };
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                            static std::atomic_uint64_t sdk234_alias_concurrent { 0 };
                            static std::atomic_uint64_t sdk234_alias_stale { 0 };
#endif
                            const std::uint64_t ac =
                                sdk234_alias_count.fetch_add(1, std::memory_order_relaxed) + 1;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                            if (kind == fsr2_family_takeover::InputAliasKind::Concurrent)
                                sdk234_alias_concurrent.fetch_add(1, std::memory_order_relaxed);
                            else
                                sdk234_alias_stale.fetch_add(1, std::memory_order_relaxed);
#endif
                            if (ac <= 16 || ac % 128 == 0)
                            {
                                // 【仅诊断 · B123】这一行的增强字段（发布构建里两段都是空串
                                //   ⇒ `ffx12_input_alias` 该行与 2.3 基线逐字相同）：
                                //   · `kind=` —— 真·并发共用 vs 陈旧记录/指针复用；
                                //   · 另一实例的记录年龄/活性/自身输入键与归属路径。
                                // ⚠️ `#if` 不能写在 LOG_INFO 的实参表里（C2121）⇒ 先在门控外拼串。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                                const std::string alias_kind_field = " kind=" + std::string(
                                    kind == fsr2_family_takeover::InputAliasKind::Concurrent
                                        ? "concurrent" : "stale_record");
                                const std::string alias_tail_fields =
                                    " other_age_ms=" + std::to_string(other_age) +
                                    " other_live=" + std::to_string(other_live ? 1 : 0) +
                                    " other_in=" + hex64(c.acc_in_color) + "/" + hex64(c.acc_in_depth) +
                                    "/" + hex64(c.acc_in_motion) + "/" + hex64(c.acc_in_out) +
                                    " other_path=" + std::to_string(c.acc_in_match_path) +
                                    " other_slots=" + std::to_string((c.acc_in_slots >> 24) & 0xFFu) + "/" +
                                    std::to_string((c.acc_in_slots >> 16) & 0xFFu) + "/" +
                                    std::to_string((c.acc_in_slots >> 8) & 0xFFu) + "/" +
                                    std::to_string(c.acc_in_slots & 0xFFu) +
                                    " conc_total=" + std::to_string(
                                        sdk234_alias_concurrent.load(std::memory_order_relaxed)) +
                                    " stale_total=" + std::to_string(
                                        sdk234_alias_stale.load(std::memory_order_relaxed)) +
                                    " cur_path=" + std::to_string(match_path);
#else
                                const std::string alias_kind_field;
                                const std::string alias_tail_fields;
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（kind= / other_* / conc_total / stale_total —— 只喂日志）
                                LOG_INFO(blog::cat::upscale, "ffx12_input_alias count=" +
                                    std::to_string(ac) + alias_kind_field +
                                    " inst=" + hex64(match_inst & 0xFFFFFFFFull) +
                                    " other=" + hex64(c.instance & 0xFFFFFFFFull) +
                                    " color=" + hex64(c_ptr) + " depth=" + hex64(d_ptr) +
                                    " match_path=" + std::to_string(match_path) +
                                    " token_cands=" + std::to_string(match_token_candidates) +
                                    alias_tail_fields +
                                    " frame=" + std::to_string(call_params.frame_index));
                            }
                            break;
                        }
                    }
                    st->dbg_color = c_ptr;
                    st->dbg_depth = d_ptr;
                }

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                // ---- Stage 2 观测（2026-11-28）：输出目标的 desc / 来源 / 双缓冲（只喂日志）----
                // 为什么先 exchange 再取 desc：GetDesc 是 COM 调用，不能每帧都做 —— 这行每进程一条。
                // created=1 ⇒ 这个指针在本进程「大尺寸 RT 登记表」里，说明它由 CreateTexture2D 创建
                //   （CreateTexture2D 之外的来源，如 swapchain GetBuffer / 转译层自建，都不会进表）。
                if (output_tex != nullptr && !g_zc_out_desc_logged.exchange(true, std::memory_order_relaxed))
                {
                    D3D11_TEXTURE2D_DESC out_desc {};
                    output_tex->GetDesc(&out_desc);
                    ZcOutRegSnapshot reg {};
                    const bool created = zc_out_lookup(reinterpret_cast<std::uintptr_t>(output_tex), reg);
                    // reg_* 只在 created=1 时出现：它们来自**创建时**登记的那份 desc，与上面的实时 GetDesc
                    // 相互独立 ⇒ 两处 bind/misc 一致即可证明「这条登记就是这张纹理」，而不是地址复用撞上的旧条目。
                    std::string reg_fields;
                    if (created)
                        reg_fields = " reg_fmt=" + std::to_string(reg.fmt) +
                            " reg_size=" + std::to_string(reg.width) + "x" + std::to_string(reg.height) +
                            " reg_bind=" + hex64(reg.bind) +
                            " reg_misc=" + hex64(reg.misc) +
                            " reg_usage=" + std::to_string(reg.usage) +
                            " reg_cpu=" + hex64(reg.cpu);
                    LOG_INFO(blog::cat::upscale, std::string("zc_out_desc ptr=") +
                        hex64(reinterpret_cast<std::uintptr_t>(output_tex)) +
                        " created=" + (created ? "1" : "0") +
                        " fmt=" + format_string(out_desc.Format) +
                        " size=" + std::to_string(out_desc.Width) + "x" + std::to_string(out_desc.Height) +
                        " bind=" + hex64(out_desc.BindFlags) +
                        " misc=" + hex64(out_desc.MiscFlags) +
                        " usage=" + std::to_string(static_cast<std::uint32_t>(out_desc.Usage)) +
                        " cpu=" + hex64(out_desc.CPUAccessFlags) +
                        " mips=" + std::to_string(out_desc.MipLevels) +
                        " array=" + std::to_string(out_desc.ArraySize) +
                        " samples=" + std::to_string(out_desc.SampleDesc.Count) +
                        reg_fields);
                }
                // 窗口统计：window= 是**窗口长度**、distinct= 是本窗口内不同输出指针数、total_dispatch= 累计（§五.6）。
                zc_out_note_window(output_tex);
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（zc_out_desc / zc_out_ptr_set —— 只喂日志）
                // 2026-12-18（NPC 名牌分流）：登记本帧 FSR 输入 color_tex，并取走本帧已分流写入的 OverlayRT token。
                if (g_config.nameplate_overlay_split)
                {
                    nameplate_overlay::note_fsr_color_texture(color_tex, sdk_in.render_w, sdk_in.render_h,
                                                             sdk_in.display_w, sdk_in.display_h);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    nameplate_overlay::poll_diag_toggle_hotkey();
#endif
                    sdk_in.overlay_token = nameplate_overlay::take_pending_token(color_tex);
                }
                // 2026-12-20（NGX Reflex Phase 1）：在 NGX 超分提交前发 PCL 标记 0/1/2。
                // Phase 1 尚无游戏 simulation 钩子，此处以 upscale 提交点近似 SIMULATION_START/END 与
                // RENDERSUBMIT_START；未激活时 on_upscale_submit 仅一次原子读早退。
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
                if (ffx12::backend() == ffx12::BackendKind::Ngx)
                    ngx_reflex::on_upscale_submit();
#endif
                // 2026-12-20（Phase 1/2A 延迟等待）：必须在 ffx12::dispatch 之前完成上帧 D3D12 Wait(v2)，
                // 确保共享 Depth/MV 与 BackBuffer 在本帧写入前已空闲（未启用代理时仅一次空指针原子读）。
                d3d12_proxy::notify_midframe_before_backbuffer_write();
                if (ffx12::dispatch(sdk_in, context, call_params.instance))
                {
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
                    // 2026-12-20（Stage B，NGX DLSS-G Phase 1）：超分提交成功后锁外通知 NgxDlssG
                    // （Task 2 内部同帧去重；未激活时仅一次原子读早退）。
                    ngx_dlssg::on_upscale_submit(&sdk_in, context);
#endif
                    // ---- 【功能 · B124】① 记下本路**自己的** color 采样来源 ----
                    // ⚠️ 这一行**不是诊断**：它是 B124 归属修法的"输入归属证据"
                    //   （路径 2 的候选选择与多义拒绝的豁免判据 `claim_input_owned` 都读它）
                    //   ⇒ 发布构建必须保留。口径：只在**派发成功**时更新（"上次派发用的那张"
                    //   才有归属含义）。
                    st->acc_in_color = reinterpret_cast<std::uint64_t>(color_tex);
                    sampler_mip_bias::on_resolution(
                        sdk_in.render_w, sdk_in.render_h, sdk_in.display_w, sdk_in.display_h);
                    // ---- 零拷贝可观测性（2026-11-28）：首次**真的**走零拷贝时留一行 ----
                    // 为什么放在采样块之外：采样行是限频的（`count <= 8 || count % 1024`），首次
                    //   命中完全可能落在没有采样的帧上。这行每进程只打一次，不构成热路径噪声。
                    // 闸门为什么这样写：`zero_copy_last_in() && !load(relaxed)` 让**尚未首次命中**的
                    //   帧只付一次 relaxed 载入（第一次命中后就更是只付这一次载入），**不做 RMW**；
                    //   真正第一次命中时才执行一次 exchange。若改成无条件 exchange，则每帧都要付一次
                    //   原子 RMW，而且「首帧未命中」时就把一次性闸门烧掉、之后真命中反而一条都不打。
                    // mark_of_input=0 表示输入纹理指针不在标记表里（异常：说明注入的那张不是实际被读
                    //   的那张，或表满/并发写丢了记录），需要查；正常应在 1..k_zc_max_textures。
                    if (ffx12::zero_copy_last_in() &&
                        !g_zc_first_hit_logged.load(std::memory_order_relaxed))
                    {
                        if (!g_zc_first_hit_logged.exchange(true, std::memory_order_relaxed))
                        {
                            LOG_INFO(blog::cat::core, "zc_first_hit mark_of_input=" +
                                std::to_string(zc_mark_index_of(color_tex)) +
                                " marked_total=" + std::to_string(g_zc_marked.load(std::memory_order_relaxed)) +
                                " reserved_now=" + std::to_string(g_zc_reserved.load(std::memory_order_relaxed)) +
                                " reserved_bytes_now=" +
                                std::to_string(g_zc_reserved_bytes.load(std::memory_order_relaxed)) +
                                " limit_textures=" + std::to_string(k_zc_max_textures) +
                                " limit_bytes=" + std::to_string(k_zc_max_bytes));
                        }
                    }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    // 【仅诊断 · B123】① 进了 dispatch + 记下本路其余的输入/输出资源键、
                    // 归属路径与槽位（供 `ffx12_accum_dest` 对账行与别名分类使用）。
                    // 只记字段，不改任何决策。
                    ++st->acc_dispatch;
                    st->acc_in_depth = reinterpret_cast<std::uint64_t>(depth_tex);
                    st->acc_in_motion = reinterpret_cast<std::uint64_t>(motion_tex);
                    st->acc_in_out = draw_out_ptr;
                    st->acc_in_tick = GetTickCount64();
                    st->acc_in_frame = call_params.frame_index;
                    st->acc_in_match_path = match_path;
                    st->acc_in_slots = (color_slot & 0xFFu) | ((depth_slot & 0xFFu) << 8) |
                        ((motion_slot & 0xFFu) << 16) | ((output_slot & 0xFFu) << 24);
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（去向计数 + 输入/输出键 + 归属路径/槽位 —— 只喂日志）
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    // ---- 【仅诊断 · B124 验收探针】凭**输入归属**被认下的派发 ----
                    // 语义：这次认领是 match_path==2（仅 token）、输出**不属于**本实例已记过的
                    //   缓冲，但它采样的 color 就是我们自己的 ⇒ 这正是"接管者写自己第二个输出
                    //   缓冲"的那一帧。允许它派发 ⇒ `out_b` 被学会 ⇒ 之后同一路的 draw 都走
                    //   路径 1（输出归属）⇒ `pass_refuse` 回到 ~0。
                    // 判据（实机）：本行只在切换/首帧出现几次，**稳态下不再增长**；
                    //   同时 `ffx12_accum_dest` 的 disp 应持续增长、pass_refuse 应 ≈0。
                    // ⚠️ 只门控**日志输出**：`claim_input_owned` 的判定与它的消费者（豁免判据）
                    //   是功能，留在门外。
                    if (g_config.ffx12_single_instance_diag && claim_input_owned)
                    {
                        static std::atomic_uint64_t sdk234_input_owned_count { 0 };
                        const std::uint64_t ioc =
                            sdk234_input_owned_count.fetch_add(1, std::memory_order_relaxed) + 1;
                        if (ioc <= 16 || ioc % 256 == 0)
                        {
                            LOG_INFO(blog::cat::upscale, "ffx12_input_own count=" + std::to_string(ioc) +
                                " inst=" + hex64(match_inst & 0xFFFFFFFFull) +
                                " out=" + hex64(draw_out_ptr) +
                                " color=" + hex64(reinterpret_cast<std::uint64_t>(color_tex)) +
                                " gen=" + std::to_string(call_gen) +
                                " frame=" + std::to_string(call_params.frame_index) +
                                " action=dispatch_input_owned");
                        }
                    }
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（ffx12_input_own —— 只喂日志）
                    // 仅成功输出后才消费 generation；失败不得让下一次重试拿到旧 history。
                    st->last_gen = call_gen;
                    st->last_dispatched_frame = call_params.frame_index;
                    st->last_dispatched_frame_gen = call_gen;
                    st->reset_next = false;
                    if (!il2cpp_callsite::consume_render_token_for(match_inst, call_gen))
                    {
                        LOG_DEBUG(blog::cat::upscale, "ffx12_token_consume_miss inst=" +
                            hex64(match_inst & 0xFFFFFFFFull) +
                            " gen=" + std::to_string(call_gen));
                    }
                    const std::uint64_t dcount =
                        sdk234_dispatch_count.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (dcount <= 8 || dcount % 1024 == 0)
                    {
                        LOG_INFO(blog::cat::upscale, "ffx12_result rc=DISPATCH_OK" +
                            std::string(" gen=") + std::to_string(call_gen) +
                            " inst=" + hex64(match_inst & 0xFFFFFFFFull) +
                            " frame=" + std::to_string(call_params.frame_index) +
                            " reset=" + std::to_string(sdk_in.reset ? 1 : 0) +
                            " ffx_rc=" + std::to_string(ffx12::last_ffx_dispatch_return_code()) +
                            " in=" + hex64(reinterpret_cast<std::uint64_t>(color_tex)) + "/" +
                            hex64(reinterpret_cast<std::uint64_t>(depth_tex)) + "/" +
                            hex64(reinterpret_cast<std::uint64_t>(motion_tex)) +
                            " out=" + hex64(draw_out_ptr));
                    }
                    // 2026-11-23（运行期会话汇总 · 二次定位）：原先挂在 `hooked_present`，但实测
                    //   26/26 份日志 `present frame=` 为 0、且每份都有 d3d11 create 导入扫描失败的告警
                    //   ⇒ 本游戏的注入方式下 Present 钩子从不安装，那条路径是死代码。
                    //   FSR2 dispatch 成功路径每帧都在跑（`ffx12_result` 稳定输出可证），故心跳落在这里。
                    //   为什么先看 `dcount` 再取时钟：避免每帧都调 GetTickCount64；1024 次才碰一次时钟。
                    //   `hooked_present` 里的同款输出已删 —— 否则在能挂上 Present 的环境里会重复打两行。
                    //   口径（AGENTS.md §五.6，逐项自明；不要按「这些全是累计值」读）：
                    //     *_total      —— 进程内**累计**计数，从不重置，不是窗口值、也不是速率；
                    //     saw_*_sticky —— **粘性布尔**（一度见过，之后恒为真），不是计数；
                    //     dispatch_total —— 本 TU 的 FFX2 dispatch 成功**累计**次数（即 dcount）；
                    //     period_s=30  —— **名义下限**：只在 dcount 命中 1024 倍数时评估一次，
                    //                     dispatch 慢或本局从未跑满 1024 次时实际间隔更长/不出；
                    //                     首条只要 uptime ≥ 30 s 且命中倍数即发 ⇒ 它**不是**实测秒数；
                    //     has_obs=0    —— 本会话尚未观测过 jitter 钩子；此时 last_value **无意义**（填 0）。
                    //                     `calls_total=0` 是同一件事的一侧：jitter 观测点从未被调用
                    //                     （与「钩子没装上」是两回事，后者看 `transparent_jitter_installed` 行）；
                    //     last_value   —— 最近一次观测到的**原始值**（uint8_t 原始字节，通常 0/1）。
                    //   ⚠️ 帧号字段已省略：本游戏 Present 钩子不安装 ⇒ `g_state.frame_index` 恒 0，
                    //     给出帧号只会误导（原 last_obs_frame / present_frame 已删）。
                    //   读值顺序：计数与粘性布尔**先**取，last_observation() **最后**取 —— 反过来会打出
                    //     calls_total=1 却 has_obs=0 的自相矛盾行（先读的那批早于观测点）。
                    //   ⚠️ 字段**非原子快照**：各字段是逐条 relaxed 读，极端竞态下一次 setter 调用可能落在
                    //     两次读之间 ⇒ 罕见地出现 calls_total=0 而 saw_true_sticky=1（或 overridden > calls）。
                    //     这个窗口可接受：纳秒级、每个字段在其读取瞬间都为真、下一条行自纠 —— **不要当 bug 查**。
                    static std::atomic_uint64_t last_jitter_heartbeat_tick { 0 };
                    if (transparent_jitter::active() && (dcount & 1024ull - 1ull) == 0)
                    {
                        const ULONGLONG heartbeat_now = GetTickCount64();
                        std::uint64_t last_hb = last_jitter_heartbeat_tick.load(std::memory_order_relaxed);
                        if (heartbeat_now - last_hb >= 30000 &&
                            last_jitter_heartbeat_tick.compare_exchange_strong(
                                last_hb, heartbeat_now, std::memory_order_relaxed))
                        {
                            const std::uint64_t calls_total_now = transparent_jitter::observed_count();
                            const std::uint64_t overridden_total_now = transparent_jitter::overridden_count();
                            const bool saw_false_sticky_now = transparent_jitter::saw_false();
                            const bool saw_true_sticky_now = transparent_jitter::saw_true();
                            std::uint8_t last_value = 0;
                            // camera / frame 两个出参都不取（传 nullptr）：本行不输出它们，取了就是「取了不用」。
                            const bool has_obs =
                                transparent_jitter::last_observation(&last_value, nullptr, nullptr);
                            // 最坏长度实算 216 字符 = **217 字节含 NUL**（3 个 %llu 各取 u64 满 20 位 = 60，
                            // last_value 取 uint8_t 满值 255 记 3 位，其余 3 个 %d 各 1 位）⇒ 320 余 103。
                            // 截断是**静默**的（snprintf 只返回应写长度，日志照常输出半行），故不留这个风险。
                            char heartbeat_buf[320] {};
                            std::snprintf(heartbeat_buf, sizeof(heartbeat_buf),
                                "transparent_jitter_stats periodic=1 period_s=30"
                                " calls_total=%llu overridden_total=%llu saw_false_sticky=%d"
                                " saw_true_sticky=%d has_obs=%d last_value=%d dispatch_total=%llu",
                                static_cast<unsigned long long>(calls_total_now),
                                static_cast<unsigned long long>(overridden_total_now),
                                saw_false_sticky_now ? 1 : 0,
                                saw_true_sticky_now ? 1 : 0,
                                has_obs ? 1 : 0,
                                static_cast<int>(has_obs ? last_value : 0),
                                static_cast<unsigned long long>(dcount));
                            LOG_INFO(blog::cat::probe, std::string(heartbeat_buf));
                            // 2026-12-23（DLSS-G 相机钩子去锁与易失寄存器保存）：同 30s 周期观测相机钩子调用频次与原生读取异常。
                            LOG_INFO(blog::cat::probe,
                                "dlssg_camera_hook_stats camera_calls=" +
                                    std::to_string(il2cpp_callsite::camera_call_count()) +
                                    " render_calls=" +
                                    std::to_string(il2cpp_callsite::render_call_count()) +
                                    " native_faults=" +
                                    std::to_string(il2cpp_callsite::native_camera_fault_count()));
                        }
                    }
                    // 首次成功时上报实际 FSR 版本（含降级结果）
                    {
                        static std::atomic_bool focus_logged { false };
                        if (!focus_logged.exchange(true, std::memory_order_relaxed))
                            log_focus_block("OK"); // 首次接管成功：显卡/SDK/FSR版本 焦点框
                    }
                    if (dcount == 1)
                    {
                        std::uint64_t d11_luid = 0, d12_luid = 0;
                        ffx12::adapter_luids(d11_luid, d12_luid);
                        LOG_DEBUG(blog::cat::upscale, "ffx12_adapter d11_luid=" + hex64(d11_luid) +
                            " d12_luid=" + hex64(d12_luid) +
                            " match=" + std::to_string(d11_luid == d12_luid ? 1 : 0) +
                            " (DX11 render + D3D12 FSR2 共享纹理互操作，无 swapchain 转译)");
                    }
                    // 2026-12-23（超分后端 P0 契约校验）：一次性超分审计 INFO 日志，只在首次派发或 context 重建次数变化时打 1~2 行，
                    // 零热路径开销；用于实机确认真实输入格式映射、create/dispatch 色彩标志、相机/曝光与 SDK 自检消息。
                    {
                        static std::atomic_uint64_t last_audit_recreates { ~0ull };
                        bool dbg_reset_audit = false;
                        std::uint64_t dbg_recreates_audit = 0;
                        ffx12::debug_state(dbg_reset_audit, dbg_recreates_audit);
                        if (dcount == 1 || last_audit_recreates.load(std::memory_order_relaxed) != dbg_recreates_audit)
                        {
                            last_audit_recreates.store(dbg_recreates_audit, std::memory_order_relaxed);
                            std::uint32_t f_color = 0, f_depth = 0, f_motion = 0, f_output = 0;
                            ffx12::input_formats(f_color, f_depth, f_motion, f_output);
                            std::uint32_t enc_color = 0, enc_output = 0;
                            ffx12::encoded_formats(enc_color, enc_output);
                            const std::uint32_t disp_flags = ffx12::last_dispatch_flags();
                            std::wstring sdk_msgs;
                            ffx12::get_sdk_messages(sdk_msgs);
                            LOG_INFO(blog::cat::upscale, "ffx12_upscale_audit count=" + std::to_string(dcount) +
                                " inst=" + hex64(match_inst & 0xFFFFFFFFull) +
                                " recreates=" + std::to_string(dbg_recreates_audit) +
                                " render=" + std::to_string(sdk_in.render_w) + "x" + std::to_string(sdk_in.render_h) +
                                " display=" + std::to_string(sdk_in.display_w) + "x" + std::to_string(sdk_in.display_h) +
                                " create_flags=" + ffx12::create_flags_hex() + "(" + ffx12::create_flags_text() + ")" +
                                " dispatch_flags=" + hex64(disp_flags) +
                                " color_fmt=" + std::to_string(f_color) + "->" + std::to_string(enc_color) +
                                " out_fmt=" + std::to_string(f_output) + "->" + std::to_string(enc_output) +
                                " depth_fmt=" + std::to_string(f_depth) +
                                " mv_fmt=" + std::to_string(f_motion) +
                                " pq_active=" + std::to_string(ffx12::pq_chain_active() ? 1 : 0) +
                                " nonlin_cfg=" + std::to_string(g_config.ffx12_non_linear ? 1 : 0) +
                                " hdr_cfg=" + std::to_string(g_config.ffx12_hdr_input ? 1 : 0) +
                                " autoexp_cfg=" + std::to_string(g_config.ffx12_auto_exposure ? 1 : 0) +
                                " near=" + std::to_string(sdk_in.camera_near) +
                                " far=" + std::to_string(sdk_in.camera_far) +
                                " fov=" + std::to_string(sdk_in.camera_fov_vertical) +
                                " mvscale=" + std::to_string(sdk_in.motion_scale_x) + "," + std::to_string(sdk_in.motion_scale_y) +
                                " vf=" + std::to_string(g_config.ffx12_velocity_factor) +
                                " reactive=" + std::to_string(sdk_in.use_reactive_mask ? 1 : 0) +
                                " sdk_msgs=" + (sdk_msgs.empty() ? std::string("none") : narrow(sdk_msgs)));
                        }
                        // 2026-12-23（超分 P1）：首次观测到超分输入 MV 去量化激活时打印一行 INFO（零热路径开销）。
                        static std::atomic_bool upscale_mv_dequant_logged { false };
                        if (!upscale_mv_dequant_logged.load(std::memory_order_relaxed) &&
                            ffx12::upscale_mv_dequant_active())
                        {
                            upscale_mv_dequant_logged.store(true, std::memory_order_relaxed);
                            LOG_INFO(blog::cat::upscale, "ffx12_upscale_mv_dequant active=1 src=" +
                                std::string(ffx12::upscale_mv_dequant_src()) +
                                " mode=" + std::string(ffx12::upscale_mv_dequant_mode()) +
                                " count=" + std::to_string(dcount));
                        }
                    }
                    // 2026-12-23（超分后端 P0 契约校验）：前 8 帧抖动与投影矩阵对照取证（8 帧后仅一次分支预测，零开销）。
                    if (dcount <= 8)
                    {
                        float proj[16] {};
                        std::uint64_t proj_cam = 0;
                        const std::size_t proj_count = il2cpp_callsite::projection_matrix(
                            proj, std::size(proj), &proj_cam);
                        LOG_INFO(blog::cat::upscale, "ffx12_jitter_audit n=" + std::to_string(dcount) +
                            " frame=" + std::to_string(call_params.frame_index) +
                            " jm=" + std::to_string(g_config.ffx12_jitter_mode) +
                            " raw=" + std::to_string(jit_src_x) + "," + std::to_string(jit_src_y) +
                            " disp=" + std::to_string(sdk_in.jitter_x) + "," + std::to_string(sdk_in.jitter_y) +
                            " render=" + std::to_string(sdk_in.render_w) + "x" + std::to_string(sdk_in.render_h) +
                            " proj_n=" + std::to_string(proj_count) +
                            " p2=" + std::to_string(proj[2]) +
                            " p6=" + std::to_string(proj[6]) +
                            " p8=" + std::to_string(proj[8]) +
                            " p9=" + std::to_string(proj[9]));
                    }
                    if (dcount == 1 || dcount % 15 == 0)
                    {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                        update_osd_sdk234(dcount, sdk_in.render_w, sdk_in.render_h,
                                          sdk_in.display_w, sdk_in.display_h);
#endif
                    }
                    if ((dcount == 1 || dcount % 1024 == 0) &&
                        BLOG_ENABLED(blog::Level::Debug, blog::cat::upscale))
                    {
                        std::wstring sdk_msgs;
                        ffx12::get_sdk_messages(sdk_msgs);
                        HMODULE amdxc = GetModuleHandleW(L"amdxc64.dll");
                        LOG_DEBUG(blog::cat::upscale, "ffx12_path count=" + std::to_string(dcount) +
                            " version=" + ffx12::selected_version_name() +
                            " chain=" + (ffx12::pq_chain_active() ? std::string("pq_decode->ffx_dispatch->pq_encode") : std::string("direct->ffx_dispatch")) +
                            " out=" + hex64(reinterpret_cast<std::uint64_t>(output_tex)) +
                            " render=" + std::to_string(sdk_in.render_w) + "x" +
                            std::to_string(sdk_in.render_h) +
                            " display=" + std::to_string(sdk_in.display_w) + "x" +
                            std::to_string(sdk_in.display_h) +
                            " flags=" + ffx12::create_flags_hex() + "(" + ffx12::create_flags_text() + ")" +
                            " amdxc64=" + (amdxc != nullptr ? std::string("loaded") : std::string("missing")) +
                            " sdk_msgs=" + (sdk_msgs.empty() ? std::string("none") : narrow(sdk_msgs)));
                    }
                    if (dcount == 1 || dcount % 1024 == 0)
                    {
                        bool on12 = false, gpu_only = false;
                        ffx12::interop_capabilities(on12, gpu_only);
                        LOG_DEBUG(blog::cat::upscale, "ffx12_transport count=" + std::to_string(dcount) +
                            " on12_device=" + std::to_string(on12 ? 1 : 0) +
                            " gpu_only=" + std::to_string(gpu_only ? 1 : 0) +
                            " gpu_interop_ready=" +
                            std::to_string(ffx12::gpu_interop_ready() ? 1 : 0));
                    }
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
                    if (dcount == 1 || dcount % 1024 == 0)
                    {
                        float dp[16] {};
                        ffx12::debug_pixels(dp);
                        LOG_DEBUG(blog::cat::upscale, "ffx12_pipeline count=" + std::to_string(dcount) +
                            " pqdec=" + std::to_string(dp[0]) + "," + std::to_string(dp[1]) + "," + std::to_string(dp[2]) +
                            " ffxout=" + std::to_string(dp[4]) + "," + std::to_string(dp[5]) + "," + std::to_string(dp[6]) +
                            " pqenc=" + std::to_string(dp[8]) + "," + std::to_string(dp[9]) + "," + std::to_string(dp[10]) +
                            " mvdec=" + std::to_string(dp[12]) + "," + std::to_string(dp[13]) +
                            " (pqdec=PQ解码输出; ffxout=ffxDispatch输出; pqenc=PQ编码输出; mvdec=motion解码)");
                    }
#endif
                    // ⚠️ 诊断采样会**阻塞渲染线程**：append_tex_samples 内部做
                    //   CopySubresourceRegion → Flush() → Map(READ)
                    // 同步等待 GPU 画完，期间 GPU 空转（典型的"CPU 卡住、GPU 闲着"）。
                    // 此前它无条件运行（每 1024 次 dispatch 触发两次），是正式版里
                    // 唯一持续存在的 GPU 同步点。改为由 Ffx12ReadbackProbes 显式开启，
                    // 默认关；排查画面问题时再打开。
                    if (g_config.ffx12_readback_probes && (dcount == 1 || dcount % 1024 == 0))
                    {
                        // 读回 ffx12 后端输出与游戏 rtv1 的 5 点采样：
                        // 判断后端是否有画面内容（四角+中央），定位"空转"还是"显示链未用"
                        std::string bd = "backend";
                        append_tex_samples(bd, "", ffx12::debug_output_texture(), context);
                        std::string r1 = "rtv1";
                        append_tex_samples(r1, "", output_tex, context);
                        LOG_DEBUG(blog::cat::upscale, "ffx12_backend_samples count=" + std::to_string(dcount) + bd);
                        LOG_DEBUG(blog::cat::upscale, "ffx12_rtv1_samples count=" + std::to_string(dcount) + r1);
                    }
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
                    if (dcount == 1 || dcount % 1024 == 0)
                    {
                        // E1+链中点：D3D12 自有输出 5 点 + 链中点二分（金丝雀/解码/派发）。
                        // enc p0=左上（mark=1 时应红 0x3FF00000/0xFF0000）；motion_cvt 非 0=执行正常；
                        // color_linear 非 0=解码+共享输入读正常；output_linear 非 0=ffxDispatch 正常。
                        std::uint32_t os_raw[5] {};
                        std::uint32_t os_w = 0, os_h = 0;
                        bool os_valid = false;
                        ffx12::get_output_samples(os_raw, os_w, os_h, os_valid);
                        ffx12::ChainSampleData cs {};
                        ffx12::get_chain_samples(cs);
                        LOG_DEBUG(blog::cat::upscale, "ffx12_out_samples count=" + std::to_string(dcount) +
                            " enc_valid=" + std::to_string(os_valid ? 1 : 0) +
                            " dims=" + std::to_string(os_w) + "x" + std::to_string(os_h) +
                            " enc_p0=" + hex64(os_raw[0]) + " p1=" + hex64(os_raw[1]) +
                            " p2=" + hex64(os_raw[2]) + " p3=" + hex64(os_raw[3]) +
                            " p4=" + hex64(os_raw[4]) +
                            " canary=" + hex64(cs.canary) +
                            " co=" + hex64(cs.color_own) +
                            " dz=" + std::to_string(cs.depth_own) +
                            " mo=" + hex64(cs.motion_own) +
                            " mv_cvt=" + std::to_string(cs.motion_cvt[0]) + "," +
                            std::to_string(cs.motion_cvt[1]) +
                            " cl=" + std::to_string(cs.color_linear[0]) + "," +
                            std::to_string(cs.color_linear[1]) + "," +
                            std::to_string(cs.color_linear[2]) +
                            " ol=" + std::to_string(cs.output_linear[0]) + "," +
                            std::to_string(cs.output_linear[1]) + "," +
                            std::to_string(cs.output_linear[2]) +
                            " (canary=执行+UAV+readback全通; co/dz/mo=自有输入送达; mv_cvt=运动解码; cl=PQ解码; ol=ffxDispatch; enc=PQ编码)");
                    }
#endif
                    if (il2cpp_callsite::active() && call_params.context != 0)
                    {
                        // 2026-08-26：游戏 FSR2 上下文结构体转储（零补丁，SEH 保护）。
                        // 前 32 个 float 实测全零（相机常量在更深偏移）→ 转储 128 个 float（512B）；
                        // 只记录一次（首捕），避免每帧刷屏。
                        static std::atomic_bool ctx_logged { false };
                        if (!ctx_logged.exchange(true, std::memory_order_relaxed))
                        {
                            float ctx_f[128] {};
                            const std::size_t ctx_n =
                                read_game_floats_seh(call_params.context, ctx_f, 128);
                            std::string ctx_line = "ffx12_context ptr=" +
                                hex64(call_params.context) + " n=" + std::to_string(ctx_n);
                            for (std::size_t ci = 0; ci < ctx_n; ++ci)
                                ctx_line += " " + std::to_string(ctx_f[ci]);
                            LOG_INFO(blog::cat::upscale, ctx_line);
                        }
                    }
                    if ((dcount <= 8 || dcount % 1024 == 0) &&
                        BLOG_ENABLED(blog::Level::Debug, blog::cat::upscale))
                    {
                        std::uint32_t f_color = 0, f_depth = 0, f_motion = 0, f_output = 0;
                        ffx12::input_formats(f_color, f_depth, f_motion, f_output);
                        // 2026-12-04（§36）：backend=ngx 时这四个值恒为 g_input_*_fmt 的**初值镜像** —— 写点只有
                        //   Ffx12Backend::ensure_pool() 与 dispatch_gpu_shared() 两处，而两者都在 ffx12::dispatch 的
                        //   ngx 分流早退之后 ⇒ 直接打出来会被读成「游戏这一帧给的真实格式」，进而被当成扩深度格式
                        //   映射表的样本。这里改打 -/-/-/- 并标注 fmt_src=init_mirror；真实输入格式只看 ngx_in 的 fmt=（3 槽；output 无观测源）。
                        const bool ngx_backend = ffx12::backend() == ffx12::BackendKind::Ngx;
                        const std::string fmt_field =
                            ngx_backend ? " fmt=-/-/-/- fmt_src=init_mirror"
                                        : " fmt=" + std::to_string(f_color) + "/" + std::to_string(f_depth) + "/" +
                                              std::to_string(f_motion) + "/" + std::to_string(f_output);
                        bool dbg_reset = false;
                        std::uint64_t dbg_recreates = 0;
                        ffx12::debug_state(dbg_reset, dbg_recreates);
                        LOG_DEBUG(blog::cat::upscale, "ffx12_dispatch count=" + std::to_string(dcount) +
                            " inst=" + hex64(call_params.instance & 0xFFFFFFFFull) +
                            " render=" + std::to_string(sdk_in.render_w) + "x" +
                            std::to_string(sdk_in.render_h) +
                            " output=" + std::to_string(sdk_in.display_w) + "x" +
                            std::to_string(sdk_in.display_h) +
                            " jitter_px=" + std::to_string(sdk_in.jitter_x) + "," +
                            std::to_string(sdk_in.jitter_y) +
                            " jm=" + std::to_string(g_config.ffx12_jitter_mode) +
                            " jdelay=" + std::to_string(g_config.ffx12_jitter_delay ? 1 : 0) +
                            " jit_src=" + jit_src_name +
                            " frame=" + std::to_string(call_params.frame_index) +
                            " mvscale=" + std::to_string(sdk_in.motion_scale_x) + "," +
                            std::to_string(sdk_in.motion_scale_y) +
                            " mvfactor=" + std::to_string(g_config.ffx12_motion_scale) +
                            " slots=" + std::to_string(color_slot) + "/" +
                            std::to_string(depth_slot) + "/" + std::to_string(motion_slot) +
                            "/" + std::to_string(output_slot) +
                            fmt_field +
                            " reset=" + std::to_string(dbg_reset ? 1 : 0) +
                            " recreates=" + std::to_string(dbg_recreates) +
                            " depth_inv=" + std::to_string(g_config.ffx12_depth_inverted ? 1 : 0) +
                            // mv_decode 区分"配置值"与"是否真正接线"：该开关此前是**空开关**
                            // （g_decode_motion 除赋值外无读取点，平方解码无条件执行），
                            // 日志只打 0/1，看起来像在生效。
                            " mv_decode=" + std::to_string(g_config.ffx12_decode_motion ? 1 : 0) +
                            " mv_decode_wired=" + std::to_string(ffx12::decode_motion_wired() ? 1 : 0) +
                            " reactive=" + std::to_string(sdk_in.use_reactive_mask ? 1 : 0) +
                            // transparency 如实标注：桥取到了纹理、也赋值了开关，但后端**从未写进
                            // dispatch**（transparencyAndComposition 全项目 0 次出现），
                            // 且后端没有对应共享纹理 → 整条链未实现。
                            " transparency_cfg=" + std::to_string(sdk_in.use_transparency_mask ? 1 : 0) +
                            " transparency_sent=0" +
                            " hdr=" + std::to_string(g_config.ffx12_hdr_input ? 1 : 0) +
                            " autoexp=" + std::to_string(g_config.ffx12_auto_exposure ? 1 : 0) +
                            " nonlin=" + std::to_string(g_config.ffx12_non_linear ? 1 : 0) +
                            " vf=" + std::to_string(g_config.ffx12_velocity_factor) +
                            " cam=" + std::to_string(g_config.ffx12_camera_near) + "," +
                            std::to_string(g_config.ffx12_camera_far) + "," +
                            std::to_string(sdk_in.camera_fov_vertical) +
                            " dt_ms=" + std::to_string(sdk_in.frame_time_delta_ms) +
                            // 输入颜色零拷贝结果（2026-11-28，Stage 1）：zc_in=本帧是否真的
                            // 跳过输入拷贝；zc_in_cache=是否命中后端 2 槽缓存（0 = 本帧重开了
                            // 共享句柄）；zc_mark=桥累计注入成功张数（到 k_zc_max_textures 封顶）；
                            // zc_reason=短原因串（ok/off/not_shared/format/size/srv/open）；
                            // off 也覆盖「键=0 / 厂商门禁关闭 / 后端非 native / 异步交叠」。
                            " zc_in=" + std::to_string(ffx12::zero_copy_last_in() ? 1 : 0) +
                            " zc_in_cache=" + std::to_string(ffx12::zero_copy_last_in_cached() ? 1 : 0) +
                            " zc_mark=" + std::to_string(g_zc_marked.load(std::memory_order_relaxed)) +
                            " zc_live=" + std::to_string(g_zc_reserved.load(std::memory_order_relaxed)) +
                            " zc_reclaimed=" + std::to_string(g_zc_reclaimed.load(std::memory_order_relaxed)) +
                            " zc_reason=" + ffx12::zero_copy_reason() +
                            // zc_mark_of_input=本帧真实输入纹理在标记表里的序号（0=不在表里）
                            " zc_mark_of_input=" + std::to_string(zc_mark_index_of(color_tex)) +
                            // 输出零拷贝结果（2026-11-28，Stage 2）：zc_out=本帧 FFX 是否直接写进
                            // 游戏自己的输出纹理（1 = 已跳过输出 CopyResource）；zc_out_reason=短原因串
                            // （ok/off/async/not_shared/format/size/desc/open/uav）。
                            // off 也覆盖「键=0 / 门禁 deny / 本帧没有输出目标」。这两个字段在发布版
                            // 同样存在（只是没有 zc_out_mark 那类诊断留痕），便于用户侧直接判断是否生效。
                            " zc_out=" + std::to_string(ffx12::zero_copy_last_out() ? 1 : 0) +
                            " zc_out_reason=" + ffx12::zero_copy_reason_out() +
                            " version=" + ffx12::selected_version_name());
                        if (g_config.ffx12_camera_hook)
                        {
                            float camera_values[64] {};
                            const std::size_t camera_count =
                                il2cpp_callsite::camera_floats(camera_values, std::size(camera_values));
                            std::string camera_line = "ffx12_camera_capture count=" +
                                std::to_string(dcount) + " frame=" +
                                std::to_string(call_params.frame_index) + " generation=" +
                                std::to_string(il2cpp_callsite::camera_generation()) + " n=" +
                                std::to_string(camera_count);
                            for (std::size_t i = 0; i < camera_count; ++i)
                                camera_line += " " + std::to_string(camera_values[i]);
                            LOG_INFO(blog::cat::upscale, camera_line);
                        }
                        if (g_config.ffx12_projection_hook)
                        {
                            float projection[16] {};
                            std::uint64_t projection_camera = 0;
                            const std::size_t projection_count = il2cpp_callsite::projection_matrix(
                                projection, std::size(projection), &projection_camera);
                            std::string projection_line = "ffx12_projection_capture count=" +
                                std::to_string(dcount) + " frame=" +
                                std::to_string(call_params.frame_index) + " generation=" +
                                std::to_string(il2cpp_callsite::projection_generation()) + " camera=" +
                                hex64(projection_camera) + " n=" + std::to_string(projection_count);
                            for (std::size_t i = 0; i < projection_count; ++i)
                                projection_line += " " + std::to_string(projection[i]);
                            LOG_INFO(blog::cat::upscale, projection_line);
                        }
                    }
                    fsr2_family_takeover::notify_accumulate_result(true, GetTickCount64());
                    if (st->last_sdk_output != nullptr)
                        st->last_sdk_output->Release();
                    st->last_sdk_output = output_tex;
                    st->last_sdk_output->AddRef();
                    st->last_sdk_output_gen = call_gen;
                    // 记录 sdk234 写过的输出（GetResource 原始指针，防覆盖：同输出后续 draw 跳过）
                    g_sdk234_output_ptr = reinterpret_cast<std::uint64_t>(sdk234_out_res);
                    g_sdk234_output_tick.store(GetTickCount64(), std::memory_order_relaxed);
                    // 输出关联（draw→实例 确定性匹配）：双缓冲交替输出都记录（含各自派发时间）
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    // ---- 【仅诊断 · B124 验收探针】"学会一个新的输出缓冲"的时刻 ----
                    //   语义：out_a/out_b 里都还没有它 ⇒ 在此之前，写这个缓冲的 draw 只能被拒
                    //   （自锁，实机 86%）；这一帧之后它们全部走路径 1（输出归属）⇒ 本路稳定走 FSR4。
                    //   判据（实机）：本行只在视图/场景切换后出现几次（稳态不增长），
                    //   且从此 `ffx12_accum_dest` 的 pass_refuse 不再增长。
                    //   ⚠️ 只挂在**主派发**路径上：repair 路径要求输出已属于本实例（不可能新）；
                    //      reuse 路径可写新缓冲，但它的次数是配对 draw 量级，本批未插桩。
                    //   ⚠️ 只门控**日志输出**：把新输出记进 out_a/out_b（下面的功能代码）不变。
                    if (g_config.ffx12_single_instance_diag && draw_out_ptr != 0 &&
                        st->out_a != draw_out_ptr && st->out_b != draw_out_ptr)
                    {
                        static std::atomic_uint64_t sdk234_output_learn_count { 0 };
                        const std::uint64_t olc =
                            sdk234_output_learn_count.fetch_add(1, std::memory_order_relaxed) + 1;
                        if (olc <= 16 || olc % 256 == 0)
                        {
                            LOG_INFO(blog::cat::upscale, "ffx12_output_learn count=" +
                                std::to_string(olc) +
                                " inst=" + hex64(match_inst & 0xFFFFFFFFull) +
                                " out=" + hex64(draw_out_ptr) +
                                " prev_out_a=" + hex64(st->out_a) +
                                " prev_out_b=" + hex64(st->out_b) +
                                " in_path=" + std::to_string(match_path) +
                                " gen=" + std::to_string(call_gen) +
                                " frame=" + std::to_string(call_params.frame_index) +
                                " action=record_new_output");
                        }
                    }
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（ffx12_output_learn —— 只喂日志）
                    if (st->out_a == 0 || st->out_a == draw_out_ptr)
                    {
                        st->out_a = draw_out_ptr;
                        st->out_a_tick = GetTickCount64();
                    }
                    else if (st->out_b == 0 || st->out_b == draw_out_ptr)
                    {
                        st->out_b = draw_out_ptr;
                        st->out_b_tick = GetTickCount64();
                    }
                    else
                    {
                        st->out_b = st->out_a;
                        st->out_b_tick = st->out_a_tick;
                        st->out_a = draw_out_ptr;
                        st->out_a_tick = GetTickCount64();
                    }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    // 同帧抓取后置入口：dispatch 已返回 true，NGX 后端已在
                    // ngx::dispatch 内同步写完 output（NgxBackend.cpp 的 ctx->CopyResource(in.output_target, ...)）。
                    // 必须在下面五个 Release 之前——它们是本 draw 内 output 的最后有效窗口。
                    if (output_tex != nullptr)
                    {
                        fsr2dump::on_dispatch_post(context, output_tex, !dump_dx11on12,
                                                   call_params.frame_index, call_params.instance);
                    }
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS
                    color_tex->Release();
                    depth_tex->Release();
                    motion_tex->Release();
                    if (transparency_tex) transparency_tex->Release();
                    output_tex->Release();
                    return true;
                } // if (ffx12::dispatch(...))
                else
                {
                    // sdk234 dispatch 失败：立即转储失败痕迹（P0-3：rc/阶段记在 sdk_msgs，
                    // 若不在此转储则被吞——旧版仅在后续成功 %1024 派发时才会读 sdk_msgs）。
                    static std::atomic_uint64_t sdk234_fail_count { 0 };
                    const std::uint64_t fc = sdk234_fail_count.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (fc == 1)
                        log_focus_block("FAILED"); // 首次失败也输出焦点框（原因由 ffx12_failed 行补充）
                    if (fc <= 8 || fc % 256 == 0)
                    {
                        std::wstring msgs;
                        ffx12::get_sdk_messages(msgs);
                        LOG_ERROR(blog::cat::upscale, "ffx12_failed count=" + std::to_string(fc) +
                            " inst=" + hex64(call_params.instance & 0xFFFFFFFFull) +
                            " gen=" + std::to_string(call_gen) +
                            " frame=" + std::to_string(call_params.frame_index) +
                            " render=" + std::to_string(call_params.render_w) + "x" +
                            std::to_string(call_params.render_h) +
                            " ffx_rc=" + std::to_string(ffx12::last_ffx_dispatch_return_code()) +
                            " sdk_msgs=" + (msgs.empty() ? std::string("none") : narrow(msgs)));
                    }
                    invalidate_direct_attempt("DISPATCH_FAILED");
                    // 2026-12-18（NPC 名牌分流）：按 dispatch 所有权约定统一处理未消费的 overlay_token：
                    //   - FailClosed=1（吞掉 draw）⇒ 本帧不会走画屏 ⇒ 归还即浪费，直接丢弃；
                    //   - 默认 fail-open（返回 false 走原生回退）⇒ 把 token 放回以便原生回退合成路径叠回。
                    if (sdk_in.overlay_token != 0)
                    {
                        if (g_config.ffx12_fail_closed)
                            nameplate_overlay::discard_token(sdk_in.overlay_token);
                        else
                            nameplate_overlay::put_back_token(color_tex, sdk_in.overlay_token);
                        sdk_in.overlay_token = 0;
                    }
                    // 【本批新增 · 问题 A】⑤ 其它：派发失败 —— 默认 **fail-open 交回原生**
                    // （下面 return false）；`Ffx12FailClosed=1` 时改为 fail-closed 吞掉 ⇒ 计入
                    // fail_closed 桶。两者互斥，保证"每 draw 只落一个桶"（对账行不会重复计数）。
                    // ⚠️ 门控的只是两侧的**计数**；`Ffx12FailClosed` 的分支与 return 值（功能）
                    //   逐字不变。
                if (g_config.ffx12_fail_closed)
                {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    ++st->acc_fail_closed;
#endif
                    return true;
                }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    ++st->acc_dispatch_failed;
#endif
                    // 旧翻译层已停用——sdk234 未接管时直接放行
                    // （新架构仅 ffx12 一条链路；OptiScaler 后续以 ffx12 为基底重新接入）。
                    return false;
                }
                }
            }
            else
            {
                // 纹理获取失败诊断：区分"实例未锁"与"绑定采集不到纹理"（后者 sdk234 无法接管）
                static std::atomic_uint64_t sdk234_null_count { 0 };
                const std::uint64_t nc = sdk234_null_count.fetch_add(1, std::memory_order_relaxed) + 1;
                if (nc <= 4 || nc % 256 == 0)
                {
                        LOG_DEBUG(blog::cat::upscale, "ffx12_textures_null count=" + std::to_string(nc) +
                            " inst=" + hex64(call_params.instance & 0xFFFFFFFFull) +
                            " gen=" + std::to_string(call_gen) +
                        " color=" + std::to_string(color_tex ? 1 : 0) +
                        " depth=" + std::to_string(depth_tex ? 1 : 0) +
                        " motion=" + std::to_string(motion_tex ? 1 : 0) +
                        " output=" + std::to_string(output_tex ? 1 : 0) +
                            " frame=" + std::to_string(call_params.frame_index));
                }
                // 【仅诊断 · 问题 A】⑤ 子原因标签（**不单独占桶**）：最终去向由函数末的
                // fail-closed 记账，这里只标"吞掉的原因是纹理没取全"（对账行的 tex_missing=）。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                ++st->acc_texture_missing;
#endif
                invalidate_direct_attempt("RESOURCES_INVALID");
            }
            if (color_tex) color_tex->Release();
            if (depth_tex) depth_tex->Release();
            if (motion_tex) motion_tex->Release();
            if (transparency_tex) transparency_tex->Release();
            if (output_tex) output_tex->Release();
            // 失败由 invalidate_direct_attempt 终结旧 token；函数末的 direct-only gate
            // 继续截断原生 accumulate draw，等待下一枚有效 token 以 reset 重建历史。
        }
        // 【本批新增 · 问题 A】③ 位置就在这里定案：能走到本行的、且 `st != nullptr` 的 draw，
        // 只剩最后那条 fail-closed 出口（`return true` ⇒ 既不派发、也不放行）——
        // 上面所有"派发/放行"的分支都已经 return。这正是此前**完全不可见**的那一类
        // （`ffx12_skip` 在"最近 50ms 派发过"时被刻意抑制 ⇒ 典型形态一条都打不出来）。
        // 判据等价性：`release_untagged_accumulate` 只可能由 `match_inst == 0`（即 st == nullptr）
        // 的分支置位 ⇒ 本行不可能把它误记成 fail-closed。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
        if (st != nullptr)
            ++st->acc_fail_closed;
#endif
        // 诊断：sdk234 未接管原因（低频，只读，已抽为独立函数）
        log_sdk234_skip_reason(st, match_inst, draw_out_ptr, sdk234_now,
            st != nullptr ? st->last_dispatch_tick : 0,
            draw_info->render_width, draw_info->render_height);
    }

    // Once a target FSR2 accumulate draw is identified, keep the native path
    // blocked.  Pending Render tokens above make the update decision from the
    // actual Render event rather than a stale output association.
    //
    // 修复①(b)：P1 单实例接管 + 本进程存在第二个实例时，这条 fail-closed 会连**我们没在
    // 接管的那一路**的累积 draw 一起吞掉（既不派发、也不放行）⇒ 那一路的输出永远没人
    // 产出 ⇒ 视图冻在最后一帧（实机定案："没有任何一步恢复它的原生路径"）。此时放行：
    // 同一互锁（见 fsr2_family_should_skip_draw）已关闭"跳过预处理 pass"，游戏原生
    // FSR2 的输入是完整的 ⇒ 放行产出的是正确原生帧。单实例/全量接管（Ffx12SingleInstance=0）
    // 判据都不成立 ⇒ 原有语义（切断原生 FSR2）逐字保留。
    if (g_config.ffx12 && il2cpp_callsite::active())
    {
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
        // ★ T-6 第一道 fail-open gate（SDS §3.3.3 / D9）：NGX 全局放手时放行累积 draw，
        //   否则原生 FSR2 的输入缺失 ⇒ 画面冻在最后一帧（2026-09-28 实机冻屏回归的机理）。
        //   2026-12-20：经 ngx12::route_select_release_all 选路——外部 D3D12 设备已挂载时
        //   只采用 ngx12::should_release_all()，否则采用 ngx::should_release_all()（全局放手
        //   或参数袋不可用）。不碰容器、不取锁；因三个实参在选路前求值，每次最多 5 次原子读
        //   （is_routed() 1 次 + 两侧 should_release_all() 各至多 2 次）。
        if (release_untagged_accumulate ||
            ngx12::route_select_release_all(ngx12::is_routed(), ngx12::should_release_all(),
                                            ngx::should_release_all()))
            return false;
#else
        if (release_untagged_accumulate)
            return false;
#endif
        return true;
    }

    // 旧翻译层执行段已删除（2026-09-19）：
    // 它位于 11117 的 `return true` 之后，**不可达** —— 条件为真时已在此返回，
    // 为假则直接落到下方 return false。原注释称"文本保留供参考"，但该段自 74bed58
    // 起就在 git 历史中，保留在源文件里只会让这个 1793 行的函数更难读。
    return false; // 旧翻译层停用后直接放行（新架构仅 ffx12 链路）
}
#endif

bool compile_spatial_copy_bytecode_locked()
{
    if (g_spatial_copy_compile_attempted)
        return !g_spatial_copy_bytecode.empty();

    g_spatial_copy_compile_attempted = true;
    static constexpr char source[] = R"(
cbuffer ExistingConstants : register(b0)
{
    float4 constants[31];
};

Texture2D<float4> CurrentColor : register(t0);
SamplerState LinearSampler : register(s0);

struct SpatialOutput
{
    float2 metadata : SV_Target0;
    float4 color : SV_Target1;
};

SpatialOutput main(float4 position : SV_Position)
{
    SpatialOutput output;
    const float2 outputSize = constants[27].xy;
    const float2 uv = position.xy / outputSize;
    output.metadata = float2(0.0, 0.0);
    output.color = CurrentColor.SampleLevel(LinearSampler, uv, 0.0);
    return output;
}
)";

    ID3DBlob *bytecode = nullptr;
    ID3DBlob *errors = nullptr;
    const HRESULT hr = D3DCompile(
        source,
        sizeof(source) - 1,
        "Dx11FsrBridgeSpatialCopy",
        nullptr,
        nullptr,
        "main",
        "ps_5_0",
        D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        &bytecode,
        &errors);

    if (FAILED(hr) || bytecode == nullptr)
    {
        std::string message = "pixel_shader_replacement_compile_failed hr=" + std::to_string(static_cast<long>(hr));
        if (errors != nullptr && errors->GetBufferPointer() != nullptr)
            message += " error=" + std::string(static_cast<const char *>(errors->GetBufferPointer()), errors->GetBufferSize());
        LOG_ERROR(blog::cat::core, message);
        if (errors != nullptr)
            errors->Release();
        if (bytecode != nullptr)
            bytecode->Release();
        return false;
    }

    const auto *begin = static_cast<const std::uint8_t *>(bytecode->GetBufferPointer());
    g_spatial_copy_bytecode.assign(begin, begin + bytecode->GetBufferSize());
    if (errors != nullptr)
        errors->Release();
    bytecode->Release();
    return true;
}

ID3D11PixelShader *acquire_spatial_copy_shader(ID3D11DeviceContext *context)
{
    ID3D11Device *device = nullptr;
    context->GetDevice(&device);
    if (device == nullptr)
        return nullptr;

    std::lock_guard lock(g_replacement_mutex);
    if (g_replacement_device != device)
    {
        if (g_spatial_copy_shader != nullptr)
        {
            g_spatial_copy_shader->Release();
            g_spatial_copy_shader = nullptr;
        }
        if (g_replacement_device != nullptr)
            g_replacement_device->Release();
        g_replacement_device = device;
        g_spatial_copy_create_failed = false;
    }
    else
    {
        device->Release();
    }

    if (g_spatial_copy_shader == nullptr && !g_spatial_copy_create_failed)
    {
        if (!compile_spatial_copy_bytecode_locked())
            return nullptr;

        const HRESULT hr = g_original_create_pixel_shader != nullptr
            ? g_original_create_pixel_shader(
                g_replacement_device,
                g_spatial_copy_bytecode.data(),
                g_spatial_copy_bytecode.size(),
                nullptr,
                &g_spatial_copy_shader)
            : g_replacement_device->CreatePixelShader(
                g_spatial_copy_bytecode.data(),
                g_spatial_copy_bytecode.size(),
                nullptr,
                &g_spatial_copy_shader);
        if (FAILED(hr) || g_spatial_copy_shader == nullptr)
        {
            g_spatial_copy_create_failed = true;
            LOG_ERROR(blog::cat::core, "pixel_shader_replacement_create_failed hr=" + std::to_string(static_cast<long>(hr)));
            return nullptr;
        }
        LOG_INFO(blog::cat::core, "pixel_shader_replacement_ready mode=spatial_copy target=" + hex64(g_config.target_pixel_shader_hash));
    }

    if (g_spatial_copy_shader != nullptr)
        g_spatial_copy_shader->AddRef();
    return g_spatial_copy_shader;
}

struct PixelShaderRestoreState
{
    ID3D11PixelShader *shader = nullptr;
    std::array<ID3D11ClassInstance *, 256> class_instances {};
    UINT class_instance_count = 0;
};

bool begin_spatial_copy_draw(ID3D11DeviceContext *context, PixelShaderRestoreState &restore_state)
{
    ID3D11PixelShader *replacement = acquire_spatial_copy_shader(context);
    if (replacement == nullptr)
        return false;

    restore_state.class_instance_count = static_cast<UINT>(restore_state.class_instances.size());
    context->PSGetShader(
        &restore_state.shader,
        restore_state.class_instances.data(),
        &restore_state.class_instance_count);
    if (restore_state.shader == nullptr)
    {
        for (UINT i = 0; i < restore_state.class_instance_count; ++i)
        {
            if (restore_state.class_instances[i] != nullptr)
                restore_state.class_instances[i]->Release();
        }
        replacement->Release();
        return false;
    }

    g_original_ps_set_shader(context, replacement, nullptr, 0);
    replacement->Release();
    if (g_replacement_draw_count.fetch_add(1, std::memory_order_relaxed) == 0)
        LOG_INFO(blog::cat::core, "pixel_shader_replacement_active mode=spatial_copy");
    return true;
}

void end_spatial_copy_draw(ID3D11DeviceContext *context, PixelShaderRestoreState &restore_state)
{
    g_original_ps_set_shader(
        context,
        restore_state.shader,
        restore_state.class_instances.data(),
        restore_state.class_instance_count);
    restore_state.shader->Release();
    for (UINT i = 0; i < restore_state.class_instance_count; ++i)
    {
        if (restore_state.class_instances[i] != nullptr)
            restore_state.class_instances[i]->Release();
    }
}

template <typename DrawCall>
bool try_hdr_sdr_tone_map_draw(ID3D11DeviceContext *context, UINT element_count, DrawCall &&draw_call)
{
    if (!is_hdr_sdr_tone_map_composite_draw(element_count))
        return false;

    ID3D11RenderTargetView *original_target = nullptr;
    context->OMGetRenderTargets(1, &original_target, nullptr);
    if (original_target == nullptr)
        return false;
    ID3D11Resource *target_resource = nullptr;
    ID3D11Texture2D *target_texture = nullptr;
    original_target->GetResource(&target_resource);
    if (target_resource != nullptr)
        target_resource->QueryInterface(IID_PPV_ARGS(&target_texture));
    if (target_resource != nullptr)
        target_resource->Release();
    if (target_texture == nullptr)
    {
        original_target->Release();
        return false;
    }

    ID3D11Device *device = nullptr;
    context->GetDevice(&device);
    std::lock_guard tone_map_lock(g_hdr_sdr_tone_map_mutex);
    if (device == nullptr || !ensure_hdr_sdr_tone_map_resources_locked(device, target_texture, original_target))
    {
        if (device != nullptr)
            device->Release();
        target_texture->Release();
        original_target->Release();
        return false;
    }
    device->Release();
    auto &resources = g_hdr_sdr_tone_map_resources;

    ToneMapContextState state;
    state.save(context);

    {
        ScopedInternalBridgeDispatch internal_dispatch_scope;
        ScopedContextVtableBypass context_vtable_bypass(context);
        // 第一段：让游戏原合成 draw 落到 tone-map 的源纹理（离屏）。
        {
            const D3D11_VIEWPORT viewport { 0.0f, 0.0f, static_cast<float>(resources.width),
                static_cast<float>(resources.height), 0.0f, 1.0f };
            context->OMSetRenderTargets(1, &resources.source_target_view, nullptr);
            context->RSSetViewports(1, &viewport);
            std::forward<DrawCall>(draw_call)();
        }
        // 第二段：tone-map 源纹理 → 游戏原始目标。
        tone_map_bind_and_draw(context, resources, state);
    }
    // 析构释放所有保存的引用（含 class instances、viewport/blend/depth/rasterizer）。
    target_texture->Release();
    original_target->Release();

    static std::atomic_uint64_t applied_count { 0 };
    const auto count = applied_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count == 1 || count % 1024 == 0)
        LOG_DEBUG(blog::cat::hdr, "hdr_sdr_tone_map_offscreen_applied count=" + std::to_string(count) +
            " paper_white=" + std::to_string(g_config.hdr_sdr_tone_map_paper_white) +
            " peak=" + std::to_string(g_config.hdr_sdr_tone_map_peak) +
            " pq_input=" + std::to_string(g_config.hdr_sdr_tone_map_pq_input ? 1 : 0));
    return true;
}

template <typename DrawCall>
bool try_spatial_copy_draw(ID3D11DeviceContext *context, UINT element_count, DrawCall &&draw_call)
{
    if (g_config.pixel_shader_replacement_mode != 1 || !inspect_target_upscaler_draw(element_count))
        return false;

    PixelShaderRestoreState restore_state;
    if (!begin_spatial_copy_draw(context, restore_state))
        return false;

    std::forward<DrawCall>(draw_call)();
    end_spatial_copy_draw(context, restore_state);
    return true;
}

// FSR2 合成族预处理 pass 跳过判定（draw / draw_indexed 共用）。
//
// 为什么需要缓存：这段判定对**每个 3 顶点 draw** 都要跑一次，而 PSGetShader 是 COM 调用
// （内部 AddRef/Release），lookup_pixel_shader_info 又要取全局 shader 表锁 + unordered_map
// 查找。UI/精灵等 3 顶点 draw 每帧成百上千次，落在渲染线程热路径上。
// 立即上下文（immediate context）只有一个 PS 绑定槽，相邻 draw 复用同一 PS 是常态
// （典型成片精灵批次），因此单条目缓存命中率很高。
// 只在渲染线程使用，无需加锁；缓存键是 PS 指针，D3D11 shader 对象生命周期内地址稳定。
bool fsr2_family_should_skip_draw(ID3D11DeviceContext *context)
{
    if (!g_config.fsr2_family_skip)
        return false;
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    // ★ T-6 第二道 fail-open gate（SDS §3.3.3 / D9，**主要放手点**）：
    //   NGX 全局放手时关闭「跳过原生 FSR2 3-draw 预处理 pass」的许可。
    //   本门在 draw 钩子里**每 draw** 调用一次，且物理上取不到 ffx12::g_mutex
    //   （它在 Ffx12Backend.cpp 的匿名命名空间内、Ffx12Backend.h 里查不到）。
    //   2026-12-20：经 ngx12::route_select_release_all 选路——外部 D3D12 设备已挂载时
    //   只采用 ngx12::should_release_all()，否则采用 ngx::should_release_all()（全局放手
    //   或参数袋不可用）。不碰容器、不取锁；因三个实参在选路前求值，每次最多 5 次原子读
    //   （is_routed() 1 次 + 两侧 should_release_all() 各至多 2 次）。
    //   语义必须是「全局」：任一实例失败都要关掉全局 family skip，
    //   否则正常实例继续被 skip 而失败实例不出图 ⇒ 冻屏。
    //   ⚠️ 必须早于下方 cached_ps 热点块（那块每次 draw 都要 PSGetShader）。
    if (ngx12::route_select_release_all(ngx12::is_routed(), ngx12::should_release_all(),
                                        ngx::should_release_all()))
        return false;
#endif
    // P1 单实例接管：**当前**确有多个活跃实例时**禁止**跳过预处理 pass。
    // 该跳过的前提是"每次累积 pass 都被桥成功替换"，而 P1 只替换**一个**实例的累积
    // pass —— 放行给原生的那一路仍需要自己的预处理 pass（其输出被族内的原生累积 pass
    // 消费），否则该路原生 FSR2 输入缺失 ⇒ 画面冻在最后一帧（实机定案）。
    // ⚠️ 判据是"当前活跃"而**不是**粘性的"本进程出现过第二个实例"：后者会让单视图场景
    // 永久关闭本条优化（见 g_sdk234_multi_instance 的全局注释与 2026-09-28 实机回归）。
    // 至于"老实例掉出活性窗后互锁松开、它的预处理 pass 又被跳过"这个自锁风险：交棒时已对
    // 它做了逐实例处置（notify_takeover_leave + 纯原生窗口），原生路径是被显式交还的，
    // 不依赖本标记兜底 ⇒ 不会复发。
    if (single_instance_takeover_effective() &&
        g_sdk234_multi_instance.load(std::memory_order_relaxed) != 0)
        return false;

    // 2026-12-04（CPU 热路径去锁）：默认走无锁快查表（CreatePixelShader 仅登记 4 个
    // 预 pass 哈希对应的 PS 指针，地址复用时自动淘汰），彻底消除每个 3 顶点 draw 上的
    // PSGetShader/Release COM 调用、g_shader_info_mutex 锁竞争与 unordered_map 查找。
    // 仅在 16 槽表溢出时回退原慢路径（fail-safe，不缩小跳过集合）。
    // 说明（诚实记录）：本次改为代码级可数开销消除，帧数收益尚未经无诊断构建 + PresentMon 实测。
    const std::uint64_t current_ps_key = g_on_demand_ps_key.load(std::memory_order_relaxed);
    bool pre_ps_overflow = false;
    if (fsr2_family_takeover::match_pre_pass_ps(current_ps_key, pre_ps_overflow))
    {
        return fsr2_family_takeover::should_skip_pre(
            fsr2_family_takeover::k_pre_hash_1,
            GetTickCount64(),
            g_config.fsr2_family_expire_ms);
    }
    if (!pre_ps_overflow)
        return false;

    // 溢出兜底慢路径（极罕见：进程内同时存在 >16 个预 pass PS 对象时才到达）
    static ID3D11PixelShader *cached_ps = nullptr;
    static std::uint64_t cached_hash = 0;

    ID3D11PixelShader *ps = nullptr;
    context->PSGetShader(&ps, nullptr, nullptr);

    std::uint64_t hash = 0;
    if (ps != nullptr && ps == cached_ps)
    {
        hash = cached_hash;
    }
    else
    {
        hash = ps ? lookup_pixel_shader_info(ps).hash : 0;
        if (hash != 0)
        {
            if (cached_ps != nullptr)
                cached_ps->Release();
            cached_ps = ps;
            cached_hash = hash;
            ps->AddRef();
        }
    }
    if (ps != nullptr)
        ps->Release();

    return hash != 0 &&
        fsr2_family_takeover::should_skip_pre(hash, GetTickCount64(), g_config.fsr2_family_expire_ms);
}

// FSR2 合成族：draw / draw_indexed 共用的两段逻辑（2026-09-19）
//
// **为什么抽出来**：这两段原本在 `hooked_draw_indexed` 与 `hooked_draw` 里
// 各抄了一份，且**已经漂移**：
//   - `hooked_draw_indexed` 有 family notify 诊断日志（前 16 次），
//     `hooked_draw` **完全没有** → 走 draw 路径时这条诊断永远看不到。
//   - family skip 块里 `hooked_draw` 多一段 `ffx12_probe` 的 PRE-pass cb0 探测。
// 两处结构相同、行为不同，正是"复制粘贴样板"最容易积累隐藏差异的地方。
// ---------------------------------------------------------------------------

// family skip 命中时的收尾：`hooked_draw` 独有的 PRE-pass cb0 一次性探测。
// 原样保留其触发条件（仅 ffx12_probe 且非 release 构建）。
void probe_pre_pass_cb0_if_enabled(ID3D11DeviceContext *context)
{
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (!g_config.ffx12_probe)
        return;
    static std::atomic_int pre_cb0_probe_round { 0 };
    static std::atomic_bool pre_cb0_done { false };
    const int pre_round = pre_cb0_probe_round.fetch_add(1, std::memory_order_relaxed) + 1;
    if (pre_cb0_done.load(std::memory_order_relaxed) || pre_round > 96)
        return;
    ID3D11Buffer *pre_cb = nullptr;
    context->PSGetConstantBuffers(0, 1, &pre_cb);
    if (pre_cb == nullptr)
        return;
    const std::uint64_t pre_key = reinterpret_cast<std::uint64_t>(pre_cb);
    g_trace_ps_cb0_key.store(pre_key, std::memory_order_relaxed);
    const auto pre_it = g_buffer_snapshots.find(pre_key);
    if (pre_it != g_buffer_snapshots.end() && pre_it->second.size() > 496)
    {
        std::string probe = "ffx12_pre_cb0 size=" + std::to_string(pre_it->second.size());
        const std::size_t floats = pre_it->second.size() / 4;
        probe += " cb0=";
        const auto *fb = reinterpret_cast<const float *>(pre_it->second.data());
        for (std::size_t i = 0; i < floats; ++i)
        {
            probe += std::to_string(fb[i]);
            if (i + 1 < floats)
                probe += ",";
        }
        LOG_INFO(blog::cat::upscale, probe);
        pre_cb0_done.store(true, std::memory_order_relaxed);
    }
    pre_cb->Release();
#else
    (void)context;
#endif
}

// FSR2 合成族预处理 pass 跳过判定（仅当上一帧累积 pass 被桥成功替换且未超时）。
// 返回 true 表示本次 draw 应被跳过。
bool fsr2_family_skip_gate(ID3D11DeviceContext *context, UINT count, bool indexed)
{
#if defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
    if (count != 3 || !fsr2_family_should_skip_draw(context))
        return false;
    static std::atomic_uint64_t family_skip_log_count { 0 };
    const std::uint64_t log_count = family_skip_log_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (log_count == 1 || log_count % 1024 == 0)
        LOG_DEBUG(blog::cat::upscale, "fsr2_family_skip_draw indexed=" + std::to_string(indexed ? 1 : 0) +
            " total=" + std::to_string(fsr2_family_takeover::skipped_count()));
    // draw 路径独有的 PRE-pass cb0 探测（原 hooked_draw 内的诊断块）
    if (!indexed)
        probe_pre_pass_cb0_if_enabled(context);
    return true;
#else
    (void)context;
    (void)count;
    (void)indexed;
    return false;
#endif
}

// 把"本帧翻译层是否处理了该 draw"回报给合成族状态机，并输出前若干次诊断。
// 注：原先只有 draw_indexed 路径写这条日志，draw 路径漏了 → 已统一。
// ⚠️ 2026-11-14（专项审查：早退是否该跳过记账）：target_draw_info == nullptr 时直接
//   return、不做 notify_accumulate_result。这是**漏做而非多做**：后果是 skip 许可不武装，
//   少一次优化机会，不产生错误输出；且 nullptr 本身说明这一帧没有可用的 draw 信息，
//   此时记账也无从记起。故保持现状，不改代码。
void note_family_notify(bool handled, const TargetUpscalerDrawInfo *target_draw_info)
{
#if defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
    if (!g_config.fsr2_family_skip || target_draw_info == nullptr)
        return;
    static std::atomic_uint64_t family_notify_count { 0 };
    const std::uint64_t notify_seq = family_notify_count.fetch_add(1, std::memory_order_relaxed);
    if (notify_seq < 16)
        LOG_DEBUG(blog::cat::upscale, "fsr2_family_notify handled=" + std::to_string(handled ? 1 : 0) +
            " render=" + std::to_string(target_draw_info->render_width) + "x" +
            std::to_string(target_draw_info->render_height) +
            (il2cpp_callsite::active()
                ? " il2cpp_render_calls=" + std::to_string(il2cpp_callsite::render_call_count())
                : std::string()));
    fsr2_family_takeover::notify_accumulate_result(handled, GetTickCount64());
#else
    (void)handled;
    (void)target_draw_info;
#endif
}


// ---------------------------------------------------------------------------
// ⚠️ 已移除：绘制钩子内的每-draw 计时探针（原 Ffx12DrawProbe）
//
// 曾在此处用 RAII 对每次 draw 计时（2× QueryPerformanceCounter + 4 个原子操作）。
// 实测（80,000 draw/s）：它自身就吃掉 **7~8% 帧数**（用户实测关闭后 +15 帧）。
// 更糟的是**它污染了自己的测量结果**：分段计时显示钩子的实际逻辑耗时约 **1ns**，
// 而探针报告 avg_ns=2583 —— 那个数字几乎全是探针自身开销，
// 由此得出的"桥占 CPU 21.69%"结论是错的。
//
// 教训：给纳秒级函数加微秒级探针，测到的是探针。若要再测此路径，
// 必须用**极低采样率**（如每 4096 次 draw 只测 1 次），且先验证探针本身无扰动。
// ---------------------------------------------------------------------------

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
void STDMETHODCALLTYPE hooked_draw_indexed_instanced(
    ID3D11DeviceContext *context, UINT index_count_per_instance, UINT instance_count,
    UINT start_index_location, INT base_vertex_location, UINT start_instance_location)
{
    if (nameplate_probe::is_capturing())
        nameplate_probe::record_draw(context, nameplate_probe::DrawApi::DrawIndexedInstanced,
                                     index_count_per_instance, instance_count,
                                     start_index_location, base_vertex_location);
    if (nameplate_probe::is_skip_active() && nameplate_probe::should_skip_draw(context))
        return;
    g_original_draw_indexed_instanced(context, index_count_per_instance, instance_count,
                                      start_index_location, base_vertex_location, start_instance_location);
}

void STDMETHODCALLTYPE hooked_draw_instanced(
    ID3D11DeviceContext *context, UINT vertex_count_per_instance, UINT instance_count,
    UINT start_vertex_location)
{
    if (nameplate_probe::is_capturing())
        nameplate_probe::record_draw(context, nameplate_probe::DrawApi::DrawInstanced,
                                     vertex_count_per_instance, instance_count,
                                     start_vertex_location, 0);
    if (nameplate_probe::is_skip_active() && nameplate_probe::should_skip_draw(context))
        return;
    g_original_draw_instanced(context, vertex_count_per_instance, instance_count,
                              start_vertex_location);
}
#endif

void STDMETHODCALLTYPE hooked_draw_indexed(ID3D11DeviceContext *context, UINT index_count, UINT start_index_location, INT base_vertex_location)
{
    static std::atomic_bool hook_logged { false };
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    if (nameplate_probe::is_capturing())
        nameplate_probe::record_draw(context, nameplate_probe::DrawApi::DrawIndexed,
                                     index_count, 1, start_index_location, base_vertex_location);
    if (nameplate_probe::is_skip_active() && nameplate_probe::should_skip_draw(context))
        return;
#endif
    // 2026-12-18（NPC 名牌分流）：在 count!=3 快出口之前判断是否满足名牌特征，
    // 满足则把绘制改写到透明 OverlayRT（保留原 DSV 以维持硬件 ZTest 遮挡）。
    if (index_count != 3)
    {
        const std::uint64_t bound_color = nameplate_overlay::bound_fsr_color();
        if (bound_color != 0)
        {
            struct RedirectArgs
            {
                ID3D11DeviceContext *context;
                UINT index_count;
                UINT start_index_location;
                INT base_vertex_location;
            } args { context, index_count, start_index_location, base_vertex_location };
            if (nameplate_overlay::try_redirect_draw(
                    context, bound_color,
                    [](void *user)
                    {
                        const auto *a = static_cast<const RedirectArgs *>(user);
                        g_original_draw_indexed(a->context, a->index_count, a->start_index_location, a->base_vertex_location);
                    },
                    &args))
            {
                return;
            }
        }
    }
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME) && !defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS) && \
    !defined(DX11FSRBRIDGE_FINAL_SCENE_PROBE) && defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
    // 2026-12-04（CPU 热路径快出口）：无诊断 Release 模式下，全游戏 ~92% 非 3 顶点绘制在
    // draw_entry_filter_admit 拒绝后必然直通原函数（后续 7 处检查均对 count!=3 或 mode==2 为空操作）。
    // 提前尾调用直通，省去 std::optional 构造、多层分支与闭包准备；canary 放行时把结果透传下去，
    // 避免被二次过滤、保持自我证伪保险语义完整。
    // 说明（诚实记录）：帧数收益尚未经无诊断构建 + PresentMon 实测。
    perf_probe::DrawEntryAdmit prechecked_admit {};
    const perf_probe::DrawEntryAdmit *prechecked_admit_ptr = nullptr;
    if (index_count != 3 &&
        hook_logged.load(std::memory_order_relaxed) &&
        !g_config.hdr_composite_probe &&
        g_config.fsr2_translation_mode == 2 && g_config.fsr2_mode2_on_demand_state)
    {
        prechecked_admit = perf_probe::draw_entry_filter_admit(index_count);
        if (!prechecked_admit.admitted)
        {
            g_original_draw_indexed(context, index_count, start_index_location, base_vertex_location);
            return;
        }
        prechecked_admit_ptr = &prechecked_admit;
    }
#endif
    // 【诊断】PerfProbe：draw 钩子整体（**抽样**计时，绝不逐 draw 取时间）。
    // 放在函数最前面 ⇒ 所有 return 路径都被计入（这正是要测的"钩子总开销"）。
    // ⚠️ 2026-09-27（B105）：直方图槽 0 的落桶**搬进了 SampledScope 的析构**
    // （见 PerfProbe.h）——旧写法在这里的每条 return 上手写
    // `draw_cost_histogram(0).record(perf_scope.elapsed_ns())`，而 `elapsed_ns()`
    // 要到析构才被填 ⇒ 恒记 0（真机 `draw_all mean_us=0.000000`）。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_probe::SampledScope perf_scope(perf_probe::Segment::draw_hook,
                                        perf_probe::draw_call_counter(),
                                        perf_probe::draw_sample_counter(),
                                        perf_probe::draw_sample_stride(),
                                        perf_probe::k_draw_all_slot);
    perf_probe::maybe_flush();
#endif
    // 【诊断】draw 直方图槽 1 = **内省窗口**（只包住 inspect_target_upscaler_draw；
    // 未进入内省的 draw 记 0）⇒ 两槽样本集合一致，"draw_all − draw_inspect" 才有意义。
    // 见 PerfProbe.h 里 DrawInspectScope 的口径说明与 B105。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_probe::DrawInspectScope perf_inspect_scope(perf_scope.sampled());
#endif
    // 【诊断】B107 形状分桶：**调用入口**的实参就是最强的判别式候选
    // （`IndexCount` / `StartIndexLocation` / `BaseVertexLocation`）。
    // 这里只做"打包 + 计数"（探针关时只读一次开关，零原子操作）；
    // `mark_draw_shape_identified` 由内省函数在**识别成功**处调用（calls/hits 两列）。
    // ⚠️ 刻意**不读拓扑**：那要额外一次 `IAGetPrimitiveTopology` COM 调用，
    // 本身就要花钱 ⇒ 先用"已经拿在手里的实参"分桶（见 PerfProbe.h 的说明）。
    const perf_probe::DrawShapeMarkArmed perf_draw_shape = perf_probe::make_draw_shape_mark(
        perf_probe::DrawShapeSlot::indexed(index_count, start_index_location, base_vertex_location));
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_probe::mark_draw_shape_call(perf_draw_shape);
#endif
    // passthrough 机制已整体移除（实测让 OptiScaler 丢失 FFX 输入识别）。
    // 所有显卡统一桥直连；OptiScaler 共存时并行（各自独立链路，实测无冲突；
    // N/Intel 上 OptiScaler 用于提供 DLSS/XeSS，不依赖桥让路）。
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    capture_runtime_snapshot_if_requested();
#endif
    if (!hook_logged.load(std::memory_order_relaxed) &&
        !hook_logged.exchange(true, std::memory_order_relaxed))
        LOG_INFO(blog::cat::core, "draw_indexed_hook_active");
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    record_color_source_call("draw_indexed", index_count, 0, 0);
    maybe_dump_target_color_chain(context, index_count);
#endif
#if defined(DX11FSRBRIDGE_FINAL_SCENE_PROBE)
    record_final_scene_probe_draw(index_count, true);
#endif
    record_hdr_composite_candidate(index_count, true);
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    // 2026-12-21（SDR UIAlpha 方法 A）：无副作用预校验；早退分支不消费武装，本帧自动回退 Preset A。
    const bool sdr_blit =
        (index_count == 3) && ngx_dlssg::is_sdr_ui_blit_armed() &&
        ngx_dlssg::on_sdr_blit_pre(context, d3d12_proxy::get_backbuffer_d11_raw());
#endif
#if defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    poll_fsr2_transient_capture_hotkey();
#endif
    // Phase 1：FSR2 合成族预处理 pass 跳过（仅当上一帧累积 pass 被桥成功替换且未超时）
    if (fsr2_family_skip_gate(context, index_count, true))
        return;
    // ⚠️ 内省窗口只包住这一次调用（B105）：`perf_inspect_scope` 在出口按情况记
    // "本次耗时"或"未内省 = 0"，两槽样本集合因此恒等。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_inspect_scope.start();
#endif
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME) && !defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS) && \
    !defined(DX11FSRBRIDGE_FINAL_SCENE_PROBE)
    const auto target_draw_info =
        inspect_target_upscaler_draw(context, index_count, perf_draw_shape, prechecked_admit_ptr);
#else
    const auto target_draw_info = inspect_target_upscaler_draw(context, index_count, perf_draw_shape);
#endif
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_inspect_scope.stop();
#endif
    if (target_draw_info && g_config.fsr2_translation_mode >= 3)
        observe_fsr2_dynamic_color_target(*target_draw_info);
    maybe_track_fsr2_color_candidate(context, index_count);
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (target_draw_info)
        begin_fsr2_transient_capture(context, *target_draw_info);
    maybe_dump_color_candidate_inputs(context, index_count);
    maybe_dump_same_frame_fsr2_inputs(context, index_count);
    // 旧翻译层 probe 停用（旧方案隔离）
#endif
#endif
    // 2026-12-18（NPC 名牌分流）：原生回退兜底合成。
    // 若本帧的 color_tex 上有待合成的 OverlayRT（超分失败/未接管走原生），在原生 draw 执行前
    // 先把 OverlayRT 叠到当前绑定输出 RTV[0]（游戏此时已把输出纹理绑为 RTV[0]），再走原生回退。
    auto composite_fallback_if_pending = [&](const TargetUpscalerDrawInfo *draw_info)
    {
        if (!g_config.nameplate_overlay_split || draw_info == nullptr)
            return;
        ID3D11Texture2D *pending_color = reinterpret_cast<ID3D11Texture2D *>(draw_info->color_resource_key);
        const std::uint32_t tok = nameplate_overlay::take_pending_token(pending_color);
        if (tok == 0)
            return;
        ID3D11RenderTargetView *rtvs[2] = { nullptr, nullptr };
        ID3D11DepthStencilView *dsv = nullptr;
        context->OMGetRenderTargets(2, rtvs, &dsv);
        ID3D11Texture2D *out_tex = nullptr;
        if (rtvs[0] != nullptr)
        {
            ID3D11Resource *res = nullptr;
            rtvs[0]->GetResource(&res);
            if (res != nullptr)
            {
                if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D),
                                                  reinterpret_cast<void **>(&out_tex))) && out_tex != nullptr)
                {
                    nameplate_overlay::composite_and_release(context, out_tex, tok);
                    out_tex->Release();
                }
                res->Release();
            }
        }
        if (out_tex == nullptr)
            nameplate_overlay::discard_token(tok);
        for (std::size_t i = 0; i < 2; ++i)
        {
            if (rtvs[i] != nullptr)
                rtvs[i]->Release();
        }
        if (dsv != nullptr)
            dsv->Release();
    };

#if defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
    const bool fsr2_translation_handled = try_fsr2_translation_draw(context, index_count, target_draw_info);
    note_family_notify(fsr2_translation_handled, target_draw_info ? &*target_draw_info : nullptr);
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    finish_fsr2_transient_capture_fallback();
#endif
    if (fsr2_translation_handled)
        return;
#endif

    if (try_hdr_sdr_tone_map_draw(context, index_count, [&]
        {
            g_original_draw_indexed(context, index_count, start_index_location, base_vertex_location);
        }))
        return;

#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (try_spatial_copy_draw(context, index_count, [&]
        {
            g_original_draw_indexed(context, index_count, start_index_location, base_vertex_location);
        }))
        return;

    if (g_config.enable_similarity_probe ||
        (g_config.trace_pixel_shader_draws && g_current_ps_hash.load(std::memory_order_relaxed) == g_config.trace_pixel_shader_hash))
        record_similarity_draw("draw_indexed", index_count);
#endif
#if defined(DX11FSRBRIDGE_FINAL_SCENE_PROBE)
    bool final_scene_snapshot_boundary = false;
    std::uint64_t final_scene_snapshot_frame = 0;
    final_scene_snapshot_boundary =
        matches_final_scene_boundary(index_count, true, final_scene_snapshot_frame);
#endif
    const bool hudless_capture_this_draw =
        (index_count == 3 && !g_internal_bridge_dispatch &&
         d3d12_proxy::should_capture_hudless_now() &&
         d3d12_proxy::verify_hudless_draw_target(context));
    g_original_draw_indexed(context, index_count, start_index_location, base_vertex_location);
    if (hudless_capture_this_draw)
        d3d12_proxy::capture_hudless_after_draw(context, true);
    // 2026-12-18（NPC 名牌分流）：必须在原生 draw 之后合成，避免被原生 FSR2 输出覆写擦掉。
#if defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
    composite_fallback_if_pending(target_draw_info ? &*target_draw_info : nullptr);
#endif
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    if (sdr_blit)
        ngx_dlssg::on_sdr_blit_post(context, d3d12_proxy::get_backbuffer_d11_raw());
#endif
#if defined(DX11FSRBRIDGE_FINAL_SCENE_PROBE)
    if (final_scene_snapshot_boundary)
        queue_final_scene_snapshot(context, final_scene_snapshot_frame);
#endif
}

// ---------------------------------------------------------------------------
void STDMETHODCALLTYPE hooked_draw(ID3D11DeviceContext *context, UINT vertex_count, UINT start_vertex_location)
{
    static std::atomic_bool hook_logged { false };
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    if (nameplate_probe::is_capturing())
        nameplate_probe::record_draw(context, nameplate_probe::DrawApi::Draw,
                                     vertex_count, 1, start_vertex_location, 0);
    if (nameplate_probe::is_skip_active() && nameplate_probe::should_skip_draw(context))
        return;
#endif
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    if (vertex_count == 3 && ngx_dlssg::is_ui_capture_armed())
        ngx_dlssg::on_draw3_candidate(context, d3d12_proxy::get_backbuffer_d11_raw());
#endif
    // 2026-12-18（NPC 名牌分流）：与 hooked_draw_indexed 同构的非索引绘制分流判断。
    if (vertex_count != 3)
    {
        const std::uint64_t bound_color = nameplate_overlay::bound_fsr_color();
        if (bound_color != 0)
        {
            struct RedirectArgs
            {
                ID3D11DeviceContext *context;
                UINT vertex_count;
                UINT start_vertex_location;
            } args { context, vertex_count, start_vertex_location };
            if (nameplate_overlay::try_redirect_draw(
                    context, bound_color,
                    [](void *user)
                    {
                        const auto *a = static_cast<const RedirectArgs *>(user);
                        g_original_draw(a->context, a->vertex_count, a->start_vertex_location);
                    },
                    &args))
            {
                return;
            }
        }
    }
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME) && !defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS) && \
    !defined(DX11FSRBRIDGE_FINAL_SCENE_PROBE) && defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
    // 2026-12-04（CPU 热路径快出口）：与 hooked_draw_indexed 同构，非 3 顶点被入口过滤器拒绝时
    // 直接尾调用原函数返回；canary 放行时透传结果避免二次过滤。
    perf_probe::DrawEntryAdmit prechecked_admit {};
    const perf_probe::DrawEntryAdmit *prechecked_admit_ptr = nullptr;
    if (vertex_count != 3 &&
        hook_logged.load(std::memory_order_relaxed) &&
        !g_config.hdr_composite_probe &&
        g_config.fsr2_translation_mode == 2 && g_config.fsr2_mode2_on_demand_state)
    {
        prechecked_admit = perf_probe::draw_entry_filter_admit(vertex_count);
        if (!prechecked_admit.admitted)
        {
            g_original_draw(context, vertex_count, start_vertex_location);
            return;
        }
        prechecked_admit_ptr = &prechecked_admit;
    }
#endif
    // 【诊断】PerfProbe：与 hooked_draw_indexed 同一处置（抽样计时，含所有 return 路径；
    // 直方图槽 0 的落桶在 SampledScope 析构里，见 B105）。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_probe::SampledScope perf_scope(perf_probe::Segment::draw_hook,
                                        perf_probe::draw_call_counter(),
                                        perf_probe::draw_sample_counter(),
                                        perf_probe::draw_sample_stride(),
                                        perf_probe::k_draw_all_slot);
    perf_probe::maybe_flush();
#endif
    // 【诊断】与 hooked_draw_indexed 同一处置（内省窗口；未内省记 0）。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_probe::DrawInspectScope perf_inspect_scope(perf_scope.sampled());
#endif
    // 【诊断】B107 形状分桶（与 hooked_draw_indexed 同一处置，形状种类 = `dr`）。
    // 两个入口共用一张形状表 ⇒ 日志里能直接看出"这 490 次调用里有多少走的是
    // 非索引路径"（`dr` 行）—— 这也是"索引数/顶点数"判别式的一部分。
    const perf_probe::DrawShapeMarkArmed perf_draw_shape = perf_probe::make_draw_shape_mark(
        perf_probe::DrawShapeSlot::non_indexed(vertex_count, start_vertex_location));
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_probe::mark_draw_shape_call(perf_draw_shape);
#endif
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    capture_runtime_snapshot_if_requested();
#endif
    if (!hook_logged.load(std::memory_order_relaxed) &&
        !hook_logged.exchange(true, std::memory_order_relaxed))
        LOG_INFO(blog::cat::core, "draw_hook_active");
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    record_color_source_call("draw", vertex_count, 0, 0);
    maybe_dump_target_color_chain(context, vertex_count);
#endif
#if defined(DX11FSRBRIDGE_FINAL_SCENE_PROBE)
    record_final_scene_probe_draw(vertex_count, false);
#endif
    record_hdr_composite_candidate(vertex_count, false);
#if defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    poll_fsr2_transient_capture_hotkey();
#endif
    // Phase 1：FSR2 合成族预处理 pass 跳过（仅当上一帧累积 pass 被桥成功替换且未超时）
    if (fsr2_family_skip_gate(context, vertex_count, false))
        return;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_inspect_scope.start();
#endif
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME) && !defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS) && \
    !defined(DX11FSRBRIDGE_FINAL_SCENE_PROBE)
    const auto target_draw_info =
        inspect_target_upscaler_draw(context, vertex_count, perf_draw_shape, prechecked_admit_ptr);
#else
    const auto target_draw_info = inspect_target_upscaler_draw(context, vertex_count, perf_draw_shape);
#endif
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_inspect_scope.stop();
#endif
    if (target_draw_info && g_config.fsr2_translation_mode >= 3)
        observe_fsr2_dynamic_color_target(*target_draw_info);
    maybe_track_fsr2_color_candidate(context, vertex_count);
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (target_draw_info)
        begin_fsr2_transient_capture(context, *target_draw_info);
    maybe_dump_color_candidate_inputs(context, vertex_count);
    maybe_dump_same_frame_fsr2_inputs(context, vertex_count);
    // 旧翻译层 probe 停用（旧方案隔离）
#endif
#endif
#if defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
    const bool fsr2_translation_handled = try_fsr2_translation_draw(context, vertex_count, target_draw_info);
    note_family_notify(fsr2_translation_handled, target_draw_info ? &*target_draw_info : nullptr);
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    finish_fsr2_transient_capture_fallback();
#endif
    if (fsr2_translation_handled)
        return;
#endif

    if (try_hdr_sdr_tone_map_draw(context, vertex_count, [&]
        {
            g_original_draw(context, vertex_count, start_vertex_location);
        }))
        return;

#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (try_spatial_copy_draw(context, vertex_count, [&]
        {
            g_original_draw(context, vertex_count, start_vertex_location);
        }))
        return;

    if (g_config.enable_similarity_probe ||
        (g_config.trace_pixel_shader_draws && g_current_ps_hash.load(std::memory_order_relaxed) == g_config.trace_pixel_shader_hash))
        record_similarity_draw("draw", vertex_count);
#endif
#if defined(DX11FSRBRIDGE_FINAL_SCENE_PROBE)
    bool final_scene_snapshot_boundary = false;
    std::uint64_t final_scene_snapshot_frame = 0;
    final_scene_snapshot_boundary =
        matches_final_scene_boundary(vertex_count, false, final_scene_snapshot_frame);
#endif
    const bool hudless_capture_this_draw =
        (vertex_count == 3 && !g_internal_bridge_dispatch &&
         d3d12_proxy::should_capture_hudless_now() &&
         d3d12_proxy::verify_hudless_draw_target(context));
    g_original_draw(context, vertex_count, start_vertex_location);
    if (hudless_capture_this_draw)
        d3d12_proxy::capture_hudless_after_draw(context, false);
    // 2026-12-18（NPC 名牌分流）：必须在原生 draw 之后合成，避免被原生 FSR2 输出覆写擦掉。
#if defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
    if (g_config.nameplate_overlay_split && target_draw_info)
    {
        ID3D11Texture2D *pending_color = reinterpret_cast<ID3D11Texture2D *>(target_draw_info->color_resource_key);
        const std::uint32_t tok = nameplate_overlay::take_pending_token(pending_color);
        if (tok != 0)
        {
            ID3D11RenderTargetView *rtvs[2] = { nullptr, nullptr };
            ID3D11DepthStencilView *dsv = nullptr;
            context->OMGetRenderTargets(2, rtvs, &dsv);
            ID3D11Texture2D *out_tex = nullptr;
            if (rtvs[0] != nullptr)
            {
                ID3D11Resource *res = nullptr;
                rtvs[0]->GetResource(&res);
                if (res != nullptr)
                {
                    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D),
                                                      reinterpret_cast<void **>(&out_tex))) && out_tex != nullptr)
                    {
                        nameplate_overlay::composite_and_release(context, out_tex, tok);
                        out_tex->Release();
                    }
                    res->Release();
                }
            }
            if (out_tex == nullptr)
                nameplate_overlay::discard_token(tok);
            for (std::size_t i = 0; i < 2; ++i)
            {
                if (rtvs[i] != nullptr)
                    rtvs[i]->Release();
            }
            if (dsv != nullptr)
                dsv->Release();
        }
    }
#endif
#if defined(DX11FSRBRIDGE_FINAL_SCENE_PROBE)
    if (final_scene_snapshot_boundary)
        queue_final_scene_snapshot(context, final_scene_snapshot_frame);
#endif
}

HRESULT STDMETHODCALLTYPE hooked_map(ID3D11DeviceContext *context, ID3D11Resource *resource, UINT subresource, D3D11_MAP map_type, UINT map_flags, D3D11_MAPPED_SUBRESOURCE *mapped)
{
    const HRESULT hr = g_original_map(context, resource, subresource, map_type, map_flags, mapped);
    if (SUCCEEDED(hr) && resource != nullptr && mapped != nullptr && mapped->pData != nullptr)
    {
        const auto key = reinterpret_cast<std::uint64_t>(resource);
        // 仅跟踪 jitter 目标 cb0（性能：游戏每帧大量 Map/Unmap，全量跟踪导致 3 FPS）
        if (key != g_trace_ps_cb0_key.load(std::memory_order_relaxed))
            return hr;
        std::lock_guard lock(g_buffer_info_mutex);
        const auto it = g_buffer_info.find(key);
        if (it != g_buffer_info.end() && it->second.byte_width != 0)
            g_mapped_buffers[key] = { mapped->pData, it->second.byte_width };
    }
    return hr;
}

void STDMETHODCALLTYPE hooked_unmap(ID3D11DeviceContext *context, ID3D11Resource *resource, UINT subresource)
{
    if (resource != nullptr)
    {
        const auto key = reinterpret_cast<std::uint64_t>(resource);
        if (key != g_trace_ps_cb0_key.load(std::memory_order_relaxed))
        {
            g_original_unmap(context, resource, subresource);
            return;
        }
        std::lock_guard lock(g_buffer_info_mutex);
        const auto mapped_it = g_mapped_buffers.find(key);
        if (mapped_it != g_mapped_buffers.end() && mapped_it->second.data != nullptr && mapped_it->second.size != 0)
        {
            const auto *bytes = static_cast<const std::uint8_t *>(mapped_it->second.data);
            g_buffer_snapshots[key].assign(bytes, bytes + mapped_it->second.size);
            const auto info_it = g_buffer_info.find(key);
            if (info_it != g_buffer_info.end())
            {
                info_it->second.last_update_size = mapped_it->second.size;
                info_it->second.last_update_hash = fnv1a64(bytes, mapped_it->second.size);
            }
            g_mapped_buffers.erase(mapped_it);
        }
    }
    g_original_unmap(context, resource, subresource);
}

void STDMETHODCALLTYPE hooked_rs_set_viewports(ID3D11DeviceContext *context, UINT count, const D3D11_VIEWPORT *viewports)
{
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (g_config.fsr2_translation_mode == 2 && g_config.fsr2_mode2_on_demand_state)
    {
        g_original_rs_set_viewports(context, count, viewports);
        return;
    }
    if (g_config.fsr2_fast_state_tracking && g_config.fsr2_translation_mode == 2 &&
        g_mode2_fast_target_ps_hash.load(std::memory_order_relaxed) != 0)
    {
        g_original_rs_set_viewports(context, count, viewports);
        return;
    }
#endif
    {
        std::lock_guard lock(g_state_mutex);
        if (count != 0 && viewports != nullptr)
        {
            g_state.viewport_width = static_cast<std::uint32_t>(viewports[0].Width);
            g_state.viewport_height = static_cast<std::uint32_t>(viewports[0].Height);
        }
        else
        {
            g_state.viewport_width = 0;
            g_state.viewport_height = 0;
        }
    }
    g_original_rs_set_viewports(context, count, viewports);
}

void STDMETHODCALLTYPE hooked_copy_resource(ID3D11DeviceContext *context, ID3D11Resource *dst, ID3D11Resource *src)
{
    static std::atomic_uint32_t sdk234_copy_chain_logs { 0 };
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    // Release 只为 sdk234 输出链追踪 CopyResource（最多 64 条 DEBUG 日志）。
    // 2026-12-04：超过 64 条或未开启其它消费者时直接透传，避免每帧输出拷贝继续付
    // 2× read_resource_info_from_resource（QI + GetDesc + Release）与原子自增。
    const bool copy_chain_still_needed =
        g_config.log_resource_ops || g_config.hdr_composite_probe ||
        (sdk234_copy_chain_logs.load(std::memory_order_relaxed) < 64 &&
         BLOG_ENABLED(blog::Level::Debug, blog::cat::upscale));
    if (!copy_chain_still_needed)
    {
        g_original_copy_resource(context, dst, src);
        return;
    }
    const std::uint64_t sdk_output_fast = g_sdk234_output_ptr;
    const std::uint64_t sdk_tick_fast = g_sdk234_output_tick.load(std::memory_order_relaxed);
    const bool sdk_copy_candidate = g_config.ffx12 && sdk_output_fast != 0 &&
        sdk_tick_fast != 0 && GetTickCount64() - sdk_tick_fast < 300 &&
        (reinterpret_cast<std::uint64_t>(dst) == sdk_output_fast ||
         reinterpret_cast<std::uint64_t>(src) == sdk_output_fast);
    if (!sdk_copy_candidate && !g_config.log_resource_ops && !g_config.hdr_composite_probe)
    {
        g_original_copy_resource(context, dst, src);
        return;
    }
#endif
    ResourceInfo dst_info {};
    ResourceInfo src_info {};
    read_resource_info_from_resource(dst, L"copy_dst", dst_info);
    read_resource_info_from_resource(src, L"copy_src", src_info);
    // 只跟踪 SDK 刚写过的输出参与的复制，判定它是被后续链覆盖（dst）还是
    // 正常转交给显示链（src）。限量记录，避免全量 D3D11 CopyResource 日志扰动时序。
    const std::uint64_t sdk_output = g_sdk234_output_ptr;
    const std::uint64_t sdk_tick = g_sdk234_output_tick.load(std::memory_order_relaxed);
    const std::uint64_t sdk_age_ms = sdk_tick ? GetTickCount64() - sdk_tick : UINT64_MAX;
    if (g_config.ffx12 && sdk_output != 0 && sdk_age_ms < 300 &&
        (reinterpret_cast<std::uint64_t>(dst) == sdk_output ||
         reinterpret_cast<std::uint64_t>(src) == sdk_output))
    {
        const std::uint32_t n = sdk234_copy_chain_logs.fetch_add(1, std::memory_order_relaxed);
        if (n < 64)
        {
            const char *role = reinterpret_cast<std::uint64_t>(src) == sdk_output ? "src" : "dst";
            // 【谁在拷？】本钩子挂在游戏 immediate context 的 vtable 上，本桥后端自己
            // 交付输出时也是 context->CopyResource(游戏输出 ← 本桥共享输出) ⇒ **同样会
            // 经过这里**。因此 role=dst 既不等于"游戏覆盖了我们的输出"。
            // 判据：src 是否就是后端那张内部共享输出纹理（debug_output_texture，P2 起
            // 按实例、经镜像暴露）。src==our_out ⇒ 这是我们的交付拷贝；否则是游戏自己的
            // 拷贝（游戏把某张恒定 4K 纹理拷进它自己的输出/显示链）。
            const std::uint64_t our_out =
                reinterpret_cast<std::uint64_t>(ffx12::debug_output_texture());
            const std::uint64_t our_color =
                reinterpret_cast<std::uint64_t>(ffx12::debug_color_texture());
            const std::uint64_t src_bits = reinterpret_cast<std::uint64_t>(src);
            const std::uint64_t dst_bits = reinterpret_cast<std::uint64_t>(dst);
            const bool src_is_ours = our_out != 0 && src_bits == our_out;
            const bool dst_is_ours = our_out != 0 && dst_bits == our_out;
            LOG_DEBUG(blog::cat::upscale, "ffx12_copy_chain role=" + std::string(role) +
                " age_ms=" + std::to_string(sdk_age_ms) +
                " dst=" + hex64(dst_info.resource_key) +
                " src=" + hex64(src_info.resource_key) +
                " dst_dims=" + std::to_string(dst_info.width) + "x" + std::to_string(dst_info.height) +
                " src_dims=" + std::to_string(src_info.width) + "x" + std::to_string(src_info.height) +
                " origin=" + std::string(src_is_ours ? "ours_handoff" :
                                         (dst_is_ours ? "game_into_ours" : "game")) +
                " our_out=" + hex64(our_out) +
                " our_color=" + hex64(our_color));
        }
    }
    if (g_config.log_resource_ops)
        LOG_INFO(blog::cat::core, "copy_resource dst=" + hex64(dst_info.resource_key) + " src=" + hex64(src_info.resource_key));
    record_hdr_composite_copy(dst_info, src_info, "copy_resource");
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    record_color_source_copy(dst_info, src_info, "copy_resource");
#endif
    g_original_copy_resource(context, dst, src);
}

void STDMETHODCALLTYPE hooked_copy_subresource_region(ID3D11DeviceContext *context, ID3D11Resource *dst, UINT dst_subresource, UINT dst_x, UINT dst_y, UINT dst_z, ID3D11Resource *src, UINT src_subresource, const D3D11_BOX *src_box)
{
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    // Release：全部内省消费点默认关闭时直接透传（同 copy_resource 快路径模式）。
    if (!g_config.log_resource_ops && !g_config.hdr_composite_probe && !g_config.fsr2_trace_color_producers)
    {
        g_original_copy_subresource_region(context, dst, dst_subresource, dst_x, dst_y, dst_z, src, src_subresource, src_box);
        return;
    }
#endif
    ResourceInfo dst_info {};
    ResourceInfo src_info {};
    read_resource_info_from_resource(dst, L"copy_dst", dst_info);
    read_resource_info_from_resource(src, L"copy_src", src_info);
    if (g_config.log_resource_ops)
        LOG_INFO(blog::cat::core, "copy_subresource dst=" + hex64(dst_info.resource_key) + " src=" + hex64(src_info.resource_key) +
            " dst_sub=" + std::to_string(dst_subresource) + " src_sub=" + std::to_string(src_subresource));
    record_hdr_composite_copy(dst_info, src_info, "copy_subresource");
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    record_color_source_copy(dst_info, src_info, "copy_subresource");
#endif
    g_original_copy_subresource_region(context, dst, dst_subresource, dst_x, dst_y, dst_z, src, src_subresource, src_box);
}

void STDMETHODCALLTYPE hooked_update_subresource(ID3D11DeviceContext *context, ID3D11Resource *dst, UINT dst_subresource, const D3D11_BOX *dst_box, const void *src_data, UINT src_row_pitch, UINT src_depth_pitch)
{
    if (dst != nullptr && src_data != nullptr)
    {
        const auto key = reinterpret_cast<std::uint64_t>(dst);
        // 仅跟踪 jitter 目标 cb0（性能：全量跟踪导致 3 FPS；多视图新鲜度改由 sdk234 直接读回解决）
        if (key != g_trace_ps_cb0_key.load(std::memory_order_relaxed))
        {
            g_original_update_subresource(context, dst, dst_subresource, dst_box, src_data, src_row_pitch, src_depth_pitch);
            return;
        }
        std::lock_guard lock(g_buffer_info_mutex);
        const auto it = g_buffer_info.find(key);
        if (it != g_buffer_info.end())
        {
            std::uint32_t update_size = it->second.byte_width;
            if (dst_box != nullptr && dst_box->right > dst_box->left)
                update_size = dst_box->right - dst_box->left;
            it->second.last_update_size = update_size;
            it->second.last_update_hash = fnv1a64(src_data, update_size);
            const auto *bytes = static_cast<const std::uint8_t *>(src_data);
            g_buffer_snapshots[key].assign(bytes, bytes + update_size);
        }
    }

    g_original_update_subresource(context, dst, dst_subresource, dst_box, src_data, src_row_pitch, src_depth_pitch);
}

void STDMETHODCALLTYPE hooked_clear_rtv(ID3D11DeviceContext *context, ID3D11RenderTargetView *rtv, const FLOAT color[4])
{
    if (g_config.dx11_on12_swapchain)
    {
        ResourceInfo info {};
        read_resource_info(rtv, L"rtv", info);
        if (g_config.log_resource_ops)
            LOG_INFO(blog::cat::core, "clear_rtv res=" + hex64(info.resource_key) + " size=" + std::to_string(info.width) + "x" + std::to_string(info.height) +
                " fmt=" + format_string(info.format) + " color=(" +
                std::to_string(color[0]) + "," + std::to_string(color[1]) + "," + std::to_string(color[2]) + "," + std::to_string(color[3]) + ")");
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
        record_color_source_copy(info, {}, "clear_rtv");
#endif
    }
    g_original_clear_rtv(context, rtv, color);
}

void STDMETHODCALLTYPE hooked_clear_dsv(ID3D11DeviceContext *context, ID3D11DepthStencilView *dsv, UINT flags, FLOAT depth, UINT8 stencil)
{
    if (g_config.dx11_on12_swapchain)
    {
        ResourceInfo info {};
        read_resource_info(dsv, L"dsv", info);
        if (g_config.log_resource_ops)
            LOG_INFO(blog::cat::core, "clear_dsv res=" + hex64(info.resource_key) + " size=" + std::to_string(info.width) + "x" + std::to_string(info.height) +
                " fmt=" + format_string(info.format) + " flags=" + std::to_string(flags) +
                " depth=" + std::to_string(depth) + " stencil=" + std::to_string(stencil));
    }
    g_original_clear_dsv(context, dsv, flags, depth, stencil);
}

void STDMETHODCALLTYPE hooked_ps_set_samplers(
    ID3D11DeviceContext *context, UINT start_slot, UINT count, ID3D11SamplerState *const *samplers)
{
    sampler_mip_bias::on_ps_set_samplers(
        context, start_slot, count, samplers,
        g_original_ps_set_samplers);
}

void install_context_hooks(ID3D11DeviceContext *context)
{
    if (context == nullptr)
    {
        // 2026-11-22（消除取证盲区）：issue #19 的 context 钩子是否装上，此前是唯一没有
        // 任何日志可证的分支 —— 这里静默 return，而 context 上的 draw / draw_indexed /
        // om_set_render_targets 正是渲染接管的主功能钩子。
        // 注意：D3D11CreateDevice 的 ppImmediateContext 允许传 nullptr（合法用法），
        // 所以这不是「必然的错误」；但它恰恰是缺的那条证据，故用 WARN（每进程最多几次）。
        LOG_WARN(blog::cat::hook, "hook_install_skipped what=context reason=null_instance");
        return;
    }

    void **vtable = *reinterpret_cast<void ***>(context);
    if (g_original_vs_set_constant_buffers == nullptr)
        g_original_vs_set_constant_buffers = reinterpret_cast<vs_set_constant_buffers_fn>(vtable[k_idx_vs_set_constant_buffers]);
    if (g_original_vs_set_shader == nullptr)
        g_original_vs_set_shader = reinterpret_cast<vs_set_shader_fn>(vtable[k_idx_vs_set_shader]);
    if (g_original_ps_set_shader_resources == nullptr)
        g_original_ps_set_shader_resources = reinterpret_cast<ps_set_shader_resources_fn>(vtable[k_idx_ps_set_shader_resources]);
    if (g_original_ps_set_shader == nullptr)
        g_original_ps_set_shader = reinterpret_cast<ps_set_shader_fn>(vtable[k_idx_ps_set_shader]);
    if (g_original_ps_set_samplers == nullptr)
        g_original_ps_set_samplers = reinterpret_cast<ps_set_samplers_fn>(vtable[k_idx_ps_set_samplers]);
    if (g_original_ps_set_constant_buffers == nullptr)
        g_original_ps_set_constant_buffers = reinterpret_cast<ps_set_constant_buffers_fn>(vtable[k_idx_ps_set_constant_buffers]);
    if (g_original_cs_set_shader_resources == nullptr)
        g_original_cs_set_shader_resources = reinterpret_cast<cs_set_shader_resources_fn>(vtable[k_idx_cs_set_shader_resources]);
    if (g_original_cs_set_uavs == nullptr)
        g_original_cs_set_uavs = reinterpret_cast<cs_set_uavs_fn>(vtable[k_idx_cs_set_uavs]);
    if (g_original_cs_set_shader == nullptr)
        g_original_cs_set_shader = reinterpret_cast<cs_set_shader_fn>(vtable[k_idx_cs_set_shader]);
    if (g_original_om_set_render_targets == nullptr)
        g_original_om_set_render_targets = reinterpret_cast<om_set_render_targets_fn>(vtable[k_idx_om_set_render_targets]);
    if (g_original_om_set_render_targets_and_uavs == nullptr)
    {
        g_original_om_set_render_targets_and_uavs =
            reinterpret_cast<om_set_render_targets_and_uavs_fn>(vtable[k_idx_om_set_render_targets_and_uavs]);
    }
    if (g_original_om_set_blend_state == nullptr)
        g_original_om_set_blend_state = reinterpret_cast<om_set_blend_state_fn>(vtable[k_idx_om_set_blend_state]);
    if (g_original_dispatch == nullptr)
        g_original_dispatch = reinterpret_cast<dispatch_fn>(vtable[k_idx_dispatch]);
    if (g_original_draw_indexed == nullptr)
        g_original_draw_indexed = reinterpret_cast<draw_indexed_fn>(vtable[k_idx_draw_indexed]);
    if (g_original_draw == nullptr)
        g_original_draw = reinterpret_cast<draw_fn>(vtable[k_idx_draw]);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    if (g_original_draw_indexed_instanced == nullptr)
        g_original_draw_indexed_instanced =
            reinterpret_cast<draw_indexed_instanced_fn>(vtable[k_idx_draw_indexed_instanced]);
    if (g_original_draw_instanced == nullptr)
        g_original_draw_instanced =
            reinterpret_cast<draw_instanced_fn>(vtable[k_idx_draw_instanced]);
#endif
    if (g_original_map == nullptr)
        g_original_map = reinterpret_cast<map_fn>(vtable[k_idx_map]);
    if (g_original_unmap == nullptr)
        g_original_unmap = reinterpret_cast<unmap_fn>(vtable[k_idx_unmap]);
    if (g_original_rs_set_viewports == nullptr)
        g_original_rs_set_viewports = reinterpret_cast<rs_set_viewports_fn>(vtable[k_idx_rs_set_viewports]);
    if (g_original_copy_subresource_region == nullptr)
        g_original_copy_subresource_region = reinterpret_cast<copy_subresource_region_fn>(vtable[k_idx_copy_subresource_region]);
    if (g_original_copy_resource == nullptr)
        g_original_copy_resource = reinterpret_cast<copy_resource_fn>(vtable[k_idx_copy_resource]);
    if (g_original_update_subresource == nullptr)
        g_original_update_subresource = reinterpret_cast<update_subresource_fn>(vtable[k_idx_update_subresource]);
    if (g_original_cs_set_constant_buffers == nullptr)
        g_original_cs_set_constant_buffers = reinterpret_cast<cs_set_constant_buffers_fn>(vtable[k_idx_cs_set_constant_buffers]);
    if (g_original_clear_rtv == nullptr)
        g_original_clear_rtv = reinterpret_cast<clear_rtv_fn>(vtable[k_idx_clear_rtv]);
    if (g_original_clear_dsv == nullptr)
        g_original_clear_dsv = reinterpret_cast<clear_dsv_fn>(vtable[k_idx_clear_dsv]);

    // 2026-12-04（CPU 热路径精简）：在安装 context 钩子时一次性确保其所属设备的
    // CreateTexture2D 钩子就位（D3D11 context 与 device 终生一对一绑定），不再依赖
    // 每次 OMSetRenderTargets 调用来兜底。
    ensure_context_device_texture_hook(context);

    std::vector<std::pair<std::size_t, void *>> patches {
        { k_idx_ps_set_shader, reinterpret_cast<void *>(&hooked_ps_set_shader) },
        { k_idx_draw_indexed, reinterpret_cast<void *>(&hooked_draw_indexed) },
        { k_idx_draw, reinterpret_cast<void *>(&hooked_draw) },
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
        { k_idx_draw_indexed_instanced, reinterpret_cast<void *>(&hooked_draw_indexed_instanced) },
        { k_idx_draw_instanced, reinterpret_cast<void *>(&hooked_draw_instanced) },
#endif
    };
    if (need_cb0_tracking_hooks())
    {
        patches.insert(patches.end(), {
            { k_idx_map, reinterpret_cast<void *>(&hooked_map) },
            { k_idx_unmap, reinterpret_cast<void *>(&hooked_unmap) },
            { k_idx_update_subresource, reinterpret_cast<void *>(&hooked_update_subresource) },
        });
    }
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    // Release on-demand 默认模式（mode==2 && on_demand_state）下，PSSetShaderResources /
    // PSSetConstantBuffers / RSSetViewports / OMSetRenderTargets* 钩子函数体本身就是
    // 判断启动期常量后直接转发原函数；这里直接不 patch 这些高频槽位，减少每帧数千次
    // 间接封装调用（上方 g_original_* 仍已采集，内部回放与色调映射路径不受影响）。
    // 说明（诚实记录）：帧数收益尚未经无诊断构建 + PresentMon 实测。
    const bool release_on_demand_minimal =
        g_config.fsr2_translation_mode == 2 && g_config.fsr2_mode2_on_demand_state;
    if (!release_on_demand_minimal)
    {
        patches.insert(patches.end(), {
            { k_idx_ps_set_shader_resources, reinterpret_cast<void *>(&hooked_ps_set_shader_resources) },
            { k_idx_ps_set_constant_buffers, reinterpret_cast<void *>(&hooked_ps_set_constant_buffers) },
            { k_idx_rs_set_viewports, reinterpret_cast<void *>(&hooked_rs_set_viewports) },
        });
    }
    // 2026-12-18（NPC 名牌分流）：只额外挂 OMSetRenderTargets* 两个槽位同步 RTV[0] 归属；
    // 2026-12-20（Phase 2B）：Ffx12FrameGen && Ffx12FrameGenHudless 同样需要追踪后缓冲绑定。
    // 不因本功能挂回 PSSetShaderResources / PSSetConstantBuffers / RSSetViewports 三个高频钩子。
    const bool need_hudless_rtv_hook =
        g_config.ffx12_frame_gen && g_config.ffx12_frame_gen_hudless &&
        ffx12::backend() == ffx12::BackendKind::Native;
    const bool need_dlssg_sdr_ui_hooks =
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
        g_config.ngx_dlssg_on;
#else
        false;
#endif
    if (!release_on_demand_minimal || g_config.nameplate_overlay_split ||
        need_hudless_rtv_hook || need_dlssg_sdr_ui_hooks)
    {
        patches.emplace_back(k_idx_om_set_render_targets,
                             reinterpret_cast<void *>(&hooked_om_set_render_targets));
    }
    if (!release_on_demand_minimal || g_config.dx11_on12_swapchain ||
        g_config.nameplate_overlay_split || need_hudless_rtv_hook || need_dlssg_sdr_ui_hooks)
    {
        patches.emplace_back(k_idx_om_set_render_targets_and_uavs,
                             reinterpret_cast<void *>(&hooked_om_set_render_targets_and_uavs));
    }
    if (need_dlssg_sdr_ui_hooks || need_hudless_rtv_hook)
    {
        patches.emplace_back(k_idx_om_set_blend_state,
                             reinterpret_cast<void *>(&hooked_om_set_blend_state));
    }
    if (!release_on_demand_minimal || g_config.log_resource_ops || g_config.hdr_composite_probe ||
        BLOG_ENABLED(blog::Level::Debug, blog::cat::upscale))
    {
        patches.emplace_back(k_idx_copy_resource, reinterpret_cast<void *>(&hooked_copy_resource));
    }
#else
    patches.insert(patches.end(), {
        { k_idx_ps_set_shader_resources, reinterpret_cast<void *>(&hooked_ps_set_shader_resources) },
        { k_idx_ps_set_constant_buffers, reinterpret_cast<void *>(&hooked_ps_set_constant_buffers) },
        { k_idx_om_set_render_targets, reinterpret_cast<void *>(&hooked_om_set_render_targets) },
        { k_idx_om_set_render_targets_and_uavs, reinterpret_cast<void *>(&hooked_om_set_render_targets_and_uavs) },
        { k_idx_rs_set_viewports, reinterpret_cast<void *>(&hooked_rs_set_viewports) },
        { k_idx_copy_resource, reinterpret_cast<void *>(&hooked_copy_resource) },
        { k_idx_vs_set_constant_buffers, reinterpret_cast<void *>(&hooked_vs_set_constant_buffers) },
        { k_idx_vs_set_shader, reinterpret_cast<void *>(&hooked_vs_set_shader) },
        { k_idx_cs_set_shader_resources, reinterpret_cast<void *>(&hooked_cs_set_shader_resources) },
        { k_idx_cs_set_uavs, reinterpret_cast<void *>(&hooked_cs_set_uavs) },
        { k_idx_cs_set_shader, reinterpret_cast<void *>(&hooked_cs_set_shader) },
        { k_idx_cs_set_constant_buffers, reinterpret_cast<void *>(&hooked_cs_set_constant_buffers) },
        { k_idx_dispatch, reinterpret_cast<void *>(&hooked_dispatch) },
        { k_idx_copy_subresource_region, reinterpret_cast<void *>(&hooked_copy_subresource_region) },
        { k_idx_clear_rtv, reinterpret_cast<void *>(&hooked_clear_rtv) },
        { k_idx_clear_dsv, reinterpret_cast<void *>(&hooked_clear_dsv) },
    });
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    if (g_config.ngx_dlssg_on)
    {
        patches.emplace_back(k_idx_om_set_blend_state,
                             reinterpret_cast<void *>(&hooked_om_set_blend_state));
    }
#endif
#endif
    if (need_ps_set_samplers_hook())
    {
        patches.emplace_back(k_idx_ps_set_samplers, reinterpret_cast<void *>(&hooked_ps_set_samplers));
    }
    // 2026-12-23（SDR 独立 UI 重定向）：在 patch vtable 前注入原始未挂钩 OM 函数指针（零重入）。
    d3d12_proxy::set_d3d11_orig_fns(
        g_original_om_set_render_targets,
        g_original_om_set_render_targets_and_uavs,
        g_original_om_set_blend_state);
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    // 必须在 clone_and_patch_vtable 之前注入原始未挂钩虚函数指针（零重入）。
    ngx_dlssg::set_d3d11_orig_fns(
        g_original_draw,
        g_original_om_set_blend_state,
        g_original_om_set_render_targets);
#endif
    clone_and_patch_vtable(context, context_vtable_size(context), patches, "context");
    // 2026-12-18（NPC 名牌分流）：登记分流/合成回调与原始未挂钩函数指针（零递归重入）。
    nameplate_overlay::configure(
        g_config.nameplate_overlay_split,
        g_original_om_set_render_targets,
        g_original_draw,
        [](const std::string &line)
        {
            LOG_INFO(blog::cat::core, line);
        });
    ffx12::set_overlay_callbacks(&nameplate_overlay::composite_and_release,
                                 &nameplate_overlay::discard_token);
    nameplate_overlay::set_hires_enabled(g_config.nameplate_overlay_hires);
}

HRESULT STDMETHODCALLTYPE hooked_create_buffer(ID3D11Device *device, const D3D11_BUFFER_DESC *desc, const D3D11_SUBRESOURCE_DATA *initial_data, ID3D11Buffer **buffer)
{
    const HRESULT hr = g_original_create_buffer(device, desc, initial_data, buffer);
    // Only constant buffers are tracked: every consumer of g_buffer_info /
    // g_buffer_snapshots (cb0 signature check, jitter readback, diagnostics)
    // operates on constant buffers, and snapshotting vertex/index/structured
    // buffers would retain their full contents for the process lifetime.
    if (SUCCEEDED(hr) && desc != nullptr && buffer != nullptr && *buffer != nullptr &&
        (desc->BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0)
    {
        BufferInfo info {};
        info.resource_key = reinterpret_cast<std::uint64_t>(*buffer);
        info.byte_width = desc->ByteWidth;
        info.bind_flags = desc->BindFlags;
        info.usage = desc->Usage;
        if (initial_data != nullptr && initial_data->pSysMem != nullptr && desc->ByteWidth != 0)
        {
            info.last_update_size = desc->ByteWidth;
            info.last_update_hash = fnv1a64(initial_data->pSysMem, desc->ByteWidth);
        }

        std::lock_guard lock(g_buffer_info_mutex);
        g_buffer_info[info.resource_key] = info;
        if (initial_data != nullptr && initial_data->pSysMem != nullptr && desc->ByteWidth != 0)
        {
            const auto *bytes = static_cast<const std::uint8_t *>(initial_data->pSysMem);
            g_buffer_snapshots[info.resource_key] = std::vector<std::uint8_t>(bytes, bytes + desc->ByteWidth);
        }
    }
    return hr;
}

// ---- 输入颜色零拷贝（2026-11-28，L2 #24② Stage 1，opt-in Ffx12ZeroCopy）----
// 桥这一侧只做一件事：给**游戏自己创建**的颜色纹理注入
// D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE(0x802)，让
// Ffx12Backend 能直接 OpenSharedHandle 读取它，从而跳过输入 CopyResource。
// 为什么不复用后端自己建的 tex_color：那张是后端新建的落地纹理，游戏每帧必须
// CopyResource 写进去 —— 零拷贝要省掉的正是这次拷贝，所以必须在源头（游戏纹理）上动手。

// 预算硬上限（张数 + 字节）：注入的纹理由游戏持有、我们观测不到它的销毁时机，所以必须有
// 上限，否则会随分辨率与重开局无限累积；到达上限后停止注入并计数，不再重试。常量与计数器
// 见文件上方全局区（k_zc_max_textures / g_zc_marked 等，日志行要先用）。
// 张数上限 16 的依据（2026-11-28 实测：`zc_mark_of_input` 从 2 递增到 5，即每批 3 张、真实
// 输入是**每批第 2 张**）⇒ 输入序号 2、5、8、11、14…；上限 8 只覆盖前两批（第 3 批输入=8
// 仍在限内，第 4 批输入=11 超限 ⇒ 静默退化为全拷贝，日志只剩 zc_in=0 而看不出原因）⇒ 16 张
// 覆盖 5 批、输入到 14，正好留一批余量。
// 字节上限保持 256 MiB：1080p 每张 1920×1080×4 B ≈ 8.29 MB ⇒ 16 张 ≈ 132.7 MB < 256 MB
// （先撞张数）；1440p 渲染尺寸每张 ≈ 14.06 MB ⇒ 256 MiB 允许 18 张（仍是张数先触顶）。
// 按**指针**查这张纹理是第几号 mark（0 = 不在表里 / 已失效，含指针为空）。
// 读顺序：先 acquire 读已认领槽数、再逐项 acquire 读指针；写入方保证「先写 index、再 release
// 写指针」⇒ 只要读到指针，配套的 index 一定已可见。
std::uint32_t zc_mark_index_of(const ID3D11Texture2D *texture)
{
    if (texture == nullptr)
        return 0;
    const std::uint32_t registered = g_zc_marks_registered.load(std::memory_order_acquire);
    const std::uint32_t scan = registered < k_zc_mark_table_capacity ? registered : k_zc_mark_table_capacity;
    for (std::uint32_t i = 0; i < scan; ++i)
    {
        if (g_zc_marks[i].texture.load(std::memory_order_acquire) != texture)
            continue;
        // 命中后必须再校验「这张纹理现在仍是共享 NT 纹理」，否则观测值会撒谎：本表**不清理**
        // （没有纹理销毁钩子），纹理销毁后地址可被**新**纹理复用 ⇒ 单看指针会把旧序号报给
        // 一张无关的新纹理。判据用 0x802：真正被注入过的纹理一定带 SHARED_NTHANDLE。
        // 注意校验的是**调用方传进来的活指针**（此处它一定还活着），不解引用表条目。
        D3D11_TEXTURE2D_DESC live_desc {};
        const_cast<ID3D11Texture2D *>(texture)->GetDesc(&live_desc);
        if ((live_desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) == 0)
            return 0;
        return g_zc_marks[i].index.load(std::memory_order_relaxed);
    }
    return 0;
}

// 注册一张刚注入成功的纹理。
// ① **同址已在表里 ⇒ 覆盖该槽的 index、不新增条目**：纹理销毁后地址可被新纹理复用，若新增
//   条目，查表时旧条目（同指针）会先命中、把新序号遮蔽掉（表现是序号一直停在上一个）。
// ② 新条目由 `fetch_add(1)` 认领槽位（并发下不会两个写者抢同一槽）；**顺序固定**：先写 index
//   ⇒ 再 release 写指针，读者读到指针就一定能读到配套 index。注册计数在认领时就递增 ⇒ 读者
//   可能短暂扫到「计数已含、指针仍为空」的槽，比较即失败、跳过，无副作用。
// ③ 极端并发下最坏**丢一条观测记录**（两个创建线程同时注册），不影响注入与预算（那些是
//   独立的原子计数）。表满同样只丢观测（上限 16 张、容量 32，余量足够、实际到不了）。
void zc_register_mark(ID3D11Texture2D *texture, std::uint32_t index)
{
    if (texture == nullptr)
        return;
    const std::uint32_t registered = g_zc_marks_registered.load(std::memory_order_acquire);
    const std::uint32_t scan = registered < k_zc_mark_table_capacity ? registered : k_zc_mark_table_capacity;
    for (std::uint32_t i = 0; i < scan; ++i)
    {
        if (g_zc_marks[i].texture.load(std::memory_order_acquire) == texture)
        {
            // 同址复用：只改序号，指针与槽位不变（读者按指针比，不会看到中间态）
            g_zc_marks[i].index.store(index, std::memory_order_relaxed);
            return;
        }
    }
    // 2026-12-04（OPEN-ISSUES §13）：预算改为活跃回收后，长会话累计标记张数会超过 32 ⇒
    // 满表时按取模环形覆写最老槽位，避免第 33 张起 zc_mark_of_input 永久报 0。
    const std::uint32_t seq = g_zc_marks_registered.fetch_add(1, std::memory_order_acq_rel);
    const std::uint32_t slot = seq % k_zc_mark_table_capacity;
    g_zc_marks[slot].index.store(index, std::memory_order_relaxed);
    g_zc_marks[slot].texture.store(texture, std::memory_order_release);
}

// 预算耗尽到底撞的是哪个上限 —— 四态。`Both` 必须**可达**：所以两个判据必须先各算一次
// （按「撞张数就先 return」的写法，字节判据根本没算，`Both` 永远不可达 ⇒ 四态是假的）。
// 数值前提（张数上限 16 时）：`Both` 要求「张数与字节同时超」= 17 × 单张字节 > 256 MiB ⇔
// 单张 ≥ 15.06 MB，即 4K 级（3840×2160×4 B ≈ 33.2 MB/张，17 张 ≈ 564 MB）。1920×1080 每张
// ≈ 8.3 MB、16 张 132.7 MB ⇒ 1080p 下只可能出现 `textures`；1440p 渲染 ≈ 14.06 MB/张、16 张
// 225 MB 仍 < 256 MiB ⇒ 同样只出现 `textures`；`bytes`/`textures+bytes` 只在 4K 及以上出现。
enum class ZcLimit
{
    None,
    Textures,
    Bytes,
    Both,
};

// 预留一张纹理的活跃在位预算。失败时返回撞到的上限（供 zc_budget_exhausted 的 limit= 字段）。
// 调用方在 CreateTexture2D 失败或未返回纹理对象时必须调 zc_rollback_budget() 归还；
// 创建成功后挂载 ZcBudgetToken（SetPrivateDataInterface），由纹理真实销毁时自动归还。
ZcLimit zc_reserve_budget(std::uint64_t bytes)
{
    const std::uint32_t reserved = g_zc_reserved.fetch_add(1, std::memory_order_relaxed) + 1;
    // 两个上限都先各算一次，不短路：否则 limit= 的 Both 永远打不出来（见 ZcLimit 注释）。
    const bool over_textures = reserved > k_zc_max_textures;
    std::uint64_t current = g_zc_reserved_bytes.load(std::memory_order_relaxed);
    const bool over_bytes = current + bytes > k_zc_max_bytes;
    if (over_textures || over_bytes)
    {
        g_zc_reserved.fetch_sub(1, std::memory_order_relaxed);
        if (over_textures && over_bytes)
            return ZcLimit::Both;
        return over_textures ? ZcLimit::Textures : ZcLimit::Bytes;
    }
    for (;;)
    {
        if (g_zc_reserved_bytes.compare_exchange_weak(current, current + bytes, std::memory_order_relaxed))
            return ZcLimit::None;
        // CAS 竞争：别人先占了字节额度 ⇒ 这一轮才看见超限。此处张数未超 ⇒ 只可能是 Bytes
        // （准确反映「挡住它的是字节上限」，不需要也不该再判 Both）。
        if (current + bytes > k_zc_max_bytes)
        {
            g_zc_reserved.fetch_sub(1, std::memory_order_relaxed);
            return ZcLimit::Bytes;
        }
    }
}

void zc_rollback_budget(std::uint64_t bytes)
{
    // 先扣字节再扣张数：与 zc_reserve_budget（先加张数再加字节）反序，避免释放窗口内新预留
    // 通过张数检查却仍看到旧字节数。
    g_zc_reserved_bytes.fetch_sub(bytes, std::memory_order_relaxed);
    g_zc_reserved.fetch_sub(1, std::memory_order_relaxed);
}

// 2026-12-04（OPEN-ISSUES §13）：挂在注入纹理私有接口槽上的弱生命周期令牌。
// 为什么用 SetPrivateDataInterface：
//   - 不增加纹理的强引用（零泄漏风险）；游戏与后端全部 Release 该纹理、D3D11 销毁纹理对象时，
//     自动调用本对象的 Release()（1→0），实时把该张纹理占用的活跃张数与字节预算归还；
//   - 回调内严禁取锁、打日志或访问全局容器（仅做原子减与 delete this），避免在任意线程或持锁
//     释放纹理时产生死锁与热路径扰动。
// {8F4D2A71-6C3E-4B19-9A55-2E7B1C84D306}
constexpr GUID k_zc_budget_token_guid =
{ 0x8f4d2a71, 0x6c3e, 0x4b19, { 0x9a, 0x55, 0x2e, 0x7b, 0x1c, 0x84, 0xd3, 0x06 } };

class ZcBudgetToken final : public IUnknown
{
public:
    explicit ZcBudgetToken(std::uint64_t bytes) noexcept
        : m_bytes(bytes)
    {
    }

    // SetPrivateDataInterface 失败时调用：撤销回收动作，使 Release 仅释放本对象而不误扣活纹理预算。
    void disarm() noexcept
    {
        m_released.store(true, std::memory_order_relaxed);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv_object) noexcept override
    {
        if (ppv_object == nullptr)
            return E_POINTER;
        if (riid == IID_IUnknown)
        {
            *ppv_object = static_cast<IUnknown *>(this);
            AddRef();
            return S_OK;
        }
        *ppv_object = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return m_ref.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG next = m_ref.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (next == 0)
        {
            if (!m_released.exchange(true, std::memory_order_relaxed))
            {
                zc_rollback_budget(m_bytes);
                g_zc_reclaimed.fetch_add(1, std::memory_order_relaxed);
            }
            delete this;
        }
        return next;
    }

private:
    std::atomic<ULONG> m_ref { 1 };
    std::uint64_t m_bytes = 0;
    std::atomic_bool m_released { false };
};

#if defined(DX11FSRBRIDGE_ENABLE_NGX)
// 2026-12-24（路线 A 生产化）：16-bit 精度升格登记表与生命周期令牌（仅 NGX 构型编译）。
// 为什么永生长存：IUnknown::Release 可能在 DLL_PROCESS_DETACH 期间触发，函数内静态指针永不析构，
// 避免静态析构顺序导致的 use-after-free；令牌回调内只做无锁 CAS，不取锁、不打日志。
std::atomic<std::uint32_t> g_mv16_upgraded_logged { 0 };
std::atomic<std::uint32_t> g_mv16_fallback_logged { 0 };
std::atomic<std::uint32_t> g_mv16_view_fail_logged { 0 };
std::atomic<std::uint32_t> g_mv16_unexpected_view_logged { 0 };

mv_precision::Tracker &mv_precision_tracker() noexcept
{
    static auto *tracker = new mv_precision::Tracker();
    return *tracker;
}

constexpr GUID k_mv16_track_token_guid =
{ 0x6b3a91d4, 0x2f47, 0x4c8e, { 0xa1, 0x73, 0x5e, 0x90, 0xc4, 0x2d, 0x8b, 0x15 } };

class Mv16TrackToken final : public IUnknown
{
public:
    Mv16TrackToken(std::size_t slot, std::uint64_t ptr) noexcept
        : m_slot(slot), m_ptr(ptr)
    {
    }

    // 未成功挂接（SetPrivateDataInterface 失败）或创建失败时调用：撤销回收动作。
    void disarm() noexcept
    {
        m_released.store(true, std::memory_order_relaxed);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv_object) noexcept override
    {
        if (ppv_object == nullptr)
            return E_POINTER;
        if (riid == IID_IUnknown)
        {
            *ppv_object = static_cast<IUnknown *>(this);
            AddRef();
            return S_OK;
        }
        *ppv_object = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return m_ref.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG next = m_ref.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (next == 0)
        {
            if (!m_released.exchange(true, std::memory_order_relaxed))
                mv_precision_tracker().erase_slot(m_slot, m_ptr);
            delete this;
        }
        return next;
    }

private:
    std::atomic<ULONG> m_ref { 1 };
    std::size_t m_slot = 0;
    std::uint64_t m_ptr = 0;
    std::atomic_bool m_released { false };
};
#endif

// 预算耗尽的一次性留痕。没有这一行，日志里只会看到前 16 张 zc_mark、之后全是
// zc_in=0，看起来像"零拷贝只生效了几张就坏了"——必须说明是预算封顶而不是失败。
// 字段口径（§五.6：累计值 / 当时值写进字段名，不许含糊）：
//   marked_total        —— 累计注入成功张数
//   reserved_now        —— 当时活跃在位预留张数（含尚未创建成功的）
//   reserved_bytes_now  —— 当时活跃在位预留字节数
//   reclaimed_total     —— 累计因纹理销毁而自动回收的张数
//   skipped_total       —— 累计因预算放弃注入的次数（本行只在第 1 次打印，故通常为 1）
//   limit               —— 挡住的到底是哪个上限：textures / bytes / textures+bytes（None 时为 none）
void zc_note_budget_skip(ZcLimit limit)
{
    const std::uint32_t skipped = g_zc_skipped.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!g_zc_budget_exhausted_logged.exchange(true, std::memory_order_relaxed))
    {
        // 四态各给一个名字；`None` 显式写 none（兜底落进 textures 会让这条日志撒谎）
        const char *limit_name = limit == ZcLimit::Both ? "textures+bytes"
            : (limit == ZcLimit::Bytes ? "bytes"
            : (limit == ZcLimit::Textures ? "textures" : "none"));
        LOG_INFO(blog::cat::core, "zc_budget_exhausted marked_total=" +
            std::to_string(g_zc_marked.load(std::memory_order_relaxed)) +
            " reserved_now=" + std::to_string(g_zc_reserved.load(std::memory_order_relaxed)) +
            " reserved_bytes_now=" + std::to_string(g_zc_reserved_bytes.load(std::memory_order_relaxed)) +
            " reclaimed_total=" + std::to_string(g_zc_reclaimed.load(std::memory_order_relaxed)) +
            " skipped_total=" + std::to_string(skipped) +
            " limit=" + limit_name +
            " limit_textures=" + std::to_string(k_zc_max_textures) +
            " limit_bytes=" + std::to_string(k_zc_max_bytes));
    }
}

// 注入候选判据（只对"最终要传下去的 desc"判定：native_ldr 改写后的 effective_desc）：
// 每条都来自 GpuInteropProbe P4 验证过的边界（bind=0x28 + 23/TYPELESS 可跨 API 共享读）。
bool zc_input_candidate(const D3D11_TEXTURE2D_DESC &candidate, std::uint32_t backbuffer_width)
{
    if (candidate.Usage != D3D11_USAGE_DEFAULT || candidate.CPUAccessFlags != 0 ||
        candidate.MiscFlags != 0)
        return false;
    if (candidate.MipLevels != 1 || candidate.ArraySize != 1 || candidate.SampleDesc.Count != 1)
        return false;
    if (candidate.Format != DXGI_FORMAT_R10G10B10A2_TYPELESS)
        return false;
    if ((candidate.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE)) !=
        (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE))
        return false;
    if (candidate.Width < 1280 || candidate.Height < 720)
        return false;
    // 已知 backbuffer 尺寸时只认**渲染尺寸**那张。backbuffer 本身也常是 23/RTV|SRV，
    // 宽度相同；把它也标了，后端会拿 backbuffer 当 FSR 输入（render==display 时
    // 看不出错，一旦开渲染缩放就是错帧内容）。
    if (backbuffer_width > 0 && candidate.Width >= backbuffer_width)
        return false;
    return true;
}

// 输出零拷贝注入候选判据（2026-11-28，L2 Stage 2 opt-in Ffx12ZeroCopyOutput）。
// 观测到的目标形态（实测，Stage 2 观测轮）：游戏自己 CreateTexture2D 的离屏输出 RT，
//   23/R10G10B10A2_TYPELESS、3840×2160（=display 尺寸）、bind=0xA8（RT|SRV|UAV）、misc=0、
//   单 mip / 单 array / 单 sample；日志 `zc_out_desc … created=1 … reg_bind=0xA8`。
// ★ 与输入候选互斥：输出要求 Width == backbuffer 且 bind 含 RT；输入要求 Width < backbuffer
//   （backbuffer 尺寸未知时输入侧放过、输出侧必拒）⇒ 同一张纹理不可能同时被两处注入。
// ★ **绝不改 BindFlags**：UAV 位本来就有（bind 0xA8），只补 SHARED|SHARED_NTHANDLE(0x802)，
//   与输入侧同一手法 —— 改 bind 会改变游戏自己的视图可用性。
// ★ 要求 MiscFlags == 0（原样）：已经带共享标志的纹理（游戏自己共享的、或已注入过的）不再处理，
//   否则会重复标记、且无法区分「是桥注入的还是游戏自己共享的」。
bool zc_output_candidate(const D3D11_TEXTURE2D_DESC &candidate, std::uint32_t backbuffer_width,
    std::uint32_t backbuffer_height)
{
    if (candidate.Usage != D3D11_USAGE_DEFAULT || candidate.CPUAccessFlags != 0 ||
        candidate.MiscFlags != 0)
        return false;
    if (candidate.MipLevels != 1 || candidate.ArraySize != 1 || candidate.SampleDesc.Count != 1)
        return false;
    if (candidate.Format != DXGI_FORMAT_R10G10B10A2_TYPELESS)
        return false;
    // 允许含 UAV（实测 bind=0xA8）——**不检查也不改**该位：少这个位时后端会用 `reason=uav`
    // 如实报出来（那条 failure 归因比在这里静默拒绝更有诊断价值，观测轮也据此确认过 bind）。
    if ((candidate.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE)) !=
        (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE))
        return false;
    // display 尺寸必须已知且精确相等：分辨率切换的那一帧尺寸未同步，宁可这一帧不注入。
    if (backbuffer_width == 0 || backbuffer_height == 0)
        return false;
    if (candidate.Width != backbuffer_width || candidate.Height != backbuffer_height)
        return false;
    return true;
}

HRESULT STDMETHODCALLTYPE hooked_create_texture_2d(ID3D11Device *device, const D3D11_TEXTURE2D_DESC *desc, const D3D11_SUBRESOURCE_DATA *initial_data, ID3D11Texture2D **texture)
{
    if (g_config.native_ldr_final_target_unorm && desc != nullptr)
    {
        const std::uint32_t observed_index = g_native_ldr_texture_create_observed_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (observed_index <= 16)
        {
            LOG_INFO(blog::cat::core, std::string("native_ldr_texture_create_observed index=") + std::to_string(observed_index) +
                " device=" + hex64(reinterpret_cast<std::uintptr_t>(device)) +
                " format=" + describe_dxgi_format(desc->Format) +
                " size=" + std::to_string(desc->Width) + "x" + std::to_string(desc->Height) +
                " bind=" + hex64(desc->BindFlags));
        }
    }
    D3D11_TEXTURE2D_DESC effective_texture_desc {};
    const D3D11_TEXTURE2D_DESC *effective_desc = desc;
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    // 2026-12-24（路线 A 生产化）：仅 NgxMvPrecisionUpgrade=1 且当前后端为 NGX 时，
    // 将 motion/color 共享池升格为 R16G16B16A16_UNORM；native 后端严禁升格以免影响未改动的 Ffx12Backend。
    D3D11_TEXTURE2D_DESC mv16_texture_desc {};
    bool mv16_upgraded_attempt = false;
    if (g_config.ngx_mv_precision_upgrade &&
        ffx12::backend() == ffx12::BackendKind::Ngx &&
        effective_desc != nullptr)
    {
        const mv_precision::TextureCandidateDesc cand {
            effective_desc->Width,
            effective_desc->Height,
            effective_desc->MipLevels,
            effective_desc->ArraySize,
            static_cast<std::uint32_t>(effective_desc->Format),
            effective_desc->SampleDesc.Count,
            static_cast<std::uint32_t>(effective_desc->Usage),
            effective_desc->BindFlags,
            effective_desc->CPUAccessFlags,
            effective_desc->MiscFlags,
        };
        if (mv_precision::is_upgrade_candidate(cand))
        {
            mv16_texture_desc = *effective_desc;
            mv16_texture_desc.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
            effective_desc = &mv16_texture_desc;
            mv16_upgraded_attempt = true;
        }
    }
#endif
    // 用独立 bool 记录"格式被 native_ldr 改写过"，不能再靠 effective_desc != desc 判断：
    // 零拷贝注入也会让 create_desc != effective_desc，那个指针比较会把注入当成格式改写、
    // 多打一条 native_ldr_final_target_created 假日志（日志口径必须自洽，AGENTS.md §五.6）。
    bool native_ldr_format_changed = false;
    const bool final_target_bind_shape = desc != nullptr &&
        (desc->BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE)) ==
            (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE) &&
        desc->Width >= 1280 && desc->Height >= 720;
    if (g_config.native_ldr_final_target_unorm && desc != nullptr &&
        desc->Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
        final_target_bind_shape)
    {
        std::uint32_t output_width = 0;
        std::uint32_t output_height = 0;
        {
            std::lock_guard lock(g_state_mutex);
            output_width = g_state.backbuffer_width;
            output_height = g_state.backbuffer_height;
        }
        const bool matches_known_output = output_width != 0 && output_height != 0 &&
            desc->Width == output_width && desc->Height == output_height;
        const std::uint32_t candidate_index = g_native_ldr_final_target_candidate_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (candidate_index <= 32)
        {
            LOG_INFO(blog::cat::core, std::string("native_ldr_final_target_candidate index=") + std::to_string(candidate_index) +
                " device=" + hex64(reinterpret_cast<std::uintptr_t>(device)) +
                " format=29/R8G8B8A8_UNORM_SRGB size=" + std::to_string(desc->Width) + "x" + std::to_string(desc->Height) +
                " bind=" + hex64(desc->BindFlags) +
                " known_output=" + std::to_string(matches_known_output ? 1 : 0));
        }
        if (matches_known_output || (output_width == 0 && output_height == 0))
        {
            effective_texture_desc = *desc;
            effective_texture_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            effective_desc = &effective_texture_desc;
            native_ldr_format_changed = true;
            LOG_INFO(blog::cat::core, std::string("native_ldr_final_target_format from=29/R8G8B8A8_UNORM_SRGB to=28/R8G8B8A8_UNORM") +
                " size=" + std::to_string(desc->Width) + "x" + std::to_string(desc->Height) +
                " bind=" + hex64(desc->BindFlags));
        }
    }

#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    const ULONGLONG trace_until = g_texture_trace_until_tick.load(std::memory_order_relaxed);
    if (desc != nullptr && trace_until >= GetTickCount64() && desc->Width >= 512 && desc->Height >= 288)
    {
        const std::uint32_t trace_index = g_texture_trace_count.fetch_add(1, std::memory_order_relaxed);
        if (trace_index < g_config.texture_trace_limit)
        {
            void *frames[6] {};
            const USHORT frame_count = CaptureStackBackTrace(1, static_cast<DWORD>(std::size(frames)), frames, nullptr);
            std::ostringstream out;
            out << "texture_create index=" << trace_index
                << " size=" << desc->Width << "x" << desc->Height
                << " mip=" << desc->MipLevels
                << " array=" << desc->ArraySize
                << " format=" << static_cast<std::uint32_t>(desc->Format)
                << " sample=" << desc->SampleDesc.Count
                << " usage=" << static_cast<std::uint32_t>(desc->Usage)
                << " bind=0x" << std::hex << desc->BindFlags
                << " misc=0x" << desc->MiscFlags
                << " stack=";
            for (USHORT frame_index = 0; frame_index < frame_count; ++frame_index)
            {
                if (frame_index != 0)
                    out << ',';
                out << hex64(reinterpret_cast<std::uintptr_t>(frames[frame_index]));
            }
            LOG_INFO(blog::cat::hook, out.str());
        }
    }
#endif
    // ---- 输入颜色零拷贝注入（2026-11-28，L2 #24② Stage 1）----
    // 只对"游戏创建 + 尺寸/格式/绑定都符合 probe 边界"的纹理加 0x802 共享标志；
    // 其它纹理一律走原 desc（键=0 时本块整体不执行，行为与改动前逐字节一致）。
    D3D11_TEXTURE2D_DESC zc_texture_desc {};
    const D3D11_TEXTURE2D_DESC *create_desc = effective_desc;
    bool zc_injected = false;
    std::uint64_t zc_mark_bytes = 0;
    // ---- 输出零拷贝注入（2026-11-28，L2 Stage 2）----
    // 与输入侧共用 create_desc / 同一条 fail-open 重试；区别是**不占预算**：输出纹理每实例只有
    // 2 张双缓冲（场景切换换一对 ⇒ 观测窗口内最多 4 张），不存在输入侧那种无限累积风险，
    // 加预算上限反而会在 4K 下把每张 33 MB 的额度算进 256 MiB 的输入预算里（两套语义混在一起）。
    D3D11_TEXTURE2D_DESC zc_out_texture_desc {};
    bool zc_out_injected = false;
    if (g_config.ffx12_zero_copy && effective_desc != nullptr)
    {
        // 注入门禁（2026-11-28）：把「该不该注入」收成一条判据 = 厂商放行 **且** 后端会真的用它。
        // 为什么还要看后端/模式：后端 zero_copy_enabled() 要求 native + 同步（Ffx12Backend.cpp），
        //   ngx 后端根本不建 D3D12、异步交叠又必须每帧拷回 ⇒ 这两种情况下注入的共享纹理会一直
        //   用不上，白占 VRAM 与共享句柄（日志表现为 zc_mark>0 但 zc_in=0 且原因不是 ok）。
        // 判定必须与「关后端请求位」同源：每进程只判一次、只打一行事件日志，结论落进**粘滞位**
        //   g_zc_gate_state（`k_zc_gate_*`：0=未判定/1=allow/2=deny），注入与 set_zero_copy(false) 都只读
        //   这一处结论，绝不做第二次独立求值（理由见文件上方全局区 ④）。
        // 为什么在这里判：本块只有键=1 才会进（键=0 一行都不打），且此时 vendor 已由
        // record_adapter_info 落值、后端类型/异步模式也已在 load_config 之后定案。
        // 不支持时**不 return** —— native_ldr 改写与正常创建路径必须照常走；注入这一段整体
        // 落在注入闸门 `if (gate_state_now == k_zc_gate_allow)` 里，结论为 deny 时根本不进。
        // 日志口径（§五.6：这一行是**每进程一次的事件快照**，字段都是当时状态）：
        //   vendor=<当时读到的适配器厂商>  supported=1|0  need=<允许厂商集合，当前 0x10DE|0x1002>
        //   action=allow|deny —— **只表示厂商门禁**是否放行，不代表这张纹理进了候选/预算
        //   zc_req=on|off —— 门禁判定**之前**的请求位快照（set_zero_copy(false) 会清掉真值，
        //     若在关之后再读就会永远打 off、看不出「用户其实开了键」）
        //   backend=native|ngx  async=0|1 —— 后端类型与异步交叠（启动期常量）
        //   inject=on|off —— 综合结论（厂商 && 可注入），真正决定**输入侧**注入会不会发生
        //   reason=ok|vendor|backend|async|multiple —— 不注入的原因（优先级 vendor > backend > async）
        //   out_req=on|off —— 判定**之前**的 Ffx12ZeroCopyOutput 请求位快照（2026-11-28 Stage 2）
        //   inject_out=on|off —— 输出侧注入的综合结论（= inject && out_req）；它继承同一条门禁，
        //     deny 时桥会连带 set_zero_copy_output(false) ⇒ 后端请求位与本结论始终同源
        // ⚠️ 首个纹理若早于 route_from_d3d11_device 的补检，这里会如实打 supported=0/action=deny
        //   （未知即 fail-closed），结论就此固定，本进程不再重判。
        const int gate_state_seen = g_zc_gate_state.load(std::memory_order_acquire);
        if (gate_state_seen == k_zc_gate_undecided &&
            !g_zc_vendor_gate_logged.exchange(true, std::memory_order_acq_rel))
        {
            const std::uint32_t gate_vendor = g_adapter_vendor.load(std::memory_order_relaxed);
            // 2026-12-04（AMD 零拷贝门禁放行）：RX 9070 XT 完成 E1 探针（输入/输出均 diff_bytes=0）
            // 与 E2 实机（19,456 帧 zc_in=1 / zc_out=1、0 ERROR），按 docs/OPEN-ISSUES.md §13 扩展。
            const bool vendor_allowed =
                (gate_vendor == k_zc_vendor_nvidia || gate_vendor == k_zc_vendor_amd);
            bool backend_native = false;
            bool async_overlap = false;
            const bool injectable = ffx12::zero_copy_injectable(backend_native, async_overlap);
            const bool inject = vendor_allowed && injectable;
            const bool req_before = ffx12::zero_copy_requested(); // 判定前的请求位快照（§五.6 口径）
            // 输出零拷贝的请求位快照（2026-11-28 Stage 2）：与 zc_req 同理，必须在清位之前读，
            // 否则日志恒 off、看不出「用户其实开了 Ffx12ZeroCopyOutput」。
            const bool out_req_before = ffx12::zero_copy_output_requested();
            if (!inject)
            {
                ffx12::set_zero_copy(false);
                // 门禁 deny ⇒ 输出侧注入同样不能发生（它继承同一条厂商/后端/同步判据）：
                // 一并清请求位，保证「后端请求位 = 桥是否真的会注入」始终同源（§五.1）。
                ffx12::set_zero_copy_output(false);
            }
            const char *reason = "ok";
            if (!vendor_allowed && !injectable)
                reason = "multiple";
            else if (!vendor_allowed)
                reason = "vendor";
            else if (!backend_native && async_overlap)
                reason = "multiple";
            else if (!backend_native)
                reason = "backend";
            else if (async_overlap)
                reason = "async";
            char vendor_hex[16] {};
            char need_hex[24] {};
            std::snprintf(vendor_hex, sizeof(vendor_hex), "0x%04X", gate_vendor);
            std::snprintf(need_hex, sizeof(need_hex), "0x%04X|0x%04X", k_zc_vendor_nvidia, k_zc_vendor_amd);
            LOG_INFO(blog::cat::core, std::string("zc_vendor_gate vendor=") + vendor_hex +
                " supported=" + (vendor_allowed ? "1" : "0") + " need=" + need_hex +
                " action=" + (vendor_allowed ? "allow" : "deny") +
                " zc_req=" + (req_before ? "on" : "off") +
                // out_req= 是**判定前**的输出请求位快照；inject_out= 是综合结论（= allow && out_req），
                // 即「输出侧到底会不会被注入」。两者分开打，才能区分「用户没开键」与「门禁挡了」。
                " out_req=" + (out_req_before ? "on" : "off") +
                " backend=" + (backend_native ? "native" : "ngx") +
                " async=" + (async_overlap ? "1" : "0") +
                " inject=" + (inject ? "on" : "off") +
                " inject_out=" + ((inject && out_req_before) ? "on" : "off") +
                " reason=" + reason);
            g_zc_gate_state.store(inject ? k_zc_gate_allow : k_zc_gate_deny, std::memory_order_release);
        }
        // 重新读一次结论，**不沿用**上面的 gate_state_seen：那个值是进本块时读的，门禁可能刚刚在
        // 本线程做完（赢家分支），也可能被别的线程做完。注入与「因未定案而没注入」的判定都必须对着**现在**的
        // 结论（gate_state_now 的读数必须对得上实际分支）：否则会出现「deny 已定案却仍记一次输家」
        // 或「allow 定案时记了输家但其实注入了」。
        const int gate_state_now = g_zc_gate_state.load(std::memory_order_acquire);
        // 门禁 deny / 未定案 ⇒ 整段跳过：不取 g_state_mutex、不算候选、不占预算 —— 这样「不支持厂商 /
        // 后端用不上」不只在行为上等同键=0，在每帧开销上也成立。
        if (gate_state_now == k_zc_gate_allow)
        {
            std::uint32_t backbuffer_width = 0;
            std::uint32_t backbuffer_height = 0;
            // 尺寸下限先过一遍再取锁：本钩子会看到游戏**所有** CreateTexture2D（含大量
            // 小纹理），不该为不相干的小纹理去取 g_state_mutex。
            // 输出零拷贝候选要 display 尺寸的宽+高 ⇒ 同一次取锁里一并读（不为第二维再抢一次锁）。
            if (effective_desc->Width >= 1280 && effective_desc->Height >= 720)
            {
                std::lock_guard lock(g_state_mutex);
                backbuffer_width = g_state.backbuffer_width;
                backbuffer_height = g_state.backbuffer_height;
            }
            if (zc_input_candidate(*effective_desc, backbuffer_width))
            {
                // 23/TYPELESS = 4 B/px，1 mip / 1 array / 1 sample ⇒ 字节数可直接算
                zc_mark_bytes = static_cast<std::uint64_t>(effective_desc->Width) *
                    static_cast<std::uint64_t>(effective_desc->Height) * 4ull;
                const ZcLimit zc_limit = zc_reserve_budget(zc_mark_bytes);
                if (zc_limit == ZcLimit::None)
                {
                    zc_texture_desc = *effective_desc;
                    zc_texture_desc.MiscFlags |=
                        D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
                    create_desc = &zc_texture_desc;
                    zc_injected = true;
                }
                else
                {
                    zc_note_budget_skip(zc_limit);
                }
            }
            // ---- 输出零拷贝候选（2026-11-28，L2 Stage 2）----
            // 为什么用 else if 而不是并列的 if：两条候选判据互斥（输入要求 Width < backbuffer，
            // 输出要求 Width == backbuffer），串起来还可以避免「输入侧因预算放弃、输出侧又把它
            // 当作输出 RT 注入」这种同一张纹理被两次改写 desc 的形态。
            // 为什么还要再问一次 zero_copy_output_requested()：门禁 deny 时刚刚（可能由别的线程）
            // 清了请求位，而「桥的注入动作」与「后端请求位」必须同源（§五.1）；门禁 allow 时它是真值。
            else if (g_config.ffx12_zero_copy_output && ffx12::zero_copy_output_requested() &&
                zc_output_candidate(*effective_desc, backbuffer_width, backbuffer_height))
            {
                // ★ 只补共享标志，**绝不动 BindFlags**：UAV 位本来就有（实测 bind=0xA8），
                //   改 bind 会改变游戏自己那些视图的可用性。
                zc_out_texture_desc = *effective_desc;
                zc_out_texture_desc.MiscFlags |=
                    D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
                create_desc = &zc_out_texture_desc;
                zc_out_injected = true;
            }
        }
        else if (gate_state_now == k_zc_gate_undecided &&
            !g_zc_gate_loser_seen.exchange(true, std::memory_order_relaxed))
        {
            // 只有「确实因为结论还没定案而没注入」才走到这里：门禁正在判定中，或刚判完但本线程这次
            // 读到的是旧值。只记「是否出现过输家」并打一行（其它输家不再单独记录），免得并发场景下
            // 看起来像「零星漏注入」；定案（allow 或 deny）之后再到达的纹理读到具体状态，既不走注入段、
            // 也不进本分支 ⇒ 不再被误记成输家。`count=1` 只是「出现过输家」的字面标记，不是计数。
            LOG_INFO(blog::cat::core, "zc_gate_loser_skip count=1 note=skipped-before-gate-decided");
        }
    }
    HRESULT result = g_original_create_texture_2d(device, create_desc, initial_data, texture);
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    if (mv16_upgraded_attempt && FAILED(result))
    {
        // 升格创建失败（驱动/显存等）：按升格前的原 desc 原样重试一次，绝不把失败暴露给游戏（fail-open）。
        const HRESULT upgraded_hr = result;
        result = g_original_create_texture_2d(device, desc, initial_data, texture);
        mv16_upgraded_attempt = false;
        const std::uint32_t n = g_mv16_fallback_logged.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8u)
        {
            LOG_WARN(blog::cat::core, "ngx_mv_precision_upgrade fallback=original count=" + std::to_string(n) +
                " size=" + std::to_string(desc->Width) + "x" + std::to_string(desc->Height) +
                " hr=" + hex64(static_cast<std::uint64_t>(static_cast<std::uint32_t>(upgraded_hr))));
        }
    }
#endif
    if ((zc_injected || zc_out_injected) && FAILED(result))
    {
        // 注入本身失败（驱动不支持该组合 / 资源不足）：必须按**原 desc** 原样重试一次，
        // 绝不把注入造成的失败暴露给游戏 —— 否则一张本可创建的纹理创建失败就是画面缺失。
        // 2026-11-28（Stage 2）：输入/输出两条注入路径共用这一条 fallback（fail-open 只写一次）；
        // 预算只在输入侧占用 ⇒ 只对 zc_injected 归还，漏判/多判都会让预算计数长期失真。
        const HRESULT injected_result = result;
        const bool was_input_injected = zc_injected;
        const bool was_output_injected = zc_out_injected;
        result = g_original_create_texture_2d(device, effective_desc, initial_data, texture);
        // 无论重试成败都要归还预算：这张纹理最终没有带上共享标志，占用额度就是错的
        if (was_input_injected)
            zc_rollback_budget(zc_mark_bytes);
        zc_injected = false;
        zc_out_injected = false;
        if (SUCCEEDED(result))
        {
            const std::uint32_t fallback = g_zc_create_fallbacks.fetch_add(1, std::memory_order_relaxed) + 1;
            LOG_INFO(blog::cat::core, "zc_create_fallback count=" + std::to_string(fallback) +
                " size=" + std::to_string(effective_desc->Width) + "x" + std::to_string(effective_desc->Height) +
                " format=" + describe_dxgi_format(effective_desc->Format) +
                // path= 标明是**哪条注入路径**失败（Stage 2 起同一钩子里有两条）
                " path=" + (was_input_injected && was_output_injected ? "in+out" :
                    (was_input_injected ? "in" : "out")) +
                " injected_hr=" + hex64(static_cast<std::uint64_t>(static_cast<std::uint32_t>(injected_result))));
        }
    }
    if (zc_injected && SUCCEEDED(result))
    {
        // 出参必须判空再取：D3D11 允许传入 texture == nullptr 作参数验证调用（返回 S_FALSE 且不创建对象），
        // 此时必须归还预算且不记入 g_zc_marked。
        ID3D11Texture2D *created_texture = (texture != nullptr) ? *texture : nullptr;
        if (created_texture == nullptr)
        {
            zc_rollback_budget(zc_mark_bytes);
        }
        else
        {
            // 2026-12-04（OPEN-ISSUES §13）：挂弱生命周期令牌，纹理真正销毁时自动归还预算。
            // 挂接失败时必须 disarm() 再 Release，避免把仍在使用的共享纹理预算提前扣掉。
            auto *token = new (std::nothrow) ZcBudgetToken(zc_mark_bytes);
            if (token != nullptr)
            {
                const HRESULT pd_hr = created_texture->SetPrivateDataInterface(k_zc_budget_token_guid, token);
                if (FAILED(pd_hr))
                    token->disarm();
                token->Release();
            }
            const std::uint32_t mark_seq = g_zc_marked.fetch_add(1, std::memory_order_relaxed) + 1;
            const std::uint64_t zc_mark_ptr = reinterpret_cast<std::uintptr_t>(created_texture);
            zc_register_mark(created_texture, mark_seq);
            const std::string zc_line = "zc_mark index=" + std::to_string(mark_seq) +
                " size=" + std::to_string(effective_desc->Width) + "x" + std::to_string(effective_desc->Height) +
                " format=" + describe_dxgi_format(effective_desc->Format) +
                " bind=" + hex64(effective_desc->BindFlags) +
                " misc=" + hex64(zc_texture_desc.MiscFlags) +
                " bytes=" + std::to_string(zc_mark_bytes) +
                " reserved_now=" + std::to_string(g_zc_reserved.load(std::memory_order_relaxed)) +
                " reclaimed_total=" + std::to_string(g_zc_reclaimed.load(std::memory_order_relaxed)) +
                " ptr=" + hex64(zc_mark_ptr);
            // 计数闸门（AGENTS.md §五.6）：前 16 条走 INFO，第 17 条起改走 DEBUG，避免预算回收后
            // 长会话切场景无限刷 INFO 日志。
            if (mark_seq <= k_zc_max_textures)
                LOG_INFO(blog::cat::core, zc_line);
            else
                LOG_DEBUG(blog::cat::core, zc_line);
        }
    }
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    if (SUCCEEDED(result) && texture != nullptr && *texture != nullptr)
    {
        ID3D11Texture2D *created_texture = *texture;
        const std::uint64_t created_ptr = reinterpret_cast<std::uint64_t>(created_texture);
        if (mv16_upgraded_attempt)
        {
            std::size_t slot = 0u;
            bool token_attached = false;
            if (mv_precision_tracker().insert(created_ptr, slot))
            {
                // 纹理已按 R16G16B16A16_UNORM 创建成功：只要登记成功就必须保留 tracked=1，
                // 否则后续 SRV/RTV/UAV 格式重映射会失效。令牌仅负责提前回收槽位；
                // 挂接失败时 disarm 并保持登记（由非升格路径的 erase_ptr 兜底防地址复用）。
                auto *token = new (std::nothrow) Mv16TrackToken(slot, created_ptr);
                if (token != nullptr)
                {
                    const HRESULT pd_hr = created_texture->SetPrivateDataInterface(k_mv16_track_token_guid, token);
                    if (FAILED(pd_hr))
                        token->disarm();
                    else
                        token_attached = true;
                    token->Release();
                }
                const std::uint32_t n = g_mv16_upgraded_logged.fetch_add(1, std::memory_order_relaxed) + 1;
                const std::string line = "ngx_mv_precision_upgrade upgraded index=" + std::to_string(n) +
                    " size=" + std::to_string(mv16_texture_desc.Width) + "x" + std::to_string(mv16_texture_desc.Height) +
                    " fmt=23->11 slot=" + std::to_string(slot) + " tracked=1" +
                    " token=" + (token_attached ? "1" : "0") +
                    " ptr=" + hex64(created_ptr);
                if (n <= 16u)
                    LOG_INFO(blog::cat::core, line);
                else
                    LOG_DEBUG(blog::cat::core, line);
            }
            else
            {
                // 满表闭环（>256 槽）：绝不把未登记的 R16G16B16A16_UNORM 纹理交给游戏，
                // 立即释放并以原始 desc 重建（fail-open），且不输出本张的 upgraded 日志。
                created_texture->Release();
                *texture = nullptr;
                result = g_original_create_texture_2d(device, desc, initial_data, texture);
                const std::uint32_t n = g_mv16_fallback_logged.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 8u)
                {
                    LOG_WARN(blog::cat::core, "ngx_mv_precision_upgrade fallback=tracker_full count=" + std::to_string(n) +
                        " size=" + std::to_string(desc->Width) + "x" + std::to_string(desc->Height) +
                        " hr=" + hex64(static_cast<std::uint64_t>(static_cast<std::uint32_t>(result))));
                }
            }
        }
        else if (g_config.ngx_mv_precision_upgrade)
        {
            // 地址复用防护：非升格创建成功时若命中旧指针，立即清除残留登记。
            mv_precision_tracker().erase_ptr(created_ptr);
        }
    }
#endif
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    // ---- 输出零拷贝标记留痕（2026-11-28，Stage 2；**只在诊断构建**）----
    // 为什么只在诊断构建：验收口径要求发布 DLL 里检索不到 `zc_out_mark`（诊断串不占发布体积、
    // 也不让发布日志多一条每进程 8 行以上的噪音）。发布版仍有一条 zc_out= 结果字段（来自后端原子位）。
    if (zc_out_injected && SUCCEEDED(result) && texture != nullptr && *texture != nullptr)
    {
        // 8 槽环形记录：先记指针再打日志（槽号由累计次数取模得出）。
        // index= 是**槽号**（1..8 循环复用），count= 才是累计标记次数 —— 两个数字口径不同（§五.6）。
        const std::uint32_t mark_count = g_zc_out_mark_count.fetch_add(1, std::memory_order_relaxed) + 1;
        const std::uint32_t mark_slot = (mark_count - 1) % k_zc_out_mark_slots;
        ID3D11Texture2D *created_output = *texture;
        g_zc_out_marks[mark_slot].store(reinterpret_cast<std::uintptr_t>(created_output),
            std::memory_order_release);
        // 计数闸门（§五.6）：前 8 条（正好一圈）+ 之后每 256 条一条；release 构建里整段不存在。
        if (mark_count <= k_zc_out_mark_slots || (mark_count % 256u) == 0)
        {
            LOG_INFO(blog::cat::core, std::string("zc_out_mark ptr=") +
                hex64(reinterpret_cast<std::uintptr_t>(created_output)) +
                " fmt=" + std::to_string(static_cast<std::uint32_t>(effective_desc->Format)) +
                " size=" + std::to_string(zc_out_texture_desc.Width) + "x" +
                std::to_string(zc_out_texture_desc.Height) +
                " bind=" + hex64(zc_out_texture_desc.BindFlags) +
                " index=" + std::to_string(mark_slot + 1) +
                " count=" + std::to_string(mark_count));
        }
    }
#endif
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    // ---- Stage 2 观测（2026-11-28）：登记大尺寸 RT + 探针 display 尺寸 RT（只喂日志）----
    // 只处理「RT 且 ≥1280×720」：登记表口径见 zc_out_register() 上方注释（避免 64 槽被小纹理挤爆）。
    // 候选探针要读 display 尺寸（首个 Present 之后才有值），故只在「还没打满 8 条」时取一次 g_state_mutex；
    // 否则之后每建一张大 RT 都要抢锁 —— 与零拷贝候选的「小纹理不为日志取锁」同一口径。
    if (SUCCEEDED(result) && texture != nullptr && *texture != nullptr && effective_desc != nullptr &&
        (effective_desc->BindFlags & D3D11_BIND_RENDER_TARGET) != 0 &&
        effective_desc->Width >= 1280 && effective_desc->Height >= 720)
    {
        zc_out_register(*texture, *effective_desc);
        if (g_zc_out_cand_used.load(std::memory_order_relaxed) < k_zc_out_cand_limit)
        {
            std::uint32_t display_width = 0;
            std::uint32_t display_height = 0;
            {
                std::lock_guard lock(g_state_mutex);
                display_width = g_state.backbuffer_width;
                display_height = g_state.backbuffer_height;
            }
            // display 尺寸未知（首个 Present 之前）⇒ 这张不计入候选；它已进登记表，created 判据不受影响。
            if (display_width != 0 && display_height != 0 &&
                effective_desc->Width == display_width && effective_desc->Height == display_height)
                zc_out_note_candidate(*texture, *effective_desc);
        }
    }
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（zc_out_cand + 登记表 —— 只喂日志）
    if (SUCCEEDED(result) && native_ldr_format_changed && texture != nullptr && *texture != nullptr)
    {
        LOG_INFO(blog::cat::core, std::string("native_ldr_final_target_created device=") +
            hex64(reinterpret_cast<std::uintptr_t>(device)) +
            " resource=" + hex64(reinterpret_cast<std::uintptr_t>(*texture)) +
            " requested_format=29/R8G8B8A8_UNORM_SRGB created_format=28/R8G8B8A8_UNORM" +
            " size=" + std::to_string(desc->Width) + "x" + std::to_string(desc->Height));
    }
    return result;
}

HRESULT STDMETHODCALLTYPE hooked_create_pixel_shader(ID3D11Device *device, const void *shader_bytecode, SIZE_T bytecode_length, ID3D11ClassLinkage *class_linkage, ID3D11PixelShader **pixel_shader)
{
    const std::uint64_t bytecode_hash = shader_bytecode != nullptr && bytecode_length != 0
        ? fnv1a64(shader_bytecode, static_cast<std::size_t>(bytecode_length))
        : 0;

    const HRESULT hr = g_original_create_pixel_shader(device, shader_bytecode, bytecode_length, class_linkage, pixel_shader);
    if (SUCCEEDED(hr) && pixel_shader != nullptr && *pixel_shader != nullptr)
    {
        const auto key = reinterpret_cast<std::uint64_t>(*pixel_shader);
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
        const std::uint64_t fast_target_hash = g_mode2_fast_target_ps_hash.load(std::memory_order_relaxed);
        if (g_config.fsr2_fast_state_tracking && fast_target_hash != 0 && bytecode_hash == fast_target_hash)
            g_mode2_fast_target_ps_key.store(key, std::memory_order_relaxed);
#endif
        {
            std::lock_guard lock(g_shader_info_mutex);
            g_pixel_shader_info[key] = { bytecode_hash, static_cast<std::size_t>(bytecode_length) };
            // 2026-12-04（CPU 热路径去锁）：在既有锁内同步维护无锁预 pass PS 指针表
            // （命中 4 个预 pass 哈希即登记，同址换非预 pass 时立即清除防误判）。
            fsr2_family_takeover::note_pixel_shader_created(key, bytecode_hash);
        }
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
        dump_pixel_shader_bytecode(bytecode_hash, shader_bytecode, static_cast<std::size_t>(bytecode_length));
#endif
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hooked_create_vertex_shader(ID3D11Device *device, const void *shader_bytecode, SIZE_T bytecode_length, ID3D11ClassLinkage *class_linkage, ID3D11VertexShader **vertex_shader)
{
    const std::uint64_t bytecode_hash = shader_bytecode != nullptr && bytecode_length != 0
        ? fnv1a64(shader_bytecode, static_cast<std::size_t>(bytecode_length))
        : 0;

    std::uint32_t display_height = 0u;
    if (g_config.outline_width_auto)
    {
        std::lock_guard lock(g_state_mutex);
        display_height = g_state.backbuffer_height;
    }
    const outline_patcher::ResolvedScales effective = outline_patcher::resolve_effective_scales(
        g_config.outline_width_auto,
        g_config.outline_width_scale,
        g_config.outline_z_offset_auto,
        g_config.outline_z_offset_scale,
        display_height);

    std::vector<std::uint8_t> patched_bytecode;
    outline_patcher::PatchResult patch_res {};
    if (outline_patcher::is_any_scale_active(effective.width_scale, effective.z_offset_scale)
        && shader_bytecode != nullptr && bytecode_length != 0)
    {
        patch_res = outline_patcher::try_patch_vertex_shader(
            shader_bytecode,
            static_cast<std::size_t>(bytecode_length),
            effective.width_scale,
            patched_bytecode,
            effective.z_offset_scale);
    }

    HRESULT hr = E_FAIL;
    if (patch_res.patched)
    {
        hr = g_original_create_vertex_shader(
            device, patched_bytecode.data(), patched_bytecode.size(), class_linkage, vertex_shader);
        if (FAILED(hr))
        {
            // 修补后的字节码若被驱动拒绝，立即 fail-open 回退原始字节码，避免角色渲染缺失。
            char msg[128] {};
            std::snprintf(msg, sizeof(msg),
                "outline_vs_patch_failed hash=0x%016llx hr=0x%08lx fallback=original",
                static_cast<unsigned long long>(bytecode_hash),
                static_cast<unsigned long>(hr));
            LOG_WARN(blog::cat::hook, msg);
            hr = g_original_create_vertex_shader(
                device, shader_bytecode, bytecode_length, class_linkage, vertex_shader);
        }
        else
        {
            static std::atomic<std::uint32_t> s_patched_count { 0 };
            const std::uint32_t count = s_patched_count.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (count <= 8u || (count % 16u) == 0u)
            {
                char msg[192] {};
                std::snprintf(msg, sizeof(msg),
                    "outline_vs_patched count=%u hash=0x%016llx sites=%zu scale=%.3f z_sites=%zu z_scale=%.3f display_h=%u",
                    count,
                    static_cast<unsigned long long>(bytecode_hash),
                    patch_res.patched_constants,
                    static_cast<double>(effective.width_scale),
                    patch_res.patched_z_constants,
                    static_cast<double>(effective.z_offset_scale),
                    display_height);
                LOG_INFO(blog::cat::hook, msg);
            }
        }
    }
    else
    {
        hr = g_original_create_vertex_shader(device, shader_bytecode, bytecode_length, class_linkage, vertex_shader);
    }

    if (SUCCEEDED(hr) && vertex_shader != nullptr && *vertex_shader != nullptr)
    {
        const auto key = reinterpret_cast<std::uint64_t>(*vertex_shader);
        {
            std::lock_guard lock(g_shader_info_mutex);
            g_vertex_shader_info[key] = { bytecode_hash, static_cast<std::size_t>(bytecode_length) };
        }
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
        dump_vertex_shader_bytecode(bytecode_hash, shader_bytecode, static_cast<std::size_t>(bytecode_length));
#endif
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hooked_create_compute_shader(ID3D11Device *device, const void *shader_bytecode, SIZE_T bytecode_length, ID3D11ClassLinkage *class_linkage, ID3D11ComputeShader **compute_shader)
{
    const std::uint64_t bytecode_hash = shader_bytecode != nullptr && bytecode_length != 0
        ? fnv1a64(shader_bytecode, static_cast<std::size_t>(bytecode_length))
        : 0;

    const HRESULT hr = g_original_create_compute_shader(device, shader_bytecode, bytecode_length, class_linkage, compute_shader);
    if (SUCCEEDED(hr) && compute_shader != nullptr && *compute_shader != nullptr)
    {
        const auto key = reinterpret_cast<std::uint64_t>(*compute_shader);
        ShaderInfo info = reflect_compute_shader(bytecode_hash, shader_bytecode, static_cast<std::size_t>(bytecode_length));
        {
            std::lock_guard lock(g_shader_info_mutex);
            g_compute_shader_info[key] = info;
            if (bytecode_hash != 0)
                g_compute_shader_info_by_hash[bytecode_hash] = info;
        }
    }
    return hr;
}

#if defined(DX11FSRBRIDGE_ENABLE_NGX)
HRESULT STDMETHODCALLTYPE hooked_create_srv(ID3D11Device *device, ID3D11Resource *resource, const D3D11_SHADER_RESOURCE_VIEW_DESC *desc, ID3D11ShaderResourceView **srv)
{
    if (desc != nullptr &&
        mv_precision_tracker().contains(reinterpret_cast<std::uint64_t>(resource)))
    {
        const mv_precision::ViewRemapAction action =
            mv_precision::decide_view_remap(static_cast<std::uint32_t>(desc->Format));
        if (action == mv_precision::ViewRemapAction::RemapToR16Unorm)
        {
            D3D11_SHADER_RESOURCE_VIEW_DESC fixed = *desc;
            fixed.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
            const HRESULT hr = g_original_create_srv(device, resource, &fixed, srv);
            if (FAILED(hr))
            {
                const std::uint32_t n = g_mv16_view_fail_logged.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 8u)
                {
                    LOG_WARN(blog::cat::core, "ngx_mv_precision_upgrade view_fail kind=SRV count=" + std::to_string(n) +
                        " hr=" + hex64(static_cast<std::uint64_t>(static_cast<std::uint32_t>(hr))) +
                        " fmt=" + std::to_string(static_cast<std::uint32_t>(desc->Format)));
                }
            }
            return hr;
        }
        if (action == mv_precision::ViewRemapAction::UnexpectedFormat)
        {
            const std::uint32_t n = g_mv16_unexpected_view_logged.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 8u)
            {
                LOG_WARN(blog::cat::core, "ngx_mv_precision_upgrade unexpected_view kind=SRV count=" + std::to_string(n) +
                    " fmt=" + std::to_string(static_cast<std::uint32_t>(desc->Format)));
            }
        }
    }
    return g_original_create_srv(device, resource, desc, srv);
}

HRESULT STDMETHODCALLTYPE hooked_create_uav(ID3D11Device *device, ID3D11Resource *resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC *desc, ID3D11UnorderedAccessView **uav)
{
    if (desc != nullptr &&
        mv_precision_tracker().contains(reinterpret_cast<std::uint64_t>(resource)))
    {
        const mv_precision::ViewRemapAction action =
            mv_precision::decide_view_remap(static_cast<std::uint32_t>(desc->Format));
        if (action == mv_precision::ViewRemapAction::RemapToR16Unorm)
        {
            D3D11_UNORDERED_ACCESS_VIEW_DESC fixed = *desc;
            fixed.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
            const HRESULT hr = g_original_create_uav(device, resource, &fixed, uav);
            if (FAILED(hr))
            {
                const std::uint32_t n = g_mv16_view_fail_logged.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 8u)
                {
                    LOG_WARN(blog::cat::core, "ngx_mv_precision_upgrade view_fail kind=UAV count=" + std::to_string(n) +
                        " hr=" + hex64(static_cast<std::uint64_t>(static_cast<std::uint32_t>(hr))) +
                        " fmt=" + std::to_string(static_cast<std::uint32_t>(desc->Format)));
                }
            }
            return hr;
        }
        if (action == mv_precision::ViewRemapAction::UnexpectedFormat)
        {
            const std::uint32_t n = g_mv16_unexpected_view_logged.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 8u)
            {
                LOG_WARN(blog::cat::core, "ngx_mv_precision_upgrade unexpected_view kind=UAV count=" + std::to_string(n) +
                    " fmt=" + std::to_string(static_cast<std::uint32_t>(desc->Format)));
            }
        }
    }
    return g_original_create_uav(device, resource, desc, uav);
}

HRESULT STDMETHODCALLTYPE hooked_create_rtv(ID3D11Device *device, ID3D11Resource *resource, const D3D11_RENDER_TARGET_VIEW_DESC *desc, ID3D11RenderTargetView **rtv)
{
    if (desc != nullptr &&
        mv_precision_tracker().contains(reinterpret_cast<std::uint64_t>(resource)))
    {
        const mv_precision::ViewRemapAction action =
            mv_precision::decide_view_remap(static_cast<std::uint32_t>(desc->Format));
        if (action == mv_precision::ViewRemapAction::RemapToR16Unorm)
        {
            D3D11_RENDER_TARGET_VIEW_DESC fixed = *desc;
            fixed.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
            const HRESULT hr = g_original_create_rtv(device, resource, &fixed, rtv);
            if (FAILED(hr))
            {
                const std::uint32_t n = g_mv16_view_fail_logged.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 8u)
                {
                    LOG_WARN(blog::cat::core, "ngx_mv_precision_upgrade view_fail kind=RTV count=" + std::to_string(n) +
                        " hr=" + hex64(static_cast<std::uint64_t>(static_cast<std::uint32_t>(hr))) +
                        " fmt=" + std::to_string(static_cast<std::uint32_t>(desc->Format)));
                }
            }
            return hr;
        }
        if (action == mv_precision::ViewRemapAction::UnexpectedFormat)
        {
            const std::uint32_t n = g_mv16_unexpected_view_logged.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 8u)
            {
                LOG_WARN(blog::cat::core, "ngx_mv_precision_upgrade unexpected_view kind=RTV count=" + std::to_string(n) +
                    " fmt=" + std::to_string(static_cast<std::uint32_t>(desc->Format)));
            }
        }
    }
    return g_original_create_rtv(device, resource, desc, rtv);
}
#endif

HRESULT STDMETHODCALLTYPE hooked_create_sampler_state(
    ID3D11Device *device, const D3D11_SAMPLER_DESC *desc, ID3D11SamplerState **sampler_state)
{
    return sampler_mip_bias::on_create_sampler_state(
        device, desc, sampler_state, g_original_create_sampler_state);
}

void install_device_hooks(ID3D11Device *device)
{
    if (device == nullptr)
    {
        // 2026-11-22（消除取证盲区）：同 install_context_hooks —— device 路径上的
        // create_buffer / create_pixel_shader 同样没有别的安装证据可查。
        LOG_WARN(blog::cat::hook, "hook_install_skipped what=device reason=null_instance");
        return;
    }

    void **vtable = *reinterpret_cast<void ***>(device);
    if (g_original_create_buffer == nullptr)
        g_original_create_buffer = reinterpret_cast<create_buffer_fn>(vtable[k_idx_device_create_buffer]);
    if (g_original_create_texture_2d == nullptr)
        g_original_create_texture_2d = reinterpret_cast<create_texture_2d_fn>(vtable[k_idx_device_create_texture_2d]);
    if (g_original_create_vertex_shader == nullptr)
        g_original_create_vertex_shader = reinterpret_cast<create_vertex_shader_fn>(vtable[k_idx_device_create_vertex_shader]);
    if (g_original_create_pixel_shader == nullptr)
        g_original_create_pixel_shader = reinterpret_cast<create_pixel_shader_fn>(vtable[k_idx_device_create_pixel_shader]);
    if (g_original_create_compute_shader == nullptr)
        g_original_create_compute_shader = reinterpret_cast<create_compute_shader_fn>(vtable[k_idx_device_create_compute_shader]);
    if (g_original_create_sampler_state == nullptr)
        g_original_create_sampler_state = reinterpret_cast<create_sampler_state_fn>(vtable[k_idx_device_create_sampler_state]);
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    if (g_original_create_srv == nullptr)
        g_original_create_srv = reinterpret_cast<create_srv_fn>(vtable[k_idx_device_create_srv]);
    if (g_original_create_uav == nullptr)
        g_original_create_uav = reinterpret_cast<create_uav_fn>(vtable[k_idx_device_create_uav]);
    if (g_original_create_rtv == nullptr)
        g_original_create_rtv = reinterpret_cast<create_rtv_fn>(vtable[k_idx_device_create_rtv]);
#endif

    std::vector<std::pair<std::size_t, void *>> patches {
        { k_idx_device_create_pixel_shader, reinterpret_cast<void *>(&hooked_create_pixel_shader) },
    };
    if (need_cb0_tracking_hooks())
    {
        patches.emplace_back(k_idx_device_create_buffer, reinterpret_cast<void *>(&hooked_create_buffer));
    }
    if (need_create_texture_hook())
    {
        patches.emplace_back(k_idx_device_create_texture_2d, reinterpret_cast<void *>(&hooked_create_texture_2d));
    }
    if (need_create_vertex_shader_hook())
    {
        patches.emplace_back(k_idx_device_create_vertex_shader, reinterpret_cast<void *>(&hooked_create_vertex_shader));
    }
    if (need_create_sampler_hook())
    {
        patches.emplace_back(k_idx_device_create_sampler_state, reinterpret_cast<void *>(&hooked_create_sampler_state));
    }
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    if (need_mv_precision_view_hooks())
    {
        patches.emplace_back(k_idx_device_create_srv, reinterpret_cast<void *>(&hooked_create_srv));
        patches.emplace_back(k_idx_device_create_uav, reinterpret_cast<void *>(&hooked_create_uav));
        patches.emplace_back(k_idx_device_create_rtv, reinterpret_cast<void *>(&hooked_create_rtv));
    }
#endif
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    patches.emplace_back(k_idx_device_create_compute_shader, reinterpret_cast<void *>(&hooked_create_compute_shader));
#endif
    clone_and_patch_vtable(device, k_device_vtable_size, patches, "device");

    if (need_device_extra_hooks())
    {
        std::vector<std::pair<std::size_t, void *>> extended_patches;
        if (need_create_texture_hook())
            extended_patches.emplace_back(k_idx_device_create_texture_2d, reinterpret_cast<void *>(&hooked_create_texture_2d));
        if (need_create_sampler_hook())
            extended_patches.emplace_back(k_idx_device_create_sampler_state, reinterpret_cast<void *>(&hooked_create_sampler_state));
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
        if (need_mv_precision_view_hooks())
        {
            extended_patches.emplace_back(k_idx_device_create_srv, reinterpret_cast<void *>(&hooked_create_srv));
            extended_patches.emplace_back(k_idx_device_create_uav, reinterpret_cast<void *>(&hooked_create_uav));
            extended_patches.emplace_back(k_idx_device_create_rtv, reinterpret_cast<void *>(&hooked_create_rtv));
        }
#endif
        auto patch_extended_interface = [&](REFIID interface_id, const char *interface_name)
        {
            IUnknown *extended = nullptr;
            if (FAILED(device->QueryInterface(interface_id, reinterpret_cast<void **>(&extended))) || extended == nullptr)
                return;
            const auto interface_key = reinterpret_cast<std::uint64_t>(extended);
            // 2026-11-21：这里传 "device_extended" 而不是 "device" —— 它是 ID3D11Device1..5
            // 的**扩展 QI 路径**，与上面主 device 路径是两条独立安装路径（同一实例的 vtable
            // 若已被主路径克隆过，本函数会因 g_cloned_vtables 命中而直接返回，但两者归因必须分开：
            // 克隆下限收窄 / 补丁越界这些 WARN 只打 what=，名字一样就分不出是哪条路径触发的）。
            clone_and_patch_vtable(extended, k_device_vtable_size, extended_patches, "device_extended");
            LOG_DEBUG(blog::cat::hook, std::string("texture_device_interface_hook interface=") + interface_name +
                " instance=" + hex64(interface_key));
            extended->Release();
        };
        patch_extended_interface(__uuidof(ID3D11Device1), "ID3D11Device1");
        patch_extended_interface(__uuidof(ID3D11Device2), "ID3D11Device2");
        patch_extended_interface(__uuidof(ID3D11Device3), "ID3D11Device3");
        patch_extended_interface(__uuidof(ID3D11Device4), "ID3D11Device4");
        patch_extended_interface(__uuidof(ID3D11Device5), "ID3D11Device5");
    }
}

void update_swapchain_backbuffer_resources(IDXGISwapChain *swapchain)
{
    if ((!g_config.hdr_composite_probe && !g_config.hdr_sdr_tone_map) || swapchain == nullptr)
        return;

    DXGI_SWAP_CHAIN_DESC desc {};
    if (FAILED(swapchain->GetDesc(&desc)) || desc.BufferCount == 0)
        return;

    std::unordered_set<std::uint64_t> resources;
    for (UINT index = 0; index < desc.BufferCount; ++index)
    {
        ID3D11Texture2D *buffer = nullptr;
        if (SUCCEEDED(swapchain->GetBuffer(index, IID_PPV_ARGS(&buffer))) && buffer != nullptr)
        {
            resources.insert(reinterpret_cast<std::uint64_t>(static_cast<ID3D11Resource *>(buffer)));
            buffer->Release();
        }
    }
    if (resources.empty())
        return;

    {
        std::lock_guard lock(g_swapchain_backbuffer_mutex);
        g_swapchain_backbuffer_resources.insert(resources.begin(), resources.end());
    }
    std::string resource_keys;
    for (const std::uint64_t resource_key : resources)
    {
        if (!resource_keys.empty())
            resource_keys += ",";
        resource_keys += hex64(resource_key);
    }
    LOG_DEBUG(blog::cat::probe, "hdr_composite_backbuffers_registered count=" + std::to_string(resources.size()) +
        " resources=" + resource_keys +
        " format=" + describe_dxgi_format(desc.BufferDesc.Format) +
        " size=" + std::to_string(desc.BufferDesc.Width) + "x" + std::to_string(desc.BufferDesc.Height));
}

// ---- 交换链钩子决策（唯一来源） ----
// 这三个谓词同时被外层 CreateSwapChain* 调用点与 install_swapchain_hooks 内部使用。
// 历史上两处各写一份条件，外层含 hdr_composite_probe、内层不含，导致
// “只开 HdrCompositeProbe 时外层放行、内层 return，Present 钩子从未安装”。
// 任何新增开关都必须只改这里。
// 2026-12-04（OPEN-ISSUES §9 裁决）：发布构建按设计不默认安装 Present 钩子（零 Present 热路径
// 开销，异步交叠已在下帧 dispatch 内完成）；上述诊断功能（present_probe / fsr2_runtime_status /
// tone_map_hdr_backbuffer_to_sdr / final_scene_probe）仅在诊断构建按需启用；发布构建仅由下方
// NgxReflex（2026-12-23 起默认 on）按需启用。
// 2026-12-20（NgxReflex Phase 1）：NgxReflex=on/boost 且 ffx12::backend()==Ngx 时也启用 Present
// 钩子（发 Reflex 延迟标记与 NvAPI_D3D_Sleep）；off 或非 Ngx 后端仍为 false。
bool swapchain_present_hook_needed()
{
    if (g_config.hook_present || g_config.final_scene_probe || g_config.final_scene_snapshot ||
        g_config.hdr_composite_probe ||
        // 呈现诊断需要 Present 钩子才能观测 sync_interval/flags/帧间隔
        g_config.ffx12_present_probe)
        return true;
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    if (ffx12::backend() == ffx12::BackendKind::Ngx && ngx_reflex::requested())
        return true;
#endif
    return false;
}

bool swapchain_control_hook_needed()
{
    // ★ 把 Ngx 后端并入本谓词 —— 这是修既有刷新块的
    //   **可达性**，不是新功能。原实现把「ResizeBuffers 成功后重读后缓冲格式」
    //   （hooked_resize_buffers 内、ngx::set_swapchain_format 那一段）当成缺口已修，
    //   但本谓词当时只有 dlssg 与 HdrSwapchainForce 两项，而 HdrSwapchainForce 在
    //   发布构型恒假（见 hdr_swapchain_force_active）⇒ 在「NGX 后端 + 默认发布 ini
    //   + 未启用 dlssg 帧生成」构型下 resize_buffers 槽不会被 patch，那段刷新块
    //   不执行（静默：无日志、无报错）。
    // ★ 为什么 NGX 需要它：ngx 的 G10 判据（is_hdr10_color_space）依赖后缓冲格式
    //   的实时性。游戏在 SDR↔HDR / 全屏 / 分辨率切换时会重建交换链并可能改变
    //   BufferDesc.Format；只在 install_swapchain_hooks 里读一次，ngx 侧就会一直
    //   用安装时刻的旧格式。
    // 注：ffx12::backend() 与 BackendKind 在 Ffx12Backend.h 中无条件声明，
    //     Ffx12Backend.cpp 无条件进 target_sources ⇒ OFF 构型也安全，不需要 #if 守卫
    //     （与下方 swapchain_color_hook_needed 同构）。
    // ★ 副作用（改这里前必读）：本谓词 = should_hook_general_swapchain_controls，
    //   除 resize_buffers 外还会 patch set/get_fullscreen_state 与 resize_target
    //   三个槽（见 install_swapchain_hooks）。三者在 Ngx 构型且 dlssg 未启用时均为
    //   纯透传；只有 dlssg_dxgi_workaround_active() 为真时才短路，而那种情形
    //   本谓词本来就返回真、钩子本来就装 —— 即三个槽的行为与本次改动前一致。
    return dlssg_dxgi_workaround_active() || hdr_swapchain_force_active() || ffx12::pq_chain() ||
        ffx12::backend() == ffx12::BackendKind::Ngx;
}

bool swapchain_color_hook_needed()
{
    // T-8：ngx 后端需要读 swapchain 的 color space 来判定 IsHDR 标志。
    // 发布构建下 k_color_diagnostics_enabled / spoof / force 三者恒假，
    // 若不在此加条件，set_color_space1 hook 永不安装 ⇒ ngx 的 auto 探测退化为
    // 仅按输入纹理格式推导（不可靠：本机存在 10-bit SDR 会话）。
    // 注：ffx12::backend() 与 BackendKind 在 Ffx12Backend.h 中无条件声明，
    //     Ffx12Backend.cpp 无条件进 target_sources ⇒ OFF 构型也安全，不需要 #if 守卫。
    if (ffx12::backend() == ffx12::BackendKind::Ngx || ffx12::pq_chain())
        return true;
    return k_color_diagnostics_enabled || hdr_swapchain_spoof_active() || hdr_swapchain_force_active();
}

bool swapchain_hook_needed()
{
    return swapchain_present_hook_needed() || swapchain_control_hook_needed() || swapchain_color_hook_needed() ||
        g_config.native_ldr_swapchain_unorm;
}

void install_swapchain_hooks(IDXGISwapChain *swapchain)
{
    if (swapchain == nullptr)
        return;

    // 2026-12-20（NGX Reflex Phase 1）：交换链重建/地址复用（ABA）时通知 Reflex 重绑设备并丢弃未闭合帧；
    // NgxReflex=off 时 on_resize 仅一次原子读早退，不写任何原子标志。
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    ngx_reflex::on_resize(swapchain);
#endif

    // 2026-12-07（M-11）：登记游戏交换链至无锁白名单，使 Detours 回调可区分游戏交换链与外源交换链。
    if (!register_hooked_swapchain(swapchain))
    {
        LOG_WARN(blog::cat::hook, "swapchain_whitelist_full slot=swapchain swapchain=" +
            hex64(reinterpret_cast<std::uintptr_t>(swapchain)));
    }

    update_swapchain_backbuffer_resources(swapchain);

    const bool should_hook_present = swapchain_present_hook_needed();
    const bool should_hook_general_swapchain_controls = swapchain_control_hook_needed();
    const bool should_hook_native_ldr_resize = g_config.native_ldr_swapchain_unorm;
    const bool should_hook_swapchain_controls = should_hook_general_swapchain_controls || should_hook_native_ldr_resize;
    const bool should_hook_color = swapchain_color_hook_needed();
    if (!should_hook_present && !should_hook_swapchain_controls && !should_hook_color)
    {
        // 外层放行却在这里返回，说明两侧条件又不一致了（历史 bug）。
        LOG_WARN(blog::cat::hook, "swapchain_hook_decision install=0 reason=no_hook_flag"
            " outer_needed=" + std::to_string(swapchain_hook_needed() ? 1 : 0) +
            " present=" + std::to_string(should_hook_present ? 1 : 0) +
            " controls=" + std::to_string(should_hook_swapchain_controls ? 1 : 0) +
            " color=" + std::to_string(should_hook_color ? 1 : 0) +
            " swapchain=" + hex64(reinterpret_cast<std::uintptr_t>(swapchain)));
        return;
    }
    LOG_DEBUG(blog::cat::hook, "swapchain_hook_decision install=1"
        " present=" + std::to_string(should_hook_present ? 1 : 0) +
        " controls=" + std::to_string(should_hook_swapchain_controls ? 1 : 0) +
        " native_ldr_resize=" + std::to_string(should_hook_native_ldr_resize ? 1 : 0) +
        " color=" + std::to_string(should_hook_color ? 1 : 0) +
        " swapchain=" + hex64(reinterpret_cast<std::uintptr_t>(swapchain)));

    void *hook_instance = swapchain;
    IDXGISwapChain4 *swapchain4 = nullptr;
    IDXGISwapChain3 *swapchain3 = nullptr;
    bool supports_hdr_metadata = false;
    if (should_hook_color)
    {
        if (SUCCEEDED(swapchain->QueryInterface(__uuidof(IDXGISwapChain4), reinterpret_cast<void **>(&swapchain4))) && swapchain4 != nullptr)
        {
            if (static_cast<IDXGISwapChain *>(swapchain4) != swapchain)
            {
                LOG_WARN(blog::cat::hook, "swapchain_hook_identity_mismatch"
                    " swapchain=" + hex64(reinterpret_cast<std::uintptr_t>(swapchain)) +
                    " other=" + hex64(reinterpret_cast<std::uintptr_t>(swapchain4)) +
                    " iid=IDXGISwapChain4 action=fallback");
                swapchain4->Release();
                swapchain4 = nullptr;
                supports_hdr_metadata = false;
            }
            else
            {
                hook_instance = swapchain4;
                supports_hdr_metadata = true;
            }
        }
        else if (SUCCEEDED(swapchain->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void **>(&swapchain3))) && swapchain3 != nullptr)
        {
            if (static_cast<IDXGISwapChain *>(swapchain3) != swapchain)
            {
                LOG_WARN(blog::cat::hook, "swapchain_hook_identity_mismatch"
                    " swapchain=" + hex64(reinterpret_cast<std::uintptr_t>(swapchain)) +
                    " other=" + hex64(reinterpret_cast<std::uintptr_t>(swapchain3)) +
                    " iid=IDXGISwapChain3 action=fallback");
                swapchain3->Release();
                swapchain3 = nullptr;
            }
            else
            {
                hook_instance = swapchain3;
            }
        }
        else
        {
            LOG_DEBUG(blog::cat::hook, "dxgi_color_hooks_unavailable swapchain=" +
                hex64(reinterpret_cast<std::uintptr_t>(swapchain)) + " reason=no_IDXGISwapChain3");
            if (!should_hook_present && !should_hook_swapchain_controls)
                return;
        }
    }

    if (hook_instance != swapchain && !register_hooked_swapchain(hook_instance))
    {
        LOG_WARN(blog::cat::hook, "swapchain_whitelist_full slot=hook_instance instance=" +
            hex64(reinterpret_cast<std::uintptr_t>(hook_instance)));
    }

    // 2026-12-07（M-11，MAJOR-2）：统一改用 current_original_vtable_key(hook_instance) 直接读取 *object vtable，
    // 与回调侧口径完全一致，绝不调用 original_vtable_of_instance（避免命中其他已销毁对象的陈旧记录）。
    void **const original_vtable = current_original_vtable_key(hook_instance);
    if (original_vtable == nullptr)
    {
        LOG_WARN(blog::cat::hook, "swapchain_original_vtable_unavailable instance=" +
            hex64(reinterpret_cast<std::uintptr_t>(hook_instance)) + " action=skip_detour_no_original_key");
        if (swapchain4 != nullptr)
            swapchain4->Release();
        if (swapchain3 != nullptr)
            swapchain3->Release();
        return;
    }

    const bool has_color_interface = swapchain4 != nullptr || swapchain3 != nullptr;
    const bool any_slot_requested =
        should_hook_present || should_hook_swapchain_controls || (should_hook_color && has_color_interface);
    if (!any_slot_requested)
    {
        if (swapchain4 != nullptr)
            swapchain4->Release();
        if (swapchain3 != nullptr)
            swapchain3->Release();
        return;
    }

    if (should_hook_color && has_color_interface)
    {
        DXGI_SWAP_CHAIN_DESC desc {};
        if (SUCCEEDED(swapchain->GetDesc(&desc)))
        {
            if (is_sdr_8bit_swapchain_format(desc.BufferDesc.Format))
                ffx12::set_swapchain_hdr(false);
            LOG_DEBUG(blog::cat::hook, "dxgi_color_hooks_active swapchain=" +
                hex64(reinterpret_cast<std::uintptr_t>(hook_instance)) +
                " format=" + describe_dxgi_format(desc.BufferDesc.Format) +
                " size=" + std::to_string(desc.BufferDesc.Width) + "x" + std::to_string(desc.BufferDesc.Height) +
                " swapchain4=" + std::to_string(supports_hdr_metadata ? 1 : 0));
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
            if (is_sdr_8bit_swapchain_format(desc.BufferDesc.Format))
            {
                ngx::set_swapchain_hdr(false);
                ngx12::set_swapchain_hdr(false);
            }
            ngx::set_swapchain_format(desc.BufferDesc.Format);
#endif
        }
    }

    struct SwapchainSlotSpec
    {
        bool enabled;
        std::size_t vtable_index;
        void *detour;
    };
    const std::array<SwapchainSlotSpec, 8> slot_specs
    {{
        { should_hook_present, k_idx_present, reinterpret_cast<void *>(&hooked_present) },
        { should_hook_general_swapchain_controls, k_idx_set_fullscreen_state, reinterpret_cast<void *>(&hooked_set_fullscreen_state) },
        { should_hook_general_swapchain_controls, k_idx_get_fullscreen_state, reinterpret_cast<void *>(&hooked_get_fullscreen_state) },
        { should_hook_swapchain_controls, k_idx_resize_buffers, reinterpret_cast<void *>(&hooked_resize_buffers) },
        { should_hook_general_swapchain_controls, k_idx_resize_target, reinterpret_cast<void *>(&hooked_resize_target) },
        { should_hook_color && has_color_interface, k_idx_check_color_space_support, reinterpret_cast<void *>(&hooked_check_color_space_support) },
        { should_hook_color && has_color_interface, k_idx_set_color_space1, reinterpret_cast<void *>(&hooked_set_color_space1) },
        { should_hook_color && has_color_interface && supports_hdr_metadata, k_idx_set_hdr_metadata, reinterpret_cast<void *>(&hooked_set_hdr_metadata) },
    }};

    bool attach_failed = false;
    LONG attach_error = NO_ERROR;
    std::size_t pending_count = 0;
    std::size_t total_entries = 0;
    std::size_t conflict_count = 0;
    int registered_vtables = 0;

    {
        std::lock_guard detour_lock(g_swapchain_detours_mutex);
        // 2026-12-07（M-11）：使用栈上定长数组防止扩容导致 DetourAttach 悬垂指针；
        // 收集时先查全局已挂表，再线性扫描 pending[0..pending_count-1] 做同批去重与异 detour 冲突检查（MINOR-1）。
        SwapchainDetourEntry pending[8] {};
        void *existing_trampolines[8] {};
        int pending_indices[8] { -1, -1, -1, -1, -1, -1, -1, -1 };

        for (std::size_t s = 0; s < slot_specs.size(); ++s)
        {
            if (!slot_specs[s].enabled)
                continue;
            void *const raw_target = original_vtable[slot_specs[s].vtable_index];
            if (raw_target == nullptr)
                continue;

            const auto existing_it = g_swapchain_detour_trampolines.find(raw_target);
            if (existing_it != g_swapchain_detour_trampolines.end())
            {
                existing_trampolines[s] = existing_it->second;
                continue;
            }

            bool matched_pending = false;
            for (std::size_t p = 0; p < pending_count; ++p)
            {
                if (pending[p].raw_target == raw_target)
                {
                    if (pending[p].detour == slot_specs[s].detour)
                        pending_indices[s] = static_cast<int>(p);
                    else
                        ++conflict_count;
                    matched_pending = true;
                    break;
                }
            }
            if (!matched_pending && pending_count < 8)
            {
                pending[pending_count] = SwapchainDetourEntry { raw_target, raw_target, slot_specs[s].detour };
                pending_indices[s] = static_cast<int>(pending_count);
                ++pending_count;
            }
        }

        if (pending_count > 0)
        {
            LONG status = DetourTransactionBegin();
            if (status == NO_ERROR)
                status = DetourUpdateThread(GetCurrentThread());
            for (std::size_t p = 0; status == NO_ERROR && p < pending_count; ++p)
            {
                status = DetourAttach(&pending[p].trampoline, pending[p].detour);
            }
            if (status == NO_ERROR)
                status = DetourTransactionCommit();
            else
                DetourTransactionAbort();

            if (status != NO_ERROR)
            {
                attach_failed = true;
                attach_error = status;
            }
            else
            {
                for (std::size_t p = 0; p < pending_count; ++p)
                {
                    g_swapchain_detour_trampolines.try_emplace(pending[p].raw_target, pending[p].trampoline);
                    g_swapchain_detour_entries.push_back(pending[p]);
                }
            }
        }

        if (!attach_failed)
        {
            auto resolve_trampoline = [&](std::size_t s) -> void *
            {
                if (existing_trampolines[s] != nullptr)
                    return existing_trampolines[s];
                if (pending_indices[s] >= 0)
                    return pending[pending_indices[s]].trampoline;
                return nullptr;
            };

            if (void *const present_trampoline = resolve_trampoline(0))
            {
                const auto fn = reinterpret_cast<present_fn>(present_trampoline);
                std::lock_guard lock(g_swapchain_present_mutex);
                if (g_original_present == nullptr)
                    g_original_present = fn;
                g_original_present_by_instance.try_emplace(hook_instance, fn);
                g_original_present_by_instance.try_emplace(swapchain, fn);
                g_original_present_by_vtable.try_emplace(original_vtable, fn);
            }
            if (void *const resize_trampoline = resolve_trampoline(3))
            {
                const auto fn = reinterpret_cast<resize_buffers_fn>(resize_trampoline);
                std::lock_guard lock(g_swapchain_resize_mutex);
                if (g_original_resize_buffers == nullptr)
                    g_original_resize_buffers = fn;
                g_original_resize_buffers_by_instance.try_emplace(hook_instance, fn);
            }
            {
                std::lock_guard lock(g_swapchain_vtable_originals_mutex);
                if (void *const fn_ptr = resolve_trampoline(1))
                {
                    const auto fn = reinterpret_cast<set_fullscreen_state_fn>(fn_ptr);
                    if (g_original_set_fullscreen_state == nullptr)
                        g_original_set_fullscreen_state = fn;
                    registered_vtables += g_original_set_fullscreen_state_by_vtable.try_emplace(original_vtable, fn).second ? 1 : 0;
                }
                if (void *const fn_ptr = resolve_trampoline(2))
                {
                    const auto fn = reinterpret_cast<get_fullscreen_state_fn>(fn_ptr);
                    if (g_original_get_fullscreen_state == nullptr)
                        g_original_get_fullscreen_state = fn;
                    registered_vtables += g_original_get_fullscreen_state_by_vtable.try_emplace(original_vtable, fn).second ? 1 : 0;
                }
                if (void *const fn_ptr = resolve_trampoline(3))
                {
                    const auto fn = reinterpret_cast<resize_buffers_fn>(fn_ptr);
                    registered_vtables += g_original_resize_buffers_by_vtable.try_emplace(original_vtable, fn).second ? 1 : 0;
                }
                if (void *const fn_ptr = resolve_trampoline(4))
                {
                    const auto fn = reinterpret_cast<resize_target_fn>(fn_ptr);
                    if (g_original_resize_target == nullptr)
                        g_original_resize_target = fn;
                    registered_vtables += g_original_resize_target_by_vtable.try_emplace(original_vtable, fn).second ? 1 : 0;
                }
                if (void *const fn_ptr = resolve_trampoline(5))
                {
                    const auto fn = reinterpret_cast<check_color_space_support_fn>(fn_ptr);
                    if (g_original_check_color_space_support == nullptr)
                        g_original_check_color_space_support = fn;
                    registered_vtables += g_original_check_color_space_support_by_vtable.try_emplace(original_vtable, fn).second ? 1 : 0;
                }
                if (void *const fn_ptr = resolve_trampoline(6))
                {
                    const auto fn = reinterpret_cast<set_color_space1_fn>(fn_ptr);
                    if (g_original_set_color_space1 == nullptr)
                        g_original_set_color_space1 = fn;
                    registered_vtables += g_original_set_color_space1_by_vtable.try_emplace(original_vtable, fn).second ? 1 : 0;
                }
                if (void *const fn_ptr = resolve_trampoline(7))
                {
                    const auto fn = reinterpret_cast<set_hdr_metadata_fn>(fn_ptr);
                    if (g_original_set_hdr_metadata == nullptr)
                        g_original_set_hdr_metadata = fn;
                    registered_vtables += g_original_set_hdr_metadata_by_vtable.try_emplace(original_vtable, fn).second ? 1 : 0;
                }
            }
            total_entries = g_swapchain_detour_entries.size();
        }
    }

    if (attach_failed)
    {
        LOG_WARN(blog::cat::hook, "swapchain_hook_result method=detours swapchain=" +
            hex64(reinterpret_cast<std::uintptr_t>(hook_instance)) +
            " error=" + std::to_string(attach_error) +
            " pending=" + std::to_string(pending_count) +
            " action=attach_failed");
        if (swapchain4 != nullptr)
            swapchain4->Release();
        if (swapchain3 != nullptr)
            swapchain3->Release();
        return;
    }

    if (conflict_count > 0)
    {
        LOG_WARN(blog::cat::hook, "swapchain_detour_target_conflict swapchain=" +
            hex64(reinterpret_cast<std::uintptr_t>(hook_instance)) +
            " conflicts=" + std::to_string(conflict_count));
    }

    LOG_INFO(blog::cat::hook, "swapchain_hook_result method=detours swapchain=" +
        hex64(reinterpret_cast<std::uintptr_t>(hook_instance)) +
        " key=" + hex64(reinterpret_cast<std::uintptr_t>(original_vtable)) +
        " attached=" + std::to_string(pending_count) +
        " total=" + std::to_string(total_entries) +
        " registered_vtables=" + std::to_string(registered_vtables) +
        " action=installed");

    if (swapchain4 != nullptr)
        swapchain4->Release();
    if (swapchain3 != nullptr)
        swapchain3->Release();
}

void uninstall_swapchain_detour_hooks()
{
    // 2026-12-07（M-11）：DLL_PROCESS_DETACH（reserved == nullptr）期间执行，遵循 loader-lock 安全规范只用 try_to_lock。
    std::unique_lock lock(g_swapchain_detours_mutex, std::try_to_lock);
    if (!lock.owns_lock() || g_swapchain_detour_entries.empty())
        return;

    LONG status = DetourTransactionBegin();
    if (status == NO_ERROR)
        status = DetourUpdateThread(GetCurrentThread());
    for (auto &entry : g_swapchain_detour_entries)
    {
        if (status != NO_ERROR)
            break;
        if (entry.trampoline != nullptr && entry.detour != nullptr)
            status = DetourDetach(&entry.trampoline, entry.detour);
    }
    if (status == NO_ERROR)
        status = DetourTransactionCommit();
    else
        DetourTransactionAbort();

    if (status == NO_ERROR)
    {
        g_swapchain_detour_entries.clear();
        g_swapchain_detour_trampolines.clear();
    }
}

void set_output_size(UINT width, UINT height, const char *source)
{
    if (width == 0 || height == 0)
        return;

    bool changed = false;
    {
        std::lock_guard lock(g_state_mutex);
        changed = g_state.backbuffer_width != width || g_state.backbuffer_height != height;
        g_state.backbuffer_width = width;
        g_state.backbuffer_height = height;
    }

    if (changed)
        LOG_INFO(blog::cat::core, std::string(source) + " output_size=" + std::to_string(width) + "x" + std::to_string(height));
}

// 2026-11-21（自递归修复）：取工厂「原函数」时**只能**用原始 vtable。
// 为什么需要单独一个取值函数：IDXGIFactory 与 IDXGIFactory2 的 GetParent 返回**同一个对象**
//   （实测两接口指针相同、vtable 相同），而 install_factory2_hooks 的补丁集同时改写槽 10 与槽 15。
//   所以一旦该实例被克隆过，*reinterpret_cast<void ***>(instance) 已经是克隆体，槽 10 上是
//   hooked_factory_create_swap_chain —— 把它当「原函数」缓存下来，钩子里的原函数调用就会跳回
//   自己（无限递归）。实测：调用槽 10 抛 0xC00000FD（栈溢出）。
// 取值顺序（先查表、后解引用）：
//   ① g_original_vtables 命中 ⇒ 用克隆时记录下的那张表（唯一可信来源）；
//   ② 否则仅当该实例从未被克隆（g_cloned_vtables 未命中）才解引用当前 vptr；
//   ③ 已克隆但表里没有记录（不应出现）⇒ 返回 nullptr，由调用点跳过缓存并留 WARN ——
//      宁可留空也不要再缓存一个可能是钩子的地址。
// 与 clone_and_patch_vtable / set_cloned_vtable_enabled 共用 g_vtable_mutex：两张表会在安装钩子
//   的线程上被写，不加锁读是数据竞争。
void **original_vtable_of_instance(void *instance)
{
    if (instance == nullptr)
        return nullptr;

    std::lock_guard lock(g_vtable_mutex);
    const auto original = g_original_vtables.find(instance);
    if (original != g_original_vtables.end())
        return original->second;
    if (g_cloned_vtables.contains(instance))
        return nullptr; // 已被克隆却查不到原表：克隆体不能当原表用
    return *reinterpret_cast<void ***>(instance);
}

// 2026-11-21（自递归修复）：缓存动作**必须发生在任何克隆之前**，且来源是原始表。
// 两个 install 函数既会被 install_factory_hooks_from_device 依次调用，也可能被单独调用，
//   所以判空 + 取值这一步必须留在各自入口里（不能只修 _from_device 那条路径）；
//   _from_device 额外在克隆前先调用它一次，保证「先缓存、后克隆」这个顺序在全路径成立。
// 取不到原始函数时不做任何写入（保持 nullptr），由钩子里的判空兜底返回 E_FAIL，
//   绝不会把钩子自身缓存成「原函数」。
void cache_original_factory_create_swap_chain(IDXGIFactory *factory)
{
    if (factory == nullptr || g_original_factory_create_swap_chain != nullptr)
        return;

    void **const vtable = original_vtable_of_instance(factory);
    if (vtable == nullptr)
    {
        LOG_WARN(blog::cat::hook, "factory_original_cache_unavailable what=factory"
            " instance=" + hex64(reinterpret_cast<std::uintptr_t>(factory)) +
            " slot=" + std::to_string(k_idx_factory_create_swap_chain) + " action=leave_null");
        return;
    }
    g_original_factory_create_swap_chain = reinterpret_cast<factory_create_swap_chain_fn>(vtable[k_idx_factory_create_swap_chain]);
}

void cache_original_factory2_create_swap_chain_for_hwnd(IDXGIFactory2 *factory)
{
    if (factory == nullptr || g_original_factory2_create_swap_chain_for_hwnd != nullptr)
        return;

    void **const vtable = original_vtable_of_instance(factory);
    if (vtable == nullptr)
    {
        LOG_WARN(blog::cat::hook, "factory_original_cache_unavailable what=factory2"
            " instance=" + hex64(reinterpret_cast<std::uintptr_t>(factory)) +
            " slot=" + std::to_string(k_idx_factory2_create_swap_chain_for_hwnd) + " action=leave_null");
        return;
    }
    g_original_factory2_create_swap_chain_for_hwnd = reinterpret_cast<factory2_create_swap_chain_for_hwnd_fn>(vtable[k_idx_factory2_create_swap_chain_for_hwnd]);
}

void install_factory_hooks(IDXGIFactory *factory)
{
    if (factory == nullptr)
        return;

    cache_original_factory_create_swap_chain(factory);

    clone_and_patch_vtable(factory, k_factory_vtable_size, {
        { k_idx_factory_create_swap_chain, reinterpret_cast<void *>(&hooked_factory_create_swap_chain) },
    }, "factory");
}

void install_factory2_hooks(IDXGIFactory2 *factory)
{
    if (factory == nullptr)
        return;

    cache_original_factory2_create_swap_chain_for_hwnd(factory);

    clone_and_patch_vtable(factory, k_factory2_vtable_size, {
        { k_idx_factory_create_swap_chain, reinterpret_cast<void *>(&hooked_factory_create_swap_chain) },
        { k_idx_factory2_create_swap_chain_for_hwnd, reinterpret_cast<void *>(&hooked_factory2_create_swap_chain_for_hwnd) },
    }, "factory2");
}

void install_factory_hooks_from_device(ID3D11Device *device)
{
    if (device == nullptr)
        return;

    IDXGIDevice *dxgi_device = nullptr;
    if (FAILED(device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void **>(&dxgi_device))) || dxgi_device == nullptr)
        return;

    IDXGIAdapter *adapter = nullptr;
    if (FAILED(dxgi_device->GetAdapter(&adapter)) || adapter == nullptr)
    {
        dxgi_device->Release();
        return;
    }

    // 2026-11-21（自递归修复）：两个 GetParent 都提前到**任何克隆之前**。
    // 实测这两个调用返回同一对象、同一张 vtable，而 factory2 的补丁集同时改写槽 10 ——
    // 若按原顺序「先装 factory2、后装 factory」，装 factory 时读到的已是克隆体，
    // 槽 10 上是钩子本身（实测调用槽 10 抛 0xC00000FD 栈溢出）。
    // 因此这里分两步：先取到两个接口并缓存原函数，再分别装钩。
    IDXGIFactory2 *factory2 = nullptr;
    const bool has_factory2 = SUCCEEDED(adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void **>(&factory2))) && factory2 != nullptr;

    IDXGIFactory *factory = nullptr;
    const bool has_factory = SUCCEEDED(adapter->GetParent(__uuidof(IDXGIFactory), reinterpret_cast<void **>(&factory))) && factory != nullptr;

    if (has_factory2)
        cache_original_factory2_create_swap_chain_for_hwnd(factory2);
    if (has_factory)
        cache_original_factory_create_swap_chain(factory);

    if (has_factory2)
    {
        install_factory2_hooks(factory2);
        factory2->Release();
    }

    if (has_factory)
    {
        install_factory_hooks(factory);
        factory->Release();
    }

    install_hdr_output_desc_probe_from_adapter(adapter);
    adapter->Release();
    dxgi_device->Release();
}

HRESULT WINAPI hooked_create_device_and_swapchain(
    IDXGIAdapter *adapter,
    D3D_DRIVER_TYPE driver_type,
    HMODULE software,
    UINT flags,
    const D3D_FEATURE_LEVEL *feature_levels,
    UINT feature_levels_count,
    UINT sdk_version,
    const DXGI_SWAP_CHAIN_DESC *swapchain_desc,
    IDXGISwapChain **swapchain,
    ID3D11Device **device,
    D3D_FEATURE_LEVEL *feature_level,
    ID3D11DeviceContext **context)
{
    // 旧 On12 引导移除（旧方案隔离）。
    DXGI_SWAP_CHAIN_DESC effective_swapchain_desc {};
    const DXGI_SWAP_CHAIN_DESC *effective_desc = swapchain_desc;
    if (g_config.native_ldr_swapchain_unorm && swapchain_desc != nullptr &&
        swapchain_desc->BufferDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
    {
        effective_swapchain_desc = *swapchain_desc;
        effective_swapchain_desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        effective_desc = &effective_swapchain_desc;
        LOG_INFO(blog::cat::hdr, "native_ldr_swapchain_format from=29/R8G8B8A8_UNORM_SRGB to=28/R8G8B8A8_UNORM api=CreateDeviceAndSwapChain");
    }

    const HRESULT hr = g_original_create_device_and_swapchain(
        adapter,
        driver_type,
        software,
        flags,
        feature_levels,
        feature_levels_count,
        sdk_version,
        effective_desc,
        swapchain,
        device,
        feature_level,
        context);

    if (SUCCEEDED(hr))
    {
        // 2026-12-06：只跳过驱动/覆盖层自建的 device（本行是排查插帧冲突的主要证据，不门控）。
        // ★ _ReturnAddress() 必须在钩子函数体内取：放进 helper 会拿到 helper 自己的返回地址。
        void *const caller_address = _ReturnAddress();
        const bool foreign_device = caller_is_driver_or_overlay_module(caller_address);
        LOG_INFO(blog::cat::hook, std::string("device_create api=CreateDeviceAndSwapChain caller=") +
            module_path_from_address(caller_address) + " action=" + (foreign_device ? "skip" : "hook"));
        if (foreign_device)
            return hr;
        install_device_hooks(device != nullptr ? *device : nullptr);
        install_factory_hooks_from_device(device != nullptr ? *device : nullptr);
        install_context_hooks(context != nullptr ? *context : nullptr);
        route_from_d3d11_device(device != nullptr ? *device : nullptr); // 设备级路由补检
        if (swapchain != nullptr && *swapchain != nullptr)
        {
            DXGI_SWAP_CHAIN_DESC created_desc {};
            if (SUCCEEDED((*swapchain)->GetDesc(&created_desc)))
                set_output_size(created_desc.BufferDesc.Width, created_desc.BufferDesc.Height, "CreateDeviceAndSwapChain");
            if (swapchain_hook_needed())
                install_swapchain_hooks(*swapchain);
        }
        LOG_INFO(blog::cat::core, "hooked D3D11CreateDeviceAndSwapChain");
    }
    return hr;
}

HRESULT WINAPI hooked_create_device(
    IDXGIAdapter *adapter,
    D3D_DRIVER_TYPE driver_type,
    HMODULE software,
    UINT flags,
    const D3D_FEATURE_LEVEL *feature_levels,
    UINT feature_levels_count,
    UINT sdk_version,
    ID3D11Device **device,
    D3D_FEATURE_LEVEL *feature_level,
    ID3D11DeviceContext **context)
{
    // 旧 On12 引导移除（旧方案隔离）。
    const HRESULT hr = g_original_create_device(
        adapter,
        driver_type,
        software,
        flags,
        feature_levels,
        feature_levels_count,
        sdk_version,
        device,
        feature_level,
        context);

    if (SUCCEEDED(hr))
    {
        // 2026-12-06：只跳过驱动/覆盖层自建的 device（同上，不门控）。
        void *const caller_address = _ReturnAddress();
        const bool foreign_device = caller_is_driver_or_overlay_module(caller_address);
        LOG_INFO(blog::cat::hook, std::string("device_create api=CreateDevice caller=") +
            module_path_from_address(caller_address) + " action=" + (foreign_device ? "skip" : "hook"));
        if (foreign_device)
            return hr;
        install_device_hooks(device != nullptr ? *device : nullptr);
        install_factory_hooks_from_device(device != nullptr ? *device : nullptr);
        install_context_hooks(context != nullptr ? *context : nullptr);
        route_from_d3d11_device(device != nullptr ? *device : nullptr); // 设备级路由补检
        LOG_INFO(blog::cat::core, "hooked D3D11CreateDevice");
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hooked_factory_create_swap_chain(IDXGIFactory *factory, IUnknown *device, DXGI_SWAP_CHAIN_DESC *desc, IDXGISwapChain **swapchain)
{
#if defined(DX11FSRBRIDGE_FG_DXGI_DIAGNOSTICS)
    const std::uint64_t request_id = g_dxgi_swapchain_request_id.fetch_add(1, std::memory_order_relaxed) + 1;
    void *const caller = _ReturnAddress();
    LOG_DEBUG(blog::cat::hook, "dxgi_swapchain_request id=" + std::to_string(request_id) +
        " api=CreateSwapChain caller=" + module_path_from_address(caller) +
        " factory=" + hex64(reinterpret_cast<std::uintptr_t>(factory)) +
        " device={" + describe_dxgi_swapchain_device(device) + "} " +
        describe_dxgi_swapchain_desc(desc));
#endif

    DXGI_SWAP_CHAIN_DESC effective_swapchain_desc {};
    DXGI_SWAP_CHAIN_DESC *effective_desc = desc;
    if (g_config.native_ldr_swapchain_unorm && desc != nullptr &&
        desc->BufferDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
    {
        effective_swapchain_desc = *desc;
        effective_swapchain_desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        effective_desc = &effective_swapchain_desc;
        LOG_INFO(blog::cat::hdr, "native_ldr_swapchain_format from=29/R8G8B8A8_UNORM_SRGB to=28/R8G8B8A8_UNORM api=CreateSwapChain");
    }

    // 2026-11-21（自递归修复）：判空与 hooked_present 的既有写法一致。
    // 取不到原函数时返回失败而不是解引用 —— 此前这条路径把「钩子自身」当原函数，
    // 一旦被调用就无限递归（栈溢出）；改成返回 E_FAIL 后，最坏情况只是创建交换链失败，
    // 不会带走整个进程。未验证部分：本行触发时的游戏侧现象未实测（生产里目前没有解引用空指针的路径）。
    factory_create_swap_chain_fn const original_create_swap_chain = g_original_factory_create_swap_chain;
    HRESULT hr = original_create_swap_chain != nullptr
        ? original_create_swap_chain(factory, device, effective_desc, swapchain)
        : E_FAIL;
#if defined(DX11FSRBRIDGE_FG_DXGI_DIAGNOSTICS)
    LOG_DEBUG(blog::cat::hook, "dxgi_swapchain_result id=" + std::to_string(request_id) +
        " api=CreateSwapChain hr=" + hex32(static_cast<std::uint32_t>(hr)) +
        " swapchain=" + hex64(reinterpret_cast<std::uintptr_t>(swapchain != nullptr ? *swapchain : nullptr)));
#endif
    if (SUCCEEDED(hr))
    {
        if (desc != nullptr)
            set_output_size(desc->BufferDesc.Width, desc->BufferDesc.Height, "CreateSwapChain");
        if (swapchain_hook_needed())
            install_swapchain_hooks(swapchain != nullptr ? *swapchain : nullptr);
        if (desc != nullptr)
            LOG_INFO(blog::cat::core, "hooked CreateSwapChain size=" + std::to_string(desc->BufferDesc.Width) + "x" + std::to_string(desc->BufferDesc.Height));
        else
            LOG_INFO(blog::cat::core, "hooked CreateSwapChain");
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hooked_factory2_create_swap_chain_for_hwnd(IDXGIFactory2 *factory, IUnknown *device, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1 *desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreen_desc, IDXGIOutput *restrict_to_output, IDXGISwapChain1 **swapchain)
{
#if defined(DX11FSRBRIDGE_FG_DXGI_DIAGNOSTICS)
    const std::uint64_t request_id = g_dxgi_swapchain_request_id.fetch_add(1, std::memory_order_relaxed) + 1;
    void *const caller = _ReturnAddress();
    LOG_DEBUG(blog::cat::hook, "dxgi_swapchain_request id=" + std::to_string(request_id) +
        " api=CreateSwapChainForHwnd caller=" + module_path_from_address(caller) +
        " factory=" + hex64(reinterpret_cast<std::uintptr_t>(factory)) +
        " restrict_output=" + hex64(reinterpret_cast<std::uintptr_t>(restrict_to_output)) +
        " device={" + describe_dxgi_swapchain_device(device) + "} " +
        describe_dxgi_swapchain_desc(desc) + " " +
        describe_dxgi_fullscreen_desc(fullscreen_desc) + " " +
        describe_dxgi_window(hwnd));
#endif

    DXGI_SWAP_CHAIN_DESC1 effective_swapchain_desc {};
    const DXGI_SWAP_CHAIN_DESC1 *effective_desc = desc;
    if (g_config.native_ldr_swapchain_unorm && desc != nullptr &&
        desc->Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
    {
        effective_swapchain_desc = *desc;
        effective_swapchain_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        effective_desc = &effective_swapchain_desc;
        LOG_INFO(blog::cat::hdr, "native_ldr_swapchain_format from=29/R8G8B8A8_UNORM_SRGB to=28/R8G8B8A8_UNORM api=CreateSwapChainForHwnd");
    }

    // 2026-11-21（自递归修复）：判空写法同 hooked_present / hooked_factory_create_swap_chain。
    factory2_create_swap_chain_for_hwnd_fn const original_create_swap_chain_for_hwnd = g_original_factory2_create_swap_chain_for_hwnd;

    // 2026-12-20（Stage B，NGX DLSS-G Phase 1）：代理建链重入直接透传原函数，
    // 不得再走代理逻辑或对 Streamline 真实交换链安装钩子（不调 set_output_size/install_swapchain_hooks）。
    if (g_in_d3d12_proxy_create_swapchain)
    {
        return original_create_swap_chain_for_hwnd != nullptr
            ? original_create_swap_chain_for_hwnd(factory, device, hwnd, desc, fullscreen_desc,
                                                  restrict_to_output, swapchain)
            : E_FAIL;
    }

    // 2026-12-20（Phase 1 / 2A / Stage B：共享 BackBuffer D3D12 Flip SwapChain 代理）：
    // 触发条件：Ffx12D3D12SwapChain=1、Ffx12FrameGen=1 或 NgxDlssg=on（即使 Ffx12D3D12SwapChain=0）。
    // 仅对 D3D11 游戏设备生效；失败按策略回退普通代理或原生 CreateSwapChainForHwnd（fail-open）。
    const bool want_proxy =
        (g_config.ffx12_d3d12_swapchain || g_config.ffx12_frame_gen ||
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
         g_config.ngx_dlssg_on ||
#endif
         false) &&
        original_create_swap_chain_for_hwnd != nullptr &&
        device != nullptr && hwnd != nullptr && effective_desc != nullptr && swapchain != nullptr;
    if (want_proxy)
    {
        ID3D11Device *d11_dev = nullptr;
        if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D11Device),
                                              reinterpret_cast<void **>(&d11_dev))) &&
            d11_dev != nullptr)
        {
            d3d12_proxy::CreateCallbacks cb {};
            cb.log = [](const std::string &line) { LOG_INFO(blog::cat::core, line); };
            cb.on_hdr = [](bool hdr10) {
                ffx12::set_swapchain_hdr(hdr10);
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
                ngx::set_swapchain_hdr(hdr10);
                ngx12::set_swapchain_hdr(hdr10);
#endif
            };
            cb.on_size = [](std::uint32_t w, std::uint32_t h) {
                set_output_size(w, h, "D3D12ProxySwapChain");
            };
            // 2026-12-21：代理销毁回调统一由 cb.on_destroy 负责（Streamline 与普通代理均触发），
            // 避免共享外部 D3D12 设备在代理销毁后仍指向已释放设备（含 FFX 与 NGX 两处引用）。
            cb.on_destroy = []() {
                ffx12::set_fg_frame_export_callback(nullptr);
                ffx12::set_external_d3d12_device(nullptr);
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
                ngx12::set_external_d3d12_device(nullptr);
#endif
            };
            // 2026-12-23（NgxReflex 默认挂载）：ngx 后端下将非 Streamline 代理交换链接入 Reflex；
            // 回调均锁外调用，代理路径直接传入 D3D12 设备供 NVAPI/fakenvapi 绑定。
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
            cb.on_sync_present_pre = [](void *proxy, ID3D12Device *d12_dev) {
                if (ffx12::backend() == ffx12::BackendKind::Ngx)
                    ngx_reflex::on_present_pre(proxy, d12_dev);
            };
#endif
            // 2026-12-23（P1 多实例活性改用 Present 帧级）：代理路径的 Present 完成回调
            // 同样要推进帧计数，因此移到 NGX 门控之外（NGX OFF 构型也需要该计数）。
            // Reflex 回调仍只在 NGX 构型且后端为 Ngx 时编译/调用；NGX OFF 下用 (void)
            // 消掉未用参数告警（present_hr 已被上方 SUCCEEDED 判断使用）。
            cb.on_sync_present_post = [](void *proxy, std::int32_t present_hr) {
                if (SUCCEEDED(static_cast<HRESULT>(present_hr)))
                    g_p1_present_epoch.fetch_add(1, std::memory_order_relaxed);
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
                if (ffx12::backend() == ffx12::BackendKind::Ngx)
                    ngx_reflex::on_present_post(proxy, present_hr);
#else
                (void)proxy;
#endif
            };
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
            cb.on_sync_resize = [](void *proxy) {
                if (ffx12::backend() == ffx12::BackendKind::Ngx)
                    ngx_reflex::on_resize(proxy);
            };
#endif
            bool dlssg_streamline_allowed = false;
            // 2026-12-21：无条件幂等落位后端选择（Ffx12Backend=auto 时按适配器决定），
            // 供下方后端专属帧生成路由（NGX=DLSS-G / native=FSRFG）判断。
            route_from_d3d11_device(d11_dev);
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
            if (g_config.ngx_dlssg_on)
            {
                dlssg_streamline_allowed = ngx_dlssg::precheck_allow();
                if (!dlssg_streamline_allowed)
                    ngx::set_dlssg_shared_input(false);
            }
#endif
            // 2026-12-21：默认情况下 NGX 后端帧生成只走 DLSS-G，FFX（native）超分后端只走 FSRFG。
            const bool backend_is_native = (ffx12::backend() == ffx12::BackendKind::Native);
            const bool want_fg =
                g_config.ffx12_frame_gen && backend_is_native && !dlssg_streamline_allowed;
            if (g_config.ffx12_frame_gen && !backend_is_native && !dlssg_streamline_allowed)
                LOG_INFO(blog::cat::core, "ffx12_frame_gen skipped reason=ngx_backend");
            const bool opti_fsrfg_input = want_fg && optiscaler_fg_input_is_fsrfg();
            cb.enable_frame_gen = want_fg;
            cb.enable_hudless = want_fg && g_config.ffx12_frame_gen_hudless;
            cb.enable_separate_ui = want_fg && g_config.ffx12_frame_gen_hudless && !opti_fsrfg_input;
            if (opti_fsrfg_input)
                LOG_INFO(blog::cat::core, "d3d12_proxy_fg optiscaler_fsrfg_input=1 ui_sep=0 mode=hudless_color");
            cb.fg_dll_dir = g_module_dir.wstring();
            bool handled_proxy = false;
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
            if (dlssg_streamline_allowed)
            {
                cb.streamline.user = nullptr;
                cb.streamline.create_swapchain = [](void * /*user*/,
                                                    IDXGIFactory2 *native_factory,
                                                    ID3D12Device *native_d12,
                                                    const DXGI_SWAP_CHAIN_DESC1 *d12_desc,
                                                    HWND hwnd_in,
                                                    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fs_desc,
                                                    IDXGIOutput *restrict_out,
                                                    ID3D12Device **out_proxy_d12,
                                                    ID3D12CommandQueue **out_proxy_queue,
                                                    IDXGIFactory2 **out_proxy_factory,
                                                    IDXGISwapChain1 **out_real_sc,
                                                    HRESULT *out_hr) -> bool {
                    void *p_d12 = nullptr;
                    void *p_queue = nullptr;
                    void *p_factory = nullptr;
                    void *p_sc = nullptr;
                    std::int32_t hr32 = static_cast<std::int32_t>(E_FAIL);
                    const bool ok = ngx_dlssg::init_streamline_swapchain(
                        native_factory, native_d12, d12_desc, hwnd_in, fs_desc, restrict_out,
                        &p_d12, &p_queue, &p_factory, &p_sc, &hr32);
                    if (out_proxy_d12 != nullptr)
                        *out_proxy_d12 = static_cast<ID3D12Device *>(p_d12);
                    if (out_proxy_queue != nullptr)
                        *out_proxy_queue = static_cast<ID3D12CommandQueue *>(p_queue);
                    if (out_proxy_factory != nullptr)
                        *out_proxy_factory = static_cast<IDXGIFactory2 *>(p_factory);
                    if (out_real_sc != nullptr)
                        *out_real_sc = static_cast<IDXGISwapChain1 *>(p_sc);
                    if (out_hr != nullptr)
                        *out_hr = static_cast<HRESULT>(hr32);
                    return ok;
                };
                cb.streamline.on_present_pre = [](void * /*user*/, void *proxy) {
                    ngx_dlssg::on_sdr_ui_extract_pre_present(d3d12_proxy::get_backbuffer_d11_raw());
                    ngx_dlssg::on_present_pre(proxy);
                };
                cb.streamline.on_present_post = [](void * /*user*/, void *proxy,
                                                   std::int32_t present_hr,
                                                   std::uint64_t v_post) {
                    // 2026-12-23（P1 多实例活性改用 Present 帧级）：仅成功完成时推进帧计数；
                    // ngx_dlssg::on_present_post 仍无条件调用（其内部状态机需看到失败结果）。
                    if (SUCCEEDED(static_cast<HRESULT>(present_hr)))
                        g_p1_present_epoch.fetch_add(1, std::memory_order_relaxed);
                    ngx_dlssg::on_present_post(proxy, present_hr, v_post);
                };
                cb.streamline.on_suspend_pre = [](void * /*user*/, void * /*proxy*/,
                                                  const char *reason) {
                    ngx_dlssg::on_suspend_pre(reason);
                };
                cb.streamline.on_state_post = [](void * /*user*/, void * /*proxy*/, bool ok,
                                                 std::uint32_t w, std::uint32_t h,
                                                 std::uint32_t fmt) {
                    ngx_dlssg::on_state_post(ok, w, h, fmt);
                };
                cb.streamline.on_destroy = [](void * /*user*/, void * /*proxy*/) {
                    ngx_dlssg::on_destroy();
                };
                cb.streamline.get_d12_completed_value = [](void * /*user*/,
                                                           std::uint64_t &out) -> bool {
                    return d3d12_proxy::get_d12_completed_value(out);
                };

                d3d12_proxy::CreateResult res {};
                HRESULT proxy_hr = E_FAIL;
                {
                    ScopedD3D12ProxyCreateGuard guard;
                    proxy_hr = d3d12_proxy::create_swap_chain_for_hwnd(
                        factory, original_create_swap_chain_for_hwnd, d11_dev, hwnd,
                        effective_desc, fullscreen_desc, restrict_to_output, cb, res);
                }
                if (SUCCEEDED(proxy_hr) && res.proxy_swapchain != nullptr)
                {
                    // 在释放 d11_dev / res.d12_device 前通知 NgxDlssG（内部 AddRef）。
                    ngx_dlssg::on_swapchain_created(
                        d11_dev, res.d12_device,
                        static_cast<IDXGISwapChain1 *>(res.proxy_swapchain));
                    if (res.d12_device != nullptr)
                    {
                        ffx12::set_external_d3d12_device(res.d12_device);
                        ngx12::set_external_d3d12_device(res.d12_device);
                        res.d12_device->Release();
                        res.d12_device = nullptr;
                    }
                    *swapchain = res.proxy_swapchain;
                    set_output_size(effective_desc->Width, effective_desc->Height,
                                    "CreateSwapChainForHwnd(D3D12Proxy)");
                    LOG_INFO(blog::cat::core,
                             "hooked CreateSwapChainForHwnd d3d12_proxy=1 streamline=1 size=" +
                                 std::to_string(effective_desc->Width) + "x" +
                                 std::to_string(effective_desc->Height));
                    handled_proxy = true;
                }
                else
                {
                    if (res.d12_device != nullptr)
                    {
                        res.d12_device->Release();
                        res.d12_device = nullptr;
                    }
                    LOG_WARN(blog::cat::core,
                             "d3d12_swapchain_proxy failed hr=" +
                                 hex64(static_cast<std::uint32_t>(proxy_hr)) +
                                 " streamline=1 fallback=" +
                                 (g_config.ffx12_d3d12_swapchain ? "plain_proxy" : "native_d3d11"));
                    // Streamline 建链失败 fail-open：绝不调 on_swapchain_created/set_yielded；
                    // 清空 Streamline 钩子；若 Ffx12D3D12SwapChain=1 则走下方普通代理重试，
                    // 否则回落原生 D3D11 并关闭共享输入请求。
                    cb.streamline = d3d12_proxy::StreamlineHooks {};
                    ngx::set_dlssg_shared_input(false);
                }
            }
#endif
            if (!handled_proxy && (g_config.ffx12_d3d12_swapchain || want_fg))
            {
                // 普通非 Streamline 代理（既有路径，或 Streamline 失败/预检拒绝后的重试）。
                d3d12_proxy::CreateResult res {};
                HRESULT proxy_hr = E_FAIL;
                {
                    ScopedD3D12ProxyCreateGuard guard;
                    proxy_hr = d3d12_proxy::create_swap_chain_for_hwnd(
                        factory, original_create_swap_chain_for_hwnd, d11_dev, hwnd,
                        effective_desc, fullscreen_desc, restrict_to_output, cb, res);
                }
                if (SUCCEEDED(proxy_hr) && res.proxy_swapchain != nullptr)
                {
                    if (res.d12_device != nullptr)
                    {
                        ffx12::set_external_d3d12_device(res.d12_device);
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
                        ngx12::set_external_d3d12_device(res.d12_device);
#endif
                        res.d12_device->Release();
                        res.d12_device = nullptr;
                    }
                    if (want_fg && d3d12_proxy::is_frame_gen_active())
                    {
                        // 2026-12-23（FFX FG 重塑）：FFX-FG 同步呈现路径要求超分同步（UpscaleEnd 当场捕获）。
                        ffx12::set_async_upscale(false);
                        LOG_INFO(blog::cat::core, "ffx12_fg sync_upscale_enforced=1");
                        ffx12::set_fg_frame_export_callback([](const ffx12::FgSharedFrameExport &ex) {
                            d3d12_proxy::FgFrameData fd {};
                            fd.depth = ex.depth;
                            fd.motion_vectors = ex.motion_vectors;
                            fd.depth_format = static_cast<DXGI_FORMAT>(ex.depth_format);
                            fd.mv_format = static_cast<DXGI_FORMAT>(ex.mv_format);
                            fd.upscale_fence = ex.fence;
                            fd.upscale_fence_value = ex.fence_value;
                            fd.render_width = ex.render_w;
                            fd.render_height = ex.render_h;
                            fd.jitter_x = ex.jitter_x;
                            fd.jitter_y = ex.jitter_y;
                            fd.mv_scale_x = ex.motion_scale_x;
                            fd.mv_scale_y = ex.motion_scale_y;
                            fd.frame_time_delta_ms = ex.frame_time_delta_ms;
                            fd.camera_near = ex.camera_near;
                            fd.camera_far = ex.camera_far;
                            fd.camera_fov_vertical = ex.camera_fov_vertical;
                            std::memcpy(fd.camera_position, ex.camera_position, sizeof(fd.camera_position));
                            std::memcpy(fd.camera_up, ex.camera_up, sizeof(fd.camera_up));
                            std::memcpy(fd.camera_right, ex.camera_right, sizeof(fd.camera_right));
                            std::memcpy(fd.camera_forward, ex.camera_forward, sizeof(fd.camera_forward));
                            fd.camera_pose_valid = ex.camera_pose_valid;
                            fd.mv_dequant_active = ex.mv_dequant_active;
                            fd.camera_src = ex.camera_src;
                            fd.reset = ex.reset;
                            fd.valid = true;
                            d3d12_proxy::submit_midframe_fg_data(fd);
                        });
                    }
                    else
                    {
                        ffx12::set_fg_frame_export_callback(nullptr);
                    }
                    *swapchain = res.proxy_swapchain;
                    set_output_size(effective_desc->Width, effective_desc->Height,
                                    "CreateSwapChainForHwnd(D3D12Proxy)");
                    LOG_INFO(blog::cat::core, "hooked CreateSwapChainForHwnd d3d12_proxy=1 fg=" +
                        std::to_string(d3d12_proxy::is_frame_gen_active() ? 1 : 0) +
                        " size=" + std::to_string(effective_desc->Width) + "x" +
                        std::to_string(effective_desc->Height));
                    handled_proxy = true;
                }
                else
                {
                    if (res.d12_device != nullptr)
                    {
                        res.d12_device->Release();
                        res.d12_device = nullptr;
                    }
                    LOG_WARN(blog::cat::core, "d3d12_swapchain_proxy failed hr=" +
                        hex64(static_cast<std::uint32_t>(proxy_hr)) + " fallback=native_d3d11");
                }
            }
            d11_dev->Release();
            if (handled_proxy)
                return S_OK;
        }
    }

    HRESULT hr = original_create_swap_chain_for_hwnd != nullptr
        ? original_create_swap_chain_for_hwnd(factory, device, hwnd, effective_desc, fullscreen_desc, restrict_to_output, swapchain)
        : E_FAIL;
#if defined(DX11FSRBRIDGE_FG_DXGI_DIAGNOSTICS)
    LOG_DEBUG(blog::cat::hook, "dxgi_swapchain_result id=" + std::to_string(request_id) +
        " api=CreateSwapChainForHwnd hr=" + hex32(static_cast<std::uint32_t>(hr)) +
        " swapchain=" + hex64(reinterpret_cast<std::uintptr_t>(swapchain != nullptr ? *swapchain : nullptr)));
#endif
    if (SUCCEEDED(hr))
    {
        if (desc != nullptr)
            set_output_size(desc->Width, desc->Height, "CreateSwapChainForHwnd");
        if (swapchain_hook_needed())
            install_swapchain_hooks(swapchain != nullptr ? *swapchain : nullptr);
        if (desc != nullptr)
            LOG_INFO(blog::cat::core, "hooked CreateSwapChainForHwnd size=" + std::to_string(desc->Width) + "x" + std::to_string(desc->Height));
        else
            LOG_INFO(blog::cat::core, "hooked CreateSwapChainForHwnd");
    }
    return hr;
}

void on_module_activity(const char *source, HMODULE module)
{
    if (module != nullptr && is_d3d11_module(module))
        LOG_INFO(blog::cat::core, std::string(source) + " loaded d3d11.dll");

    // 2026-12-20：D3D11 核心上下文钩子（Draw/PS 绑定等）就绪后不再每次 LoadLibrary
    // 全进程重扫 IAT（原先每次 LoadLibrary 枚举 100+ 模块并解析 PE 导入表）。
    if (g_original_draw_indexed != nullptr && g_original_ps_set_shader != nullptr)
        return;

    install_create_hooks_for_loaded_modules();
    install_loader_hooks_for_loaded_modules();
    install_hdr_environment_probe_for_loaded_modules();
#if defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
    // 旧 FSR2 shim 查询日志已移除（旧 OptiScaler 接入）。
#endif
}

HMODULE WINAPI hooked_load_library_a(LPCSTR file_name)
{
    const HMODULE module = g_original_load_library_a(file_name);
    on_module_activity("LoadLibraryA", module);
    return module;
}

HMODULE WINAPI hooked_load_library_w(LPCWSTR file_name)
{
    const HMODULE module = g_original_load_library_w(file_name);
    on_module_activity("LoadLibraryW", module);
    return module;
}

HMODULE WINAPI hooked_load_library_ex_a(LPCSTR file_name, HANDLE file, DWORD flags)
{
    const HMODULE module = g_original_load_library_ex_a(file_name, file, flags);
    on_module_activity("LoadLibraryExA", module);
    return module;
}

HMODULE WINAPI hooked_load_library_ex_w(LPCWSTR file_name, HANDLE file, DWORD flags)
{
    const HMODULE module = g_original_load_library_ex_w(file_name, file, flags);
    on_module_activity("LoadLibraryExW", module);
    return module;
}

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
LONG WINAPI hooked_display_config_get_device_info(DISPLAYCONFIG_DEVICE_INFO_HEADER *request)
{
    const LONG result = g_original_display_config_get_device_info != nullptr
        ? g_original_display_config_get_device_info(request)
        : ERROR_PROC_NOT_FOUND;

    if (!g_config.hdr_environment_probe || request == nullptr)
        return result;

    constexpr std::uint32_t k_advanced_color_info_2 = 15;
    const std::uint32_t query_type = static_cast<std::uint32_t>(request->type);
    if (query_type != DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO && query_type != k_advanced_color_info_2)
        return result;

    constexpr std::uint32_t k_log_limit = 32;
    const std::uint32_t call_index = g_hdr_environment_probe_call_count.fetch_add(1, std::memory_order_relaxed);
    if (call_index >= k_log_limit)
    {
        if (!g_hdr_environment_probe_suppressed_logged.exchange(true, std::memory_order_relaxed))
            LOG_DEBUG(blog::cat::probe, "hdr_environment_probe query log limit reached");
        return result;
    }

    std::ostringstream out;
    out << "hdr_environment_probe query=" << query_type
        << " result=" << result
        << " adapter=" << request->adapterId.HighPart << ":" << request->adapterId.LowPart
        << " target=" << request->id;

    if (result != ERROR_SUCCESS || request->size < sizeof(DISPLAYCONFIG_DEVICE_INFO_HEADER) + sizeof(std::uint32_t))
    {
        out << " response=unavailable size=" << request->size;
        LOG_INFO(blog::cat::hdr, out.str());
        return result;
    }

    const auto *flags = reinterpret_cast<const std::uint32_t *>(
        reinterpret_cast<const std::uint8_t *>(request) + sizeof(DISPLAYCONFIG_DEVICE_INFO_HEADER));
    const std::uint32_t value = *flags;
    if (query_type == DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO)
    {
        out << " advanced_supported=" << ((value & (1u << 0)) != 0 ? 1 : 0)
            << " advanced_enabled=" << ((value & (1u << 1)) != 0 ? 1 : 0)
            << " policy_disabled=" << ((value & (1u << 3)) != 0 ? 1 : 0);
    }
    else
    {
        out << " advanced_supported=" << ((value & (1u << 0)) != 0 ? 1 : 0)
            << " advanced_active=" << ((value & (1u << 1)) != 0 ? 1 : 0)
            << " hdr_supported=" << ((value & (1u << 4)) != 0 ? 1 : 0)
            << " hdr_user_enabled=" << ((value & (1u << 5)) != 0 ? 1 : 0);
    }
    LOG_INFO(blog::cat::hdr, out.str());
    return result;
}

LONG WINAPI hooked_display_config_set_device_info(DISPLAYCONFIG_DEVICE_INFO_HEADER *request)
{
    constexpr std::uint32_t k_set_advanced_color_state = 10;
    constexpr std::uint32_t k_set_hdr_state = 16;
    const std::uint32_t request_type = request != nullptr
        ? static_cast<std::uint32_t>(request->type)
        : UINT32_MAX;
    const bool is_hdr_state_request = request_type == k_set_advanced_color_state ||
        request_type == k_set_hdr_state;

    if (g_config.hdr_output_desc_spoof && is_hdr_state_request)
    {
        std::uint32_t requested_enabled = 0;
        if (request->size >= sizeof(DISPLAYCONFIG_DEVICE_INFO_HEADER) + sizeof(std::uint32_t))
        {
            const auto *value = reinterpret_cast<const std::uint32_t *>(
                reinterpret_cast<const std::uint8_t *>(request) + sizeof(DISPLAYCONFIG_DEVICE_INFO_HEADER));
            requested_enabled = *value & 1u;
        }
        LOG_INFO(blog::cat::hdr, "hdr_output_desc_spoof blocked_system_hdr_change query=" +
            std::to_string(request_type) + " enabled=" + std::to_string(requested_enabled));
        return ERROR_SUCCESS;
    }

    return g_original_display_config_set_device_info != nullptr
        ? g_original_display_config_set_device_info(request)
        : ERROR_PROC_NOT_FOUND;
}
#else
// 发布构建：HDR 环境探针 + HDR 输出描述伪装整块不参与编译 ⇒ 两个 user32 钩子纯透传
// （`GetProcAddress` 拦截点仍在，但两个配置开关恒为假 ⇒ 永远不会返回这两个钩子）。
LONG WINAPI hooked_display_config_get_device_info(DISPLAYCONFIG_DEVICE_INFO_HEADER *request)
{
    return g_original_display_config_get_device_info != nullptr
        ? g_original_display_config_get_device_info(request)
        : ERROR_PROC_NOT_FOUND;
}

LONG WINAPI hooked_display_config_set_device_info(DISPLAYCONFIG_DEVICE_INFO_HEADER *request)
{
    return g_original_display_config_set_device_info != nullptr
        ? g_original_display_config_set_device_info(request)
        : ERROR_PROC_NOT_FOUND;
}
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS（HDR 环境探针 / 输出描述伪装）

FARPROC WINAPI hooked_get_proc_address(HMODULE module, LPCSTR proc_name)
{
    FARPROC address = g_original_get_proc_address(module, proc_name);
    if (address == nullptr || reinterpret_cast<std::uintptr_t>(proc_name) <= 0xFFFFu)
        return address;
    // 2026-12-20：本钩子只拦截 4 个以 'D' 开头的导出名，其余绝大多数查询单个字符快拒，
    // 避免每次 GetProcAddress 都调 is_d3d11_module()/is_user32_module()。
    if (proc_name[0] != 'D')
        return address;

    if (is_d3d11_module(module))
    {
        if (std::strcmp(proc_name, "D3D11CreateDeviceAndSwapChain") == 0)
        {
            if (g_original_create_device_and_swapchain == nullptr)
                g_original_create_device_and_swapchain = reinterpret_cast<create_device_and_swapchain_fn>(address);
            LOG_DEBUG(blog::cat::hook, "GetProcAddress intercepted D3D11CreateDeviceAndSwapChain");
            return reinterpret_cast<FARPROC>(&hooked_create_device_and_swapchain);
        }

        if (std::strcmp(proc_name, "D3D11CreateDevice") == 0)
        {
            if (g_original_create_device == nullptr)
                g_original_create_device = reinterpret_cast<create_device_fn>(address);
            LOG_DEBUG(blog::cat::hook, "GetProcAddress intercepted D3D11CreateDevice");
            return reinterpret_cast<FARPROC>(&hooked_create_device);
        }
    }

    if ((g_config.hdr_environment_probe || g_config.hdr_output_desc_spoof) && is_user32_module(module) &&
        std::strcmp(proc_name, "DisplayConfigGetDeviceInfo") == 0)
    {
        if (g_original_display_config_get_device_info == nullptr)
            g_original_display_config_get_device_info = reinterpret_cast<display_config_get_device_info_fn>(address);
        LOG_DEBUG(blog::cat::hook, "GetProcAddress intercepted DisplayConfigGetDeviceInfo");
        return reinterpret_cast<FARPROC>(&hooked_display_config_get_device_info);
    }

    if (g_config.hdr_output_desc_spoof && is_user32_module(module) &&
        std::strcmp(proc_name, "DisplayConfigSetDeviceInfo") == 0)
    {
        if (g_original_display_config_set_device_info == nullptr)
            g_original_display_config_set_device_info = reinterpret_cast<display_config_set_device_info_fn>(address);
        LOG_DEBUG(blog::cat::hook, "GetProcAddress intercepted DisplayConfigSetDeviceInfo");
        return reinterpret_cast<FARPROC>(&hooked_display_config_set_device_info);
    }

    return address;
}

// 显卡路由统一应用点（DllMain attach 早期 + D3D11 设备创建后补检）。
// 早期 CreateDXGIFactory1/EnumAdapters1 在 loader lock 内可能失败（vendor=0），此时不标记
// applied，留给设备创建 hook 用 IDXGIDevice::GetAdapter 补检——保证 RDNA2 4.0.2c 路由可靠生效。
// passthrough 机制已整体移除（实测让 OptiScaler 丢失 FFX 输入识别）——
// 不再做 GPU 架构分类与 402c 双路径——所有显卡统一默认 provider
// （Ffx12DllPath，payload\AMD\amd_fidelityfx_upscaler_dx12.dll），provider 的
// ffxQueryDescGetVersions 按 GPU 能力返回最高支持版本，降级链 4→3→2 兜底；
// RDNA2 等需要 4.0.2c 的用户自行替换 SDK 文件（见 ini 备注）。
static bool contains_ci(const std::wstring &hay, const wchar_t *needle)
{
    const std::size_t n = std::wcslen(needle);
    if (n == 0 || hay.size() < n)
        return false;
    for (std::size_t i = 0; i + n <= hay.size(); ++i)
    {
        bool match = true;
        for (std::size_t j = 0; j < n; ++j)
        {
            if (std::towlower(hay[i + j]) != std::towlower(needle[j]))
            {
                match = false;
                break;
            }
        }
        if (match)
            return true;
    }
    return false;
}

// 记录显卡信息供焦点框显示。**名字曾经是 apply_adapter_route，但它已不做任何路由**：
// 显卡型号识别与 402c 双路径已移除，所有显卡统一走默认 provider
// （Ffx12DllPath，默认 payload\AMD\amd_fidelityfx_upscaler_dx12.dll）。
// provider 的 ffxQueryDescGetVersions 按 GPU 能力返回最高支持版本，降级链 4→3→2 兜底；
// RDNA2 等需要 4.0.2c 的用户自行替换 SDK 文件（见 ini 备注）。
// 旧签名还带 device/source 两个参数，函数体里直接 (void) 丢弃——调用方以为在传路由依据。
static void record_adapter_info(std::uint32_t vendor, std::uint32_t device_id, const std::wstring &desc)
{
    if (g_route_applied.load(std::memory_order_acquire))
        return;
    if (vendor == 0)
        return; // 检测失败：留给后续补检（设备创建后）
    char vendor_hex[16] {};
    std::snprintf(vendor_hex, sizeof(vendor_hex), "0x%04X", vendor);
    const std::string vendor_label = vendor_hex;
    const std::string gpu_name = narrow(desc.c_str());
    const std::string sdk_path = narrow(g_config.ffx12_dll_path.c_str());
    // Ffx12Backend=auto 的落位点：这里刚拿到 vendor / device id / 描述，且本函数由
    // route_from_d3d11_device 在**设备创建 hook 内**调用，早于同一 hook 里
    // swapchain_hook_needed() 的求值（Dx11FsrBridge.cpp:14931 早于 :14937）——
    // 因此落位结果能被交换链钩子的谓词立刻看到。
    //
    // 2026-11-14（快照发布顺序）：先落位后端拿到 note，**再**一次性构造完整快照。
    //   旧顺序是"先写 g_route_* 再让 resolve_backend_auto 补写 note"，那样 note 永远
    //   赶不上快照发布（发布时 note 还没算出来）。故本函数现在的顺序是：
    //     ① 抢发布权（g_route_applied 的 exchange **返回 false** 者才继续；返回 true 说明别人先到）
    //     ② 锁外做全部重活：narrow / snprintf / resolve_backend_auto（内含
    //        ffx12::set_backend() 与日志）—— 都不持锁
    //     ③ 锁内只做「判重 + 构造 + 发布」三件事
    //   g_route_applied 必须先于发布置位：否则两个线程会各自判重失败、各发布一份。
    //   抢输的线程直接返回（旧行为：第二个适配器不改后端、不覆盖摘要）。
    if (g_route_applied.exchange(true, std::memory_order_acq_rel))
        return;
    // 零拷贝厂商门禁的取值点（2026-11-28）：只有**赢得**这次单次路由的 device 才允许写 vendor
    // （抢输者上面已 return）。必须写在 exchange 之后 —— 并发创建两个适配器的 device 时，后到者
    // 若也写会覆盖先到者的 vendor；若后到者恰好是 0x10DE 而真正参与路由的是非 NVIDIA，门禁
    // 就会 fail-OPEN（在非 NVIDIA 上注入）。
    // 位置：vendor==0 已早退、发布权已抢到、且早于下面的快照发布 ⇒ 摘要里的 vendor 标签与
    // 门禁读到的 vendor 出自同一次路由的同一个参数。
    g_adapter_vendor.store(vendor, std::memory_order_relaxed);
    bool auto_want_ngx = false;
    bool auto_resolved = false;
    const std::string backend_auto_note =
        resolve_backend_auto(vendor, device_id, desc, vendor_label, auto_want_ngx, auto_resolved);
    bool published = false;
    {
        // 锁内只做「判重 + 构造 + 发布」三件事：不含日志、不含 ffx12::set_backend()
        // （§二.4：不在持锁期间做 I/O）。
        // ⚠️ 2026-11-14（专项审查：早退绕过副作用）：**本块内不得 return**。
        //   原实现在判重命中与分配失败两处直接 return，而副作用（set_backend + 日志）在锁外
        //   之后才执行 ⇒ 这两条路径会跳过副作用。而 resolve_backend_auto 已经把
        //   g_backend_auto_resolved 永久置 true 并算出了 want_ngx ⇒ 落位动作再也补不回来，
        //   后果与刚修的那次回归同型（auto 配置下后端停在 native、DLSS 全程不启用）。
        //   ⇒ 一律用 published 标志代替 return，把控制流交回给下方统一的副作用出口。
        std::lock_guard<std::mutex> guard(g_route_publish_mutex);
        // 判重留在锁内，让"只发布一次"由结构保证：即便将来有人在 g_route_applied 之外
        // 再开一条发布路径，这里也不会覆盖已发布的快照（覆盖即泄漏，见 RouteSnapshot 注释）。
        if (g_route_snapshot.load(std::memory_order_relaxed) == nullptr)
        {
            RouteSnapshot *const snapshot =
                new (std::nothrow) RouteSnapshot {gpu_name, vendor_label, sdk_path, backend_auto_note};
            if (snapshot != nullptr)
            {
                g_route_snapshot.store(snapshot, std::memory_order_release);
                published = true;
            }
        }
        // 分配失败 / 判重命中的降级说明（两条路径的后果都是「摘要缺失」，但**不影响落位**）：
        //   ① nothrow 分配失败 ⇒ 摘要保持未发布（焦点块打 unknown），超分主链不受影响；
        //   ② 结构体内 4 个 std::string 的**拷贝构造**仍可能抛 bad_alloc（nothrow 只管分配，
        //      不管构造）⇒ 异常穿出本函数。分配块本身由运行时代码释放，**不泄漏**，
        //      但 g_route_applied / g_backend_auto_resolved 已置位 ⇒ 快照永远补不回来。
        //   两者的暴露面与重构前「给全局 std::string 赋值」完全相同（未加重、也未消除）。
        //   此处不额外加 try/catch：那属独立健壮性改动，混进本次会让失败无法归因（§一.3）。
    }
    // ★ 2026-11-14（审查：发布窗口）：副作用放在**发布之后**且**锁外**。
    //   顺序不可颠倒：先发布 ⇒ 读者要么看到完整的旧快照、要么看到完整的新快照，
    //   不会出现「后端已换但摘要还是 nullptr」。锁外 ⇒ 不在持锁期间做 I/O（§二.4）。
    (void)published;
    // ★ 2026-11-14（回归修复）：**只有真的落位了才执行副作用**。
    //   resolve_backend_auto 在「未写 auto」「vendor==0」「别人已落位」三种情况下直接返回，
    //   此时 auto_want_ngx 是初始的 false —— 无条件 set_backend(false) 会把 ini 里显式写的
    //   Ffx12Backend=ngx 覆盖成 native（实测：日志里 2 秒内 ngx → native，DLSS 全程未启用）。
    //   注意：只要 auto_resolved 为真就必须执行，**与 published 无关** —— 落位与摘要发布是
    //   两件事，摘要缺失（分配失败）不该连带丢掉落位。
    if (auto_resolved)
        apply_backend_auto_result(auto_want_ngx, backend_auto_note);
}

// Ffx12Backend=auto：按显卡型号落位后端（用户口径：RTX -> ngx，非 RTX -> native）。
//
// 为什么判据只看型号、不看 NGX 运行时是否就绪：
//   · 判据的唯一来源是适配器（这里），而 NGX 可用性要等设备创建后才能问（ensure_init）；
//   · 预判为 ngx 但 NGX 初始化失败时，dispatch 逐帧 fail-open 交回游戏原生路径
//     （Ffx12Backend.cpp:2956 -> Dx11FsrBridge.cpp:13254），最坏只是没超分，不会崩、不会黑屏；
//   · 反过来（预判 native 但机器其实能跑 NGX）只会少一条画质更好的路径，也一样安全。
//   ⇒ 判错的两个方向都可恢复，故不在配置期引入"探测 NGX 运行时"的重复逻辑
//     （那会与 ngx::ensure_init 形成两套口径，见 AGENTS.md §五.1 判据单一来源）。
// 返回 note（空串 = 本次未落位，或没写 auto）。**不写任何全局**：note 由调用方放进
// RouteSnapshot 一起发布；vendor_label 由参数传入，本函数内部不读路由全局。
static std::string resolve_backend_auto(std::uint32_t vendor, std::uint32_t device_id,
                                        const std::wstring &desc, const std::string &vendor_label,
                                        bool &want_ngx_out, bool &resolved_out)
{
    // 2026-11-14（回归：DLSS 全程未启用）：本函数有两条**提前返回**路径，而调用方会无条件
    //   执行副作用（set_backend + 日志）。Ffx12Backend 显式写 ngx 时 g_backend_auto_requested
    //   为 false ⇒ 这里立即返回、want_ngx_out 保持 false ⇒ 调用方把 ngx 覆盖成 native。
    //   ⇒ 增加 resolved_out 明确告诉调用方「本次是否真的落位了」，未落位就不得执行副作用。
    want_ngx_out = false;
    resolved_out = false;
    if (!g_backend_auto_requested || vendor == 0)
        return {};
    // exchange 而不是"先 load 再 store"：并发下两次调用都可能通过上面的判断，
    // 只有 exchange 返回 false 的那个才允许落位（后端是进程级单值，只能判一次）。
    if (g_backend_auto_resolved.exchange(true, std::memory_order_acq_rel))
        return {};
    resolved_out = true;
    const bool want_ngx = gpu_pick::supports_dlss(vendor, device_id, desc);
    // 厂商文字由调用方传入（就是即将写进同一份快照的那一份），不再自己 snprintf + narrow
    // 一遍：同一事实两套口径迟早会漂（AGENTS.md §五.2）。
    // 摘要里也不再重复打印 GPU 型号 —— 焦点框的 "  GPU : <型号> (vendor=0x…)" 已经打过。
    const std::string note = std::string("auto=") + (want_ngx ? "ngx" : "native") +
        " vendor=" + vendor_label;
    // ★ 2026-11-14（审查：发布窗口）：本函数原先在这里就做 set_backend 与打日志，
    //   而调用方要等它返回后才发布快照 ⇒ 中间夹着一次文件 I/O（日志落盘），窗口可达毫秒级。
    //   并发 draw 线程若恰在此刻首次进入 log_focus_block，会读到 nullptr 打出
    //   "GPU : unknown"，而焦点块是一次性闸门 ⇒ 该进程的摘要永远补不回来。
    //   ⇒ 改为「纯计算」：这里只返回 note 与 want_ngx，**不做任何副作用**；
    //     set_backend 与日志由调用方在**发布快照之后**执行（见 record_adapter_info）。
    //   这样「快照可见」严格先于「后端已切换」，窗口内读者拿到的是旧后端 + 旧摘要，
    //   两者同源，不会出现"后端已换但摘要还是空的"。
    want_ngx_out = want_ngx;
    return note;
}

// resolve_backend_auto 的副作用半段：落位后端 + 打日志。
//
// 2026-11-14（审查：发布窗口）：这两个动作原先是 resolve_backend_auto 的一部分，
//   而调用方要等它返回才发布快照 ⇒ 「后端已切换」早于「摘要可见」，中间隔着一次日志
//   文件 I/O。并发 draw 线程若在此窗口首次进入焦点块，会读到 nullptr 打 "GPU : unknown"，
//   而焦点块是一次性闸门 ⇒ 该进程的摘要永远补不回来（改动前同样窗口下至少型号是对的）。
//   ⇒ 拆成两段：先构造并发布快照，**再**调本函数。这样窗口内读者看到的是旧后端 + 旧摘要，
//     两者同源；不会出现「后端已换、摘要还是空」。
static void apply_backend_auto_result(bool want_ngx, const std::string &note)
{
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    ffx12::set_backend(want_ngx ? ffx12::BackendKind::Ngx : ffx12::BackendKind::Native);
    LOG_INFO(blog::cat::config, std::string(ffx12::backend() == ffx12::BackendKind::Ngx
                                               ? "ngx_core backend=ngx "
                                               : "ngx_core backend=native ") +
        note + single_instance_log_suffix());
#else
    // NGX 未编译进本产物：只有"型号判为 RTX"才值得告警（用户写了 auto，本意是让 RTX 走 ngx）。
    if (want_ngx)
        LOG_WARN(blog::cat::config,
            "ngx_core backend=native config_warn bits=ngx_not_compiled " + note);
    else
        LOG_INFO(blog::cat::config, "ngx_core backend=native " + note);
#endif
}

// D3D11 设备就绪后的可靠补检（IDXGIDevice::GetAdapter 不受 loader lock 影响）
static void route_from_d3d11_device(ID3D11Device *d3d11_device)
{
    if (g_route_applied.load(std::memory_order_acquire) || d3d11_device == nullptr)
        return;
    IDXGIDevice *dxgi_device = nullptr;
    if (FAILED(d3d11_device->QueryInterface(__uuidof(IDXGIDevice),
                                            reinterpret_cast<void **>(&dxgi_device))) ||
        dxgi_device == nullptr)
        return;
    IDXGIAdapter *adapter = nullptr;
    std::uint32_t vendor = 0;
    std::uint32_t device_id = 0;
    std::wstring desc_text;
    if (SUCCEEDED(dxgi_device->GetAdapter(&adapter)) && adapter != nullptr)
    {
        DXGI_ADAPTER_DESC desc {};
        if (SUCCEEDED(adapter->GetDesc(&desc)))
        {
            vendor = desc.VendorId;
            device_id = desc.DeviceId;
            desc_text = desc.Description;
        }
        adapter->Release();
    }
    dxgi_device->Release();
    if (vendor != 0)
        record_adapter_info(vendor, device_id, desc_text);
}

// ---------------------------------------------------------------------------
// il2cpp 特征识别结果缓存（每个进程只算一次）
//
// 为什么需要缓存：`detect_ffx12_method_rvas()` 要遍历 .rdata/.data（本机实测约 62 MB
// → 约 780 万个 u64）后再排序去重，一次性开销不可忽略；而现在有**两个**功能需要
// 同一个相机锚点（il2cpp 调用点钩子、TransparentJitter 修复），各算一次等于把启动
// 开销翻倍。
//
// 为什么两个功能**互不依赖**：只开 `TransparentJitter` 时也必须能工作 ——
// 若把它塞进 `if (g_config.fsr2_il2cpp_hook)` 里，就会出现"ini 里设了没用"的
// 静默失效。
// ---------------------------------------------------------------------------
struct Il2CppRvaCache
{
    bool detected = false;
    il2cpp_callsite::SemanticCallsite callsite {};
};

// 2026-12-16（跨版本语义适配）：互斥保护的可重试缓存。
// 若初始化早期代码页尚未提交导致扫描失败，后续 RenderScaleMenu 重试时可再次触发扫描；
// 一旦成功即永久缓存。
Il2CppRvaCache il2cpp_rva_cache()
{
    static std::mutex s_cache_mutex;
    static Il2CppRvaCache s_cache {};
    std::lock_guard lock(s_cache_mutex);
    if (s_cache.detected)
        return s_cache;
    const std::uint64_t base = reinterpret_cast<std::uint64_t>(GetModuleHandleW(nullptr));
    il2cpp_callsite::SemanticCallsite detected {};
    if (il2cpp_callsite::detect_ffx12_callsite(base, detected))
    {
        s_cache.detected = true;
        s_cache.callsite = detected;
    }
    return s_cache;
}

std::uint32_t provide_fsr2_render_rva()
{
    const Il2CppRvaCache cache = il2cpp_rva_cache();
    if (cache.detected && cache.callsite.render_rva != 0)
        return cache.callsite.render_rva;
    return g_config.fsr2_il2cpp_render_rva;
}

// 主模块的 SizeOfImage（候选目标越界检查用）。失败返回 0（调用方据此拒绝安装）。
std::uint64_t main_module_image_size()
{
    const auto *base = reinterpret_cast<const std::uint8_t *>(GetModuleHandleW(nullptr));
    if (base == nullptr)
        return 0;
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return 0;
    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        return 0;
    return nt->OptionalHeader.SizeOfImage;
}

// 【正式功能】TransparentJitter 修复的日志出口与帧号来源。
// 该模块刻意不依赖 BridgeLogger ⇒ 这里注入；关闭修复时**不注册**（零开销）。
void transparent_jitter_log(const char *line)
{
    if (line == nullptr)
        return;
    // 2026-11-23（诊断探针）：拆 "sink 有没有被调用" 与 "日志闸门有没有放行"。
    // 必须先于 LOG_INFO 写 —— LOG_INFO 之后写就只能观测到"它执行过了"，观测不到"它被吞了"。
    //
    // 2026-11-23（DETACH 红线修正）：这里**刻意不调** blog::enabled()。
    //   它在 `bool enabled(Level, std::string_view)` 里、`g_has_cat_overrides` 为真的分支中
    //   取 `std::lock_guard<std::mutex> lock(g_cat_mutex)`（**阻塞式**）。
    //   ⚠️ 口径（2026-11-23 三次更正：`$logSection` 里**有**分类覆盖，但脚本从不把它写进去）：
    //   · **发布包**：Dx11FsrBridge.package.ini 的 [Log.Categories] 是**空段**（该段标题即
    //     文件末行）；
    //   · **部署脚本**：`$logSection` 模板里确有 `[Log.Categories]` / `probe=debug` /
    //     `upscale=debug`，**但** `Add-LogSection` 开头有守卫
    //     （`if ($text -match '(?m)^\s*\[Log\]\s*$') { return $false }`）
    //     —— 目标 ini 已有 `[Log]` 就什么都不插；而部署流程是**先** `Set-IniValue` 填 `[Log]` 键
    //     （段缺失时它自己会建出 `[Log]`），**再** `Add-LogSection` ⇒ **正常 ini 上**轮到它时
    //     `[Log]` 已存在 ⇒ **脚本实际不会写入这些分类覆盖**。
    //   （唯一例外：ini 已含 `queue_capacity` / `flush_interval_ms` 却**缺 `[Log]` 段头**
    //     ⇒ `Set-IniValue` 不建段，`Add-LogSection` 会真的插入整段（含分类覆盖）—— 畸形 ini；
    //     结论不变。）
    //   ⇒ **两条默认路径都不写**分类覆盖；它只可能来自**手写或旧版遗留**的 ini。
    //   但只要它存在，`g_has_cat_overrides` 即为真，`enabled()` 在 DETACH 期**就会取**
    //   `g_cat_mutex`（阻塞式）。
    //   **结论不变且更强**：不能依赖"默认是空的"去调用 `blog::enabled()`，必须假定它可能取锁。
    //   （不写行号：行号会随文件漂移，符号锚点才是可复现的检索依据。）
    //   本行的调用链在 DETACH 期（DllMain(DETACH) → transparent_jitter::shutdown → sink），
    //   与 Dx11FsrBridge.cpp DETACH 分支开头的红线（"不得阻塞式取锁"，否则进程退不掉）直接冲突。
    //   ⇒ 只记两个**无锁可读**的量：blog::active() 与 blog::level()，它们正是 enabled() 的
    //     前两个判据。分类覆盖层本行**不测**，故字段写 enabled=unknown
    //     （如实标注，不要把它读成"未启用"）。
    //
    // ⚠️ 契约（改 BridgeLogger 的人必读）：本处依赖 `blog::active()` / `blog::level()`
    //    保持**无锁原子读**。若将来给它们加了锁（或加了任何分配/等待），本行必须同步改成
    //    侧车直读（或改在 ATTACH 期缓存），否则 DETACH 期会阻塞取锁 —— 正是本探针要防的
    //    "进程退不掉"形态。
    //   附（2026-11-23 / 审核 R3 更正）：G4「被日志等级闸门吞掉」只在**会话早期**被旁证排除
    //   —— 同局 [probe] 分类写出过 3 行，但那 3 行全在启动后 0.1 秒内（927 行里的第 6/8/9 行）。
    //   G4 的实质是"**退出时刻**分类闸门是否放行"，早期写出证明不了退出期 ⇒ **退出期未证**。
    //   这正是 AGENTS.md §三 #21「把旁证当结论」的形态，故不能写成"已排除"。
    //   本行只能给 blog_active：分类覆盖层 g_cat_levels 只能锁内读，DETACH 期取锁会踩穿红线。
    tjtrace::write("tj_sink_called", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    const int probe_blog_active = blog::active() ? 1 : 0;
    const int probe_blog_level = static_cast<int>(blog::level());
    // 2026-11-23（诊断探针 / 审核 R8）：不再把整段日志正文塞进 line=。
    // 本行以空格分界，而日志正文里全是空格 ⇒ 后面的字段会被读成顶层字段。
    // 改成只记**短标签**：行首是 transparent_jitter_installed / _stats 之一（这是唯二来源）。
    // 仍然不建 std::string、不取堆锁：前缀逐字节比较即可。
    // 长度一律用 sizeof(...) - 1 这个**编译期常量**（2026-11-23 / 审核 R5 顺带项）：
    // 原先写死 28 / 24，将来谁把字面量改短而忘了改数字，strncmp 就会越过字面量的结尾读到
    // 相邻内存 —— 那种错误编译器不会报，只会表现为"标签偶尔判错"。
    constexpr std::size_t k_installed_prefix = sizeof("transparent_jitter_installed") - 1;
    constexpr std::size_t k_stats_prefix = sizeof("transparent_jitter_stats") - 1;
    const char *line_tag = "other";
    if (std::strncmp(line, "transparent_jitter_installed", k_installed_prefix) == 0)
        line_tag = "installed";
    else if (std::strncmp(line, "transparent_jitter_stats", k_stats_prefix) == 0)
        line_tag = "stats";
    tjtrace::write("tj_sink_gate", "enabled=unknown", nullptr, nullptr, nullptr, nullptr,
                   "blog_active=%d level=%d line_tag=%s", probe_blog_active, probe_blog_level, line_tag);
    LOG_INFO(blog::cat::probe, std::string(line));
}

// 2026-11-23（诊断探针）：TransparentJitterHook 的 ProbeSink 实现 —— 把
// (stage, a, b, c, d) 转成一行具名字段写进侧车。**字段名由这里的 switch 决定**，
// 因为钩子 TU 拿不到侧车接口（也不该依赖它）；各 stage 的槽位含义见
// TransparentJitterHook.cpp 的调用点，两处必须同步改（写在注释里提醒）。
//
// 为什么逐 stage 映射而不是统一打 a=/b=/c=/d=：判读表要能一眼看出"哪个判据为真"，
// 而 a=/b= 这种字段名在判断时还得回头查调用点，等于把二义性搬到了判读环节。
// 2026-11-23（诊断探针 / 审核 MINOR-3）：本函数体整段被宏门控。
// 为什么：未门控时 OFF 构建里仍会留下本文件的 3 个 stage 字面量（tj_shutdown_enter /
// _early2 / _pre_sink）与一串 strcmp，虽不违反发布红线（无 I/O、无锁、无分配），
// 但会让"调用点全部是内联空实现 ⇒ 零残留"这句话读起来像假的。门控后本文件的字面量
// 全部消失；TransparentJitterHook.cpp 里那批 if (auto p = g_probe_sink.load()) 的实参
// 仍会保留 —— 如实记在 CMakeLists 的注释里，不再声称"一行不留"。
#if defined(DX11FSRBRIDGE_TJ_TRACE_PROBE)
void tj_probe_sink(const char *stage, int a, int b, unsigned long long c, unsigned long long d)
{
    if (stage == nullptr)
        return;
    if (std::strcmp(stage, "tj_shutdown_enter") == 0)
        tjtrace::write(stage, nullptr, nullptr, nullptr, nullptr, nullptr, "active=%d sink=%d", a, b);
    else if (std::strcmp(stage, "tj_shutdown_early2") == 0)
        tjtrace::write(stage, nullptr, nullptr, nullptr, nullptr, nullptr, "target=%d stub=%d", a, b);
    else if (std::strcmp(stage, "tj_shutdown_pre_sink") == 0)
        tjtrace::write(stage, nullptr, nullptr, nullptr, nullptr, nullptr,
                       "sink=%d calls=%llu overridden=%llu", a, c, d);
    else
        // 其余 stage 本就是"纯时间戳"（含义全在 stage 名里）：tj_shutdown_early1 /
        // tj_sink_return / tj_restore_begin / tj_restore_done / tj_shutdown_post_sink /
        // tj_sink_from_install / tj_sink_from_shutdown。
        // 不给它们硬塞 a=/b= —— 两个恒为 0 的字段只会让人以为那里有数据。
        tjtrace::write(stage, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
}
#endif // DX11FSRBRIDGE_TJ_TRACE_PROBE

std::uint64_t transparent_jitter_frame()
{
    // 全局 Present 帧计数（Present 钩子里自增）。修复模块只在 shutdown 的汇总行里
    // 把它当诊断数字用，逐帧不输出。
    return g_state.frame_index;
}

// 【诊断】PerfProbe 的日志出口。与 TransparentJitter 同一纪律：探针模块不依赖
// BridgeLogger，出口由这里注入；**关闭时不注册**（零开销）。
void perf_probe_log(const char *line)
{
    if (line == nullptr)
        return;
    LOG_INFO(blog::cat::probe, std::string(line));
}

// 2026-12-19（1.0/超采样最小验证）：仅在 FFX_FSR2::Render 的尺寸四元组变化时记录一行，
// 用于确认原生 1.0 与 1.1–1.5 下游戏是否仍调用 FFX_FSR2::Render 及传入的 render/display 尺寸。
void on_il2cpp_fsr2_size_change(std::uint64_t instance,
                                std::uint32_t render_w, std::uint32_t render_h,
                                std::uint32_t display_w, std::uint32_t display_h,
                                std::uint64_t render_calls)
{
    LOG_INFO(blog::cat::upscale, "fsr2_il2cpp_size inst=" + hex64(instance) +
        " render=" + std::to_string(render_w) + "x" + std::to_string(render_h) +
        " display=" + std::to_string(display_w) + "x" + std::to_string(display_h) +
        " calls=" + std::to_string(render_calls));
}

// 2026-12-19（4K 1.0 上限解锁）：游戏 ApplyRenderScale（7.3.0 RVA 0xEC54130）调用
// Screen::get_currentResolution（显示器桌面分辨率而非窗口分辨率），当显示器像素数
// >= 0x00384001（2560*1440+1）时 cmp r32, 0x00384001 后 jge 跳去 Mathf.Min(scale, 1.0f)，
// 把 2K 窗口和 4K 窗口下的 1.1/1.2/1.5 全部钳回 1.0。全 il2cpp 段（240 MB）仅命中 1 处。
// 修复：把该 jge 以 NOP 覆盖，并在扫描时用唯一命中 + 语义二次校验（正常路径清 +0x94，
// 钳制分支含 F3 0F 10 加载 1.0f、E8 调 Mathf.Min、E9 跳回写 renderScale）做 fail-closed。
namespace
{
struct RenderScaleCapMatch
{
    std::uint32_t jge_rva = 0;
    std::uint32_t jge_len = 0;
    std::uint32_t hits = 0;
};

std::atomic_bool g_render_scale_cap_patched { false };
std::uint8_t *g_render_scale_cap_addr = nullptr;
std::uint32_t g_render_scale_cap_len = 0;
std::uint8_t g_render_scale_cap_saved[6] {};

// SEH 函数内不得出现任何带析构的 C++ 对象（MSVC C2712），故只使用 POD 局部量。
RenderScaleCapMatch safe_scan_render_scale_cap(const std::uint8_t *base,
                                                std::uint32_t il2_rva,
                                                std::uint32_t il2_size)
{
    RenderScaleCapMatch match {};
    if (base == nullptr || il2_size < 12)
        return match;
    __try
    {
        const std::uint8_t *p = base + il2_rva;
        const std::size_t limit = (std::min)(static_cast<std::size_t>(il2_size), static_cast<std::size_t>(0x7FFFFFFFu));
        for (std::size_t i = 0; i + 12 <= limit; ++i)
        {
            // cmp r/m32, 0x00384001（81 /7 imm32：ModRM >= 0xF8 且 reg=7；或 3D imm32 无 ModRM）
            bool cmp_match = false;
            if (p[i] == 0x81 && p[i + 1] >= 0xF8)
                cmp_match = true;
            else if (p[i] == 0x3D)
                cmp_match = true;
            if (!cmp_match || p[i + (p[i] == 0x3D ? 1 : 2)] != 0x01 ||
                p[i + (p[i] == 0x3D ? 2 : 3)] != 0x40 ||
                p[i + (p[i] == 0x3D ? 3 : 4)] != 0x38 ||
                p[i + (p[i] == 0x3D ? 4 : 5)] != 0x00)
            {
                continue;
            }
            const std::size_t cmp_len = (p[i] == 0x3D) ? 5u : 6u;
            const std::size_t jge_off = i + cmp_len;
            if (jge_off + 2 > limit)
                continue;
            std::uint32_t jge_len = 0;
            std::int64_t target_off = -1;
            if (p[jge_off] == 0x0F && p[jge_off + 1] == 0x8D)
            {
                if (jge_off + 6 > limit)
                    continue;
                std::int32_t rel = 0;
                std::memcpy(&rel, p + jge_off + 2, 4);
                jge_len = 6;
                target_off = static_cast<std::int64_t>(jge_off) + 6 + rel;
            }
            else if (p[jge_off] == 0x7D)
            {
                const std::int8_t rel = static_cast<std::int8_t>(p[jge_off + 1]);
                jge_len = 2;
                target_off = static_cast<std::int64_t>(jge_off) + 2 + rel;
            }
            else
            {
                continue;
            }
            if (target_off < 0 || static_cast<std::uint64_t>(target_off) + 32 > limit)
                continue;
            const std::size_t jge_end = jge_off + jge_len;
            // 正常路径：xorps xmm0,xmm0; movups [reg+disp], xmm0（清空 +0x94..+0xA3）
            bool has_clear = false;
            if (jge_end + 4 <= limit)
            {
                for (std::size_t k = jge_end; k + 4 <= (std::min)(limit, jge_end + 48u); ++k)
                {
                    if (p[k] == 0x0F && p[k + 1] == 0x57 && p[k + 2] == 0xC0 &&
                        p[k + 3] == 0x0F && k + 4 < limit && p[k + 4] == 0x11)
                    {
                        has_clear = true;
                        break;
                    }
                }
            }
            if (!has_clear)
                continue;
            // 钳制分支：依次见 F3 0F 10（加载 1.0f）→ E8（调用 Mathf.Min）→ E9（跳回写 renderScale）
            bool has_min = false;
            bool has_call = false;
            bool has_tail = false;
            const std::size_t t0 = static_cast<std::size_t>(target_off);
            for (std::size_t k = t0; k + 3 <= t0 + 32 && k + 3 <= limit; ++k)
            {
                if (!has_min && p[k] == 0xF3 && p[k + 1] == 0x0F && p[k + 2] == 0x10)
                    has_min = true;
                else if (has_min && !has_call && p[k] == 0xE8)
                    has_call = true;
                else if (has_call && !has_tail && p[k] == 0xE9)
                    has_tail = true;
            }
            if (!(has_min && has_call && has_tail))
                continue;
            ++match.hits;
            if (match.hits == 1)
            {
                match.jge_rva = il2_rva + static_cast<std::uint32_t>(jge_off);
                match.jge_len = jge_len;
            }
            else
            {
                // 重复命中 ⇒ 无法唯一确认，fail-closed 归零。
                match.jge_rva = 0;
                match.jge_len = 0;
            }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        match.jge_rva = 0;
        match.jge_len = 0;
        match.hits = 0;
    }
    return match;
}

bool safe_write_executable_bytes(std::uint8_t *dst, const std::uint8_t *src, std::size_t len)
{
    if (dst == nullptr || src == nullptr || len == 0)
        return false;
    DWORD old_protect = 0;
    if (!VirtualProtect(dst, len, PAGE_EXECUTE_READWRITE, &old_protect))
        return false;
    bool ok = false;
    __try
    {
        std::memcpy(dst, src, len);
        ok = true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        ok = false;
    }
    DWORD ignored = 0;
    VirtualProtect(dst, len, old_protect, &ignored);
    if (ok)
        FlushInstructionCache(GetCurrentProcess(), dst, len);
    return ok;
}

// 纯 POD 辅助：SEH 与 C++ 对象展开不得共处同一函数（MSVC C2712），
// 所以把带 __try 的指针/内存操作单独抽出来，调用方不持有 __try。
bool safe_find_il2cpp_section(const std::uint8_t *base, std::uint32_t &out_rva, std::uint32_t &out_size)
{
    out_rva = 0;
    out_size = 0;
    if (base == nullptr)
        return false;
    bool ok = false;
    __try
    {
        const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
        if (dos->e_magic == IMAGE_DOS_SIGNATURE)
        {
            const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
            if (nt->Signature == IMAGE_NT_SIGNATURE &&
                nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC &&
                nt->FileHeader.NumberOfSections != 0 && nt->FileHeader.NumberOfSections <= 96)
            {
                const auto *sec = reinterpret_cast<const IMAGE_SECTION_HEADER *>(
                    base + dos->e_lfanew + FIELD_OFFSET(IMAGE_NT_HEADERS64, OptionalHeader) +
                    nt->FileHeader.SizeOfOptionalHeader);
                for (std::uint16_t s = 0; s < nt->FileHeader.NumberOfSections; ++s)
                {
                    if (std::memcmp(sec[s].Name, "il2cpp", 6) == 0 &&
                        (sec[s].Name[6] == 0 || sec[s].Name[6] == '\0'))
                    {
                        out_rva = sec[s].VirtualAddress;
                        out_size = (std::min)(sec[s].Misc.VirtualSize, sec[s].SizeOfRawData);
                        ok = true;
                        break;
                    }
                }
            }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        ok = false;
    }
    return ok;
}

bool safe_copy_bytes(const void *src, void *dst, std::size_t len)
{
    if (src == nullptr || dst == nullptr || len == 0)
        return false;
    bool ok = false;
    __try
    {
        std::memcpy(dst, src, len);
        ok = true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        ok = false;
    }
    return ok;
}

bool safe_is_all_nop(const std::uint8_t *addr, std::uint32_t len)
{
    if (addr == nullptr || len == 0)
        return false;
    bool ok = false;
    __try
    {
        ok = true;
        for (std::uint32_t i = 0; i < len; ++i)
        {
            if (addr[i] != 0x90)
            {
                ok = false;
                break;
            }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        ok = false;
    }
    return ok;
}

void install_render_scale_cap_unlock(std::uint64_t exe_base)
{
    if (exe_base == 0)
        return;
    const auto *base = reinterpret_cast<const std::uint8_t *>(exe_base);
    std::uint32_t il2_rva = 0;
    std::uint32_t il2_size = 0;
    if (!safe_find_il2cpp_section(base, il2_rva, il2_size) ||
        il2_rva == 0 || il2_size < 0x1000u)
    {
        LOG_INFO(blog::cat::hook, "render_scale_cap_unlock skipped reason=il2cpp_section");
        return;
    }
    const RenderScaleCapMatch match = safe_scan_render_scale_cap(base, il2_rva, il2_size);
    if (match.hits != 1 || match.jge_rva == 0 || (match.jge_len != 2 && match.jge_len != 6))
    {
        LOG_INFO(blog::cat::hook, "render_scale_cap_unlock skipped hits=" + std::to_string(match.hits));
        return;
    }
    std::uint8_t *addr = const_cast<std::uint8_t *>(base + match.jge_rva);
    std::uint8_t saved[6] {};
    if (!safe_copy_bytes(addr, saved, match.jge_len))
    {
        LOG_INFO(blog::cat::hook, "render_scale_cap_unlock skipped reason=read_failed");
        return;
    }
    std::uint8_t patch[6] {};
    for (std::uint32_t i = 0; i < match.jge_len; ++i)
        patch[i] = 0x90;
    if (!safe_write_executable_bytes(addr, patch, match.jge_len))
    {
        LOG_INFO(blog::cat::hook, "render_scale_cap_unlock skipped reason=patch_failed");
        return;
    }
    std::memcpy(g_render_scale_cap_saved, saved, sizeof(saved));
    g_render_scale_cap_addr = addr;
    g_render_scale_cap_len = match.jge_len;
    g_render_scale_cap_patched.store(true, std::memory_order_release);
    LOG_INFO(blog::cat::hook, "render_scale_cap_unlock installed rva=" + hex64(match.jge_rva) +
        " len=" + std::to_string(match.jge_len) + " hits=1");
}

void uninstall_render_scale_cap_unlock()
{
    if (!g_render_scale_cap_patched.exchange(false, std::memory_order_acq_rel))
        return;
    std::uint8_t *addr = g_render_scale_cap_addr;
    const std::uint32_t len = g_render_scale_cap_len;
    g_render_scale_cap_addr = nullptr;
    g_render_scale_cap_len = 0;
    if (addr == nullptr || len == 0 || len > sizeof(g_render_scale_cap_saved))
        return;
    if (!safe_is_all_nop(addr, len))
        return;
    std::uint8_t saved[6] {};
    std::memcpy(saved, g_render_scale_cap_saved, len);
    safe_write_executable_bytes(addr, saved, len);
}
} // namespace

void initialize()
{
    wchar_t module_path[MAX_PATH] {};
    DWORD length = GetModuleFileNameW(g_module, module_path, MAX_PATH);
    g_module_dir = std::filesystem::path(std::wstring(module_path, module_path + length)).parent_path();
    g_log_path = g_module_dir / L"Dx11FsrBridge.log";
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    g_frames_path = g_module_dir / L"Dx11FsrBridge.frames.jsonl";
    g_similarity_path = g_module_dir / L"Dx11FsrBridge.similarity.txt";
    g_ps_trace_path = g_module_dir / L"Dx11FsrBridge.ps_trace.jsonl";
#endif
    load_config();

    // 进程匹配确认必须在 preload 之前：不匹配宿主进程不应加载 provider DLL，
    // 也应避免在 DllMain attach 链内对无关进程产生副作用。
    if (!process_matches())
        return;

    // 进程驻留契约：命中目标进程后显式 pin 本模块，阻止外部 FreeLibrary 在没有
    // quiescence 保证的情况下解除映射，避免 IAT/vtable/RenderScaleMenu/stub 回调落入已卸载内存。
    {
        HMODULE pinned_self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&initialize), &pinned_self);
    }

    // 不再做显卡型号识别/402c 双路径——所有显卡统一 preload 默认 provider
    // （Ffx12DllPath，默认 payload\AMD\amd_fidelityfx_upscaler_dx12.dll），
    // provider 的 ffxQueryDescGetVersions 按 GPU 能力返回最高支持版本，降级链 4→3→2 兜底。
    // preload 保证进程内"标准名"模块唯一 = 实际使用的 provider → OptiScaler 的 FFX 输入
    // hook（LdrLoadDll 按名合并）拿到桥的模块 → 识别。
    // 本模块 attach 阶段 OptiScaler 尚未注入其 loader hook，此时 LoadLibrary 不被劫持。
    {
        ffx12::preload(g_config.ffx12_dll_path.c_str()); // 唯一标准名 = 默认 provider
    }

    // 日志器初始化（替代旧的 reset_log 直接截断文件）：由日志器统一管理
    // 多 sink / 等级+分类过滤 / 异步写盘 / 轮转。
    {
        blog::Config log_cfg;
        log_cfg.enabled = g_config.enable_logging;
        log_cfg.to_file = g_config.logging.to_file;
        log_cfg.to_debugger = g_config.logging.to_debugger;
        // ⚠️ 目录必须按**宽字符**传入：注入路径常含中文，窄串会被 ofstream 按系统
        // ACP（中文 Windows=936/GBK）解释 → 路径乱码 → 文件打不开且不报错。
        log_cfg.filename_w = L"Dx11FsrBridge.log";
        log_cfg.directory_w = g_module_dir.wstring();
        log_cfg.level = g_config.logging.level;
        log_cfg.truncate_on_start = g_config.logging.truncate_on_start;
        log_cfg.max_file_bytes =
            static_cast<std::uint64_t>(g_config.logging.max_file_kb) * 1024ull;
        log_cfg.rotate_keep = g_config.logging.rotate_keep;
        log_cfg.queue_capacity = g_config.logging.queue_capacity;
        log_cfg.flush_interval_ms = g_config.logging.flush_interval_ms;
        log_cfg.compat_prefix_categories = g_config.logging.compat_prefix_categories;
        blog::init(log_cfg);
        for (const auto &entry : g_config.logging.categories)
            blog::set_category_level(entry.first, entry.second);
        // 回放配置解析期的告警（那时日志器还没起来，直接 LOG_* 会被丢弃）。
        for (const std::string &warning : g_config.logging.pending_warnings)
            LOG_WARN(blog::cat::config, warning);
        g_config.logging.pending_warnings.clear();
        // 后端选择状态行（SDS §3.13.2 第 2 条）：在 logger 起来 + 告警回放之后，
        // 按已生效的 ffx12::backend() **恰输出一条**，两种模式都可取证。
        // 走 blog::cat::config 并在日志器初始化之后，故不依赖 NGX 编译开关或 ensure_init。
        // Ffx12Backend=auto 在这一行必然还是 pending（设备尚未创建 ⇒ 适配器信息未到），
        // 故追加 auto=pending；落位时 resolve_backend_auto() 会再打一条同格式行
        // （ngx_core backend=… auto=… vendor=… gpu="…"）——两条成对出现，可直接当验收判据。
        // 2026-11-14（见 RouteSnapshot 注释）：resolved 改原子后这里用 acquire 读，
        // 语义与旧裸 bool 一致 —— 设备还没创建时必然还是 pending。
        const std::string auto_suffix =
            (g_backend_auto_requested && !g_backend_auto_resolved.load(std::memory_order_acquire))
                ? " auto=pending"
                : "";
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
        LOG_INFO(blog::cat::config, std::string(ffx12::backend() == ffx12::BackendKind::Ngx
                                                   ? "ngx_core backend=ngx"
                                                   : "ngx_core backend=native") +
            auto_suffix + single_instance_log_suffix());
#else
        LOG_INFO(blog::cat::config, "ngx_core backend=native" + auto_suffix);
#endif
    }

#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (g_config.trace_pixel_shader_draws)
    {
        std::lock_guard lock(g_ps_trace_mutex);
        if (g_ps_trace_stream.is_open())
            g_ps_trace_stream.close();
        g_ps_trace_stream.open(g_ps_trace_path, std::ios::trunc);
    }
    g_ps_trace_count = 0;
    g_trace_ps_cb0_key = 0;
#endif

    g_active = true;
    LOG_INFO(blog::cat::core, "Dx11FsrBridge active pid=" + std::to_string(GetCurrentProcessId()));
    blog::log_effective_config();
    sampler_mip_bias::configure(g_config.sampler_mip_bias_cfg, &sampler_mip_bias_log_sink);
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    if (g_config.ngx_mv_precision_upgrade)
        LOG_INFO(blog::cat::config, "ngx_mv_precision_upgrade enabled=1 fmt=23->11");
#endif
    if (g_config.volumetric_cloud_unlock)
    {
        volumetric_cloud_unlock::install(
            reinterpret_cast<std::uint64_t>(GetModuleHandleW(nullptr)),
            g_config.volumetric_cloud_unlock,
            &volumetric_cloud_unlock_log_sink);
    }
    // 2026-12-19（4K 1.0 上限解锁）：在渲染线程开始调用 ApplyRenderScale 前尽早安装，
    // 与 RenderScaleMenu 总开关无关（原生 1.1/1.2/1.5 仅在解除钳制后才可能传给 Render）。
    // 独立开关 RenderScaleCapUnlock 默认 1=开；置 0 时跳过安装并留日志。
    if (g_config.render_scale_cap_unlock)
        install_render_scale_cap_unlock(reinterpret_cast<std::uint64_t>(GetModuleHandleW(nullptr)));
    else
        LOG_INFO(blog::cat::hook, "render_scale_cap_unlock disabled_by_ini");
#if defined(DX11FSRBRIDGE_SERVER_DEBUG_RUNTIME)
    wchar_t process_path[MAX_PATH] {};
    const DWORD process_path_length = GetModuleFileNameW(nullptr, process_path, static_cast<DWORD>(std::size(process_path)));
    HMODULE process_module = GetModuleHandleW(nullptr);
    std::uint32_t pe_timestamp = 0;
    std::uint32_t image_size = 0;
    if (process_module != nullptr)
    {
        const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(process_module);
        if (dos->e_magic == IMAGE_DOS_SIGNATURE)
        {
            const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(
                reinterpret_cast<const std::uint8_t *>(process_module) + dos->e_lfanew);
            if (nt->Signature == IMAGE_NT_SIGNATURE)
            {
                pe_timestamp = nt->FileHeader.TimeDateStamp;
                image_size = nt->OptionalHeader.SizeOfImage;
            }
        }
    }
    LOG_INFO(blog::cat::core, "build_profile=server_debug process=" +
        narrow(std::wstring(process_path, process_path + process_path_length)) +
        " pe_timestamp=" + hex64(pe_timestamp) +
        " image_size=" + std::to_string(image_size) +
        " target_process_filter=disabled");
#endif
#if defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
    // 2026-12-22（安装顺序修复）：延迟 install_camera 到 transparent_jitter::install 之后，
    // 避免先改写 camera_rva 序言导致 camera_prologue_mismatch。
    bool deferred_cam_hook_ready = false;
    std::uint64_t deferred_cam_exe_base = 0;
    il2cpp_callsite::Config deferred_cam_hook_cfg {};
    // 2026-12-23（相机偏移提取顺序）：在 install_projection_setter 写入跳板补丁之前，从原始代码段预提取原生相机偏移。
    // 根因（20:49 实机 L12/L14）：install_projection_setter 先以 FF 25 跳转覆盖 proj_setter_rva 头部并写入
    // 64 位 VirtualAlloc stub 地址，随后 extract_native_camera_offsets 扫描首个 0xE8 字节时会误把 stub 地址里的
    // 0xE8 当成 CALL rel32，导致 dlssg_camera_offsets valid=0 hook_ok=0，整局退化为 fallback_pose。
    il2cpp_callsite::NativeCameraOffsets pre_cam_offsets {};
    bool pre_cam_extract_ok = false;
    // FSR2 GetProcAddress shim（旧 OptiScaler 接入）已移除。
    if (g_config.fsr2_il2cpp_hook)
    {
        il2cpp_callsite::Config hook_cfg;
        hook_cfg.skip_render = g_config.fsr2_il2cpp_skip_render;
        hook_cfg.render_rva = g_config.fsr2_il2cpp_render_rva;
        hook_cfg.update_cmd_buffer_rva = g_config.fsr2_il2cpp_ucb_rva;
        hook_cfg.capture_camera = g_config.ffx12_probe_camera;
        hook_cfg.camera_rva = g_config.ffx12_camera_rva;
        hook_cfg.capture_projection = g_config.ffx12_projection_hook;
        hook_cfg.projection_setter_rva = g_config.ffx12_projection_setter_rva;
        const std::uint64_t exe_base = reinterpret_cast<std::uint64_t>(GetModuleHandleW(nullptr));
        // 特征识别优先（不依赖硬编码 RVA——国服/国际服/版本更新通用）。
        // 结果走可重试缓存：TransparentJitter 与 RenderScaleMenu 共用同一锚点。
        const Il2CppRvaCache detected = il2cpp_rva_cache();
        if (detected.detected)
        {
            hook_cfg.render_rva = detected.callsite.render_rva;
            hook_cfg.update_cmd_buffer_rva = detected.callsite.ucb_rva;
            hook_cfg.camera_rva = detected.callsite.camera_rva;
            if (detected.callsite.projection_setter_rva != 0)
                hook_cfg.projection_setter_rva = detected.callsite.projection_setter_rva;
            hook_cfg.offsets = detected.callsite.offsets;
            LOG_INFO(blog::cat::hook, "fsr2_il2cpp_rva_feature_match render=" + hex64(detected.callsite.render_rva) +
                " camera=" + hex64(detected.callsite.camera_rva) +
                " bool_setter=" + hex64(detected.callsite.bool_setter_rva) +
                " proj_setter=" + hex64(detected.callsite.projection_setter_rva) +
                " jitter=" + hex64(detected.callsite.offsets.jitter) +
                " frame_index=" + hex64(detected.callsite.offsets.frame_index) +
                " render_size=" + hex64(detected.callsite.offsets.render_size) +
                " display_size=" + hex64(detected.callsite.offsets.display_size));
        }
        LOG_DEBUG(blog::cat::upscale, "ffx12_camera_config probe=" +
            std::to_string(g_config.ffx12_probe_camera ? 1 : 0) +
            " hook=" + std::to_string(g_config.ffx12_camera_hook ? 1 : 0) +
            " rva=" + hex64(g_config.ffx12_camera_rva) +
            " projection_hook=" + std::to_string(g_config.ffx12_projection_hook ? 1 : 0) +
            " projection_setter=" + hex64(g_config.ffx12_projection_setter_rva));
        if (g_config.ffx12_probe_camera)
        {
            std::string camera_target = "ffx12_camera_target rva=" +
                hex64(hook_cfg.camera_rva) + " va=" + hex64(exe_base + hook_cfg.camera_rva);
            append_code_bytes(camera_target, exe_base + hook_cfg.camera_rva, 16);
            LOG_INFO(blog::cat::probe, camera_target);
        }
        const char *install_reason = nullptr;
        il2cpp_callsite::set_size_change_callback(&on_il2cpp_fsr2_size_change);
        if (il2cpp_callsite::install(exe_base, hook_cfg, &install_reason))
        {
            il2cpp_callsite::FieldOffsets active_off {};
            il2cpp_callsite::active_offsets(active_off);
            LOG_INFO(blog::cat::hook, "fsr2_il2cpp_hook_installed mode=" +
                (g_config.fsr2_il2cpp_skip_render ? std::string("skip") : std::string("observe")) +
                " render_va=" + hex64(exe_base + hook_cfg.render_rva) +
                " layout=semantic jitter=" + hex64(active_off.jitter) +
                " frame_index=" + hex64(active_off.frame_index) +
                " render_size=" + hex64(active_off.render_size) +
                " display_size=" + hex64(active_off.display_size));
        }
        else
        {
            // ⚠️ 2026-09-23：如实带上**失败原因**。此前只有"失败了"，
            // 分不清 RVA 为 0（配置）/ 序言不匹配（游戏更新）/ 分配失败（资源）——
            // 三者处置完全不同，缺了这句就只能靠猜。
            LOG_ERROR(blog::cat::hook, "fsr2_il2cpp_hook_failed render_rva=" + hex64(hook_cfg.render_rva) +
                " reason=" + (install_reason != nullptr ? std::string(install_reason) : std::string("unknown")) +
                " skip=" + std::to_string(g_config.fsr2_il2cpp_skip_render ? 1 : 0) +
                " fallback=draw_family_skip");
            // RVA 自动识别诊断：扫描 render/ucb 序言配对候选（国际服/版本更新偏移对齐）
            const auto candidates = il2cpp_callsite::scan_render_candidates(
                exe_base, hook_cfg.render_rva, hook_cfg.update_cmd_buffer_rva);
            if (!candidates.empty())
            {
                std::ostringstream cand_log;
                cand_log << "fsr2_il2cpp_rva_candidates count=" << candidates.size() << " rvas=";
                for (const std::uint32_t rva : candidates)
                    cand_log << hex64(rva) << " "; // hex64 已含 0x 前缀，勿再加
                LOG_INFO(blog::cat::probe, cand_log.str());
            }
        }
        deferred_cam_hook_ready = true;
        deferred_cam_exe_base = exe_base;
        deferred_cam_hook_cfg = hook_cfg;
        // 2026-12-23（相机偏移提取顺序）：与下方 dlssg_camera_wanted 共用同一谓词，在任何跳板补丁安装前预提取原生相机偏移。
        const bool dlssg_camera_wanted_pre = g_config.ffx12_frame_gen ||
            (g_config.ffx12 && ffx12::backend() == ffx12::BackendKind::Native)
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
            || g_config.ngx_dlssg_on
#endif
            ;
        if (dlssg_camera_wanted_pre && hook_cfg.camera_rva != 0u && hook_cfg.projection_setter_rva != 0u)
        {
            pre_cam_extract_ok = il2cpp_callsite::extract_native_camera_offsets(
                exe_base, hook_cfg.camera_rva, hook_cfg.projection_setter_rva, pre_cam_offsets);
        }
        // 2026-12-21：Ffx12FrameGen=1 隐含启用 D3D12 代理，不再要求同时设 Ffx12D3D12SwapChain=1；
        // 显式 Ffx12Backend=ngx 时跳过 FSRFG 专用的 proj_setter 钩子。
        const bool want_proj_for_fg =
            g_config.ffx12_frame_gen && (ffx12::backend() == ffx12::BackendKind::Native);
        if (g_config.ffx12_projection_hook || want_proj_for_fg)
        {
            if (il2cpp_callsite::install_projection_setter(exe_base, hook_cfg))
            {
                const int w2c_ok = il2cpp_callsite::projection_w2c_resolved() ? 1 : 0;
                const std::uint32_t w2c_off = il2cpp_callsite::projection_w2c_offset();
                if (want_proj_for_fg)
                {
                    LOG_INFO(blog::cat::upscale, "ffx12_projection_hook_installed va=" +
                        hex64(exe_base + hook_cfg.projection_setter_rva) +
                        " w2c=" + std::to_string(w2c_ok) +
                        " w2c_off=" + hex64(w2c_off));
                }
                else
                {
                    LOG_DEBUG(blog::cat::upscale, "ffx12_projection_hook_installed va=" +
                        hex64(exe_base + hook_cfg.projection_setter_rva) +
                        " w2c=" + std::to_string(w2c_ok) +
                        " w2c_off=" + hex64(w2c_off));
                }
            }
            else if (want_proj_for_fg)
            {
                LOG_WARN(blog::cat::upscale, "ffx12_projection_hook_rejected rva=" +
                    hex64(hook_cfg.projection_setter_rva));
            }
            else
            {
                LOG_DEBUG(blog::cat::upscale, "ffx12_projection_hook_rejected rva=" +
                    hex64(hook_cfg.projection_setter_rva));
            }
        }
    }
#endif
    // ---- 透明队列抖动修复（TransparentJitter，默认 1 = 修复生效）----
    //
    // ⚠️ 刻意放在 `DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL` **之外**：
    // 这是**正式功能**（修透明队列物件边缘硬阶梯），不该依赖实验性翻译层宏
    //（否则某些构建里"ini 里设了没用"）。
    // `TransparentJitter=0` 时**连 sink 都不注册**、不碰任何游戏内存 ⇒ 零开销。
    //
    // 2026-11-23（诊断探针 / 审核 MAJOR-10）：**无条件**先记一条配置事实，放在 if **外面**。
    // 为什么必须在外面：`set_probe_sink()` 在 if **里面**，而 `transparent_jitter::shutdown()`
    // 在 DETACH 里**无条件**调用 ⇒ `TransparentJitter=0` 时 trace 里根本不会有
    // `tj_shutdown_enter`，判读表那条"detach_enter 后无 tj_shutdown_enter ⇒ 卡死"就会
    // 把"功能被用户关掉"读成"卡死"。有了本行，判读时先看它就能区分。
    tjtrace::write("tj_config", nullptr, nullptr, nullptr, nullptr, nullptr,
                   "transparent_jitter=%d", g_config.transparent_jitter ? 1 : 0);
    if (g_config.transparent_jitter)
    {
        const std::uint64_t jitter_base = reinterpret_cast<std::uint64_t>(GetModuleHandleW(nullptr));
        const Il2CppRvaCache jitter_detected = il2cpp_rva_cache();
        transparent_jitter::Config jitter_cfg;
        // 生产路径恒为 (hook=1, force=1)：装上钩子 + 改写那一个 bool 实参。
        // `TransparentJitter=0` 已经在上面短路，所以这里没有"装钩但不改"的第三种状态。
        jitter_cfg.hook = true;
        jitter_cfg.force = true;
        jitter_cfg.camera_rva = jitter_detected.detected
            ? jitter_detected.callsite.camera_rva
            : g_config.ffx12_camera_rva;
        jitter_cfg.image_size = main_module_image_size();
        jitter_cfg.anchor_source = jitter_detected.detected ? "feature" : "config";
        // 2026-11-23（诊断探针）：注册前后各一条 —— 把"注册动作执行过"与"注册之后 sink 确实非空"
        // 分开记。step=before/after 是同一 stage 的两条，靠字段区分（同名两条一模一样会读成重复行）。
        // 2026-11-23（诊断探针 / 审核 R4）：sink 字段**真读**，不写死。
        // step=before 这条发生在 set_log_sink 之前 ⇒ 此处应为 sink=0；若读到 1，说明有别处
        // 先注册过（那本身就是一条值得知道的事实）。
        tjtrace::write("tj_sink_registered", "step=before", nullptr, nullptr, nullptr, nullptr,
                       "sink=%d", transparent_jitter::has_log_sink() ? 1 : 0);
        transparent_jitter::set_log_sink(&transparent_jitter_log);
        // 2026-11-23（诊断探针）：ProbeSink 的注入也放在这里 —— 它必须早于任何 shutdown 调用，
        // 且与日志 sink 同时就位，这样"日志 sink 有、探针 sink 没有"这种半残状态不会出现。
#if defined(DX11FSRBRIDGE_TJ_TRACE_PROBE)
        transparent_jitter::set_probe_sink(&tj_probe_sink);
#endif
        tjtrace::write("tj_sink_registered", "step=after", nullptr, nullptr, nullptr, nullptr,
                       "sink=%d", transparent_jitter::has_log_sink() ? 1 : 0);
        transparent_jitter::set_frame_provider(&transparent_jitter_frame);
        const char *jitter_reason = nullptr;
        if (!transparent_jitter::install(jitter_base, jitter_cfg, &jitter_reason))
        {
            // ⚠️ 如实报出失败原因：分不清"锚点没找到 / 序言不匹配（游戏更新）/
            // 分配失败"就只能靠猜，而三者处置完全不同（同 Il2CppCallSiteHook 的纪律）。
            LOG_WARN(blog::cat::hook, "transparent_jitter_failed reason=" +
                (jitter_reason != nullptr ? std::string(jitter_reason) : std::string("unknown")) +
                " camera_rva=" + hex64(jitter_cfg.camera_rva) +
                " image_size=" + std::to_string(jitter_cfg.image_size) +
                " feature_detected=" + std::to_string(jitter_detected.detected ? 1 : 0));
        }
        // 成功时**不在这里再打一行**：模块自己打的 `transparent_jitter_installed ...`
        // 已经含定位来源 / setter RVA / 调用点静态常量 / 是否强制 —— 那是本功能在正式版里
        // 唯一的常驻安装日志（**本模块**的逐帧观测行与心跳行已移除；运行期心跳由桥侧
        // FSR2 dispatch 路径输出，标签 `periodic=1`，见 TransparentJitterHook.h）。
    }
    else
    {
        // 用户**明确**关掉了修复：说清楚回退到了游戏原行为，不留静默。
        LOG_INFO(blog::cat::hook, "transparent_jitter_disabled key=TransparentJitter=0 fallback=game_default");
    }
#if defined(DX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL)
    if (deferred_cam_hook_ready && g_config.fsr2_il2cpp_hook)
    {
        // 2026-12-23（MLFI 4.0.2 相机去量化 / 超分 P1）：Ffx12FrameGen=1 及 native 纯超分路径均安装原生相机钩子，
        // 使超分器（`ffxDispatch` 前置 MV 去量化）与 FFX-FG 都能取得逐实例 NativeCameraSnapshot，避免退回到无精度旧位姿。
        bool dlssg_camera_wanted = g_config.ffx12_frame_gen ||
            (g_config.ffx12 && ffx12::backend() == ffx12::BackendKind::Native);
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
        dlssg_camera_wanted = dlssg_camera_wanted || g_config.ngx_dlssg_on;
#endif
        if (dlssg_camera_wanted)
        {
            // 2026-12-23（相机偏移提取顺序）：直接使用 install_projection_setter 之前已从原始代码段提取的偏移，
            // 严禁在 proj_setter_rva 被跳板补丁覆写后再扫 0xE8（会因 ASLR stub 地址含 0xE8 随机失效）。
            il2cpp_callsite::NativeCameraOffsets cam_offsets = pre_cam_offsets;
            bool hook_ok = false;
            if (pre_cam_extract_ok && cam_offsets.valid)
            {
                il2cpp_callsite::set_native_camera_offsets(cam_offsets);
                // 2026-12-23（DLSS-G 相机钩子去锁与易失寄存器保存）：仅 ffx12_camera_hook 需要前 64 float 拷贝；
                // 仅 DLSS-G 相机矩阵时跳过 256B SEH 拷贝与 g_camera_mutex。
                hook_ok = il2cpp_callsite::install_camera(
                    deferred_cam_exe_base, deferred_cam_hook_cfg, g_config.ffx12_camera_hook);
            }
            LOG_INFO(blog::cat::hook,
                "dlssg_camera_offsets valid=" + std::to_string(cam_offsets.valid ? 1 : 0) +
                " cached=" + hex64(cam_offsets.cached_ptr) +
                " w2c=" + hex64(cam_offsets.world_to_cam) +
                " proj=" + hex64(cam_offsets.proj) +
                " fov=" + hex64(cam_offsets.fov) +
                " aspect=" + hex64(cam_offsets.aspect) +
                " near=" + hex64(cam_offsets.near_clip) +
                " far=" + hex64(cam_offsets.far_clip) +
                " hook_ok=" + std::to_string(hook_ok ? 1 : 0));
        }
        if (g_config.ffx12_camera_hook)
        {
            if (il2cpp_callsite::install_camera(
                    deferred_cam_exe_base, deferred_cam_hook_cfg, true))
                LOG_DEBUG(blog::cat::upscale, "ffx12_camera_hook_installed va=" +
                    hex64(deferred_cam_exe_base + deferred_cam_hook_cfg.camera_rva));
            else
                LOG_DEBUG(blog::cat::upscale, "ffx12_camera_hook_rejected rva=" +
                    hex64(deferred_cam_hook_cfg.camera_rva));
        }
    }
#endif

    // ---- 【诊断】分段性能探针（PerfProbe，默认 0 = 关）----
    // 关时 `enabled()` 为 false ⇒ 所有埋点只剩一次 relaxed 原子读（纳秒级、可忽略）。
    // 开时：每 `PerfProbeIntervalMs` 输出**一行**分段汇总（见 PerfProbe.h 的分段说明）。
    perf_probe::set_log_sink(&perf_probe_log);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_probe::configure(g_config.perf_probe, g_config.perf_probe_interval_ms,
                          g_config.perf_probe_draw_sample);
#endif
    // 【正式功能】入口级过滤（B109）：**不跟 `PerfProbe` 开关**（见 PerfProbe.h 的说明）。
    // 常驻一行说明它是开是关、canary 步长是多少 ⇒ 用户看日志就知道过滤器在不在生效，
    // 以及保险有没有把它自我证伪（后者另有一行 `draw_entry_filter_disabled …`）。
    perf_probe::configure_draw_entry_filter(g_config.draw_entry_filter,
                                            g_config.draw_entry_filter_canary);
    LOG_INFO(blog::cat::probe, "draw_entry_filter=" +
        std::string(perf_probe::draw_entry_filter_state_name()) +
        " canary_stride=" + std::to_string(perf_probe::draw_entry_filter_canary_stride()) +
        " predicate=element_count==3 entry=ix|dr key=DrawEntryFilter");
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    if (g_config.perf_probe)
    {
        LOG_INFO(blog::cat::probe, "perf_probe_enabled interval_ms=" +
            std::to_string(g_config.perf_probe_interval_ms) +
            " draw_sample=" + std::to_string(g_config.perf_probe_draw_sample) +
            " note=one_line_per_interval_only");
    }
#endif
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    // Release 构建同样需要 OSD（show_osd 配置控制）：此前被 Release 条件编译切掉，
    // 导致 OSD 悬浮窗从未启动（"无可见 OSD"根因）。以下两行移到 #endif 之后。
#endif
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    // OSD 属诊断整块（键 `ShowOSD`）⇒ 只在诊断构建里启动并喂首帧文本。
    start_osd();
    set_osd_text(L"Dx11FsrBridge OSD\n等待 DX11 dispatch 数据");
#endif

    LOG_DEBUG(blog::cat::hook, std::string("d3d11_loaded=") + (GetModuleHandleW(L"d3d11.dll") != nullptr ? "1" : "0"));
    install_create_hooks_for_loaded_modules();
    install_loader_hooks_for_loaded_modules();
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    install_exit_process_hook();
#endif
    install_hdr_environment_probe_for_loaded_modules();
}

void initialize_once()
{
    std::call_once(g_initialize_once, []() { initialize(); });
}
}

// ---------------------------------------------------------------------------
// 进程退出时的最终停机（由 atexit 调用）
//
// ⚠️ **不要在这里调用 ffx12::shutdown()** —— 这是"游戏窗口关了、进程不退出"的根因，
// 也是相对基线版本的回归（基线从不调用 ffx12::shutdown）。
//
// 逐步标记实测（2026-09-18）：
//   [SHUTDOWN] final_shutdown_begin
//   [SHUTDOWN] ffx12_shutdown lock_acquired     ← try_lock_for(500ms) 成功
//   [SHUTDOWN] ffx12_shutdown begin
//   （再无 ctxs_destroyed）
// 即卡在 `g_runtime.destroy(&sc.ctx, nullptr)`（AMD ffx-api 的 ffxDestroyContext）。
// 那是第三方运行时代码，在设备已移除/驱动已开始卸载的状态下会阻塞不返回；
// 既无法给它加超时，也不能在 atexit / loader lock 阶段安全绕开。
//
// 代价评估：跳过它只损失"释放 preload 的 ffx-api runtime 句柄"与"D3D12 COM 对象
// 引用计数归零"——进程正在退出，这些由 OS 无条件回收，**没有任何功能损失**。
// 反过来，为了这点收益把整个进程钉死在退出路径上，是不可接受的。
// 结论：**退出路径不做 FFX 后端释放**（与基线行为一致）。
//
// 真正需要收尾的是日志器（排空队列 + 关文件），它在 DllMain(DETACH) 里已经做过一次；
// 这里再调一次是幂等的（blog::shutdown() 内部有 g_active 交换保护）。
// ---------------------------------------------------------------------------
std::once_flag g_final_shutdown_once;

void final_shutdown()
{
    std::call_once(g_final_shutdown_once, []()
        {
            // 2026-11-23（诊断探针）：atexit 路径的进入/退出。与 detach_enter /
            // blog_shutdown_enter 三条时间线合起来，回答"atexit 到底在 DETACH 之前还是之后跑"
            // —— 若它先跑，blog::shutdown() 会把 g_active 置 false，DETACH 里的
            // transparent_jitter::shutdown() 打 stats 时就会被 enabled() 首行挡掉。
            tjtrace::write("atexit_final_enter", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
            blog::shutdown();
            tjtrace::write("atexit_final_exit", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
        });
}

// ⚠️ DllMain 必须留在**全局作用域**：放进匿名命名空间会变成内部链接，
// 链接器就找不到它，转而使用 CRT 的 dll_dllmain_stub.obj 里的空实现——
// 表现为 DLL 体积骤降（575KB → 77KB）且桥完全不工作（initialize 从不执行），
// 而构建过程**没有任何报错**。map 文件里 DllMain 归属 MSVCRT:dll_dllmain_stub.obj
// 就是该症状的判定依据。
BOOL WINAPI DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        // 2026-11-23（诊断探针）：ATTACH 的第一行先落 trace —— 它是 DETACH 探针的对照组：
        // 只有先证明"这次会话注入过、且 trace 文件确实能写"，后续缺席才能被判读成
        // "没走到那一步"，而不是"探针从来没工作过"。截断旧文件，保证本会话从零开始记。
        // 侧车通道与日志通道完全独立（见 TjTraceProbe.h），故此处不依赖 blog 是否已 init。
        // 先把本模块句柄交给侧车：trace 必须落在**本 DLL** 所在目录（= Dx11FsrBridge.log 同级），
        // 而不是进程主模块（YuanShen.exe）目录。ATTACH 时句柄就在手边，不必去取 loader lock。
        tjtrace::set_module(module);
        tjtrace::reset();
        tjtrace::write("tj_attach", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
        g_module = module;
        DisableThreadLibraryCalls(module);
        initialize_once();
        if (g_active)
            initialize_render_scale_menu(module, &log_line, g_config.render_scale_menu,
                                         &provide_fsr2_render_rva, &g_config.render_scale_scales);
        // 注册到 CRT 退出流程：进程正常退出时在这里做真正的资源释放。
        // 注册失败不致命（退化为"交给 OS 回收"，与旧行为一致）。
        std::atexit(&final_shutdown);
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
        request_render_scale_menu_shutdown();
        // 2026-11-23（诊断探针）：DETACH 体第一行。本行有输出 = DETACH 确实被调用过；
        // 与 atexit_final_* 的时间戳合起来，可核对"DETACH 体在前、atexit 在后"这一顺序。
        tjtrace::write("detach_enter", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
        // 这里**只做 loader-lock 安全的事**：
        //   - il2cpp_callsite::shutdown()：校验后还原 patch，但刻意保留三个 stub 不 VirtualFree
        //     （避免已有线程在 stub 内执行时跳入已释放内存）；实例表用 `try_lock`。
        //   - blog::shutdown()：writer 使用 detach，仅做有界轮询（最多两段 500ms）与 try_lock，
        //     不 join 线程，避免 DllMain 死锁。
        // 进程终止时 FFX/NGX 释放刻意跳过；atexit 的 final_shutdown() 只收尾日志器。
        //
        // ⚠️ 2026-09-20（实机回归：窗口已关但进程残留）：本分支内的任何调用
        // **都不得阻塞式取锁**。`il2cpp_callsite::shutdown()` 内部曾用 `lock_guard`
        // 取 `g_inst_mutex`，而该锁的写方是游戏**每次 Render 都走**的
        // `on_render_enter`；退出瞬间若渲染线程在锁内 → DETACH 永久阻塞
        // → loader lock 不释放 → 进程退不掉。现已改为 `try_lock`。
        // **新增调用前请先确认：该函数不取锁，或只用 try_lock。**
        //
        // 而渲染线程可能正持该锁卡在 GPU fence 等待上（dispatch 全程持锁）。
        if (reserved != nullptr)
        {
            ffx12::set_process_exiting();
            d3d12_proxy::detach_on_process_exit();
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
            ngx::detach_on_process_exit();
            ngx12::detach_on_process_exit();
            ngx_reflex::detach_on_process_exit();
#endif
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
            ngx_dlssg::detach_on_process_exit();
#endif
            sampler_mip_bias::detach_on_process_exit();
        }
        else
        {
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
            uninstall_exit_process_hook();
#endif
            uninstall_swapchain_detour_hooks();
            d3d12_proxy::detach_on_process_exit();
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
            ngx_reflex::shutdown();
            ngx12::detach_on_process_exit();
#endif
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
            ngx_dlssg::shutdown();
#endif
            volumetric_cloud_unlock::uninstall();
            // 无锁原子交换 + 校验后 memcpy 还原，满足 loader-lock 纪律。
            uninstall_render_scale_cap_unlock();
        }
        il2cpp_callsite::set_size_change_callback(nullptr);
        il2cpp_callsite::shutdown();
        // 【正式功能】透明队列抖动修复的还原。不取任何锁（只做原子交换 +
        // VirtualProtect + 校验后 memcpy），故同样满足本分支的 loader-lock 纪律。
        // 它会输出一行 `transparent_jitter_stats ...`（本会话调用/改写次数）。
        transparent_jitter::shutdown();
        volumetric_cloud_unlock::shutdown();
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
        {
            // DllMain(DETACH) 不得阻塞等 g_ps_trace_mutex：渲染线程可能正在持锁写文件，
            // 拿不到锁直接放弃收尾以保持 loader-lock 纪律。
            std::unique_lock lock(g_ps_trace_mutex, std::try_to_lock);
            if (lock.owns_lock() && g_ps_trace_stream.is_open())
            {
                g_ps_trace_stream.flush();
                g_ps_trace_stream.close();
            }
        }
#endif
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
        g_osd_running = false;
        if (HWND osd = g_osd_window.load(std::memory_order_acquire))
            PostMessageW(osd, WM_CLOSE, 0, 0);
        if (g_osd_thread != nullptr)
        {
            CloseHandle(g_osd_thread);
            g_osd_thread = nullptr;
        }
#endif
        // 排空并关闭日志文件。即使 atexit 因宿主直接 TerminateProcess 而没跑到，
        // 尾部日志也已经落盘。
        blog::shutdown();
    }
    return TRUE;
}
