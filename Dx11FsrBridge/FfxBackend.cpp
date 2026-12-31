#include "FfxBackend.h"
#include "FbShaderSource.h"   // 两份 HLSL 正文（T-1 迁出；native 与 ngx 共用）
#include "NgxBackend.h"          // ngx::dispatch / ngx::should_release_all（T-6 分流点）
#include "Ngx12Backend.h"         // ngx12::dispatch（D3D12 NGX 共享 ID3D12Device）
// 2026-12-23（MLFI 4.0.2 静态世界 MV 去量化）：使用 NgxDlssG.h 纯逻辑层（双精度相机基 + 重投影矩阵），
// 该段零 D3D/Streamline/NGX 依赖，四构型均需启用。
#include "NgxDlssG.h"
#include "MvPrecisionUpgrade.h"
#include "OptiScalerTimeBridge.h"
#include "FfxQueueGuard.h"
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
#include <share.h>
#include <string>
#include <vector>

using namespace Microsoft::WRL;

namespace ffx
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
ComPtr<ID3D12Device> g_d12dev;
// 2026-12-20（Phase 1）：由 D3D12 交换链代理共享的同适配器 D3D12 设备（可空）。
ComPtr<ID3D12Device> g_external_d12dev;
// 2026-12-20（Phase 2A）：可选的 FG 共享帧导出回调（无回调时零额外开销）。
std::atomic<FgFrameExportFn> g_fg_frame_export_cb { nullptr };
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
// 2026-12-26（NGX 超分 + FFX FSR 帧生成协同）：4 槽 NT 共享 D3D11/D3D12 环，
// 复用 Ngx12Backend 既有融合翻转 CS（flip_targets）零额外 Pass 产出顶向下 depth/mv 给 D3D12SwapChainProxy。
struct NgxToFfxFgSlot
{
    ComPtr<ID3D11Texture2D> depth_d11;
    ComPtr<ID3D11UnorderedAccessView> depth_uav;
    ComPtr<ID3D12Resource> depth_d12;
    ComPtr<ID3D11Texture2D> mv_d11;
    ComPtr<ID3D11UnorderedAccessView> mv_uav;
    ComPtr<ID3D12Resource> mv_d12;
};
struct NgxToFfxFgRing
{
    ID3D11Device *d11_dev = nullptr;
    ID3D12Device *d12_dev = nullptr;
    UINT w = 0;
    UINT h = 0;
    std::uint32_t cursor = 0;
    std::array<NgxToFfxFgSlot, 4> slots {};
};
NgxToFfxFgRing g_ngx_to_ffx_fg_ring {};

// 2026-12-26（FFX 超分 + NGX/OptiScaler DLSS-G 帧生成协同）：保存最近一次 FFX 超分池的
// D3D11 depth/motion 共享纹理快照，供 NgxDlssG::on_upscale_submit 消费（叶锁，绝不嵌套 g_mutex）。
std::mutex g_ffx_dlssg_snap_mutex;
ComPtr<ID3D11Texture2D> g_ffx_dlssg_snap_depth;
ComPtr<ID3D11Texture2D> g_ffx_dlssg_snap_motion;
std::uint32_t g_ffx_dlssg_snap_rw = 0;
std::uint32_t g_ffx_dlssg_snap_rh = 0;
std::uint32_t g_ffx_dlssg_snap_dw = 0;
std::uint32_t g_ffx_dlssg_snap_dh = 0;
std::uint32_t g_ffx_dlssg_snap_out_fmt = 0;
std::uint64_t g_ffx_dlssg_snap_epoch = 0;
bool g_ffx_dlssg_snap_valid = false;

void reset_ffx_dlssg_snap(bool detach_only) noexcept
{
    if (detach_only)
    {
        (void)g_ffx_dlssg_snap_depth.Detach();
        (void)g_ffx_dlssg_snap_motion.Detach();
        g_ffx_dlssg_snap_valid = false;
        return;
    }
    std::lock_guard<std::mutex> lock(g_ffx_dlssg_snap_mutex);
    g_ffx_dlssg_snap_depth.Reset();
    g_ffx_dlssg_snap_motion.Reset();
    g_ffx_dlssg_snap_rw = 0;
    g_ffx_dlssg_snap_rh = 0;
    g_ffx_dlssg_snap_dw = 0;
    g_ffx_dlssg_snap_dh = 0;
    g_ffx_dlssg_snap_out_fmt = 0;
    g_ffx_dlssg_snap_valid = false;
}

void reset_ngx_to_ffx_fg_ring(bool detach_only) noexcept
{
    for (NgxToFfxFgSlot &s : g_ngx_to_ffx_fg_ring.slots)
    {
        if (detach_only)
        {
            (void)s.depth_d11.Detach();
            (void)s.depth_uav.Detach();
            (void)s.depth_d12.Detach();
            (void)s.mv_d11.Detach();
            (void)s.mv_uav.Detach();
            (void)s.mv_d12.Detach();
        }
        else
        {
            s.depth_uav.Reset();
            s.depth_d11.Reset();
            s.depth_d12.Reset();
            s.mv_uav.Reset();
            s.mv_d11.Reset();
            s.mv_d12.Reset();
        }
    }
    g_ngx_to_ffx_fg_ring.d11_dev = nullptr;
    g_ngx_to_ffx_fg_ring.d12_dev = nullptr;
    g_ngx_to_ffx_fg_ring.w = 0;
    g_ngx_to_ffx_fg_ring.h = 0;
    g_ngx_to_ffx_fg_ring.cursor = 0;
}

bool ensure_ngx_to_ffx_fg_ring(ID3D11Device *d11_dev, ID3D12Device *d12_dev, UINT w, UINT h)
{
    if (d11_dev == nullptr || d12_dev == nullptr || w == 0u || h == 0u)
        return false;
    if (g_ngx_to_ffx_fg_ring.d11_dev == d11_dev && g_ngx_to_ffx_fg_ring.d12_dev == d12_dev &&
        g_ngx_to_ffx_fg_ring.w == w && g_ngx_to_ffx_fg_ring.h == h &&
        g_ngx_to_ffx_fg_ring.slots[0].depth_d12 && g_ngx_to_ffx_fg_ring.slots[0].mv_d12)
        return true;

    reset_ngx_to_ffx_fg_ring(false);
    auto make_shared_pair = [&](DXGI_FORMAT fmt,
                                ComPtr<ID3D11Texture2D> &out_d11,
                                ComPtr<ID3D11UnorderedAccessView> &out_uav,
                                ComPtr<ID3D12Resource> &out_d12) -> bool
    {
        D3D11_TEXTURE2D_DESC td {};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        if (FAILED(d11_dev->CreateTexture2D(&td, nullptr, &out_d11)) || !out_d11)
            return false;
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud {};
        ud.Format = fmt;
        ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        if (FAILED(d11_dev->CreateUnorderedAccessView(out_d11.Get(), &ud, &out_uav)) || !out_uav)
            return false;
        ComPtr<IDXGIResource1> res1;
        if (FAILED(out_d11.As(&res1)) || !res1)
            return false;
        HANDLE h_nt = nullptr;
        if (FAILED(res1->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &h_nt)) || h_nt == nullptr)
            return false;
        const HRESULT hr = d12_dev->OpenSharedHandle(h_nt, IID_PPV_ARGS(&out_d12));
        CloseHandle(h_nt);
        return SUCCEEDED(hr) && out_d12 != nullptr;
    };

    for (NgxToFfxFgSlot &s : g_ngx_to_ffx_fg_ring.slots)
    {
        if (!make_shared_pair(DXGI_FORMAT_R32_FLOAT, s.depth_d11, s.depth_uav, s.depth_d12) ||
            !make_shared_pair(DXGI_FORMAT_R16G16_FLOAT, s.mv_d11, s.mv_uav, s.mv_d12))
        {
            reset_ngx_to_ffx_fg_ring(false);
            return false;
        }
    }
    g_ngx_to_ffx_fg_ring.d11_dev = d11_dev;
    g_ngx_to_ffx_fg_ring.d12_dev = d12_dev;
    g_ngx_to_ffx_fg_ring.w = w;
    g_ngx_to_ffx_fg_ring.h = h;
    g_ngx_to_ffx_fg_ring.cursor = 0;
    return true;
}
#endif
ComPtr<ID3D12CommandQueue> g_queue;
HANDLE g_fence_event = nullptr;
bool g_dx11on12_available = false;
bool g_gpu_only_transport_available = false;

// 异步交叠（async upscale）：
//   true（默认）= dispatch 只提交 FFX（不等待），Present 前 finish_pending
//                  等待并拷贝输出——FFX 与游戏后续 GPU 工作并行（跨帧交叠）
//   false        = dispatch 内提交+等待+拷贝（同步，输出目标始终与 Present 一致）
// 注意：异步要求输出目标在 dispatch 与 Present 之间不变。AMD RDNA2（RX 6000 系）
// 在游戏 HDR 渲染下输出目标逐帧双缓冲交替，会与单槽 pending 错位（黑屏与正常
// 画面交替）——安装器按显卡写入 ini FfxAsyncUpscale=0（RDNA2）或
// =1（其他显卡）；此处缺省值为非 RDNA2 的默认。
bool g_async_upscale = true;
// 2026-12-20：无锁镜像供 async_upscale_enabled()（Present 路径）无锁读取，
// 由 set_async_upscale() 与 g_async_upscale 同步写入。
std::atomic_bool g_async_upscale_atomic { true };
// 2026-12-20：挂起帧计数，供 finish_pending() 做无锁快出口（0 时免取 g_mutex）。
std::atomic_uint32_t g_pending_count { 0 };
// 2026-12-18（NPC 名牌分流）：超分输出写完后的 OverlayRT 合成/归还回调（桥注册）。
OverlayCompositeFn g_overlay_composite_fn = nullptr;
OverlayDiscardFn g_overlay_discard_fn = nullptr;
// 2026-12-25（FFX 帧生成独立 UI 通道）：名牌延后到独立 UI RT 合成的就绪查询/暂存回调（桥注册）。
OverlayDeferToFgUiFn g_overlay_defer_to_fg_ui_fn = nullptr;
OverlayStageFgUiFn g_overlay_stage_fg_ui_fn = nullptr;
// 2026-12-04（FfxComputeQueue，2026-12-19 默认开启）：请求使用 D3D12_COMMAND_LIST_TYPE_COMPUTE。
// 仅在异步交叠（g_async_upscale）下启用（同步模式无交叠且 COMPUTE 单次略慢 ~70 us ⇒ 自动退回 DIRECT）；
// 安装器/启动器按显卡写入 ini（RDNA2=0、其余=1）；实际落位类型写入 g_queue_type_name（失败自动回退 "direct"）。
std::atomic_bool g_compute_queue { true };
std::atomic<const char *> g_queue_type_name { "direct" };
// 2026-12-31（Issue #47）：均受 g_mutex 保护；g_queue_type_name/g_active_queue_choice
// 记录最近一次建队结果（供失败焦点框展示，仅下次建队尝试或 shutdown() 复位）。
queue_guard::QueueChoice g_active_queue_choice = queue_guard::QueueChoice::Direct;
queue_guard::DeviceRecoveryState g_recovery_state {};

// ---- 输入颜色零拷贝（FfxZeroCopy，opt-in，默认 0）----
// 2026-11-28（Stage 1）：桥在 CreateTexture2D 钩子里给游戏颜色纹理注入
// SHARED|SHARED_NTHANDLE(0x802)，这里在 dispatch 时直接打开、跳过输入 CopyResource。
// g_zero_copy 只是"配置请求位"；能否用还要看后端/模式/设备（见 zero_copy_enabled()）。
std::atomic_bool g_zero_copy { false };
// 最近一次 dispatch 的输入零拷贝结果：由 dispatch_gpu_shared 每次写入、桥的低频日志读取
// （与 dispatch 不同线程读取，用 atomic；字符串只存静态字面量，指针永不悬空）。
std::atomic_bool g_zc_last_in { false };
std::atomic_bool g_zc_last_in_cached { false };
std::atomic<const char *> g_zc_reason { "off" };
// ---- 输出零拷贝（FfxZeroCopyOutput，opt-in，默认 0；依赖 FfxZeroCopy=1）----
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
    HANDLE fence_event = nullptr;
    UINT64 fence_value = 0;
    bool ts_recorded = false;
};
std::array<On12CommandSlot, 4> g_on12_command_slots {};
std::uint32_t g_on12_command_slot_cursor = 0;
std::atomic_uint64_t g_on12_direct_dispatch_count { 0 };

// 2026-12-25（OSD 上采样 GPU 耗时）：4 槽 × 2 时间戳（64 B Readback），仅 OSD/FPS 浮窗开启时写入。
std::atomic<bool> g_upscale_timing_enabled { false };
std::atomic<float> g_upscale_latest_ms { 0.0f };
std::atomic<float> g_upscale_avg_ms { 0.0f };
ComPtr<ID3D12QueryHeap> g_upscale_ts_heap;
ComPtr<ID3D12Resource> g_upscale_ts_readback;
UINT64 g_upscale_ts_freq = 0;
bool g_upscale_ts_init_attempted = false;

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
bool g_sdk_module_owned = false; // true = 该引用由 init_locked 兜底 LoadLibrary 单独拥有；false = g_preloaded 借用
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
// 2026-12-25（OSD FFX 模型热切换）：缓存当前 SDK 通过 GET_VERSIONS 枚举出的全部 (id, name)。
std::vector<std::pair<std::uint64_t, std::string>> g_available_versions;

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
    bool valid = false;
};

// 2026-12-20：输入 SRV 4 槽 LRU 缓存（替代原 1 槽缓存）。
// 游戏同一输入纹理可能双缓冲交替（与 zc_inputs 2 槽、direct_out_uavs 4 槽同源），
// 1 槽会把每帧变成 Reset + GetDesc + CreateShaderResourceView。
// src 持强引用同时作缓存键并防止地址复用。
struct SrcSrvSlot
{
    ComPtr<ID3D11Texture2D> src;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11ShaderResourceView> aux_srv; // depth 槽存同纹理 stencil SRV
    UINT w = 0;
    UINT h = 0;
    std::uint64_t tick = 0;
};

struct InstanceRes
{
    // ---- 共享纹理：render 尺寸 4 张 + display 尺寸输出 1 张 ----
    // 2026-12-04：移除只建不用的 tex_motion（解码 CS 直接读游戏 motion SRV）。
    SharedTex tex_color;            // 游戏颜色（同格式；D3D11 CopyResource 写入）
    SharedTex tex_depth_share;      // R32_FLOAT 深度提取输出（D3D11 CS 写 → D3D12 直读）
    SharedTex tex_motion_cvt_share; // R16G16_FLOAT 运动解码输出（同上）
    // 2026-12-24（Perf #21）：建池时缓存 tex_motion_cvt_share.d12 是否带 ALLOW_UNORDERED_ACCESS，消除每帧 GetDesc()。
    bool motion_cvt_allow_uav = false;
    SharedTex tex_reactive_share;   // R8_UNORM reactive（motion B 通道，同 CS 的 u2）
    SharedTex tex_output;           // display 尺寸；FFX UAV 输出 → D3D11 CopyResource 回游戏
    // 这套池的尺寸 = **按实例的判等键**（甲实例改尺寸不得重建乙实例的纹理）
    std::uint32_t rw = 0, rh = 0, dw = 0, dh = 0;
    // ---- 视图（生命周期跟随上面的纹理）----
    ComPtr<ID3D11UnorderedAccessView> depth_share_uav;
    ComPtr<ID3D11UnorderedAccessView> motion_cvt_share_uav;
    ComPtr<ID3D11UnorderedAccessView> reactive_share_uav;
    // 2026-12-24（无深度半透明前景深度补全，对齐上游 7df0f69）：无深度半透明布料/丝带 1/4 分辨率 JFA 前景深度补全。
    ComPtr<ID3D11ShaderResourceView> depth_share_srv;
    // 2026-12-24（Perf #1）：6 步 JFA 与 Apply 的常量缓冲内容仅按分辨率决定、帧间不变，预建为 IMMUTABLE 避免每帧 UpdateSubresource。
    ComPtr<ID3D11Buffer> cloth_jfa_cbs[6];
    ComPtr<ID3D11Buffer> cloth_apply_cb;
    std::uint32_t cloth_cb_radius_sq = 0;
    std::uint32_t cloth_cb_step_count = 0;
    ComPtr<ID3D11Texture2D> cloth_jfa_tex[2];
    ComPtr<ID3D11ShaderResourceView> cloth_jfa_srv[2];
    ComPtr<ID3D11UnorderedAccessView> cloth_jfa_uav[2];
    std::uint32_t cloth_jfa_qw = 0;
    std::uint32_t cloth_jfa_qh = 0;
    bool cloth_depth_logged = false;
    // 2026-12-23（FFX FG 重塑）：移除旧 D3D11 跨 API 翻转环，改为纯原生 D3D12 FG 环，
    // 在 ffxDispatch（UpscaleEnd）同一 D3D12 命令列表内直接抓取翻转后的 Depth/MV（Perf #3 已移除未消费的 HUDLess）。
    // 2026-12-24（Perf #8）：扩为 8 槽，容纳异步超分 pending_fg_export + target_fg_map + 代理异步 Present 多帧在途。
    static constexpr std::size_t k_d12_fg_ring = 8;
    struct D12FgSlot
    {
        ComPtr<ID3D12Resource> depth;
        ComPtr<ID3D12Resource> mv;
    };
    // 2026-12-24（Perf #8）：异步超分相位对齐元数据（对齐 7645280 FgSavedExport/FgTargetEntry），
    // 记录输出纹理对应的 D3D12 FG 环槽号与共享围栏值。
    struct FgSavedExport
    {
        std::size_t slot_idx = 0;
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
        bool mv_dequant_active = false;
        const char *camera_src = "none";
        bool reset = false;
        bool valid = false;
    };
    struct FgTargetEntry
    {
        ID3D11Texture2D *target = nullptr;
        FgSavedExport fg {};
        // 2026-12-25（FFX 帧生成独立 UI 通道）：该输出纹理待下一帧 dispatch 时延后送往独立 UI RT 的名牌 token。
        std::uint32_t overlay_token = 0;
    };
    std::array<D12FgSlot, k_d12_fg_ring> fg_ring {};
    ID3D12Resource *fg_ring_depth_src = nullptr;
    ID3D12Resource *fg_ring_mv_src = nullptr;
    ID3D12Resource *fg_ring_mv_dequant_dst = nullptr;
    ComPtr<ID3D12DescriptorHeap> fg_desc_heap;
    UINT fg_desc_inc_size = 0;
    std::uint32_t fg_ring_rw = 0, fg_ring_rh = 0;
    std::uint32_t fg_ring_cursor = 0;
    bool fg_ring_logged = false;
    FgSavedExport pending_fg_export {};
    std::array<FgTargetEntry, 4> target_fg_map {};
    std::uint32_t target_fg_cursor = 0;
    // 2026-12-23（超分 P1：静态世界 FP32 MV 去量化前移至超分输入）：每实例专用底向上去量化 MV 目标。
    ComPtr<ID3D12Resource> d12_mv_dequant;
    FfxApiResource cached_res_motion_dequant {};
    std::uint32_t mv_dequant_rw = 0, mv_dequant_rh = 0;
    // 纯超分（无 FG 回调）单槽描述符堆（7 槽：0=t0 depth,1=t1 mv,2=null SRV,3..5=null UAV,6=u3 d12_mv_dequant）。
    ComPtr<ID3D12DescriptorHeap> upscale_dequant_heap;
    ID3D12Resource *upscale_dequant_depth_src = nullptr;
    ID3D12Resource *upscale_dequant_mv_src = nullptr;
    ID3D12Resource *upscale_dequant_dst = nullptr;
    // 2026-12-23（MLFI 4.0.2 静态世界 MV 去量化）：逐实例 FG 相机历史（与 DLSS-G 同源双精度重投影）。
    ngx_dlssg::CameraBasis fg_prev_cam {};
    bool fg_has_prev_cam = false;
    bool fg_dequant_logged = false;
    std::array<SrcSrvSlot, 4> depth_src_srvs;
    std::uint64_t depth_src_tick = 0;
    // ---- PQ ↔ FP16 线性 HDR 链（FbPqChain=1 且 R10G10B10A2 生效时）----
    bool pq_linear_active = false;
    // 2026-12-19（超采样 1:1 AA）：FFX 上采样输出尺寸 = max(render, display)。
    // render > display（如 2K 1.5 的 3840x2160 -> 2560x1440）时超分器按 render -> render
    // (1.00x) 派发，输出后再由 D3D11 CS 下采样到 display 尺寸；等尺寸时 uw=dw、uh=dh。
    std::uint32_t uw = 0, uh = 0;
    bool downsample_needed = false;
    std::array<SrcSrvSlot, 4> color_src_srvs;
    std::uint64_t color_src_tick = 0;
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
    std::array<SrcSrvSlot, 4> motion_src_srvs;
    std::uint64_t motion_src_tick = 0;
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
    // 2026-12-23：输入颜色落地格式（SDR R8G8B8A8_TYPELESS->R8G8B8A8_UNORM；PQ 链->R16G16B16A16_FLOAT）。
    // 原先 FfxApiResource::description.format 硬编码 R10G10B10A2_TYPELESS，而 SDR 实机为 c27/R8G8B8A8_TYPELESS。
    DXGI_FORMAT color_enc_format = DXGI_FORMAT_R8G8B8A8_UNORM;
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
    // 2026-12-20：本实例最近一次提交到 D3D12 共享 fence 的值（供入口 Wait 按实例精确等待，
    // 避免多实例下实例 B 空等实例 A 的 D3D12 提交）。
    UINT64 last_submitted_v2 = 0;
    // 2026-12-20：池纹理对应的 FfxApiResource 预缓存（避免每帧 ffxApiGetResourceDX12 触发 GetDesc）。
    FfxApiResource cached_res_color {};
    FfxApiResource cached_res_depth {};
    FfxApiResource cached_res_motion {};
    FfxApiResource cached_res_reactive {};
    FfxApiResource cached_res_output {};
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
// 输入颜色零拷贝缓存释放（定义在 release_instance_res 之前；ensure_pool 的重建路径
// 需要显式调用它，故此处提前声明）。
void release_zc_inputs(InstanceRes &r);
// 输出零拷贝缓存释放（2026-11-28 Stage 2；理由同上：ensure_pool 重建路径要先放掉
// 旧的游戏输出纹理引用，否则尺寸切换后 4 个槽会一直钉住已作废的 display 尺寸纹理）。
void release_zc_outputs(InstanceRes &r);
bool finish_instance(SdkContext &sc, bool preserve_cs_state = true);
std::uint64_t g_ctx_lru_tick = 0;
std::string g_version_name = "ffx";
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
// LocalPresent 只读 UpscalerTimeDx11 而不会读 UpscalerTimeDx12，导致 FfxBackend
// 在 D3D12 队列上录下的 GPU 时间戳从未落入 State::upscaleTimes。
// 以下状态均在 g_mutex 内读写，无额外锁；探测失败/无 OptiScaler 时为 nullptr 空转。
bool g_optiscaler_time_probed = false;
optiscaler_time::ReadUpscalingTimeFn g_optiscaler_read_time = nullptr;
optiscaler_time::AbiKind g_optiscaler_read_time_abi = optiscaler_time::AbiKind::LegacySingleArg;
bool g_optiscaler_time_seh_tripped = false;
UINT64 g_optiscaler_time_submitted_fence = 0;
UINT64 g_optiscaler_time_read_fence = 0;

void reset_optiscaler_time_state()
{
    g_optiscaler_time_probed = false;
    g_optiscaler_read_time = nullptr;
    g_optiscaler_read_time_abi = optiscaler_time::AbiKind::LegacySingleArg;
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
ComPtr<ID3D11ComputeShader> g_motion_raw_cs;       // 不解码变体（FfxMotionDecode=0 时选用）
// 合并变体（2026-11-27）：深度提取 + motion 默认解码一次派发（省 1 次 Dispatch 与一半状态切换）。
// 2026-12-04：新增无 reactive 的 2-UAV 变体（默认 FbUseReactiveMask=0 时选用，省整图 UAV 写）。
// 两者均为空时每帧自动退回上面两条独立派发 —— 它们都是可选优化，不是必需资源。
ComPtr<ID3D11ComputeShader> g_depth_motion_cs;
ComPtr<ID3D11ComputeShader> g_depth_motion_no_reactive_cs;
// 2026-12-19：stencil 过滤 reactive 变体（仅保留 (st & 4)==0 的无深度半透明层 reactive）。
ComPtr<ID3D11ComputeShader> g_depth_motion_stencil_reactive_cs;
// 2026-12-24（无深度半透明前景深度补全，对齐上游 7df0f69）：半透明丝带/裙摆前景深度 JFA 补全（Seed / JFA / Apply）。
ComPtr<ID3D11ComputeShader> g_cloth_seed_cs;
ComPtr<ID3D11ComputeShader> g_cloth_jfa_cs;
ComPtr<ID3D11ComputeShader> g_cloth_jfa_8421_cs;
ComPtr<ID3D11ComputeShader> g_cloth_apply_cs;
// 2026-12-19（优化 A）：带 PQ 解码的合并变体（t3=in_pq / u3=out_lin，同尺寸时与 depth+motion 合并为一次派发）。
ComPtr<ID3D11ComputeShader> g_depth_motion_no_reactive_pq_cs;
ComPtr<ID3D11ComputeShader> g_depth_motion_stencil_reactive_pq_cs;
// ST.2084 PQ ↔ 线性 HDR FP16 编解码 CS（FbPqChain=1 且输入/输出为 R10G10B10A2 时使用）。
ComPtr<ID3D11ComputeShader> g_pq_decode_cs;
ComPtr<ID3D11ComputeShader> g_pq_encode_cs;
// 2026-12-19（超采样 1:1 AA）：Lanczos2 下采样 CS（SDR 通用与 HDR 线性+PQ 编码两变体）。
ComPtr<ID3D11ComputeShader> g_downsample_cs;
ComPtr<ID3D11ComputeShader> g_downsample_pq_encode_cs;
// 2026-12-23（FFX FG 重塑）：纯 D3D12 捕获管线（全部在与代理共享的 g_d12dev 上，零跨 API 共享）：
//   CS #1：翻转 Depth/MV（mv.y 取反）+ 静态世界 MV 去量化（u3 供超分器；Perf #3 移除未消费的 4K HUDLess CS）。
ComPtr<ID3D12RootSignature> g_d12_fg_root_sig;
ComPtr<ID3D12PipelineState> g_d12_fg_dm_pso;
ComPtr<ID3D12PipelineState> g_d12_upscale_dm_pso;
ComPtr<ID3D12PipelineState> g_d12_fg_dm_inplace_pso;
bool g_d12_fg_pso_tried = false;
// 2026-12-23（超分 P1）：最近一次超分输入 MV 去量化状态镜像（供桥侧一次性 INFO 取证，不参与决策）。
std::atomic_bool g_upscale_mv_dequant_active { false };
std::atomic<const char *> g_upscale_mv_dequant_src { "none" };
std::atomic<const char *> g_upscale_mv_dequant_mode { "off" };
// 2026-12-23（MLFI 4.0.2 静态世界 FP32 运动矢量去量化）：MLFI 4.0.2 的 FFX_MLFI_COMPUTE_FWD_MV 对每个像素
// 有 <= 2.0 px（display 分辨率）的静态门限，超过即退化为 65504 空洞 splatting + 1/8 分辨率光流；4K 下游戏
// 10-bit 平方编码 MV 的 1 LSB 可达 3~8 px，导致整屏静态世界被误判为动态。此处与 NgxDlssG.cpp 的 kDequantMvHlsl
// 逐式一致：用无量化 R32_FLOAT 深度经 clip_to_prev_clip（与 MLFI 自身同源双精度相机矩阵）重投影得到解析相机 MV，
// 仅在 game_mv 与 cam_mv 差值落入 10-bit 量化误差带内时替换为 cam_mv。
constexpr char kD12FgDmHlsl[] = R"(
cbuffer FgDmParams : register(b0)
{
    float4 clip_to_prev_clip[4];
    uint dequant_enabled;
};
Texture2D<float> in_depth : register(t0);
#if !defined(INPLACE_MV_UAV)
Texture2D<float2> in_mv : register(t1);
#endif
#if !defined(UPSCALE_MV_ONLY)
RWTexture2D<float> out_depth : register(u0);
RWTexture2D<float2> out_mv : register(u1);
#endif
RWTexture2D<float2> out_mv_upscale : register(u3);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint w = 0, h = 0;
    out_mv_upscale.GetDimensions(w, h);
    if (id.x >= w || id.y >= h)
        return;
#if !defined(UPSCALE_MV_ONLY)
    uint wd = 0, hd = 0;
    out_depth.GetDimensions(wd, hd);
    // 2026-12-25（Fix #14）：渲染精度 >1.0x（render > display）时 FG 环封顶至 displaySize，
    // 用纯 uint32 精确双射映射，仅由每目标像素对应的代表线程写入一次（零重复写/零空洞/零竞态）。
    uint2 fg_dst = id.xy;
    bool write_fg = (id.x < wd && id.y < hd);
    if (wd > 0u && hd > 0u && (wd < w || hd < h))
    {
        uint dx = min(((id.x * 2u + 1u) * wd) / (2u * w), wd - 1u);
        uint dy = min(((id.y * 2u + 1u) * hd) / (2u * h), hd - 1u);
        uint rx = min(((dx * 2u + 1u) * w) / (2u * wd), w - 1u);
        uint ry = min(((dy * 2u + 1u) * h) / (2u * hd), h - 1u);
        write_fg = (id.x == rx && id.y == ry);
        fg_dst = uint2(dx, dy);
    }
#endif
    uint2 src_xy = uint2(id.x, h - 1u - id.y);
    int3 src = int3(src_xy, 0);
    float z_ndc = in_depth.Load(src);
#if !defined(UPSCALE_MV_ONLY)
    if (write_fg)
        out_depth[fg_dst] = z_ndc;
#endif
#if defined(INPLACE_MV_UAV)
    float2 mv = out_mv_upscale[src_xy];
    bool mv_modified = false;
#else
    float2 mv = in_mv.Load(src);
#endif
    float2 game_mv = float2(mv.x, -mv.y);
    if (dequant_enabled != 0u &&
        !isnan(z_ndc) && !isinf(z_ndc) &&
        !isnan(game_mv.x) && !isinf(game_mv.x) &&
        !isnan(game_mv.y) && !isinf(game_mv.y))
    {
        float wf = float(w);
        float hf = float(h);
        float2 pixel = float2(id.xy);
        float2 uv = (pixel + float2(0.5, 0.5)) / float2(wf, hf);
        float2 cur_ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
        float4 prev_clip = cur_ndc.x * clip_to_prev_clip[0] +
                           cur_ndc.y * clip_to_prev_clip[1] +
                           z_ndc * clip_to_prev_clip[2] +
                           clip_to_prev_clip[3];
        if (prev_clip.w > 1e-5f && !isnan(prev_clip.w) && !isinf(prev_clip.w) &&
            !isnan(prev_clip.x) && !isinf(prev_clip.x) &&
            !isnan(prev_clip.y) && !isinf(prev_clip.y))
        {
            float2 prev_ndc = prev_clip.xy / prev_clip.w;
            float2 prev_uv = float2(prev_ndc.x * 0.5 + 0.5, 0.5 - prev_ndc.y * 0.5);
            float2 cam_mv = prev_uv - uv;
            if (!isnan(cam_mv.x) && !isinf(cam_mv.x) &&
                !isnan(cam_mv.y) && !isinf(cam_mv.y))
            {
                float2 cam_px = abs(cam_mv) * float2(wf, hf);
                float cam_gate = smoothstep(0.05, 0.50, max(cam_px.x, cam_px.y));
                if (cam_gate > 0.0)
                {
                    float2 d_est = 0.5 * sqrt(max(abs(cam_mv), abs(game_mv)));
                    float2 q1 = 8.0 * max(d_est, float2(1.0 / 1023.0, 1.0 / 1023.0)) / 1023.0;
                    float2 err = abs(game_mv - cam_mv);
                    // 2026-12-23（收紧静态去量化钳位带）+ 2026-12-24（静止镜头门控）：
                    // 镜头静止（|cam_mv|<0.05 px）时无镜头运动量化误差，cam_gate=0 完整保留角色翅膀/发丝待机微动 MV，
                    // 避免 0.35~0.75 px 死区将待机微动清零导致静态变糊；镜头转动 >=0.50 px 时 cam_gate=1 保持原钳位带。
                    float2 lo = 1.0 * q1 + float2(0.35 / wf, 0.35 / hf);
                    float2 hi = 1.75 * q1 + float2(0.75 / wf, 0.75 / hf);
                    float2 t = saturate((err - lo) / max(hi - lo, float2(1e-7, 1e-7)));
                    float tb = max(t.x, t.y);
                    float blend = tb * tb * (3.0 - 2.0 * tb);
                    game_mv = lerp(game_mv, cam_mv, (1.0 - blend) * cam_gate);
#if defined(INPLACE_MV_UAV)
                    mv_modified = true;
#endif
                }
            }
        }
    }
#if !defined(UPSCALE_MV_ONLY)
    if (write_fg)
        out_mv[fg_dst] = game_mv;
#endif
    // 2026-12-23（超分 P1）：底向上原坐标写出供 FSR 4.1.2 使用的无量化静态世界 MV（动态物体或未启用时恒等于原 mv）。
#if defined(INPLACE_MV_UAV)
    if (mv_modified)
        out_mv_upscale[src_xy] = float2(game_mv.x, -game_mv.y);
#else
    out_mv_upscale[src_xy] = float2(game_mv.x, -game_mv.y);
#endif
}
)";
// P2 诊断（**默认关**，由桥的 FbSingleInstanceDiag 打开）：池重建 / context 重建留痕。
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
// 2026-12-23：最近一次池构建的落地格式镜像与最近一次 dispatch.flags（仅诊断/审计，不参与热路径决策）。
DXGI_FORMAT g_color_enc_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
DXGI_FORMAT g_output_enc_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
std::atomic_uint32_t g_last_dispatch_flags { 0 };
bool g_use_pq_chain = true;     // PQ 链开关（2026-12-19 默认开启：仅在真实 HDR10 交换链下
                                 // 启用 GPU ST.2084 PQ↔FP16 线性链，SDR 自动旁路）
