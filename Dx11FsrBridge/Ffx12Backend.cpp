#include "Ffx12Backend.h"
#include "Ffx12ShaderSource.h"   // 两份 HLSL 正文（T-1 迁出；native 与 ngx 共用）
#include "NgxBackend.h"          // ngx::dispatch / ngx::should_release_all（T-6 分流点）
#include "OptiScalerTimeBridge.h"
#include "PerfProbe.h"

#include <Windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <d3d11_1.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3d11on12.h>
#include <d3dcompiler.h>
#include <d3dx12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "ffx_api.h"
#include "ffx_upscale.h"
#include "dx12/ffx_api_dx12.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <array>
#include <cstdarg>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <chrono>
#include <mutex>
#include <string>
#include <vector>

using namespace Microsoft::WRL;

namespace ffx12
{
namespace
{

std::atomic_bool g_active { false };
// timed_mutex：shutdown() 必须带超时取锁 —— dispatch() 全程持此锁且中间会阻塞在
// GPU fence 等待上，无限等待会让进程永久挂死在退出路径（见 shutdown() 注释）。
std::timed_mutex g_mutex;
std::wstring g_sdk_path;
// 实际装载的 SDK 路径（与 g_sdk_path 区分——g_sdk_path 会被路由覆盖，
// 而句柄可能来自 preload 的旧路径；装载路径不一致时必须释放重载，否则版本列表错配）。
std::wstring g_sdk_loaded_path;
// preload 候选缓存（提前装载防 OptiScaler LoadLibrary hook 劫持——
// 实测 402c 文件名同样被劫持 err=18）。init_locked 按最终路径从缓存取句柄，不再走 LoadLibrary。
struct PreloadEntry
{
    std::wstring path;
    HMODULE module;
};
std::vector<PreloadEntry> g_preloaded;

// 进程退出标志：由 DllMain(DLL_PROCESS_DETACH, lpReserved != nullptr) 置位。
// 进程终止时**禁止** FreeLibrary：那时已持有 loader lock，释放模块会死锁/崩溃
// （Windows 明确不建议在 DllMain 里调用 FreeLibrary）。此时把句柄交给 OS 回收即可。
std::atomic<bool> g_process_exiting { false };

// 停机已开始标志：由 shutdown() 在取到 g_mutex 之前置位。
// dispatch() 入口检查它并立即返回——避免 atexit 里的 shutdown 正在释放 D3D12 资源时，
// 仍有渲染线程进来并发使用这些资源（atexit 执行时机不保证所有线程都已退出）。
std::atomic<bool> g_shutting_down { false };

ComPtr<ID3D11Device> g_d11dev;
ComPtr<ID3D11On12Device2> g_on12dev;
ComPtr<ID3D12Device> g_d12dev;
ComPtr<ID3D12CommandQueue> g_queue;
ComPtr<ID3D12CommandAllocator> g_allocator;
ComPtr<ID3D12GraphicsCommandList> g_cmdlist;
ComPtr<ID3D12Fence> g_fence;
HANDLE g_fence_event = nullptr;
UINT64 g_fence_value = 0;
bool g_dx11on12_available = false;
bool g_gpu_only_transport_available = false;
bool g_uses_on12_queue = false;   // 恒 false：On12 引导路径已移除（保留供 interop 上报）

// 异步交叠（async upscale）：
//   true（默认）= dispatch 只提交 FFX（不等待），Present 前 finish_pending
//                  等待并拷贝输出——FFX 与游戏后续 GPU 工作并行（跨帧交叠）
//   false        = dispatch 内提交+等待+拷贝（同步，输出目标始终与 Present 一致）
// 注意：异步要求输出目标在 dispatch 与 Present 之间不变。AMD RDNA2（RX 6000 系）
// 在游戏 HDR 渲染下输出目标逐帧双缓冲交替，会与单槽 pending 错位（黑屏与正常
// 画面交替）——安装器/芙芙启动器按显卡写入 ini Ffx12AsyncUpscale=0（RDNA2）或
// =1（其他显卡）；此处缺省值为非 RDNA2 的默认。
bool g_async_upscale = true;
// 2026-12-18（NPC 名牌分流）：超分输出写完后的 OverlayRT 合成/归还回调（桥注册）。
OverlayCompositeFn g_overlay_composite_fn = nullptr;
OverlayDiscardFn g_overlay_discard_fn = nullptr;
// 2026-12-04（Ffx12ComputeQueue，2026-12-19 默认开启）：请求使用 D3D12_COMMAND_LIST_TYPE_COMPUTE。
// 仅在异步交叠（g_async_upscale）下启用（同步模式无交叠且 COMPUTE 单次略慢 ~70 us ⇒ 自动退回 DIRECT）；
// 安装器/启动器按显卡写入 ini（RDNA2=0、其余=1）；实际落位类型写入 g_queue_type_name（失败自动回退 "direct"）。
std::atomic_bool g_compute_queue { true };
std::atomic<const char *> g_queue_type_name { "direct" };

// ---- 输入颜色零拷贝（Ffx12ZeroCopy，opt-in，默认 0）----
// 2026-11-28（Stage 1）：桥在 CreateTexture2D 钩子里给游戏颜色纹理注入
// SHARED|SHARED_NTHANDLE(0x802)，这里在 dispatch 时直接打开、跳过输入 CopyResource。
// g_zero_copy 只是"配置请求位"；能否用还要看后端/模式/设备（见 zero_copy_enabled()）。
std::atomic_bool g_zero_copy { false };
// 最近一次 dispatch 的输入零拷贝结果：由 dispatch_gpu_shared 每次写入、桥的低频日志读取
// （与 dispatch 不同线程读取，用 atomic；字符串只存静态字面量，指针永不悬空）。
std::atomic_bool g_zc_last_in { false };
std::atomic_bool g_zc_last_in_cached { false };
std::atomic<const char *> g_zc_reason { "off" };
// ---- 输出零拷贝（Ffx12ZeroCopyOutput，opt-in，默认 0；依赖 Ffx12ZeroCopy=1）----
// 2026-11-28（Stage 2）：桥给游戏自己的输出 RT（23/TYPELESS display 尺寸）注入
// SHARED|SHARED_NTHANDLE(0x802)，这里在 dispatch 时打开并让 FFX 的 UAV 直接写它，
// 跳过每帧一次 display 分辨率的 D3D11 CopyResource。g_zero_copy_output 只是配置请求位，
// 真正能不能用还要看门禁/同步/设备就绪（见 zc_output_resolve）。
std::atomic_bool g_zero_copy_output { false };
std::atomic_bool g_zc_last_out { false };
std::atomic<const char *> g_zc_out_reason { "off" };
std::atomic_uint32_t g_zc_out_failures { 0 }; // 累计「请求了但本帧未命中」次数（日志口径）
// 挂起的异步 FFX：P2 起 pending 槽**按实例**存放（见 InstanceRes::pending*）——
// 原先的全局单槽会让甲实例的提交被乙实例的 dispatch 顺手落地，两路输出互相借道，
// 而且 Present 前只能收一个实例。仍仅 g_async_upscale 时使用；由 dispatch（提交）、
// finish_instance（同实例完成）、finish_pending（Present 前收全部实例）串行访问，
// 受 g_mutex 保护（见 dispatch 入口）。

// The CPU bridge owns one command list and therefore must wait before each
// reuse.  The On12 path returns resources to the translation layer with a
// fence, so it uses a small ring instead: CPU never waits unless it laps the
// GPU by all ring entries.
struct On12CommandSlot
{
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    UINT64 fence_value = 0;
};
std::array<On12CommandSlot, 3> g_on12_command_slots {};
std::uint32_t g_on12_command_slot_cursor = 0;
std::atomic_uint64_t g_on12_direct_dispatch_count { 0 };

// 每帧耗时统计（2026-12-04：仅诊断构建编译，发布构建消除每帧 ~13 次 QPC 与 10 次原子累加）
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
struct FrameTimingStats
{
    std::atomic_uint64_t prep_wait_us { 0 };
    std::atomic_uint64_t prep_cs_us { 0 };
    std::atomic_uint64_t prep_flush_us { 0 };
    std::atomic_uint64_t prep_us { 0 };
    std::atomic_uint64_t signal_us { 0 };
    std::atomic_uint64_t wait12_us { 0 };
    std::atomic_uint64_t submit_us { 0 };
    std::atomic_uint64_t wait_us { 0 };
    std::atomic_uint64_t copy_us { 0 };
    std::atomic_uint64_t total_us { 0 };
    std::atomic_uint32_t frames { 0 };
};
FrameTimingStats g_timing {};

static std::uint64_t qpc_us()
{
    static const LONGLONG freq = []() {
        LARGE_INTEGER f {};
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    LARGE_INTEGER c {};
    QueryPerformanceCounter(&c);
    return freq ? static_cast<std::uint64_t>(static_cast<double>(c.QuadPart) * 1000000.0 / static_cast<double>(freq)) : 0;
}
#endif

// ffx-api runtime entry points.  Keeping the module loaded for the lifetime of
// every context is required because the provider owns the temporal history.
HMODULE g_sdk_module = nullptr;
struct RuntimeFns
{
    PfnFfxCreateContext create = nullptr;
    PfnFfxDestroyContext destroy = nullptr;
    PfnFfxDispatch dispatch = nullptr;
    PfnFfxQuery query = nullptr;
    PfnFfxConfigure configure = nullptr;
};
RuntimeFns g_runtime {};
std::uint64_t g_sdk_version_id = 0;

// 共享纹理（D3D11 侧 NT 共享句柄；D3D12 侧 OpenSharedHandle）。
// P2 起**每实例一份**（原先三张全局单份 + 深度/运动/reactive 单份）。
struct SharedTex
{
    ComPtr<ID3D11Texture2D> d11;
    ComPtr<ID3D12Resource> d12;
    HANDLE handle = nullptr;
    std::uint32_t w = 0, h = 0;
};

// 输入颜色零拷贝缓存槽（2026-11-28，Stage 1）。
// src 持引用有两个作用：① 作为缓存键（按指针判等）；② 防止游戏释放该纹理后地址被复用
// —— 没有这条引用时"指针相等"不再等于"同一对象"，会拿旧的 D3D12 打开结果去读新纹理。
struct ZcInput
{
    ComPtr<ID3D11Texture2D> src; // 游戏创建的颜色纹理（被 dispatch 读取的那张）
    SharedTex tex;               // 同一纹理的 D3D12 打开结果（tex.d11 与 src 同对象）
    std::uint64_t tick = 0;      // LRU：最近一次被 dispatch 使用的序号
};

// 输出零拷贝缓存槽（2026-11-28，Stage 2）。结构与 ZcInput 同构，方向相反：
// src = 游戏的**输出** RT（FFX 的 UAV 直接写它），tex = 同一纹理的 D3D12 打开结果。
// src 持引用同样有两个作用：① 缓存键（按指针判等）；② 防游戏释放后地址复用 ——
// 否则会拿旧的 D3D12 打开结果去写一张新的、语义完全不同的纹理（画面错乱且无报错）。
struct ZcOutput
{
    ComPtr<ID3D11Texture2D> src;
    SharedTex tex;
    std::uint64_t tick = 0;
};

// P2：每个 ffxContext（= 每个 instance_key）独占一整套 GPU 互操作资源。
//
// 为什么必须拆（M4，P1 已实机确证）：游戏同时驱动多个 FSR2 上下文时（双相机/画中画），
// 本后端的互操作资源此前是**进程内全局单份**，两条流水线交替复用它 ⇒ 交付画面里混进
// 另一路视角的内容（跟随角色剪影的半透明覆盖层）。P1 把并存改成"只接管一个"后该问题
// 消失，反证根因就在这份共享层，而不是 provider 内部。
//
// 因此这里把原全局单份逐项落到实例上：
//   · 6 张共享纹理 + 各自的 UAV/SRV（颜色/原始运动/深度/解码运动/reactive/输出）；
//   · 尺寸池判等键（rw/rh/dw/dh —— 甲实例改尺寸不再重建乙实例的纹理）；
//   · 调用方 game_context 与 ctx4（★ 写入用调用方 context，Signal/Wait 也必须用**同一个**，
//     否则 D3D12 会在输入拷贝尚未提交时就等到 v1，读到上一实例留在共享纹理里的旧帧）；
//   · b0 常数缓冲（depth 提取与 motion 解码共用 b0.x，全局一份会让两实例互相刷值）；
//   · 单槽 pending（异步交叠）。
// fence 仍是全局单条：它是"全局单调时间线"，只要 Signal 严格递增、Wait 指向已/将产生的
// 值，多实例交替 Signal 同一 fence 的等待语义依然成立（协议见 dispatch_gpu_shared 注释）。
struct DirectOutUav
{
    ComPtr<ID3D11Texture2D> src;
    ComPtr<ID3D11UnorderedAccessView> uav;
    std::uint64_t tick = 0;
};

struct InstanceRes
{
    // ---- 共享纹理：render 尺寸 4 张 + display 尺寸输出 1 张 ----
    // 2026-12-04：移除只建不用的 tex_motion（解码 CS 直接读游戏 motion SRV）。
    SharedTex tex_color;            // 游戏颜色（同格式；D3D11 CopyResource 写入）
    SharedTex tex_depth_share;      // R32_FLOAT 深度提取输出（D3D11 CS 写 → D3D12 直读）
    SharedTex tex_motion_cvt_share; // R16G16_FLOAT 运动解码输出（同上）
    SharedTex tex_reactive_share;   // R8_UNORM reactive（motion B 通道，同 CS 的 u2）
    SharedTex tex_output;           // display 尺寸；FFX UAV 输出 → D3D11 CopyResource 回游戏
    // 这套池的尺寸 = **按实例的判等键**（甲实例改尺寸不得重建乙实例的纹理）
    std::uint32_t rw = 0, rh = 0, dw = 0, dh = 0;
    // ---- 视图（生命周期跟随上面的纹理）----
    ComPtr<ID3D11UnorderedAccessView> depth_share_uav;
    ComPtr<ID3D11UnorderedAccessView> motion_cvt_share_uav;
    ComPtr<ID3D11UnorderedAccessView> reactive_share_uav;
    ComPtr<ID3D11ShaderResourceView> depth_src_srv;  // 游戏深度 SRV（按纹理缓存）
    ComPtr<ID3D11ShaderResourceView> stencil_src_srv; // 同深度纹理的 stencil SRV（可选，供过滤 reactive）
    ID3D11Texture2D *depth_src_last = nullptr;
    // ---- PQ ↔ FP16 线性 HDR 链（Ffx12PqChain=1 且 R10G10B10A2 生效时）----
    bool pq_linear_active = false;
    // 2026-12-19（超采样 1:1 AA）：FFX 上采样输出尺寸 = max(render, display)。
    // render > display（如 2K 1.5 的 3840x2160 -> 2560x1440）时超分器按 render -> render
    // (1.00x) 派发，输出后再由 D3D11 CS 下采样到 display 尺寸；等尺寸时 uw=dw、uh=dh。
    std::uint32_t uw = 0, uh = 0;
    bool downsample_needed = false;
    ComPtr<ID3D11ShaderResourceView> color_src_srv;
    ID3D11Texture2D *color_src_last = nullptr;
    UINT color_src_w = 0, color_src_h = 0;
    ComPtr<ID3D11UnorderedAccessView> color_share_uav;
    ComPtr<ID3D11ShaderResourceView> output_linear_srv;
    ComPtr<ID3D11Texture2D> tex_output_pq_d11;
    ComPtr<ID3D11UnorderedAccessView> output_pq_uav;
    // 2026-12-19（优化 A）：游戏输出纹理直写 typed UAV 缓存（4 槽，LRU by tick）。
    // 命中时 finalize_output_d11 直接写入 output_target 跳过末尾 4K CopyResource，
    // 且正常路径不再预分配 tex_output_pq_d11（每实例省 ~33 MB 显存）。
    std::array<DirectOutUav, 4> direct_out_uavs;
    std::uint64_t direct_out_tick = 0;
    bool direct_out_logged = false;
    bool merged_pq_logged = false;
    // 两条输入纹理的尺寸（建视图时记下；0 = 未知）。
    // 合并派发要求两者同尺寸：合并不是"两个 Load 各自越界读 0"，而是共用同一个 id.xy，
    // 尺寸一致时结果与两次派发逐像素相同，不一致时小的一侧会被大的一侧拖着读别处。
    UINT depth_src_w = 0, depth_src_h = 0;
    ComPtr<ID3D11ShaderResourceView> motion_src_srv; // 游戏 motion SRV（按纹理缓存）
    ID3D11Texture2D *motion_src_last = nullptr;
    UINT motion_src_w = 0, motion_src_h = 0;
    // ---- b0 常数缓冲（2026-12-04，OPEN-ISSUES §16）：depth 提取与独立 motion 各独占一份 16 B 缓冲 ----
    // 为什么不能共用 motion_cb：两条路径的"已上传值"缓存各自独立，共用同一缓冲时只要
    // g_depth_scale != g_motion_flip，第 2 帧先跑的 depth 提取判"depth 没变"跳过上传，
    // 就会读到上一帧 motion 写进 b0.x 的 g_motion_flip（例如 -1 ⇒ 深度整体取负）。
    // NaN 哨兵保证首帧必定上传一次，之后值未变零上传。
    ComPtr<ID3D11Buffer> depth_cb;
    float cb_uploaded_depth = std::numeric_limits<float>::quiet_NaN();
    ComPtr<ID3D11Buffer> motion_cb;
    float cb_uploaded_flip = std::numeric_limits<float>::quiet_NaN();
    // ---- 合并变体的 b0（2026-11-27）：{g_depth_scale, g_flip, 0, 0} ----
    // 为什么不与上面的 motion_cb 共用：两条路径的"已上传值"缓存会互相失配 —— 合并路径
    // 写的是 {depth, flip}，而独立 motion 路径把 flip 放在 b0.x；共用同一缓冲时，合并路径
    // 刚写完、独立 motion 路径判"flip 没变"就跳过上传 ⇒ 它读到的 b0.x 是 depth_scale。
    // 多 16 B 缓冲，比"两条路径互相置 NaN 失效"那种耦合安全（后者任一处漏置就是静默错值）。
    ComPtr<ID3D11Buffer> merged_cb;
    float merged_cb_uploaded_depth = std::numeric_limits<float>::quiet_NaN();
    float merged_cb_uploaded_flip = std::numeric_limits<float>::quiet_NaN();
    // ---- 输出落地格式（UAV 不能用 TYPELESS；按本实例的输出纹理定）----
    DXGI_FORMAT output_enc_format = DXGI_FORMAT_R8G8B8A8_UNORM;
    // ---- 本实例最近一次输入格式（供诊断如实上报，避免全局镜像互相覆盖）----
    DXGI_FORMAT in_color_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    DXGI_FORMAT in_depth_fmt = DXGI_FORMAT_R32_FLOAT;
    DXGI_FORMAT in_motion_fmt = DXGI_FORMAT_R16G16_FLOAT;
    DXGI_FORMAT in_transparency_fmt = DXGI_FORMAT_R8_UNORM;
    DXGI_FORMAT in_output_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    // ---- ★ P2a：调用方 context（每个实例记住**自己的**那一个）----
    // ctx_src 持引用：既保证"同一对象"判等可靠（否则对象释放后地址可能被复用，会把
    // 新 context 误判成旧的、继续拿已失效的 ctx4 去 Signal），也让 ctx4 永远来自同一对象。
    ComPtr<ID3D11DeviceContext> ctx_src;
    ComPtr<ID3D11DeviceContext4> game_ctx4;
    // 2026-12-04（去重复跨 API Wait）：记录当前 game_ctx4 最近一次已 Wait 成功的共享 fence 值。
    // 同步出口与异步 finish_instance 都会 Wait(v2)，下一帧入口的 Wait(g_shared_fence_value)
    // 若值相同即可跳过；换 context 或释放实例资源时必须归零。
    UINT64 last_waited_fence = 0;
    // ---- 单槽 pending（异步交叠；每实例一份）----
    bool pending = false;
    UINT64 pending_v2 = 0;
    ComPtr<ID3D11Texture2D> pending_output_target;
    ComPtr<ID3D11DeviceContext> pending_context; // 提交时的游戏 context（AddRef）
    // ---- ★ P2：该实例的调用方 context 属于**另一个 D3D11 设备**（已知不可用）----
    // 本后端的共享纹理都建在 g_d11dev（首次 init 的那个设备）上；跨设备时
    // CreateShaderResourceView / CopyResource 会静默失败（D3D11 不报错），结果是垃圾
    // 或旧内容 —— 这是"另一路画面混进来"的另一种成因。这种实例一律 fail-open 放行游戏
    // 原生上采样（= P1 的安全回退语义），并只留一次明确日志（避免每帧刷屏）。
    bool ctx_wrong_device = false;
    // ---- 2026-11-28：输入颜色零拷贝缓存（2 槽，按 ID3D11Texture2D* 判等，LRU by tick）----
    // 为什么 2 槽：游戏同一实例的颜色纹理可能双缓冲交替（两张 RT 轮换），1 槽会每帧
    // 重开共享句柄（CreateSharedHandle+OpenSharedHandle 是昂贵的 CPU 路径）；4 槽又会让
    // 本实例白持更多游戏纹理引用（render 尺寸每张约 33MB@4K）且淘汰窗口过大。
    std::array<ZcInput, 2> zc_inputs;
    std::uint64_t zc_tick = 0;
    // ---- 2026-11-28 Stage 2：输出零拷贝缓存（4 槽，按 ID3D11Texture2D* 判等，LRU by tick）----
    // 为什么 4 槽（比输入侧多）：实测每实例输出是 2 张双缓冲交替，**场景切换会换一对** ⇒
    // 观测窗口内出现过 4 个不同指针；2 槽会在每次切换后重开句柄（CreateSharedHandle 是昂贵 CPU 路径）。
    std::array<ZcOutput, 4> zc_outputs;
    std::uint64_t zc_out_tick = 0;
    // 2026-12-18（NPC 名牌分流）：异步交叠模式下随输出一起挂起的 overlay 槽位 token。
    std::uint32_t pending_overlay_token = 0;
};

// 每实例独立 FSR context（全部实例接管，防历史串流污染）
struct SdkContext
{
    ffxContext ctx = nullptr;
    bool created = false;
    std::uint64_t key = 0;
    std::uint32_t rw = 0, rh = 0, dw = 0, dh = 0; // **context 创建尺寸**（决定 maxRenderSize）
    bool pq_linear_ctx = false; // 创建 context 时是否启用了 PQ↔FP16 链（切换时须重建 context）
    bool first = true;
    std::uint64_t last_use = 0;
    InstanceRes res; // P2：该实例独占的 GPU 互操作资源（尺寸池判等键在 res.rw/rh/dw/dh）
};
std::vector<SdkContext> g_sdk_ctxs;

// 前向声明：这两个 helper 要用到下方才声明的全局（g_d11dev / g_shared_fence11 / 诊断镜像），
// 但实例槽位的 LRU 驱逐路径（ctx_for_key）必须先落地挂起帧、再整套释放该实例的资源。
void release_instance_res(SdkContext &sc);
bool finish_instance(SdkContext &sc);
// 输入颜色零拷贝缓存释放（定义在 release_instance_res 之前；ensure_pool 的重建路径
// 需要显式调用它，故此处提前声明）。
void release_zc_inputs(InstanceRes &r);
// 输出零拷贝缓存释放（2026-11-28 Stage 2；理由同上：ensure_pool 重建路径要先放掉
// 旧的游戏输出纹理引用，否则尺寸切换后 4 个槽会一直钉住已作废的 display 尺寸纹理）。
void release_zc_outputs(InstanceRes &r);
std::string g_version_name = "ffx12";
// 实际匹配到的 provider 版本名（如 "4.1.1"/"4.0.2c"/"3.1.5"）——日志如实上报。
std::string g_sdk_matched_name = "?";
// 版本判定简化为大版本前缀（"2."/"3."/"4."），SDK 更新（4.1.1→4.2.x 等）免适配。
std::string g_sdk_version_prefix = "2.";
std::uint64_t g_d11_luid = 0;  // D3D11 适配器 LUID（诊断）
std::uint64_t g_d12_luid = 0;  // D3D12 适配器 LUID（诊断）
float g_velocity_factor = 1.0f; // FSR2 高亮像素时间稳定性（0 改善高亮边缘闪烁）

// ---- AMD SDK 消息回调（fpMessage）----
std::wstring g_sdk_messages;
std::mutex g_sdk_msg_mutex;

// ---- 管线诊断：中间纹理中央像素（readback 采集）----
// 正式版（RELEASE_RUNTIME）不编译诊断链：canary/chain readback/debug pixels/
// dump frames/output mark/decode test/debug layer 全部移除。
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
struct DebugPixel
{
    float v[4] = {0, 0, 0, 0};
};
DebugPixel g_debug_pixels[4]; // 0=PQ解码(color_linear) 1=ffxDispatch(output_linear) 2=PQ编码(输出共享) 3=motion解码(motion_cvt)
std::mutex g_debug_px_mutex;
bool g_debug_layer = false;           // D3D12 debug layer + info queue
std::uint32_t g_dump_frames = 0;      // 2026-08-25：dump 前 N 帧 FSR4 输出（诊断边缘抖动）
ComPtr<ID3D12InfoQueue> g_info_queue;
#endif
std::atomic_uint64_t g_dispatch_counter { 0 };
void sdk_message_cb(std::uint32_t type, const wchar_t *message)
{
    if (message == nullptr)
        return;
    try
    {
        std::lock_guard lock(g_sdk_msg_mutex);
        if (g_sdk_messages.size() < 8192)
        {
            if (!g_sdk_messages.empty())
                g_sdk_messages += L" | ";
            g_sdk_messages += (type == FFX_API_MESSAGE_TYPE_ERROR ? L"[ERR] " :
                               type == FFX_API_MESSAGE_TYPE_WARNING ? L"[WARN] " : L"[INFO] ");
            g_sdk_messages += message;
        }
    }
    catch (...)
    {
    }
}

// 遗留共享纹理 + P2 诊断镜像（见上）
SharedTex g_tex_depth; // 遗留：legacy SHARED 深度（live 路径无写入点，保留以免动旧释放路径）
// P2：原先的 g_tex_color/g_tex_motion/g_tex_output 全局单份已搬进 SdkContext::res。
// 下面两个是**诊断镜像**（debug_output_texture / debug_color_texture 用），指向"最近一次
// 派发"那个实例的纹理；持引用，避免实例被 LRU 驱逐后留下悬空指针。
ComPtr<ID3D11Texture2D> g_mirror_color_tex;
ComPtr<ID3D11Texture2D> g_mirror_output_tex;
// 尺寸与输入格式的全局镜像 = "最近一次 dispatch 的实例"。真实值在 InstanceRes 上按实例保存
// （池判等键在 res.rw/rh/dw/dh）——这里只为既有诊断/dead path 保留一份可读值。
std::uint32_t g_render_w = 0, g_render_h = 0;
std::uint32_t g_display_w = 0, g_display_h = 0;
bool g_last_reset = false;
std::uint64_t g_ctx_recreates = 0;
constexpr int kFfxDispatchNotReached = -2147483647;
std::atomic_int g_last_ffx_dispatch_rc { kFfxDispatchNotReached };

// 2026-12-19（接入 OptiScaler Upscaler Time）：原神交换链为 DX11，OptiScaler 的
// LocalPresent 只读 UpscalerTimeDx11 而不会读 UpscalerTimeDx12，导致 Ffx12Backend
// 在 D3D12 队列上录下的 GPU 时间戳从未落入 State::upscaleTimes。
// 以下状态均在 g_mutex 内读写，无额外锁；探测失败/无 OptiScaler 时为 nullptr 空转。
bool g_optiscaler_time_probed = false;
optiscaler_time::ReadUpscalingTimeFn g_optiscaler_read_time = nullptr;
bool g_optiscaler_time_seh_tripped = false;
UINT64 g_optiscaler_time_submitted_fence = 0;
UINT64 g_optiscaler_time_read_fence = 0;

void reset_optiscaler_time_state()
{
    g_optiscaler_time_probed = false;
    g_optiscaler_read_time = nullptr;
    g_optiscaler_time_seh_tripped = false;
    g_optiscaler_time_submitted_fence = 0;
    g_optiscaler_time_read_fence = 0;
}

void ensure_optiscaler_time_probed();
DXGI_FORMAT g_input_color_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
DXGI_FORMAT g_input_depth_fmt = DXGI_FORMAT_R32_FLOAT;
DXGI_FORMAT g_input_motion_fmt = DXGI_FORMAT_R16G16_FLOAT;
DXGI_FORMAT g_input_transparency_fmt = DXGI_FORMAT_R8_UNORM;
DXGI_FORMAT g_input_output_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;

// ---- ：原生 D3D11 纯 GPU 传输（NT 共享句柄 + D3D11.4 共享 fence）----
// 设计依据（推翻 2026-08-24"legacy 共享纹理在 D3D12 读为 0"结论）：
//   D3D11_RESOURCE_MISC_SHARED（legacy 共享面）句柄 D3D12 无法正确打开 → 读零；
//   正确机制 = D3D11_RESOURCE_MISC_SHARED_NTHANDLE + IDXGIResource1::CreateSharedHandle
//   + ID3D12Device::OpenSharedHandle + D3D11.4 ID3D11Fence 共享同步。
//   GpuInteropProbe 在本机（RX 9070 XT，LUID 0x123A3，游戏同适配器）已字节级验证：
//   R8G8B8A8/R10G10B10A2_TYPELESS/R16G16_FLOAT/R32_FLOAT 双向 GPU 流转全 PASS；
//   D3D12→D3D11 直接导入不支持（生产不需要）。OptiScaler/D3DSharingTests 佐证
//   D3D11→D3D12 方向为跨 API 共享的普遍可行方向。
bool g_gpu_interop = false;        // 配置请求
bool g_gpu_interop_ready = false;  // 初始化成功（D3D11.4 + 共享 fence + CS 编译）
ComPtr<ID3D11Device5> g_d11_5;
// ★ P2a：g_game_ctx4（原先全局唯一、只在首次 dispatch 时 QI 一次）已搬进 InstanceRes。
// 意义：写入走调用方传入的 game_context，而 Signal/Wait 必须落在**同一个** context 上；
// 全局缓存会把"第二个实例的 context"错当成第一个，Signal 插进别人的命令流 ⇒ D3D12 在
// 输入拷贝尚未提交时就等到 v1，读到上一实例留在共享纹理里的旧帧。
ComPtr<ID3D12Fence> g_shared_fence;       // 共享 fence（D3D12 创建）
ComPtr<ID3D11Fence> g_shared_fence11;     // 同一 fence 的 D3D11 视图
HANDLE g_shared_fence_handle = nullptr;
// 共享 fence 值：**全局单条时间线**（P2 刻意不改）。理由见 dispatch_gpu_shared 的协议注释：
// 全程由 g_mutex 串行 + 每次 Signal 严格 +1 ⇒ 多实例交替 Signal 时每个 Wait(v) 仍指向
// "该 v 由正确的生产者产生"，等待语义成立。
std::uint64_t g_shared_fence_value = 0;   // 单调（D3D11/D3D12 共用）
// 深度提取：游戏 R32G8X24_TYPELESS 不可共享 → D3D11 CS 提取到共享 R32_FLOAT（FFX 期望格式）
// P2：深度/运动/reactive 三张共享纹理、其 UAV/SRV、b0 常数缓冲均已搬进 InstanceRes。
ComPtr<ID3D11ComputeShader> g_depth_extract_cs;
// D3D11 侧 motion 解码（金丝雀证实原 D3D12 decode pass 从不写 cvt）
ComPtr<ID3D11ComputeShader> g_motion_decode_cs;   // D3D11 decode compute
ComPtr<ID3D11ComputeShader> g_motion_decode_dz_cs; // 静止死区变体
ComPtr<ID3D11ComputeShader> g_motion_raw_cs;       // 不解码变体（Ffx12MotionDecode=0 时选用）
// 合并变体（2026-11-27）：深度提取 + motion 默认解码一次派发（省 1 次 Dispatch 与一半状态切换）。
// 2026-12-04：新增无 reactive 的 2-UAV 变体（默认 Fsr2UseReactiveMask=0 时选用，省整图 UAV 写）。
// 两者均为空时每帧自动退回上面两条独立派发 —— 它们都是可选优化，不是必需资源。
ComPtr<ID3D11ComputeShader> g_depth_motion_cs;
ComPtr<ID3D11ComputeShader> g_depth_motion_no_reactive_cs;
// 2026-12-19：stencil 过滤 reactive 变体（仅保留 (st & 4)==0 的无深度半透明层 reactive）。
ComPtr<ID3D11ComputeShader> g_depth_motion_stencil_reactive_cs;
// 2026-12-19（优化 A）：带 PQ 解码的合并变体（t3=in_pq / u3=out_lin，同尺寸时与 depth+motion 合并为一次派发）。
ComPtr<ID3D11ComputeShader> g_depth_motion_no_reactive_pq_cs;
ComPtr<ID3D11ComputeShader> g_depth_motion_stencil_reactive_pq_cs;
// ST.2084 PQ ↔ 线性 HDR FP16 编解码 CS（Ffx12PqChain=1 且输入/输出为 R10G10B10A2 时使用）。
ComPtr<ID3D11ComputeShader> g_pq_decode_cs;
ComPtr<ID3D11ComputeShader> g_pq_encode_cs;
// 2026-12-19（超采样 1:1 AA）：Lanczos2 下采样 CS（SDR 通用与 HDR 线性+PQ 编码两变体）。
ComPtr<ID3D11ComputeShader> g_downsample_cs;
ComPtr<ID3D11ComputeShader> g_downsample_pq_encode_cs;
bool g_motion_deadzone = false;                  // =true 用死区变体（微小 motion 归零）
// P2 诊断（**默认关**，由桥的 Ffx12SingleInstanceDiag 打开）：池重建 / context 重建留痕。
// 上限 32 条：g_sdk_messages 是 8192 字符的累积缓冲，不设上限会把其它消息挤掉。
bool g_instance_diag = false;
std::atomic_uint32_t g_instance_diag_notes { 0 };
bool instance_diag_note_allowed()
{
    return g_instance_diag &&
        g_instance_diag_notes.fetch_add(1, std::memory_order_relaxed) < 32;
}

// 运行期配置（桥 load_config 时设置；启动后固定）
bool g_depth_inverted = true;   // 游戏深度逆方向（0=far）—— 2026-08-23 采样验证
bool g_decode_motion = true;    // 游戏 motion 为 R10G10B10A2 平方编码
std::uint32_t g_create_flags = 0; // 实际创建 flags（日志按真值输出，勿硬编码）
float g_motion_flip = 1.0f;     // XeSS/DLSS 定向——motion 方向翻转（默认 +1 = FSR 方向）
float g_depth_scale = 1.0f;     // XeSS/DLSS 定向——depth 值域归一化（XeSS 期望 [0,1]）
// b0 常数缓冲（g_motion_cb）与其"已上传值"缓存已搬进 InstanceRes（P2：按实例隔离）。
bool g_motion_vectors_jittered = false; // 游戏配置：motion 是否已包含投影 jitter
bool g_hdr_input = true;        // 游戏 10-bit HDR 管线（useRealType）
bool g_auto_exposure = true;    // 自动曝光（OptiScaler 日志 initFlags 实证：AutoExposure=true）
bool g_non_linear = true;       // 非线性色彩空间（OptiScaler 日志：FsrNonLinearColorSpace=true）
bool g_use_pq_chain = true;     // PQ 链开关（2026-12-19 默认开启：仅在真实 HDR10 交换链下
                                 // 启用 GPU ST.2084 PQ↔FP16 线性链，SDR 自动旁路）
// 2026-12-19：交换链是否处于真实 HDR10 色空间；与 g_pq_chain_active 配对：
// g_pq_chain_active 镜像最近一次 ensure_pool 的 pq_linear_active（运行态是否真走 PQ 链），供日志如实输出。
std::atomic<bool> g_swapchain_hdr { false };
std::atomic<bool> g_pq_chain_active { false };
// 后端选择（SDS §3.9A.3(b)）：由桥的 ini 读取点（Ffx12Backend 键）经 set_backend() 设置。
BackendKind g_backend = BackendKind::Native;   // 初值 Native = 改造前行为（REQ-04）


// 读取 D3D12 info queue 消息（诊断；正式版不编译）
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
static void drain_info_queue();

// 读取 D3D12 info queue 消息并追加到 SDK 消息缓冲（诊断）
static void drain_info_queue()
{
    if (!g_info_queue)
        return;
    try
    {
        const UINT64 n = g_info_queue->GetNumStoredMessages();
        if (n == 0)
            return;
        for (UINT64 i = 0; i < n && i < 64; ++i) // P0-3 可观测性：原 8 条截断，扩到 64
        {
            SIZE_T len = 0;
            g_info_queue->GetMessage(static_cast<UINT>(i), nullptr, &len);
            if (len == 0)
                continue;
            std::vector<std::uint8_t> buf(len);
            D3D12_MESSAGE *msg = reinterpret_cast<D3D12_MESSAGE *>(buf.data());
            if (SUCCEEDED(g_info_queue->GetMessage(static_cast<UINT>(i), msg, &len)) && msg->pDescription)
            {
                std::wstring wmsg;
                const int wlen = MultiByteToWideChar(CP_UTF8, 0, msg->pDescription, -1, nullptr, 0);
                if (wlen > 1)
                {
                    wmsg.resize(static_cast<std::size_t>(wlen) - 1);
                    MultiByteToWideChar(CP_UTF8, 0, msg->pDescription, -1, wmsg.data(), wlen);
                }
                else
                {
                    wmsg = L"<d3d12 msg>";
                }
                std::lock_guard lock(g_sdk_msg_mutex);
                if (g_sdk_messages.size() < 8192)
                {
                    if (!g_sdk_messages.empty())
                        g_sdk_messages += L" | ";
                    g_sdk_messages += L"[D3D12] ";
                    g_sdk_messages += wmsg;
                }
            }
        }
        g_info_queue->ClearStoredMessages();
    }
    catch (...)
    {
    }
}
#endif

// ---- motion 解码 compute pass（R10G10B10A2 平方编码 → R16G16_FLOAT）----
// 游戏 FSR2 accumulate shader（0x78057A29AF6C2D99）的 motion 解码（反汇编实证）：
//   d = raw - 0.498039;  mv = -sign(d) * 4 * d^2     （平方编码：小运动压缩、大运动放大）
// 之前用线性解码 c.rg*2-1 在中速运动时补偿约 5 倍过大 → 历史采样超前 → 边缘闪烁。
// mvscale 保持负号（游戏重投影 = UV - mv；FSR2 = UV + mv*scale，两者经 scale 归一化后等价）。
static const char *g_mv_decode_hlsl = R"(
RWTexture2D<float2> out_mv : register(u0);
Texture2D<float4> in_mv  : register(t0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    #if defined(FFX12_MOTION_DECODE_TEST)
    out_mv[id.xy] = float2(0.5, 0.5); // 金丝雀：常数输出，忽略输入——判 pass 是否执行
    #else
    float4 c = in_mv.Load(int3(id.xy, 0));
    float2 d = c.rg - 0.498039;
    out_mv[id.xy] = -sign(d) * (4.0 * d * d);
    #endif
}
)";

ComPtr<ID3D12Resource> g_tex_motion_cvt;        // R16G16_FLOAT render 尺寸（UAV）
ComPtr<ID3D12Resource> g_up_motion_cvt;         // CPU 解码后的 R16G16_FLOAT upload buffer
void *g_up_motion_cvt_ptr = nullptr;
UINT g_up_motion_cvt_pitch = 0;
ComPtr<ID3D12DescriptorHeap> g_mv_heap;         // [SRV(motion源), UAV(cvt)]，shader-visible
UINT g_mv_heap_inc = 0;
// 2026-09-19：删除 g_mv_rs —— 声明后从未创建或使用，
// 仅在两行注释里被当作"布局参考"提及。该 heap 的实际布局在创建处（下方）明确指定。
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
bool g_motion_decode_test = false;
#endif
D3D12_RESOURCE_STATES g_motion_src_state = D3D12_RESOURCE_STATE_COMMON;  // 共享源（D3D11 互操作）

// ---- PQ 颜色空间（游戏 color 为 HDR10 PQ 编码，FSR2 需线性 HDR）----
// 输入：PqToLinear 解码 → FSR2（HDR flag）；输出：LinearToPq 编码 → r1。
ComPtr<ID3D12Resource> g_tex_color_linear;     // R16G16B16A16_FLOAT render 尺寸（PQ 解码结果）
ComPtr<ID3D12Resource> g_tex_output_linear;    // R16G16B16A16_FLOAT display 尺寸（FSR2 线性输出）
ComPtr<ID3D12DescriptorHeap> g_pq_in_heap;     // [SRV(color源), UAV(color_linear)]
ComPtr<ID3D12DescriptorHeap> g_pq_out_heap;    // [SRV(output_linear), UAV(输出共享)]
// 2026-09-19：删除 g_pq_rs（声明后从未创建/使用）与 g_pq_encode_pso
// （仅声明 + 在 shutdown 里 Reset，从未创建）。PQ 编解码已改为不使用独立根签名/PSO。
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
bool g_output_mark = false;                    // 输出标记开关（诊断）
bool g_decode_test = false;                    // 解码常数注入测试（诊断：判断 pass 执行 vs SRV 读）
#endif
D3D12_RESOURCE_STATES g_color_linear_state = D3D12_RESOURCE_STATE_COMMON;
D3D12_RESOURCE_STATES g_output_linear_state = D3D12_RESOURCE_STATE_COMMON;
UINT g_pq_heap_inc = 0;

// ---- 输出落地修复（P0-1 根因，2026-08-24 逆向实证）----
// 游戏侧累计读回全 0 的根因：g_tex_output 是 D3D11 legacy SHARED（非 NT handle）纹理，
// 在 D3D12 侧仅支持 COMMON 状态访问；原先 PQ 编码 pass 将其 barrier 到 UNORDERED_ACCESS
// 做 UAV 写 → 写不落地（连 OutputMark 无条件红标记区都读 0，执行链审计通过 → 写目标异常）。
// 修复：PQ 编码改写到 D3D12 自有 UAV 纹理 g_tex_output_enc（合法）→ readback buffer →
// CPU → D3D11 UpdateSubresource 写入共享纹理 g_tex_output.d11（跨 API 无状态风险）。
ComPtr<ID3D12Resource> g_tex_output_enc;        // D3D12 自有，格式=共享输出格式（UAV 合法）
ComPtr<ID3D12Resource> g_output_readback;       // READBACK heap（rowPitch×height）
UINT g_output_readback_row_pitch = 0;
D3D12_RESOURCE_STATES g_output_enc_state = D3D12_RESOURCE_STATE_COMMON;
DXGI_FORMAT g_output_enc_format = DXGI_FORMAT_R8G8B8A8_UNORM;
// E1 诊断 + 链中点二分采样（正式版不编译：OutputSamples/ChainSamples/readback 全部移除）
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
struct OutputSamples
{
    std::uint32_t raw[5] = {};
    std::uint32_t w = 0, h = 0;
    bool valid = false;
};
OutputSamples g_out_samples;
std::mutex g_out_samples_mutex;

// ---- 链中点二分采样（2026-08-24 enc 全 0 + sdk_msgs=none → 定位 D3D12 链断点）----
// 4 个 D3D12 自有纹理各采样中央像素：
//   motion_cvt（金丝雀：motion 输入非 0 → 若 cvt≠0 则 cmdlist 执行 + 自有纹理 UAV 写正常）
//   color_linear（PQ 解码输出：若=0 → 解码 pass 或共享输入 SRV 读断裂）
//   output_linear（ffxDispatch 输出：若=0 → 派发断裂）
//   enc（PQ 编码输出：若=0 → 编码 pass 断裂；mark=1 时 p0 应为红）
struct ChainSamples
{
    float motion_cvt[2] = {0, 0};    // R16G16_FLOAT 中央
    float color_linear[3] = {0, 0, 0}; // R16G16B16A16_FLOAT 中央（half→float）
    float output_linear[3] = {0, 0, 0};
    std::uint32_t canary = 0;        // 金丝雀 64×64 R8G8B8A8 中央原始值（0xFFC08040=写成功）
    // 自有输入纹理中央（验证 CPU 中转是否送达 D3D12 链）
    std::uint32_t color_own = 0;     // R10G10B10A2 中央原始值（PQ 颜色 ≈0x2xxxxxxx 非 0）
    float depth_own = 0.0f;          // R32_FLOAT 中央（游戏逆深度 0=far）
    std::uint32_t motion_own = 0;    // R10G10B10A2 中央原始值
    bool valid = false;
};
ChainSamples g_chain_samples;
ComPtr<ID3D12Resource> g_rb_motion_cvt;    // readback（render 尺寸 R16G16_FLOAT）
ComPtr<ID3D12Resource> g_rb_color_linear;  // readback（render 尺寸 R16G16B16A16_FLOAT）
ComPtr<ID3D12Resource> g_rb_output_linear; // readback（display 尺寸 R16G16B16A16_FLOAT）
ComPtr<ID3D12Resource> g_rb_color_own;     // readback（render 尺寸 R10G10B10A2）
ComPtr<ID3D12Resource> g_rb_depth_own;     // readback（render 尺寸 R32_FLOAT）
ComPtr<ID3D12Resource> g_rb_motion_own;    // readback（render 尺寸 R10G10B10A2）
UINT g_rb_motion_cvt_pitch = 0;
UINT g_rb_color_linear_pitch = 0;
UINT g_rb_output_linear_pitch = 0;
UINT g_rb_color_own_pitch = 0;
UINT g_rb_depth_own_pitch = 0;
UINT g_rb_motion_own_pitch = 0;
#endif

// 标记目标纹理的 D3D12 侧（enc）状态跟踪。原版本标记 PSO/HLSL 已移除
// （它们从未被创建，marker_pso_for_version 也无调用点），但**堆仍在用**：
// ensure_marker_heap_for 会为 enc 建 shader-visible 描述符堆。
// 2026-09-19：删除 g_marker_enc_state —— 只有赋值、**从未被读取**，
// 是随 PSO/HLSL 一并移除后的残留状态跟踪。
ComPtr<ID3D12DescriptorHeap> g_marker_heap;

// 版本标记堆创建（起 CPU/On12/GPU-interop 共用；定义在
// ensure_output_landing_resources 之后）。enc 为标记目标纹理的 D3D12 侧。
bool ensure_marker_heap_for(ID3D12Resource *enc);

// ---- 金丝雀（2026-08-24 ）：常数 compute 写 64×64 自有纹理（正式版不编译）----
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
// 不依赖任何输入；读回 0xFFC08040（R=64,G=128,B=192,A=255 小端）= cmdlist 执行 + 自有 UAV + readback 全通。
static const char *g_canary_hlsl = R"(
RWTexture2D<float4> out_c : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    out_c[id.xy] = float4(0.25, 0.5, 0.75, 1.0);
}
)";
ComPtr<ID3D12Resource> g_canary_tex;       // 64×64 R8G8B8A8_UNORM（UAV）
ComPtr<ID3D12Resource> g_canary_rb;        // readback
ComPtr<ID3D12DescriptorHeap> g_canary_heap; // [UAV(canary)]
ComPtr<ID3D12PipelineState> g_canary_pso;
D3D12_RESOURCE_STATES g_canary_state = D3D12_RESOURCE_STATE_COMMON;
UINT g_canary_pitch = 0;
#endif

