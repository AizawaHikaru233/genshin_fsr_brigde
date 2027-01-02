#pragma once
// FfxBackend.h — 进程内 ffx-api DX12 后端。
// 目标：桥在自有 D3D12 设备上通过部署的 runtime provider 运行 FSR，
// 输入/输出经 D3D11 共享纹理与游戏互操作。
//
// 已验证（Phase 0 测试宿主）：legacy SHARED 句柄 + D3D12 OpenSharedHandle、
// ffxApi 版本查询（4.1.1/3.1.5/2.3.4）、ffxOverrideVersion 链（backend 在前）选择 2.3.4、
// ffxCreateContext/ffxDispatch 真实渲染、读回一致。

#include <cstdint>
#include <string>
#include <vector>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct ID3D12Device;
struct ID3D12Fence;
struct ID3D12Resource;

namespace ffx
{
// 2026-12-22（DLSS-G 真实相机矩阵）：随 FrameInput 传递的原生相机位姿（仅 DLSS-G 使用，不影响超分参数）。
struct CameraPose
{
    bool valid = false;
    bool orthographic = false;
    std::uint64_t camera_id = 0;
    float w2c[16] {};
    float fov_v_rad = 0.0f;
    float aspect = 0.0f;
    float near_z = 0.0f;
    float far_z = 0.0f;
};

struct FrameInput
{
    ID3D11Texture2D *color = nullptr;       // render-size（游戏场景颜色）
    ID3D11Texture2D *depth = nullptr;       // render-size（深度）
    ID3D11Texture2D *motion = nullptr;      // render-size（运动矢量）
    ID3D11Texture2D *transparency = nullptr; // render-size（原生 T4 transparency/composition mask）
    ID3D11Texture2D *output_target = nullptr; // display-size（写入目标）
    std::uint32_t render_w = 0, render_h = 0;
    std::uint32_t display_w = 0, display_h = 0;
    float jitter_x = 0.0f, jitter_y = 0.0f;
    float motion_scale_x = 1.0f, motion_scale_y = 1.0f;
    float camera_near = 0.1f;
    float camera_far = 1000.0f;
    float camera_fov_vertical = 1.0472f;
    float camera_position[3] { 0.0f, 0.0f, 0.0f };
    float camera_up[3] { 0.0f, 1.0f, 0.0f };
    float camera_right[3] { 1.0f, 0.0f, 0.0f };
    float camera_forward[3] { 0.0f, 0.0f, 1.0f };
    bool camera_pose_valid = false;
    float frame_time_delta_ms = 16.7f;
    float pre_exposure = 1.0f;
    bool reset = false;
    bool enable_sharpening = false;
    // 从游戏运动纹理的第三通道提取的 R8 reactive mask；仅在后端能够安全生成时使用。
    bool use_reactive_mask = false;
    // 2027-01-02（CO-LIVE-DSV-DEPTH-01）：本帧已切换至实时场景 DSV 深度时置 true，
    // 通知 NGX SR / DLSS-G 跳过 JFA 布料深度补全（仍保留去量化兜底）。
    bool live_dsv_depth_active = false;
    // 2027-01-02（CO-TRANS-OUTLINE-MV-01）：DSV 切换前的冻结深度（原始底向上）供 DLSS-G
    // 半透明描边 MV 源头修复读取；默认/未切换/未开启时为 nullptr。
    ID3D11Texture2D *frozen_depth = nullptr;
    float sharpness = 0.0f;
    // 2026-12-18（NPC 名牌分流）：本帧超分后需叠回的 OverlayRT 槽位 token（0=无）。
    // 由桥在 dispatch 前填入，后端在输出真正写回 output_target 后调合成回调消费该 token。
    std::uint32_t overlay_token = 0;
    CameraPose camera_pose {};
};

// 初始化：解析游戏 D3D11 设备的适配器 → 建 D3D12 设备 → 加载 ffx-api runtime。
// sdk_dll_path 是提供 ffxCreateContext/ffxDispatch 的运行时 DLL。失败返回 false。
bool init(ID3D11Device *game_device, const wchar_t *sdk_dll_path);
void shutdown();
// 由 DllMain(DLL_PROCESS_DETACH, lpReserved != nullptr) 调用：进程终止时禁止 FreeLibrary。
void set_process_exiting();
// 2026-12-27（退出期静默）：在 ExitProcess 调用 slShutdown() 之前阻止新的 dispatch 进入
// 并有界等待当前渲染线程退出 ffx::dispatch()（含 ngx::dispatch_fused / ngx12::dispatch），
// 同步清理 g_ngx_to_ffx_fg_ring 与 g_external_d12dev，避免与 slShutdown 并发访问。
void begin_exit_quiesce(std::uint32_t timeout_ms = 250u) noexcept;
bool active();
// 设置 ffx-api runtime DLL 路径。
void set_sdk_dll_path(const wchar_t *path);
// 运行期配置（桥 load_config 时调用；启动后固定，变更需重启）。
//  - depth_inverted：游戏深度为逆深度（0=far）时置 true（FSR2 默认假设 0=near）。
//  - decode_motion：motion 纹理为 R10G10B10A2 signed-in-unorm 时置 true，
//    后端用 compute pass 解码为 R16G16_FLOAT 再交给 FSR2（否则 FSR2 按 UNORM 读出 0.5px 假位移）。
void set_depth_inverted(bool inverted);
void set_decode_motion(bool decode);
void set_motion_flip(float flip); // XeSS/DLSS 定向——motion 方向翻转（±1）
void set_depth_scale(float scale); // XeSS/DLSS 定向——depth 值域归一化（XeSS 期望 [0,1]）
// 运动矢量是否已经包含投影 jitter。仅在已包含时启用 SDK 的 jitter cancellation。
void set_motion_vectors_jittered(bool jittered);
// 输入颜色为 HDR（10-bit 线性 HDR 管线）时置 true（FSR2 需按 HDR 处理颜色/曝光）。
void set_hdr_input(bool hdr);
// 后端选择（SDS §3.9A.3）：Native = 改造前行为（默认，REQ-04）；Ngx = 走 D3D11 NGX 后端。
// 由桥的 ini 读取点（FbUpscaleBackend 键）设置；NgxBackend.cpp 只读 backend()，不自己存一份。
enum class BackendKind { Native, Ngx };
void set_backend(BackendKind k);
BackendKind backend();
// 配置真值的只读查询（SDS §3.9A.2）：对应 g_* 在 FfxBackend.cpp 的匿名命名空间内，
// 其它 TU（NgxBackend.cpp）读不到，必须经这两个 getter。实现在匿名命名空间之外。
bool hdr_input();                 // ↔ set_hdr_input()
bool motion_vectors_jittered();   // ↔ set_motion_vectors_jittered()
bool depth_inverted();            // ↔ set_depth_inverted()（T-9：供 NgxBackend 读）
// 自动曝光 + 非线性色彩空间（OptiScaler 实测 initFlags 含 AUTO_EXPOSURE|NON_LINEAR_COLORSPACE）。
void set_auto_exposure(bool auto_exposure);
void set_non_linear(bool non_linear);
// 实际用于创建 FFX 上下文的 flags（FFX_UPSCALE_ENABLE_* 位组合）。
// 存在的意义：日志此前把 flags **硬编码**成 "hdr,deptinv,autoexp" 字符串，与运行时
// 实际值无关——出厂 ini（FbHdr=0 / FfxNonLinear=0）下会让人误以为 HDR 已启用。
// 现在日志按这个真值逐位解码输出。
std::uint32_t create_flags();
// create_flags() 的可读解码（"hdr,deptinv,..."）与 "0xNNN" 十六进制串。
// 放在后端 TU 内实现：FFX_UPSCALE_ENABLE_* 枚举只在后端的私有 SDK 头里可见，
// 桥 TU 不应为此引入该头。
const char *create_flags_text();
const char *create_flags_hex();
// 实际 PQ 链开关（true = 启用 ST.2084 PQ↔FP16 线性 HDR 链）。
// 与 create_flags 同理：日志曾把链路硬编码成 "pq_decode->ffx_dispatch->pq_encode"，
// 与运行时无关。现在按真值输出；该开关仅在真实 HDR10 交换链下生效，SDR 自动旁路。
bool pq_chain();
// 当前运行态是否实际走 PQ 链（由最近一次 ensure_pool 的 pq_linear_active 镜像，
// SDR 旁路时为 false），供日志如实区分 pq_decode->ffx_dispatch->pq_encode 与 direct->ffx_dispatch。
bool pq_chain_active();
// 该开关是否**真正接线**（存在对应的 CS 变体），供日志如实标注。
// 背景：FfxMotionDecode 曾经是空开关（g_decode_motion 除赋值外无任何读取点），
// 日志却只打 0/1，看起来像在生效。
bool decode_motion_wired();
// PQ 链开关：默认 true 且仅在真实 HDR10 交换链下启用 GPU ST.2084 PQ↔FP16 线性链；
// SDR 自动旁路并保持直喂（HDR|NON_LINEAR|AUTO_EXPOSURE 由 FfxNonLinear 等独立控制）。
void set_use_pq_chain(bool use_chain);
// 交换链 HDR10 状态（2026-12-19）：原神 SDR 与 HDR10 的 pre-FSR2 颜色缓冲同为
// R10G10B10A2_TYPELESS，不能单凭输入格式触发 PQ↔FP16 链；改由 SetColorSpace1(G2084)
// 与 8-bit SDR 后缓冲重建事件通知。SDR 下 pq_linear_active 必须为 false，避免强制
// HIGH_DYNAMIC_RANGE 导致 OptiScaler/XeSS 在 SDR 下记录 IsHdr: true 并产生全角色拖影。
void set_swapchain_hdr(bool hdr10);
// fVelocityFactor（0.0-1.0）：FSR2 高亮像素时间稳定性因子（0 改善高亮边缘闪烁）。
void set_velocity_factor(float factor);
// 选择 ffxApi 版本（"2.3.4"/"3.1.5"/"4.1.1"，默认 "2.3.4"）。桥 load_config 时调用。
void set_sdk_version(const char *name);
// 2026-12-25（OSD FFX 模型/SDK 热切换）：
//   available_versions —— 当前已加载 FFX SDK 通过 GET_VERSIONS 枚举出的全部模型版本名；
//   loaded_sdk_path    —— 当前实际加载的 FFX SDK DLL 路径；
//   switch_sdk_version —— 运行期在同一 SDK 内热切换模型版本（销毁旧上下文，下帧自动重建）；
//   switch_sdk_dll     —— 运行期热切换 FFX SDK DLL（先校验导出与 GET_VERSIONS，失败自动保底旧 SDK）。
std::vector<std::string> available_versions();
std::wstring loaded_sdk_path();
// 2026-12-25（OSD 统一版本枚举）：探测指定 FFX DLL 支持的内部模型版本列表（is_framegen=false 查超分，true 查帧生成）。
std::vector<std::string> probe_sdk_versions(const wchar_t *dll_path, bool is_framegen = false);
bool switch_sdk_version(const char *version_name);
bool switch_sdk_dll(const wchar_t *dll_path, const char *preferred_version = nullptr);
// 2026-12-25（OSD 上采样耗时）：仅在 OSD/FPS 浮窗开启时启用 D3D12 时间戳查询，关闭态零开销。
void set_upscale_timing_enabled(bool enabled) noexcept;
void get_upscale_time_ms(float &latest_ms, float &avg_ms) noexcept;
// 适配器 LUID（诊断：验证 D3D11/D3D12 同适配器）。
void adapter_luids(std::uint64_t &d11_luid, std::uint64_t &d12_luid);
// OptiScaler-style DX11-on-12 capability probe result (does not imply that
// native game D3D11 resources can be wrapped in-place).
void interop_capabilities(bool &dx11on12, bool &gpu_only_transport);
// 原生 D3D11 纯 GPU 传输（自建 D3D12 设备 + NT 共享句柄纹理 +
// D3D11.4 共享 fence，不劫持游戏设备为 On12）。遵守该开关时后端在 dispatch 中
// 走 dispatch_gpu_shared（GPU 拷贝进共享纹理 → FFX12 → GPU 拷贝出），无 CPU staging。
void set_gpu_interop(bool enable);
// 真实状态：初始化成功且共享 fence/纹理就绪（供桥诊断日志与回退判断）。
bool gpu_interop_ready();
// AMD SDK 消息缓冲（fpMessage 回调捕获，诊断版本/功能启用）。
void get_sdk_messages(std::wstring &out);
// 与 OptiScaler 共存兼容——
// preload：注入早期（OptiScaler loader hook 前）装载 FFX 模块并缓存句柄。
// passthrough 机制已整体移除（实测会让 OptiScaler 丢失 FFX 输入识别）——
// 所有显卡统一桥直连；OptiScaler 共存时并行（各自独立链路，实测无冲突）。
void preload(const wchar_t *path);
// 诊断：后端输出共享纹理的 D3D11 侧（桥读回对比 CopyResource 是否生效）。
ID3D11Texture2D *debug_output_texture();
// 诊断：后端输入 color 共享纹理的 D3D11 侧（验证输入拷贝是否成功）。
ID3D11Texture2D *debug_color_texture();
// 诊断：后端 D3D12 中间纹理中央像素（readback 采集）：[0]=PQ解码输出, [1]=ffxDispatch输出,
// [2]=PQ编码输出, [3]=motion解码输出。每项 4 float (r,g,b,a)。
void debug_pixels(float out_pixels[16]);
// 诊断：D3D12 debug layer（info queue 消息捕获到 SDK 消息缓冲）。桥配置调用。
void set_debug_layer(bool enable);
// 实际输入/输出格式（DXGI_FORMAT 值，诊断用）。
void input_formats(std::uint32_t &color, std::uint32_t &depth, std::uint32_t &motion, std::uint32_t &output);
// 2026-12-23（超分后端 P0 契约校验）：最近一次 dispatch 的 FSR 4.1.2 dispatch.flags 与落地颜色格式。
std::uint32_t last_dispatch_flags();
void encoded_formats(std::uint32_t &color_enc, std::uint32_t &output_enc);
// 2026-12-23（超分 P1）：最近一次超分输入 MV 去量化状态（只读/仅诊断）。
bool upscale_mv_dequant_active();
const char *upscale_mv_dequant_src();
const char *upscale_mv_dequant_mode();
// 诊断：最近一次 dispatch 的 reset 标志 + 上下文重建累计次数。
void debug_state(bool &last_reset, std::uint64_t &ctx_recreates);
// 最近一次实际 ffxDispatch 的返回码。负哨兵值表示本次调用尚未到达 FFX dispatch
// （例如资源/上下文准备阶段已经失败）。仅用于 bridge 的结果日志。
int last_ffx_dispatch_return_code();
// 诊断（E1）：D3D12 自有输出纹理（PQ 编码结果，readback 采集）5 点原始像素。
// 用于区分"D3D12 链不渲染"（全 0）vs "写了共享纹理但 D3D11 不可见"（有内容）——
// P0-1 修复后输出经 readback → D3D11 UpdateSubresource 落地共享纹理。
void get_output_samples(std::uint32_t raw[5], std::uint32_t &w, std::uint32_t &h, bool &valid);

// 诊断（链中点二分）：motion_cvt（金丝雀）/ color_linear（PQ 解码）/ output_linear（ffxDispatch）
// 中央像素——定位 D3D12 链断点（执行 / 共享输入读 / 解码 / 派发 / 编码）。
struct ChainSampleData
{
    float motion_cvt[2] = {0, 0};
    float color_linear[3] = {0, 0, 0};
    float output_linear[3] = {0, 0, 0};
    std::uint32_t canary = 0; // 金丝雀中央原始值（0xFFC08040=cmdlist 执行+自有 UAV+readback 全通）
    std::uint32_t color_own = 0; // 自有输入颜色中央（非 0 = CPU 中转送达）
    float depth_own = 0.0f;      // 自有输入深度中央
    std::uint32_t motion_own = 0; // 自有输入运动中央
    bool valid = false;
};
void get_chain_samples(ChainSampleData &out);

// 每帧派发：拷贝输入 → D3D12 ffxDispatch(FSR2 2.3.4) → 拷贝输出。
// 内部懒创建共享纹理池与 FSR2 上下文（尺寸变化时重建）。
// instance_key：区分游戏多个 FFX_FSR2 实例（主渲染/UI 次渲染），每实例独立 context 防历史串流。
// 线程安全（内部互斥）。返回 true 表示后端消费了本帧（并已处理 overlay_token）；
// 返回 false 表示 fail-open 回退原生（调用方负责回放/处理未消费的 overlay_token）。
bool dispatch(const FrameInput &input, ID3D11DeviceContext *game_context, std::uint64_t instance_key = 0);

// 2026-12-18（NPC 名牌分流）：超分完成后的 OverlayRT 合成/丢弃回调（桥在 load_config 注册）。
//   composite_fn(ctx, output_tex, token) —— 在 output_target 已写完最终超分结果后，把 OverlayRT
//     以 Premultiplied Alpha 叠回 output_target 并归还槽位。
//   discard_fn(token) —— 异常路径（丢弃 pending）归还槽位。
using OverlayCompositeFn = void (*)(ID3D11DeviceContext *ctx, ID3D11Texture2D *output_tex, std::uint32_t token);
using OverlayDiscardFn = void (*)(std::uint32_t token);
void set_overlay_callbacks(OverlayCompositeFn composite_fn, OverlayDiscardFn discard_fn);

// 2026-12-25（FFX 帧生成独立 UI 通道）：在独立 UI 模式就绪且非超采样下采样时，
// 将名牌 OverlayRT 延后到 SwapChainProxy 的独立 UI RT（m_ui_rtv）合成，不再叠入 output_tex。
//   defer_fn() —— 无锁查询独立 UI 通道是否就绪（ready 时返回 true）；
//   stage_fn(token) —— 把 token 暂存给下一帧 HDR10 MRT / SDR UI 重定向消费（旧 token 自动丢弃）。
using OverlayDeferToFgUiFn = bool (*)();
using OverlayStageFgUiFn = void (*)(std::uint32_t token);
void set_overlay_fg_ui_callbacks(OverlayDeferToFgUiFn defer_fn,
                                 OverlayStageFgUiFn stage_fn);

// 异步交叠（async upscale）：dispatch 只提交 FFX（不等待），游戏继续渲染；
// Present 前调用 finish_pending 等待 FFX 完成并拷贝输出——FFX 与游戏后续
// GPU 工作并行，消除渲染线程每帧硬停（GPU 负载不满来源）。
//  - set_async_upscale(true)：dispatch 提交后立即返回（默认开启）
//  - set_async_upscale(false)：dispatch 内提交+等待+拷贝（旧同步行为，可回退）
void set_async_upscale(bool enable);
bool async_upscale_enabled();

// 2026-12-04（选项 B，FfxComputeQueue，2026-12-19 默认 1）：
// true = 使用 D3D12_COMMAND_LIST_TYPE_COMPUTE 队列执行 FFX12（创建失败或同步模式下自动回退 DIRECT）；
// false = 使用 D3D12_COMMAND_LIST_TYPE_DIRECT。
// RX 9070 XT E1 实测：4.1.2/3.1.6/2.3.4 在 COMPUTE 队列均 diff_pixels=0 且 D3D12 校验 0 错；
// 异步交叠（FfxAsyncUpscale=1）下与 D3D11 ROP/UI 负载并行有硬件 ACE 交叠收益（-0.13 ms/帧），
// 同步模式（FfxAsyncUpscale=0，含 RDNA2）由 init_locked 强制走 DIRECT。
void set_compute_queue(bool enable);
// 实际已建队列类型名（"compute" / "direct"），无锁只读（供启动横幅与日志上报）。
const char *queue_type_name();
// 2026-12-20（Phase 1：FbD3D12SwapChain 交换链代理）：外部 D3D12 交换链代理在同适配器
// 创建的 ID3D12Device，供 FfxBackend 直接复用（必须与游戏 D3D11 设备同一 LUID）；
// 传入 nullptr 取消外部设备。仅保存 AddRef 引用；实际采用在 init_locked 里按 LUID 校验。
void set_external_d3d12_device(ID3D12Device *device);

// ---- 输入颜色零拷贝（FfxZeroCopy，opt-in，默认 0）----
// 2026-11-28（Stage 1）：桥在 `ID3D11Device::CreateTexture2D` 钩子里给游戏自己创建的颜色
// 纹理注入 SHARED|SHARED_NTHANDLE(0x802)；后端在 dispatch 时用同一套 `open_shared_nt`
// 直接打开它给 D3D12 用，**跳过输入 CopyResource**。只做输入颜色这一条，输出照旧拷贝
// （输出侧有硬门/UAV 写，probe 判定 SKIP，不在本阶段范围内）。
// 实际可用还要求后端是 native、同步模式（异步交叠会让游戏在 FFX 真正读这张纹理之前
// 就渲染下一帧、覆写同一张纹理）、且 D3D12 设备/队列已就绪 —— 见 zero_copy_enabled()。
// set_zero_copy：桥在 load_config 调用一次；厂商门禁不支持时启动期再调一次 false。
// 两次都实际早于首个 dispatch；即便与 dispatch 并发也只写原子位，最坏一帧读到旧值。
// 仅 NVIDIA（0x10DE）与 AMD（0x1002）生效 —— 其它厂商与未识别厂商时本键等同 0（桥侧不注入）。
void set_zero_copy(bool enable);
// 当前是否**真正可用**（请求位 + native + 同步 + 设备/队列就绪）。
// ⚠️ 内部不取 g_mutex：调用方 dispatch_gpu_shared 已持有它，而它是 std::timed_mutex
// （非递归）—— 在这里再取会自锁。
bool zero_copy_enabled();
// 最近一次 dispatch 的输入零拷贝结果（供桥侧低频 ffx12_dispatch 行如实上报）：
//   last_in       1 = 本帧颜色输入真的走了零拷贝（未发 CopyResource）
//   last_in_cached 1 = 这一帧命中了缓存槽（0 = 新建/重开了共享句柄）
//   reason        短原因串："ok" / "off" / "not_shared" / "format" / "size" / "srv" / "open"
bool zero_copy_last_in();
bool zero_copy_last_in_cached();
const char *zero_copy_reason();
// 零拷贝「可注入」判据（启动期常量，无锁）：只看已落位的后端与异步模式，**不看设备/队列是否就绪**。
// 必须在 load_config 之后调用；且必须与厂商门禁串联 —— 设备创建钩子迟到安装时 g_backend 可能仍是初值
// Native，单用会把 ngx 误判成 native。backend_native/async_overlap 两个出参供日志如实打印。
// 2026-11-28（② 空注入修复）：为什么要这个判据 —— ngx 后端不建 D3D12、异步交叠必须每帧把输出拷回，
// 两种情况下注入的共享纹理后端**永不使用**，只白占 VRAM 与共享句柄。证据：桥的门禁行日志
// `zc_vendor_gate … inject=off reason=backend|async` 与后续 `ffx12_dispatch` 全程 `zc_in=0 zc_reason=off`；
// 修复前同一配置会打出一串 `zc_mark`（注入发生）却 `zc_in` 恒 0。
bool zero_copy_injectable(bool &backend_native, bool &async_overlap);
// 零拷贝请求位的当前真值（= ini 的 FfxZeroCopy，可能已被门禁关闭）。无锁。
bool zero_copy_requested();
// ---- 输出零拷贝（FfxZeroCopyOutput，opt-in，默认 0；**依赖 FfxZeroCopy=1**）----
// 2026-11-28（Stage 2）：桥在创建钩子里给**游戏自己的输出 RT**（23/TYPELESS、display 尺寸、
// bind 含 RT|SRV，实测 0xA8）注入 SHARED|SHARED_NTHANDLE(0x802)；**不改 BindFlags**（UAV 本来就有），
// 后端在 dispatch 时打开它、让 FFX 的 UAV 直接写进这张纹理，跳过每帧一次全分辨率 D3D11 CopyResource。
// 门禁继承输入侧：只有厂商门禁判 allow（NVIDIA/AMD + native + 同步）时桥才注入；判 deny 时桥会把
// set_zero_copy_output(false) 一并清掉 ⇒ 语义上本键只在 FfxZeroCopy=1 时才有意义。
// ⚠️ 后端侧实现**绝不取 g_mutex**：dispatch_gpu_shared 已持有它（std::timed_mutex 非递归，再取即自锁）。
void set_zero_copy_output(bool enable);
// 请求位当前真值（= ini 的 FfxZeroCopyOutput，可能已被门禁关闭）。无锁。
bool zero_copy_output_requested();
// 最近一次 dispatch 的输出零拷贝结果（供桥侧低频 ffx12_dispatch 行如实上报）：
//   last_out 1 = 本帧 FFX 的 UAV 直接写游戏输出纹理（未发输出 CopyResource）
//   reason    "ok"/"off"/"async"/"not_shared"/"format"/"size"/"desc"/"open"/"uav"
// 注：失败归因的次数不进本接口 —— 那条 zc_out_fallback 归因行由后端在判定处直接写
// （原因串只有后端知道），桥侧只需要读结果位，避免多一个「谁能读到谁」的跨 TU 约定。
bool zero_copy_last_out();
const char *zero_copy_reason_out();
// 完成挂起的异步 FFX（等 fence + 拷贝输出到 output_target）。无挂起时立即返回 true。
// 由桥在 Present 前调用；dispatch 入口也会先 finish 上一帧（防异常路径堆积）。
bool finish_pending();

// P2 诊断（**默认关**）：打开后把两类低频事件写进 SDK 消息（note 数量有上限，
// 避免把消息缓冲刷满）：
//   ① 每实例尺寸池重建（ensure_pool 走了重建路径）
//   ② FSR context 因 render/display 尺寸变化被销毁重建
// 意义：尺寸抖动（动态分辨率、UI 全屏切换等）会销毁 FFX context ⇒ 历史清零 +
// 下一帧 reset，表现为隔几秒一次的短暂画面变化。这条日志能直接证实/否定
// "闪烁来自尺寸抖动"这一机制，并给出准确频率。
void set_instance_diag(bool enable);

// 查询当前选择的后端版本名（"2.3.4"/"4.1.1"/...）——诊断用。
const char *selected_version_name();
// 实际匹配到的 provider 版本名（"4.1.1"/"4.0.2c"/"3.1.5" 等，含降级结果）。
const char *matched_version_name();

// 2026-12-20（Phase 2A）：向外部交换链代理导出本帧已共享的 Depth/MV 与相机/抖动参数，
// 避免 FfxBackend 对 D3D12SwapChainProxy 产生编译期强耦合。
struct FgSharedFrameExport
{
    ID3D12Resource *depth = nullptr;
    ID3D12Resource *motion_vectors = nullptr;
    // 2026-12-23（FFX FG 重塑）：直接由 D3D12 超分输出经垂直翻转写出，对齐 OptiFG 拖影修复方案。
    ID3D12Resource *hudless = nullptr;
    std::uint32_t depth_format = 0;    // DXGI_FORMAT
    std::uint32_t mv_format = 0;       // DXGI_FORMAT
    std::uint32_t hudless_format = 0;  // DXGI_FORMAT
    // 2026-12-23（MLFI 4.0.2 静态世界 MV 去量化）：一次性可观测标志与相机来源静态字面量，
    // 避免仅写入内存 g_sdk_notes 无法在 Dx11FsrBridge.log 中确认去量化是否生效。
    bool mv_dequant_active = false;
    const char *camera_src = "none";
    ID3D12Fence *fence = nullptr;
    std::uint64_t fence_value = 0;
    std::uint32_t render_w = 0;
    std::uint32_t render_h = 0;
    std::uint32_t display_w = 0;
    std::uint32_t display_h = 0;
    float jitter_x = 0.0f;
    float jitter_y = 0.0f;
    float motion_scale_x = 1.0f;
    float motion_scale_y = 1.0f;
    float frame_time_delta_ms = 16.67f;
    float camera_near = 0.25f;
    float camera_far = 6000.0f;
    float camera_fov_vertical = 0.785398f;
    float camera_position[3] { 0.0f, 0.0f, 0.0f };
    float camera_up[3] { 0.0f, 1.0f, 0.0f };
    float camera_right[3] { 1.0f, 0.0f, 0.0f };
    float camera_forward[3] { 0.0f, 0.0f, 1.0f };
    bool camera_pose_valid = false;
    bool reset = false;
};
using FgFrameExportFn = void (*)(const FgSharedFrameExport &frame);
void set_fg_frame_export_callback(FgFrameExportFn cb);
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
// 2026-12-26（FFX 超分 + NGX/OptiScaler DLSS-G 帧生成协同）：向 NgxDlssG 导出 FFX 池的
// D3D11 depth (R32_FLOAT) / motion (R16G16_FLOAT) 快照（snapshot_out 指向 ngx::DlssgPoolSnapshot）。
bool export_dlssg_pool_snapshot(void *snapshot_out);
#endif
} // namespace ffx