// 2026-12-19：交换链是否处于真实 HDR10 色空间；与 g_pq_chain_active 配对：
// g_pq_chain_active 镜像最近一次 ensure_pool 的 pq_linear_active（运行态是否真走 PQ 链），供日志如实输出。
std::atomic<bool> g_swapchain_hdr { false };
std::atomic<bool> g_pq_chain_active { false };
// 后端选择（SDS §3.9A.3(b)）：由桥的 ini 读取点（FbUpscaleBackend 键）及 OSD 热切换经 set_backend() 设置。
// 2026-12-25（OSD 超分后端热切换）：改为 atomic 供运行期安全热切换。
std::atomic<BackendKind> g_backend { BackendKind::Native };   // 初值 Native = 改造前行为（REQ-04）


// 读取 D3D12 info queue 消息（诊断；正式版不编译）


// ---- D3D11 侧 motion 解码内置 HLSL 位于下方，此处的 D3D12 motion/PQ/canary/CPU-staging 遗留路径已移除 ----

// 诊断采样（保留公开 get_output_samples / get_chain_samples 接口）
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
#endif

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
        g_optiscaler_read_time_abi = res.abi;
        sdk_note(L"optiscaler_upscaler_time bound rva=0x%X..0x%X abi=%S",
                 static_cast<unsigned>(res.begin_rva),
                 static_cast<unsigned>(res.end_rva),
                 res.abi == optiscaler_time::AbiKind::V10_1_ThreeArg ? "v10_1" : "legacy");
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
#if defined(FFX_DEBUG_STEPS)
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

// 步进日志附参与异常过滤器以下保留
#if defined(FFX_DEBUG_STEPS)
LPTOP_LEVEL_EXCEPTION_FILTER g_prev_exception_filter = nullptr;
bool g_exception_filter_installed = false;

static LONG WINAPI sdk234_exception_filter(EXCEPTION_POINTERS *ep)
{
    // 注意：异常处理器内不做可能抛异常/分配的操作 —— sdk234_log_dir() 返回的是
    // 已初始化的静态 wstring（首次调用在正常路径完成），此处仅做拼接与 fopen。
    // 该处理器只在 FFX_DEBUG_STEPS 下被安装（见 SetUnhandledExceptionFilter 调用点）。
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

void install_debug_exception_filter()
{
    if (g_exception_filter_installed)
        return;
    g_prev_exception_filter = SetUnhandledExceptionFilter(sdk234_exception_filter);
    g_exception_filter_installed = true;
}

void restore_debug_exception_filter()
{
    if (!g_exception_filter_installed)
        return;
    SetUnhandledExceptionFilter(g_prev_exception_filter);
    g_prev_exception_filter = nullptr;
    g_exception_filter_installed = false;
}
#endif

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
        if (entry.src.Get() == output_target)
        {
            if (entry.uav != nullptr)
            {
                entry.tick = ++r.direct_out_tick;
                return entry.uav.Get();
            }
            if (entry.valid)
            {
                entry.tick = ++r.direct_out_tick;
                return nullptr; // 负缓存：支持过但建/查结果不可直写
            }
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
        // 负缓存：同一纹理不支持 UAV 时不再每帧重扫 + GetDesc
        DirectOutUav *neg_slot = &r.direct_out_uavs[0];
        for (DirectOutUav &candidate : r.direct_out_uavs)
        {
            if (!candidate.src)
            {
                neg_slot = &candidate;
                break;
            }
            if (candidate.tick < neg_slot->tick)
                neg_slot = &candidate;
        }
        neg_slot->src = output_target;
        neg_slot->uav.Reset();
        neg_slot->valid = true;
        neg_slot->tick = ++r.direct_out_tick;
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
    slot->valid = false;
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
        slot->src = output_target;
        slot->valid = true;
        slot->tick = ++r.direct_out_tick;
        return nullptr;
    }
    slot->src = output_target;
    slot->uav = view;
    slot->valid = true;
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
// 2026-12-20：preserve_cs_state=false 时（紧接着 dispatch_gpu_shared 会覆盖并清 CS 槽位）跳过
// CSGet* 保存恢复，只清一次槽位；消除重复 null 绑定与无条件 OMSetRenderTargets。
void finalize_output_d11(ID3D11DeviceContext *ctx, InstanceRes &r, ID3D11Texture2D *output_target,
                         bool preserve_cs_state = true)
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
    bool om_unbound = false;
    if (direct_uav != nullptr)
    {
        ctx->OMGetRenderTargets(4, saved_rtvs, &saved_dsv);
        const bool any_rtv = saved_rtvs[0] != nullptr || saved_rtvs[1] != nullptr ||
                             saved_rtvs[2] != nullptr || saved_rtvs[3] != nullptr;
        if (any_rtv)
        {
            ctx->OMSetRenderTargets(0, nullptr, nullptr);
            om_unbound = true;
        }
    }
    else
    {
        if (!ensure_output_pq_fallback(r))
            return;
        target_uav = r.output_pq_uav.Get();
    }

    ComPtr<ID3D11ComputeShader> prev_cs;
    ComPtr<ID3D11ShaderResourceView> prev_srv;
    ComPtr<ID3D11UnorderedAccessView> prev_uav;
    if (preserve_cs_state)
    {
        ctx->CSGetShader(&prev_cs, nullptr, nullptr);
        ctx->CSGetShaderResources(0, 1, &prev_srv);
        ctx->CSGetUnorderedAccessViews(0, 1, &prev_uav);
    }

    ID3D11ShaderResourceView *srvs[1] = { r.output_linear_srv.Get() };
    ID3D11UnorderedAccessView *uavs[1] = { target_uav };
    ctx->CSSetShader(cs, nullptr, 0);
    ctx->CSSetShaderResources(0, 1, srvs);
    ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
    ctx->Dispatch((r.dw + 7u) / 8u, (r.dh + 7u) / 8u, 1u);

    ID3D11ShaderResourceView *null_srvs[1] = { nullptr };
    ID3D11UnorderedAccessView *null_uavs[1] = { nullptr };
    ID3D11ShaderResourceView *restore_srvs[1] = { prev_srv.Get() };
    ID3D11UnorderedAccessView *restore_uavs[1] = { prev_uav.Get() };
    if (preserve_cs_state)
    {
        // 单次绑回：不再先绑 nullptr 再绑 prev_*
        ctx->CSSetShaderResources(0, 1, prev_srv ? restore_srvs : null_srvs);
        ctx->CSSetUnorderedAccessViews(0, 1, prev_uav ? restore_uavs : null_uavs, nullptr);
        ctx->CSSetShader(prev_cs.Get(), nullptr, 0);
    }
    else
    {
        ctx->CSSetShaderResources(0, 1, null_srvs);
        ctx->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
        ctx->CSSetShader(nullptr, nullptr, 0);
    }

    if (direct_uav != nullptr)
    {
        if (om_unbound)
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

// 2026-12-23（FFX FG 重塑）：纯原生 D3D12 捕获管线构造与 4 槽环管理。
// PSO 与根签名全局重建（与 g_d12dev 共用）；环/描述符堆按实例建，且仅在 fg_export_cb 存在时懒分配。
static bool ensure_d12_fg_pipelines()
{
    if (g_d12_fg_root_sig && g_d12_fg_dm_pso && g_d12_upscale_dm_pso)
        return true;
    if (g_d12_fg_pso_tried || !g_d12dev)
        return false;
    g_d12_fg_pso_tried = true;

    // 根签名：参数 0 = SRV 表 t0..t1，参数 1 = UAV 表 u0..u3，参数 2 = b0（clip_to_prev_clip[4] + dequant 开关，17 DWORD）。
    // 2026-12-24（Perf #3）：移除已无消费者使用的 t2（HUDLess 输入 SRV）与静态 Linear Clamp 采样器 s0。
    D3D12_DESCRIPTOR_RANGE srv_range {};
    srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.NumDescriptors = 2;
    srv_range.BaseShaderRegister = 0;
    srv_range.RegisterSpace = 0;
    srv_range.OffsetInDescriptorsFromTableStart = 0;
    D3D12_DESCRIPTOR_RANGE uav_range {};
    uav_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    // 2026-12-23（超分 P1）：UAV 表扩为 4 槽（u0..u3），u3 输出底向上超分去量化 MV。
    uav_range.NumDescriptors = 4;
    uav_range.BaseShaderRegister = 0;
    uav_range.RegisterSpace = 0;
    uav_range.OffsetInDescriptorsFromTableStart = 0;
    D3D12_ROOT_PARAMETER params[3] {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable.NumDescriptorRanges = 1;
    params[0].DescriptorTable.pDescriptorRanges = &srv_range;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &uav_range;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[2].Constants.ShaderRegister = 0;
    params[2].Constants.RegisterSpace = 0;
    params[2].Constants.Num32BitValues = 17;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rs_desc {};
    rs_desc.NumParameters = 3;
    rs_desc.pParameters = params;
    rs_desc.NumStaticSamplers = 0;
    rs_desc.pStaticSamplers = nullptr;
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3DBlob> sig_blob, sig_err, cs_blob, cs_err;
    if (FAILED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                           &sig_blob, &sig_err)) || !sig_blob)
    {
        sdk_note(L"d12_fg root_sig serialize failed");
        return false;
    }
    if (FAILED(g_d12dev->CreateRootSignature(0, sig_blob->GetBufferPointer(),
                                             sig_blob->GetBufferSize(),
                                             IID_PPV_ARGS(&g_d12_fg_root_sig))) ||
        !g_d12_fg_root_sig)
    {
        sdk_note(L"d12_fg root_sig create failed");
        return false;
    }

    auto compile_cs = [&](const char *hlsl, const char *name, const D3D_SHADER_MACRO *defs,
                          const char *target, ID3D12PipelineState **out_pso) -> bool
    {
        ComPtr<ID3DBlob> blob, err;
        if (FAILED(D3DCompile(hlsl, std::strlen(hlsl), name, defs, nullptr,
                              "main", target,
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err)) || !blob)
        {
            sdk_note(L"d12_fg cs compile failed %hs", name);
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso {};
        pso.pRootSignature = g_d12_fg_root_sig.Get();
        pso.CS.pShaderBytecode = blob->GetBufferPointer();
        pso.CS.BytecodeLength = blob->GetBufferSize();
        return SUCCEEDED(g_d12dev->CreateComputePipelineState(
            &pso, IID_PPV_ARGS(out_pso))) && *out_pso != nullptr;
    };
    const bool dm_ok = compile_cs(kD12FgDmHlsl, "ffx_d12_fg_dm", nullptr, "cs_5_0",
                                  &g_d12_fg_dm_pso);
    // 2026-12-23（超分 P1）：同源 CS 的纯超分变体（仅写 u3 底向上去量化 MV），共用同一根签名。
    const D3D_SHADER_MACRO upscale_only_defs[] = {{"UPSCALE_MV_ONLY", "1"}, {nullptr, nullptr}};
    const bool udm_ok = compile_cs(kD12FgDmHlsl, "ffx_d12_upscale_dm", upscale_only_defs, "cs_5_0",
                                   &g_d12_upscale_dm_pso);
    if (!dm_ok || !udm_ok)
    {
        g_d12_fg_dm_pso.Reset();
        g_d12_upscale_dm_pso.Reset();
        g_d12_fg_dm_inplace_pso.Reset();
        g_d12_fg_root_sig.Reset();
        // 保留 g_d12_fg_pso_tried=true：失败后不在热路径反复 D3DCompile，仅在显式重置时重试。
        return false;
    }
    // 2026-12-24（Perf #19）：cs_5_1 原地 io_mv 变体（仅在 cam_gate > 0 修改像素时写回），
    // 需硬件支持 TypedUAVLoadAdditionalFormats（RDNA4 原生支持）；失败 fail-open 回退原 PSO + d12_mv_dequant。
    D3D12_FEATURE_DATA_D3D12_OPTIONS d12_opts {};
    if (SUCCEEDED(g_d12dev->CheckFeatureSupport(
            D3D12_FEATURE_D3D12_OPTIONS, &d12_opts, sizeof(d12_opts))) &&
        d12_opts.TypedUAVLoadAdditionalFormats)
    {
        const D3D_SHADER_MACRO inplace_defs[] = {{"INPLACE_MV_UAV", "1"}, {nullptr, nullptr}};
        if (!compile_cs(kD12FgDmHlsl, "ffx_d12_fg_dm_inplace", inplace_defs, "cs_5_1",
                        &g_d12_fg_dm_inplace_pso))
        {
            g_d12_fg_dm_inplace_pso.Reset();
        }
    }
    sdk_note(L"d3d12_fg_dm pipeline ready (inplace_mv=%d)", g_d12_fg_dm_inplace_pso ? 1 : 0);
    return true;
}

static void reset_d12_fg_pipelines()
{
    g_d12_fg_dm_pso.Reset();
    g_d12_upscale_dm_pso.Reset();
    g_d12_fg_dm_inplace_pso.Reset();
    g_d12_fg_root_sig.Reset();
    g_d12_fg_pso_tried = false;
}

static void detach_d12_fg_pipelines_on_exit()
{
    (void)g_d12_fg_dm_pso.Detach();
    (void)g_d12_upscale_dm_pso.Detach();
    (void)g_d12_fg_dm_inplace_pso.Detach();
    (void)g_d12_fg_root_sig.Detach();
    g_d12_fg_pso_tried = false;
}

// 2026-12-23（超分 P1）：懒建/重建每实例超分底向上去量化 MV 纹理与其 FfxApiResource 缓存，
// 并在 fg_export_cb == nullptr 的纯超分路径下按需建单槽 7 描述符堆（0=t0 depth,1=t1 mv,2=null SRV,3..5=null UAV,6=u3）。
static bool ensure_d12_upscale_mv_dequant(InstanceRes &r, bool need_standalone_heap)
{
    if (!g_d12dev || !r.tex_depth_share.d12 || !r.tex_motion_cvt_share.d12 ||
        r.rw == 0 || r.rh == 0)
        return false;
    if (!r.d12_mv_dequant || r.mv_dequant_rw != r.rw || r.mv_dequant_rh != r.rh)
    {
        if (r.d12_mv_dequant && g_shared_fence && r.last_submitted_v2 != 0 &&
            g_shared_fence->GetCompletedValue() < r.last_submitted_v2)
        {
            HANDLE wait_ev = g_fence_event != nullptr ? g_fence_event : nullptr;
            if (wait_ev != nullptr)
            {
                const ULONGLONG deadline = GetTickCount64() + 500;
                while (g_shared_fence->GetCompletedValue() < r.last_submitted_v2)
                {
                    const ULONGLONG now = GetTickCount64();
                    if (now >= deadline)
                        break;
                    if (FAILED(g_shared_fence->SetEventOnCompletion(r.last_submitted_v2, wait_ev)))
                        break;
                    const DWORD rem = static_cast<DWORD>(deadline - now);
                    if (WaitForSingleObject(wait_ev, rem) != WAIT_OBJECT_0)
                        break;
                }
            }
        }
        r.d12_mv_dequant.Reset();
        r.cached_res_motion_dequant = FfxApiResource {};
        r.mv_dequant_rw = 0;
        r.mv_dequant_rh = 0;
        r.upscale_dequant_heap.Reset();
        r.upscale_dequant_depth_src = nullptr;
        r.upscale_dequant_mv_src = nullptr;
        r.upscale_dequant_dst = nullptr;

        D3D12_HEAP_PROPERTIES heap_props {};
        heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td {};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = r.rw;
        td.Height = r.rh;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R16G16_FLOAT;
        td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(g_d12dev->CreateCommittedResource(
                &heap_props, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON,
                nullptr, IID_PPV_ARGS(&r.d12_mv_dequant))) || !r.d12_mv_dequant)
            return false;
        r.mv_dequant_rw = r.rw;
        r.mv_dequant_rh = r.rh;
        r.cached_res_motion_dequant = ffxApiGetResourceDX12(
            r.d12_mv_dequant.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
        r.cached_res_motion_dequant.description.format = FFX_API_SURFACE_FORMAT_R16G16_FLOAT;
    }
    if (!need_standalone_heap)
        return true;
    if (r.upscale_dequant_heap &&
        r.upscale_dequant_depth_src == r.tex_depth_share.d12.Get() &&
        r.upscale_dequant_mv_src == r.tex_motion_cvt_share.d12.Get() &&
        r.upscale_dequant_dst == r.d12_mv_dequant.Get())
        return true;

    if (r.upscale_dequant_heap && g_shared_fence && r.last_submitted_v2 != 0 &&
        g_shared_fence->GetCompletedValue() < r.last_submitted_v2)
    {
        HANDLE wait_ev = g_fence_event != nullptr ? g_fence_event : nullptr;
        if (wait_ev != nullptr)
        {
            const ULONGLONG deadline = GetTickCount64() + 500;
            while (g_shared_fence->GetCompletedValue() < r.last_submitted_v2)
            {
                const ULONGLONG now = GetTickCount64();
                if (now >= deadline)
                    break;
                if (FAILED(g_shared_fence->SetEventOnCompletion(r.last_submitted_v2, wait_ev)))
                    break;
                const DWORD rem = static_cast<DWORD>(deadline - now);
                if (WaitForSingleObject(wait_ev, rem) != WAIT_OBJECT_0)
                    break;
            }
        }
    }
    r.upscale_dequant_heap.Reset();
    D3D12_DESCRIPTOR_HEAP_DESC hd {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 7;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(g_d12dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&r.upscale_dequant_heap))) ||
        !r.upscale_dequant_heap)
        return false;
    const UINT inc = g_d12dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE base = r.upscale_dequant_heap->GetCPUDescriptorHandleForHeapStart();
    auto at = [&](UINT idx) -> D3D12_CPU_DESCRIPTOR_HANDLE
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h = base;
        h.ptr += static_cast<SIZE_T>(idx) * inc;
        return h;
    };
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd {};
        sd.Format = DXGI_FORMAT_R32_FLOAT;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        g_d12dev->CreateShaderResourceView(r.tex_depth_share.d12.Get(), &sd, at(0));
        sd.Format = DXGI_FORMAT_R16G16_FLOAT;
        g_d12dev->CreateShaderResourceView(r.tex_motion_cvt_share.d12.Get(), &sd, at(1));
        g_d12dev->CreateShaderResourceView(nullptr, &sd, at(2));
    }
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud {};
        ud.Format = DXGI_FORMAT_R16G16_FLOAT;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g_d12dev->CreateUnorderedAccessView(nullptr, nullptr, &ud, at(3));
        g_d12dev->CreateUnorderedAccessView(nullptr, nullptr, &ud, at(4));
        ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        g_d12dev->CreateUnorderedAccessView(nullptr, nullptr, &ud, at(5));
        ud.Format = DXGI_FORMAT_R16G16_FLOAT;
        g_d12dev->CreateUnorderedAccessView(r.d12_mv_dequant.Get(), nullptr, &ud, at(6));
    }
    r.upscale_dequant_depth_src = r.tex_depth_share.d12.Get();
    r.upscale_dequant_mv_src = r.tex_motion_cvt_share.d12.Get();
    r.upscale_dequant_dst = r.d12_mv_dequant.Get();
    return true;
}