// enc 清除金丝雀：编码前 ClearUnorderedAccessViewFloat(enc, 灰) ——读回灰色=clear 执行但编码未写；
// 红色（mark）=编码写了；0=clear 都没执行（cmdlist 空转/未执行）。
D3D12_GPU_DESCRIPTOR_HANDLE g_pq_out_uav_gpu {};
D3D12_CPU_DESCRIPTOR_HANDLE g_pq_out_uav_cpu {};
ComPtr<ID3D12DescriptorHeap> g_pq_out_cpu_heap; // 非 shader-visible（CPU 可读）：clear 的 CPU 句柄必须来自此类堆

// ---- 输入 CPU 中转（2026-08-24 legacy 共享 SRV 读返回 0 实证）----
// 金丝雀证明自有纹理 UAV/SRV/readback 全通；解码输出全 0 的唯一解释 = 共享纹理在 D3D12 读为 0。
// 修复：输入不再经 D3D12 读共享纹理——D3D11 staging 读游戏输入（samples 已证明可行）
// → CPU → D3D12 upload buffer → CopyTextureRegion 到自有输入纹理 → 链全部消费自有纹理。
// 深度特别处理（2026-08-24 ）：R32G8X24_TYPELESS 的 D3D12 拷贝 footprint 为 4BPP
// （深度平面；G8X24 是独立 stencil 平面）——若按 8BPP 行距 memcpy 会越界写（已实证 AV）。
// 深度走提取路径：staging 保持 R32G8X24（匹配游戏），memcpy 每像素取前 4B 深度 → R32_FLOAT
// 自有纹理/上传（4BPP，与 D3D12 footprint 一致）。
ComPtr<ID3D12Resource> g_tex_color_own;      // 自有输入（R10G10B10A2，游戏格式）
ComPtr<ID3D12Resource> g_tex_depth_own;      // 自有输入（R32_FLOAT，深度提取后 4BPP）
ComPtr<ID3D12Resource> g_tex_motion_own;     // 自有输入（R10G10B10A2，游戏格式）
// reactive 只由 CPU 从 motion.z 提取并作为 SRV 上传；不要再接入 motion decode 的 UAV/root-signature 路径。
ComPtr<ID3D12Resource> g_tex_reactive_own;   // R8_UNORM，render-size
ComPtr<ID3D12Resource> g_tex_transparency_own; // R8_UNORM，render-size
ComPtr<ID3D12Resource> g_up_color, g_up_depth, g_up_motion, g_up_reactive, g_up_transparency; // upload buffers
void *g_up_color_ptr = nullptr, *g_up_depth_ptr = nullptr, *g_up_motion_ptr = nullptr,
     *g_up_reactive_ptr = nullptr, *g_up_transparency_ptr = nullptr;
UINT g_up_color_pitch = 0, g_up_depth_pitch = 0, g_up_motion_pitch = 0, g_up_reactive_pitch = 0,
     g_up_transparency_pitch = 0;
ComPtr<ID3D11Texture2D> g_stage_color, g_stage_depth, g_stage_motion, g_stage_transparency; // D3D11 staging（CPU 读）
UINT g_stage_color_pitch = 0, g_stage_depth_pitch = 0, g_stage_motion_pitch = 0, g_stage_transparency_pitch = 0;
D3D12_RESOURCE_STATES g_color_own_state = D3D12_RESOURCE_STATE_COMMON;
D3D12_RESOURCE_STATES g_depth_own_state = D3D12_RESOURCE_STATE_COMMON;
D3D12_RESOURCE_STATES g_motion_own_state = D3D12_RESOURCE_STATE_COMMON;
D3D12_RESOURCE_STATES g_reactive_own_state = D3D12_RESOURCE_STATE_COMMON;
D3D12_RESOURCE_STATES g_transparency_own_state = D3D12_RESOURCE_STATE_COMMON;
// cmdlist 开关状态（N1 良性噪音修复：1004 行防御性 Close 每帧对已关闭列表调 Close → E_FAIL + 调试消息）
bool g_cmdlist_open = false;

// SDK 诊断注记（追加到 g_sdk_messages，随 sdk_msgs 上日志）
static void sdk_note(const wchar_t *fmt, ...)
{
    wchar_t buf[512] {};
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _TRUNCATE, fmt, ap);
    va_end(ap);
    std::lock_guard lock(g_sdk_msg_mutex);
    if (g_sdk_messages.size() < 8192)
    {
        if (!g_sdk_messages.empty())
            g_sdk_messages += L" | ";
        g_sdk_messages += L"[sdk234] ";
        g_sdk_messages += buf;
    }
}

// 2026-12-19（接入 OptiScaler Upscaler Time）：首次成功派发后探测一次 OptiScaler
// 模块并定位 UpscalerTimeDx12::ReadUpscalingTime；必须在 OptiScaler 完成
// UpscalerTimeDx12::Init 之后（即首个 ffxDispatch 之后）调用。
void ensure_optiscaler_time_probed()
{
    if (g_optiscaler_time_probed)
        return;
    g_optiscaler_time_probed = true;
    HMODULE mod = optiscaler_time::find_optiscaler_module(
        reinterpret_cast<const void *>(g_runtime.dispatch), g_sdk_module);
    if (mod == nullptr)
        return;
    const optiscaler_time::ResolveResult res = optiscaler_time::resolve_in_module_seh(mod);
    if (res.func != nullptr)
    {
        g_optiscaler_read_time =
            reinterpret_cast<optiscaler_time::ReadUpscalingTimeFn>(res.func);
        sdk_note(L"optiscaler_upscaler_time bound rva=0x%X..0x%X",
                 static_cast<unsigned>(res.begin_rva),
                 static_cast<unsigned>(res.end_rva));
    }
    else
    {
        sdk_note(L"optiscaler_upscaler_time unavailable reason=%S", res.reason);
    }
}

// ---- 崩溃安全步进日志（fopen/fprintf/fclose 同步写；进程被看门狗/设备移除杀死也不丢）----

// 本 DLL 所在目录（含尾部反斜杠）。
//
// ⚠️ 2026-09-19：步进日志此前用**相对路径** `"sdk234_steps.log"` ——
// 落盘位置取决于进程当前工作目录（游戏启动方式不同则位置不同，甚至可能不可写），
// 排查时找不到文件。改为与本 DLL 同目录的绝对路径（与主日志 `Dx11FsrBridge.log`
// 的约定一致）。
//
// 注意必须用 GetModuleHandleExW(FROM_ADDRESS) 取**本 DLL** 的句柄：
// GetModuleFileNameW(nullptr, ...) 返回的是**宿主 exe** 路径，不是本模块。
static const std::wstring &sdk234_log_dir()
{
    static const std::wstring dir = []
    {
        HMODULE self = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&sdk234_log_dir), &self) == FALSE ||
            self == nullptr)
        {
            return std::wstring {};
        }
        wchar_t path[MAX_PATH] {};
        const DWORD length = GetModuleFileNameW(self, path, MAX_PATH);
        if (length == 0 || length >= MAX_PATH)
            return std::wstring {};
        const std::wstring full(path, path + length);
        const std::size_t slash = full.find_last_of(L"\\/");
        return slash == std::wstring::npos ? std::wstring {} : full.substr(0, slash + 1);
    }();
    return dir;
}

static void sdk234_step(const char *step)
{
#if defined(FFX12_DEBUG_STEPS)
    const std::wstring &dir = sdk234_log_dir();
    if (dir.empty())
        return; // 取不到模块目录则不写（避免又落到不可预测的位置）
    const std::wstring full = dir + L"sdk234_steps.log";
    FILE *f = nullptr;
    if (_wfopen_s(&f, full.c_str(), L"a") == 0 && f)
    {
        SYSTEMTIME st {};
        GetLocalTime(&st);
        fprintf(f, "%02u:%02u:%02u.%03u %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, step);
        fclose(f);
    }
#else
    (void)step;
#endif
}

// 步进日志附参（memcpy 边界等）
static void sdk234_info(const char *fmt, ...)
{
#if defined(FFX12_DEBUG_STEPS)
    const std::wstring &dir = sdk234_log_dir();
    if (dir.empty())
        return;
    const std::wstring full = dir + L"sdk234_steps.log";
    FILE *f = nullptr;
    if (_wfopen_s(&f, full.c_str(), L"a") == 0 && f)
    {
        SYSTEMTIME st {};
        GetLocalTime(&st);
        fprintf(f, "%02u:%02u:%02u.%03u ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        va_list ap;
        va_start(ap, fmt);
        vfprintf(f, fmt, ap);
        va_end(ap);
        fprintf(f, "\n");
        fclose(f);
    }
#else
    (void)fmt;
#endif
}

static LONG WINAPI sdk234_exception_filter(EXCEPTION_POINTERS *ep)
{
    // 与 sdk234_step/sdk234_info 统一用模块目录绝对路径。
    // 注意：异常处理器内不做可能抛异常/分配的操作 —— sdk234_log_dir() 返回的是
    // 已初始化的静态 wstring（首次调用在正常路径完成），此处仅做拼接与 fopen。
    // 该处理器只在 FFX12_DEBUG_STEPS 下被安装（见 SetUnhandledExceptionFilter 调用点）。
    const std::wstring &dir = sdk234_log_dir();
    if (dir.empty())
        return EXCEPTION_CONTINUE_SEARCH;
    const std::wstring full = dir + L"sdk234_steps.log";
    FILE *f = nullptr;
    if (_wfopen_s(&f, full.c_str(), L"a") == 0 && f)
    {
        const std::uint8_t *addr = static_cast<const std::uint8_t *>(ep->ExceptionRecord->ExceptionAddress);
        const std::uint8_t *base =
            reinterpret_cast<const std::uint8_t *>(GetModuleHandleW(L"Dx11FsrBridge.dll"));
        fprintf(f, "EXCEPTION code=0x%08X addr=%p bridge_offset=0x%llX",
                static_cast<unsigned>(ep->ExceptionRecord->ExceptionCode),
                ep->ExceptionRecord->ExceptionAddress,
                base ? static_cast<unsigned long long>(addr - base) : 0ull);
        if (ep->ExceptionRecord->ExceptionCode == 0xC0000005 &&
            ep->ExceptionRecord->NumberParameters >= 2)
        {
            fprintf(f, " access=%s fault_va=0x%llX",
                    ep->ExceptionRecord->ExceptionInformation[0] == 1 ? "WRITE" : "READ",
                    static_cast<unsigned long long>(ep->ExceptionRecord->ExceptionInformation[1]));
        }
        fprintf(f, "\n");
        fclose(f);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static const char *g_pq_decode_hlsl = R"(
RWTexture2D<float4> out_linear : register(u0);
Texture2D<float4> in_pq     : register(t0);
float3 PqToLinear(float3 value)
{
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 32.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 128.0;
    const float c3 = 2392.0 / 128.0;
    const float3 powered = pow(max(value, 0.0), 1.0 / m2);
    return pow(max(powered - c1, 0.0) / max(c2 - c3 * powered, 1e-6), 1.0 / m1);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    #if defined(FFX12_DECODE_TEST)
    // 常数注入测试：输出固定 0.5 —— 若 cl 读回 0.5 则 decode pass 执行正常（问题在 SRV 读取）
    out_linear[id.xy] = float4(0.5, 0.5, 0.5, 1.0);
    #else
    float4 c = in_pq.Load(int3(id.xy, 0));
    out_linear[id.xy] = float4(PqToLinear(c.rgb), c.a);
    #endif
}
)";

static const char *g_pq_encode_hlsl = R"(
RWTexture2D<float4> out_pq : register(u0);
Texture2D<float4> in_linear : register(t0);
float3 LinearToPq(float3 value)
{
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 32.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 128.0;
    const float c3 = 2392.0 / 128.0;
    const float3 powered = pow(max(value, 0.0), m1);
    return pow((c1 + c2 * powered) / (1.0 + c3 * powered), m2);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    float4 c = in_linear.Load(int3(id.xy, 0));
    float3 pq = LinearToPq(c.rgb);
    bool mark = false;
    #if defined(FFX12_OUTPUT_MARK)
    {
        uint2 dims;
        out_pq.GetDimensions(dims.x, dims.y);
        const uint2 center = dims / 2u;
        mark = (id.x < dims.x / 8u && id.y < dims.y / 8u) ||
               (abs(int(id.x) - int(center.x)) < int(dims.x / 16u) &&
                abs(int(id.y) - int(center.y)) < int(dims.y / 16u));
    }
    #endif
    if (mark)
        out_pq[id.xy] = float4(1.0, 0.0, 0.0, 1.0);
    else
        out_pq[id.xy] = float4(LinearToPq(c.rgb * 0.5), c.a); // 整体亮度减半（无法忽视的标记）
}
)";

ComPtr<ID3D11Texture2D> make_shared_texture(UINT w, UINT h, DXGI_FORMAT fmt, UINT bind_flags)
{
    D3D11_TEXTURE2D_DESC d {};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = bind_flags;
    // An On12 game device already shares ownership with g_d12dev through its
    // queue.  Legacy shared handles are not valid/needed there; the texture is
    // only the D3D11 landing target for the transitional CPU path.
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    ComPtr<ID3D11Texture2D> t;
    if (FAILED(g_d11dev->CreateTexture2D(&d, nullptr, &t)))
        return nullptr;
    return t;
}

bool open_on_d3d12(SharedTex &st)
{
    if (st.d12)
        return true;
    if (!st.d11)
        return false;
    ComPtr<IDXGIResource> dxgi;
    if (FAILED(st.d11.As(&dxgi)))
        return false;
    HANDLE h = nullptr;
    if (FAILED(dxgi->GetSharedHandle(&h)))
        return false;
    st.handle = h;
    if (FAILED(g_d12dev->OpenSharedHandle(h, IID_PPV_ARGS(&st.d12))))
        return false;
    return true;
}

// NT 共享纹理（SHARED|SHARED_NTHANDLE）——D3D12 可正确打开的跨 API
// 共享机制（legacy GetSharedHandle 在 D3D12 读零，见 GpuInteropProbe 实证）。
ComPtr<ID3D11Texture2D> make_shared_texture_nt(UINT w, UINT h, DXGI_FORMAT fmt, UINT bind_flags)
{
    D3D11_TEXTURE2D_DESC d {};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = bind_flags;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    ComPtr<ID3D11Texture2D> t;
    if (FAILED(g_d11dev->CreateTexture2D(&d, nullptr, &t)))
        return nullptr;
    return t;
}

bool is_r10_color_format(DXGI_FORMAT fmt)
{
    return fmt == DXGI_FORMAT_R10G10B10A2_TYPELESS || fmt == DXGI_FORMAT_R10G10B10A2_UNORM;
}

DXGI_FORMAT output_enc_format_for(DXGI_FORMAT fmt);

// 2026-12-19（优化 A）：为游戏输出纹理懒建/复用 typed UAV（4 槽 LRU 缓存）。
// 输出纹理自带 D3D11_BIND_UNORDERED_ACCESS 且尺寸/格式匹配时返回非空 UAV，
// 供 finalize_output_d11 原地直写；否则返回 nullptr 由调用方回退中间纹理 + CopyResource。
ID3D11UnorderedAccessView *resolve_direct_output_uav(InstanceRes &r, ID3D11Texture2D *output_target)
{
    if (output_target == nullptr || g_d11dev == nullptr)
        return nullptr;
    for (DirectOutUav &entry : r.direct_out_uavs)
    {
        if (entry.src.Get() == output_target && entry.uav != nullptr)
        {
            entry.tick = ++r.direct_out_tick;
            return entry.uav.Get();
        }
    }
    D3D11_TEXTURE2D_DESC td {};
    output_target->GetDesc(&td);
    const bool can_direct = (td.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0 &&
                            td.Width == r.dw && td.Height == r.dh &&
                            td.MipLevels == 1 && td.ArraySize == 1 &&
                            td.SampleDesc.Count == 1 && td.Format != DXGI_FORMAT_UNKNOWN;
    if (!can_direct)
    {
        if (!r.direct_out_logged)
        {
            r.direct_out_logged = true;
            sdk_note(L"pq_direct_uav_output active=0 fmt=%u bind=0x%X",
                     static_cast<unsigned>(td.Format), static_cast<unsigned>(td.BindFlags));
        }
        return nullptr;
    }
    DirectOutUav *slot = &r.direct_out_uavs[0];
    for (DirectOutUav &candidate : r.direct_out_uavs)
    {
        if (!candidate.src)
        {
            slot = &candidate;
            break;
        }
        if (candidate.tick < slot->tick)
            slot = &candidate;
    }
    slot->src.Reset();
    slot->uav.Reset();
    slot->tick = 0;
    D3D11_UNORDERED_ACCESS_VIEW_DESC uav {};
    uav.Format = output_enc_format_for(td.Format);
    uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11UnorderedAccessView> view;
    if (FAILED(g_d11dev->CreateUnorderedAccessView(output_target, &uav, &view)) || !view)
    {
        if (!r.direct_out_logged)
        {
            r.direct_out_logged = true;
            sdk_note(L"pq_direct_uav_output active=0 fmt=%u bind=0x%X create_failed=1",
                     static_cast<unsigned>(td.Format), static_cast<unsigned>(td.BindFlags));
        }
        return nullptr;
    }
    slot->src = output_target;
    slot->uav = view;
    slot->tick = ++r.direct_out_tick;
    if (!r.direct_out_logged)
    {
        r.direct_out_logged = true;
        sdk_note(L"pq_direct_uav_output active=1 fmt=%u bind=0x%X",
                 static_cast<unsigned>(td.Format), static_cast<unsigned>(td.BindFlags));
    }
    return slot->uav.Get();
}

// 2026-12-19（优化 A）：无直写 UAV 时的懒建中间回退纹理（原 ensure_pool 急切创建逻辑迁出）。
bool ensure_output_pq_fallback(InstanceRes &r)
{
    if (r.tex_output_pq_d11 && r.output_pq_uav)
        return true;
    if (g_d11dev == nullptr || r.dw == 0 || r.dh == 0)
        return false;
    if (!r.tex_output_pq_d11)
    {
        D3D11_TEXTURE2D_DESC td {};
        td.Width = r.dw;
        td.Height = r.dh;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = r.in_output_fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(g_d11dev->CreateTexture2D(&td, nullptr, &r.tex_output_pq_d11)) ||
            !r.tex_output_pq_d11)
        {
            r.tex_output_pq_d11.Reset();
            return false;
        }
    }
    if (!r.output_pq_uav)
    {
        D3D11_UNORDERED_ACCESS_VIEW_DESC uav {};
        uav.Format = output_enc_format_for(r.in_output_fmt);
        uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        if (FAILED(g_d11dev->CreateUnorderedAccessView(r.tex_output_pq_d11.Get(), &uav,
                                                       &r.output_pq_uav)) ||
            !r.output_pq_uav)
        {
            r.output_pq_uav.Reset();
            return false;
        }
    }
    return true;
}

// 输出后处理（PQ 编码 / 超采样下采样）+ 写回游戏输出纹理。
// 实例处于 pq_linear_active 或 downsample_needed 时走本函数：
//   pq_linear_active && downsample_needed -> g_downsample_pq_encode_cs（线性空间 Lanczos2 下采样 + ST.2084 编码）
//   pq_linear_active                     -> g_pq_encode_cs（1:1 display 的 ST.2084 编码）
//   downsample_needed                    -> g_downsample_cs（SDR Lanczos2 下采样）
// 2026-12-19（优化 A）：优先直写游戏 output_target 的 typed UAV（临时解绑 OM RTV 避冲突），
// 省去末尾全屏 4K CopyResource；建视图失败或无 UAV 标志时自动回退中间纹理 + 拷贝。
void finalize_output_d11(ID3D11DeviceContext *ctx, InstanceRes &r, ID3D11Texture2D *output_target)
{
    if (ctx == nullptr || output_target == nullptr)
        return;
    ID3D11ComputeShader *cs = nullptr;
    if (r.pq_linear_active && r.downsample_needed)
        cs = g_downsample_pq_encode_cs.Get();
    else if (r.pq_linear_active)
        cs = g_pq_encode_cs.Get();
    else if (r.downsample_needed)
        cs = g_downsample_cs.Get();
    else
        return;
    if (cs == nullptr || !r.output_linear_srv)
        return;

    ID3D11UnorderedAccessView *direct_uav = resolve_direct_output_uav(r, output_target);
    ID3D11UnorderedAccessView *target_uav = direct_uav;
    ID3D11RenderTargetView *saved_rtvs[4] = { nullptr, nullptr, nullptr, nullptr };
    ID3D11DepthStencilView *saved_dsv = nullptr;
    if (direct_uav != nullptr)
    {
        ctx->OMGetRenderTargets(4, saved_rtvs, &saved_dsv);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
    }
    else
    {
        if (!ensure_output_pq_fallback(r))
            return;
        target_uav = r.output_pq_uav.Get();
    }

    ComPtr<ID3D11ComputeShader> prev_cs;
    ctx->CSGetShader(&prev_cs, nullptr, nullptr);
    ComPtr<ID3D11ShaderResourceView> prev_srv;
    ctx->CSGetShaderResources(0, 1, &prev_srv);
    ComPtr<ID3D11UnorderedAccessView> prev_uav;
    ctx->CSGetUnorderedAccessViews(0, 1, &prev_uav);

    ID3D11ShaderResourceView *srvs[1] = { r.output_linear_srv.Get() };
    ID3D11UnorderedAccessView *uavs[1] = { target_uav };
    ctx->CSSetShader(cs, nullptr, 0);
    ctx->CSSetShaderResources(0, 1, srvs);
    ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
    ctx->Dispatch((r.dw + 7u) / 8u, (r.dh + 7u) / 8u, 1u);

    ID3D11ShaderResourceView *null_srvs[1] = { nullptr };
    ID3D11UnorderedAccessView *null_uavs[1] = { nullptr };
    ctx->CSSetShaderResources(0, 1, null_srvs);
    ctx->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
    ID3D11ShaderResourceView *restore_srvs[1] = { prev_srv.Get() };
    ID3D11UnorderedAccessView *restore_uavs[1] = { prev_uav.Get() };
    ctx->CSSetShaderResources(0, 1, prev_srv ? restore_srvs : null_srvs);
    ctx->CSSetUnorderedAccessViews(0, 1, prev_uav ? restore_uavs : null_uavs, nullptr);
    ctx->CSSetShader(prev_cs.Get(), nullptr, 0);

    if (direct_uav != nullptr)
    {
        ctx->OMSetRenderTargets(4, saved_rtvs, saved_dsv);
        for (std::size_t i = 0; i < 4; ++i)
        {
            if (saved_rtvs[i] != nullptr)
                saved_rtvs[i]->Release();
        }
        if (saved_dsv != nullptr)
            saved_dsv->Release();
    }
    else
    {
        ctx->CopyResource(output_target, r.tex_output_pq_d11.Get());
    }
}

// 用 IDXGIResource1::CreateSharedHandle 打开为 D3D12（NT 共享，正确机制）。
bool open_shared_nt(SharedTex &st)
{
    if (st.d12)
        return true;
    if (!st.d11 || !g_d12dev)
        return false;
    ComPtr<IDXGIResource1> r1;
    if (FAILED(st.d11.As(&r1)))
        return false;
    HANDLE h = nullptr;
    if (FAILED(r1->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &h)))
        return false;
    const HRESULT hr = g_d12dev->OpenSharedHandle(h, IID_PPV_ARGS(&st.d12));
    CloseHandle(h);
    return SUCCEEDED(hr) && st.d12;
}

void release_shared_nt(SharedTex &st)
{
    st.d12.Reset();
    st.d11.Reset();
    st.w = st.h = 0;
}

void release_shared(SharedTex &st)
{
    st.d12.Reset();
    st.d11.Reset();
    if (st.handle)
    {
        CloseHandle(st.handle);
        st.handle = nullptr;
    }
    st.w = st.h = 0;
}

// 输入颜色零拷贝（2026-11-28，Stage 1）：打开共享句柄后先建一次临时 typed SRV 验证。
// 为什么需要：FFX 在 D3D12 侧把这张 TYPELESS(23) 纹理按 R10G10B10A2_UNORM(24) 读；
// 若游戏纹理实际不可按该格式建视图（BindFlags 缺失 / 格式族不符 / 设备不是同一个），
// 失败形态是"读到黑或花屏"而不是报错 —— 必须在建立缓存槽时先验一次、失败就回退拷贝。
// 为什么在 D3D11 侧建：CreateShaderResourceView(D3D11) 返回 HRESULT 可判；D3D12 侧
// 同名方法返回 void，只能靠 debug layer 才看得到失败。视图用完即释放（不缓存）。
// 依据：GpuInteropProbe P4 —— bind=0x28 + 23/TYPELESS 开放后 typed SRV 读取 diff_bytes=0。
bool zc_validate_typed_srv(ID3D11Texture2D *texture)
{
    if (texture == nullptr || !g_d11dev)
        return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC desc {};
    desc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    desc.Texture2D.MostDetailedMip = 0;
    desc.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> srv;
    return SUCCEEDED(g_d11dev->CreateShaderResourceView(texture, &desc, &srv)) && srv != nullptr;
}

// 输出落地格式映射（2026-11-28，Stage 2 抽成单一 helper）：FFX 的 UAV 输出不能用 TYPELESS
// 格式，必须给 typed 变体；资源本体保持游戏的 Typeless 以便 D3D11 侧 CopyResource 格式一致。
// 为什么抽出来：输出零拷贝要给**游戏输出纹理**算同一个 typed 格式，而池构建（ensure_pool）
// 也在算 —— 两处各写一份迟早分叉，分叉时的表现是「D3D12 写进去的格式不对」，全程无报错。
DXGI_FORMAT output_enc_format_for(DXGI_FORMAT fmt)
{
    if (fmt == DXGI_FORMAT_R10G10B10A2_TYPELESS)
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    if (fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS)
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    if (fmt == DXGI_FORMAT_B8G8R8A8_TYPELESS)
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    return fmt;
}

// 输出零拷贝判定（2026-11-28，Stage 2）。返回本帧要直接当 UAV 写的 D3D12 资源
// （nullptr = 本帧不用零拷贝，调用方照旧写自建共享输出纹理再拷回）。
// 判定顺序固定（requested → async → target → desc → 缓存/打开 → UAV 标志），每条失败给独立
// reason 串：日志必须能指出坏在哪一环，否则「zc_out=0」只是个无法定位的结论。
// ⚠️ 不取任何锁：调用方 dispatch_gpu_shared 已持有 g_mutex（std::timed_mutex 非递归）。
ID3D12Resource *zc_output_resolve(InstanceRes &r, const FrameInput &input, bool &requested,
    const char *&reason, DXGI_FORMAT &enc)
{
    requested = zero_copy_output_requested();
    reason = "off";
    if (!requested)
        return nullptr;
    // 异步交叠：游戏可能在本实例 FFX 完成前就去读/覆写这张输出纹理 ⇒ 一律不用（不是失败，是语义限制）。
    if (g_async_upscale)
    {
        reason = "async";
        return nullptr;
    }
    ID3D11Texture2D *const target = input.output_target;
    if (target == nullptr)
        return nullptr; // 没有输出目标：本来就没有拷贝可省，reason 保持 off（不算失败）
    D3D11_TEXTURE2D_DESC desc {};
    target->GetDesc(&desc);
    // 没带 SHARED_NTHANDLE ⇒ 这张输出纹理不是桥注入的那张（键=0 / 门禁 deny / 创建早于钩子安装）
    if ((desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) == 0)
    {
        reason = "not_shared";
        return nullptr;
    }
    if (desc.Format != DXGI_FORMAT_R10G10B10A2_TYPELESS)
    {
        reason = "format"; // FFX 输出按 23→24 的 typed 映射写；别的格式族没验证过
        return nullptr;
    }
    if (desc.Width != input.display_w || desc.Height != input.display_h)
    {
        reason = "size"; // 与 FFX 的 display 尺寸不符（窗口/分辨率切换的那一帧）
        return nullptr;
    }
    if (desc.MipLevels != 1 || desc.ArraySize != 1 || desc.SampleDesc.Count != 1)
    {
        reason = "desc";
        return nullptr;
    }
    ZcOutput *entry = nullptr;
    for (ZcOutput &candidate : r.zc_outputs)
    {
        if (candidate.src.Get() == target)
        {
            entry = &candidate;
            break;
        }
    }
    if (entry == nullptr)
    {
        // 选空槽；都满时淘汰 tick 最小（最久未用）的槽
        entry = &r.zc_outputs[0];
        for (ZcOutput &candidate : r.zc_outputs)
        {
            if (!candidate.src)
            {
                entry = &candidate;
                break;
            }
            if (candidate.tick < entry->tick)
                entry = &candidate;
        }
        // 复用槽前先清干净：否则旧的 D3D12 打开结果与游戏纹理引用都泄漏
        if (entry->src)
        {
            release_shared_nt(entry->tex);
            entry->src.Reset();
        }
        entry->src = target;
        // open_shared_nt 读 tex.d11：同一对象再持一份引用（release_shared_nt 会一并释放）
        entry->tex.d11 = entry->src;
        entry->tex.w = desc.Width;
        entry->tex.h = desc.Height;
        if (!open_shared_nt(entry->tex))
        {
            release_shared_nt(entry->tex);
            entry->src.Reset();
            entry->tick = 0;
            reason = "open";
            return nullptr;
        }
        // 句柄能开 ≠ FFX 能把它当 UAV 写：D3D12 打开结果必须带 ALLOW_UNORDERED_ACCESS。
        // 依据（E1 已实测）：0x802 + bind 0xA8 的 4K fmt23 纹理开放后 flags 含 allow_uav。
        if ((entry->tex.d12->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0)
        {
            release_shared_nt(entry->tex);
            entry->src.Reset();
            entry->tick = 0;
            reason = "uav";
            return nullptr;
        }
    }
    entry->tick = ++r.zc_out_tick;
    enc = output_enc_format_for(desc.Format);
    reason = "ok";
    return entry->tex.d12.Get();
}

void release_motion_decode()
{
    if (g_up_motion_cvt && g_up_motion_cvt_ptr)
        g_up_motion_cvt->Unmap(0, nullptr);
    g_up_motion_cvt_ptr = nullptr;
    g_up_motion_cvt.Reset();
    g_tex_motion_cvt.Reset();
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    g_rb_motion_cvt.Reset();
    g_rb_motion_cvt_pitch = 0;
#endif
    g_mv_heap.Reset();
    g_motion_src_state = D3D12_RESOURCE_STATE_COMMON;
}

void release_input_staging(); // 定义在尾部（ensure_input_staging 旁）

void release_pq_resources()
{
    g_tex_color_linear.Reset();
    g_tex_output_linear.Reset();
    g_tex_output_enc.Reset();
    g_output_readback.Reset();
    g_output_readback_row_pitch = 0;
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    g_rb_color_linear.Reset();
    g_rb_output_linear.Reset();
    g_rb_color_linear_pitch = 0;
    g_rb_output_linear_pitch = 0;
#endif
    g_output_enc_state = D3D12_RESOURCE_STATE_COMMON;
    g_pq_in_heap.Reset();
    g_pq_out_heap.Reset();
    g_pq_out_cpu_heap.Reset();
    g_pq_out_uav_gpu.ptr = 0;
    g_pq_out_uav_cpu.ptr = 0;
    g_color_linear_state = D3D12_RESOURCE_STATE_COMMON;
    g_output_linear_state = D3D12_RESOURCE_STATE_COMMON;
    release_input_staging();
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    // 金丝雀 + 链采样（诊断）
    g_canary_tex.Reset();
    g_canary_rb.Reset();
    g_canary_heap.Reset();
    g_marker_heap.Reset();
    g_canary_pitch = 0;
    g_canary_state = D3D12_RESOURCE_STATE_COMMON;
    {
        std::lock_guard lock(g_out_samples_mutex);
        g_out_samples = OutputSamples {};
        g_chain_samples = ChainSamples {};
    }
#endif
}

// 为 D3D12 自有纹理建 readback buffer（GetCopyableFootprints 对齐 rowPitch）
bool create_readback_for_texture(ID3D12Resource *tex, ComPtr<ID3D12Resource> &rb, UINT &row_pitch)
{
    if (!tex || !g_d12dev)
        return false;
    D3D12_RESOURCE_DESC desc = tex->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint {};
    g_d12dev->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, nullptr);
    const UINT64 size = footprint.Footprint.RowPitch * static_cast<UINT64>(desc.Height);
    row_pitch = footprint.Footprint.RowPitch;
    D3D12_RESOURCE_DESC rd_buf {};
    rd_buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd_buf.Width = size;
    rd_buf.Height = 1;
    rd_buf.DepthOrArraySize = 1;
    rd_buf.MipLevels = 1;
    rd_buf.SampleDesc.Count = 1;
    rd_buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES hp {};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    return SUCCEEDED(g_d12dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd_buf,
                                                       D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                       IID_PPV_ARGS(&rb)));
}

// 输入 CPU 中转资源：D3D12 自有输入纹理 + upload buffer + D3D11 staging。
// 格式沿用游戏输入（color/motion R10G10B10A2、depth R32G8X24）；upload 持久 Map。
bool ensure_input_staging()
{
    if (g_tex_color_own && g_tex_depth_own && g_tex_motion_own && g_tex_reactive_own &&
        g_tex_transparency_own && g_up_color && g_up_depth && g_up_motion && g_up_reactive &&
        g_up_transparency && g_stage_color && g_stage_depth && g_stage_motion && g_stage_transparency)
        return true;
    if (g_render_w == 0 || g_render_h == 0 || !g_d12dev || !g_d11dev)
        return false;
    sdk234_step("input_staging begin");
    const DXGI_FORMAT color_fmt = g_input_color_fmt;
    const DXGI_FORMAT depth_fmt = g_input_depth_fmt;
    const DXGI_FORMAT motion_fmt = g_input_motion_fmt;
    const DXGI_FORMAT transparency_fmt = g_input_transparency_fmt;

    const auto make_own = [&](DXGI_FORMAT fmt, ComPtr<ID3D12Resource> &own) -> bool
    {
        D3D12_HEAP_PROPERTIES hp {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = g_render_w;
        rd.Height = g_render_h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = fmt;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_NONE; // 仅 SRV 读
        return SUCCEEDED(g_d12dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                           D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                           IID_PPV_ARGS(&own)));
    };
    const auto make_upload = [&](ID3D12Resource *own, ComPtr<ID3D12Resource> &up,
                                 void *&ptr, UINT &pitch) -> bool
    {
        D3D12_RESOURCE_DESC desc = own->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp {};
        g_d12dev->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, nullptr);
        const UINT64 size = fp.Footprint.RowPitch * static_cast<UINT64>(desc.Height);
        pitch = fp.Footprint.RowPitch;
        D3D12_RESOURCE_DESC rd_buf {};
        rd_buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd_buf.Width = size;
        rd_buf.Height = 1;
        rd_buf.DepthOrArraySize = 1;
        rd_buf.MipLevels = 1;
        rd_buf.SampleDesc.Count = 1;
        rd_buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES hp {};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        if (FAILED(g_d12dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd_buf,
                                                     D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                     IID_PPV_ARGS(&up))))
            return false;
        D3D12_RANGE range {0, 0}; // 只写不读
        return SUCCEEDED(up->Map(0, &range, &ptr));
    };
    // staging 只建纹理，不在创建期 Map（启动期对游戏 context 做探测 Map 是闪退嫌疑；
    // RowPitch 在首次真实拷贝的 Map 里用 m.RowPitch 直接取，无需缓存）
    const auto make_stage = [&](DXGI_FORMAT fmt, ComPtr<ID3D11Texture2D> &stg) -> bool
    {
        D3D11_TEXTURE2D_DESC d {};
        d.Width = g_render_w;
        d.Height = g_render_h;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = fmt;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_STAGING;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(g_d11dev->CreateTexture2D(&d, nullptr, &stg)))
        {
            sdk_note(L"create staging failed fmt=%d stage=input", static_cast<int>(fmt));
            return false;
        }
        return true;
    };

    // 深度自有纹理用 R32_FLOAT（4BPP）：staging 仍为 R32G8X24（匹配游戏），拷贝时提取深度分量
    if (!make_own(color_fmt, g_tex_color_own) ||
        !make_own(DXGI_FORMAT_R32_FLOAT, g_tex_depth_own) ||
        !make_own(motion_fmt, g_tex_motion_own) ||
        !make_own(DXGI_FORMAT_R8_UNORM, g_tex_reactive_own) ||
        !make_own(DXGI_FORMAT_R8_UNORM, g_tex_transparency_own))
    {
        sdk_note(L"create own input texture failed stage=input");
        return false;
    }
    if (!make_upload(g_tex_color_own.Get(), g_up_color, g_up_color_ptr, g_up_color_pitch) ||
        !make_upload(g_tex_depth_own.Get(), g_up_depth, g_up_depth_ptr, g_up_depth_pitch) ||
        !make_upload(g_tex_motion_own.Get(), g_up_motion, g_up_motion_ptr, g_up_motion_pitch) ||
        !make_upload(g_tex_reactive_own.Get(), g_up_reactive, g_up_reactive_ptr, g_up_reactive_pitch) ||
        !make_upload(g_tex_transparency_own.Get(), g_up_transparency, g_up_transparency_ptr,
                     g_up_transparency_pitch))
    {
        sdk_note(L"create upload buffer failed stage=input");
        return false;
    }
    if (!make_stage(color_fmt, g_stage_color) || !make_stage(depth_fmt, g_stage_depth) ||
        !make_stage(motion_fmt, g_stage_motion) || !make_stage(transparency_fmt, g_stage_transparency))
    {
        sdk_note(L"create staging failed stage=input");
        return false;
    }
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    // 自有输入 readback（链输入送达验证，诊断）
    if (!create_readback_for_texture(g_tex_color_own.Get(), g_rb_color_own, g_rb_color_own_pitch) ||
        !create_readback_for_texture(g_tex_depth_own.Get(), g_rb_depth_own, g_rb_depth_own_pitch) ||
        !create_readback_for_texture(g_tex_motion_own.Get(), g_rb_motion_own, g_rb_motion_own_pitch))
    {
        sdk_note(L"create own-input readback failed stage=input");
        return false;
    }
#endif
    g_color_own_state = g_depth_own_state = g_motion_own_state =
        g_reactive_own_state = g_transparency_own_state = D3D12_RESOURCE_STATE_COMMON;
    sdk234_step("input_staging ok");
    return true;
}

void release_input_staging()
{
    if (g_up_color && g_up_color_ptr)
        g_up_color->Unmap(0, nullptr);
    if (g_up_depth && g_up_depth_ptr)
        g_up_depth->Unmap(0, nullptr);
    if (g_up_motion && g_up_motion_ptr)
        g_up_motion->Unmap(0, nullptr);
    if (g_up_reactive && g_up_reactive_ptr)
        g_up_reactive->Unmap(0, nullptr);
    if (g_up_transparency && g_up_transparency_ptr)
        g_up_transparency->Unmap(0, nullptr);
    g_up_color_ptr = g_up_depth_ptr = g_up_motion_ptr = g_up_reactive_ptr = g_up_transparency_ptr = nullptr;
    g_tex_color_own.Reset();
    g_tex_depth_own.Reset();
    g_tex_motion_own.Reset();
    g_tex_reactive_own.Reset();
    g_tex_transparency_own.Reset();
    g_up_color.Reset();
    g_up_depth.Reset();
    g_up_motion.Reset();
    g_up_reactive.Reset();
    g_up_transparency.Reset();
    g_stage_color.Reset();
    g_stage_depth.Reset();
    g_stage_motion.Reset();
    g_stage_transparency.Reset();
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    g_rb_color_own.Reset();
    g_rb_depth_own.Reset();
    g_rb_motion_own.Reset();
    g_rb_color_own_pitch = g_rb_depth_own_pitch = g_rb_motion_own_pitch = 0;
#endif
    g_up_color_pitch = g_up_depth_pitch = g_up_motion_pitch = g_up_reactive_pitch =
        g_up_transparency_pitch = 0;
    g_stage_color_pitch = g_stage_depth_pitch = g_stage_motion_pitch = g_stage_transparency_pitch = 0;
    g_color_own_state = g_depth_own_state = g_motion_own_state =
        g_reactive_own_state = g_transparency_own_state = D3D12_RESOURCE_STATE_COMMON;
}

// 输出落地资源（P0-1 修复）：D3D12 自有 UAV 纹理 + readback buffer。
// legacy SHARED 纹理在 D3D12 侧仅 COMMON 状态 → 不能直接 UAV 写；
// 改由自有纹理承接编码/ffxDispatch 写，再 readback → D3D11 UpdateSubresource 落地共享纹理。
// 无条件创建（非 PQ 路径的 ffxDispatch 输出也走它）。
bool ensure_output_landing_resources()
{
    if (g_tex_output_enc && g_output_readback)
        return true;
    if (g_display_w == 0 || g_display_h == 0 || !g_d12dev)
        return false;
    if (g_tex_output_enc)
        g_tex_output_enc.Reset();
    if (g_output_readback)
    {
        g_output_readback.Reset();
        g_output_readback_row_pitch = 0;
    }
    {
        switch (g_input_output_fmt)
        {
            case DXGI_FORMAT_R10G10B10A2_TYPELESS: g_output_enc_format = DXGI_FORMAT_R10G10B10A2_UNORM; break;
            case DXGI_FORMAT_R8G8B8A8_TYPELESS: g_output_enc_format = DXGI_FORMAT_R8G8B8A8_UNORM; break;
            case DXGI_FORMAT_B8G8R8A8_TYPELESS: g_output_enc_format = DXGI_FORMAT_B8G8R8A8_UNORM; break;
            default: g_output_enc_format = g_input_output_fmt; break;
        }
        D3D12_HEAP_PROPERTIES hp {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = g_display_w;
        rd.Height = g_display_h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = g_output_enc_format;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(g_d12dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                     D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                     IID_PPV_ARGS(&g_tex_output_enc))))
            return false;
        // readback buffer（GetCopyableFootprints 对齐 rowPitch）
        D3D12_RESOURCE_DESC enc_desc = g_tex_output_enc->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint {};
        g_d12dev->GetCopyableFootprints(&enc_desc, 0, 1, 0, &footprint, nullptr, nullptr, nullptr);
        const UINT64 buf_size = footprint.Footprint.RowPitch * static_cast<UINT64>(enc_desc.Height);
        g_output_readback_row_pitch = footprint.Footprint.RowPitch;
        D3D12_RESOURCE_DESC rd_buf {};
        rd_buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd_buf.Width = buf_size;
        rd_buf.Height = 1;
        rd_buf.DepthOrArraySize = 1;
        rd_buf.MipLevels = 1;
        rd_buf.SampleDesc.Count = 1;
        rd_buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES hp_ro {};
        hp_ro.Type = D3D12_HEAP_TYPE_READBACK;
        if (FAILED(g_d12dev->CreateCommittedResource(&hp_ro, D3D12_HEAP_FLAG_NONE, &rd_buf,
                                                     D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                     IID_PPV_ARGS(&g_output_readback))))
            return false;
        g_output_enc_state = D3D12_RESOURCE_STATE_COMMON;
    }
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    // 金丝雀：64×64 R8G8B8A8_UNORM 自有纹理 + readback + UAV 堆（执行链证明，诊断）
    if (!g_canary_tex)
    {
        D3D12_HEAP_PROPERTIES hp {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = 64;
        rd.Height = 64;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(g_d12dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                     D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                     IID_PPV_ARGS(&g_canary_tex))))
            return false;
        if (!create_readback_for_texture(g_canary_tex.Get(), g_canary_rb, g_canary_pitch))
            return false;
        D3D12_DESCRIPTOR_HEAP_DESC hd {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 2; // 根签名声明 SRV(t0)+UAV(u0) 两 range：t0 放 canary 自身 SRV（shader 不用），u0 放 UAV
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(g_d12dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_canary_heap))))
            return false;
        const UINT inc = g_d12dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu0 = g_canary_heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_CPU_DESCRIPTOR_HANDLE cpu1 = cpu0;
        cpu1.ptr += inc;
        // UAV 在前（本驱动描述符表 UAV range → offset 0）；SRV(canary)@1（两者同资源，兼容两种映射）
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav {};
        uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g_d12dev->CreateUnorderedAccessView(g_canary_tex.Get(), nullptr, &uav, cpu0);
        D3D12_SHADER_RESOURCE_VIEW_DESC srv {};
        srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        g_d12dev->CreateShaderResourceView(g_canary_tex.Get(), &srv, cpu1);
        g_canary_state = D3D12_RESOURCE_STATE_COMMON;
    }
#endif
    // 版本标记堆：[UAV(enc)@0, SRV(enc)@1]（UAV 在前，本驱动映射；SRV 供表布局占位，shader 不用）
    if (!ensure_marker_heap_for(g_tex_output_enc.Get()))
        return false;
    return true;
}

// 版本标记堆创建（起供 CPU / On12 / GPU-interop 三路径共用）。
// heap 内布局：[SRV(enc)@0, UAV(enc)@1]（t0=desc0/u0=desc1）。
// 旧实现把 UAV 放 0、SRV 放 1（与上述布局相反），u0 会绑定到 SRV 描述符
// → 驱动层崩溃（进场闪退根因；该标记路径此前从未被真实启用过）。
// 调用方在画标记时把 UAV 覆盖为当前输出纹理。
bool ensure_marker_heap_for(ID3D12Resource *enc)
{
    if (g_marker_heap)
        return true;
    if (!enc || !g_d12dev)
        return false;
    D3D12_DESCRIPTOR_HEAP_DESC hd {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 2;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(g_d12dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_marker_heap))))
        return false;
    const UINT inc = g_d12dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu0 = g_marker_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE cpu1 = cpu0;
    cpu1.ptr += inc;
    // desc0 = t0（SRV 占位，marker shader 不用；root table 引用必须有效）
    D3D12_SHADER_RESOURCE_VIEW_DESC srv {};
    srv.Format = g_output_enc_format;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    g_d12dev->CreateShaderResourceView(enc, &srv, cpu0);
    // desc1 = u0（UAV，marker shader 的 RWTexture2D img）
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav {};
    uav.Format = g_output_enc_format;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g_d12dev->CreateUnorderedAccessView(enc, nullptr, &uav, cpu1);
    return true;
}