static void discard_target_fg_map_overlays(InstanceRes &r)
{
    for (InstanceRes::FgTargetEntry &entry : r.target_fg_map)
    {
        if (entry.overlay_token != 0)
        {
            if (g_overlay_discard_fn != nullptr)
                g_overlay_discard_fn(entry.overlay_token);
            entry.overlay_token = 0;
        }
    }
}

// 2026-12-25（FFX 帧生成独立 UI 通道）：仅当非超采样下采样且独立 UI 通道就绪时，才把名牌 token 延后到独立 UI RT。
static bool can_defer_overlay_to_fg_ui(const InstanceRes &r)
{
    return !r.downsample_needed &&
           g_overlay_defer_to_fg_ui_fn != nullptr &&
           g_overlay_stage_fg_ui_fn != nullptr &&
           g_overlay_defer_to_fg_ui_fn();
}

// 为实例懒建 8 槽纯 D3D12 FG 环与 48 槽描述符堆；失败返回 false（fail-open）。
static bool ensure_d12_fg_ring(InstanceRes &r, bool use_inplace_mv)
{
    if (!g_d12dev || !r.tex_depth_share.d12 || !r.tex_motion_cvt_share.d12 ||
        r.rw == 0 || r.rh == 0)
        return false;
    ID3D12Resource *const mv_uav_dst = use_inplace_mv
        ? r.tex_motion_cvt_share.d12.Get() : r.d12_mv_dequant.Get();
    if (mv_uav_dst == nullptr)
        return false;
    if (use_inplace_mv &&
        (mv_uav_dst->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0)
        return false;
    // 2026-12-25（Fix #14）：FG 导出环尺寸封顶至显示分辨率（<= 1.0x 等于 r.rw/rh；> 1.0x 如 2.0x 封顶至 displaySize，
    // 既满足 FFX maxRenderSize=displaySize 契约以在 >1.0x 下保持帧生成生效，也在 2.0x 下省 ~1.6 GB 显存）。
    const std::uint32_t fg_w = (r.dw > 0u && r.rw > r.dw) ? r.dw : r.rw;
    const std::uint32_t fg_h = (r.dh > 0u && r.rh > r.dh) ? r.dh : r.rh;
    if (fg_w == 0u || fg_h == 0u)
        return false;
    if (r.fg_desc_heap && r.fg_ring[0].depth && r.fg_ring[0].mv &&
        r.fg_ring_depth_src == r.tex_depth_share.d12.Get() &&
        r.fg_ring_mv_src == r.tex_motion_cvt_share.d12.Get() &&
        r.fg_ring_mv_dequant_dst == mv_uav_dst &&
        r.fg_ring_rw == fg_w && r.fg_ring_rh == fg_h)
    {
        return true;
    }

    // 释放旧描述符堆前做有界等待，防止 GPU 仍在消费旧堆。
    if (r.fg_desc_heap && g_shared_fence && r.last_submitted_v2 != 0 &&
        g_shared_fence->GetCompletedValue() < r.last_submitted_v2)
    {
        HANDLE wait_ev = g_fence_event != nullptr ? g_fence_event : nullptr;
        if (wait_ev != nullptr)
        {
            const ULONGLONG deadline = GetTickCount64() + 500;
            while (g_shared_fence->GetCompletedValue() < r.last_submitted_v2)
            {
                const ULONGLONG now = GetTickCount64();
                if (now >= deadline)
                    break;
                if (FAILED(g_shared_fence->SetEventOnCompletion(r.last_submitted_v2, wait_ev)))
                    break;
                const DWORD rem = static_cast<DWORD>(deadline - now);
                if (WaitForSingleObject(wait_ev, rem) != WAIT_OBJECT_0)
                    break;
            }
        }
    }

    r.fg_ring = {};
    r.fg_desc_heap.Reset();
    r.fg_desc_inc_size = 0;
    r.fg_ring_depth_src = nullptr;
    r.fg_ring_mv_src = nullptr;
    r.fg_ring_mv_dequant_dst = nullptr;
    r.fg_ring_rw = r.fg_ring_rh = 0;
    r.fg_ring_cursor = 0;
    r.fg_ring_logged = false;
    r.fg_prev_cam = {};
    r.fg_has_prev_cam = false;
    r.fg_dequant_logged = false;
    r.pending_fg_export = {};
    discard_target_fg_map_overlays(r);
    r.target_fg_map = {};
    r.target_fg_cursor = 0;

    D3D12_DESCRIPTOR_HEAP_DESC hd {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    // 2026-12-24（Perf #3）：每槽 6 槽（0..1 SRV: depth/mv；2..5 UAV: fg_depth/fg_mv/null/d12_mv_dequant），
    // 移除未消费的 4K hudless 纹理与 t2 SRV。
    hd.NumDescriptors = static_cast<UINT>(InstanceRes::k_d12_fg_ring) * 6u;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(g_d12dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&r.fg_desc_heap))) || !r.fg_desc_heap)
        return false;
    r.fg_desc_inc_size = g_d12dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_HEAP_PROPERTIES heap_props {};
    heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;
    auto create_tex = [&](UINT w, UINT h, DXGI_FORMAT fmt, ComPtr<ID3D12Resource> &out) -> bool
    {
        D3D12_RESOURCE_DESC td {};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w;
        td.Height = h;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        return SUCCEEDED(g_d12dev->CreateCommittedResource(
                   &heap_props, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON,
                   nullptr, IID_PPV_ARGS(&out))) && out != nullptr;
    };

    D3D12_CPU_DESCRIPTOR_HANDLE base = r.fg_desc_heap->GetCPUDescriptorHandleForHeapStart();
    auto desc_at = [&](UINT slot, UINT off) -> D3D12_CPU_DESCRIPTOR_HANDLE
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h = base;
        h.ptr += static_cast<SIZE_T>(slot * 6u + off) * r.fg_desc_inc_size;
        return h;
    };
    auto make_srv = [&](ID3D12Resource *res, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE dst)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd {};
        sd.Format = fmt;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        g_d12dev->CreateShaderResourceView(res, &sd, dst);
    };
    auto make_uav = [&](ID3D12Resource *res, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE dst)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud {};
        ud.Format = fmt;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g_d12dev->CreateUnorderedAccessView(res, nullptr, &ud, dst);
    };

    for (std::size_t i = 0; i < InstanceRes::k_d12_fg_ring; ++i)
    {
        InstanceRes::D12FgSlot &s = r.fg_ring[i];
        if (!create_tex(fg_w, fg_h, DXGI_FORMAT_R32_FLOAT, s.depth) ||
            !create_tex(fg_w, fg_h, DXGI_FORMAT_R16G16_FLOAT, s.mv))
        {
            r.fg_ring = {};
            r.fg_desc_heap.Reset();
            return false;
        }
        // 固定绑定：t0=共享 depth 输入 SRV, t1=共享 mv 输入 SRV（原地模式下空）, u0=fg_depth UAV, u1=fg_mv UAV,
        // u2=null UAV（占位，kD12FgDmHlsl 未声明 u2 但 UAV 表覆盖 u0..u3），u3=超分底向上去量化 MV UAV
        // （Perf #19 原地模式直接指向 tex_motion_cvt_share.d12，不再单独分配 d12_mv_dequant）。
        make_srv(r.tex_depth_share.d12.Get(), DXGI_FORMAT_R32_FLOAT, desc_at(static_cast<UINT>(i), 0));
        make_srv(use_inplace_mv ? nullptr : r.tex_motion_cvt_share.d12.Get(),
                 DXGI_FORMAT_R16G16_FLOAT, desc_at(static_cast<UINT>(i), 1));
        make_uav(s.depth.Get(), DXGI_FORMAT_R32_FLOAT, desc_at(static_cast<UINT>(i), 2));
        make_uav(s.mv.Get(), DXGI_FORMAT_R16G16_FLOAT, desc_at(static_cast<UINT>(i), 3));
        make_uav(nullptr, DXGI_FORMAT_R16G16_FLOAT, desc_at(static_cast<UINT>(i), 4));
        make_uav(mv_uav_dst, DXGI_FORMAT_R16G16_FLOAT, desc_at(static_cast<UINT>(i), 5));
    }
    r.fg_ring_depth_src = r.tex_depth_share.d12.Get();
    r.fg_ring_mv_src = r.tex_motion_cvt_share.d12.Get();
    r.fg_ring_mv_dequant_dst = mv_uav_dst;
    r.fg_ring_rw = fg_w;
    r.fg_ring_rh = fg_h;
    return true;
}

static void clear_d12_fg_ring(InstanceRes &r)
{
    r.fg_ring = {};
    r.fg_desc_heap.Reset();
    r.fg_desc_inc_size = 0;
    r.fg_ring_depth_src = nullptr;
    r.fg_ring_mv_src = nullptr;
    r.fg_ring_mv_dequant_dst = nullptr;
    r.fg_ring_rw = r.fg_ring_rh = 0;
    r.fg_ring_cursor = 0;
    r.fg_ring_logged = false;
    r.fg_prev_cam = {};
    r.fg_has_prev_cam = false;
    r.fg_dequant_logged = false;
    r.pending_fg_export = {};
    discard_target_fg_map_overlays(r);
    r.target_fg_map = {};
    r.target_fg_cursor = 0;
}

static void detach_d12_fg_ring_on_exit(InstanceRes &r)
{
    for (InstanceRes::D12FgSlot &s : r.fg_ring)
    {
        (void)s.depth.Detach();
        (void)s.mv.Detach();
    }
    // 2026-12-25（FFX 帧生成独立 UI 通道）：loader-lock 安全，仅清零不发回调/不取锁。
    for (InstanceRes::FgTargetEntry &entry : r.target_fg_map)
        entry.overlay_token = 0;
    (void)r.fg_desc_heap.Detach();
    r.fg_desc_inc_size = 0;
    r.fg_ring_depth_src = nullptr;
    r.fg_ring_mv_src = nullptr;
    r.fg_ring_mv_dequant_dst = nullptr;
}

// 2026-12-24（Fix #10B，Alt+F4 退出静态析构崩溃修复）：loader-lock 安全释放实例全部 COM 引用——
// 仅对 ComPtr Detach()（零 Release / 零阻塞锁 / 零 CloseHandle），避免 DllMain(DETACH) 后
// CRT 静态析构在驱动已卸载顺序下做 COM Release 触发 amdxc64 0xC0000409。
static void detach_instance_res_on_exit(InstanceRes &r)
{
    auto detach_shared_tex = [](SharedTex &t) {
        (void)t.d11.Detach();
        (void)t.d12.Detach();
        t.handle = nullptr;
    };
    detach_shared_tex(r.tex_color);
    detach_shared_tex(r.tex_depth_share);
    detach_shared_tex(r.tex_motion_cvt_share);
    detach_shared_tex(r.tex_reactive_share);
    detach_shared_tex(r.tex_output);
    (void)r.depth_share_uav.Detach();
    (void)r.motion_cvt_share_uav.Detach();
    (void)r.reactive_share_uav.Detach();
    (void)r.depth_share_srv.Detach();
    for (ComPtr<ID3D11Buffer> &cb : r.cloth_jfa_cbs)
        (void)cb.Detach();
    (void)r.cloth_apply_cb.Detach();
    for (ComPtr<ID3D11Texture2D> &t : r.cloth_jfa_tex)
        (void)t.Detach();
    for (ComPtr<ID3D11ShaderResourceView> &s : r.cloth_jfa_srv)
        (void)s.Detach();
    for (ComPtr<ID3D11UnorderedAccessView> &u : r.cloth_jfa_uav)
        (void)u.Detach();
    detach_d12_fg_ring_on_exit(r);
    (void)r.d12_mv_dequant.Detach();
    (void)r.upscale_dequant_heap.Detach();
    auto detach_src_srvs = [](std::array<SrcSrvSlot, 4> &slots) {
        for (SrcSrvSlot &s : slots)
        {
            (void)s.src.Detach();
            (void)s.srv.Detach();
            (void)s.aux_srv.Detach();
        }
    };
    detach_src_srvs(r.depth_src_srvs);
    detach_src_srvs(r.color_src_srvs);
    detach_src_srvs(r.motion_src_srvs);
    (void)r.color_share_uav.Detach();
    (void)r.output_linear_srv.Detach();
    (void)r.tex_output_pq_d11.Detach();
    (void)r.output_pq_uav.Detach();
    for (DirectOutUav &d : r.direct_out_uavs)
    {
        (void)d.src.Detach();
        (void)d.uav.Detach();
    }
    (void)r.depth_cb.Detach();
    (void)r.motion_cb.Detach();
    (void)r.merged_cb.Detach();
    (void)r.ctx_src.Detach();
    (void)r.game_ctx4.Detach();
    (void)r.pending_output_target.Detach();
    (void)r.pending_context.Detach();
    for (ZcInput &z : r.zc_inputs)
    {
        (void)z.src.Detach();
        detach_shared_tex(z.tex);
    }
    for (ZcOutput &z : r.zc_outputs)
    {
        (void)z.src.Detach();
        detach_shared_tex(z.tex);
    }
}

// 2026-12-24（无深度半透明前景深度补全，对齐上游 7df0f69）：按实例懒建 JFA 1/4 分辨率补全资源；失败 fail-open 返回 false。
static bool ensure_cloth_depth_jfa(InstanceRes &r,
                                   const ngx_dlssg::ClothDepthRepairParams &params)
{
    if (!params.valid || params.jfa_step_count == 0u || params.jfa_step_count > 6u ||
        g_d11dev == nullptr || !r.tex_depth_share.d11)
        return false;
    if (!r.depth_share_srv)
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
        sd.Format = DXGI_FORMAT_R32_FLOAT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(g_d11dev->CreateShaderResourceView(r.tex_depth_share.d11.Get(), &sd,
                                                      &r.depth_share_srv)) ||
            !r.depth_share_srv)
            return false;
    }
    bool cb_ready = (r.cloth_cb_radius_sq == params.max_radius_cells_sq &&
                     r.cloth_cb_step_count == params.jfa_step_count &&
                     r.cloth_apply_cb != nullptr);
    if (cb_ready)
    {
        for (std::uint32_t i = 0; i < params.jfa_step_count; ++i)
        {
            if (!r.cloth_jfa_cbs[i])
            {
                cb_ready = false;
                break;
            }
        }
    }
    if (!cb_ready)
    {
        for (int i = 0; i < 6; ++i)
            r.cloth_jfa_cbs[i].Reset();
        r.cloth_apply_cb.Reset();
        r.cloth_cb_radius_sq = 0;
        r.cloth_cb_step_count = 0;
        D3D11_BUFFER_DESC cbd {};
        cbd.ByteWidth = 32;
        cbd.Usage = D3D11_USAGE_IMMUTABLE;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        for (std::uint32_t i = 0; i < params.jfa_step_count; ++i)
        {
            const std::uint32_t step_data[8] = {
                params.jfa_steps[i], params.max_radius_cells_sq, 0u, 0u, 0u, 0u, 0u, 0u
            };
            D3D11_SUBRESOURCE_DATA init_sub {step_data, 0, 0};
            if (FAILED(g_d11dev->CreateBuffer(&cbd, &init_sub, &r.cloth_jfa_cbs[i])) ||
                !r.cloth_jfa_cbs[i])
            {
                for (int k = 0; k < 6; ++k)
                    r.cloth_jfa_cbs[k].Reset();
                r.cloth_apply_cb.Reset();
                return false;
            }
        }
        const std::uint32_t apply_data[8] = {
            0u, params.max_radius_cells_sq, 0u, 0u, 0u, 0u, 0u, 0u
        };
        D3D11_SUBRESOURCE_DATA apply_sub {apply_data, 0, 0};
        if (FAILED(g_d11dev->CreateBuffer(&cbd, &apply_sub, &r.cloth_apply_cb)) ||
            !r.cloth_apply_cb)
        {
            for (int k = 0; k < 6; ++k)
                r.cloth_jfa_cbs[k].Reset();
            r.cloth_apply_cb.Reset();
            return false;
        }
        r.cloth_cb_radius_sq = params.max_radius_cells_sq;
        r.cloth_cb_step_count = params.jfa_step_count;
    }
    if (r.cloth_jfa_qw != params.quarter_w || r.cloth_jfa_qh != params.quarter_h ||
        !r.cloth_jfa_tex[0] || !r.cloth_jfa_tex[1] ||
        !r.cloth_jfa_srv[0] || !r.cloth_jfa_srv[1] ||
        !r.cloth_jfa_uav[0] || !r.cloth_jfa_uav[1])
    {
        for (int i = 0; i < 2; ++i)
        {
            r.cloth_jfa_uav[i].Reset();
            r.cloth_jfa_srv[i].Reset();
            r.cloth_jfa_tex[i].Reset();
        }
        r.cloth_jfa_qw = 0;
        r.cloth_jfa_qh = 0;
        for (int i = 0; i < 2; ++i)
        {
            D3D11_TEXTURE2D_DESC td {};
            td.Width = params.quarter_w;
            td.Height = params.quarter_h;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R32G32_UINT;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            if (FAILED(g_d11dev->CreateTexture2D(&td, nullptr, &r.cloth_jfa_tex[i])) ||
                !r.cloth_jfa_tex[i])
                return false;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
            sd.Format = DXGI_FORMAT_R32G32_UINT;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = 1;
            if (FAILED(g_d11dev->CreateShaderResourceView(r.cloth_jfa_tex[i].Get(), &sd,
                                                          &r.cloth_jfa_srv[i])) ||
                !r.cloth_jfa_srv[i])
                return false;
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud {};
            ud.Format = DXGI_FORMAT_R32G32_UINT;
            ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            if (FAILED(g_d11dev->CreateUnorderedAccessView(r.cloth_jfa_tex[i].Get(), &ud,
                                                           &r.cloth_jfa_uav[i])) ||
                !r.cloth_jfa_uav[i])
                return false;
        }
        r.cloth_jfa_qw = params.quarter_w;
        r.cloth_jfa_qh = params.quarter_h;
    }
    return true;
}

// 2026-12-24（无深度半透明前景深度补全，对齐上游 7df0f69）：在 D3D11 底向上空间就地补全 reactiveB>0.5 && (stencil&4)==0 的丝带/裙摆前景深度。
static void dispatch_cloth_depth_repair(ID3D11DeviceContext *ctx, InstanceRes &r,
                                        ID3D11ShaderResourceView *stencil_srv,
                                        ID3D11ShaderResourceView *motion_srv)
{
    if (ctx == nullptr || !g_cloth_seed_cs || !g_cloth_jfa_cs || !g_cloth_apply_cs ||
        stencil_srv == nullptr || motion_srv == nullptr || !r.depth_share_uav)
        return;
    const ngx_dlssg::ClothDepthRepairParams params =
        ngx_dlssg::compute_cloth_depth_repair_params(r.rw, r.rh);
    if (!ensure_cloth_depth_jfa(r, params))
        return;
    const UINT qgx = (params.quarter_w + 7u) / 8u;
    const UINT qgy = (params.quarter_h + 7u) / 8u;

    // Pass 0（1/4 分辨率）：4×4 块内提取不透明角色锚点前景深度种子到 cloth_jfa_uav[0]。
    {
        ID3D11ShaderResourceView *srvs[3] = {
            r.depth_share_srv.Get(), stencil_srv, motion_srv
        };
        ID3D11UnorderedAccessView *uavs[1] = { r.cloth_jfa_uav[0].Get() };
        ctx->CSSetShader(g_cloth_seed_cs.Get(), nullptr, 0);
        ctx->CSSetShaderResources(0u, 3u, srvs);
        ctx->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
        ctx->Dispatch(qgx, qgy, 1u);
        ID3D11UnorderedAccessView *null_uav = nullptr;
        ID3D11ShaderResourceView *null_srvs[3] = { nullptr, nullptr, nullptr };
        ctx->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
        ctx->CSSetShaderResources(0u, 3u, null_srvs);
    }

    // 2026-12-24（Perf #15）：JFA 末尾 4 步 8/4/2/1 合并为单次 groupshared LDS 派发（7 派发/7 屏障 → 4 派发/4 屏障）。
    // 编译失败或步长序列非标准时 fail-open 回退原逐拍循环。
    const bool use_jfa_8421 = g_cloth_jfa_8421_cs != nullptr &&
        params.jfa_step_count >= 4u &&
        params.jfa_steps[params.jfa_step_count - 4u] == 8u &&
        params.jfa_steps[params.jfa_step_count - 3u] == 4u &&
        params.jfa_steps[params.jfa_step_count - 2u] == 2u &&
        params.jfa_steps[params.jfa_step_count - 1u] == 1u;
    const std::uint32_t single_step_count =
        use_jfa_8421 ? (params.jfa_step_count - 4u) : params.jfa_step_count;
    std::uint32_t cur_idx = 0u;
    if (single_step_count > 0u)
    {
        // Pass 1..K（1/4 分辨率 JFA 乒乓扩散，每步解绑避免 SRV/UAV 同纹理竞争）。
        ctx->CSSetShader(g_cloth_jfa_cs.Get(), nullptr, 0);
        for (std::uint32_t i = 0; i < single_step_count; ++i)
        {
            const std::uint32_t src_idx = cur_idx;
            const std::uint32_t dst_idx = cur_idx ^ 1u;
            // 2026-12-24（Perf #1）：绑预建 IMMUTABLE 常量缓冲，消除每帧 UpdateSubresource。
            ID3D11Buffer *cb0 = r.cloth_jfa_cbs[i].Get();
            ID3D11ShaderResourceView *srvs[1] = { r.cloth_jfa_srv[src_idx].Get() };
            ID3D11UnorderedAccessView *uavs[1] = { r.cloth_jfa_uav[dst_idx].Get() };
            ctx->CSSetConstantBuffers(0u, 1u, &cb0);
            ctx->CSSetShaderResources(0u, 1u, srvs);
            ctx->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
            ctx->Dispatch(qgx, qgy, 1u);
            ID3D11UnorderedAccessView *null_uav = nullptr;
            ID3D11ShaderResourceView *null_srvs[1] = { nullptr };
            ctx->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
            ctx->CSSetShaderResources(0u, 1u, null_srvs);
            cur_idx = dst_idx;
        }
    }
    if (use_jfa_8421)
    {
        const std::uint32_t src_idx = cur_idx;
        const std::uint32_t dst_idx = cur_idx ^ 1u;
        const UINT qgx16 = (params.quarter_w + 15u) / 16u;
        const UINT qgy16 = (params.quarter_h + 15u) / 16u;
        ID3D11ShaderResourceView *srvs[1] = { r.cloth_jfa_srv[src_idx].Get() };
        ID3D11UnorderedAccessView *uavs[1] = { r.cloth_jfa_uav[dst_idx].Get() };
        ctx->CSSetShader(g_cloth_jfa_8421_cs.Get(), nullptr, 0);
        ctx->CSSetShaderResources(0u, 1u, srvs);
        ctx->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
        ctx->Dispatch(qgx16, qgy16, 1u);
        ID3D11UnorderedAccessView *null_uav = nullptr;
        ID3D11ShaderResourceView *null_srvs[1] = { nullptr };
        ctx->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
        ctx->CSSetShaderResources(0u, 1u, null_srvs);
        cur_idx = dst_idx;
    }

    // Final Pass（全分辨率）：仅 reactiveB>0.5 && (stencil&4)==0 且更近像素回写前景深度。
    {
        const std::uint32_t final_idx = cur_idx;
        // 2026-12-24（Perf #1）：绑预建 IMMUTABLE Apply 常量缓冲，消除每帧 UpdateSubresource。
        ID3D11Buffer *cb0 = r.cloth_apply_cb.Get();
        ID3D11ShaderResourceView *srvs[3] = {
            stencil_srv, motion_srv, r.cloth_jfa_srv[final_idx].Get()
        };
        ID3D11UnorderedAccessView *uavs[1] = { r.depth_share_uav.Get() };
        ctx->CSSetShader(g_cloth_apply_cs.Get(), nullptr, 0);
        ctx->CSSetConstantBuffers(0u, 1u, &cb0);
        ctx->CSSetShaderResources(0u, 3u, srvs);
        ctx->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
        ctx->Dispatch((r.rw + 7u) / 8u, (r.rh + 7u) / 8u, 1u);
        ID3D11UnorderedAccessView *null_uav = nullptr;
        ID3D11ShaderResourceView *null_srvs[3] = { nullptr, nullptr, nullptr };
        ctx->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
        ctx->CSSetShaderResources(0u, 3u, null_srvs);
        ctx->CSSetShader(nullptr, nullptr, 0);
    }

    if (!r.cloth_depth_logged)
    {
        r.cloth_depth_logged = true;
        sdk_note(L"d11_fg_cloth_depth_repair active=1 render=%ux%u quarter=%ux%u radius_cells=%u steps=%u jfa8421=%d",
                 r.rw, r.rh, params.quarter_w, params.quarter_h,
                 params.max_radius_cells, params.jfa_step_count, use_jfa_8421 ? 1 : 0);
    }
}