bool ensure_pq_resources()
{
    if (g_tex_color_linear && g_tex_output_linear && g_pq_in_heap && g_pq_out_heap)
        return true;
    if (g_render_w == 0 || g_render_h == 0 || g_display_w == 0 || g_display_h == 0 || !g_d12dev)
        return false;
    if (!g_tex_output_enc || !g_output_readback)
        return false; // 落地资源必须先于 PQ 堆创建（UAV 指向 enc）
    // color_linear：R16G16B16A16_FLOAT render 尺寸（UAV）
    {
        D3D12_HEAP_PROPERTIES hp {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = g_render_w;
        rd.Height = g_render_h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(g_d12dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                     D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                     IID_PPV_ARGS(&g_tex_color_linear))))
            return false;
    }
    // output_linear：R16G16B16A16_FLOAT display 尺寸（UAV）
    {
        D3D12_HEAP_PROPERTIES hp {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = g_display_w;
        rd.Height = g_display_h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(g_d12dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                     D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                     IID_PPV_ARGS(&g_tex_output_linear))))
            return false;
    }
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    // 链中点采样 readback（color_linear / output_linear，诊断）
    if (!create_readback_for_texture(g_tex_color_linear.Get(), g_rb_color_linear, g_rb_color_linear_pitch))
        return false;
    if (!create_readback_for_texture(g_tex_output_linear.Get(), g_rb_output_linear, g_rb_output_linear_pitch))
        return false;
#endif
    g_pq_heap_inc = g_d12dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    // PQ 解码堆：[UAV(color_linear)@0, SRV(color_own)@1]
    // 2026-08-24 离线复现定案：本驱动（AMD RDNA4）描述符表把 UAV range 排到 offset 0
    // （与声明顺序无关）——堆内描述符必须 UAV 在前，否则 pass 写到 SRV 槽位资源（co=0.5 灰实证）。
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 2;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(g_d12dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_pq_in_heap))))
            return false;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu0 = g_pq_in_heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_CPU_DESCRIPTOR_HANDLE cpu1 = cpu0;
        cpu1.ptr += g_pq_heap_inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav {};
        uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g_d12dev->CreateUnorderedAccessView(g_tex_color_linear.Get(), nullptr, &uav, cpu0);
        D3D12_SHADER_RESOURCE_VIEW_DESC srv {};
        srv.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        g_d12dev->CreateShaderResourceView(g_tex_color_own.Get(), &srv, cpu1);
    }
    // PQ 编码堆：[UAV(输出落地纹理 g_tex_output_enc)@0, SRV(output_linear)@1]
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 2;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(g_d12dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_pq_out_heap))))
            return false;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu0 = g_pq_out_heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_CPU_DESCRIPTOR_HANDLE cpu1 = cpu0;
        cpu1.ptr += g_pq_heap_inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav {};
        uav.Format = g_output_enc_format;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g_d12dev->CreateUnorderedAccessView(g_tex_output_enc.Get(), nullptr, &uav, cpu0);
        D3D12_SHADER_RESOURCE_VIEW_DESC srv {};
        srv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        g_d12dev->CreateShaderResourceView(g_tex_output_linear.Get(), &srv, cpu1);
        // enc 清除金丝雀句柄（UAV 在 offset 0；CPU 句柄必须来自非 shader-visible 堆）
        g_pq_out_uav_cpu = cpu0;
        g_pq_out_uav_gpu = g_pq_out_heap->GetGPUDescriptorHandleForHeapStart(); // offset 0 = UAV
        // CPU 句柄必须来自非 shader-visible（CPU 可读）堆：另建 1 描述符堆放同一 UAV
        if (!g_pq_out_cpu_heap)
        {
            D3D12_DESCRIPTOR_HEAP_DESC hd_cpu {};
            hd_cpu.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd_cpu.NumDescriptors = 1;
            hd_cpu.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
            if (FAILED(g_d12dev->CreateDescriptorHeap(&hd_cpu, IID_PPV_ARGS(&g_pq_out_cpu_heap))))
                return false;
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav_cpu {};
            uav_cpu.Format = g_output_enc_format;
            uav_cpu.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            g_d12dev->CreateUnorderedAccessView(g_tex_output_enc.Get(), nullptr, &uav_cpu,
                                                g_pq_out_cpu_heap->GetCPUDescriptorHandleForHeapStart());
        }
    }
    return true;
}

bool ensure_motion_decode_resources()
{
    if (g_tex_motion_cvt && g_mv_heap && g_up_motion_cvt && g_up_motion_cvt_ptr)
        return true;
    if (g_render_w == 0 || g_render_h == 0 || !g_d12dev)
        return false;
    // cvt：R16G16_FLOAT，render 尺寸，UAV
    D3D12_HEAP_PROPERTIES heap_props {};
    heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC res_desc {};
    res_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    res_desc.Width = g_render_w;
    res_desc.Height = g_render_h;
    res_desc.DepthOrArraySize = 1;
    res_desc.MipLevels = 1;
    res_desc.Format = DXGI_FORMAT_R16G16_FLOAT;
    res_desc.SampleDesc.Count = 1;
    res_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(g_d12dev->CreateCommittedResource(&heap_props, D3D12_HEAP_FLAG_NONE, &res_desc,
                                                 D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                 IID_PPV_ARGS(&g_tex_motion_cvt))))
        return false;
    // 旧 interop 需要这份 CPU 解码的 upload buffer（On12 分支已移除，恒走此路径）。
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp {};
    g_d12dev->GetCopyableFootprints(&res_desc, 0, 1, 0, &fp, nullptr, nullptr, nullptr);
    g_up_motion_cvt_pitch = fp.Footprint.RowPitch;
    D3D12_RESOURCE_DESC ub {};
    ub.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    ub.Width = fp.Footprint.RowPitch * static_cast<UINT64>(g_render_h);
    ub.Height = 1;
    ub.DepthOrArraySize = 1;
    ub.MipLevels = 1;
    ub.SampleDesc.Count = 1;
    ub.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES uhp {};
    uhp.Type = D3D12_HEAP_TYPE_UPLOAD;
    if (FAILED(g_d12dev->CreateCommittedResource(&uhp, D3D12_HEAP_FLAG_NONE, &ub,
                                                  D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                  IID_PPV_ARGS(&g_up_motion_cvt))))
        return false;
    D3D12_RANGE ur {0, 0};
    if (FAILED(g_up_motion_cvt->Map(0, &ur, &g_up_motion_cvt_ptr)) || !g_up_motion_cvt_ptr)
        return false;
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    // 链中点采样 readback（金丝雀：motion 输入非 0 → cvt 非 0 即证明 cmdlist 执行 + 自有 UAV 写正常，诊断）
    if (!create_readback_for_texture(g_tex_motion_cvt.Get(), g_rb_motion_cvt, g_rb_motion_cvt_pitch))
        return false;
#endif
    // 描述符堆：[SRV(motion源), UAV(cvt)]，shader-visible
    D3D12_DESCRIPTOR_HEAP_DESC hd {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 2;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(g_d12dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_mv_heap))))
        return false;
    g_mv_heap_inc = g_d12dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu0 = g_mv_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE cpu1 = cpu0;
    cpu1.ptr += g_mv_heap_inc;
    // 描述符顺序必须与 root signature ranges 一致：ranges[0]=SRV(t0) → offset 0，ranges[1]=UAV(u0) → offset 1。
    // （2026-08-25 修复：此前 UAV@0/SRV@1 是反的 → u0 写到 motion 源、t0 读到从未写入的 cvt
    //   纹理 → FSR2 motion 输入全垃圾 → 重投影失败 → 累积死 → 无 AA；mv_cvt 读回 -65504 实证。）
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav {};
    uav.Format = DXGI_FORMAT_R16G16_FLOAT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv {};
    srv.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    // On12 descriptors are filled with the per-frame unwrapped resource.
    // A null descriptor here is intentional until the first direct dispatch.
    g_d12dev->CreateShaderResourceView(g_tex_motion_own.Get(), &srv, cpu0);   // SRV(motion 源)@0
    g_d12dev->CreateUnorderedAccessView(g_tex_motion_cvt.Get(), nullptr, &uav, cpu1); // UAV(cvt)@1
    return true;
}

// P2：尺寸池**按实例**判等与重建 —— 甲实例的尺寸变化不再重建乙实例的纹理。
// （顺带消掉原先"两实例尺寸不同 ⇒ 每次 dispatch 都重建整套共享纹理"的反复分配。）
bool ensure_pool(const FrameInput &input, SdkContext &sc)
{
    InstanceRes &r = sc.res;
    const bool want_pq_hdr = g_use_pq_chain &&
        g_swapchain_hdr.load(std::memory_order_acquire) &&
        g_pq_decode_cs != nullptr && g_pq_encode_cs != nullptr;
    // 2026-12-19（超采样 1:1 AA）：上采样输出尺寸 = max(render, display)。
    // render > display（如 2K 1.5 的 3840x2160 -> 2560x1440）时超分器按 render -> render (1.00x)
    // 输出到 render 尺寸共享纹理，再由 D3D11 CS（Lanczos2）下采样到 display 尺寸后写回游戏输出。
    const std::uint32_t uw = (input.render_w > input.display_w) ? input.render_w : input.display_w;
    const std::uint32_t uh = (input.render_h > input.display_h) ? input.render_h : input.display_h;
    const bool want_downsample = (uw != input.display_w || uh != input.display_h);
    const bool want_pq_active_pool = want_pq_hdr &&
        is_r10_color_format(r.in_color_fmt) && is_r10_color_format(r.in_output_fmt);
    const bool want_output_post = want_pq_active_pool || want_downsample;
    const bool pool_ok =
        r.tex_color.d11 != nullptr &&
        (!g_gpu_interop_ready ||
         (r.tex_depth_share.d11 != nullptr && r.tex_motion_cvt_share.d11 != nullptr && r.tex_output.d11 != nullptr)) &&
        r.rw == input.render_w && r.rh == input.render_h &&
        r.dw == input.display_w && r.dh == input.display_h &&
        r.uw == uw && r.uh == uh && r.downsample_needed == want_downsample &&
        r.pq_linear_active == want_pq_active_pool &&
        (!r.pq_linear_active || r.color_share_uav != nullptr) &&
        (!want_output_post || (r.output_linear_srv != nullptr));
    if (pool_ok)
        return true;
    // 诊断（默认关）：重建频率/原因。size change ⇒ 下一帧 FSR context 也会被重建
    // （见 dispatch 的尺寸检查），历史清零 + reset ⇒ 可能表现为隔几秒一次的画面变化。
    if (instance_diag_note_allowed())
    {
        sdk_note(L"inst pool rebuild inst=%llu old=%ux%u->%ux%u new=%ux%u->%ux%u first=%d",
                 static_cast<unsigned long long>(sc.key),
                 r.rw, r.rh, r.dw, r.dh,
                 input.render_w, input.render_h, input.display_w, input.display_h,
                 r.tex_color.d11 == nullptr ? 1 : 0);
    }
    // 先释放该实例的整套资源（内部会把挂起帧落地或丢弃；释放后尺寸键才归零）
    release_instance_res(sc);
    // 尺寸变化必须让零拷贝缓存一起失效：旧的游戏颜色纹理尺寸已与 r.rw/rh 不符，
    // 留着只会在下一个 dispatch 被 size 校验拒绝并白占两槽引用（release_instance_res
    // 内部已调过一次，这里是幂等保险 —— 将来若重构 release 路径也不会漏）。
    release_zc_inputs(sc.res);
    // 输出零拷贝缓存同理必须一起失效：display 尺寸变了，旧的游戏输出纹理已不匹配，
    // 留着只会让下一个 dispatch 被 size 校验拒绝、并白占 4 个槽的纹理引用（§二.4 引用计数）。
    release_zc_outputs(sc.res);
    g_render_w = g_render_h = g_display_w = g_display_h = 0;

    // 池格式 = 输入纹理的实际格式（CopyResource 要求格式一致；游戏多为 TYPELESS）
    DXGI_FORMAT color_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    DXGI_FORMAT depth_fmt = DXGI_FORMAT_R32_FLOAT;
    DXGI_FORMAT motion_fmt = DXGI_FORMAT_R16G16_FLOAT;
    DXGI_FORMAT transparency_fmt = DXGI_FORMAT_R8_UNORM;
    DXGI_FORMAT output_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    D3D11_TEXTURE2D_DESC td {};
    if (input.color && (input.color->GetDesc(&td), td.Format != DXGI_FORMAT_UNKNOWN))
        color_fmt = td.Format;
    if (input.depth && (input.depth->GetDesc(&td), td.Format != DXGI_FORMAT_UNKNOWN))
        depth_fmt = td.Format;
    if (input.motion && (input.motion->GetDesc(&td), td.Format != DXGI_FORMAT_UNKNOWN))
        motion_fmt = td.Format;
    if (input.transparency && (input.transparency->GetDesc(&td), td.Format != DXGI_FORMAT_UNKNOWN))
        transparency_fmt = td.Format;
    if (input.output_target && (input.output_target->GetDesc(&td), td.Format != DXGI_FORMAT_UNKNOWN))
        output_fmt = td.Format;

    // 原生 D3D11 纯 GPU 传输池（NT 共享句柄纹理；无 CPU staging）。
    // 游戏保持原生 D3D11 设备；自建 D3D12 设备经共享句柄读取同一 GPU 内存。
    if (g_gpu_interop_ready)
    {
        r.in_color_fmt = color_fmt;
        r.in_depth_fmt = depth_fmt;
        r.in_motion_fmt = motion_fmt;
        r.in_transparency_fmt = transparency_fmt;
        r.in_output_fmt = output_fmt;
        r.rw = input.render_w;
        r.rh = input.render_h;
        r.dw = input.display_w;
        r.dh = input.display_h;
        r.uw = uw;
        r.uh = uh;
        r.downsample_needed = want_downsample;
        // 全局镜像（诊断/dead path 用；live 路径一律读 r.*）
        g_input_color_fmt = color_fmt;
        g_input_depth_fmt = depth_fmt;
        g_input_motion_fmt = motion_fmt;
        g_input_transparency_fmt = transparency_fmt;
        g_input_output_fmt = output_fmt;
        g_render_w = input.render_w;
        g_render_h = input.render_h;
        g_display_w = input.display_w;
        g_display_h = input.display_h;
        // 是否启用 GPU PQ↔FP16 线性 HDR 链（Ffx12PqChain=1）：仅当真实 HDR10 交换链、
        // 输入/输出均为 R10G10B10A2 且编解码 CS 已就绪时启用。原神 SDR 会话的 pre-FSR2
        // 颜色缓冲同样为 R10G10B10A2_TYPELESS（2026-12-19 实机 fmt=23），若仅按格式触发
        // 会把 SDR 内容误做 ST.2084 PQ 解码并强制 HDR 标志，导致 XeSS 在 SDR 下全角色拖影。
        const bool want_pq_linear = want_pq_hdr &&
            is_r10_color_format(color_fmt) && is_r10_color_format(output_fmt);
        r.pq_linear_active = want_pq_linear;
        if (g_use_pq_chain)
        {
            sdk_note(L"pq_chain_gate active=%d swapchain_hdr=%d color_fmt=%u out_fmt=%u",
                     want_pq_linear ? 1 : 0,
                     g_swapchain_hdr.load(std::memory_order_acquire) ? 1 : 0,
                     static_cast<unsigned>(color_fmt),
                     static_cast<unsigned>(output_fmt));
        }
        const DXGI_FORMAT eff_color_fmt = want_pq_linear ? DXGI_FORMAT_R16G16B16A16_FLOAT : color_fmt;
        const DXGI_FORMAT eff_output_fmt = want_pq_linear ? DXGI_FORMAT_R16G16B16A16_FLOAT : output_fmt;
        // 共享输入（游戏同格式；颜色 R10G10B10A2_TYPELESS，probe 验证可共享；
        // 2026-12-04：不再分配只建不用的 raw tex_motion，省每实例 ~8-14 MB VRAM 与 1 次共享句柄）
        r.tex_color.d11 = make_shared_texture_nt(input.render_w, input.render_h, eff_color_fmt,
                                                 want_pq_linear
                                                     ? (D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE)
                                                     : D3D11_BIND_SHADER_RESOURCE);
        // 共享深度：R32_FLOAT（游戏 R32G8X24 不可共享 → 每帧 D3D11 CS 提取到这里）
        r.tex_depth_share.d11 = make_shared_texture_nt(input.render_w, input.render_h,
                                                       DXGI_FORMAT_R32_FLOAT,
                                                       D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE);
        // 共享解码 motion（R16G16_FLOAT；D3D11 CS 解码写 → D3D12 直读给 FFX）
        r.tex_motion_cvt_share.d11 = make_shared_texture_nt(input.render_w, input.render_h,
                                                            DXGI_FORMAT_R16G16_FLOAT,
                                                            D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE);
        // 共享 reactive（R8_UNORM；motion B 通道提取，同 CS 输出）
        r.tex_reactive_share.d11 = make_shared_texture_nt(input.render_w, input.render_h,
                                                          DXGI_FORMAT_R8_UNORM,
                                                          D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE);
        // 共享输出（FFX UAV 输出目标；随后 D3D11 GPU CopyResource 回游戏输出）
        // 2026-12-19：尺寸取 uw/uh=max(render, display)；超采样时先写到 render 尺寸，再由 finalize_output_d11 下采样。
        r.tex_output.d11 = make_shared_texture_nt(uw, uh, eff_output_fmt,
                                                  D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE);
        r.tex_color.w = r.tex_depth_share.w = r.tex_motion_cvt_share.w = r.tex_reactive_share.w = input.render_w;
        r.tex_color.h = r.tex_depth_share.h = r.tex_motion_cvt_share.h = r.tex_reactive_share.h = input.render_h;
        r.tex_output.w = uw;
        r.tex_output.h = uh;
        if (!r.tex_color.d11 || !r.tex_depth_share.d11 ||
            !r.tex_motion_cvt_share.d11 || !r.tex_reactive_share.d11 || !r.tex_output.d11)
        {
            release_instance_res(sc);
            return false;
        }
        if (!open_shared_nt(r.tex_color) ||
            !open_shared_nt(r.tex_depth_share) || !open_shared_nt(r.tex_motion_cvt_share) ||
            !open_shared_nt(r.tex_reactive_share) || !open_shared_nt(r.tex_output))
        {
            release_instance_res(sc);
            return false;
        }
        // 超采样下采样 CS 缺失时必须 fail-open：pool_ok=false 下一帧会不断重建且
        // 超分器已按合法尺寸派发，但无法写回 display 目标，宁可拒绝本帧也不输出脏画面。
        if (want_downsample &&
            (want_pq_linear ? g_downsample_pq_encode_cs.Get() == nullptr : g_downsample_cs.Get() == nullptr))
        {
            sdk_note(L"supersample downsample cs unavailable pq=%d", want_pq_linear ? 1 : 0);
            release_instance_res(sc);
            return false;
        }
        if (want_pq_linear || want_downsample)
        {
            // 2026-12-19（超采样 1:1 AA）：解耦视图创建依赖。
            //   pq_linear_active  → color_share_uav（PQ 解码 CS 写）
            //   pq_linear || downsample → output_linear_srv（输出 FFX 写后给 CS 读）、
            //     tex_output_pq_d11 + output_pq_uav（CS 写 display 尺寸纹理后 CopyResource 回游戏输出）。
            if (want_pq_linear)
            {
                D3D11_UNORDERED_ACCESS_VIEW_DESC uav {};
                uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
                if (FAILED(g_d11dev->CreateUnorderedAccessView(r.tex_color.d11.Get(), &uav,
                                                               &r.color_share_uav)) ||
                    !r.color_share_uav)
                {
                    release_instance_res(sc);
                    return false;
                }
            }
            {
                D3D11_SHADER_RESOURCE_VIEW_DESC srv {};
                srv.Format = want_pq_linear ? DXGI_FORMAT_R16G16B16A16_FLOAT : output_enc_format_for(output_fmt);
                srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                srv.Texture2D.MipLevels = 1;
                if (FAILED(g_d11dev->CreateShaderResourceView(r.tex_output.d11.Get(), &srv,
                                                             &r.output_linear_srv)) ||
                    !r.output_linear_srv)
                {
                    release_instance_res(sc);
                    return false;
                }
            }
            // 2026-12-19（优化 A）：tex_output_pq_d11 / output_pq_uav 延迟到无直写 UAV
            // 的 fail-open 路径里按需创建（正常原神路径最终直写 output_target，省 33 MB）。
            if (want_downsample)
            {
                sdk_note(L"supersample_aa_chain active: render=%ux%u upscale=%ux%u->display=%ux%u pq=%d",
                         input.render_w, input.render_h, uw, uh, input.display_w, input.display_h,
                         want_pq_linear ? 1 : 0);
            }
            if (want_pq_linear)
            {
                sdk_note(L"pq_linear_chain active: R10G10B10A2(PQ) <-> FP16(scRGB 80nit=1.0) %ux%u->%ux%u upsample=%ux%u",
                         input.render_w, input.render_h, input.display_w, input.display_h, uw, uh);
            }
        }
        // 共享深度 UAV（CS 输出目标；纹理固定，视图建一次）
        if (!r.depth_share_uav)
        {
            D3D11_UNORDERED_ACCESS_VIEW_DESC uav {};
            uav.Format = DXGI_FORMAT_R32_FLOAT;
            uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            if (FAILED(g_d11dev->CreateUnorderedAccessView(r.tex_depth_share.d11.Get(), &uav,
                                                           &r.depth_share_uav)) ||
                !r.depth_share_uav)
                return false;
        }
        // 共享解码 motion UAV（D3D11 CS 输出目标）
        if (!r.motion_cvt_share_uav)
        {
            D3D11_UNORDERED_ACCESS_VIEW_DESC uav {};
            uav.Format = DXGI_FORMAT_R16G16_FLOAT;
            uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            if (FAILED(g_d11dev->CreateUnorderedAccessView(r.tex_motion_cvt_share.d11.Get(), &uav,
                                                           &r.motion_cvt_share_uav)) ||
                !r.motion_cvt_share_uav)
                return false;
        }
        // 共享 reactive UAV（同 CS 的 u1 输出目标）
        if (!r.reactive_share_uav)
        {
            D3D11_UNORDERED_ACCESS_VIEW_DESC uav {};
            uav.Format = DXGI_FORMAT_R8_UNORM;
            uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            if (FAILED(g_d11dev->CreateUnorderedAccessView(r.tex_reactive_share.d11.Get(), &uav,
                                                           &r.reactive_share_uav)) ||
                !r.reactive_share_uav)
                return false;
        }
        // b0 常数缓冲（2026-12-04，OPEN-ISSUES §16）：depth 提取与独立 motion 各独占一份 16 B 缓冲，
        // 避免 g_depth_scale != g_motion_flip 时两份上传缓存互相覆盖同一 b0.x。
        if (!r.depth_cb)
        {
            D3D11_BUFFER_DESC dcb {};
            dcb.ByteWidth = 16;
            dcb.Usage = D3D11_USAGE_DEFAULT;
            dcb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            const float dcb_init[4] = {1.0f, 0.0f, 0.0f, 0.0f};
            D3D11_SUBRESOURCE_DATA dcb_data { dcb_init, 0, 0 };
            if (FAILED(g_d11dev->CreateBuffer(&dcb, &dcb_data, &r.depth_cb)) || !r.depth_cb)
                return false;
            r.cb_uploaded_depth = std::numeric_limits<float>::quiet_NaN();
        }
        if (!r.motion_cb)
        {
            D3D11_BUFFER_DESC mcb {};
            mcb.ByteWidth = 16;
            mcb.Usage = D3D11_USAGE_DEFAULT;
            mcb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            const float mcb_init[4] = {1.0f, 0.0f, 0.0f, 0.0f};
            D3D11_SUBRESOURCE_DATA mcb_data { mcb_init, 0, 0 };
            if (FAILED(g_d11dev->CreateBuffer(&mcb, &mcb_data, &r.motion_cb)) || !r.motion_cb)
                return false;
            r.cb_uploaded_flip = std::numeric_limits<float>::quiet_NaN();
        }
        // 合并变体的 b0（2026-11-27）：与 motion_cb 同规格，只服务合并派发。
        // ★ 建不出来**不影响**建池成功：它只值"少一次派发"，缺它就每帧自动退回两次派发
        //   （两条独立路径仍在）。为可选优化把整池判失败，等于用一个可选项换掉整条 FSR 路径。
        if (!r.merged_cb)
        {
            D3D11_BUFFER_DESC mgb {};
            mgb.ByteWidth = 16;
            mgb.Usage = D3D11_USAGE_DEFAULT;
            mgb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            const float mgb_init[4] = {1.0f, 1.0f, 0.0f, 0.0f};   // 中性值：depth_scale=1、flip=+1
            D3D11_SUBRESOURCE_DATA mgb_data { mgb_init, 0, 0 };
            if (FAILED(g_d11dev->CreateBuffer(&mgb, &mgb_data, &r.merged_cb)) || !r.merged_cb)
            {
                r.merged_cb.Reset();
                sdk_note(L"merged cb create failed stage=pool (退回两次派发)");
            }
            else
            {
                r.merged_cb_uploaded_depth = std::numeric_limits<float>::quiet_NaN();
                r.merged_cb_uploaded_flip = std::numeric_limits<float>::quiet_NaN();
            }
        }
        // FFX 输出格式映射（UAV 不能用 TYPELESS 格式，须用 typed 变体；与
        // ensure_output_landing_resources 同规则）。资源本体保持游戏 Typeless 以便
        // D3D11 CopyResource(游戏输出 ← 共享输出) 格式一致。
        // 2026-11-28（Stage 2）：映射抽成 output_enc_format_for()，输出零拷贝路径算同一个格式
        // （两处各写一份迟早分叉，而分叉的表现只是画面对不上、全程无报错）。
        const DXGI_FORMAT enc_fmt = want_pq_linear ? DXGI_FORMAT_R16G16B16A16_FLOAT : output_enc_format_for(output_fmt);
        r.output_enc_format = enc_fmt;
        g_output_enc_format = enc_fmt; // 全局镜像（dead path / 诊断）
        g_motion_src_state = D3D12_RESOURCE_STATE_COMMON;
        g_pq_chain_active.store(r.pq_linear_active, std::memory_order_relaxed);
        return true;
    }

    // 清理：CPU staging 回退路径已移除——GPU 互操作未就绪时直接失败，
    // 由 dispatch 返回 false 让游戏走原有原生 FSR 路径（fail-open 不损画质）。
    sdk_note(L"gpu interop not ready stage=pool");
    return false;
}

void wait_gpu()
{
    ++g_fence_value;
    g_queue->Signal(g_fence.Get(), g_fence_value);
    if (g_fence->GetCompletedValue() < g_fence_value)
    {
        g_fence->SetEventOnCompletion(g_fence_value, g_fence_event);
        // 【诊断】PerfProbe：无限等待只出现在初始化/停机路径；计数出来即可确认
        // 它**不在**每帧路径上（若 waitobj 每秒有值 ⇒ 才需要继续查）。
        perf_probe::wait_single_object_counted(g_fence_event, INFINITE);
    }
}

void destroy_context(SdkContext &sc)
{
    if (sc.created && g_runtime.destroy != nullptr)
        g_runtime.destroy(&sc.ctx, nullptr);
    sc.ctx = nullptr;
    sc.created = false;
    sc.pq_linear_ctx = false;
}

// 按 instance_key 查找/创建 SdkContext（上限 4 个，LRU 驱逐）
SdkContext *ctx_for_key(std::uint64_t key)
{
    for (SdkContext &sc : g_sdk_ctxs)
    {
        if (sc.created && sc.key == key)
        {
            sc.last_use = GetTickCount64();
            return &sc;
        }
    }
    // 新实例：优先复用已销毁的空槽，否则 LRU 驱逐最旧
    SdkContext *slot = nullptr;
    for (SdkContext &sc : g_sdk_ctxs)
    {
        if (!sc.created && sc.key == 0)
        {
            slot = &sc;
            break;
        }
    }
    if (!slot && g_sdk_ctxs.size() < 4)
    {
        g_sdk_ctxs.emplace_back();
        slot = &g_sdk_ctxs.back();
    }
    if (!slot)
    {
        // 驱逐最久未用。
        // P2 起每个实例独占一整套共享纹理（1080p render + 4K display 约 68MB）
        // ⇒ 驱逐必须**先落地挂起帧、再整套释放**，否则 LRU 轮换会持续泄漏显存。
        // 优先挑"没有挂起帧"的实例：有挂起帧的那一路这一帧的输出还没回游戏纹理，
        // 现在落地它其实最正确（fence 通常早已 Signal，代价≈0）；全都有挂起帧时才退化。
        SdkContext *victim = nullptr;
        std::uint64_t oldest = ~0ull;
        for (SdkContext &sc : g_sdk_ctxs)
        {
            if (sc.res.pending)
                continue;
            if (sc.last_use < oldest)
            {
                oldest = sc.last_use;
                victim = &sc;
            }
        }
        if (victim == nullptr)
        {
            oldest = ~0ull;
            for (SdkContext &sc : g_sdk_ctxs)
            {
                if (sc.last_use < oldest)
                {
                    oldest = sc.last_use;
                    victim = &sc;
                }
            }
        }
        slot = victim;
        if (slot && slot->created)
        {
            destroy_context(*slot);
            ++g_ctx_recreates;
        }
    }
    if (!slot)
        return nullptr;
    // 槽位必须是干净的：释放上一轮遗留的整套互操作资源（含挂起帧落地；驱逐路径已释放过，
    // 这里是幂等保险）。不释放就是每实例约 68MB 的显存泄漏。
    release_instance_res(*slot);
    slot->key = key;
    slot->last_use = GetTickCount64();
    slot->rw = slot->rh = slot->dw = slot->dh = 0;
    slot->first = true;
    return slot;
}

bool create_context(SdkContext &sc)
{
    if (sc.created)
        return true;
    // P2：maxRenderSize/maxUpscaleSize 取自**本实例**的池（原先取全局镜像，多实例下会
    // 拿到"上一个派发实例"的尺寸 ⇒ 建出尺寸不符的 context）。
    if (sc.res.rw == 0 || sc.res.rh == 0 || sc.res.dw == 0 || sc.res.dh == 0 ||
        sc.res.uw == 0 || sc.res.uh == 0)
        return false;

    if (!g_runtime.create || g_sdk_version_id == 0)
        return false;

    ffxCreateBackendDX12Desc backend {};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.device = g_d12dev.Get();

    ffxOverrideVersion override_version {};
    override_version.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    override_version.versionId = g_sdk_version_id;
    backend.header.pNext = &override_version.header;

    ffxCreateContextDescUpscale desc {};
    desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    desc.header.pNext = &backend.header;
    desc.maxRenderSize = {sc.res.rw, sc.res.rh};
    // 2026-12-19（超采样 1:1 AA）：maxUpscaleSize 必须是上采样输出尺寸 max(render, display)。
    // render > display 时 FSR4 按 render -> render (1.00x) 派发，否则 SDK 会拒绝 maxUpscaleSize < renderSize。
    desc.maxUpscaleSize = {sc.res.uw, sc.res.uh};
    desc.fpMessage = sdk_message_cb;
    // 游戏深度为逆深度（0=far，透视编码）：必须翻转 FSR2 的深度假设，否则
    // disocclusion/depth-clip 全反 → 历史每帧被拒 → 输出退化为单帧放大（无 AA + 抖动）。
    // 色彩/曝光：参照 OptiScaler 实测 initFlags 0x129（HDR|DEPTH_INVERTED|AUTO_EXPOSURE|NON_LINEAR_COLORSPACE）。
    desc.flags = (g_depth_inverted ? FFX_UPSCALE_ENABLE_DEPTH_INVERTED : 0u) |
                 ((g_hdr_input || sc.res.pq_linear_active) ? FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE : 0u) |
                 (g_auto_exposure ? FFX_UPSCALE_ENABLE_AUTO_EXPOSURE : 0u) |
                 ((!sc.res.pq_linear_active && g_non_linear) ? FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE : 0u) |
                 // 仅当输入 motion 已包含投影 jitter 时启用抵消；否则该标志会对
                 // 未带 jitter 的矢量重复施加补偿，表现为静止画面细微抖动。
                 (g_motion_vectors_jittered ? FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION : 0u);
    g_create_flags = desc.flags; // 供日志按真值输出（旧日志此处是硬编码字符串）
    // 异常保护（2026-09-19，接入 Ffx12BackendTest 后实测发现）：
    // `g_runtime.create` 是**第三方 FFX SDK 的入口**，其 D3D12 后端路径在设备/适配器
    // 条件不满足时会**抛出异常**（实测：测试环境走到此处抛出非 std::exception 的异常；
    // 未捕获时表现为 std::terminate + 退出码 0xE06D7363，既无消息也无转储）。
    //
    // 在游戏里这意味着：任何让 SDK 内部抛异常的边缘条件（驱动差异、适配器切换、
    // 显存不足等）都会**崩溃整个游戏进程**，而不是回退原生 FSR。
    // 本后端的既有约定是 **fail-open**（见 `ensure_pool` 末尾："GPU 互操作未就绪时
    // 直接失败，由 dispatch 返回 false 让游戏走原有原生 FSR 路径，不损画质"）——
    // 这里必须遵守同一约定。
    //
    // 注：`/EHsc` 只在 Debug 配置开启（见 CMakeLists）；Release 下 catch 仍能捕获
    // SDK 抛出的 C++ 异常（编译器仍生成 catch 处理，只是不做栈展开清理），
    // 这正是"防御性 catch"的预期用法。
    ffxReturnCode_t rc = FFX_API_RETURN_ERROR;
    try
    {
        rc = g_runtime.create(
            &sc.ctx, reinterpret_cast<ffxCreateContextDescHeader *>(&desc), nullptr);
    }
    catch (const std::exception &e)
    {
        sdk_note(L"ffxFsr2ContextCreate threw std::exception stage=ctx");
        sc.ctx = nullptr;
        return false;
    }
    catch (...)
    {
        sdk_note(L"ffxFsr2ContextCreate threw unknown exception stage=ctx");
        sc.ctx = nullptr;
        return false;
    }
    if (rc != FFX_API_RETURN_OK || sc.ctx == nullptr)
    {
        sdk_note(L"ffxFsr2ContextCreate rc=%d version=%s stage=ctx",
                 static_cast<int>(rc), g_version_name.c_str());
        return false;
    }
    sc.created = true;
    sc.pq_linear_ctx = sc.res.pq_linear_active;
    if (g_runtime.configure != nullptr)
    {
        float velocity = g_velocity_factor;
        ffxConfigureDescUpscaleKeyValue config {};
        config.header.type = FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE;
        config.key = FFX_API_CONFIGURE_UPSCALE_KEY_FVELOCITYFACTOR;
        config.ptr = &velocity;
        g_runtime.configure(&sc.ctx, reinterpret_cast<ffxConfigureDescHeader *>(&config));
    }
    return true;
}



// 原生 D3D11 纯 GPU 传输（游戏设备保持原生 D3D11，不劫持为 On12）。
// 与 dispatch_on12_direct 等价的全 GPU 链路，但资源经 NT 共享句柄（D3D11 建 /
// D3D12 打开）跨设备流转，同步用 D3D11.4 共享 fence：
//   ① D3D11（游戏 stream）：深度 CS 提取 + CopyResource 输入 → Signal(f11, v1)
//   ② D3D12 队列 Wait(f12, v1) → motion 解码 + ffxDispatch（共享纹理 SRV/UAV）→
//     Signal(f12, v2)
//   ③ D3D11 Wait(f11, v2) → CopyResource 共享输出 → 游戏输出
//
// 【P2：为什么 fence 仍可全局单条】
//   fence 在这里不是"某个实例的私有信号量"，而是一条**全局单调时间线**（每次 Signal
//   严格 +1，由 g_mutex 完全串行地推进）。多实例交替使用同一 fence 时：
//     甲 Signal(1) → D3D12 Wait(1) → D3D12 Signal(2) → 乙 ctx4 Wait(2) → 乙 Signal(3)
//     → D3D12 Wait(3) → D3D12 Signal(4) → …
//   每个 Wait(v) 等的是"时间线推进到 v"，而 v 一定由**正确的前驱**在本次等待之前
//   （或之后、但在同一串行序里）Signal —— 值交错不破坏语义，因为等待的是"达到过 v"，
//   而不是"谁到达了 v"。两个必要条件都成立：① Signal 严格递增（单一 +1 点，持锁）；
//   ② 每个 Wait 的目标值都由本串行序中的生产者登记过。故不需要 per-instance fence；
//   一旦去掉 g_mutex 串行化（真并发提交），这两条同时失效 —— 那时才必须每实例一条。
// 全程无 CPU staging / Map / UpdateSubresource。单变量原则：FFX 参数与 On12 路径一致。
bool dispatch_gpu_shared(const FrameInput &input, ID3D11DeviceContext *game_context,
                         SdkContext &sc, bool reset)
{
    InstanceRes &r = sc.res;
    if (!g_gpu_interop_ready || !g_shared_fence || !g_shared_fence11 || !game_context)
        return false;
    // ★ P2a：**每个实例记住自己的调用方 context**（原先是全局唯一、只 QI 第一次见到的那个）。
    // 为什么必须按调用方：下面所有 D3D11 命令（深度提取 / motion 解码 CS、颜色 CopyResource）
    // 都发在 game_context 上，而步骤①末尾的 Signal 必须落在**同一个 context** 上。
    // 全局缓存会把"第二个实例的 D3D11 命令流"与"第一个实例的 Signal"配错对：Signal 可能
    // 在输入拷贝还没提交时就完成 ⇒ D3D12 读到上一实例留在共享纹理里的旧帧（正是那个
    // "跟随角色剪影的半透明覆盖层"）。这里改为按实例缓存，并在每次 dispatch 校验来源。
    if (r.ctx_wrong_device && r.ctx_src.Get() == game_context)
        return false; // 已知跨设备：放行游戏原生（不重复留痕）
    if (r.ctx_src.Get() != game_context || !r.game_ctx4)
    {
        r.game_ctx4.Reset();
        r.last_waited_fence = 0; // 换 context 时重置已等待水位，避免跨 context 误跳过 Wait
        r.ctx_src = game_context; // AddRef：判等可靠（对象不会被释放后地址被复用）
        r.ctx_wrong_device = false;
        // 跨设备保护（见 InstanceRes::ctx_wrong_device）：本后端的共享纹理都建在
        // g_d11dev 上，另一个设备的 context 用不了它们（D3D11 静默失败 ⇒ 旧内容/垃圾）。
        ID3D11Device *bind_dev = nullptr;
        game_context->GetDevice(&bind_dev);
        const bool same_device = bind_dev != nullptr && bind_dev == g_d11dev.Get();
        const std::uintptr_t bind_dev_bits = reinterpret_cast<std::uintptr_t>(bind_dev);
        if (bind_dev)
            bind_dev->Release();
        // 低频留痕（每实例一次 + 换 context 时）：实机用它确认"游戏到底有几个
        // immediate context / 几个设备" ⇒ 判定最小方案 P2a 是否已经足够修 M4。
        sdk_note(L"inst ctx4 bound inst=%llu ctx=%llu dev=%llu same_dev=%d",
                 static_cast<unsigned long long>(sc.key),
                 static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(game_context)),
                 static_cast<unsigned long long>(bind_dev_bits),
                 same_device ? 1 : 0);
        if (!same_device)
        {
            r.ctx_wrong_device = true;
            sdk_note(L"inst ctx4 wrong device -> passthrough inst=%llu",
                     static_cast<unsigned long long>(sc.key));
            return false;
        }
        if (FAILED(game_context->QueryInterface(IID_PPV_ARGS(&r.game_ctx4))) || !r.game_ctx4)
        {
            sdk_note(L"gpu interop ctx4 unavailable stage=direct");
            return false;
        }
    }
    // 诊断镜像：debug_output_texture/debug_color_texture 取"最近一次派发"的纹理
    // （原先是全局单份池）。持引用，实例被 LRU 驱逐后不会留下悬空指针。
    g_mirror_color_tex = r.tex_color.d11;
    g_mirror_output_tex = r.tex_output.d11;
    // 尺寸/格式镜像同样按"最近一次派发"刷新：池命中时不会走 ensure_pool 的赋值路径，
    // 而别的实例建池又会覆盖这些全局值 ⇒ 只在这里刷新才与"最近一次 dispatch"一致。
    g_render_w = r.rw;
    g_render_h = r.rh;
    g_display_w = r.dw;
    g_display_h = r.dh;
    g_input_color_fmt = r.in_color_fmt;
    g_input_depth_fmt = r.in_depth_fmt;
    g_input_motion_fmt = r.in_motion_fmt;
    g_input_transparency_fmt = r.in_transparency_fmt;
    g_input_output_fmt = r.in_output_fmt;
    // 上一轮 D3D12 对共享输入/输出的使用必须已完成（否则 D3D11 复用会踩未完结的 GPU 工作）。
    // P2 起这里等的是**全局最近一次** D3D12 完成（可能来自另一实例）——比"只等自己那个"
    // 更保守（更安全，代价是跨实例少一点并行；它们本来就在同一队列上串行）。
    // 2026-12-04（去重复跨 API Wait）：同步出口与异步 finish_instance 都会在同 context 上
    // Wait(v2)；若全局 fence 未被其它实例继续推进（last_waited_fence >= g_shared_fence_value），
    // 跳过这次完全冗余的 Wait。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t_prep_wait_start = qpc_us();
#endif
    if (g_shared_fence_value != 0 && r.last_waited_fence < g_shared_fence_value)
    {
        if (FAILED(r.game_ctx4->Wait(g_shared_fence11.Get(), g_shared_fence_value)))
            return false;
        r.last_waited_fence = g_shared_fence_value;
    }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t_prep_wait_dt = qpc_us() - t_prep_wait_start;
    g_timing.prep_wait_us.fetch_add(t_prep_wait_dt, std::memory_order_relaxed);
    perf_probe::add_span_us(perf_probe::Segment::interop_queue_wait, t_prep_wait_dt);
    const std::uint64_t t_prep_start = qpc_us();
#endif

    // ---- ① D3D11 侧：深度提取（CS）＋ 输入 GPU 拷贝 ----
    // 2026-11-27：两条 CS 的调度结构完全一致（`[numthreads(8,8,1)]` + 整数坐标 Load，无采样器），
    //   故默认配置下合并成**一次**派发：t0 深度 / t1 motion → u0 深度 / u1 motion / u2 reactive。
    //   合并的前提全是结构性的（不靠猜），任一条不成立就走本段末尾的两次派发：
    //     · 两条输入都在，且三个 UAV + 合并用 b0 齐备；
    //     · motion 当前选中的是**默认平方解码**变体（RAW / 死区是诊断开关，行为保持不变）；
    //     · 两张输入纹理同尺寸（合并后共用同一套 id.xy，尺寸不同就不再等价）。
    // 变体选择（让 Ffx12MotionDecode 真正生效——此前它是空开关）：
    //   decode_motion=false → raw 变体（不解码）；true 且 deadzone → dz 变体；否则 decode
    ID3D11ComputeShader *motion_cs = nullptr;
    if (!g_decode_motion && g_motion_raw_cs)
        motion_cs = g_motion_raw_cs.Get();
    else if (g_motion_deadzone && g_motion_decode_dz_cs)
        motion_cs = g_motion_decode_dz_cs.Get();
    else
        motion_cs = g_motion_decode_cs.Get();   // 可能为 nullptr（编译失败时）
    const bool motion_is_default = motion_cs != nullptr && motion_cs == g_motion_decode_cs.Get();

    // ---- 深度 t0 视图（按纹理缓存；重建时顺手记下尺寸，供合并判据）----
    bool depth_ready = false;
    if (input.depth && g_depth_extract_cs && r.depth_share_uav)
    {
        if (!r.depth_src_srv || r.depth_src_last != input.depth)
        {
            r.depth_src_srv.Reset();
            r.stencil_src_srv.Reset();
            r.depth_src_w = r.depth_src_h = 0;   // 0 = 未知 ⇒ 拒绝合并
            // 按深度纹理实际格式选视图（绑定深度曾全 0；
            // DSV 深度可能为 D24 族或 D32 族——Load().x 统一得到 0..1）
            DXGI_FORMAT srv_fmt = DXGI_FORMAT_R32_FLOAT;
            DXGI_FORMAT stencil_srv_fmt = DXGI_FORMAT_UNKNOWN;
            ID3D11Texture2D *dtex = nullptr;
            if (SUCCEEDED(input.depth->QueryInterface(__uuidof(ID3D11Texture2D),
                                                      reinterpret_cast<void **>(&dtex))))
            {
                D3D11_TEXTURE2D_DESC td {};
                dtex->GetDesc(&td);
                switch (td.Format)
                {
                    case DXGI_FORMAT_R24G8_TYPELESS:
                    case DXGI_FORMAT_D24_UNORM_S8_UINT:
                    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
                    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
                        srv_fmt = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
                        stencil_srv_fmt = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
                        break;
                    case DXGI_FORMAT_R32G8X24_TYPELESS:
                    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
                    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
                    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
                        // 官方约定：D32S8/R32G8X24 深度需用 R32_FLOAT_X8X24 视图读深度分量
                        // （普通 R32_FLOAT 视图读不到——实测深度全 0）
                        srv_fmt = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
                        stencil_srv_fmt = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
                        break;
                    default:
                        srv_fmt = DXGI_FORMAT_R32_FLOAT;
                        break;
                }
                r.depth_src_w = td.Width;
                r.depth_src_h = td.Height;
                dtex->Release();
            }
            D3D11_SHADER_RESOURCE_VIEW_DESC srv {};
            srv.Format = srv_fmt;
            srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srv.Texture2D.MipLevels = 1;
            if (FAILED(g_d11dev->CreateShaderResourceView(input.depth, &srv, &r.depth_src_srv)))
                r.depth_src_srv.Reset();
            // 2026-12-19：stencil 过滤 reactive 用的 G8 视图（失败 fail-open，退回原 reactive）。
            if (r.depth_src_srv && stencil_srv_fmt != DXGI_FORMAT_UNKNOWN)
            {
                D3D11_SHADER_RESOURCE_VIEW_DESC st_srv {};
                st_srv.Format = stencil_srv_fmt;
                st_srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                st_srv.Texture2D.MipLevels = 1;
                if (FAILED(g_d11dev->CreateShaderResourceView(input.depth, &st_srv, &r.stencil_src_srv)))
                    r.stencil_src_srv.Reset();
            }
            r.depth_src_last = r.depth_src_srv ? input.depth : nullptr;
        }
        depth_ready = r.depth_src_srv != nullptr;
    }
    // ---- motion t0 视图（同尺寸记在 motion_src_w/h）----
    // D3D11 侧 motion 解码——游戏 motion（R10G10B10A2 平方编码）→ 共享 R16G16_FLOAT。
    // 绕过原 D3D12 decode pass（金丝雀证实从不写 cvt）。
    bool motion_ready = false;
    if (input.motion && g_motion_decode_cs && r.motion_cvt_share_uav)
    {
        if (!r.motion_src_srv || r.motion_src_last != input.motion)
        {
            r.motion_src_srv.Reset();
            r.motion_src_w = r.motion_src_h = 0;
            D3D11_TEXTURE2D_DESC md {};
            input.motion->GetDesc(&md);
            D3D11_SHADER_RESOURCE_VIEW_DESC srv {};
            srv.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
            srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srv.Texture2D.MipLevels = 1;
            if (FAILED(g_d11dev->CreateShaderResourceView(input.motion, &srv, &r.motion_src_srv)))
                r.motion_src_srv.Reset();
            r.motion_src_last = r.motion_src_srv ? input.motion : nullptr;
            if (r.motion_src_srv)
            {
                r.motion_src_w = md.Width;
                r.motion_src_h = md.Height;
            }
        }
        motion_ready = r.motion_src_srv != nullptr;
    }

    // ---- 2026-12-19（优化 A）：PQ 线性链输入颜色 SRV 提前到合并派发前准备 ----
    // 供合并变体（depth + motion + stencil? + pq_decode）同尺寸一次派发使用，同时记录尺寸。
    bool color_pq_ready = false;
    if (r.pq_linear_active && input.color != nullptr && r.color_share_uav != nullptr &&
        g_pq_decode_cs != nullptr)
    {
        if (!r.color_src_srv || r.color_src_last != input.color)
        {
            r.color_src_srv.Reset();
            r.color_src_w = r.color_src_h = 0;
            D3D11_TEXTURE2D_DESC cdesc {};
            input.color->GetDesc(&cdesc);
            D3D11_SHADER_RESOURCE_VIEW_DESC srv {};
            srv.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
            srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srv.Texture2D.MipLevels = 1;
            if (FAILED(g_d11dev->CreateShaderResourceView(input.color, &srv, &r.color_src_srv)))
                r.color_src_srv.Reset();
            r.color_src_last = r.color_src_srv ? input.color : nullptr;
            if (r.color_src_srv)
            {
                r.color_src_w = cdesc.Width;
                r.color_src_h = cdesc.Height;
            }
        }
        color_pq_ready = r.color_src_srv != nullptr && r.color_src_w != 0 &&
                         r.color_src_w == r.depth_src_w && r.color_src_h == r.depth_src_h;
    }

    // ---- ①-a 合并派发（默认解码 + 同尺寸 → 一次写完 2~4 张 UAV）----
    // 2026-12-04：出厂默认 Fsr2UseReactiveMask=0 时改走 2-UAV 变体（仅写 u0 深度 + u1 motion），
    // 省去每帧整图 reactive UAV 写带宽；未编出 2-UAV 变体或开启 reactive 时走原 3-UAV 变体。
    // 2026-12-19（优化 A）：PQ 链且颜色/深度/motion 同尺寸时，优先选带 PQ 解码的合并变体
    // （t3=color / u3=color_share_uav），一次 Dispatch 完成，省去后续独立 pq_decode 派发。
    bool merged_done = false;
    bool pq_decoded_in_merged = false;
    const bool merged_2uav = !input.use_reactive_mask && g_depth_motion_no_reactive_cs != nullptr;
    const bool merged_stencil_3uav = !merged_2uav && g_depth_motion_stencil_reactive_cs != nullptr &&
                                     r.reactive_share_uav != nullptr && r.stencil_src_srv != nullptr;
    const bool merged_3uav = !merged_2uav && !merged_stencil_3uav &&
                             g_depth_motion_cs != nullptr && r.reactive_share_uav != nullptr;
    const bool merged_2uav_pq = !input.use_reactive_mask && color_pq_ready &&
                                g_depth_motion_no_reactive_pq_cs != nullptr;
    const bool merged_stencil_3uav_pq = !merged_2uav && color_pq_ready &&
                                        g_depth_motion_stencil_reactive_pq_cs != nullptr &&
                                        r.reactive_share_uav != nullptr && r.stencil_src_srv != nullptr;
    if (depth_ready && motion_ready && motion_is_default && r.merged_cb &&
        (merged_2uav_pq || merged_stencil_3uav_pq || merged_2uav || merged_stencil_3uav || merged_3uav) &&
        r.depth_src_w != 0 && r.depth_src_w == r.motion_src_w &&
        r.depth_src_h == r.motion_src_h)
    {
        // 两个参数一起上传：合并 b0 的 x=depth_scale、y=flip
        if (r.merged_cb_uploaded_depth != g_depth_scale || r.merged_cb_uploaded_flip != g_motion_flip)
        {
            const float params[4] = {g_depth_scale, g_motion_flip, 0.0f, 0.0f};
            game_context->UpdateSubresource(r.merged_cb.Get(), 0, nullptr, params, 0, 0);
            r.merged_cb_uploaded_depth = g_depth_scale;
            r.merged_cb_uploaded_flip  = g_motion_flip;
        }
        // 选变体与各槽数量：带 PQ 的变体固定占 4 个 SRV/UAV 槽（含空的 u2/t2 占位），
        // 保证 u3=color_share_uav、t3=color_src_srv 的位置与实战 HLSL register 一致。
        ID3D11ComputeShader *merged_cs = nullptr;
        if (merged_2uav_pq)
        {
            merged_cs = g_depth_motion_no_reactive_pq_cs.Get();
            pq_decoded_in_merged = true;
        }
        else if (merged_stencil_3uav_pq)
        {
            merged_cs = g_depth_motion_stencil_reactive_pq_cs.Get();
            pq_decoded_in_merged = true;
        }
        else if (merged_2uav)
        {
            merged_cs = g_depth_motion_no_reactive_cs.Get();
        }
        else if (merged_stencil_3uav)
        {
            merged_cs = g_depth_motion_stencil_reactive_cs.Get();
        }
        else
        {
            merged_cs = g_depth_motion_cs.Get();
        }
        game_context->CSSetShader(merged_cs, nullptr, 0);
        const UINT srv_count = pq_decoded_in_merged ? 4u :
                               ((!merged_2uav && merged_stencil_3uav) ? 3u : 2u);
        ID3D11ShaderResourceView *msrvs[4] = {
            r.depth_src_srv.Get(), r.motion_src_srv.Get(),
            (!merged_2uav && merged_stencil_3uav) ? r.stencil_src_srv.Get() : nullptr,
            pq_decoded_in_merged ? r.color_src_srv.Get() : nullptr };
        game_context->CSSetShaderResources(0, srv_count, msrvs);
        ID3D11Buffer *mcbs[1] = { r.merged_cb.Get() };
        game_context->CSSetConstantBuffers(0, 1, mcbs);
        // ★ 槽序不可换：u0 = 提取后的深度（R32），u1 = 解码 motion（R16G16），
        //   u2 = reactive（R8，仅 3-UAV），u3 = PQ 解码输出（FP16，仅 PQ 合并变体）
        const UINT uav_count = pq_decoded_in_merged ? 4u : (merged_2uav ? 2u : 3u);
        ID3D11UnorderedAccessView *muavs[4] = {
            r.depth_share_uav.Get(), r.motion_cvt_share_uav.Get(),
            merged_2uav ? nullptr : r.reactive_share_uav.Get(),
            pq_decoded_in_merged ? r.color_share_uav.Get() : nullptr };
        game_context->CSSetUnorderedAccessViews(0, uav_count, muavs, nullptr);
        game_context->Dispatch((r.rw + 7u) / 8u, (r.rh + 7u) / 8u, 1u);
        ID3D11UnorderedAccessView *null_uavs[4] = { nullptr, nullptr, nullptr, nullptr };
        game_context->CSSetUnorderedAccessViews(0, uav_count, null_uavs, nullptr);
        ID3D11ShaderResourceView *null_srvs[4] = { nullptr, nullptr, nullptr, nullptr };
        game_context->CSSetShaderResources(0, srv_count, null_srvs);
        // CB 不解绑：与下面两条独立路径保持同一约定（历史口径，本次不改其语义）
        game_context->CSSetShader(nullptr, nullptr, 0);
        merged_done = true;
        if (pq_decoded_in_merged && !r.merged_pq_logged)
        {
            r.merged_pq_logged = true;
            sdk_note(L"pq_merged_input active=1 variant=%d",
                     merged_2uav_pq ? 2 : 3);
        }
    }

    // ---- ①-b 退回两次派发（诊断变体 / 尺寸不同 / 合并资源缺失时的原路径）----
    if (!merged_done && depth_ready)
    {
        if (r.depth_cb)
        {
            // 独立 16B 常数缓冲（b0）：depth 提取专用 g_depth_scale（2026-12-04 拆离 motion_cb，见 §16）
            if (r.cb_uploaded_depth != g_depth_scale)
            {
                const float dscale[4] = {g_depth_scale, 0.0f, 0.0f, 0.0f};
                game_context->UpdateSubresource(r.depth_cb.Get(), 0, nullptr, dscale, 0, 0);
                r.cb_uploaded_depth = g_depth_scale;
            }
            ID3D11Buffer *cbs[] = {r.depth_cb.Get()};
            game_context->CSSetConstantBuffers(0, 1, cbs);
        }
        game_context->CSSetShader(g_depth_extract_cs.Get(), nullptr, 0);
        ID3D11ShaderResourceView *srvs[] = { r.depth_src_srv.Get() };
        game_context->CSSetShaderResources(0, 1, srvs);
        ID3D11UnorderedAccessView *uavs[] = { r.depth_share_uav.Get() };
        game_context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
        // 派发尺寸取**本实例**池尺寸（原先取全局镜像 ⇒ 多实例下会按别人尺寸派发）
        game_context->Dispatch((r.rw + 7u) / 8u, (r.rh + 7u) / 8u, 1u);
        ID3D11UnorderedAccessView *null_uavs[] = { nullptr };
        game_context->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
        ID3D11ShaderResourceView *null_srvs[] = { nullptr };
        game_context->CSSetShaderResources(0, 1, null_srvs);
        game_context->CSSetShader(nullptr, nullptr, 0);
    }
    if (!merged_done && motion_ready)
    {
        if (r.motion_cb)
        {
            if (r.cb_uploaded_flip != g_motion_flip)
            {
                const float flip[4] = {g_motion_flip, 0.0f, 0.0f, 0.0f};
                game_context->UpdateSubresource(r.motion_cb.Get(), 0, nullptr, flip, 0, 0);
                r.cb_uploaded_flip = g_motion_flip;
            }
            ID3D11Buffer *cbs[] = {r.motion_cb.Get()};
            game_context->CSSetConstantBuffers(0, 1, cbs);
        }
        game_context->CSSetShader(motion_cs, nullptr, 0);
        ID3D11ShaderResourceView *srvs[] = { r.motion_src_srv.Get() };
        game_context->CSSetShaderResources(0, 1, srvs);
        // u0 = 解码 motion（R16G16），u1 = reactive（R8，motion B 通道）
        ID3D11UnorderedAccessView *uavs[] = { r.motion_cvt_share_uav.Get(), r.reactive_share_uav.Get() };
        game_context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
        game_context->Dispatch((r.rw + 7u) / 8u, (r.rh + 7u) / 8u, 1u);
        ID3D11UnorderedAccessView *null_uavs[2] = { nullptr, nullptr };
        game_context->CSSetUnorderedAccessViews(0, 2, null_uavs, nullptr);
        ID3D11ShaderResourceView *null_srvs[] = { nullptr };
        game_context->CSSetShaderResources(0, 1, null_srvs);
        game_context->CSSetShader(nullptr, nullptr, 0);
    }
    // ---- 输入颜色零拷贝（2026-11-28，Stage 1，opt-in Ffx12ZeroCopy）----
    // 命中时**跳过**下面这行 CopyResource：D3D12 直接读游戏自己创建的颜色纹理。
    // 同步性依据（不改 fence 协议）：游戏写这张纹理的命令与本段 D3D11 命令在同一条
    // immediate context 命令流里，步骤①末尾的 Signal(v1) 排在它们之后 ⇒ D3D12
    // Wait(v1) 已保证颜色写入完成；同步模式下返回前的 D3D11 Wait(v2) 又挡住游戏
    // 下一帧覆写同一张纹理（异步交叠不满足这一点，故 zero_copy_enabled() 要求同步）。
    // 任何一步不成立都回落拷贝路径（fail-open）——绝不因零拷贝失败让本帧 dispatch 失败。
    const bool zc_active = zero_copy_enabled() && !r.pq_linear_active;
    ID3D12Resource *zc_color = nullptr;
    bool zc_cache_hit = false;
    const char *zc_reason = "off";
    if (zc_active && input.color != nullptr)
    {
        D3D11_TEXTURE2D_DESC color_desc {};
        input.color->GetDesc(&color_desc);
        if ((color_desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) == 0)
            zc_reason = "not_shared"; // 游戏这张纹理没走桥的注入（CreateTexture2D 前已存在/预算用尽）
        else if (color_desc.Format != r.in_color_fmt)
            zc_reason = "format";     // 与 FFX 的 R10G10B10A2_TYPELESS 假设不符
        else if (color_desc.Width != r.rw || color_desc.Height != r.rh ||
                 color_desc.MipLevels != 1 || color_desc.ArraySize != 1 ||
                 color_desc.SampleDesc.Count != 1)
            zc_reason = "size";       // 与 FFX renderSize/池尺寸不符（动态分辨率换档等）
        else
        {
            ZcInput *entry = nullptr;
            for (ZcInput &candidate : r.zc_inputs)
            {
                if (candidate.src.Get() == input.color)
                {
                    entry = &candidate;
                    zc_cache_hit = true;
                    break;
                }
            }
            if (entry == nullptr)
            {
                // 选空槽；都满时淘汰 tick 最小（最久未用）的槽
                entry = &r.zc_inputs[0];
                for (ZcInput &candidate : r.zc_inputs)
                {
                    if (!candidate.src)
                    {
                        entry = &candidate;
                        break;
                    }
                    if (candidate.tick < entry->tick)
                        entry = &candidate;
                }
                // 复用槽前先清干净：否则旧的 D3D12 打开结果与游戏纹理引用都泄漏
                if (entry->src)
                {
                    release_shared_nt(entry->tex);
                    entry->src.Reset();
                }
                entry->src = input.color;
                // open_shared_nt 读 tex.d11：同一对象再持一份引用（release_shared_nt 会一并释放）
                entry->tex.d11 = entry->src;
                entry->tex.w = input.render_w;
                entry->tex.h = input.render_h;
                if (!open_shared_nt(entry->tex))
                {
                    release_shared_nt(entry->tex);
                    entry->src.Reset();
                    entry->tick = 0;
                    entry = nullptr;
                    zc_reason = "open";
                }
                else if (!zc_validate_typed_srv(input.color))
                {
                    // 句柄能开但 typed 视图建不出来：用下去只会读到垃圾 ⇒ 清槽回退
                    release_shared_nt(entry->tex);
                    entry->src.Reset();
                    entry->tick = 0;
                    entry = nullptr;
                    zc_reason = "srv";
                }
            }
            if (entry != nullptr)
            {
                entry->tick = ++r.zc_tick;
                zc_color = entry->tex.d12.Get();
                zc_reason = "ok";
            }
        }
    }
    // 关着的时候（默认 0）连这三个原子写都不做：set_zero_copy(false) 已把值复位成 off，
    // 这样「键=0」的每帧路径与改动前完全一致（§二.5：不在热路径上白加操作）。
    if (zc_active)
    {
        g_zc_last_in.store(zc_color != nullptr, std::memory_order_relaxed);
        g_zc_last_in_cached.store(zc_color != nullptr && zc_cache_hit, std::memory_order_relaxed);
        g_zc_reason.store(zc_reason, std::memory_order_relaxed);
    }
    if (zc_color != nullptr)
    {
        // 诊断镜像指向"实际被 D3D12 读取"的纹理（原先指共享拷贝目标 r.tex_color.d11）
        g_mirror_color_tex = input.color;
    }
    if (input.color != nullptr && zc_color == nullptr)
    {
        if (r.pq_linear_active)
        {
            if (pq_decoded_in_merged)
            {
                // 2026-12-19（优化 A）：depth+motion 合并 CS 已同步写入 color_share_uav，
                // 跳过独立 pq_decode 派发。
            }
            else if (r.color_src_srv && r.color_share_uav && g_pq_decode_cs)
            {
                // ST.2084 PQ → scRGB 线性 FP16（80 nit = 1.0）：D3D11 CS 解码写共享 R16G16B16A16_FLOAT。
                ID3D11ShaderResourceView *srvs[1] = { r.color_src_srv.Get() };
                ID3D11UnorderedAccessView *uavs[1] = { r.color_share_uav.Get() };
                game_context->CSSetShader(g_pq_decode_cs.Get(), nullptr, 0);
                game_context->CSSetShaderResources(0, 1, srvs);
                game_context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
                game_context->Dispatch((r.rw + 7u) / 8u, (r.rh + 7u) / 8u, 1u);
                ID3D11UnorderedAccessView *null_uavs[1] = { nullptr };
                ID3D11ShaderResourceView *null_srvs[1] = { nullptr };
                game_context->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
                game_context->CSSetShaderResources(0, 1, null_srvs);
                game_context->CSSetShader(nullptr, nullptr, 0);
            }
            else
            {
                game_context->CopyResource(r.tex_color.d11.Get(), input.color);
            }
        }
        else
        {
            game_context->CopyResource(r.tex_color.d11.Get(), input.color);
        }
    }

    // ---- 输出零拷贝（2026-11-28，Stage 2，opt-in Ffx12ZeroCopyOutput）----
    // 命中时 FFX 的 UAV 直接写游戏自己创建的输出 RT，**跳过**下面同步分支里的
    // `CopyResource(output_target, r.tex_output.d11)`（每帧一次 display 分辨率的拷贝）。
    // 同步性依据（与输入侧同源，故只允许同步模式）：游戏在这张纹理上的读取排在本帧 dispatch
    // 之后，而同步分支返回前的 Wait(v2) 保证 FFX 已写完 ⇒ 不会读到半成品。异步交叠不满足
    // 这一点（游戏可能在本实例 FFX 完成前就覆写它）⇒ 一律不用，reason=async。
    // 任何一步不成立都回落拷贝路径（fail-open）：绝不因输出零拷贝失败让本帧 dispatch 失败。
    const char *zc_out_reason = "off";
    DXGI_FORMAT zc_out_enc = DXGI_FORMAT_UNKNOWN;
    bool zc_out_req = false;
    ID3D12Resource *const zc_out = (r.pq_linear_active || r.downsample_needed)
        ? nullptr
        : zc_output_resolve(r, input, zc_out_req, zc_out_reason, zc_out_enc);
    if (zc_out_req)
    {
        g_zc_last_out.store(zc_out != nullptr, std::memory_order_relaxed);
        g_zc_out_reason.store(zc_out_reason, std::memory_order_relaxed);
        // 一次性失败归因（§五.6：count= 是**累计**次数，不是窗口）：前 4 条 + 之后每 1024 条一条。
        // 没有这一行时，桥的低频日志只会显示 zc_out=0，看不出是「没注入」还是「注入了但打不开」。
        // 本行只会在**请求位=1**（= Ffx12ZeroCopy 与 Ffx12ZeroCopyOutput 同时为 1）时产生；
        // 输入键关闭时桥把请求位按 0 传出 ⇒ 整段不进、不会出现本行（不是「漏了日志」）。
        if (zc_out == nullptr && std::strcmp(zc_out_reason, "off") != 0)
        {
            const std::uint32_t failures = g_zc_out_failures.fetch_add(1, std::memory_order_relaxed) + 1;
            if (failures <= 4 || (failures % 1024u) == 0)
                sdk_note(L"zc_out_fallback reason=%hs count=%u", zc_out_reason, failures);
        }
    }
    // motion 不再拷贝进共享 raw 纹理——解码 CS 已直接读游戏纹理，
    // 解码结果（共享 R16G16）才是 FFX 的 motion 输入。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t_cs_end = qpc_us();
    g_timing.prep_cs_us.fetch_add(t_cs_end - t_prep_start, std::memory_order_relaxed);
    perf_probe::add_span_us(perf_probe::Segment::interop_prep, t_cs_end - t_prep_start);
    const std::uint64_t t_prep_end = qpc_us();
    g_timing.prep_flush_us.fetch_add(t_prep_end - t_cs_end, std::memory_order_relaxed);
    perf_probe::add_span_us(perf_probe::Segment::interop_prep, t_prep_end - t_cs_end);
    g_timing.prep_us.fetch_add(t_prep_end - t_prep_start, std::memory_order_relaxed);