// 输入颜色零拷贝（2026-11-28，Stage 1）：打开共享句柄后先建一次临时 typed SRV 验证。
// 为什么需要：FFX 在 D3D12 侧把 TYPELESS 纹理按真实颜色格式（SDR 为 R8G8B8A8_UNORM，HDR 为 R10G10B10A2_UNORM）读；
// 若游戏纹理实际不可按该格式建视图（BindFlags 缺失 / 格式族不符 / 设备不是同一个），
// 失败形态是"读到黑或花屏"而不是报错 —— 必须在建立缓存槽时先验一次、失败就回退拷贝。
// 为什么在 D3D11 侧建：CreateShaderResourceView(D3D11) 返回 HRESULT 可判；D3D12 侧
// 同名方法返回 void，只能靠 debug layer 才看得到失败。视图用完即释放（不缓存）。
// 依据：GpuInteropProbe P4 —— bind=0x28 + 23/TYPELESS 开放后 typed SRV 读取 diff_bytes=0。
// 2026-12-23：不再硬编码 R10G10B10A2_UNORM，按纹理真实格式映射（SDR 实机为 c27/R8G8B8A8_TYPELESS）。
bool zc_validate_typed_srv(ID3D11Texture2D *texture)
{
    if (texture == nullptr || !g_d11dev)
        return false;
    D3D11_TEXTURE2D_DESC td {};
    texture->GetDesc(&td);
    if (td.Format == DXGI_FORMAT_UNKNOWN)
        return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC desc {};
    desc.Format = output_enc_format_for(td.Format);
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

// 2026-12-20：SRV 4 槽 LRU 查找/分配；命中直接返回并刷新 tick。
SrcSrvSlot *find_or_alloc_src_srv_slot(std::array<SrcSrvSlot, 4> &slots,
                                       ID3D11Texture2D *tex, std::uint64_t &tick)
{
    for (SrcSrvSlot &slot : slots)
    {
        if (slot.src.Get() == tex)
        {
            slot.tick = ++tick;
            return &slot;
        }
    }
    SrcSrvSlot *evict = &slots[0];
    for (SrcSrvSlot &slot : slots)
    {
        if (!slot.src)
        {
            evict = &slot;
            break;
        }
        if (slot.tick < evict->tick)
            evict = &slot;
    }
    evict->src = tex;
    evict->srv.Reset();
    evict->aux_srv.Reset();
    evict->w = 0;
    evict->h = 0;
    evict->tick = ++tick;
    return evict;
}

// 以下旧 D3D12 motion/PQ/staging 释放与创建 helper 已随死路径移除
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
    // 2026-12-25：兼容 16-bit 升格颜色池（R16G16B16A16_UNORM），output_fmt 仍按 R10 判据。
    const bool want_pq_active_pool = want_pq_hdr &&
        mv_precision::is_pq_input_color_format(static_cast<std::uint32_t>(r.in_color_fmt)) &&
        is_r10_color_format(r.in_output_fmt);
    const bool want_output_post = want_pq_active_pool || want_downsample;
    const bool gpu_ready = !g_gpu_interop_ready ||
        (r.tex_color.d12 != nullptr && r.tex_depth_share.d12 != nullptr &&
         r.tex_motion_cvt_share.d12 != nullptr && r.tex_output.d12 != nullptr &&
         r.depth_share_uav != nullptr && r.motion_cvt_share_uav != nullptr &&
         r.depth_cb != nullptr && r.motion_cb != nullptr);
    const bool pool_ok =
        r.tex_color.d11 != nullptr &&
        gpu_ready &&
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
        // 是否启用 GPU PQ↔FP16 线性 HDR 链（FbPqChain=1）：仅当真实 HDR10 交换链、
        // 输入/输出均为 R10G10B10A2 且编解码 CS 已就绪时启用。原神 SDR 会话的 pre-FSR2
        // 颜色缓冲同样为 R10G10B10A2_TYPELESS（2026-12-19 实机 fmt=23），若仅按格式触发
        // 会把 SDR 内容误做 ST.2084 PQ 解码并强制 HDR 标志，导致 XeSS 在 SDR 下全角色拖影。
        // 2026-12-25：颜色池可能已升格为 R16G16B16A16_UNORM，使用纯逻辑判据兼容 23/24/11。
        const bool want_pq_linear = want_pq_hdr &&
            mv_precision::is_pq_input_color_format(static_cast<std::uint32_t>(color_fmt)) &&
            is_r10_color_format(output_fmt);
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
        r.motion_cvt_allow_uav =
            (r.tex_motion_cvt_share.d12->GetDesc().Flags &
             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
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
            {
                release_instance_res(sc);
                return false;
            }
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
            {
                release_instance_res(sc);
                return false;
            }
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
            {
                release_instance_res(sc);
                return false;
            }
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
            {
                release_instance_res(sc);
                return false;
            }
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
            {
                release_instance_res(sc);
                return false;
            }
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
        // FFX 输出格式映射（UAV 不能用 TYPELESS 格式，须用 typed 变体）。
        // 资源本体保持游戏 Typeless 以便 D3D11 CopyResource(游戏输出 ← 共享输出) 格式一致。
        // 2026-11-28（Stage 2）：映射抽成 output_enc_format_for()，输出零拷贝路径算同一个格式
        // （两处各写一份迟早分叉，而分叉的表现只是画面对不上、全程无报错）。
        const DXGI_FORMAT enc_fmt = want_pq_linear ? DXGI_FORMAT_R16G16B16A16_FLOAT : output_enc_format_for(output_fmt);
        r.output_enc_format = enc_fmt;
        // 2026-12-23：输入颜色落地格式按真实输入格式映射（SDR 实机为 c27/R8G8B8A8_TYPELESS->R8G8B8A8_UNORM），
        // 不再硬编码 R10G10B10A2_TYPELESS（后者与 R8G8B8A8_TYPELESS 不属于同格式族，违反 FFX 资源契约）。
        const DXGI_FORMAT color_enc_fmt = want_pq_linear
            ? DXGI_FORMAT_R16G16B16A16_FLOAT
            : output_enc_format_for(color_fmt);
        r.color_enc_format = color_enc_fmt;
        g_color_enc_fmt = color_enc_fmt;
        g_output_enc_fmt = enc_fmt;
        // 2026-12-20：预缓存池纹理的 FfxApiResource，避免每帧 4–5 次 ffxApiGetResourceDX12(GetDesc)。
        r.cached_res_color = ffxApiGetResourceDX12(r.tex_color.d12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
        r.cached_res_color.description.format = ffxApiGetSurfaceFormatDX12(color_enc_fmt);
        r.cached_res_depth = ffxApiGetResourceDX12(r.tex_depth_share.d12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
        r.cached_res_depth.description.format = FFX_API_SURFACE_FORMAT_R32_FLOAT;
        r.cached_res_motion = ffxApiGetResourceDX12(r.tex_motion_cvt_share.d12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
        r.cached_res_motion.description.format = FFX_API_SURFACE_FORMAT_R16G16_FLOAT;
        r.cached_res_reactive = ffxApiGetResourceDX12(r.tex_reactive_share.d12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
        r.cached_res_reactive.description.format = FFX_API_SURFACE_FORMAT_R8_UNORM;
        r.cached_res_output = ffxApiGetResourceDX12(r.tex_output.d12.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
        r.cached_res_output.description.format = ffxApiGetSurfaceFormatDX12(r.output_enc_format);
        g_pq_chain_active.store(r.pq_linear_active, std::memory_order_relaxed);
        return true;
    }

    // 清理：CPU staging 回退路径已移除——GPU 互操作未就绪时直接失败，
    // 由 dispatch 返回 false 让游戏走原有原生 FSR 路径（fail-open 不损画质）。
    sdk_note(L"gpu interop not ready stage=pool");
    return false;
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
            sc.last_use = ++g_ctx_lru_tick;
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
    slot->last_use = ++g_ctx_lru_tick;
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
    // 异常保护（2026-09-19，接入 FfxBackendTest 后实测发现）：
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
    // 2026-12-20：按实例自己的上次 D3D12 提交值等待（替代全局 g_shared_fence_value），
    // 避免多实例下实例 B 无谓等待实例 A 的 D3D12 提交；last_waited_fence 去重逻辑不变。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t_prep_wait_start = qpc_us();
#endif
    if (r.last_submitted_v2 != 0 && r.last_waited_fence < r.last_submitted_v2)
    {
        if (FAILED(r.game_ctx4->Wait(g_shared_fence11.Get(), r.last_submitted_v2)))
            return false;
        r.last_waited_fence = r.last_submitted_v2;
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
    //     · motion 当前选中的是**默认平方解码**变体（RAW 是诊断开关，行为保持不变）；
    //     · 两张输入纹理同尺寸（合并后共用同一套 id.xy，尺寸不同就不再等价）。
    // 变体选择（让 FfxMotionDecode 真正生效）：
    //   decode_motion=false → raw 变体（不解码）；否则 decode
    ID3D11ComputeShader *motion_cs = nullptr;
    if (!g_decode_motion && g_motion_raw_cs)
        motion_cs = g_motion_raw_cs.Get();
    else
        motion_cs = g_motion_decode_cs.Get();   // 可能为 nullptr（编译失败时）
    const bool motion_is_default = motion_cs != nullptr && motion_cs == g_motion_decode_cs.Get();

    // ---- 深度 t0 视图（2026-12-20：4 槽 LRU 缓存，并按纹理缓存对应 stencil SRV；重建时顺手记下尺寸，供合并判据）----
    bool depth_ready = false;
    SrcSrvSlot *depth_slot = nullptr;
    if (input.depth && g_depth_extract_cs && r.depth_share_uav)
    {
        depth_slot = find_or_alloc_src_srv_slot(r.depth_src_srvs, input.depth, r.depth_src_tick);
        if (!depth_slot->srv)
        {
            r.depth_src_w = r.depth_src_h = 0;   // 0 = 未知 ⇒ 拒绝合并
            // 按深度纹理实际格式选视图（绑定深度曾全 0；
            // DSV 深度可能为 D24 族或 D32 族——Load().x 统一得到 0..1）
            DXGI_FORMAT srv_fmt = DXGI_FORMAT_R32_FLOAT;
            DXGI_FORMAT stencil_srv_fmt = DXGI_FORMAT_UNKNOWN;
            D3D11_TEXTURE2D_DESC td {};
            input.depth->GetDesc(&td);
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
            depth_slot->w = td.Width;
            depth_slot->h = td.Height;
            r.depth_src_w = td.Width;
            r.depth_src_h = td.Height;
            D3D11_SHADER_RESOURCE_VIEW_DESC srv {};
            srv.Format = srv_fmt;
            srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srv.Texture2D.MipLevels = 1;
            if (FAILED(g_d11dev->CreateShaderResourceView(input.depth, &srv, &depth_slot->srv)))
                depth_slot->srv.Reset();
            // 2026-12-19：stencil 过滤 reactive 用的 G8 视图（失败 fail-open，退回原 reactive）。
            if (depth_slot->srv && stencil_srv_fmt != DXGI_FORMAT_UNKNOWN)
            {
                D3D11_SHADER_RESOURCE_VIEW_DESC st_srv {};
                st_srv.Format = stencil_srv_fmt;
                st_srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                st_srv.Texture2D.MipLevels = 1;
                if (FAILED(g_d11dev->CreateShaderResourceView(input.depth, &st_srv, &depth_slot->aux_srv)))
                    depth_slot->aux_srv.Reset();
            }
        }
        depth_ready = depth_slot->srv != nullptr;
        r.depth_src_w = depth_slot->w;
        r.depth_src_h = depth_slot->h;
    }
    // ---- motion t0 视图（2026-12-20：4 槽 LRU 缓存；同尺寸记在 motion_src_w/h）----
    // D3D11 侧 motion 解码——游戏 motion（R10G10B10A2 平方编码）→ 共享 R16G16_FLOAT。
    // 绕过原 D3D12 decode pass（金丝雀证实从不写 cvt）。
    bool motion_ready = false;
    SrcSrvSlot *motion_slot = nullptr;
    if (input.motion && g_motion_decode_cs && r.motion_cvt_share_uav)
    {
        motion_slot = find_or_alloc_src_srv_slot(r.motion_src_srvs, input.motion, r.motion_src_tick);
        if (!motion_slot->srv)
        {
            r.motion_src_w = r.motion_src_h = 0;
            D3D11_TEXTURE2D_DESC md {};
            input.motion->GetDesc(&md);
            D3D11_SHADER_RESOURCE_VIEW_DESC srv {};
            // 2026-12-25：升格后的 R16G16B16A16_UNORM 运动矢量纹理不能再以 R10G10B10A2_UNORM 建 SRV。
            srv.Format = static_cast<DXGI_FORMAT>(
                mv_precision::resolved_r10_or_r16_srv_format(static_cast<std::uint32_t>(md.Format)));
            srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srv.Texture2D.MipLevels = 1;
            if (FAILED(g_d11dev->CreateShaderResourceView(input.motion, &srv, &motion_slot->srv)))
                motion_slot->srv.Reset();
            if (motion_slot->srv)
            {
                motion_slot->w = md.Width;
                motion_slot->h = md.Height;
                r.motion_src_w = md.Width;
                r.motion_src_h = md.Height;
            }
        }
        motion_ready = motion_slot->srv != nullptr;
        r.motion_src_w = motion_slot->w;
        r.motion_src_h = motion_slot->h;
    }

    // 必要输入视图创建失败时只跳过 CS 会让 FFX 吃到上一帧或未初始化的深度/运动向量；
    // 必须在本帧 fail-open，不向 SDK 派发。
    if (!depth_ready || !motion_ready)
    {
        sdk_note(L"preprocess input view unavailable depth=%d motion=%d",
                 depth_ready ? 1 : 0, motion_ready ? 1 : 0);
        return false;
    }

    // ---- 2026-12-19（优化 A）：PQ 线性链输入颜色 SRV 提前到合并派发前准备 ----
    // 供合并变体（depth + motion + stencil? + pq_decode）同尺寸一次派发使用，同时记录尺寸。
    // 2026-12-20：升级 4 槽 LRU 缓存，消除双缓冲颜色纹理每帧重建 SRV。
    bool color_pq_ready = false;
    SrcSrvSlot *color_slot = nullptr;
    if (r.pq_linear_active && input.color != nullptr && r.color_share_uav != nullptr &&
        g_pq_decode_cs != nullptr)
    {
        color_slot = find_or_alloc_src_srv_slot(r.color_src_srvs, input.color, r.color_src_tick);
        if (!color_slot->srv)
        {
            D3D11_TEXTURE2D_DESC cdesc {};
            input.color->GetDesc(&cdesc);
            D3D11_SHADER_RESOURCE_VIEW_DESC srv {};
            // 2026-12-25：升格后的 R16G16B16A16_UNORM 颜色纹理不能再以 R10G10B10A2_UNORM 建 SRV。
            srv.Format = static_cast<DXGI_FORMAT>(
                mv_precision::resolved_r10_or_r16_srv_format(static_cast<std::uint32_t>(cdesc.Format)));
            srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srv.Texture2D.MipLevels = 1;
            if (FAILED(g_d11dev->CreateShaderResourceView(input.color, &srv, &color_slot->srv)))
                color_slot->srv.Reset();
            if (color_slot->srv)
            {
                color_slot->w = cdesc.Width;
                color_slot->h = cdesc.Height;
            }
        }
        color_pq_ready = color_slot->srv != nullptr && color_slot->w != 0 &&
                         color_slot->w == r.depth_src_w && color_slot->h == r.depth_src_h;
        r.color_src_w = color_slot->w;
        r.color_src_h = color_slot->h;
    }

    // ---- ①-a 合并派发（默认解码 + 同尺寸 → 一次写完 2~4 张 UAV）----
    // 2026-12-04：出厂默认 FfxUseReactiveMask=0 时改走 2-UAV 变体（仅写 u0 深度 + u1 motion），
    // 省去每帧整图 reactive UAV 写带宽；未编出 2-UAV 变体或开启 reactive 时走原 3-UAV 变体。
    // 2026-12-19（优化 A）：PQ 链且颜色/深度/motion 同尺寸时，优先选带 PQ 解码的合并变体
    // （t3=color / u3=color_share_uav），一次 Dispatch 完成，省去后续独立 pq_decode 派发。
    bool merged_done = false;
    bool pq_decoded_in_merged = false;
    const bool has_stencil_srv = depth_slot != nullptr && depth_slot->aux_srv != nullptr;
    const bool merged_2uav = !input.use_reactive_mask && g_depth_motion_no_reactive_cs != nullptr;
    const bool merged_stencil_3uav = !merged_2uav && g_depth_motion_stencil_reactive_cs != nullptr &&
                                     r.reactive_share_uav != nullptr && has_stencil_srv;
    const bool merged_3uav = !merged_2uav && !merged_stencil_3uav &&
                             g_depth_motion_cs != nullptr && r.reactive_share_uav != nullptr;
    const bool merged_2uav_pq = !input.use_reactive_mask && color_pq_ready &&
                                g_depth_motion_no_reactive_pq_cs != nullptr;
    const bool merged_stencil_3uav_pq = !merged_2uav && color_pq_ready &&
                                        g_depth_motion_stencil_reactive_pq_cs != nullptr &&
                                        r.reactive_share_uav != nullptr && has_stencil_srv;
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
            depth_slot->srv.Get(), motion_slot->srv.Get(),
            (!merged_2uav && merged_stencil_3uav) ? depth_slot->aux_srv.Get() : nullptr,
            pq_decoded_in_merged ? color_slot->srv.Get() : nullptr };
        game_context->CSSetShaderResources(0, srv_count, msrvs);
        ID3D11Buffer *mcbs[1] = { r.merged_cb.Get() };
        game_context->CSSetConstantBuffers(0, 1, mcbs);
        // ★ 槽序不可换：u0 = 提取后的深度（R32），u1 = 解码 motion（R16G16），
        //   u2 = reactive（R8，仅 3-UAV），u3 = PQ 解码输出（FP16，仅 PQ 合并变体）。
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
        ID3D11ShaderResourceView *srvs[] = { depth_slot->srv.Get() };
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
        ID3D11ShaderResourceView *srvs[] = { motion_slot->srv.Get() };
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
    // 2026-12-24（无深度半透明前景深度补全，对齐上游 7df0f69；Perf #1 移除前方重复调用）：
    // FG 激活时对 reactiveB>0.5 && (stencil&4)==0 的无深度半透明丝带/裙摆补全前景深度，
    // 在深度与运动提取全部完成后仅执行一次，避免合并路径下每帧执行两遍 JFA。
    if (g_fg_frame_export_cb.load(std::memory_order_acquire) != nullptr &&
        depth_ready && motion_ready && has_stencil_srv &&
        r.depth_src_w == r.rw && r.depth_src_h == r.rh &&
        r.motion_src_w == r.rw && r.motion_src_h == r.rh)
    {
        dispatch_cloth_depth_repair(game_context, r, depth_slot->aux_srv.Get(), motion_slot->srv.Get());
    }
    // 2026-12-23（FFX FG 重塑）：D3D11 侧不再做任何 FG 翻转/抓帧；所有 FG 捕获已迁到下方
    // 同一 D3D12 命令列表内 ffxDispatch 完成后的原生 UpscaleEnd 捕获（ensure_d12_fg_ring/CS）。
    // ---- 输入颜色零拷贝（2026-11-28，Stage 1，opt-in FfxZeroCopy）----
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
            else if (color_slot != nullptr && color_slot->srv && r.color_share_uav && g_pq_decode_cs)
            {
                // ST.2084 PQ → scRGB 线性 FP16（80 nit = 1.0）：D3D11 CS 解码写共享 R16G16B16A16_FLOAT。
                ID3D11ShaderResourceView *srvs[1] = { color_slot->srv.Get() };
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

    // ---- 输出零拷贝（2026-11-28，Stage 2，opt-in FfxZeroCopyOutput）----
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
        // 本行只会在**请求位=1**（= FfxZeroCopy 与 FfxZeroCopyOutput 同时为 1）时产生；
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
    // 2026-12-20（单 Signal 合并）：统一使用 g_shared_fence 同时承担命令环完成与跨 API 交接。
    // 每条提交的 v2 单调递增（g_shared_fence_value：D3D11 Signal 占奇数、D3D12 Signal 占偶数），
    // 槽位完成只需比较 completed >= slot.fence_value，OptiScaler 计时读取按 D3D12 完成槽位推进，
    // 省去每帧一次独立的 ID3D12CommandQueue::Signal 内核提交。
    ID3D12Fence *task_fence = g_shared_fence.Get();
    if (task_fence == nullptr || g_queue == nullptr)
        return false;
    const UINT64 completed = task_fence->GetCompletedValue();
    if (g_optiscaler_read_time != nullptr && !g_optiscaler_time_seh_tripped)
    {
        // 只取已完成的 D3D12 提交值（偶数槽），D3D11 的奇数 v1 完成不会提前触发 16B Readback 读取。
        UINT64 completed_d12 = 0;
        for (const On12CommandSlot &s : g_on12_command_slots)
        {
            if (s.fence_value != 0 && s.fence_value <= completed && s.fence_value > completed_d12)
                completed_d12 = s.fence_value;
        }
        if (optiscaler_time::should_read_upscaling_time(
                completed_d12, g_optiscaler_time_submitted_fence, g_optiscaler_time_read_fence))
        {
            const bool read_ok =
                (g_optiscaler_read_time_abi == optiscaler_time::AbiKind::V10_1_ThreeArg)
                    ? optiscaler_time::invoke_read_upscaling_time_v10_1_seh(
                          reinterpret_cast<optiscaler_time::ReadUpscalingTimeV10_1Fn>(
                              g_optiscaler_read_time),
                          g_queue.Get())
                    : optiscaler_time::invoke_read_upscaling_time_seh(
                          g_optiscaler_read_time, g_queue.Get());
            if (read_ok)
            {
                g_optiscaler_time_read_fence = completed_d12;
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
    const std::uint32_t slot_idx =
        g_on12_command_slot_cursor++ % static_cast<std::uint32_t>(g_on12_command_slots.size());
    On12CommandSlot &slot = g_on12_command_slots[slot_idx];
    if (!slot.allocator || !slot.list)
        return false;
    if (slot.fence_value != 0 && completed < slot.fence_value)
    {
        // 超时保护：GPU 卡死时不再无限挂起（1s 后失败返回，上层 fail-open）。
        // 每槽独立 auto-reset event，且在每次 WAIT_OBJECT_0 后重新核对 GetCompletedValue：
        // 若另一槽早先注册的 SetEventOnCompletion 迟到，其信号可能唤醒本槽但本槽 fence 未完成，
        // 绝不能在未完成时 Reset 仍在 GPU 执行的 allocator。
        HANDLE wait_event = slot.fence_event != nullptr ? slot.fence_event : g_fence_event;
        if (wait_event == nullptr)
            return false;
        const ULONGLONG deadline = GetTickCount64() + 1000;
        while (task_fence->GetCompletedValue() < slot.fence_value)
        {
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline)
                return false;
            const DWORD remaining = static_cast<DWORD>(deadline - now);
            if (FAILED(task_fence->SetEventOnCompletion(slot.fence_value, wait_event)))
                return false;
            const DWORD wait_rc = perf_probe::wait_single_object_counted(wait_event, remaining);
            if (wait_rc == WAIT_TIMEOUT)
                return false;
            if (wait_rc != WAIT_OBJECT_0)
                return false;
        }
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

    // 相机基与重投影矩阵：优先逐实例 NativeCameraSnapshot（call_params.camera），失败时退回到位姿向量。
    // 2026-12-24（Perf/Fix #2）：仅在 FG 导出回调激活时才执行相机重投影与 MV 去量化 CS；
    // 关闭帧生成时纯超分直通原生 motionVectors，省去每帧 1080p CS、3 道屏障与 4×4 矩阵求逆，并保留原生 10-bit 平方根微动精度。
    const FgFrameExportFn fg_export_cb = g_fg_frame_export_cb.load(std::memory_order_acquire);
    ngx_dlssg::CameraBasis fg_cur_basis {};
    const char *fg_cam_src = "none";
    bool fg_dequant_enabled = false;
    bool fg_reset_eff = reset;
    ngx_dlssg::CameraMatricesResult fg_cm {};
    float fg_dm_cb[17] {};
    if (fg_export_cb != nullptr)
    {
        if (input.camera_pose.valid && !input.camera_pose.orthographic &&
            input.camera_pose.camera_id != 0u)
        {
            ngx_dlssg::CameraPoseInput cam_in {};
            cam_in.valid = true;
            cam_in.orthographic = false;
            cam_in.camera_id = input.camera_pose.camera_id;
            std::memcpy(cam_in.w2c, input.camera_pose.w2c, sizeof(cam_in.w2c));
            cam_in.fov_v_rad = input.camera_pose.fov_v_rad;
            // 与 MLFI 4.0.2 内部 0x1800F76EC 一致：aspect = render_w / render_h。
            cam_in.aspect = (r.rw > 0u && r.rh > 0u)
                ? static_cast<float>(r.rw) / static_cast<float>(r.rh)
                : input.camera_pose.aspect;
            cam_in.near_z = input.camera_pose.near_z;
            cam_in.far_z = input.camera_pose.far_z;
            if (ngx_dlssg::decode_unity_camera_basis(cam_in, fg_cur_basis))
                fg_cam_src = "native_cam";
            else
                fg_cur_basis = {};
        }
        if (!fg_cur_basis.valid && input.camera_pose_valid && r.rw > 0u && r.rh > 0u)
    {
        const double aspect = static_cast<double>(r.rw) / static_cast<double>(r.rh);
        double right[3] = { input.camera_right[0], input.camera_right[1], input.camera_right[2] };
        double up[3] = { input.camera_up[0], input.camera_up[1], input.camera_up[2] };
        double fwd[3] = { input.camera_forward[0], input.camera_forward[1], input.camera_forward[2] };
        bool ok = ngx_dlssg::normalize3_d(right) && ngx_dlssg::normalize3_d(fwd);
        if (ok)
        {
            double fwd_cross_right[3] {};
            ngx_dlssg::cross3_d(fwd, right, fwd_cross_right);
            ok = ngx_dlssg::normalize3_d(fwd_cross_right) &&
                 ngx_dlssg::dot3_d(fwd_cross_right, up) > 0.5;
            if (ok)
            {
                for (int i = 0; i < 3; ++i)
                {
                    fg_cur_basis.right[i] = right[i];
                    fg_cur_basis.up[i] = fwd_cross_right[i];
                    fg_cur_basis.fwd[i] = fwd[i];
                    fg_cur_basis.pos[i] = input.camera_position[i];
                }
                fg_cur_basis.camera_id = 1u;
                fg_cur_basis.fov_v_rad = input.camera_fov_vertical;
                fg_cur_basis.aspect = aspect;
                fg_cur_basis.near_z = input.camera_near;
                fg_cur_basis.far_z = input.camera_far;
                if (fg_cur_basis.fov_v_rad > 0.01 && fg_cur_basis.fov_v_rad < 3.13 &&
                    aspect > 0.01 && aspect < 100.0 &&
                    fg_cur_basis.near_z > 1e-4 &&
                    fg_cur_basis.far_z > fg_cur_basis.near_z + 1e-3)
                {
                    fg_cur_basis.valid = true;
                    fg_cam_src = "fallback_pose";
                }
            }
        }
    }
        const bool fg_cam_switched = (fg_cur_basis.valid && r.fg_has_prev_cam &&
                                      r.fg_prev_cam.camera_id != fg_cur_basis.camera_id);
        fg_reset_eff = reset || fg_cam_switched;
        fg_cm = ngx_dlssg::compute_camera_matrices(
            fg_cur_basis, r.fg_has_prev_cam ? &r.fg_prev_cam : nullptr, fg_reset_eff);
        fg_dequant_enabled = fg_cm.valid && fg_cm.has_prev_reprojection && !fg_reset_eff;
        std::memcpy(fg_dm_cb, fg_cm.clip_to_prev_clip, sizeof(fg_cm.clip_to_prev_clip));
        const std::uint32_t deq = fg_dequant_enabled ? 1u : 0u;
        std::memcpy(&fg_dm_cb[16], &deq, sizeof(std::uint32_t));
    }

    bool pre_dm_fused_fg = false;
    bool use_inplace_mv = false;
    std::size_t fg_slot_idx = 0;
    InstanceRes::D12FgSlot *fg_slot = nullptr;
    if (fg_export_cb != nullptr && active_output_d12 != nullptr && ensure_d12_fg_pipelines())
    {
        const bool can_inplace_mv = g_d12_fg_dm_inplace_pso != nullptr &&
            r.tex_motion_cvt_share.d12 != nullptr && r.motion_cvt_allow_uav;
        if (can_inplace_mv && ensure_d12_fg_ring(r, true))
        {
            pre_dm_fused_fg = true;
            use_inplace_mv = true;
        }
        else if (ensure_d12_upscale_mv_dequant(r, false) && ensure_d12_fg_ring(r, false))
        {
            pre_dm_fused_fg = true;
            use_inplace_mv = false;
        }
        if (pre_dm_fused_fg)
        {
            fg_slot_idx = static_cast<std::size_t>(r.fg_ring_cursor % InstanceRes::k_d12_fg_ring);
            fg_slot = &r.fg_ring[fg_slot_idx];
        }
    }
    const bool use_dequant_mv = pre_dm_fused_fg;

    D3D12_RESOURCE_BARRIER pre_barriers[9] {};
    UINT pre_barrier_count = 0;
    for (ID3D12Resource *resource : inputs)
    {
        const bool mv_inplace_res = use_inplace_mv &&
            resource == r.tex_motion_cvt_share.d12.Get();
        push_barrier(pre_barriers, pre_barrier_count, resource,
                     D3D12_RESOURCE_STATE_COMMON,
                     mv_inplace_res ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                                    : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    // FFX：color/depth/motion 全为共享纹理（SRV），输出直写共享输出（UAV）
    // 2026-11-28（Stage 2）：输出零拷贝命中时写的是**游戏自己的输出纹理**，自建共享输出纹理
    // 本帧不参与（它的两条 barrier 一并跳过 —— 对没用到的资源做 transition 会让驱动白等）。
    push_barrier(pre_barriers, pre_barrier_count, active_output_d12,
                 D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (pre_dm_fused_fg)
    {
        push_barrier(pre_barriers, pre_barrier_count, fg_slot->depth.Get(),
                     D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        push_barrier(pre_barriers, pre_barrier_count, fg_slot->mv.Get(),
                     D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    if (use_dequant_mv && !use_inplace_mv)
    {
        push_barrier(pre_barriers, pre_barrier_count, r.d12_mv_dequant.Get(),
                     D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    if (pre_barrier_count != 0)
        cmd->ResourceBarrier(pre_barrier_count, pre_barriers);
    // 2026-12-23（超分 P1）：在 ffxDispatch 之前派发去量化 DM CS，供超分器使用无量化静态世界 MV。
    if (pre_dm_fused_fg)
    {
        ID3D12DescriptorHeap *fg_heaps[] = { r.fg_desc_heap.Get() };
        cmd->SetDescriptorHeaps(1, fg_heaps);
        cmd->SetComputeRootSignature(g_d12_fg_root_sig.Get());
        D3D12_GPU_DESCRIPTOR_HANDLE srv_gpu = r.fg_desc_heap->GetGPUDescriptorHandleForHeapStart();
        srv_gpu.ptr += static_cast<UINT64>(fg_slot_idx * 6u) * r.fg_desc_inc_size;
        D3D12_GPU_DESCRIPTOR_HANDLE uav_gpu = r.fg_desc_heap->GetGPUDescriptorHandleForHeapStart();
        uav_gpu.ptr += static_cast<UINT64>(fg_slot_idx * 6u + 2u) * r.fg_desc_inc_size;
        cmd->SetComputeRootDescriptorTable(0, srv_gpu);
        cmd->SetComputeRootDescriptorTable(1, uav_gpu);
        cmd->SetComputeRoot32BitConstants(2, 17, fg_dm_cb, 0);
        cmd->SetPipelineState(use_inplace_mv ? g_d12_fg_dm_inplace_pso.Get() : g_d12_fg_dm_pso.Get());
        cmd->Dispatch((r.rw + 7u) / 8u, (r.rh + 7u) / 8u, 1u);
    }
    if (use_dequant_mv)
    {
        D3D12_RESOURCE_BARRIER mv_pre[1] {};
        UINT mv_pre_count = 0;
        push_barrier(mv_pre, mv_pre_count,
                     use_inplace_mv ? r.tex_motion_cvt_share.d12.Get() : r.d12_mv_dequant.Get(),
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (mv_pre_count != 0)
            cmd->ResourceBarrier(mv_pre_count, mv_pre);
    }
    ffxDispatchDescUpscale dispatch {};
    dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    dispatch.commandList = cmd;
    // 2026-12-20：池纹理直接复用 ensure_pool 预缓存的 FfxApiResource（省 4~5 次 GetDesc/帧）；
    // 仅动态零拷贝纹理（zc_color / zc_out）才按需调用 ffxApiGetResourceDX12。
    dispatch.color = zc_color != nullptr
        ? ffxApiGetResourceDX12(zc_color, FFX_API_RESOURCE_STATE_COMPUTE_READ)
        : r.cached_res_color;
    if (zc_color != nullptr)
    {
        dispatch.color.description.format = ffxApiGetSurfaceFormatDX12(r.color_enc_format);
    }
    dispatch.depth = r.cached_res_depth;
    dispatch.motionVectors = (use_dequant_mv && !use_inplace_mv)
        ? r.cached_res_motion_dequant : r.cached_res_motion;
    // reactive（motion B 通道提取，共享 R8）——历史"无改善"结论在 motion=0 坏基线上，重估
    if (input.use_reactive_mask && r.tex_reactive_share.d12)
    {
        dispatch.reactive = r.cached_res_reactive;
    }
    // P2：输出格式取**本实例**池的落地格式（全局镜像会被另一实例的池构建覆盖）。
    // Stage 2：零拷贝命中时改用**游戏输出纹理**的 typed 映射（同一 helper，23→24）。
    if (zc_out != nullptr)
    {
        dispatch.output = ffxApiGetResourceDX12(zc_out, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
        dispatch.output.description.format =
            ffxApiGetSurfaceFormatDX12(zc_out_enc);
    }
    else
    {
        dispatch.output = r.cached_res_output;
    }
    dispatch.jitterOffset = {input.jitter_x, input.jitter_y};
    dispatch.motionVectorScale = {input.motion_scale_x, input.motion_scale_y};
    dispatch.renderSize = {input.render_w, input.render_h};
    // 2026-12-23（超分后端 P0 契约校验）：显式填写 upscaleSize 与 FSR 4.1.2 非线性 dispatch.flags，
    // 与 create_context 的 FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE 共用同一谓词（!pq_linear_active && g_non_linear），
    // 避免 Create 与 Dispatch 色彩空间标志失配。
    dispatch.upscaleSize = {r.uw, r.uh};
    {
        std::uint32_t dispatch_flags = 0u;
        if (!r.pq_linear_active && g_non_linear)
        {
            dispatch_flags = g_swapchain_hdr.load(std::memory_order_acquire)
                ? FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_PQ
                : FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
        }
        dispatch.flags = dispatch_flags;
        g_last_dispatch_flags.store(dispatch_flags, std::memory_order_relaxed);
    }
    dispatch.enableSharpening = input.enable_sharpening;
    dispatch.sharpness = input.sharpness;
    dispatch.frameTimeDelta = input.frame_time_delta_ms;
    dispatch.preExposure = input.pre_exposure;
    dispatch.reset = reset;
    dispatch.cameraNear = input.camera_near;
    dispatch.cameraFar = input.camera_far;
    dispatch.cameraFovAngleVertical = input.camera_fov_vertical;
    dispatch.viewSpaceToMetersFactor = 1.0f;

    // 2026-12-25（OSD 上采样 GPU 耗时，按 §二.5 降采样至 1/32 帧）：
    // 先回读当前已完成槽位的时间戳（无锁无等待），仅每 32 帧在异步计算队列写一次起止时间戳
    // （约 8 Hz，满足 500ms OSD 刷新且避免每帧 EndQuery(TIMESTAMP) 触发计算队列管线排空）。
    static std::uint32_t s_upscale_ts_seq = 0;
    bool record_ts = false;
    if (g_upscale_timing_enabled.load(std::memory_order_relaxed))
    {
        if (!g_upscale_ts_init_attempted && g_d12dev && g_queue)
        {
            g_upscale_ts_init_attempted = true;
            UINT64 freq = 0;
            if (SUCCEEDED(g_queue->GetTimestampFrequency(&freq)) && freq > 0)
            {
                D3D12_QUERY_HEAP_DESC qhd {};
                qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
                qhd.Count = static_cast<UINT>(g_on12_command_slots.size() * 2);
                D3D12_HEAP_PROPERTIES hp {};
                hp.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC rd {};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rd.Width = static_cast<UINT64>(qhd.Count) * sizeof(UINT64);
                rd.Height = 1;
                rd.DepthOrArraySize = 1;
                rd.MipLevels = 1;
                rd.SampleDesc.Count = 1;
                rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if (SUCCEEDED(g_d12dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&g_upscale_ts_heap))) &&
                    SUCCEEDED(g_d12dev->CreateCommittedResource(
                        &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                        nullptr, IID_PPV_ARGS(&g_upscale_ts_readback))))
                {
                    g_upscale_ts_freq = freq;
                }
                else
                {
                    g_upscale_ts_heap.Reset();
                    g_upscale_ts_readback.Reset();
                }
            }
        }
        if (g_upscale_ts_heap && g_upscale_ts_readback && g_upscale_ts_freq > 0)
        {
            if (slot.ts_recorded)
            {
                D3D12_RANGE rr {
                    static_cast<SIZE_T>(slot_idx * 2) * sizeof(UINT64),
                    static_cast<SIZE_T>(slot_idx * 2 + 2) * sizeof(UINT64)
                };
                void *mapped = nullptr;
                if (SUCCEEDED(g_upscale_ts_readback->Map(0, &rr, &mapped)) && mapped != nullptr)
                {
                    const auto *ts = reinterpret_cast<const UINT64 *>(mapped);
                    const UINT64 t0 = ts[slot_idx * 2];
                    const UINT64 t1 = ts[slot_idx * 2 + 1];
                    D3D12_RANGE wr { 0, 0 };
                    g_upscale_ts_readback->Unmap(0, &wr);
                    if (t1 > t0)
                    {
                        const float ms = static_cast<float>(
                            static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(g_upscale_ts_freq));
                        if (ms > 0.01f && ms < 200.0f)
                        {
                            g_upscale_latest_ms.store(ms, std::memory_order_relaxed);
                            const float prev_avg = g_upscale_avg_ms.load(std::memory_order_relaxed);
                            const float next_avg = (prev_avg <= 0.0f) ? ms : (prev_avg * 0.85f + ms * 0.15f);
                            g_upscale_avg_ms.store(next_avg, std::memory_order_relaxed);
                        }
                    }
                }
                slot.ts_recorded = false;
            }
            if ((s_upscale_ts_seq++ & 31u) == 0u)
            {
                cmd->EndQuery(g_upscale_ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot_idx * 2);
                record_ts = true;
            }
        }
    }
    else
    {
        slot.ts_recorded = false;
    }

    const ffxReturnCode_t rc = g_runtime.dispatch(
        &sc.ctx, reinterpret_cast<const ffxDispatchDescHeader *>(&dispatch));
    if (record_ts && rc == FFX_API_RETURN_OK)
    {
        cmd->EndQuery(g_upscale_ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot_idx * 2 + 1);
        cmd->ResolveQueryData(g_upscale_ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                              slot_idx * 2, 2, g_upscale_ts_readback.Get(),
                              static_cast<UINT64>(slot_idx * 2) * sizeof(UINT64));
        slot.ts_recorded = true;
    }
    g_last_ffx_dispatch_rc.store(static_cast<int>(rc), std::memory_order_relaxed);
    if (rc != FFX_API_RETURN_OK)
    {
        sdk_note(L"gpu ffxDispatch rc=%d stage=direct", static_cast<int>(rc));
        // 失败命令列表不得提交：不得 ExecuteCommandLists、不得登记 pending / CopyResource。
        // 同步关闭 cmd 使槽位可复用于下次 dispatch（不提交就不会在 GPU 上执行）。
        (void)cmd->Close();
        return false;
    }

    // 2026-12-24（Perf #3）：ffxDispatch 成功后 u3 去量化 MV 与 fg depth/mv 均已写好；
    // 移除每帧 4K HUDLess CS 与 fg_pre 屏障（消费者已改为 Phase 2B/2C 抓帧）。
    if (pre_dm_fused_fg && fg_slot != nullptr)
    {
        r.fg_ring_cursor++;
        if (!r.fg_ring_logged)
        {
            r.fg_ring_logged = true;
            sdk_note(L"d3d12_fg_dm_only active=1 render=%ux%u fg=%ux%u inplace_mv=%d",
                     r.rw, r.rh, r.fg_ring_rw, r.fg_ring_rh, use_inplace_mv ? 1 : 0);
        }
    }

#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    // 2026-12-26（FFX 超分 + NGX/OptiScaler DLSS-G 帧生成协同）：更新 FFX 池的 D3D11 depth/mv 快照。
    if (r.tex_depth_share.d11 && r.tex_motion_cvt_share.d11)
    {
        std::lock_guard<std::mutex> slock(g_ffx_dlssg_snap_mutex);
        const bool changed = (g_ffx_dlssg_snap_depth.Get() != r.tex_depth_share.d11.Get()) ||
                             (g_ffx_dlssg_snap_motion.Get() != r.tex_motion_cvt_share.d11.Get()) ||
                             (g_ffx_dlssg_snap_rw != r.rw) || (g_ffx_dlssg_snap_rh != r.rh);
        if (changed)
        {
            g_ffx_dlssg_snap_depth = r.tex_depth_share.d11;
            g_ffx_dlssg_snap_motion = r.tex_motion_cvt_share.d11;
            g_ffx_dlssg_snap_rw = r.rw;
            g_ffx_dlssg_snap_rh = r.rh;
            g_ffx_dlssg_snap_dw = r.dw;
            g_ffx_dlssg_snap_dh = r.dh;
            g_ffx_dlssg_snap_out_fmt = static_cast<std::uint32_t>(r.in_output_fmt);
            ++g_ffx_dlssg_snap_epoch;
        }
        g_ffx_dlssg_snap_valid = true;
    }
#endif
    // 全部归还 COMMON（跨 API 交接契约），再交给 D3D11 侧
    D3D12_RESOURCE_BARRIER post_barriers[8] {};
    UINT post_barrier_count = 0;
    push_barrier(post_barriers, post_barrier_count, active_output_d12,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_COMMON);
    if (pre_dm_fused_fg && fg_slot != nullptr)
    {
        push_barrier(post_barriers, post_barrier_count, fg_slot->depth.Get(),
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_COMMON);
        push_barrier(post_barriers, post_barrier_count, fg_slot->mv.Get(),
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_COMMON);
    }
    if (use_dequant_mv && !use_inplace_mv)
    {
        push_barrier(post_barriers, post_barrier_count, r.d12_mv_dequant.Get(),
                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    }
    for (ID3D12Resource *resource : inputs)
    {
        push_barrier(post_barriers, post_barrier_count, resource,
                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    }
    if (post_barrier_count != 0)
        cmd->ResourceBarrier(post_barrier_count, post_barriers);
    if (FAILED(cmd->Close()))
        return false;
    ID3D12CommandList *lists[] = {cmd};
    g_queue->ExecuteCommandLists(1, lists);
    const std::uint64_t v2 = g_shared_fence_value + 1;
    // 2026-12-20（单 Signal 合并）：只发一次 g_shared_fence Signal（跨 API 交接 + 命令环完成共用）。
    // 失败时槽位置死（Reset allocator/list 并清零 fence_value），绝不推进 g_shared_fence_value。
    const HRESULT hr_signal_shared = g_queue->Signal(g_shared_fence.Get(), v2);
    if (FAILED(hr_signal_shared))
    {
        slot.allocator.Reset();
        slot.list.Reset();
        slot.fence_value = 0;
        sdk_note(L"d3d12 shared signal failed hr=0x%08X slot disabled",
                 static_cast<unsigned>(hr_signal_shared));
        return false;
    }
    slot.fence_value = v2;
    g_shared_fence_value = v2;
    r.last_submitted_v2 = v2;
    ensure_optiscaler_time_probed();
    g_optiscaler_time_submitted_fence = v2;
    // 2026-12-23（超分 P1）：只要本帧相机基有效就刷新上一帧相机基（纯超分无 FG 回调也需第 2 帧起拥有 prev_cam）。
    // 2026-12-24（Perf/Fix #2）：仅 FG 激活时维护上一帧相机基；关闭帧生成时清空，
    // 避免随后切回开 FG 时把过渡期间的旧相机基当作 prev_cam。
    if (fg_export_cb != nullptr && fg_cur_basis.valid)
    {
        r.fg_prev_cam = fg_cur_basis;
        r.fg_has_prev_cam = true;
    }
    else
    {
        r.fg_prev_cam = {};
        r.fg_has_prev_cam = false;
    }
    g_upscale_mv_dequant_active.store(use_dequant_mv && fg_dequant_enabled, std::memory_order_relaxed);
    g_upscale_mv_dequant_src.store(fg_cam_src, std::memory_order_relaxed);
    g_upscale_mv_dequant_mode.store(pre_dm_fused_fg ? "fused_fg" : "off",
                                    std::memory_order_relaxed);
    if (pre_dm_fused_fg && fg_export_cb != nullptr && fg_slot != nullptr)
    {
        if (!r.fg_dequant_logged && fg_dequant_enabled)
        {
            r.fg_dequant_logged = true;
            sdk_note(L"d3d12_fg_mv_dequant active=1 src=%hs", fg_cam_src);
        }
        // 2026-12-24（Perf #8）：同步模式直接导出当前帧；异步模式先保存本帧元数据到
        // pending_fg_export，并按 input.output_target 查找上一轮已落盘到该输出纹理的 FG 环槽（对齐 7645280）。
        InstanceRes::FgSavedExport cur_fg {};
        cur_fg.slot_idx = fg_slot_idx;
        cur_fg.fence_value = v2;
        cur_fg.render_w = (r.fg_ring_rw > 0u) ? r.fg_ring_rw : input.render_w;
        cur_fg.render_h = (r.fg_ring_rh > 0u) ? r.fg_ring_rh : input.render_h;
        cur_fg.display_w = input.display_w;
        cur_fg.display_h = input.display_h;
        // CS #1 已把 depth/mv 垂直翻转并把 mv.y 取反 ⇒ jitter_y 取反、motion_scale_y 保持正号。
        // 2026-12-25（Fix #14）：>1.0x 时按 fg_w/render_w 同步缩放 jitter 与 motion_scale 匹配下采样后的 FG 槽。
        const float fg_sx = static_cast<float>(cur_fg.render_w) /
            static_cast<float>(std::max(1u, input.render_w));
        const float fg_sy = static_cast<float>(cur_fg.render_h) /
            static_cast<float>(std::max(1u, input.render_h));
        cur_fg.jitter_x = input.jitter_x * fg_sx;
        cur_fg.jitter_y = -input.jitter_y * fg_sy;
        cur_fg.motion_scale_x = input.motion_scale_x * fg_sx;
        cur_fg.motion_scale_y = input.motion_scale_y * fg_sy;
        cur_fg.frame_time_delta_ms = input.frame_time_delta_ms;
        // 2026-12-23（MLFI 4.0.2 静态世界 MV 去量化）：回传实际去量化开关与相机来源。
        cur_fg.mv_dequant_active = fg_dequant_enabled;
        cur_fg.camera_src = fg_cam_src;
        if (fg_cm.valid)
        {
            cur_fg.camera_near = fg_cm.near_z;
            cur_fg.camera_far = fg_cm.far_z;
            cur_fg.camera_fov_vertical = fg_cm.fov_v_rad;
            for (int i = 0; i < 3; ++i)
            {
                cur_fg.camera_position[i] = fg_cm.pos[i];
                cur_fg.camera_up[i] = fg_cm.up[i];
                cur_fg.camera_right[i] = fg_cm.right[i];
                cur_fg.camera_forward[i] = fg_cm.fwd[i];
            }
            cur_fg.camera_pose_valid = true;
        }
        else
        {
            cur_fg.camera_near = input.camera_near;
            cur_fg.camera_far = input.camera_far;
            cur_fg.camera_fov_vertical = input.camera_fov_vertical;
            std::memcpy(cur_fg.camera_position, input.camera_position, sizeof(cur_fg.camera_position));
            std::memcpy(cur_fg.camera_up, input.camera_up, sizeof(cur_fg.camera_up));
            std::memcpy(cur_fg.camera_right, input.camera_right, sizeof(cur_fg.camera_right));
            std::memcpy(cur_fg.camera_forward, input.camera_forward, sizeof(cur_fg.camera_forward));
            cur_fg.camera_pose_valid = input.camera_pose_valid;
        }
        cur_fg.reset = fg_reset_eff;
        cur_fg.valid = true;

        const InstanceRes::FgSavedExport *export_src = nullptr;
        InstanceRes::FgSavedExport matched_fg {};
        if (!g_async_upscale)
        {
            export_src = &cur_fg;
        }
        else
        {
            // 异步模式下，游戏本帧将合成进 HUDLess/BackBuffer 的是 input.output_target 里
            // 已经落盘的上一轮超分结果；cur_fg 需等下次 finish_instance 写回时再绑定。
            r.pending_fg_export = cur_fg;
            if (input.output_target != nullptr)
            {
                for (InstanceRes::FgTargetEntry &entry : r.target_fg_map)
                {
                    if (entry.target == input.output_target && entry.fg.valid)
                    {
                        matched_fg = entry.fg;
                        export_src = &matched_fg;
                        // 2026-12-25（FFX 帧生成独立 UI 通道）：摘出与该输出纹理配对的延后名牌 token。
                        const std::uint32_t matched_ov = entry.overlay_token;
                        entry.overlay_token = 0;
                        if (matched_ov != 0)
                        {
                            if (can_defer_overlay_to_fg_ui(r))
                            {
                                g_overlay_stage_fg_ui_fn(matched_ov);
                            }
                            else if (g_overlay_composite_fn != nullptr)
                            {
                                g_overlay_composite_fn(game_context, input.output_target, matched_ov);
                            }
                            else if (g_overlay_discard_fn != nullptr)
                            {
                                g_overlay_discard_fn(matched_ov);
                            }
                        }
                        break;
                    }
                }
            }
        }

        if (export_src != nullptr &&
            export_src->slot_idx < InstanceRes::k_d12_fg_ring &&
            r.fg_ring[export_src->slot_idx].depth &&
            r.fg_ring[export_src->slot_idx].mv)
        {
            FgSharedFrameExport ex {};
            ex.depth = r.fg_ring[export_src->slot_idx].depth.Get();
            ex.motion_vectors = r.fg_ring[export_src->slot_idx].mv.Get();
            ex.hudless = nullptr;
            ex.depth_format = static_cast<std::uint32_t>(DXGI_FORMAT_R32_FLOAT);
            ex.mv_format = static_cast<std::uint32_t>(DXGI_FORMAT_R16G16_FLOAT);
            ex.hudless_format = 0u;
            ex.fence = g_shared_fence.Get();
            ex.fence_value = export_src->fence_value;
            ex.render_w = export_src->render_w;
            ex.render_h = export_src->render_h;
            ex.display_w = export_src->display_w;
            ex.display_h = export_src->display_h;
            ex.jitter_x = export_src->jitter_x;
            ex.jitter_y = export_src->jitter_y;
            ex.motion_scale_x = export_src->motion_scale_x;
            ex.motion_scale_y = export_src->motion_scale_y;
            ex.frame_time_delta_ms = export_src->frame_time_delta_ms;
            ex.mv_dequant_active = export_src->mv_dequant_active;
            ex.camera_src = export_src->camera_src;
            ex.camera_near = export_src->camera_near;
            ex.camera_far = export_src->camera_far;
            ex.camera_fov_vertical = export_src->camera_fov_vertical;
            std::memcpy(ex.camera_position, export_src->camera_position, sizeof(ex.camera_position));
            std::memcpy(ex.camera_up, export_src->camera_up, sizeof(ex.camera_up));
            std::memcpy(ex.camera_right, export_src->camera_right, sizeof(ex.camera_right));
            std::memcpy(ex.camera_forward, export_src->camera_forward, sizeof(ex.camera_forward));
            ex.camera_pose_valid = export_src->camera_pose_valid;
            ex.reset = export_src->reset;
            fg_export_cb(ex);
        }
    }
    else if (g_async_upscale && input.output_target != nullptr)
    {
        // 2026-12-25（FFX 帧生成独立 UI 通道）：FG 中途停用/本帧未导出 FG 时，兜底处理该输出纹理残留 token，防止泄漏或丢名牌。
        for (InstanceRes::FgTargetEntry &entry : r.target_fg_map)
        {
            if (entry.target == input.output_target && entry.overlay_token != 0)
            {
                const std::uint32_t tok = entry.overlay_token;
                entry.overlay_token = 0;
                if (g_overlay_composite_fn != nullptr)
                    g_overlay_composite_fn(game_context, input.output_target, tok);
                else if (g_overlay_discard_fn != nullptr)
                    g_overlay_discard_fn(tok);
                break;
            }
        }
    }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t_submit_dt = qpc_us() - t_submit_start;
    g_timing.submit_us.fetch_add(t_submit_dt, std::memory_order_relaxed);
    // 【诊断】FbPerfProbe：submit 段**包含 ring 槽位阻塞等待**（见下方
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
                finalize_output_d11(game_context, r, input.output_target, false);
            else
                game_context->CopyResource(input.output_target, r.tex_output.d11.Get());
        }
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
        // 2026-12-26（FFX 超分 + NGX/OptiScaler DLSS-G UI 防拖影）：
        // 在同步模式输出落盘后、名牌叠加与游戏 2D HUD 绘制前通知 NgxDlssG 捕获 HUDLess 并布防 SDR UIAlpha，
        // 解决 NvngxFG + Nukems 模式下角色列表/HUD 拖影问题（未启用 DLSS-G 时内部 1 次原子读早退）。
        if (rc == FFX_API_RETURN_OK && input.output_target != nullptr)
            ngx::notify_post_dispatch_pre_overlay(game_context, input.output_target);
#endif
        // 2026-12-18（NPC 名牌分流）：同步模式下超分输出已落盘，立即叠回本帧 OverlayRT（若有）。
        // 2026-12-25（FFX 帧生成独立 UI 通道）：独立 UI 就绪时改为暂存 token，到下一帧独立 UI 合成点叠入 m_ui_rtv。
        if (rc == FFX_API_RETURN_OK && input.output_target != nullptr &&
            input.overlay_token != 0)
        {
            if (can_defer_overlay_to_fg_ui(r))
                g_overlay_stage_fg_ui_fn(input.overlay_token);
            else if (g_overlay_composite_fn != nullptr)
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
        if (!r.pending)
            g_pending_count.fetch_add(1, std::memory_order_release);
        r.pending = true;
        r.pending_v2 = v2;
        r.pending_output_target = input.output_target; // AddRef（ComPtr 赋值）
        r.pending_context = game_context;              // AddRef（Present 前使用）
        if (rc == FFX_API_RETURN_OK && input.output_target != nullptr && input.overlay_token != 0)
            r.pending_overlay_token = input.overlay_token;
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
        // 2026-12-26（FFX 异步超分 + NGX/OptiScaler DLSS-G UI 防拖影）：
        // 异步模式下 input.output_target 此时已承载上一轮落盘的超分图，正要进入游戏后处理 Blit 与 2D HUD 绘制；
        // 在此处通知 NgxDlssG 捕获 HUDLess 并布防 SDR UIAlpha，彻底消除 NvngxFG + Nukems 下的 UI 拖影。
        if (rc == FFX_API_RETURN_OK && input.output_target != nullptr)
            ngx::notify_post_dispatch_pre_overlay(game_context, input.output_target);
#endif
    }

    if (rc == FFX_API_RETURN_OK)
    {
        g_gpu_only_transport_available = true;
        const std::uint64_t count = g_on12_direct_dispatch_count.fetch_add(1, std::memory_order_relaxed) + 1;
        // 2026-12-31（Issue #47）：当前设备健康提交满阈值时清零连续移除计数与退避，保持 compute_demoted 粘滞。
        queue_guard::on_healthy_dispatches(g_recovery_state, count);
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
    if (r.pending)
    {
        r.pending = false;
        g_pending_count.fetch_sub(1, std::memory_order_release);
    }
    r.pending_v2 = 0;
    r.pending_fg_export = {};
    r.pending_output_target.Reset();
    r.pending_context.Reset();
}

// 完成**某实例**挂起的异步 FFX：等待共享 fence（FFX 输出完成）→ CopyResource 到该实例
// 记录的游戏输出纹理。由 dispatch 入口（同实例上一帧）、finish_pending（Present 前收全部）、
// 池重建与 LRU 驱逐路径调用；调用方持有 g_mutex。
bool finish_instance(SdkContext &sc, bool preserve_cs_state)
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
            finalize_output_d11(game_context, r, output, preserve_cs_state);
        else
            game_context->CopyResource(output, r.tex_output.d11.Get());
    }
    // 2026-12-24（Perf #8）：异步超分结果刚落盘到 output，记录该输出纹理对应的 FG 元数据槽位。
    const bool fg_export_valid = r.pending_fg_export.valid;
    // 2026-12-18（NPC 名牌分流）：先在 drop_instance_pending 之前取走 token，避免被 drop 当未完成丢弃。
    const std::uint32_t tok = r.pending_overlay_token;
    r.pending_overlay_token = 0;
    InstanceRes::FgTargetEntry *matched_entry = nullptr;
    if (fg_export_valid && output != nullptr)
    {
        for (InstanceRes::FgTargetEntry &entry : r.target_fg_map)
        {
            if (entry.target == output)
            {
                matched_entry = &entry;
                break;
            }
        }
        if (matched_entry == nullptr)
        {
            matched_entry = &r.target_fg_map[r.target_fg_cursor++ % r.target_fg_map.size()];
            matched_entry->target = output;
        }
        // 覆写槽位时丢弃其尚未消费的旧名牌 token，防止槽位泄漏。
        if (matched_entry->overlay_token != 0)
        {
            if (g_overlay_discard_fn != nullptr)
                g_overlay_discard_fn(matched_entry->overlay_token);
            matched_entry->overlay_token = 0;
        }
        matched_entry->fg = r.pending_fg_export;
        r.pending_fg_export.valid = false;
    }
    // 2026-12-18（NPC 名牌分流）：若走独立 UI 通道则把 token 暂存到该输出纹理条目，下一帧 dispatch 时交给独立 UI RT；
    // 否则（非独立 UI / 下采样 / 无 FG）按原路径叠回 output_tex。
    if (tok != 0)
    {
        if (fg_export_valid && output != nullptr && matched_entry != nullptr &&
            can_defer_overlay_to_fg_ui(r))
        {
            matched_entry->overlay_token = tok;
        }
        else if (output != nullptr && g_overlay_composite_fn != nullptr)
        {
            g_overlay_composite_fn(game_context, output, tok);
        }
        else if (g_overlay_discard_fn != nullptr)
        {
            g_overlay_discard_fn(tok);
        }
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
    r.motion_cvt_allow_uav = false;
    release_shared_nt(r.tex_reactive_share);
    r.depth_share_uav.Reset();
    r.motion_cvt_share_uav.Reset();
    r.reactive_share_uav.Reset();
    // 2026-12-24（无深度半透明前景深度补全，对齐上游 7df0f69）：释放实例级 JFA 丝带深度补全缓存。
    r.depth_share_srv.Reset();
    // 2026-12-24（Perf #1）：释放预建的 IMMUTABLE 常量缓冲。
    for (int ci = 0; ci < 6; ++ci)
        r.cloth_jfa_cbs[ci].Reset();
    r.cloth_apply_cb.Reset();
    r.cloth_cb_radius_sq = 0;
    r.cloth_cb_step_count = 0;
    for (int ci = 0; ci < 2; ++ci)
    {
        r.cloth_jfa_uav[ci].Reset();
        r.cloth_jfa_srv[ci].Reset();
        r.cloth_jfa_tex[ci].Reset();
    }
    r.cloth_jfa_qw = 0;
    r.cloth_jfa_qh = 0;
    r.cloth_depth_logged = false;
    clear_d12_fg_ring(r);
    for (SrcSrvSlot &slot : r.depth_src_srvs)
    {
        slot = SrcSrvSlot {};
    }
    r.depth_src_tick = 0;
    for (SrcSrvSlot &slot : r.color_src_srvs)
    {
        slot = SrcSrvSlot {};
    }
    r.color_src_tick = 0;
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
        entry.valid = false;
    }
    r.direct_out_tick = 0;
    r.direct_out_logged = false;
    r.merged_pq_logged = false;
    r.pq_linear_active = false;
    r.uw = r.uh = 0;
    r.downsample_needed = false;
    for (SrcSrvSlot &slot : r.motion_src_srvs)
    {
        slot = SrcSrvSlot {};
    }
    r.motion_src_tick = 0;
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
    r.last_submitted_v2 = 0;
    r.cached_res_color = FfxApiResource {};
    r.cached_res_depth = FfxApiResource {};
    r.cached_res_motion = FfxApiResource {};
    r.cached_res_reactive = FfxApiResource {};
    r.d12_mv_dequant.Reset();
    r.cached_res_motion_dequant = FfxApiResource {};
    r.mv_dequant_rw = r.mv_dequant_rh = 0;
    r.upscale_dequant_heap.Reset();
    r.upscale_dequant_depth_src = nullptr;
    r.upscale_dequant_mv_src = nullptr;
    r.upscale_dequant_dst = nullptr;
    r.cached_res_output = FfxApiResource {};
    r.ctx_wrong_device = false;
    r.rw = r.rh = r.dw = r.dh = 0;
    r.output_enc_format = DXGI_FORMAT_R8G8B8A8_UNORM;
    r.color_enc_format = DXGI_FORMAT_R8G8B8A8_UNORM;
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

// 仅释放 active 槽对 SDK provider 的引用，不碰 g_preloaded 缓存表：
// 缓存条目的 LoadLibrary 引用由 shutdown()/preload 唯一管理。
// 兜底 LoadLibrary 得到的 g_sdk_module（g_sdk_module_owned=true）由这里单独释放。
void release_active_sdk_module(bool allow_free_library)
{
    if (allow_free_library && g_sdk_module != nullptr && g_sdk_module_owned)
        FreeLibrary(g_sdk_module);
    g_sdk_module = nullptr;
    g_sdk_module_owned = false;
    g_sdk_loaded_path.clear();
    g_runtime = {};
    g_available_versions.clear();
    g_sdk_version_id = 0;
}

// init_locked 失败回滚：释放该次初始化已创建的 D3D12/interop/handle 资源并恢复调试过滤器，
// 避免下一轮 init 覆盖或泄漏。调用方已持 g_mutex。
void cleanup_partial_init_locked()
{
    g_pq_chain_active.store(false, std::memory_order_relaxed);
    if (g_process_exiting.load(std::memory_order_acquire))
    {
        (void)g_upscale_ts_heap.Detach();
        (void)g_upscale_ts_readback.Detach();
    }
    else
    {
        g_upscale_ts_heap.Reset();
        g_upscale_ts_readback.Reset();
    }
    g_upscale_ts_freq = 0;
    g_upscale_ts_init_attempted = false;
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
    g_motion_raw_cs.Reset();
    g_depth_motion_cs.Reset();
    g_depth_motion_no_reactive_cs.Reset();
    g_depth_motion_stencil_reactive_cs.Reset();
    g_cloth_seed_cs.Reset();
    g_cloth_jfa_cs.Reset();
    g_cloth_jfa_8421_cs.Reset();
    g_cloth_apply_cs.Reset();
    g_depth_motion_no_reactive_pq_cs.Reset();
    g_depth_motion_stencil_reactive_pq_cs.Reset();
    g_pq_decode_cs.Reset();
    g_pq_encode_cs.Reset();
    g_downsample_cs.Reset();
    g_downsample_pq_encode_cs.Reset();
    reset_d12_fg_pipelines();
    g_gpu_interop_ready = false;
    g_shared_fence_value = 0;
    g_pending_count.store(0, std::memory_order_release);
    g_ctx_lru_tick = 0;
    if (g_fence_event)
    {
        CloseHandle(g_fence_event);
        g_fence_event = nullptr;
    }
    for (On12CommandSlot &slot : g_on12_command_slots)
    {
        slot.list.Reset();
        slot.allocator.Reset();
        if (slot.fence_event)
        {
            CloseHandle(slot.fence_event);
            slot.fence_event = nullptr;
        }
        slot.fence_value = 0;
    }
    g_on12_command_slot_cursor = 0;
    reset_optiscaler_time_state();
    g_queue.Reset();
    // 2026-12-31（Issue #47）：不在此将 g_queue_type_name 洗回 "direct"，保留失败建队结果供焦点框展示；
    // 同源清零当前设备提交计数，避免跨失败会话残留。
    g_on12_direct_dispatch_count.store(0, std::memory_order_relaxed);
    g_d12dev.Reset();
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    reset_ngx_to_ffx_fg_ring(false);
    reset_ffx_dlssg_snap(false);
#endif
    g_external_d12dev.Reset();
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    g_info_queue.Reset();
#endif
    g_d11dev.Reset();
    release_active_sdk_module(true);
#if defined(FFX_DEBUG_STEPS)
    restore_debug_exception_filter();
#endif
}

} // namespace

// ★ 粘在匿名命名空间收口之后——此处【仍在 namespace ffx 内】。★不要★再写 namespace ffx 包裹：
//   定义会落进 ffx::ffx12，编译期完全干净、链接期 LNK2019 x4（SDS §3.9A.3(e)）。
//   自验：grep -c "^namespace\|^} // namespace" FfxBackend.cpp 必须仍是 4。
// §3.9A.2 的两个 getter + §3.9A.3(c) 的两个访问器（SDS §3.9A.3(f) 逐字）：
bool hdr_input() { return g_hdr_input; }
bool motion_vectors_jittered() { return g_motion_vectors_jittered; }
bool depth_inverted() { return g_depth_inverted; }

void set_backend(BackendKind k) { g_backend.store(k, std::memory_order_release); }
BackendKind backend() { return g_backend.load(std::memory_order_acquire); }

// 进程退出标志的对外入口（g_process_exiting 在匿名命名空间内，此处仅转发）。
// 由桥的 DllMain(DLL_PROCESS_DETACH, lpReserved != nullptr) 调用。
void set_process_exiting()
{
    g_process_exiting.store(true, std::memory_order_release);
    // 2026-12-24（Fix #10B，Alt+F4 退出静态析构崩溃修复）：在 DllMain(DETACH) 下不取阻塞锁、
    // 不做任何 COM Release / CloseHandle / FreeLibrary，只置停机标志并 Detach 全局 ComPtr，
    // 防止 DllMain 返回后 CRT 静态析构在驱动卸载顺序下访问已销毁对象触发 amdxc64 0xC0000409。
    g_shutting_down.store(true, std::memory_order_release);
    g_active.store(false, std::memory_order_release);
    g_pq_chain_active.store(false, std::memory_order_relaxed);
    g_pending_count.store(0, std::memory_order_release);
    for (SdkContext &sc : g_sdk_ctxs)
    {
        detach_instance_res_on_exit(sc.res);
        sc.ctx = nullptr;
        sc.created = false;
    }
    detach_d12_fg_pipelines_on_exit();
    (void)g_mirror_color_tex.Detach();
    (void)g_mirror_output_tex.Detach();
#if !defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
    (void)g_info_queue.Detach();
#endif
    (void)g_depth_extract_cs.Detach();
    (void)g_motion_decode_cs.Detach();
    (void)g_motion_raw_cs.Detach();
    (void)g_depth_motion_cs.Detach();
    (void)g_depth_motion_no_reactive_cs.Detach();
    (void)g_depth_motion_stencil_reactive_cs.Detach();
    (void)g_cloth_seed_cs.Detach();
    (void)g_cloth_jfa_cs.Detach();
    (void)g_cloth_jfa_8421_cs.Detach();
    (void)g_cloth_apply_cs.Detach();
    (void)g_depth_motion_no_reactive_pq_cs.Detach();
    (void)g_depth_motion_stencil_reactive_pq_cs.Detach();
    (void)g_pq_decode_cs.Detach();
    (void)g_pq_encode_cs.Detach();
    (void)g_downsample_cs.Detach();
    (void)g_downsample_pq_encode_cs.Detach();
    (void)g_shared_fence11.Detach();
    (void)g_shared_fence.Detach();
    (void)g_d11_5.Detach();
    g_shared_fence_handle = nullptr;
    g_fence_event = nullptr;
    for (On12CommandSlot &slot : g_on12_command_slots)
    {
        (void)slot.list.Detach();
        (void)slot.allocator.Detach();
        slot.fence_event = nullptr;
    }
    (void)g_upscale_ts_heap.Detach();
    (void)g_upscale_ts_readback.Detach();
    g_upscale_ts_freq = 0;
    g_upscale_ts_init_attempted = false;
    (void)g_queue.Detach();
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    reset_ngx_to_ffx_fg_ring(true);
    reset_ffx_dlssg_snap(true);
#endif
    (void)g_external_d12dev.Detach();
    (void)g_d12dev.Detach();
    (void)g_d11dev.Detach();
}

bool init_locked(ID3D11Device *game_device, const wchar_t *sdk_dll_path)
{
    if (g_active.load(std::memory_order_relaxed))
        return true;
    if (game_device == nullptr)
        return false;
    // 2026-12-31（Issue #47）：放在两个早退判断之后清零，避免重复 init 或空设备调用误清健康设备计数。
    g_on12_direct_dispatch_count.store(0, std::memory_order_relaxed);
    // 失败即统一回滚：任何中途 return false 都不会残留半初始化资源。
    struct InitGuard
    {
        bool committed = false;
        ~InitGuard()
        {
            if (!committed)
                cleanup_partial_init_locked();
        }
    } init_guard;
    // 允许 shutdown 之后重新 init（测试/设备重建路径）：清掉停机标志。
    g_shutting_down.store(false, std::memory_order_release);
    g_d11dev = game_device;
    // 清理：On12 引导已移除（不发生产品路线）。自建 D3D12 设备 + 共享句柄互操作。
    g_gpu_only_transport_available = false; // enabled only after direct gpu-interop dispatch lands.
#if defined(FFX_DEBUG_STEPS)
    install_debug_exception_filter(); // 仅 debug-step 构建安装，shutdown/回滚会恢复原过滤器
#endif
    sdk234_step("init begin");
#if defined(FFX_DEBUG_STEPS)
    std::printf("[sdk234] init: device=%p dll=%ls\n", game_device, sdk_dll_path);
    std::fflush(stdout);
#endif

    // 同适配器建 D3D12 设备（共享句柄互操作必需同一 LUID）
    ComPtr<IDXGIDevice> dxgi_dev;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(g_d11dev.As(&dxgi_dev)) || FAILED(dxgi_dev->GetAdapter(&adapter)))
        return false;
    UINT adapter_vendor_id = 0;
    {
        DXGI_ADAPTER_DESC ad {};
        if (SUCCEEDED(adapter->GetDesc(&ad)))
            adapter_vendor_id = ad.VendorId;
        g_d11_luid = (static_cast<std::uint64_t>(ad.AdapterLuid.HighPart) << 32) | ad.AdapterLuid.LowPart;
    }
#if defined(FFX_DEBUG_STEPS)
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
        // 2026-12-20（Phase 1）：若交换链代理已创建同适配器 D3D12 设备，直接复用。
        bool adopted = false;
        if (g_external_d12dev)
        {
            const LUID d12_luid = g_external_d12dev->GetAdapterLuid();
            const std::uint64_t external_luid =
                (static_cast<std::uint64_t>(d12_luid.HighPart) << 32) | d12_luid.LowPart;
            if (external_luid == g_d11_luid &&
                SUCCEEDED(g_external_d12dev->GetDeviceRemovedReason()))
            {
                g_d12dev = g_external_d12dev;
                adopted = true;
                sdk_note(L"adopted shared d3d12 device luid=0x%llX",
                         static_cast<unsigned long long>(external_luid));
            }
        }
        if (!adopted)
        {
            // 2026-12-24（Perf #25）：关闭 FG 时若进程已加载 ReShade64.dll，同样通过官方
            // ID3D12DeviceFactory 创建原生未包装 D3D12 设备，失败则 fail-open 回退 D3D12CreateDevice。
            HRESULT hr = E_FAIL;
            if (GetModuleHandleW(L"ReShade64.dll") != nullptr)
            {
                static constexpr GUID k_clsid_d3d12_device_factory =
                    { 0x114863bf, 0xc386, 0x4aee, { 0xb3, 0x9d, 0x8f, 0x0b, 0xbb, 0x06, 0x29, 0x55 } };
                HMODULE d3d12_mod = GetModuleHandleW(L"d3d12.dll");
                if (d3d12_mod != nullptr)
                {
                    auto p_get_iface = reinterpret_cast<PFN_D3D12_GET_INTERFACE>(
                        GetProcAddress(d3d12_mod, "D3D12GetInterface"));
                    if (p_get_iface != nullptr)
                    {
                        ComPtr<ID3D12DeviceFactory> dev_factory;
                        if (SUCCEEDED(p_get_iface(k_clsid_d3d12_device_factory,
                                                  IID_PPV_ARGS(&dev_factory))) &&
                            dev_factory)
                        {
                            hr = dev_factory->CreateDevice(
                                adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g_d12dev));
                        }
                    }
                }
            }
            if (FAILED(hr) || !g_d12dev)
                hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g_d12dev));
            if (FAILED(hr) || !g_d12dev)
                return false;
        }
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
        const LUID d12 = g_d12dev->GetAdapterLuid();
        g_d12_luid = (static_cast<std::uint64_t>(d12.HighPart) << 32) | d12.LowPart;
    }
#if defined(FFX_DEBUG_STEPS)
    std::printf("[sdk234] init: d3d12 device ok\n");
    std::fflush(stdout);
#endif
    D3D12_COMMAND_LIST_TYPE active_queue_type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    const auto try_create_queue_and_cmd = [&](D3D12_COMMAND_LIST_TYPE qtype) -> bool
    {
        g_queue.Reset();
        D3D12_COMMAND_QUEUE_DESC qd {};
        qd.Type = qtype;
        qd.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        if (FAILED(g_d12dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_queue))))
            return false;
        // 队列能力探针：验证该队列类型可创建运行期槽位；临时 allocator/cmdlist 随作用域释放。
        ComPtr<ID3D12CommandAllocator> probe_allocator;
        ComPtr<ID3D12GraphicsCommandList> probe_cmdlist;
        if (FAILED(g_d12dev->CreateCommandAllocator(qtype, IID_PPV_ARGS(&probe_allocator))))
            return false;
        if (FAILED(g_d12dev->CreateCommandList(0, qtype, probe_allocator.Get(), nullptr,
                                               IID_PPV_ARGS(&probe_cmdlist))))
            return false;
        // CreateCommandList 创建的 cmdlist 处于 open 状态；Reset 要求 closed → 创建后立即 Close
        if (FAILED(probe_cmdlist->Close()))
            return false;
        return true;
    };
    // 2026-12-31（Issue #47）：Intel GPU（0x8086）且已加载 OptiScaler.dll / libxess.dll 时规避 COMPUTE，
    // 设备移除后粘滞降级为 DIRECT；不探测 libxess_fg.dll（原生 XeFG）。
    const bool optiscaler_or_xess =
        (GetModuleHandleW(L"OptiScaler.dll") != nullptr) ||
        (GetModuleHandleW(L"libxess.dll") != nullptr);
    queue_guard::QueuePolicyInput policy_in {};
    policy_in.compute_requested = g_compute_queue.load(std::memory_order_relaxed);
    policy_in.async_upscale = g_async_upscale;
    policy_in.compute_demoted = g_recovery_state.compute_demoted;
    policy_in.adapter_vendor_id = adapter_vendor_id;
    policy_in.optiscaler_or_xess_loaded = optiscaler_or_xess;
    const queue_guard::QueuePolicyDecision policy = queue_guard::decide_queue_policy(policy_in);
    if (policy.choice == queue_guard::QueueChoice::Compute)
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
        if (policy.reason == queue_guard::QueueChoiceReason::IntelOptiScalerQuirk ||
            policy.reason == queue_guard::QueueChoiceReason::DemotedAfterDeviceRemoved)
        {
            sdk_note(L"compute queue skipped reason=%S vendor=0x%04X opti=%d demoted=%d",
                     queue_guard::queue_reason_name(policy.reason),
                     static_cast<unsigned>(adapter_vendor_id),
                     optiscaler_or_xess ? 1 : 0,
                     g_recovery_state.compute_demoted ? 1 : 0);
        }
        if (!try_create_queue_and_cmd(D3D12_COMMAND_LIST_TYPE_DIRECT))
            return false;
    }
    g_active_queue_choice =
        active_queue_type == D3D12_COMMAND_LIST_TYPE_COMPUTE
            ? queue_guard::QueueChoice::Compute
            : queue_guard::QueueChoice::Direct;
    g_queue_type_name.store(
        queue_guard::queue_choice_name(g_active_queue_choice),
        std::memory_order_relaxed);
    sdk_note(L"d3d12 queue ready type=%S", g_queue_type_name.load(std::memory_order_relaxed));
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
                                           nullptr, nullptr, nullptr, "main", "cs_5_0",
                                           D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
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
                                           nullptr, nullptr, nullptr, "main", "cs_5_0",
                                           D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                                           &blob, &err);
            if (FAILED(chr) || !blob)
                setup_ok = false;
            else if (FAILED(g_d11dev->CreateComputeShader(
                             blob->GetBufferPointer(), blob->GetBufferSize(), nullptr,
                             &g_motion_decode_cs)))
                setup_ok = false;
        }
        // 不解码变体（FfxMotionDecode=0 时启用；让该开关真正生效）
        if (setup_ok)
        {
            ComPtr<ID3DBlob> blob, err;
            const D3D_SHADER_MACRO defs[] = {{"FFX_MOTION_RAW", "1"}, {nullptr, nullptr}};
            const HRESULT chr = D3DCompile(g_motion_decode_d11_hlsl, std::strlen(g_motion_decode_d11_hlsl),
                                           nullptr, defs, nullptr, "main", "cs_5_0",
                                           D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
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
                                           "ffx_depth_motion_merged", nullptr, nullptr,
                                           "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err);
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
            // 2026-12-04：2-UAV 合并变体（默认 FfxUseReactiveMask=0 时省整图 reactive UAV 写）。
            // 同样可选：失败不置 setup_ok=false，退回上面的 3-UAV 合并变体或两次派发。
            ComPtr<ID3DBlob> blob2, err2;
            const D3D_SHADER_MACRO defs2[] = {{"FFX_MERGED_NO_REACTIVE", "1"}, {nullptr, nullptr}};
            const HRESULT chr2 = D3DCompile(g_depth_motion_merged_hlsl,
                                            std::strlen(g_depth_motion_merged_hlsl),
                                            "ffx_depth_motion_merged_2uav", defs2, nullptr,
                                            "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob2, &err2);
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
            const D3D_SHADER_MACRO defs_st[] = {{"FFX_MERGED_STENCIL_REACTIVE", "1"}, {nullptr, nullptr}};
            const HRESULT chr_st = D3DCompile(g_depth_motion_merged_hlsl,
                                              std::strlen(g_depth_motion_merged_hlsl),
                                              "ffx_depth_motion_merged_stencil_reactive", defs_st, nullptr,
                                              "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob_st, &err_st);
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
            // 2026-12-24（无深度半透明前景深度补全，对齐上游 7df0f69）：半透明丝带/裙摆前景深度 JFA 补全 CS（可选优化，失败 fail-open）。
            {
                auto compile_cloth_cs = [](const char *hlsl, const char *name,
                                           ComPtr<ID3D11ComputeShader> &out_cs) -> bool
                {
                    ComPtr<ID3DBlob> blob_c, err_c;
                    const HRESULT hr_c = D3DCompile(hlsl, std::strlen(hlsl), name, nullptr, nullptr,
                                                    "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                                                    &blob_c, &err_c);
                    if (FAILED(hr_c) || !blob_c)
                        return false;
                    if (FAILED(g_d11dev->CreateComputeShader(blob_c->GetBufferPointer(),
                                                             blob_c->GetBufferSize(), nullptr,
                                                             &out_cs)) ||
                        !out_cs)
                    {
                        out_cs.Reset();
                        return false;
                    }
                    return true;
                };
                if (!compile_cloth_cs(kD11ClothDepthSeedHlsl, "ffx_cloth_seed", g_cloth_seed_cs) ||
                    !compile_cloth_cs(kD11ClothDepthJfaHlsl, "ffx_cloth_jfa", g_cloth_jfa_cs) ||
                    !compile_cloth_cs(kD11ClothDepthApplyHlsl, "ffx_cloth_apply", g_cloth_apply_cs))
                {
                    g_cloth_seed_cs.Reset();
                    g_cloth_jfa_cs.Reset();
                    g_cloth_jfa_8421_cs.Reset();
                    g_cloth_apply_cs.Reset();
                    sdk_note(L"cloth depth repair cs compile/create failed (fail-open)");
                }
                else
                {
                    // 2026-12-24（Perf #15）：JFA 8/4/2/1 LDS 融合变体为可选优化，编译失败仅回退原逐拍循环。
                    const bool jfa8421_ok =
                        compile_cloth_cs(kD11ClothDepthJfa8421Hlsl, "ffx_cloth_jfa_8421", g_cloth_jfa_8421_cs);
                    if (!jfa8421_ok)
                        g_cloth_jfa_8421_cs.Reset();
                    sdk_note(L"cloth depth repair cs ready: 1/4-res JFA (jfa8421=%d)", jfa8421_ok ? 1 : 0);
                }
            }
            // 2026-12-19（优化 A）：带 PQ 解码的合并变体（可选优化：失败不影响 setup_ok，
            // dispatch_gpu_shared 会自动退回独立的 g_pq_decode_cs 派发）。
            {
                ComPtr<ID3DBlob> blob_pq2, err_pq2;
                const D3D_SHADER_MACRO defs_pq2[] = {
                    {"FFX_MERGED_NO_REACTIVE", "1"},
                    {"FFX_MERGED_PQ_DECODE", "1"}, {nullptr, nullptr}};
                const HRESULT chr_pq2 = D3DCompile(g_depth_motion_merged_hlsl,
                                                    std::strlen(g_depth_motion_merged_hlsl),
                                                    "ffx_depth_motion_merged_2uav_pq",
                                                    defs_pq2, nullptr, "main", "cs_5_0",
                                                    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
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
                    {"FFX_MERGED_STENCIL_REACTIVE", "1"},
                    {"FFX_MERGED_PQ_DECODE", "1"}, {nullptr, nullptr}};
                const HRESULT chr_pq3 = D3DCompile(g_depth_motion_merged_hlsl,
                                                    std::strlen(g_depth_motion_merged_hlsl),
                                                    "ffx_depth_motion_merged_stencil_pq",
                                                    defs_pq3, nullptr, "main", "cs_5_0",
                                                    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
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
            // ST.2084 PQ ↔ 线性 HDR FP16 编解码 CS（FbPqChain=1 时使用；失败不阻断建池，
            // ensure_pool 会因 CS 为空而自动回落原有直拷路径）。
            {
                ComPtr<ID3DBlob> blob_pqd, err_pqd;
                if (SUCCEEDED(D3DCompile(g_pq_decode_d11_hlsl, std::strlen(g_pq_decode_d11_hlsl),
                                         "ffx_pq_decode", nullptr, nullptr, "main", "cs_5_0",
                                         D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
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
                                         "ffx_pq_encode", nullptr, nullptr, "main", "cs_5_0",
                                         D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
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
                                         "ffx_downsample", nullptr, nullptr, "main", "cs_5_0",
                                         D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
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
                                         "ffx_downsample_pq_encode", nullptr, nullptr, "main",
                                         "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob_dsp, &err_dsp)) &&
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
            if (g_process_exiting.load(std::memory_order_acquire))
    {
        (void)g_upscale_ts_heap.Detach();
        (void)g_upscale_ts_readback.Detach();
    }
    else
    {
        g_upscale_ts_heap.Reset();
        g_upscale_ts_readback.Reset();
    }
    g_upscale_ts_freq = 0;
    g_upscale_ts_init_attempted = false;
    g_shared_fence.Reset();
            g_shared_fence11.Reset();
            g_d11_5.Reset();
            g_depth_extract_cs.Reset();
            reset_d12_fg_pipelines();
        }
    }
    if (g_gpu_interop_ready)
    {
        for (On12CommandSlot &slot : g_on12_command_slots)
        {
            slot.fence_event = CreateEvent(nullptr, FALSE, FALSE, nullptr);
            if (slot.fence_event == nullptr)
            {
                sdk_note(L"command ring event creation failed stage=init");
                return false;
            }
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
        bool from_preloaded = false;
        // 起：候选缓存优先（preload 的干净句柄，防 OptiScaler hook 劫持 err=18），
        // 缓存未命中才 LoadLibrary 兜底（Auto402c=0 手动路径场景：与 OptiScaler 模块对齐）。
        // 曾尝试统一 LoadLibrary——破坏手动接管，回滚恢复本逻辑。
        for (const PreloadEntry &e : g_preloaded)
        {
            if (e.path == sdk_dll_path)
            {
                target = e.module;
                from_preloaded = true;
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
        // 先清旧 active 引用（只释放 fallback owned 句柄，不碰 g_preloaded 缓存）。
        release_active_sdk_module(true);
        g_sdk_module = target;
        g_sdk_module_owned = !from_preloaded;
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
        release_active_sdk_module(true);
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
        release_active_sdk_module(true);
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
        release_active_sdk_module(true);
        return false;
    }
    g_available_versions.clear();
    for (std::uint64_t i = 0; i < version_capacity; ++i)
    {
        if (version_names[i] != nullptr && version_names[i][0] != '\0')
            g_available_versions.emplace_back(version_ids[i], std::string(version_names[i]));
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
        release_active_sdk_module(true);
        return false;
    }
    // 显示名按实际匹配版本（含降级）更新，OSD 如实反映
    if (!matched_name.empty())
    {
        g_sdk_matched_name = matched_name;
        const char major = matched_name[0];
        if (major == '4')
            g_version_name = "ffx/FSR4";
        else if (major == '3')
            g_version_name = "ffx/FSR3";
        else if (major == '2')
            g_version_name = "ffx/FSR2";
    }


    g_active.store(true, std::memory_order_release);
    init_guard.committed = true;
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

    // 2026-12-31（Issue #47）：放在 !g_active 早退之前，确保设备移除或熔断态显式 shutdown 也完整复位。
    queue_guard::reset_recovery_state(g_recovery_state, true);
    g_active_queue_choice = queue_guard::QueueChoice::Direct;
    g_queue_type_name.store("direct", std::memory_order_relaxed);
    g_on12_direct_dispatch_count.store(0, std::memory_order_relaxed);

    if (!g_active.exchange(false, std::memory_order_acq_rel))
    {
        return;
    }
    g_pq_chain_active.store(false, std::memory_order_relaxed);
    const bool process_exiting = g_process_exiting.load(std::memory_order_acquire);
    for (SdkContext &sc : g_sdk_ctxs)
    {
        // P2：整套 GPU 互操作资源挂在实例上 —— 不释放就是"每实例约 68MB 显存"的泄漏。
        // 停机路径不尝试落地挂起帧（进程在退出，且设备可能已不可用），直接丢弃。
        drop_instance_pending(sc.res);
        if (process_exiting)
            detach_d12_fg_ring_on_exit(sc.res);
        release_instance_res(sc);
        if (sc.created)
            destroy_context(sc);
    }
    g_sdk_ctxs.clear();
    g_mirror_color_tex.Reset();
    g_mirror_output_tex.Reset();
    g_depth_extract_cs.Reset();
    g_motion_decode_cs.Reset();
    g_motion_raw_cs.Reset();
    g_depth_motion_cs.Reset();
    g_depth_motion_no_reactive_cs.Reset();
    g_depth_motion_stencil_reactive_cs.Reset();
    g_cloth_seed_cs.Reset();
    g_cloth_jfa_cs.Reset();
    g_cloth_jfa_8421_cs.Reset();
    g_cloth_apply_cs.Reset();
    g_depth_motion_no_reactive_pq_cs.Reset();
    g_depth_motion_stencil_reactive_pq_cs.Reset();
    g_pq_decode_cs.Reset();
    g_pq_encode_cs.Reset();
    g_downsample_cs.Reset();
    g_downsample_pq_encode_cs.Reset();
    if (process_exiting)
        detach_d12_fg_pipelines_on_exit();
    else
        reset_d12_fg_pipelines();
    if (g_process_exiting.load(std::memory_order_acquire))
    {
        (void)g_upscale_ts_heap.Detach();
        (void)g_upscale_ts_readback.Detach();
    }
    else
    {
        g_upscale_ts_heap.Reset();
        g_upscale_ts_readback.Reset();
    }
    g_upscale_ts_freq = 0;
    g_upscale_ts_init_attempted = false;
    g_shared_fence.Reset();
    g_shared_fence11.Reset();
    g_d11_5.Reset();
    g_shared_fence_value = 0;
    g_gpu_interop_ready = false;
    g_active.store(false, std::memory_order_release);
    g_pending_count.store(0, std::memory_order_release);
    g_ctx_lru_tick = 0;
    if (g_fence_event)
    {
        CloseHandle(g_fence_event);
        g_fence_event = nullptr;
    }
    for (On12CommandSlot &slot : g_on12_command_slots)
    {
        slot.list.Reset();
        slot.allocator.Reset();
        if (slot.fence_event)
        {
            CloseHandle(slot.fence_event);
            slot.fence_event = nullptr;
        }
        slot.fence_value = 0;
    }
    g_on12_command_slot_cursor = 0;
    reset_optiscaler_time_state();
    g_gpu_only_transport_available = false;
    g_queue.Reset();
    g_queue_type_name.store("direct", std::memory_order_relaxed);
    g_d12dev.Reset();
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    reset_ngx_to_ffx_fg_ring(false);
    reset_ffx_dlssg_snap(false);
#endif
    g_external_d12dev.Reset();
    // active provider 与 preload 缓存分开释放：仅 owned fallback 句柄随 active 释放，
    // g_preloaded 条目只在 !process_exiting 时整表去重释放，避免 stale/double FreeLibrary。
    const bool allow_free = !g_process_exiting.load(std::memory_order_acquire);
    release_active_sdk_module(allow_free);
    if (allow_free)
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
#if defined(FFX_DEBUG_STEPS)
    restore_debug_exception_filter();
#endif
    // b0 缓存（含其失效）已随实例资源一起释放/失效，见 release_instance_res。
}

bool active()
{
    return g_active.load(std::memory_order_relaxed);
}

// 2026-12-20：设备移除检测改到失败路径调用（健康帧不再每帧两次 COM GetDeviceRemovedReason）。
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
    if (g_process_exiting.load(std::memory_order_acquire))
    {
        (void)g_upscale_ts_heap.Detach();
        (void)g_upscale_ts_readback.Detach();
    }
    else
    {
        g_upscale_ts_heap.Reset();
        g_upscale_ts_readback.Reset();
    }
    g_upscale_ts_freq = 0;
    g_upscale_ts_init_attempted = false;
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
    g_motion_raw_cs.Reset();
    g_depth_motion_cs.Reset();
    g_depth_motion_no_reactive_cs.Reset();
    g_depth_motion_stencil_reactive_cs.Reset();
    g_cloth_seed_cs.Reset();
    g_cloth_jfa_cs.Reset();
    g_cloth_jfa_8421_cs.Reset();
    g_cloth_apply_cs.Reset();
    g_depth_motion_no_reactive_pq_cs.Reset();
    g_depth_motion_stencil_reactive_pq_cs.Reset();
    g_pq_decode_cs.Reset();
    g_pq_encode_cs.Reset();
    g_downsample_cs.Reset();
    g_downsample_pq_encode_cs.Reset();
    reset_d12_fg_pipelines();
    g_gpu_interop_ready = false;
    g_shared_fence_value = 0;
    g_d12dev.Reset();
    g_queue.Reset();
    // 2026-12-31（Issue #47）：保留出事时的实际队列名供外层 log_focus_block("FAILED") 如实输出；
    // 仅下次建队尝试或显式 shutdown() 才复位 g_queue_type_name。
    g_pending_count.store(0, std::memory_order_release);
    g_ctx_lru_tick = 0;
    if (g_fence_event)
    {
        CloseHandle(g_fence_event);
        g_fence_event = nullptr;
    }
    for (On12CommandSlot &slot : g_on12_command_slots)
    {
        slot.list.Reset();
        slot.allocator.Reset();
        if (slot.fence_event)
        {
            CloseHandle(slot.fence_event);
            slot.fence_event = nullptr;
        }
        slot.fence_value = 0;
    }
    g_on12_command_slot_cursor = 0;
    reset_optiscaler_time_state();
    g_on12_direct_dispatch_count.store(0, std::memory_order_relaxed);

    // pending 帧状态已在上面随实例资源一起丢弃（P2）：它持有旧设备的 output_target 与
    // 游戏 context（均为 AddRef 的 ComPtr）。旧实现只清纹理/队列，这两个引用留到下一次
    // submit/complete 才可能被清，而那时缓存的 ctx4/fence 已是新设备，Wait 会对着不存在
    // 的 fence 走一遍并白等。设备已移除，pending 帧不可能再完成。
    // b0 缓存（含其失效）随 release_instance_res 一起处理。
}

// 2026-12-20：设备移除检测改到失败路径按需探测（健康帧不再每帧两次 COM GetDeviceRemovedReason）；
// 保留原有可观测性与自动恢复语义。
bool check_device_removed_locked(const wchar_t *stage)
{
    const bool was_active = g_active.load(std::memory_order_relaxed);
    const queue_guard::QueueChoice active_q = g_active_queue_choice;
    if (g_d12dev)
    {
        const HRESULT drr = g_d12dev->GetDeviceRemovedReason();
        if (FAILED(drr))
        {
            if (was_active)
            {
                const queue_guard::RemovalEventResult res =
                    queue_guard::on_device_removed(g_recovery_state, active_q, true, GetTickCount64());
                sdk_note(L"dispatch device-removed d3d12 reason=0x%08X stage=%s queue=%S removals=%u demoted=%d circuit=%d",
                         static_cast<unsigned>(drr), stage ? stage : L"unknown",
                         queue_guard::queue_choice_name(active_q),
                         static_cast<unsigned>(res.consecutive_removals),
                         g_recovery_state.compute_demoted ? 1 : 0,
                         g_recovery_state.circuit_broken ? 1 : 0);
            }
            else
            {
                sdk_note(L"dispatch device-removed d3d12 reason=0x%08X stage=%s",
                         static_cast<unsigned>(drr), stage ? stage : L"unknown");
            }
            recover_device_removed_locked(); // 放弃后端，下次 dispatch 惰性重建
            return true;
        }
    }
    if (g_d11dev)
    {
        const HRESULT drr11 = g_d11dev->GetDeviceRemovedReason();
        if (FAILED(drr11))
        {
            if (was_active)
            {
                const queue_guard::RemovalEventResult res =
                    queue_guard::on_device_removed(g_recovery_state, active_q, false, GetTickCount64());
                sdk_note(L"dispatch device-removed d3d11 reason=0x%08X stage=%s queue=%S removals=%u circuit=%d",
                         static_cast<unsigned>(drr11), stage ? stage : L"unknown",
                         queue_guard::queue_choice_name(active_q),
                         static_cast<unsigned>(res.consecutive_removals),
                         g_recovery_state.circuit_broken ? 1 : 0);
            }
            else
            {
                sdk_note(L"dispatch device-removed d3d11 reason=0x%08X stage=%s",
                         static_cast<unsigned>(drr11), stage ? stage : L"unknown");
            }
            recover_device_removed_locked();
            return true;
        }
    }
    return false;
}

bool dispatch(const FrameInput &input, ID3D11DeviceContext *game_context, std::uint64_t instance_key)
{
    // 【诊断】FbPerfProbe：本函数 = 每游戏帧一次的 upscale 调用 ⇒ 它就是**帧边界**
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
    // g_backend 与 BackendKind 都是 ffx12 的符号，且本块就贴在 ffx::dispatch() 体内，
    // 与 g_backend 的存储（同一 TU 的匿名命名空间，FfxBackend.cpp:379）处于同一作用域
    // ⇒ 可直接裸写。若哪天这段被挪到别的 TU，必须改写成
    //   ffx::backend() == ffx::BackendKind::Ngx
    if (g_backend.load(std::memory_order_acquire) == BackendKind::Ngx)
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
        // 2026-12-20：共享外部 D3D12 设备已注入（D3D12 代理交换链就绪）时走 D3D12 NGX
        // 后端 ngx12::dispatch；即使 ngx12 已全局放手，is_routed() 仍为 true，由
        // ngx12::dispatch 返回 false 让上层 fail-open 到原生 FSR2，绝不回落 D3D11
        // ngx::dispatch（避免重新进入跨 API 崩溃路径）。未注入时回落既有 D3D11 NGX 后端。
        bool ok = false;
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
        // 2026-12-21（P3/P2）：在 Ngx12Backend::g_mutex 之前预取翻转融合目标，
        // dispatch 返回的 did_flip / hudless_written 写回 NgxDlssG 供同帧后续回调消费。
        // 2026-12-27：统一 ngx12::is_routed() 与 D3D11 NgxBackend 两条路由，非 OptiScaler
        // 场景留在 D3D11 同队列执行同时完整保留三项融合 CS。
        {
            const bool route_ngx12 = ngx12::is_routed();
            ngx_dlssg::DlssgFlipTargets flip_targets;
            ngx_dlssg::DlssgHudlessTarget hudless_target;
            ngx_dlssg::prepare_flip_depth_mv_uavs(flip_targets);
            ngx_dlssg::prepare_hudless_uav(hudless_target);

            // 2026-12-26（NGX 超分 + FFX FSR 帧生成协同）：当 Streamline DLSS-G 未占用 flip_targets
            // 且外部注册了 FFX FG 导出回调时，用 4 槽 NT 共享环接管 flip_targets，零额外 Pass 导出给 FFX FG。
            const FgFrameExportFn fg_export_cb =
                g_fg_frame_export_cb.load(std::memory_order_acquire);
            bool ffx_fg_ring_used = false;
            NgxToFfxFgSlot *ffx_fg_slot = nullptr;
            if (!flip_targets.valid && fg_export_cb != nullptr && g_external_d12dev)
            {
                std::uint64_t pool_epoch = 0;
                std::uint32_t pool_rw = 0;
                std::uint32_t pool_rh = 0;
                const bool got_pool_meta =
                    route_ngx12 ? ngx12::copy_dlssg_pool_meta(pool_epoch, pool_rw, pool_rh)
                                : ngx::copy_dlssg_pool_meta(pool_epoch, pool_rw, pool_rh);
                if (got_pool_meta && pool_rw == input.render_w && pool_rh == input.render_h)
                {
                    ComPtr<ID3D11Device> game_dev;
                    game_context->GetDevice(&game_dev);
                    if (game_dev && ensure_ngx_to_ffx_fg_ring(
                                        game_dev.Get(), g_external_d12dev.Get(),
                                        input.render_w, input.render_h))
                    {
                        ffx_fg_slot = &g_ngx_to_ffx_fg_ring.slots[
                            g_ngx_to_ffx_fg_ring.cursor++ % g_ngx_to_ffx_fg_ring.slots.size()];
                        flip_targets.valid = true;
                        flip_targets.dev = game_dev.Get();
                        flip_targets.epoch = pool_epoch;
                        flip_targets.w = pool_rw;
                        flip_targets.h = pool_rh;
                        flip_targets.depth_uav = ffx_fg_slot->depth_uav;
                        flip_targets.mv_uav = ffx_fg_slot->mv_uav;
                        ffx_fg_ring_used = true;
                    }
                }
            }

            bool did_flip = false;
            bool hudless_written = false;
            bool did_cloth_repair = false;
            if (route_ngx12)
            {
                ok = ngx12::dispatch(input, game_context, instance_key, &flip_targets, &did_flip,
                                     &hudless_target, &hudless_written, &did_cloth_repair);
            }
            else
            {
                ngx::DispatchFusionArgs fusion {};
                fusion.flip_dev = flip_targets.dev;
                fusion.flip_epoch = flip_targets.epoch;
                fusion.flip_w = flip_targets.w;
                fusion.flip_h = flip_targets.h;
                fusion.flip_depth_uav = flip_targets.depth_uav.Get();
                fusion.flip_mv_uav = flip_targets.mv_uav.Get();
                fusion.hudless_dev = hudless_target.dev;
                fusion.hudless_epoch = hudless_target.epoch;
                fusion.hudless_w = hudless_target.w;
                fusion.hudless_h = hudless_target.h;
                fusion.hudless_fmt = hudless_target.fmt;
                fusion.hudless_uav = hudless_target.hudless_uav.Get();
                ok = ngx::dispatch_fused(input, game_context, instance_key, &fusion);
                did_flip = fusion.did_flip;
                hudless_written = fusion.hudless_written;
                did_cloth_repair = fusion.did_cloth_repair;
            }
            if (ffx_fg_ring_used)
            {
                ngx_dlssg::note_dispatch_fusion(false, false, false);
                if (ok && did_flip && ffx_fg_slot != nullptr && fg_export_cb != nullptr)
                {
                    FgSharedFrameExport ex {};
                    ex.depth = ffx_fg_slot->depth_d12.Get();
                    ex.motion_vectors = ffx_fg_slot->mv_d12.Get();
                    ex.depth_format = static_cast<std::uint32_t>(DXGI_FORMAT_R32_FLOAT);
                    ex.mv_format = static_cast<std::uint32_t>(DXGI_FORMAT_R16G16_FLOAT);
                    ex.render_w = input.render_w;
                    ex.render_h = input.render_h;
                    ex.display_w = input.display_w;
                    ex.display_h = input.display_h;
                    ex.jitter_x = input.jitter_x;
                    ex.jitter_y = -input.jitter_y;
                    ex.motion_scale_x = input.motion_scale_x;
                    ex.motion_scale_y = input.motion_scale_y;
                    ex.frame_time_delta_ms = input.frame_time_delta_ms;
                    ex.reset = input.reset;

                    ngx_dlssg::CameraBasis cb_basis {};
                    if (input.camera_pose.valid && !input.camera_pose.orthographic &&
                        input.camera_pose.camera_id != 0u)
                    {
                        ngx_dlssg::CameraPoseInput cam_in {};
                        cam_in.valid = true;
                        cam_in.orthographic = false;
                        cam_in.camera_id = input.camera_pose.camera_id;
                        std::memcpy(cam_in.w2c, input.camera_pose.w2c, sizeof(cam_in.w2c));
                        cam_in.fov_v_rad = input.camera_pose.fov_v_rad;
                        cam_in.aspect = static_cast<float>(input.render_w) /
                                        static_cast<float>(std::max(1u, input.render_h));
                        cam_in.near_z = input.camera_pose.near_z;
                        cam_in.far_z = input.camera_pose.far_z;
                        if (ngx_dlssg::decode_unity_camera_basis(cam_in, cb_basis) && cb_basis.valid)
                        {
                            ex.camera_near = static_cast<float>(cb_basis.near_z);
                            ex.camera_far = static_cast<float>(cb_basis.far_z);
                            ex.camera_fov_vertical = static_cast<float>(cb_basis.fov_v_rad);
                            for (int i = 0; i < 3; ++i)
                            {
                                ex.camera_position[i] = static_cast<float>(cb_basis.pos[i]);
                                ex.camera_up[i] = static_cast<float>(cb_basis.up[i]);
                                ex.camera_right[i] = static_cast<float>(cb_basis.right[i]);
                                ex.camera_forward[i] = static_cast<float>(cb_basis.fwd[i]);
                            }
                            ex.camera_pose_valid = true;
                            ex.camera_src = "native_cam";
                        }
                    }
                    if (!ex.camera_pose_valid)
                    {
                        ex.camera_near = input.camera_near;
                        ex.camera_far = input.camera_far;
                        ex.camera_fov_vertical = input.camera_fov_vertical;
                        std::memcpy(ex.camera_position, input.camera_position, sizeof(ex.camera_position));
                        std::memcpy(ex.camera_up, input.camera_up, sizeof(ex.camera_up));
                        std::memcpy(ex.camera_right, input.camera_right, sizeof(ex.camera_right));
                        std::memcpy(ex.camera_forward, input.camera_forward, sizeof(ex.camera_forward));
                        ex.camera_pose_valid = input.camera_pose_valid;
                        ex.camera_src = input.camera_pose_valid ? "fallback_pose" : "none";
                    }
                    fg_export_cb(ex);
                }
            }
            else
            {
                ngx_dlssg::note_dispatch_fusion(ok && did_flip, ok && hudless_written,
                                                ok && did_cloth_repair);
            }
        }
#else
        ok = ngx12::is_routed() ? ngx12::dispatch(input, game_context, instance_key)
                                : ngx::dispatch(input, game_context, instance_key);
#endif
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
        // 2026-12-20（Stage B，NGX DLSS-G Phase 1）：NGX 写完 output_target 后、overlay 合成前
        // 通知 DLSS-G 拷贝 HUDLess 共享纹理（未开启时仅一次原子读早退，锁外调用）。
        if (ok)
            ngx::notify_post_dispatch_pre_overlay(game_context, input.output_target);
#endif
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
        // kFfxDispatchOk 不存在（全仓库只有 kFfxDispatchNotReached，FfxBackend.cpp:316）。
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
#if defined(FFX_DEBUG_STEPS)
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
        // 2026-12-31（Issue #47）：设备移除退避/熔断门禁，消除失败后每帧重调 D3D12CreateDevice 风暴。
        if (queue_guard::check_reinit_gate(g_recovery_state, GetTickCount64()) != queue_guard::ReinitGate::Allow)
            return false;
        ComPtr<ID3D11Device> device;
        game_context->GetDevice(device.GetAddressOf());
        if (!device || g_sdk_path.empty())
            return false;
        if (!init_locked(device.Get(), g_sdk_path.c_str()))
        {
            queue_guard::on_init_failed(g_recovery_state, GetTickCount64());
            return false;
        }
    }
#if defined(FFX_DEBUG_STEPS)
    std::printf("[sdk234] init done, ensuring pool %ux%u -> %ux%u\n", input.render_w, input.render_h,
                input.display_w, input.display_h);
    std::fflush(stdout);
#endif

    // 2026-12-20：设备移除检测改到失败路径按需探测（正常健康帧不再每帧调用两次 COM
    // GetDeviceRemovedReason）；保留原有可观测性与自动恢复语义。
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
        if (check_device_removed_locked(L"pool"))
            return false;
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
        if (!finish_instance(*sc, false))
        {
            (void)check_device_removed_locked(L"finish");
            return false;
        }
    }
    const bool ok = dispatch_gpu_shared(input, game_context, *sc, reset);
    if (!ok)
        (void)check_device_removed_locked(L"submit");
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
            discard_target_fg_map_overlays(sc.res);
        }
    }
    g_async_upscale = enable;
    g_async_upscale_atomic.store(enable, std::memory_order_release);
}

void set_overlay_callbacks(OverlayCompositeFn composite_fn, OverlayDiscardFn discard_fn)
{
    // 启动期配置（load_config 调用一次）；运行期只读，无需加锁。
    g_overlay_composite_fn = composite_fn;
    g_overlay_discard_fn = discard_fn;
}

void set_overlay_fg_ui_callbacks(OverlayDeferToFgUiFn defer_fn,
                                 OverlayStageFgUiFn stage_fn)
{
    // 启动期注册（与 set_overlay_callbacks 同构）；运行期只读，无需加锁。
    g_overlay_defer_to_fg_ui_fn = defer_fn;
    g_overlay_stage_fg_ui_fn = stage_fn;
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
        g_backend.load(std::memory_order_acquire) == BackendKind::Native && !g_async_upscale &&
        g_d12dev != nullptr && g_queue != nullptr;
}

// 零拷贝「可注入」判据（2026-11-28）：注入前先问「后端会不会真的用这张共享纹理」。
// 与 zero_copy_enabled() 的分工：那个是**运行期**能不能用（还要求设备/队列就绪），
// 这个是**启动期**该不该注入（只看后端类型与异步模式）。
bool zero_copy_injectable(bool &backend_native, bool &async_overlap)
{
    // 不取 g_mutex：后端持锁时会 CreateTexture2D 重入桥的创建钩子，同线程取非递归 timed_mutex = 死锁。
    // 也不要求 g_d12dev/g_queue 就绪：纹理创建远早于后端 init，那样会恒 false ⇒ 永不注入。
    backend_native = g_backend.load(std::memory_order_acquire) == BackendKind::Native;
    async_overlap = g_async_upscale;
    return backend_native && !async_overlap;
}

bool zero_copy_requested()
{
    return g_zero_copy.load(std::memory_order_relaxed);
}

// ---- 输出零拷贝（FfxZeroCopyOutput，2026-11-28，Stage 2）----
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
    // 2026-12-20：改读原子镜像，Present 路径不再为读启动期常量取 timed_mutex。
    return g_async_upscale_atomic.load(std::memory_order_acquire);
}

void set_compute_queue(bool enable)
{
    g_compute_queue.store(enable, std::memory_order_relaxed);
}

const char *queue_type_name()
{
    return g_queue_type_name.load(std::memory_order_relaxed);
}

// 2026-12-27（退出期静默）：ExitProcess 进入 slShutdown() 前阻断新 dispatch 并有界排空在途渲染线程。
void begin_exit_quiesce(std::uint32_t timeout_ms) noexcept
{
    g_shutting_down.store(true, std::memory_order_release);
    std::unique_lock<std::timed_mutex> lock(g_mutex, std::defer_lock);
    if (!lock.try_lock_for(std::chrono::milliseconds(timeout_ms)))
        return;
    ComPtr<ID3D12Device> old_ext;
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    reset_ngx_to_ffx_fg_ring(false);
#endif
    old_ext = std::move(g_external_d12dev);
    lock.unlock();
    // old_ext 在锁外自然析构释放。
}

// 2026-12-20（Phase 1：共享 D3D12 设备）：记录外部交换链代理创建的 D3D12 设备。
// 若当前尚未 init，仅缓存引用；init_locked 时校验 LUID 后复用。若已 init 则忽略（启动期一次性语义）。
void set_external_d3d12_device(ID3D12Device *device)
{
    // 2026-12-21（退出期清理）：允许在 FFX 激活时清空外部设备引用（device == nullptr），
    // 避免代理销毁后仍持有一份已释放 D3D12 设备的 AddRef；仅在激活期拒绝替换为新设备。
    // 2026-12-27（安全审查修复）：持 g_mutex 读写 g_external_d12dev 并同步清理 FG 共享环，
    // 旧设备 ComPtr 移出锁外释放，消除与渲染线程 dispatch() 的数据竞争与设备引用泄漏。
    ComPtr<ID3D12Device> old_dev;
    bool log_registered = false;
    {
        std::lock_guard<std::timed_mutex> lock(g_mutex);
        if (device == nullptr)
        {
#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
            reset_ngx_to_ffx_fg_ring(false);
#endif
            old_dev = std::move(g_external_d12dev);
        }
        else if (!g_active.load(std::memory_order_acquire))
        {
            old_dev = std::move(g_external_d12dev);
            g_external_d12dev = device;
            log_registered = true;
        }
    }
    if (log_registered)
        sdk_note(L"external d3d12 device registered ptr=%p", static_cast<void *>(device));
}

// 2026-12-20（Phase 2A）：注册 FG 共享帧导出回调（无锁原子写，启动期或关闭期设置）。
void set_fg_frame_export_callback(FgFrameExportFn cb)
{
    g_fg_frame_export_cb.store(cb, std::memory_order_release);
}

#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
bool export_dlssg_pool_snapshot(void *snapshot_out)
{
    if (snapshot_out == nullptr)
        return false;
    auto *out = static_cast<ngx::DlssgPoolSnapshot *>(snapshot_out);
    std::lock_guard<std::mutex> lock(g_ffx_dlssg_snap_mutex);
    out->depth = g_ffx_dlssg_snap_depth;
    out->motion = g_ffx_dlssg_snap_motion;
    out->render_w = g_ffx_dlssg_snap_rw;
    out->render_h = g_ffx_dlssg_snap_rh;
    out->display_w = g_ffx_dlssg_snap_dw;
    out->display_h = g_ffx_dlssg_snap_dh;
    out->output_format = g_ffx_dlssg_snap_out_fmt;
    out->pool_epoch = g_ffx_dlssg_snap_epoch;
    out->pool_valid = g_ffx_dlssg_snap_valid;
    out->pool_share_failed = false;
    return true;
}
#endif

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
    // 2026-12-20：无挂起帧时无锁快出口（Present 路径默认不触发 g_mutex）。
    if (g_pending_count.load(std::memory_order_acquire) == 0)
        return true;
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
// 出厂 ini（FbHdr=0/FfxNonLinear=0）下会让人误以为 HDR 已启用。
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

// 版本命名规范——对外统一 ffx12 品牌（ffx-fsr4.1.1 / ffx-fsr3.1.5 /
// ffx-fsr2.3.4），内部映射回 ffx-api 枚举名（4.1.1/3.1.5/2.3.4）做版本匹配。
// 版本判定简化为大版本（ffx-fsr4.x / ffx-fsr3.x / ffx-fsr2.x）——
// 按前缀匹配 provider 支持的版本列表（4.x 命中 4.0.2c/4.1.1/未来 4.2.x），SDK 更新免适配。
void set_sdk_version(const char *name)
{
    if (name == nullptr || name[0] == '\0')
        return;
    std::string input = name;
    // 兼容旧值（2.3.4/3.1.5/4.1.1 直接可用；新规范带 ffx-fsr 前缀）
    const char *prefix = "ffx-";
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
        g_version_name = "ffx/FSR4";
    else if (g_sdk_version_prefix == "3.")
        g_version_name = "ffx/FSR3";
    else if (g_sdk_version_prefix == "2.")
        g_version_name = "ffx/FSR2";
    else
        g_version_name = "ffx";
}

namespace
{
void wait_d12_queue_idle_for_switch() noexcept
{
    if (!g_queue || !g_shared_fence || g_fence_event == nullptr)
        return;
    const UINT64 v = ++g_shared_fence_value;
    if (SUCCEEDED(g_queue->Signal(g_shared_fence.Get(), v)) && g_shared_fence->GetCompletedValue() < v)
    {
        if (SUCCEEDED(g_shared_fence->SetEventOnCompletion(v, g_fence_event)))
            WaitForSingleObject(g_fence_event, 2000);
    }
}

void update_version_display_name(const std::string &matched_name)
{
    if (matched_name.empty())
        return;
    g_sdk_matched_name = matched_name;
    const char major = matched_name[0];
    if (major == '4')
        g_version_name = "ffx/FSR4";
    else if (major == '3')
        g_version_name = "ffx/FSR3";
    else if (major == '2')
        g_version_name = "ffx/FSR2";
    else
        g_version_name = "ffx";
}
} // namespace

std::vector<std::string> available_versions()
{
    std::vector<std::string> out;
    std::unique_lock<std::timed_mutex> lock(g_mutex, std::chrono::milliseconds(15));
    if (!lock.owns_lock())
        return out;
    out.reserve(g_available_versions.size());
    for (const auto &kv : g_available_versions)
        out.push_back(kv.second);
    return out;
}

std::wstring loaded_sdk_path()
{
    std::unique_lock<std::timed_mutex> lock(g_mutex, std::chrono::milliseconds(15));
    if (!lock.owns_lock())
        return {};
    return g_sdk_loaded_path;
}

std::vector<std::string> probe_sdk_versions(const wchar_t *dll_path, bool is_framegen)
{
    std::vector<std::string> out;
    if (dll_path == nullptr || dll_path[0] == '\0')
        return out;

    ID3D12Device *dev = nullptr;
    {
        std::unique_lock<std::timed_mutex> lock(g_mutex, std::chrono::milliseconds(50));
        if (!lock.owns_lock())
            return out;
        // 若查询的就是当前已加载超分 DLL，直接复用缓存的 g_available_versions，零 LoadLibrary。
        if (!is_framegen && !g_available_versions.empty() && g_sdk_loaded_path == dll_path)
        {
            out.reserve(g_available_versions.size());
            for (const auto &kv : g_available_versions)
                out.push_back(kv.second);
            return out;
        }
        dev = g_d12dev.Get();
        // 2026-12-25（版本枚举丢失 FSR4 修复）：首次 OSD 扫描常早于首个超分帧（此时 g_d12dev 尚未 adopt），
        // 若 q.device 为空，FFX SDK 无法查询 AMD 驱动/GPU 能力，会漏掉 FSR4（4.x）与驱动 FG（4.0.2）。
        // 优先回退到代理注册的共享 D3D12 设备 g_external_d12dev。
        if (dev == nullptr)
            dev = g_external_d12dev.Get();
        if (dev != nullptr)
            dev->AddRef();
    }

    // 尽量借用进程内已加载句柄，否则临时 LoadLibraryExW 查询后立即 FreeLibrary。
    bool owned = false;
    HMODULE mod = GetModuleHandleW(dll_path);
    if (mod == nullptr)
    {
        mod = LoadLibraryExW(
            dll_path, nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (mod == nullptr)
            mod = LoadLibraryW(dll_path);
        owned = (mod != nullptr);
    }
    if (mod != nullptr)
    {
        auto p_query = reinterpret_cast<PfnFfxQuery>(GetProcAddress(mod, "ffxQuery"));
        if (p_query != nullptr)
        {
            std::uint64_t count = 0;
            ffxQueryDescGetVersions q {};
            q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
            q.createDescType = is_framegen
                                   ? 0x00020001u // FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION
                                   : FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
            q.device = dev;
            q.outputCount = &count;
            if (p_query(nullptr, reinterpret_cast<ffxQueryDescHeader *>(&q)) == FFX_API_RETURN_OK &&
                count > 0 && count <= 64)
            {
                std::vector<std::uint64_t> ids(static_cast<std::size_t>(count));
                std::vector<const char *> names(static_cast<std::size_t>(count));
                std::uint64_t cap = count;
                q.outputCount = &cap;
                q.versionIds = ids.data();
                q.versionNames = names.data();
                if (p_query(nullptr, reinterpret_cast<ffxQueryDescHeader *>(&q)) == FFX_API_RETURN_OK)
                {
                    for (std::uint64_t i = 0; i < cap; ++i)
                    {
                        if (names[i] != nullptr && names[i][0] != '\0')
                            out.emplace_back(names[i]);
                    }
                }
            }
        }
        if (owned)
            FreeLibrary(mod);
    }
    if (dev != nullptr)
        dev->Release();
    return out;
}

bool switch_sdk_version(const char *version_name)
{
    if (version_name == nullptr || version_name[0] == '\0')
        return false;
    std::lock_guard<std::timed_mutex> lock(g_mutex);
    if (g_available_versions.empty())
    {
        set_sdk_version(version_name);
        return true;
    }
    std::uint64_t new_id = 0;
    std::string new_name;
    // 1) 精确匹配
    for (const auto &kv : g_available_versions)
    {
        if (kv.second == version_name)
        {
            new_id = kv.first;
            new_name = kv.second;
            break;
        }
    }
    // 2) 前缀匹配回退（如 "4." / "3."）
    if (new_id == 0)
    {
        const std::size_t plen = std::strlen(version_name);
        for (const auto &kv : g_available_versions)
        {
            if (kv.second.size() >= plen && kv.second.compare(0, plen, version_name) == 0)
            {
                new_id = kv.first;
                new_name = kv.second;
                break;
            }
        }
    }
    if (new_id == 0)
        return false;
    if (new_id == g_sdk_version_id)
        return true;

    wait_d12_queue_idle_for_switch();
    for (SdkContext &sc : g_sdk_ctxs)
    {
        drop_instance_pending(sc.res);
        if (sc.created)
            destroy_context(sc);
    }
    g_sdk_version_id = new_id;
    update_version_display_name(new_name);
    sdk_note(L"ffx-api hot_switch_version name=%hs id=0x%llX",
             new_name.c_str(), static_cast<unsigned long long>(new_id));
    return true;
}

bool switch_sdk_dll(const wchar_t *dll_path, const char *preferred_version)
{
    if (dll_path == nullptr || dll_path[0] == '\0')
        return false;
    std::lock_guard<std::timed_mutex> lock(g_mutex);
    if (!g_d12dev || !g_active.load(std::memory_order_acquire))
    {
        if (preferred_version != nullptr && preferred_version[0] != '\0')
            set_sdk_version(preferred_version);
        return true;
    }
    if (g_sdk_loaded_path == dll_path)
    {
        if (preferred_version != nullptr && preferred_version[0] != '\0')
            return switch_sdk_version(preferred_version);
        return true;
    }

    // 先加载并校验新 DLL 的 5 个导出与 GET_VERSIONS，失败时完全不动当前已工作的 SDK。
    HMODULE mod = LoadLibraryW(dll_path);
    if (mod == nullptr)
        return false;
    RuntimeFns fns {};
    fns.create = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(mod, "ffxCreateContext"));
    fns.destroy = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(mod, "ffxDestroyContext"));
    fns.dispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(mod, "ffxDispatch"));
    fns.query = reinterpret_cast<PfnFfxQuery>(GetProcAddress(mod, "ffxQuery"));
    fns.configure = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(mod, "ffxConfigure"));
    if (!fns.create || !fns.destroy || !fns.dispatch || !fns.query || !fns.configure)
    {
        FreeLibrary(mod);
        return false;
    }

    std::uint64_t count = 0;
    ffxQueryDescGetVersions q {};
    q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    q.device = g_d12dev.Get();
    q.outputCount = &count;
    if (fns.query(nullptr, reinterpret_cast<ffxQueryDescHeader *>(&q)) != FFX_API_RETURN_OK ||
        count == 0 || count > 64)
    {
        FreeLibrary(mod);
        return false;
    }
    std::vector<std::uint64_t> ids(static_cast<std::size_t>(count));
    std::vector<const char *> names(static_cast<std::size_t>(count));
    std::uint64_t cap = count;
    q.outputCount = &cap;
    q.versionIds = ids.data();
    q.versionNames = names.data();
    if (fns.query(nullptr, reinterpret_cast<ffxQueryDescHeader *>(&q)) != FFX_API_RETURN_OK || cap == 0)
    {
        FreeLibrary(mod);
        return false;
    }

    std::vector<std::pair<std::uint64_t, std::string>> new_vers;
    for (std::uint64_t i = 0; i < cap; ++i)
        if (names[i] != nullptr && names[i][0] != '\0')
            new_vers.emplace_back(ids[i], std::string(names[i]));
    if (new_vers.empty())
    {
        FreeLibrary(mod);
        return false;
    }

    // 匹配目标版本：优先 preferred_version，其次 4. -> 3. -> 2. -> 首项
    std::uint64_t pick_id = 0;
    std::string pick_name;
    if (preferred_version != nullptr && preferred_version[0] != '\0')
    {
        for (const auto &kv : new_vers)
        {
            if (kv.second == preferred_version)
            {
                pick_id = kv.first;
                pick_name = kv.second;
                break;
            }
        }
    }
    if (pick_id == 0)
    {
        for (const char *pfx : { "4.", "3.", "2." })
        {
            for (const auto &kv : new_vers)
            {
                if (kv.second.rfind(pfx, 0) == 0)
                {
                    pick_id = kv.first;
                    pick_name = kv.second;
                    break;
                }
            }
            if (pick_id != 0)
                break;
        }
    }
    if (pick_id == 0)
    {
        pick_id = new_vers.front().first;
        pick_name = new_vers.front().second;
    }

    // 排空 GPU 并销毁旧上下文，再切换活跃 DLL
    wait_d12_queue_idle_for_switch();
    for (SdkContext &sc : g_sdk_ctxs)
    {
        drop_instance_pending(sc.res);
        if (sc.created)
            destroy_context(sc);
    }
    const bool same_handle = (mod == g_sdk_module);
    if (!same_handle)
    {
        release_active_sdk_module(true);
        g_sdk_module = mod;
        g_sdk_module_owned = true;
    }
    else
    {
        FreeLibrary(mod); // 同 HMODULE 归还本次新增的引用计数
    }
    g_sdk_loaded_path = dll_path;
    g_runtime = fns;
    g_available_versions = std::move(new_vers);
    g_sdk_version_id = pick_id;
    update_version_display_name(pick_name);
    sdk_note(L"ffx-api hot_switch_dll path=%ls version=%hs", dll_path, pick_name.c_str());
    return true;
}

void set_upscale_timing_enabled(bool enabled) noexcept
{
    g_upscale_timing_enabled.store(enabled, std::memory_order_relaxed);
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    ngx12::set_upscale_timing_enabled(enabled);
    ngx::set_upscale_timing_enabled(enabled);
#endif
}

void get_upscale_time_ms(float &latest_ms, float &avg_ms) noexcept
{
#if defined(DX11FSRBRIDGE_ENABLE_NGX)
    if (g_backend.load(std::memory_order_acquire) == BackendKind::Ngx)
    {
        if (ngx12::is_routed())
            ngx12::get_upscale_time_ms(latest_ms, avg_ms);
        else
            ngx::get_upscale_time_ms(latest_ms, avg_ms);
        return;
    }
#endif
    latest_ms = g_upscale_latest_ms.load(std::memory_order_relaxed);
    avg_ms = g_upscale_avg_ms.load(std::memory_order_relaxed);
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
    {
        if (e.path == path)
        {
            // 重复 preload 返回前释放本次新增的 LoadLibrary 引用，避免引用计数泄漏。
            FreeLibrary(h);
            return;
        }
    }
    g_preloaded.push_back({path, h});
    if (g_sdk_module == nullptr)
    {
        g_sdk_module = h;
        g_sdk_module_owned = false; // 该引用归 g_preloaded 缓存拥有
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

// 2026-12-23（超分 P1：静态世界 FP32 MV 去量化前移至超分输入）：最近一次超分输入 MV 去量化状态查询。
bool upscale_mv_dequant_active()
{
    return g_upscale_mv_dequant_active.load(std::memory_order_relaxed);
}

const char *upscale_mv_dequant_src()
{
    return g_upscale_mv_dequant_src.load(std::memory_order_relaxed);
}

const char *upscale_mv_dequant_mode()
{
    return g_upscale_mv_dequant_mode.load(std::memory_order_relaxed);
}

// 2026-12-23（超分后端 P0 契约校验）：最近一次 dispatch 的 FSR 4.1.2 dispatch.flags（无锁 atomic 只读）。
std::uint32_t last_dispatch_flags()
{
    return g_last_dispatch_flags.load(std::memory_order_relaxed);
}

// 2026-12-23（超分后端 P0 契约校验）：最近一次池构建的输入/输出颜色落地格式（与 input_formats 同构，供审计日志打印）。
void encoded_formats(std::uint32_t &color_enc, std::uint32_t &output_enc)
{
    std::lock_guard<std::timed_mutex> lock(g_mutex);
    color_enc = static_cast<std::uint32_t>(g_color_enc_fmt);
    output_enc = static_cast<std::uint32_t>(g_output_enc_fmt);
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

} // namespace ffx