#endif
    const std::uint64_t v1 = g_shared_fence_value + 1;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t_sig_start = qpc_us();
#endif
    if (FAILED(r.game_ctx4->Signal(g_shared_fence11.Get(), v1)))
        return false;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t_sig_dt = qpc_us() - t_sig_start;
    g_timing.signal_us.fetch_add(t_sig_dt, std::memory_order_relaxed);
    perf_probe::add_span_us(perf_probe::Segment::interop_signal, t_sig_dt);
#endif
    g_shared_fence_value = v1;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t_w12_start = qpc_us();
#endif
    if (FAILED(g_queue->Wait(g_shared_fence.Get(), v1)))
        return false;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t_w12_dt = qpc_us() - t_w12_start;
    g_timing.wait12_us.fetch_add(t_w12_dt, std::memory_order_relaxed);
    perf_probe::add_span_us(perf_probe::Segment::interop_queue_wait, t_w12_dt);
#endif

    // ---- ② D3D12 侧：motion 解码 + FFX（共享纹理直读） ----
    // 2026-12-19（接入 OptiScaler Upscaler Time）：在新帧覆盖 ResolveQueryData 之前，
    // 若上一帧提交的 GPU 时间戳已完成（g_fence->GetCompletedValue() 严格推进），
    // 调用 OptiScaler 的 UpscalerTimeDx12::ReadUpscalingTime(g_queue) 把耗时读入其面板队列。
    // 非阻塞门控 + POD-only SEH，触发异常即粘滞停用。
    if (g_optiscaler_read_time != nullptr && !g_optiscaler_time_seh_tripped &&
        g_fence != nullptr && g_queue != nullptr)
    {
        const UINT64 completed = g_fence->GetCompletedValue();
        if (optiscaler_time::should_read_upscaling_time(
                completed, g_optiscaler_time_submitted_fence, g_optiscaler_time_read_fence))
        {
            if (optiscaler_time::invoke_read_upscaling_time_seh(
                    g_optiscaler_read_time, g_queue.Get()))
            {
                g_optiscaler_time_read_fence = completed;
            }
            else
            {
                g_optiscaler_time_seh_tripped = true;
                g_optiscaler_read_time = nullptr;
                sdk_note(L"optiscaler_upscaler_time disabled reason=seh");
            }
        }
    }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t_submit_start = qpc_us();
#endif
    On12CommandSlot &slot = g_on12_command_slots[
        g_on12_command_slot_cursor++ % static_cast<std::uint32_t>(g_on12_command_slots.size())];
    if (!slot.allocator || !slot.list)
        return false;
    if (slot.fence_value != 0 && g_fence->GetCompletedValue() < slot.fence_value)
    {
        // 超时保护：GPU 卡死时不再无限挂起（1s 后失败返回，上层 fail-open）。
        // 【诊断】PerfProbe：这是**唯一一处会真正阻塞 CPU** 的 fence 等待
        // （ring 槽位被上一轮占用）。计数器 `waitobj` 与 `wso_max_us` 就是它的实测。
        if (FAILED(g_fence->SetEventOnCompletion(slot.fence_value, g_fence_event)) ||
            perf_probe::wait_single_object_counted(g_fence_event, 1000) != WAIT_OBJECT_0)
            return false;
    }
    if (FAILED(slot.allocator->Reset()) || FAILED(slot.list->Reset(slot.allocator.Get(), nullptr)))
        return false;
    ID3D12GraphicsCommandList *const cmd = slot.list.Get();
    // 2026-12-04（批量 Barrier）：FFX 前后各合并成 1 次 ResourceBarrier 数组提交
    // （原先逐资源调用最多 10 次）。
    const auto push_barrier = [](D3D12_RESOURCE_BARRIER *arr, UINT &count,
                                 ID3D12Resource *resource,
                                 D3D12_RESOURCE_STATES before,
                                 D3D12_RESOURCE_STATES after)
    {
        if (resource == nullptr || before == after)
            return;
        D3D12_RESOURCE_BARRIER &item = arr[count++];
        item = {};
        item.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        item.Transition.pResource = resource;
        item.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        item.Transition.StateBefore = before;
        item.Transition.StateAfter = after;
    };

    // 共享输入统一先到 NON_PIXEL_SHADER_RESOURCE（FFX 将从这里再转自身需要的状态）
    // motion 输入 = 共享解码 R16G16（D3D11 CS 已解码）；raw motion 不再进 D3D12
    ID3D12Resource *inputs[4] = {};
    // 零拷贝命中时 inputs[0] = 游戏纹理的 D3D12 打开结果（上方已验证共享/格式/尺寸/可读）
    inputs[0] = zc_color != nullptr ? zc_color : r.tex_color.d12.Get();
    inputs[1] = r.tex_depth_share.d12.Get();
    inputs[2] = r.tex_motion_cvt_share.d12.Get();
    if (input.use_reactive_mask && r.tex_reactive_share.d12)
        inputs[3] = r.tex_reactive_share.d12.Get();
    ID3D12Resource *const active_output_d12 = zc_out != nullptr ? zc_out : r.tex_output.d12.Get();

    D3D12_RESOURCE_BARRIER pre_barriers[5] {};
    UINT pre_barrier_count = 0;
    for (ID3D12Resource *resource : inputs)
        push_barrier(pre_barriers, pre_barrier_count, resource,
                     D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    // FFX：color/depth/motion 全为共享纹理（SRV），输出直写共享输出（UAV）
    // 2026-11-28（Stage 2）：输出零拷贝命中时写的是**游戏自己的输出纹理**，自建共享输出纹理
    // 本帧不参与（它的两条 barrier 一并跳过 —— 对没用到的资源做 transition 会让驱动白等）。
    push_barrier(pre_barriers, pre_barrier_count, active_output_d12,
                 D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (pre_barrier_count != 0)
        cmd->ResourceBarrier(pre_barrier_count, pre_barriers);
    ffxDispatchDescUpscale dispatch {};
    dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    dispatch.commandList = cmd;
    dispatch.color = ffxApiGetResourceDX12(
        zc_color != nullptr ? zc_color : r.tex_color.d12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    dispatch.color.description.format = r.pq_linear_active
        ? FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT
        : FFX_API_SURFACE_FORMAT_R10G10B10A2_TYPELESS;
    dispatch.depth = ffxApiGetResourceDX12(r.tex_depth_share.d12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    dispatch.depth.description.format = FFX_API_SURFACE_FORMAT_R32_FLOAT;
    dispatch.motionVectors =
        ffxApiGetResourceDX12(r.tex_motion_cvt_share.d12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    dispatch.motionVectors.description.format = FFX_API_SURFACE_FORMAT_R16G16_FLOAT;
    // reactive（motion B 通道提取，共享 R8）——历史"无改善"结论在 motion=0 坏基线上，重估
    if (input.use_reactive_mask && r.tex_reactive_share.d12)
    {
        dispatch.reactive =
            ffxApiGetResourceDX12(r.tex_reactive_share.d12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
        dispatch.reactive.description.format = FFX_API_SURFACE_FORMAT_R8_UNORM;
    }
    dispatch.output = zc_out != nullptr
        ? ffxApiGetResourceDX12(zc_out, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS)
        : ffxApiGetResourceDX12(r.tex_output.d12.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    // P2：输出格式取**本实例**池的落地格式（全局镜像会被另一实例的池构建覆盖）。
    // Stage 2：零拷贝命中时改用**游戏输出纹理**的 typed 映射（同一 helper，23→24）。
    dispatch.output.description.format =
        ffxApiGetSurfaceFormatDX12(zc_out != nullptr ? zc_out_enc : r.output_enc_format);
    dispatch.jitterOffset = {input.jitter_x, input.jitter_y};
    dispatch.motionVectorScale = {input.motion_scale_x, input.motion_scale_y};
    dispatch.renderSize = {input.render_w, input.render_h};
    dispatch.enableSharpening = input.enable_sharpening;
    dispatch.sharpness = input.sharpness;
    dispatch.frameTimeDelta = input.frame_time_delta_ms;
    dispatch.preExposure = input.pre_exposure;
    dispatch.reset = reset;
    dispatch.cameraNear = input.camera_near;
    dispatch.cameraFar = input.camera_far;
    dispatch.cameraFovAngleVertical = input.camera_fov_vertical;
    dispatch.viewSpaceToMetersFactor = 1.0f;
    const ffxReturnCode_t rc = g_runtime.dispatch(
        &sc.ctx, reinterpret_cast<const ffxDispatchDescHeader *>(&dispatch));
    g_last_ffx_dispatch_rc.store(static_cast<int>(rc), std::memory_order_relaxed);
    if (rc != FFX_API_RETURN_OK)
        sdk_note(L"gpu ffxDispatch rc=%d stage=direct", static_cast<int>(rc));

    // 全部归还 COMMON（跨 API 交接契约），再交给 D3D11 侧
    D3D12_RESOURCE_BARRIER post_barriers[5] {};
    UINT post_barrier_count = 0;
    push_barrier(post_barriers, post_barrier_count, active_output_d12,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    for (ID3D12Resource *resource : inputs)
        push_barrier(post_barriers, post_barrier_count, resource,
                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    if (post_barrier_count != 0)
        cmd->ResourceBarrier(post_barrier_count, post_barriers);
    if (FAILED(cmd->Close()))
        return false;
    ID3D12CommandList *lists[] = {cmd};
    g_queue->ExecuteCommandLists(1, lists);
    const UINT64 ring_signal = ++g_fence_value;
    const std::uint64_t v2 = g_shared_fence_value + 1;
    // 双 signal：ring 槽位完成（自有 fence）+ 跨 API 交接完成（共享 fence）
    if (FAILED(g_queue->Signal(g_fence.Get(), ring_signal)) ||
        FAILED(g_queue->Signal(g_shared_fence.Get(), v2)))
        return false;
    slot.fence_value = ring_signal;
    g_shared_fence_value = v2;
    if (rc == FFX_API_RETURN_OK)
    {
        ensure_optiscaler_time_probed();
        g_optiscaler_time_submitted_fence = ring_signal;
    }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t_submit_dt = qpc_us() - t_submit_start;
    g_timing.submit_us.fetch_add(t_submit_dt, std::memory_order_relaxed);
    // 【诊断】PerfProbe：submit 段**包含 ring 槽位阻塞等待**（见下方
    // `wait_single_object_counted`）⇒ 若它偏大且 waitobj 计数 > 0，就是"每帧在等"。
    perf_probe::add_span_us(perf_probe::Segment::interop_submit, t_submit_dt);
#endif
    // （submit = D3D12 侧：Wait(v1) + allocator/list Reset + barrier + FFX dispatch + Execute + 双 Signal）

    // ---- ③ 输出交接：同步模式立即等待+拷贝；异步模式记 pending，Present 前 finish ----
    if (!g_async_upscale)
    {
        if (FAILED(r.game_ctx4->Wait(g_shared_fence11.Get(), v2)))
            return false;
        r.last_waited_fence = v2;
        // 2026-11-28（Stage 2）：输出零拷贝命中 ⇒ FFX 已直接写进游戏输出纹理，跳过这次全分辨率拷贝。
        // ⚠️ 上面的 Wait(v2) 必须保留：它才是「FFX 写完 → 游戏可读」的交接点，删掉就会读到半成品。
        // 2026-12-04：移除原末尾 game_context->Flush()（与 finish_instance 一致）—— Wait(v2) 与
        // CopyResource 都在游戏同一 immediate context 队列里，随后的游戏后处理 / Present 自然保序并提交。
        // 说明（诚实记录）：帧数收益尚未经无诊断构建 + PresentMon 实测。
        if (input.output_target && zc_out == nullptr)
        {
            if (r.pq_linear_active || r.downsample_needed)
                finalize_output_d11(game_context, r, input.output_target);
            else
                game_context->CopyResource(input.output_target, r.tex_output.d11.Get());
        }
        // 2026-12-18（NPC 名牌分流）：同步模式下超分输出已落盘，立即叠回本帧 OverlayRT（若有）。
        if (rc == FFX_API_RETURN_OK && input.output_target != nullptr &&
            input.overlay_token != 0)
        {
            if (g_overlay_composite_fn != nullptr)
                g_overlay_composite_fn(game_context, input.output_target, input.overlay_token);
        }
        // 所有权约定：返回 false（rc != OK）时**不**丢弃 input.overlay_token，
        // 由调用方（桥）决定 put_back_token / discard_token。
    }
    else
    {
        // 异步：记录**本实例**的挂起（fence 值 + 输出目标 + context），返回——游戏继续渲染，
        // FFX 与后续 GPU 工作并行；Present 前 finish_pending 收全部实例，或本实例下一次
        // dispatch 入口先收自己的上一帧。（P2：原先全局单槽，两实例会互相借道。）
        r.pending = true;
        r.pending_v2 = v2;
        r.pending_output_target = input.output_target; // AddRef（ComPtr 赋值）
        r.pending_context = game_context;              // AddRef（Present 前使用）
        // 2026-12-18（NPC 名牌分流）：异步模式下把 overlay token 随本实例挂起，
        // 等 finish_instance 把输出拷回 game_context 后再合成。
        // rc != OK 时不在此丢弃 token（由调用方决定 put_back_token / discard_token）。
        if (rc == FFX_API_RETURN_OK && input.output_target != nullptr && input.overlay_token != 0)
            r.pending_overlay_token = input.overlay_token;
    }

    if (rc == FFX_API_RETURN_OK)
    {
        g_gpu_only_transport_available = true;
        const std::uint64_t count = g_on12_direct_dispatch_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count <= 4 || (count % 1024u) == 0)
            sdk_note(L"gpu interop ffx12 completed count=%llu no_cpu_bridge=1",
                     static_cast<unsigned long long>(count));
    }
    return rc == FFX_API_RETURN_OK;
}

// ---- P2：按实例的 pending / 资源释放 helper ----

// 丢弃某实例的挂起帧（不等待、不拷贝）。用于态势已经不可能完成交接的场合：
// 设备移除恢复、停机、以及 finish 失败后的清尾。
void drop_instance_pending(InstanceRes &r)
{
    // 2026-12-18（NPC 名牌分流）：挂起帧被丢弃时同步归还 overlay 槽位，防止泄漏。
    if (r.pending_overlay_token != 0 && g_overlay_discard_fn != nullptr)
        g_overlay_discard_fn(r.pending_overlay_token);
    r.pending_overlay_token = 0;
    r.pending = false;
    r.pending_v2 = 0;
    r.pending_output_target.Reset();
    r.pending_context.Reset();
}

// 完成**某实例**挂起的异步 FFX：等待共享 fence（FFX 输出完成）→ CopyResource 到该实例
// 记录的游戏输出纹理。由 dispatch 入口（同实例上一帧）、finish_pending（Present 前收全部）、
// 池重建与 LRU 驱逐路径调用；调用方持有 g_mutex。
bool finish_instance(SdkContext &sc)
{
    InstanceRes &r = sc.res;
    if (!r.pending)
        return true;
    ID3D11DeviceContext *game_context = r.pending_context.Get();
    if (!r.game_ctx4 || !g_shared_fence11 || !game_context)
    {
        drop_instance_pending(r);
        return false;
    }
    // 等待 FFX 输出完成（fence 通常已 Signal——GPU 上 FFX 与游戏后续工作并行，
    // 此处仅当游戏提前到达 Present 才短暂阻塞）
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t_wait_start = qpc_us();
#endif
    if (FAILED(r.game_ctx4->Wait(g_shared_fence11.Get(), r.pending_v2)))
    {
        drop_instance_pending(r);
        return false;
    }
    if (r.pending_v2 > r.last_waited_fence)
        r.last_waited_fence = r.pending_v2;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t_wait_dt = qpc_us() - t_wait_start;
    g_timing.wait_us.fetch_add(t_wait_dt, std::memory_order_relaxed);
    perf_probe::add_span_us(perf_probe::Segment::finish_wait, t_wait_dt);
#endif
    ID3D11Texture2D *output = r.pending_output_target.Get();
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t_copy_start = qpc_us();
#endif
    if (output && r.tex_output.d11)
    {
        if (r.pq_linear_active || r.downsample_needed)
            finalize_output_d11(game_context, r, output);
        else
            game_context->CopyResource(output, r.tex_output.d11.Get());
    }
    // 2026-12-18（NPC 名牌分流）：超分结果已写入 output 输出纹理，叠回本帧 OverlayRT（若有）。
    // 必须在 drop_instance_pending 之前消费 token，否则 drop 会把它当作未完成而丢弃。
    if (r.pending_overlay_token != 0)
    {
        const std::uint32_t tok = r.pending_overlay_token;
        r.pending_overlay_token = 0;
        if (output != nullptr && g_overlay_composite_fn != nullptr)
            g_overlay_composite_fn(game_context, output, tok);
    }
    // 不显式 Flush：拷贝命令留在 D3D11 队列，由游戏随后的 Present（或下一批
    // 提交）自然带走——省一次显式提交的驱动往返（copy 196us 大头之一）。
    // 正确性：DXGI Present 会确保 backbuffer 内容就绪（隐含提交排队命令）；
    // 若游戏在拷贝后不再提交任何命令，Present 仍会带走它。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t_copy_dt = qpc_us() - t_copy_start;
    g_timing.copy_us.fetch_add(t_copy_dt, std::memory_order_relaxed);
    perf_probe::add_span_us(perf_probe::Segment::finish_copy, t_copy_dt);
#endif
    drop_instance_pending(r);
    return true;
}

// 释放某实例的输入颜色零拷贝缓存（2026-11-28，Stage 1）。
// 为什么要单独清：槽里同时持有"D3D12 打开结果"和"游戏纹理引用"，而 InstanceRes 的其它
// 纹理都是本后端自己创建的共享纹理，release_shared* 覆盖不到这两个字段 —— 漏掉就是
// 每实例两张游戏纹理 + 两个 D3D12 资源永久泄漏。
// 调用点：release_instance_res（LRU 驱逐 / 停机 / 设备移除）、ensure_pool 重建路径。
void release_zc_inputs(InstanceRes &r)
{
    for (ZcInput &entry : r.zc_inputs)
    {
        // 诊断镜像可能正指向本槽的游戏纹理（zc 命中的那一帧会指过去），先摘掉再放引用
        if (g_mirror_color_tex.Get() == entry.src.Get())
            g_mirror_color_tex.Reset();
        release_shared_nt(entry.tex);
        entry.src.Reset();
        entry.tick = 0;
    }
    r.zc_tick = 0;
}

// 释放某实例的输出零拷贝缓存（2026-11-28，Stage 2）。
// 与 release_zc_inputs 同构：槽里同时持有「D3D12 打开结果」和「游戏输出纹理引用」，
// 而 InstanceRes 的其它纹理都是本后端自己创建的，release_shared* 覆盖不到这两个字段 ——
// 漏掉就是每实例最多 4 张 4K 游戏纹理（≈132MB）+ 4 个 D3D12 资源永久泄漏。
// 调用点：release_instance_res（LRU 驱逐 / 停机 / 设备移除）、ensure_pool 重建路径。
void release_zc_outputs(InstanceRes &r)
{
    for (ZcOutput &entry : r.zc_outputs)
    {
        // 诊断镜像可能正指向这组纹理（只读镜像，先摘掉再放引用，否则留下悬空指针）
        if (g_mirror_output_tex.Get() == entry.src.Get())
            g_mirror_output_tex.Reset();
        release_shared_nt(entry.tex);
        entry.src.Reset();
        entry.tick = 0;
    }
    r.zc_out_tick = 0;
}

// 释放某实例**整套** GPU 互操作资源（共享纹理 + 视图 + b0 + ctx4 + pending）。
// 生命周期要点（最容易泄漏的地方）：
//   · LRU 驱逐 / 上限 4 轮换时每个实例约 68MB（1080p render + 4K display），不释放
//     就是持续显存泄漏；ctx_for_key 与池重建路径都调本函数；
//   · 释放前先把挂起帧落地（否则那一路输出永远回不到游戏纹理，表现为画面定格）；
//     停机 / 设备移除路径由调用方先 drop_instance_pending（此时 finish 无意义）。
//   · 不碰 sc.ctx（FFX context 由 destroy_context 负责）与设备级共享对象（CS/fence）。
void release_instance_res(SdkContext &sc)
{
    InstanceRes &r = sc.res;
    if (r.pending)
    {
        if (!finish_instance(sc))
            drop_instance_pending(r);
    }
    // 输入颜色零拷贝缓存：先放（内部会顺带摘掉指向游戏纹理的诊断镜像）
    release_zc_inputs(r);
    // 输出零拷贝缓存同样先放（2026-11-28 Stage 2）：4 个槽都钉着游戏输出纹理的引用
    release_zc_outputs(r);
    // 诊断镜像若指向本实例的纹理，必须一起清掉（否则留下悬空指针）
    if (g_mirror_color_tex.Get() == r.tex_color.d11.Get())
        g_mirror_color_tex.Reset();
    if (g_mirror_output_tex.Get() == r.tex_output.d11.Get())
        g_mirror_output_tex.Reset();
    release_shared(r.tex_color);
    release_shared(r.tex_output);
    release_shared_nt(r.tex_depth_share);
    release_shared_nt(r.tex_motion_cvt_share);
    release_shared_nt(r.tex_reactive_share);
    r.depth_share_uav.Reset();
    r.motion_cvt_share_uav.Reset();
    r.reactive_share_uav.Reset();
    r.depth_src_srv.Reset();
    r.stencil_src_srv.Reset();
    r.depth_src_last = nullptr;
    r.color_src_srv.Reset();
    r.color_src_last = nullptr;
    r.color_src_w = r.color_src_h = 0;
    r.color_share_uav.Reset();
    r.output_linear_srv.Reset();
    r.tex_output_pq_d11.Reset();
    r.output_pq_uav.Reset();
    for (DirectOutUav &entry : r.direct_out_uavs)
    {
        entry.src.Reset();
        entry.uav.Reset();
        entry.tick = 0;
    }
    r.direct_out_tick = 0;
    r.direct_out_logged = false;
    r.merged_pq_logged = false;
    r.pq_linear_active = false;
    r.uw = r.uh = 0;
    r.downsample_needed = false;
    r.motion_src_srv.Reset();
    r.motion_src_last = nullptr;
    r.depth_cb.Reset();
    r.motion_cb.Reset();
    // b0 缓存失效：缓冲已释放，重建后必须重新上传一次
    r.cb_uploaded_depth = std::numeric_limits<float>::quiet_NaN();
    r.cb_uploaded_flip = std::numeric_limits<float>::quiet_NaN();
    r.merged_cb.Reset();
    r.merged_cb_uploaded_depth = std::numeric_limits<float>::quiet_NaN();
    r.merged_cb_uploaded_flip = std::numeric_limits<float>::quiet_NaN();
    // 尺寸缓存一并归零：0 = 未知 ⇒ 合并派发会拒绝合并，直到下次建视图重新填上
    r.depth_src_w = r.depth_src_h = 0;
    r.motion_src_w = r.motion_src_h = 0;
    r.ctx_src.Reset();
    r.game_ctx4.Reset();
    r.last_waited_fence = 0;
    r.ctx_wrong_device = false;
    r.rw = r.rh = r.dw = r.dh = 0;
    r.output_enc_format = DXGI_FORMAT_R8G8B8A8_UNORM;
}

// Present 前收全部实例的挂起帧（P2：pending 按实例，一次 Present 要收完所有实例，
// 否则非 Present 侧那个实例的输出会一直悬着）。
bool finish_all_instances()
{
    bool ok = true;
    for (SdkContext &sc : g_sdk_ctxs)
    {
        if (sc.res.pending && !finish_instance(sc))
            ok = false;
    }
    return ok;
}

} // namespace

// ★ 粘在匿名命名空间收口之后——此处【仍在 namespace ffx12 内】。★不要★再写 namespace ffx12 包裹：
//   定义会落进 ffx12::ffx12，编译期完全干净、链接期 LNK2019 x4（SDS §3.9A.3(e)）。
//   自验：grep -c "^namespace\|^} // namespace" Ffx12Backend.cpp 必须仍是 4。
// §3.9A.2 的两个 getter + §3.9A.3(c) 的两个访问器（SDS §3.9A.3(f) 逐字）：
bool hdr_input() { return g_hdr_input; }
bool motion_vectors_jittered() { return g_motion_vectors_jittered; }
bool depth_inverted() { return g_depth_inverted; }

void set_backend(BackendKind k) { g_backend = k; }
BackendKind backend() { return g_backend; }

// 进程退出标志的对外入口（g_process_exiting 在匿名命名空间内，此处仅转发）。
// 由桥的 DllMain(DLL_PROCESS_DETACH, lpReserved != nullptr) 调用。
void set_process_exiting()
{
    g_process_exiting.store(true, std::memory_order_release);
}

bool init_locked(ID3D11Device *game_device, const wchar_t *sdk_dll_path)
{
    if (g_active.load(std::memory_order_relaxed))
        return true;
    if (game_device == nullptr)
        return false;
    // 允许 shutdown 之后重新 init（测试/设备重建路径）：清掉停机标志。
    g_shutting_down.store(false, std::memory_order_release);
    g_d11dev = game_device;
    // 清理：On12 引导已移除（不发生产品路线）。自建 D3D12 设备 + 共享句柄互操作。
    g_gpu_only_transport_available = false; // enabled only after direct gpu-interop dispatch lands.
    SetUnhandledExceptionFilter(sdk234_exception_filter); // 崩溃定位：异常写 sdk234_steps.log
    sdk234_step("init begin");
#if defined(FFX12_DEBUG_STEPS)
    std::printf("[sdk234] init: device=%p dll=%ls\n", game_device, sdk_dll_path);
    std::fflush(stdout);
#endif

    // 同适配器建 D3D12 设备（共享句柄互操作必需同一 LUID）
    ComPtr<IDXGIDevice> dxgi_dev;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(g_d11dev.As(&dxgi_dev)) || FAILED(dxgi_dev->GetAdapter(&adapter)))
        return false;
#if defined(FFX12_DEBUG_STEPS)
    std::printf("[sdk234] init: adapter obtained\n");
    std::fflush(stdout);
#endif
    // D3D12 设备（debug layer 可配：先启用 debug interface；正式版不编译）
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    if (g_debug_layer)
    {
        ComPtr<ID3D12Debug> debug;
        const HRESULT dbg_hr = D3D12GetDebugInterface(IID_PPV_ARGS(&debug));
        if (FAILED(dbg_hr) || !debug)
        {
            sdk_note(L"d3d12 debug layer unavailable hr=0x%08X", static_cast<unsigned>(dbg_hr));
        }
        else
        {
            debug->EnableDebugLayer();
        }
    }
#endif
    {
        const HRESULT hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g_d12dev));
        if (FAILED(hr) || !g_d12dev)
            return false;
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
        if (g_debug_layer)
        {
            if (FAILED(g_d12dev.As(&g_info_queue)))
                g_info_queue.Reset();
            else
                g_info_queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, FALSE);
        }
#endif
    }
    // 适配器 LUID（验证 D3D11/D3D12 同适配器）
    {
        DXGI_ADAPTER_DESC ad {};
        adapter->GetDesc(&ad);
        g_d11_luid = (static_cast<std::uint64_t>(ad.AdapterLuid.HighPart) << 32) | ad.AdapterLuid.LowPart;
        const LUID d12 = g_d12dev->GetAdapterLuid();
        g_d12_luid = (static_cast<std::uint64_t>(d12.HighPart) << 32) | d12.LowPart;
    }
#if defined(FFX12_DEBUG_STEPS)
    std::printf("[sdk234] init: d3d12 device ok\n");
    std::fflush(stdout);
#endif
    D3D12_COMMAND_LIST_TYPE active_queue_type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    const auto try_create_queue_and_cmd = [&](D3D12_COMMAND_LIST_TYPE qtype) -> bool
    {
        g_cmdlist.Reset();
        g_allocator.Reset();
        g_queue.Reset();
        D3D12_COMMAND_QUEUE_DESC qd {};
        qd.Type = qtype;
        qd.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        if (FAILED(g_d12dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_queue))))
            return false;
        if (FAILED(g_d12dev->CreateCommandAllocator(qtype, IID_PPV_ARGS(&g_allocator))))
            return false;
        if (FAILED(g_d12dev->CreateCommandList(0, qtype, g_allocator.Get(), nullptr,
                                               IID_PPV_ARGS(&g_cmdlist))))
            return false;
        // CreateCommandList 创建的 cmdlist 处于 open 状态；Reset 要求 closed → 创建后立即 Close
        if (FAILED(g_cmdlist->Close()))
            return false;
        return true;
    };
    if (g_compute_queue.load(std::memory_order_relaxed) && g_async_upscale)
    {
        if (try_create_queue_and_cmd(D3D12_COMMAND_LIST_TYPE_COMPUTE))
        {
            active_queue_type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        }
        else
        {
            sdk_note(L"compute queue create failed stage=init, fallback=direct");
            if (!try_create_queue_and_cmd(D3D12_COMMAND_LIST_TYPE_DIRECT))
                return false;
        }
    }
    else
    {
        if (!try_create_queue_and_cmd(D3D12_COMMAND_LIST_TYPE_DIRECT))
            return false;
    }
    g_queue_type_name.store(
        active_queue_type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? "compute" : "direct",
        std::memory_order_relaxed);
    sdk_note(L"d3d12 queue ready type=%S", g_queue_type_name.load(std::memory_order_relaxed));
    g_cmdlist_open = false;
    if (FAILED(g_d12dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence))))
        return false;
    g_fence_event = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    if (g_fence_event == nullptr)
        return false;

    // ---- ：原生 D3D11 纯 GPU 传输初始化 ----
    // 共享 fence（D3D12 创建 → D3D11 OpenSharedFence）+ 深度提取/motion 解码 CS 编译。
    g_gpu_interop_ready = false;
    if (g_gpu_interop)
    {
        bool setup_ok = true;
        if (FAILED(g_d12dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&g_shared_fence))) ||
            !g_shared_fence)
            setup_ok = false;
        if (setup_ok && FAILED(g_d12dev->CreateSharedHandle(
                             g_shared_fence.Get(), nullptr, GENERIC_ALL, nullptr, &g_shared_fence_handle)))
            setup_ok = false;
        if (setup_ok && (FAILED(g_d11dev.As(&g_d11_5)) || !g_d11_5))
            setup_ok = false;
        if (setup_ok && FAILED(g_d11_5->OpenSharedFence(
                             g_shared_fence_handle, IID_PPV_ARGS(&g_shared_fence11))))
            setup_ok = false;
        if (g_shared_fence_handle)
        {
            CloseHandle(g_shared_fence_handle);
            g_shared_fence_handle = nullptr;
        }
        if (setup_ok && !g_shared_fence11)
            setup_ok = false;
        // 深度提取 CS 编译
        if (setup_ok)
        {
            ComPtr<ID3DBlob> blob, err;
            const HRESULT chr = D3DCompile(g_depth_extract_hlsl, std::strlen(g_depth_extract_hlsl),
                                           nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0,
                                           &blob, &err);
            if (FAILED(chr) || !blob)
                setup_ok = false;
            else if (FAILED(g_d11dev->CreateComputeShader(
                             blob->GetBufferPointer(), blob->GetBufferSize(), nullptr,
                             &g_depth_extract_cs)))
                setup_ok = false;
        }
        // D3D11 侧 motion 解码 CS（绕过从不写 cvt 的 D3D12 decode pass）
        if (setup_ok)
        {
            ComPtr<ID3DBlob> blob, err;
            const HRESULT chr = D3DCompile(g_motion_decode_d11_hlsl, std::strlen(g_motion_decode_d11_hlsl),
                                           nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0,
                                           &blob, &err);
            if (FAILED(chr) || !blob)
                setup_ok = false;
            else if (FAILED(g_d11dev->CreateComputeShader(
                             blob->GetBufferPointer(), blob->GetBufferSize(), nullptr,
                             &g_motion_decode_cs)))
                setup_ok = false;
        }
        // 静止死区变体（微小 motion 归零；触发 FSR 静止锁定）
        if (setup_ok)
        {
            ComPtr<ID3DBlob> blob, err;
            const D3D_SHADER_MACRO defs[] = {{"FFX12_MOTION_DEADZONE", "1"}, {nullptr, nullptr}};
            const HRESULT chr = D3DCompile(g_motion_decode_d11_hlsl, std::strlen(g_motion_decode_d11_hlsl),
                                           nullptr, defs, nullptr, "main", "cs_5_0", 0, 0,
                                           &blob, &err);
            if (FAILED(chr) || !blob)
                setup_ok = false;
            else if (FAILED(g_d11dev->CreateComputeShader(
                             blob->GetBufferPointer(), blob->GetBufferSize(), nullptr,
                             &g_motion_decode_dz_cs)))
                setup_ok = false;
        }
        // 不解码变体（Ffx12MotionDecode=0 时启用；让该开关真正生效）
        if (setup_ok)
        {
            ComPtr<ID3DBlob> blob, err;
            const D3D_SHADER_MACRO defs[] = {{"FFX12_MOTION_RAW", "1"}, {nullptr, nullptr}};
            const HRESULT chr = D3DCompile(g_motion_decode_d11_hlsl, std::strlen(g_motion_decode_d11_hlsl),
                                           nullptr, defs, nullptr, "main", "cs_5_0", 0, 0,
                                           &blob, &err);
            if (FAILED(chr) || !blob)
                setup_ok = false;
            else if (FAILED(g_d11dev->CreateComputeShader(
                             blob->GetBufferPointer(), blob->GetBufferSize(), nullptr,
                             &g_motion_raw_cs)))
                setup_ok = false;
        }
        // 合并变体（2026-11-27）：深度提取 + motion 默认解码，一次派发写完三张 UAV。
        // ★ 编译/建对象失败**不置 setup_ok=false**：它只值"少一次派发"，缺了就每帧退回
        //   上面两条独立派发（两条都还在）。为一个可选优化把整个 GPU 互操作判死，
        //   等于让所有机器丢掉整条 FSR 预处理路径 —— 与 §五.1（动作强度 ≤ 证据强度）相反。
        if (setup_ok)
        {
            ComPtr<ID3DBlob> blob, err;
            const HRESULT chr = D3DCompile(g_depth_motion_merged_hlsl,
                                           std::strlen(g_depth_motion_merged_hlsl),
                                           "ffx12_depth_motion_merged", nullptr, nullptr,
                                           "main", "cs_5_0", 0, 0, &blob, &err);
            if (FAILED(chr) || !blob)
            {
                // 把编译器的原话塞进 sdk_msgs：否则"为什么退回两次派发"只能靠猜。
                sdk_note(L"merged cs compile failed hr=0x%08X err=%S", static_cast<unsigned>(chr),
                         (err && err->GetBufferPointer()) ? static_cast<const char *>(err->GetBufferPointer())
                                                          : "(no message)");
            }
            else if (FAILED(g_d11dev->CreateComputeShader(
                             blob->GetBufferPointer(), blob->GetBufferSize(), nullptr,
                             &g_depth_motion_cs)) ||
                     !g_depth_motion_cs)
            {
                g_depth_motion_cs.Reset();
                sdk_note(L"merged cs create failed stage=init (退回两次派发)");
            }
            else
            {
                sdk_note(L"merged cs ready: depth+mv 单次派发");
            }
            // 2026-12-04：2-UAV 合并变体（默认 Fsr2UseReactiveMask=0 时省整图 reactive UAV 写）。
            // 同样可选：失败不置 setup_ok=false，退回上面的 3-UAV 合并变体或两次派发。
            ComPtr<ID3DBlob> blob2, err2;
            const D3D_SHADER_MACRO defs2[] = {{"FFX12_MERGED_NO_REACTIVE", "1"}, {nullptr, nullptr}};
            const HRESULT chr2 = D3DCompile(g_depth_motion_merged_hlsl,
                                            std::strlen(g_depth_motion_merged_hlsl),
                                            "ffx12_depth_motion_merged_2uav", defs2, nullptr,
                                            "main", "cs_5_0", 0, 0, &blob2, &err2);
            if (FAILED(chr2) || !blob2)
            {
                sdk_note(L"merged 2uav cs compile failed hr=0x%08X", static_cast<unsigned>(chr2));
            }
            else if (FAILED(g_d11dev->CreateComputeShader(
                             blob2->GetBufferPointer(), blob2->GetBufferSize(), nullptr,
                             &g_depth_motion_no_reactive_cs)) ||
                     !g_depth_motion_no_reactive_cs)
            {
                g_depth_motion_no_reactive_cs.Reset();
                sdk_note(L"merged 2uav cs create failed stage=init");
            }
            else
            {
                sdk_note(L"merged 2uav cs ready: depth+mv 无 reactive 写入");
            }
            // 2026-12-19：stencil 过滤 reactive 变体（仅保留 (st & 4)==0 的无深度半透明层）。
            // 失败不置 setup_ok=false，dispatch_gpu_shared 自动退回 3-UAV 未过滤变体。
            ComPtr<ID3DBlob> blob_st, err_st;
            const D3D_SHADER_MACRO defs_st[] = {{"FFX12_MERGED_STENCIL_REACTIVE", "1"}, {nullptr, nullptr}};
            const HRESULT chr_st = D3DCompile(g_depth_motion_merged_hlsl,
                                              std::strlen(g_depth_motion_merged_hlsl),
                                              "ffx12_depth_motion_merged_stencil_reactive", defs_st, nullptr,
                                              "main", "cs_5_0", 0, 0, &blob_st, &err_st);
            if (FAILED(chr_st) || !blob_st)
            {
                sdk_note(L"merged stencil reactive cs compile failed hr=0x%08X", static_cast<unsigned>(chr_st));
            }
            else if (FAILED(g_d11dev->CreateComputeShader(
                             blob_st->GetBufferPointer(), blob_st->GetBufferSize(), nullptr,
                             &g_depth_motion_stencil_reactive_cs)) ||
                     !g_depth_motion_stencil_reactive_cs)
            {
                g_depth_motion_stencil_reactive_cs.Reset();
                sdk_note(L"merged stencil reactive cs create failed stage=init");
            }
            else
            {
                sdk_note(L"merged stencil reactive cs ready: depth+mv+stencil-filtered reactive");
            }
            // 2026-12-19（优化 A）：带 PQ 解码的合并变体（可选优化：失败不影响 setup_ok，
            // dispatch_gpu_shared 会自动退回独立的 g_pq_decode_cs 派发）。
            {
                ComPtr<ID3DBlob> blob_pq2, err_pq2;
                const D3D_SHADER_MACRO defs_pq2[] = {
                    {"FFX12_MERGED_NO_REACTIVE", "1"},
                    {"FFX12_MERGED_PQ_DECODE", "1"}, {nullptr, nullptr}};
                const HRESULT chr_pq2 = D3DCompile(g_depth_motion_merged_hlsl,
                                                    std::strlen(g_depth_motion_merged_hlsl),
                                                    "ffx12_depth_motion_merged_2uav_pq",
                                                    defs_pq2, nullptr, "main", "cs_5_0", 0, 0,
                                                    &blob_pq2, &err_pq2);
                if (FAILED(chr_pq2) || !blob_pq2)
                {
                    sdk_note(L"merged 2uav pq cs compile failed hr=0x%08X", static_cast<unsigned>(chr_pq2));
                }
                else if (FAILED(g_d11dev->CreateComputeShader(
                                 blob_pq2->GetBufferPointer(), blob_pq2->GetBufferSize(), nullptr,
                                 &g_depth_motion_no_reactive_pq_cs)) ||
                         !g_depth_motion_no_reactive_pq_cs)
                {
                    g_depth_motion_no_reactive_pq_cs.Reset();
                    sdk_note(L"merged 2uav pq cs create failed stage=init");
                }
                else
                {
                    sdk_note(L"merged 2uav pq cs ready: depth+mv+pq decode");
                }
                ComPtr<ID3DBlob> blob_pq3, err_pq3;
                const D3D_SHADER_MACRO defs_pq3[] = {
                    {"FFX12_MERGED_STENCIL_REACTIVE", "1"},
                    {"FFX12_MERGED_PQ_DECODE", "1"}, {nullptr, nullptr}};
                const HRESULT chr_pq3 = D3DCompile(g_depth_motion_merged_hlsl,
                                                    std::strlen(g_depth_motion_merged_hlsl),
                                                    "ffx12_depth_motion_merged_stencil_pq",
                                                    defs_pq3, nullptr, "main", "cs_5_0", 0, 0,
                                                    &blob_pq3, &err_pq3);
                if (FAILED(chr_pq3) || !blob_pq3)
                {
                    sdk_note(L"merged stencil pq cs compile failed hr=0x%08X", static_cast<unsigned>(chr_pq3));
                }
                else if (FAILED(g_d11dev->CreateComputeShader(
                                 blob_pq3->GetBufferPointer(), blob_pq3->GetBufferSize(), nullptr,
                                 &g_depth_motion_stencil_reactive_pq_cs)) ||
                         !g_depth_motion_stencil_reactive_pq_cs)
                {
                    g_depth_motion_stencil_reactive_pq_cs.Reset();
                    sdk_note(L"merged stencil pq cs create failed stage=init");
                }
                else
                {
                    sdk_note(L"merged stencil pq cs ready: depth+mv+stencil-reactive+pq decode");
                }
            }
            // ST.2084 PQ ↔ 线性 HDR FP16 编解码 CS（Ffx12PqChain=1 时使用；失败不阻断建池，
            // ensure_pool 会因 CS 为空而自动回落原有直拷路径）。
            {
                ComPtr<ID3DBlob> blob_pqd, err_pqd;
                if (SUCCEEDED(D3DCompile(g_pq_decode_d11_hlsl, std::strlen(g_pq_decode_d11_hlsl),
                                         "ffx12_pq_decode", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                                         &blob_pqd, &err_pqd)) &&
                    blob_pqd &&
                    SUCCEEDED(g_d11dev->CreateComputeShader(blob_pqd->GetBufferPointer(),
                                                            blob_pqd->GetBufferSize(), nullptr,
                                                            &g_pq_decode_cs)) &&
                    g_pq_decode_cs)
                    sdk_note(L"pq decode cs ready: ST.2084 PQ -> FP16 scRGB");
                else
                {
                    g_pq_decode_cs.Reset();
                    sdk_note(L"pq decode cs compile/create failed");
                }
            }
            {
                ComPtr<ID3DBlob> blob_pqe, err_pqe;
                if (SUCCEEDED(D3DCompile(g_pq_encode_d11_hlsl, std::strlen(g_pq_encode_d11_hlsl),
                                         "ffx12_pq_encode", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                                         &blob_pqe, &err_pqe)) &&
                    blob_pqe &&
                    SUCCEEDED(g_d11dev->CreateComputeShader(blob_pqe->GetBufferPointer(),
                                                            blob_pqe->GetBufferSize(), nullptr,
                                                            &g_pq_encode_cs)) &&
                    g_pq_encode_cs)
                    sdk_note(L"pq encode cs ready: FP16 scRGB -> ST.2084 PQ");
                else
                {
                    g_pq_encode_cs.Reset();
                    g_pq_decode_cs.Reset();
                    sdk_note(L"pq encode cs compile/create failed");
                }
            }
            // 2026-12-19（超采样 1:1 AA）：Lanczos2 下采样 CS（SDR 通用与 HDR 线性+PQ 编码两变体）。
            // 失败不阻断 setup_ok：超采样路径在 ensure_pool 会因 CS 缺失而 fail-open。
            {
                ComPtr<ID3DBlob> blob_ds, err_ds;
                if (SUCCEEDED(D3DCompile(g_downsample_d11_hlsl, std::strlen(g_downsample_d11_hlsl),
                                         "ffx12_downsample", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                                         &blob_ds, &err_ds)) &&
                    blob_ds &&
                    SUCCEEDED(g_d11dev->CreateComputeShader(blob_ds->GetBufferPointer(),
                                                            blob_ds->GetBufferSize(), nullptr,
                                                            &g_downsample_cs)) &&
                    g_downsample_cs)
                    sdk_note(L"downsample cs ready: Lanczos2 SDR");
                else
                {
                    g_downsample_cs.Reset();
                    sdk_note(L"downsample cs compile/create failed");
                }
            }
            {
                ComPtr<ID3DBlob> blob_dsp, err_dsp;
                if (SUCCEEDED(D3DCompile(g_downsample_pq_encode_d11_hlsl,
                                         std::strlen(g_downsample_pq_encode_d11_hlsl),
                                         "ffx12_downsample_pq_encode", nullptr, nullptr, "main",
                                         "cs_5_0", 0, 0, &blob_dsp, &err_dsp)) &&
                    blob_dsp &&
                    SUCCEEDED(g_d11dev->CreateComputeShader(blob_dsp->GetBufferPointer(),
                                                            blob_dsp->GetBufferSize(), nullptr,
                                                            &g_downsample_pq_encode_cs)) &&
                    g_downsample_pq_encode_cs)
                    sdk_note(L"downsample pq encode cs ready: Lanczos2 + ST.2084");
                else
                {
                    g_downsample_pq_encode_cs.Reset();
                    sdk_note(L"downsample pq encode cs compile/create failed");
                }
            }
        }
        if (setup_ok)
        {
            // b0 常数缓冲已改为**每实例**在 ensure_pool 里创建（P2）：depth 提取与 motion
            // 解码共用 b0.x，全局一份时两个实例会互相把对方的值刷进同一缓冲。
            // 注意这里不再因 b0 创建失败而影响 ready 判定——旧实现即使 CreateBuffer 失败
            // 也照样置 ready=true，故行为等价。
            g_gpu_interop_ready = true;
            g_shared_fence_value = 0;
            sdk_note(L"gpu interop ready stage=init (NT shared handles + D3D11.4 fence)");
        }
        else
        {
            g_gpu_interop_ready = false;
            sdk_note(L"gpu interop unavailable stage=init");
            g_shared_fence.Reset();
            g_shared_fence11.Reset();
            g_d11_5.Reset();
            g_depth_extract_cs.Reset();
        }
    }
    if (g_gpu_interop_ready)
    {
        for (On12CommandSlot &slot : g_on12_command_slots)
        {
            if (FAILED(g_d12dev->CreateCommandAllocator(active_queue_type,
                                                         IID_PPV_ARGS(&slot.allocator))) ||
                FAILED(g_d12dev->CreateCommandList(0, active_queue_type,
                                                    slot.allocator.Get(), nullptr,
                                                    IID_PPV_ARGS(&slot.list))) ||
                FAILED(slot.list->Close()))
            {
                sdk_note(L"command ring creation failed stage=init");
                return false;
            }
            slot.fence_value = 0;
        }
        g_on12_command_slot_cursor = 0;
    }

    // Load the known-good ffx-api provider and select exactly the configured
    // effect version.  Do not silently fall back: a version mismatch must fail
    // open to the game's native path rather than alter the temporal baseline.
    if (sdk_dll_path == nullptr || sdk_dll_path[0] == L'\0')
    {
        sdk_note(L"ffx-api path missing stage=runtime");
        return false;
    }
    // 路由可能把 SDK 路径从默认 4.1.1 切到 402c（RDNA2/N 卡 16-50/Intel Arc）。
    // 切换时从 preload 候选缓存取句柄（候选已在 OptiScaler hook 装好前装载，
    // 避免 LoadLibrary 被劫持 err=18 → 4070 Super 实测）；缓存未命中才兜底 LoadLibrary。
    if (g_sdk_module != nullptr && g_sdk_loaded_path == sdk_dll_path)
    {
        // 路径一致：复用当前句柄
    }
    else
    {
        HMODULE target = nullptr;
        // 起：候选缓存优先（preload 的干净句柄，防 OptiScaler hook 劫持 err=18），
        // 缓存未命中才 LoadLibrary 兜底（Auto402c=0 手动路径场景：与 OptiScaler 模块对齐）。
        // 曾尝试统一 LoadLibrary——破坏手动接管，回滚恢复本逻辑。
        for (const PreloadEntry &e : g_preloaded)
        {
            if (e.path == sdk_dll_path)
            {
                target = e.module;
                break;
            }
        }
        if (target == nullptr)
            target = LoadLibraryW(sdk_dll_path); // 候选外路径兜底
        if (target == nullptr)
        {
            sdk_note(L"LoadLibrary ffx-api failed err=%lu stage=runtime",
                     static_cast<unsigned long>(GetLastError()));
            return false;
        }
        if (g_sdk_module != nullptr)
            FreeLibrary(g_sdk_module); // 释放旧主句柄（切换）
        g_sdk_module = target;
        g_sdk_loaded_path = sdk_dll_path;
    }
    g_runtime.create = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(g_sdk_module, "ffxCreateContext"));
    g_runtime.destroy = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(g_sdk_module, "ffxDestroyContext"));
    g_runtime.dispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(g_sdk_module, "ffxDispatch"));
    g_runtime.query = reinterpret_cast<PfnFfxQuery>(GetProcAddress(g_sdk_module, "ffxQuery"));
    g_runtime.configure = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(g_sdk_module, "ffxConfigure"));
    if (!g_runtime.create || !g_runtime.destroy || !g_runtime.dispatch || !g_runtime.query || !g_runtime.configure)
    {
        sdk_note(L"ffx-api export resolve failed stage=runtime");
        FreeLibrary(g_sdk_module);
        g_sdk_module = nullptr;
        g_runtime = {};
        return false;
    }
    std::uint64_t version_count = 0;
    ffxQueryDescGetVersions query {};
    query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    query.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    query.device = g_d12dev.Get();
    query.outputCount = &version_count;
    if (g_runtime.query(nullptr, reinterpret_cast<ffxQueryDescHeader *>(&query)) != FFX_API_RETURN_OK ||
        version_count == 0 || version_count > 64)
    {
        sdk_note(L"ffx-api version query failed count=%llu stage=runtime", version_count);
        FreeLibrary(g_sdk_module);
        g_sdk_module = nullptr;
        g_runtime = {};
        return false;
    }
    std::vector<std::uint64_t> version_ids(static_cast<std::size_t>(version_count));
    std::vector<const char *> version_names(static_cast<std::size_t>(version_count));
    std::uint64_t version_capacity = version_count;
    query.outputCount = &version_capacity;
    query.versionIds = version_ids.data();
    query.versionNames = version_names.data();
    if (g_runtime.query(nullptr, reinterpret_cast<ffxQueryDescHeader *>(&query)) != FFX_API_RETURN_OK)
    {
        sdk_note(L"ffx-api version enumerate failed stage=runtime");
        FreeLibrary(g_sdk_module);
        g_sdk_module = nullptr;
        g_runtime = {};
        return false;
    }
    g_sdk_version_id = 0;
    // （N 卡降级）：大版本前缀匹配，无匹配时自动降级 4→3→2。
    // 例：N 卡上 4.1.1 provider 的 GET_VERSIONS 列表不含 "4.x"（provider 按 GPU 能力过滤：
    // FSR4 仅 RDNA4/RDNA3 dGPU 官方支持），请求 4.x 应自动回落 3.1.5（理论预期），
    // 而非硬失败导致每帧 DISPATCH_FAILED。降级结果同步 OSD 显示名，避免误导。
    std::string matched_name;
    std::string prefix = g_sdk_version_prefix; // "4."/"3."/"2."
    while (!prefix.empty() && g_sdk_version_id == 0)
    {
        for (std::uint64_t i = 0; i < version_capacity; ++i)
        {
            if (version_names[i] != nullptr &&
                std::strncmp(version_names[i], prefix.c_str(), prefix.size()) == 0)
            {
                g_sdk_version_id = version_ids[i];
                matched_name = version_names[i];
                break;
            }
        }
        if (g_sdk_version_id == 0)
        {
            if (prefix == "4.")
            {
                prefix = "3.";
                sdk_note(L"ffx-api version 4.x unavailable on this GPU, falling back to 3.x");
            }
            else if (prefix == "3.")
            {
                prefix = "2.";
                sdk_note(L"ffx-api version 3.x unavailable on this GPU, falling back to 2.x");
            }
            else
            {
                break; // 2.x 也无匹配
            }
        }
    }
    if (g_sdk_version_id == 0)
    {
        sdk_note(L"requested ffx-api version unavailable stage=runtime");
        FreeLibrary(g_sdk_module);
        g_sdk_module = nullptr;
        g_runtime = {};
        return false;
    }
    // 显示名按实际匹配版本（含降级）更新，OSD 如实反映
    if (!matched_name.empty())
    {
        g_sdk_matched_name = matched_name;
        const char major = matched_name[0];
        if (major == '4')
            g_version_name = "ffx12/FSR4";
        else if (major == '3')
            g_version_name = "ffx12/FSR3";
        else if (major == '2')
            g_version_name = "ffx12/FSR2";
    }


    g_active.store(true, std::memory_order_release);
    return true;
}

bool init(ID3D11Device *game_device, const wchar_t *sdk_dll_path)
{
    std::lock_guard<std::timed_mutex> lock(g_mutex);
    return init_locked(game_device, sdk_dll_path);
}

void shutdown()
{
    // 先置停机标志再取锁：这样正在等 g_mutex 的 dispatch() 拿到锁后会立刻退出，
    // 而不是继续使用即将被释放的 D3D12 资源。
    g_shutting_down.store(true, std::memory_order_release);

    // ⚠️ 必须带超时取锁，不能无限等 —— 这是"游戏窗口关了、进程不退出"的根因。
    //
    // dispatch() 是**全程持 g_mutex** 的，中间有 Wait(v_prev) / ctx4->Wait 等 GPU fence
    // 阻塞等待。退出时渲染线程若正卡在这些等待里，它就持着 g_mutex 不放；
    // g_shutting_down 只能拦住"还没进 dispatch"的线程，拦不住**已经在里面**的那个。
    // 旧实现用 lock_guard 无限等待 → 进程永久挂死。
    // 实测证据（2026-09-18，修复 shutdown_trace 的共享模式后首次拿到）：
    //   [SHUTDOWN] final_shutdown_begin
    //   （再无 final_shutdown_end）
    //
    // 拿不到锁就直接放弃释放：进程已在退出路径，句柄与设备资源交 OS 回收。
    // 拿不到锁时**绝不能**继续往下走 —— 下面的 Reset() 会与仍在使用这些资源的
    // 渲染线程并发，那是 use-after-free。
    std::unique_lock<std::timed_mutex> lock(g_mutex, std::defer_lock);
    if (!lock.try_lock_for(std::chrono::milliseconds(500)))
    {
        return;
    }

    if (!g_active.exchange(false, std::memory_order_acq_rel))
    {
        return;
    }
    g_pq_chain_active.store(false, std::memory_order_relaxed);
    for (SdkContext &sc : g_sdk_ctxs)
    {
        // P2：整套 GPU 互操作资源挂在实例上 —— 不释放就是"每实例约 68MB 显存"的泄漏。
        // 停机路径不尝试落地挂起帧（进程在退出，且设备可能已不可用），直接丢弃。
        drop_instance_pending(sc.res);
        release_instance_res(sc);
        if (sc.created)
            destroy_context(sc);
    }
    g_sdk_ctxs.clear();
    g_mirror_color_tex.Reset();
    g_mirror_output_tex.Reset();
    release_shared(g_tex_depth);
    g_depth_extract_cs.Reset();
    g_motion_decode_cs.Reset();
    g_motion_decode_dz_cs.Reset();
    g_motion_raw_cs.Reset();
    g_depth_motion_cs.Reset();
    g_depth_motion_no_reactive_cs.Reset();
    g_depth_motion_stencil_reactive_cs.Reset();
    g_depth_motion_no_reactive_pq_cs.Reset();
    g_depth_motion_stencil_reactive_pq_cs.Reset();
    g_pq_decode_cs.Reset();
    g_pq_encode_cs.Reset();
    g_downsample_cs.Reset();
    g_downsample_pq_encode_cs.Reset();
    g_shared_fence.Reset();
    g_shared_fence11.Reset();
    g_d11_5.Reset();
    g_shared_fence_value = 0;
    g_gpu_interop_ready = false;
    g_active.store(false, std::memory_order_release);
    if (g_fence_event)
    {
        CloseHandle(g_fence_event);
        g_fence_event = nullptr;
    }
    g_fence.Reset();
    g_cmdlist.Reset();
    g_cmdlist_open = false;
    g_allocator.Reset();
    for (On12CommandSlot &slot : g_on12_command_slots)
    {
        slot.list.Reset();
        slot.allocator.Reset();
        slot.fence_value = 0;
    }
    g_on12_command_slot_cursor = 0;
    reset_optiscaler_time_state();
    g_on12dev.Reset();
    g_uses_on12_queue = false;
    g_gpu_only_transport_available = false;
    g_queue.Reset();
    g_queue_type_name.store("direct", std::memory_order_relaxed);
    g_d12dev.Reset();
    // preload 缓存：**每个**候选句柄都要释放。旧实现只 FreeLibrary(g_sdk_module)，
    // 而 g_sdk_module 只是 g_preloaded 里第一个命中项，其余候选（默认 4.1.1 + 402c
    // 两个）的句柄永久泄漏。g_sdk_module 就是其中一个元素，故整表释放即可，
    // 之后必须置空以免重复释放。
    // 进程终止（DllMain detach 且 lpReserved != nullptr）时不能释放：已持有 loader lock。
    if (!g_process_exiting.load(std::memory_order_acquire))
    {
        // 去重：同一 DLL 以不同路径被 LoadLibrary 两次会返回同一 HMODULE
        // （引用计数 +1），按条目逐个 FreeLibrary 会重复释放。
        std::vector<HMODULE> freed;
        freed.reserve(g_preloaded.size());
        for (const PreloadEntry &entry : g_preloaded)
        {
            if (entry.module == nullptr)
                continue;
            if (std::find(freed.begin(), freed.end(), entry.module) != freed.end())
                continue;
            freed.push_back(entry.module);
            FreeLibrary(entry.module);
        }
    }
    g_preloaded.clear();
    g_sdk_module = nullptr;
    g_runtime = {};
    g_sdk_version_id = 0;
    // b0 缓存（含其失效）已随实例资源一起释放/失效，见 release_instance_res。
}

bool active()
{
    return g_active.load(std::memory_order_relaxed);
}

// 设备移除恢复（recover_device_removed_locked）：放弃当前 D3D12/互操作后端并复位活动标志，
// 下一次 dispatch 惰性重建（新设备/队列/共享纹理/FFX context）。
// 坏设备上不调用 runtime.destroy（可能 AV）；旧 context 随进程回收（一次事故级泄漏可接受）。
// 调用方必须已持有 g_mutex（dispatch 路径）。
void recover_device_removed_locked()
{
    if (!g_active.load(std::memory_order_relaxed))
        return;
    g_active.store(false, std::memory_order_release);
    g_pq_chain_active.store(false, std::memory_order_relaxed);
    sdk234_step("recover device removed");
    for (SdkContext &sc : g_sdk_ctxs)
    {
        if (sc.created && g_runtime.destroy)
        {
            try
            {
                g_runtime.destroy(&sc.ctx, nullptr);
            }
            catch (...)
            {
            }
        }
        sc.ctx = nullptr;
        sc.created = false;
        // P2：整套实例资源也必须释放（纹理 + ctx4 + pending 引用都挂在实例上）。
        // 设备已移除，pending 帧不可能再完成 —— 先丢弃再释放，避免对着旧 fence 白等。
        drop_instance_pending(sc.res);
        release_instance_res(sc);
    }
    g_sdk_ctxs.clear();
    g_mirror_color_tex.Reset();
    g_mirror_output_tex.Reset();
    release_shared(g_tex_depth);
    g_shared_fence.Reset();
    g_shared_fence11.Reset();
    if (g_shared_fence_handle)
    {
        CloseHandle(g_shared_fence_handle);
        g_shared_fence_handle = nullptr;
    }
    g_d11_5.Reset();
    g_depth_extract_cs.Reset();
    g_motion_decode_cs.Reset();
    g_motion_decode_dz_cs.Reset();
    g_motion_raw_cs.Reset();
    g_depth_motion_cs.Reset();
    g_depth_motion_no_reactive_cs.Reset();
    g_depth_motion_stencil_reactive_cs.Reset();
    g_depth_motion_no_reactive_pq_cs.Reset();
    g_depth_motion_stencil_reactive_pq_cs.Reset();
    g_pq_decode_cs.Reset();
    g_pq_encode_cs.Reset();
    g_downsample_cs.Reset();
    g_downsample_pq_encode_cs.Reset();
    g_gpu_interop_ready = false;
    g_shared_fence_value = 0;
    g_d12dev.Reset();
    g_queue.Reset();
    g_queue_type_name.store("direct", std::memory_order_relaxed);
    g_allocator.Reset();
    g_cmdlist.Reset();
    g_fence.Reset();
    if (g_fence_event)
    {
        CloseHandle(g_fence_event);
        g_fence_event = nullptr;
    }
    for (On12CommandSlot &slot : g_on12_command_slots)
        slot = On12CommandSlot {};
    g_on12_command_slot_cursor = 0;
    reset_optiscaler_time_state();
    g_on12_direct_dispatch_count.store(0, std::memory_order_relaxed);

    // pending 帧状态已在上面随实例资源一起丢弃（P2）：它持有旧设备的 output_target 与
    // 游戏 context（均为 AddRef 的 ComPtr）。旧实现只清纹理/队列，这两个引用留到下一次
    // submit/complete 才可能被清，而那时缓存的 ctx4/fence 已是新设备，Wait 会对着不存在
    // 的 fence 走一遍并白等。设备已移除，pending 帧不可能再完成。
    // b0 缓存（含其失效）随 release_instance_res 一起处理。
}

bool dispatch(const FrameInput &input, ID3D11DeviceContext *game_context, std::uint64_t instance_key)
{
    // 【诊断】PerfProbe：本函数 = 每游戏帧一次的 upscale 调用 ⇒ 它就是**帧边界**
    // （Present 钩子在本机直连模式下默认不装，见 swapchain_present_hook_needed()）。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_probe::Scope perf_scope(perf_probe::Segment::upscale_dispatch);
    perf_probe::note_frame(perf_probe::FrameSource::upscale);
    perf_probe::maybe_flush();
#endif
    // 停机中：立即返回，不取 g_mutex、不碰 D3D12 资源。
    // 在取锁**之前**判定是必须的——shutdown() 可能已持锁在释放资源，此时再进来等锁
    // 只会白等，拿到锁之后用的还是已被 Reset 的 ComPtr。
    if (g_shutting_down.load(std::memory_order_acquire))
        return false;
    std::lock_guard<std::timed_mutex> lock(g_mutex);
    // 拿到锁后再判一次：等锁期间 shutdown() 可能已经开始。
    if (g_shutting_down.load(std::memory_order_acquire))
        return false;
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    // ★ T-6 分流点（SDS §3.3.2）：ngx 模式下 D3D12 / FFX 完全不初始化。
    //   位置硬约束：必须在二次 shutdown 判之后、t_dispatch_start 之前。
    //   绝不能插在上方 if 的条件行与它唯一的 return false 之间——那样会被吞成 body，
    //   编译零警告但所有 dispatch 恒返回 false（本项目第 4 类 BLOCKER 的典型形态）。
    //
    // g_backend 与 BackendKind 都是 ffx12 的符号，且本块就贴在 ffx12::dispatch() 体内，
    // 与 g_backend 的存储（同一 TU 的匿名命名空间，Ffx12Backend.cpp:379）处于同一作用域
    // ⇒ 可直接裸写。若哪天这段被挪到别的 TU，必须改写成
    //   ffx12::backend() == ffx12::BackendKind::Ngx
    if (g_backend == BackendKind::Ngx)
    {
        // ★ 复刻 native 路径下游（本函数内、分流点之后）的两道判空。不能靠共用：分流后
        //   native 的判空不可达，而这里的失败形态是 return false（fail-open），不是崩溃。
        //   B-1：四个尺寸任一为 0 ⇒ CopyResource / CreateTexture2D 都不接受。
        if (game_context == nullptr || input.color == nullptr || input.depth == nullptr ||
            input.motion == nullptr || input.output_target == nullptr)
            return false;
        if (input.render_w == 0 || input.render_h == 0 ||
            input.display_w == 0 || input.display_h == 0)
            return false;

        // ★ 这里只有这一行。初始化在 ngx::dispatch 内部完成（懒初始化）。
        //   不得在此调 ngx::init —— 公开 init() 已在计划第十稿取消。
        const bool ok = ngx::dispatch(input, game_context, instance_key);
        // 2026-12-18（NPC 名牌分流）：NGX（DLSS）写完 output_target 后叠回本帧 OverlayRT。
        // 只改本文件不碰 NgxBackend.cpp（NgxShapeGuardTest 对 NgxBackend.cpp 行数有基线约束）。
        // 所有权约定：ok=true 时后端接管 token；ok=false 时**不**丢弃 token，由调用方回退处理。
        if (ok && input.output_target != nullptr && input.overlay_token != 0 &&
            g_overlay_composite_fn != nullptr)
        {
            g_overlay_composite_fn(game_context, input.output_target, input.overlay_token);
        }

        // 统计口径：不是与 native 完全同口径，而是「计数一致、rc 只记最终值」。
        // native 路径在下方两行写这两个全局；ngx 模式下那两行不可达，故本分支自己写一次。
        // kFfxDispatchOk 不存在（全仓库只有 kFfxDispatchNotReached，Ffx12Backend.cpp:316）。
        // 成功用 0（与 FFX_API_RETURN_OK 同值），失败沿用既有哨兵。
        g_dispatch_counter.fetch_add(1, std::memory_order_relaxed);
        g_last_ffx_dispatch_rc.store(ok ? 0 : kFfxDispatchNotReached, std::memory_order_relaxed);
        return ok;
    }
#endif
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t_dispatch_start = qpc_us();
#endif
    g_dispatch_counter.fetch_add(1, std::memory_order_relaxed);
    g_last_ffx_dispatch_rc.store(kFfxDispatchNotReached, std::memory_order_relaxed);
#if defined(FFX12_DEBUG_STEPS)
    std::printf("[sdk234] dispatch enter active=%d\n", g_active.load(std::memory_order_relaxed) ? 1 : 0);
    std::fflush(stdout);
#endif
    if (game_context == nullptr || input.color == nullptr || input.depth == nullptr ||
        input.motion == nullptr || input.output_target == nullptr)
        return false;
    if (input.render_w == 0 || input.render_h == 0 || input.display_w == 0 || input.display_h == 0)
        return false;

    // 懒初始化：用游戏 context 的设备 + 配置的 DLL 路径（调用方已持锁）
    if (!g_active.load(std::memory_order_relaxed))
    {
        ID3D11Device *device = nullptr;
        game_context->GetDevice(&device);
        if (device == nullptr || g_sdk_path.empty())
            return false;
        if (!init_locked(device, g_sdk_path.c_str()))
            return false;
    }
#if defined(FFX12_DEBUG_STEPS)
    std::printf("[sdk234] init done, ensuring pool %ux%u -> %ux%u\n", input.render_w, input.render_h,
                input.display_w, input.display_h);
    std::fflush(stdout);
#endif

    // 设备移除检测（P0-3 可观测性）：D3D12/D3D11 任一侧移除即失败并留痕
    if (g_d12dev)
    {
        const HRESULT drr = g_d12dev->GetDeviceRemovedReason();
        if (FAILED(drr))
        {
            sdk_note(L"dispatch device-removed d3d12 reason=0x%08X stage=entry",
                     static_cast<unsigned>(drr));
            recover_device_removed_locked(); // 放弃后端，下次 dispatch 惰性重建
            return false;
        }
    }
    if (g_d11dev)
    {
        const HRESULT drr11 = g_d11dev->GetDeviceRemovedReason();
        if (FAILED(drr11))
        {
            sdk_note(L"dispatch device-removed d3d11 reason=0x%08X stage=entry",
                     static_cast<unsigned>(drr11));
            recover_device_removed_locked();
            return false;
        }
    }
    // P2：**先取实例槽位，再按实例建池**（池是挂在实例上的）。
    // 每实例独立 context（全部实例接管；实例重建=新 key→新 context=隐式 reset）
    SdkContext *sc = ctx_for_key(instance_key);
    if (!sc)
    {
        sdk_note(L"ctx slot exhausted stage=ctx");
        return false;
    }
    // 尺寸变化时重建**该实例**的共享池（P2：判等键在 res.rw/rh/dw/dh 上，按实例隔离，
    // 甲实例的尺寸变化不再重建乙实例的纹理）
    if (!ensure_pool(input, *sc))
    {
        sdk_note(L"ensure_pool failed render=%ux%u->%ux%u stage=pool",
                 input.render_w, input.render_h, input.display_w, input.display_h);
        return false;
    }
    sdk234_step("pool ok");
    // FSR context 的 maxRenderSize 只在创建时定 ⇒ 尺寸变了必须重建 context；
    // 2026-12-19：PQ 线性链开关变化会改创建的 HDR/NON_LINEAR 标志，同样必须重建 context。
    bool ctx_recreated = false;
    if (sc->created && (sc->rw != input.render_w || sc->rh != input.render_h ||
                    sc->dw != input.display_w || sc->dh != input.display_h ||
                    sc->pq_linear_ctx != sc->res.pq_linear_active))
    {
        // 诊断（默认关）：context 重建 ⇒ FSR 历史清零 + 下一帧 reset。
        if (instance_diag_note_allowed())
        {
            sdk_note(L"inst ctx recreate inst=%llu old=%ux%u->%ux%u new=%ux%u->%ux%u recreates=%llu",
                     static_cast<unsigned long long>(instance_key),
                     sc->rw, sc->rh, sc->dw, sc->dh,
                     input.render_w, input.render_h, input.display_w, input.display_h,
                     static_cast<unsigned long long>(g_ctx_recreates));
        }
        destroy_context(*sc);
        ++g_ctx_recreates;
        ctx_recreated = true;
    }
    if (!create_context(*sc))
    {
        sdk_note(L"create_context failed render=%ux%u->%ux%u stage=ctx",
                 input.render_w, input.render_h, input.display_w, input.display_h);
        return false;
    }
    sdk234_step("ctx ok");
    if (ctx_recreated || sc->rw != sc->res.rw || sc->rh != sc->res.rh ||
        sc->dw != sc->res.dw || sc->dh != sc->res.dh)
    {
        sc->rw = sc->res.rw;
        sc->rh = sc->res.rh;
        sc->dw = sc->res.dw;
        sc->dh = sc->res.dh;
        sc->pq_linear_ctx = sc->res.pq_linear_active;
        sc->first = true;
    }
    const bool reset = input.reset || sc->first;
    g_last_reset = reset;
    sc->first = false;

    if (!g_gpu_interop_ready)
    {
        sdk_note(L"gpu interop unavailable stage=dispatch");
        return false;
    }
    // 异步模式：先完成**本实例**上一帧的挂起（防异常路径堆积——若 Present 未被调用，
    // 本实例下一帧 dispatch 前强制交接；正常路径无挂起，立即返回）。
    // P2：pending 按实例 —— 不再顺手落地别的实例（那是 Present 前 finish_pending 的职责）。
    if (g_async_upscale && sc->res.pending)
    {
        if (!finish_instance(*sc))
            return false;
    }
    const bool ok = dispatch_gpu_shared(input, game_context, *sc, reset);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    // 计时统计（仅诊断构建编译）：prep/submit 在 dispatch_gpu_shared 内分记；此处记 total
    // （异步=提交即返，同步=含等待+拷贝）。wait/copy 在 finish_instance 内记。
    {
        const std::uint64_t t_now = qpc_us();
        g_timing.total_us.fetch_add(t_now - t_dispatch_start, std::memory_order_relaxed);
        const std::uint32_t n =
            g_timing.frames.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n == 8 || (n % 512) == 0)
        {
            const std::uint32_t avg_pw =
                (std::uint32_t)(g_timing.prep_wait_us.load(std::memory_order_relaxed) / n);
            const std::uint32_t avg_pc =
                (std::uint32_t)(g_timing.prep_cs_us.load(std::memory_order_relaxed) / n);
            const std::uint32_t avg_pf =
                (std::uint32_t)(g_timing.prep_flush_us.load(std::memory_order_relaxed) / n);
            const std::uint32_t avg_p =
                (std::uint32_t)(g_timing.prep_us.load(std::memory_order_relaxed) / n);
            const std::uint32_t avg_sig =
                (std::uint32_t)(g_timing.signal_us.load(std::memory_order_relaxed) / n);
            const std::uint32_t avg_w12 =
                (std::uint32_t)(g_timing.wait12_us.load(std::memory_order_relaxed) / n);
            const std::uint32_t avg_s =
                (std::uint32_t)(g_timing.submit_us.load(std::memory_order_relaxed) / n);
            const std::uint32_t avg_w =
                (std::uint32_t)(g_timing.wait_us.load(std::memory_order_relaxed) / n);
            const std::uint32_t avg_c =
                (std::uint32_t)(g_timing.copy_us.load(std::memory_order_relaxed) / n);
            const std::uint32_t avg_t =
                (std::uint32_t)(g_timing.total_us.load(std::memory_order_relaxed) / n);
            sdk_note(L"timing async=%d pwait=%uus pcs=%uus pflush=%uus sig=%uus w12=%uus submit=%uus wait=%uus copy=%uus total=%uus frames=%u",
                     g_async_upscale ? 1 : 0, avg_pw, avg_pc, avg_pf, avg_sig, avg_w12, avg_s, avg_w, avg_c, avg_t, n);
            g_timing.prep_wait_us.store(0, std::memory_order_relaxed);
            g_timing.prep_cs_us.store(0, std::memory_order_relaxed);
            g_timing.prep_flush_us.store(0, std::memory_order_relaxed);
            g_timing.prep_us.store(0, std::memory_order_relaxed);
            g_timing.signal_us.store(0, std::memory_order_relaxed);
            g_timing.wait12_us.store(0, std::memory_order_relaxed);
            g_timing.submit_us.store(0, std::memory_order_relaxed);
            g_timing.wait_us.store(0, std::memory_order_relaxed);
            g_timing.copy_us.store(0, std::memory_order_relaxed);
            g_timing.total_us.store(0, std::memory_order_relaxed);
            g_timing.frames.store(0, std::memory_order_relaxed);
        }
    }
#endif
    return ok;
}

void set_async_upscale(bool enable)
{
    std::lock_guard<std::timed_mutex> lock(g_mutex);
    // 切换时若从异步切回同步且存在挂起，立即丢弃**全部实例**的挂起（避免 pending 泄漏）
    if (!enable)
    {
        for (SdkContext &sc : g_sdk_ctxs)
        {
            if (sc.res.pending)
                drop_instance_pending(sc.res);
        }
    }
    g_async_upscale = enable;
}

void set_overlay_callbacks(OverlayCompositeFn composite_fn, OverlayDiscardFn discard_fn)
{
    // 启动期配置（load_config 调用一次）；运行期只读，无需加锁。
    g_overlay_composite_fn = composite_fn;
    g_overlay_discard_fn = discard_fn;
}

void set_instance_diag(bool enable)
{
    // 只读标志 + 计数上限；不加锁（桥在 load_config 里调用一次，启动后固定）。
    g_instance_diag = enable;
    g_instance_diag_notes.store(0, std::memory_order_relaxed);
}

void set_zero_copy(bool enable)
{
    // 同 set_instance_diag：不加锁 —— 桥在 load_config 按 ini 值调用一次；注入门禁判为「不注入」时
    // 再调一次 false（三种原因：厂商不支持 / 后端非 native / 异步交叠），语义都是「关掉请求位」，
    // 与桥侧注入判据同源。两次都实际早于首个 dispatch；即便并发也只写原子位，最坏一帧旧值。
    g_zero_copy.store(enable, std::memory_order_relaxed);
    if (!enable)
    {
        // 关掉时把"最近一次结果"同步复位，否则低频日志仍会显示上一轮 zc_in=1
        g_zc_last_in.store(false, std::memory_order_relaxed);
        g_zc_last_in_cached.store(false, std::memory_order_relaxed);
        g_zc_reason.store("off", std::memory_order_relaxed);
    }
}

bool zero_copy_enabled()
{
    // ★ 不取 g_mutex：dispatch_gpu_shared 在持有它时调用本函数，而它是 std::timed_mutex
    //   （非递归）——这里再加锁会自锁。参与判断的配置值都是启动期写入、运行期只读的，
    //   无锁读取不会读到"半初始化"的值（最坏是切换瞬间的一帧旧值，下帧即正确）。
    // 为什么要求 native + 同步：ngx 后端根本不初始化 D3D12（无 g_d12dev/g_queue）；
    // 异步交叠的 pending 会让游戏在 FFX 真正读这张纹理前就去渲染下一帧（覆写）。
    return g_zero_copy.load(std::memory_order_relaxed) &&
        g_backend == BackendKind::Native && !g_async_upscale &&
        g_d12dev != nullptr && g_queue != nullptr;
}

// 零拷贝「可注入」判据（2026-11-28）：注入前先问「后端会不会真的用这张共享纹理」。
// 与 zero_copy_enabled() 的分工：那个是**运行期**能不能用（还要求设备/队列就绪），
// 这个是**启动期**该不该注入（只看后端类型与异步模式）。
bool zero_copy_injectable(bool &backend_native, bool &async_overlap)
{
    // 不取 g_mutex：后端持锁时会 CreateTexture2D 重入桥的创建钩子，同线程取非递归 timed_mutex = 死锁。
    // 也不要求 g_d12dev/g_queue 就绪：纹理创建远早于后端 init，那样会恒 false ⇒ 永不注入。
    backend_native = g_backend == BackendKind::Native;
    async_overlap = g_async_upscale;
    return backend_native && !async_overlap;
}

bool zero_copy_requested()
{
    return g_zero_copy.load(std::memory_order_relaxed);
}

// ---- 输出零拷贝（Ffx12ZeroCopyOutput，2026-11-28，Stage 2）----
void set_zero_copy_output(bool enable)
{
    // 与 set_zero_copy 完全同构：不加锁（桥在 load_config 调一次；厂商门禁判 deny 时再调一次
    // false）。两次都实际早于首个 dispatch；即便并发也只是写原子位，最坏一帧读到旧值。
    g_zero_copy_output.store(enable, std::memory_order_relaxed);
    if (!enable)
    {
        // 关掉时同步复位「最近一次结果」，否则低频日志仍会显示上一轮的 zc_out=1
        g_zc_last_out.store(false, std::memory_order_relaxed);
        g_zc_out_reason.store("off", std::memory_order_relaxed);
    }
}

bool zero_copy_output_requested()
{
    return g_zero_copy_output.load(std::memory_order_relaxed);
}

bool zero_copy_last_out()
{
    return g_zc_last_out.load(std::memory_order_relaxed);
}

const char *zero_copy_reason_out()
{
    return g_zc_out_reason.load(std::memory_order_relaxed);
}

bool async_upscale_enabled()
{
    std::lock_guard<std::timed_mutex> lock(g_mutex);
    return g_async_upscale;
}

void set_compute_queue(bool enable)
{
    g_compute_queue.store(enable, std::memory_order_relaxed);
}

const char *queue_type_name()
{
    return g_queue_type_name.load(std::memory_order_relaxed);
}

bool zero_copy_last_in()
{
    return g_zc_last_in.load(std::memory_order_relaxed);
}

bool zero_copy_last_in_cached()
{
    return g_zc_last_in_cached.load(std::memory_order_relaxed);
}

const char *zero_copy_reason()
{
    return g_zc_reason.load(std::memory_order_relaxed);
}

bool finish_pending()
{
    std::lock_guard<std::timed_mutex> lock(g_mutex);
    // P2：pending 按实例 —— Present 前必须**收全部**实例（原先全局单槽，一次只收一个）
    return finish_all_instances();
}


const char *selected_version_name()
{
    return g_version_name.empty() ? "?" : g_version_name.c_str();
}

const char *matched_version_name()
{
    return g_sdk_matched_name.empty() ? "?" : g_sdk_matched_name.c_str();
}

void set_sdk_dll_path(const wchar_t *path)
{
    if (path != nullptr)
        g_sdk_path = path;
}

void set_depth_inverted(bool inverted)
{
    g_depth_inverted = inverted;
}

void set_decode_motion(bool decode)
{
    g_decode_motion = decode;
}

std::uint32_t create_flags()
{
    return g_create_flags;
}

bool pq_chain()
{
    return g_use_pq_chain;
}

bool pq_chain_active()
{
    return g_pq_chain_active.load(std::memory_order_relaxed);
}

bool decode_motion_wired()
{
    return g_motion_raw_cs != nullptr;
}

// flags 的可读解码。**为什么必须由后端提供**：FFX_UPSCALE_ENABLE_* 枚举在
// ffx_upscale.h（后端私有 SDK 头）里，桥 TU 不引入它。
// 存在的意义：日志曾把 flags 硬编码成 "hdr,deptinv,autoexp"，与运行时无关——
// 出厂 ini（Ffx12Hdr=0/Ffx12NonLinear=0）下会让人误以为 HDR 已启用。
const char *create_flags_text()
{
    // ⚠️ 必须 thread_local（2026-09-19）：此前是普通 `static std::string`，
    // 注释假设"单线程（dispatch 日志路径）使用"——但该假设**不成立**：
    // 函数可能被渲染线程与其它线程同时调用，而 `clear()` + 逐段 `+=` 会让
    // 另一线程读到**半构造**的字符串（撕裂读）。
    // 改为 thread_local：每线程独立实例，零同步开销。
    // 安全性：唯一调用点（Dx11FsrBridge.cpp:10796）把结果**立即拼进 std::string**
    // （值拷贝），不保留指针，故每线程缓冲足够。
    thread_local std::string text;
    text.clear();
    auto add = [](bool on, const char *name)
    {
        if (!on)
            return;
        if (!text.empty())
            text += ",";
        text += name;
    };
    add((g_create_flags & FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE) != 0, "hdr");
    add((g_create_flags & FFX_UPSCALE_ENABLE_DEPTH_INVERTED) != 0, "deptinv");
    add((g_create_flags & FFX_UPSCALE_ENABLE_AUTO_EXPOSURE) != 0, "autoexp");
    add((g_create_flags & FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE) != 0, "nonlinear");
    add((g_create_flags & FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION) != 0, "mvjitcancel");
    add((g_create_flags & FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS) != 0, "dispmv");
    add((g_create_flags & FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION) != 0, "dynres");
    if (text.empty())
        text = "none";
    return text.c_str();
}

const char *create_flags_hex()
{
    // 同上：改 thread_local（原为普通 static char[16]，跨线程写同一缓冲有竞争）。
    thread_local char buffer[16] {};
    std::snprintf(buffer, sizeof(buffer), "0x%X", static_cast<unsigned>(g_create_flags));
    return buffer;
}

void set_motion_flip(float flip) // XeSS/DLSS 定向——motion 方向翻转（±1）
{
    g_motion_flip = flip;
}

void set_depth_scale(float scale) // XeSS/DLSS 定向——depth 值域归一化（XeSS 期望 [0,1]）
{
    g_depth_scale = scale;
}

void set_motion_vectors_jittered(bool jittered)
{
    g_motion_vectors_jittered = jittered;
}

void set_hdr_input(bool hdr)
{
    g_hdr_input = hdr;
}

void set_auto_exposure(bool auto_exposure)
{
    g_auto_exposure = auto_exposure;
}

void set_non_linear(bool non_linear)
{
    g_non_linear = non_linear;
}

void set_use_pq_chain(bool use_chain)
{
    g_use_pq_chain = use_chain;
}

void set_swapchain_hdr(bool hdr10)
{
    g_swapchain_hdr.store(hdr10, std::memory_order_release);
}

void set_velocity_factor(float factor)
{
    g_velocity_factor = factor;
}

// 版本命名规范——对外统一 ffx12 品牌（ffx12-fsr4.1.1 / ffx12-fsr3.1.5 /
// ffx12-fsr2.3.4），内部映射回 ffx-api 枚举名（4.1.1/3.1.5/2.3.4）做版本匹配。
// 版本判定简化为大版本（ffx12-fsr4.x / ffx12-fsr3.x / ffx12-fsr2.x）——
// 按前缀匹配 provider 支持的版本列表（4.x 命中 4.0.2c/4.1.1/未来 4.2.x），SDK 更新免适配。
void set_sdk_version(const char *name)
{
    if (name == nullptr || name[0] == '\0')
        return;
    std::string input = name;
    // 兼容旧值（2.3.4/3.1.5/4.1.1 直接可用；新规范带 ffx12-fsr 前缀）
    const char *prefix = "ffx12-";
    if (input.rfind(prefix, 0) == 0)
        input = input.substr(std::strlen(prefix));
    if (input.rfind("fsr", 0) == 0)
        input = input.substr(3); // "fsr4.x" -> "4.x"（ffx-api 枚举名前缀）
    // 大版本前缀（只认 2/3/4 系）
    if (!input.empty() && input[0] >= '2' && input[0] <= '4')
        g_sdk_version_prefix = std::string(1, input[0]) + ".";
    else
        g_sdk_version_prefix.clear();
    // 显示名统一为 ffx12 品牌（4.0.2c 为 RDNA2 专用 FSR4 模型）
    if (g_sdk_version_prefix == "4.")
        g_version_name = "ffx12/FSR4";
    else if (g_sdk_version_prefix == "3.")
        g_version_name = "ffx12/FSR3";
    else if (g_sdk_version_prefix == "2.")
        g_version_name = "ffx12/FSR2";
    else
        g_version_name = "ffx12";
}

void adapter_luids(std::uint64_t &d11_luid, std::uint64_t &d12_luid)
{
    d11_luid = g_d11_luid;
    d12_luid = g_d12_luid;
}

void interop_capabilities(bool &dx11on12, bool &gpu_only_transport)
{
    std::lock_guard<std::timed_mutex> lock(g_mutex);
    dx11on12 = g_dx11on12_available;
    gpu_only_transport = g_gpu_only_transport_available;
}

void get_sdk_messages(std::wstring &out)
{
    std::lock_guard lock(g_sdk_msg_mutex);
    out = g_sdk_messages;
}

void set_motion_deadzone(bool enable)
{
    g_motion_deadzone = enable;
}

// 与 OptiScaler 共存兼容。
// preload 提前装载**全部候选** provider（默认 4.1.1 + 402c）并缓存句柄——
// OptiScaler 的 LoadLibrary hook 会劫持任意 ffx-api 文件名（含 402c，4070 Super 实测 err=18），
// 必须在 hook 装好前（DllMain attach 早期）加载；init_locked 按最终路径从缓存取句柄。
void preload(const wchar_t *path)
{
    if (path == nullptr || path[0] == L'\0')
        return;
    HMODULE h = LoadLibraryW(path);
    if (h == nullptr)
        return;
    std::lock_guard<std::timed_mutex> lock(g_mutex);
    for (const PreloadEntry &e : g_preloaded)
        if (e.path == path)
            return;
    g_preloaded.push_back({path, h});
    if (g_sdk_module == nullptr)
    {
        g_sdk_module = h;
        g_sdk_path = path;
        g_sdk_loaded_path = path;
    }
}

void set_gpu_interop(bool enable)
{
    g_gpu_interop = enable;
}

bool gpu_interop_ready()
{
    return g_gpu_interop_ready;
}

ID3D11Texture2D *debug_output_texture()
{
    // P2：池按实例 ⇒ 返回"最近一次派发实例"的输出纹理（诊断镜像持引用，见 release_instance_res）
    return g_mirror_output_tex.Get();
}

ID3D11Texture2D *debug_color_texture()
{
    return g_mirror_color_tex.Get();
}

// 实际输入格式（桥日志诊断用）
void input_formats(std::uint32_t &color, std::uint32_t &depth, std::uint32_t &motion, std::uint32_t &output)
{
    std::lock_guard<std::timed_mutex> lock(g_mutex);
    color = static_cast<std::uint32_t>(g_input_color_fmt);
    depth = static_cast<std::uint32_t>(g_input_depth_fmt);
    motion = static_cast<std::uint32_t>(g_input_motion_fmt);
    output = static_cast<std::uint32_t>(g_input_output_fmt);
}

// 诊断：最近一次 dispatch 的 reset 标志 + 上下文重建累计次数
void debug_state(bool &last_reset, std::uint64_t &ctx_recreates)
{
    std::lock_guard<std::timed_mutex> lock(g_mutex);
    last_reset = g_last_reset;
    ctx_recreates = g_ctx_recreates;
}

int last_ffx_dispatch_return_code()
{
    return g_last_ffx_dispatch_rc.load(std::memory_order_relaxed);
}

#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
void set_dump_frames(std::uint32_t n)
{
    g_dump_frames = n;
}
void set_output_mark(bool mark)
{
    g_output_mark = mark;
}
void set_decode_test(bool test)
{
    g_decode_test = test;
}
void set_motion_decode_test(bool test)
{
    g_motion_decode_test = test;
}
void set_debug_layer(bool enable)
{
    g_debug_layer = enable;
}
void debug_pixels(float out_pixels[16])
{
    std::lock_guard lock(g_debug_px_mutex);
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            out_pixels[i * 4 + j] = g_debug_pixels[i].v[j];
}

void get_output_samples(std::uint32_t raw[5], std::uint32_t &w, std::uint32_t &h, bool &valid)
{
    std::lock_guard lock(g_out_samples_mutex);
    for (int i = 0; i < 5; ++i)
        raw[i] = g_out_samples.raw[i];
    w = g_out_samples.w;
    h = g_out_samples.h;
    valid = g_out_samples.valid;
}

void get_chain_samples(ChainSampleData &out)
{
    std::lock_guard lock(g_out_samples_mutex);
    for (int i = 0; i < 2; ++i)
        out.motion_cvt[i] = g_chain_samples.motion_cvt[i];
    for (int i = 0; i < 3; ++i)
    {
        out.color_linear[i] = g_chain_samples.color_linear[i];
        out.output_linear[i] = g_chain_samples.output_linear[i];
    }
    out.canary = g_chain_samples.canary;
    out.color_own = g_chain_samples.color_own;
    out.depth_own = g_chain_samples.depth_own;
    out.motion_own = g_chain_samples.motion_own;
    out.valid = g_chain_samples.valid;
}
#endif

} // namespace ffx12
