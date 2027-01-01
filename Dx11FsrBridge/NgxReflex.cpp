#include "NgxReflex.h"

#include <Windows.h>
#include <evntrace.h>
#include <TraceLoggingProvider.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
#include <cstring>
#endif
#include <mutex>
#include <string>

#include "BridgeLogger.h"

#pragma comment(lib, "advapi32.lib")

namespace ngx_reflex
{

// 2027-01-01（PCL Stats 接入）：ETW 提供程序元数据精确对齐 sl.pcl.dll（提供程序名、GUID、事件名）；
// NVIDIA App 信息浮窗 / FrameView 依赖该提供程序读取 PC 延迟（PCL）。
// 必须定义在 ngx_reflex 命名空间（非匿名命名空间），由本 TU 独占使用。
TRACELOGGING_DEFINE_PROVIDER(
    g_ngx_reflex_pcl_provider,
    "PCLStatsTraceLoggingProvider",
    // {0d216f06-82a6-4d49-bc4f-8f38ae56efab}
    (0x0d216f06, 0x82a6, 0x4d49, 0xbc, 0x4f, 0x8f, 0x38, 0xae, 0x56, 0xef, 0xab));

namespace
{

using Microsoft::WRL::ComPtr;

// 2026-12-20（Phase 1）：SEH 包装的统一异常返回值；真正归因看 crash_code 是否非 0。
constexpr int kSehCrashStatus = -1000000;

// NVAPI 函数 ID（2026-12-20 实机 nvapi64.dll 32.0.16.2147 探测全部解析非空）。
constexpr unsigned int kNvApiIdInitialize = 0x0150E828u;
constexpr unsigned int kNvApiIdUnload = 0xD22BDD7Eu;
constexpr unsigned int kNvApiIdD3dSetSleepMode = 0xAC1CA9E0u;
constexpr unsigned int kNvApiIdD3dGetSleepStatus = 0xAEF96CA1u;
constexpr unsigned int kNvApiIdD3dSleep = 0x852CD1D2u;
constexpr unsigned int kNvApiIdD3dSetLatencyMarker = 0xD9984C05u;
constexpr unsigned int kNvApiIdD3dGetLatency = 0x1A587F9Cu;

using PFN_QueryInterface = void *(__cdecl *)(unsigned int id);
using PFN_NvAPI_Initialize = int(__cdecl *)();
using PFN_NvAPI_Unload = int(__cdecl *)();
using PFN_NvAPI_D3D_SetSleepMode = int(__cdecl *)(IUnknown *device, const SleepModeParams *params);
using PFN_NvAPI_D3D_GetSleepStatus = int(__cdecl *)(IUnknown *device, SleepStatusParams *params);
using PFN_NvAPI_D3D_Sleep = int(__cdecl *)(IUnknown *device);
using PFN_NvAPI_D3D_SetLatencyMarker =
    int(__cdecl *)(IUnknown *device, const LatencyMarkerParams *params);
using PFN_NvAPI_D3D_GetLatency = int(__cdecl *)(IUnknown *device, LatencyResultParams *params);

// ============================================================================
// SEH 包装（2026-12-20 Phase 1）
// 为什么每个 NVAPI 调用都要单独包一层 noinline + POD：
//   Release 构建不加 /EHsc（见 Dx11FsrBridge/CMakeLists.txt），且 MSVC 不允许把 __try 与
//   需要 C++ 析构展开的局部对象放在同一函数（C2712）。因此包装体内不得出现 ComPtr /
//   std::string / LOG_*，只接收/返回 POD 状态码，日志与锁状态全由调用方在包装外处理。
// ============================================================================
__declspec(noinline) static void *se_query_interface(
    PFN_QueryInterface fn, unsigned int id, unsigned long *crash_code)
{
    if (crash_code != nullptr)
        *crash_code = 0;
    if (fn == nullptr)
        return nullptr;
    __try
    {
        return fn(id);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_code != nullptr)
            *crash_code = static_cast<unsigned long>(GetExceptionCode());
        return nullptr;
    }
}

__declspec(noinline) static int se_nvapi_initialize(
    PFN_NvAPI_Initialize fn, unsigned long *crash_code)
{
    if (crash_code != nullptr)
        *crash_code = 0;
    if (fn == nullptr)
        return -1;
    __try
    {
        return fn();
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_code != nullptr)
            *crash_code = static_cast<unsigned long>(GetExceptionCode());
        return kSehCrashStatus;
    }
}

__declspec(noinline) static int se_nvapi_unload(
    PFN_NvAPI_Unload fn, unsigned long *crash_code)
{
    if (crash_code != nullptr)
        *crash_code = 0;
    if (fn == nullptr)
        return -1;
    __try
    {
        return fn();
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_code != nullptr)
            *crash_code = static_cast<unsigned long>(GetExceptionCode());
        return kSehCrashStatus;
    }
}

__declspec(noinline) static int se_d3d_set_sleep_mode(
    PFN_NvAPI_D3D_SetSleepMode fn, IUnknown *device, const SleepModeParams *params,
    unsigned long *crash_code)
{
    if (crash_code != nullptr)
        *crash_code = 0;
    if (fn == nullptr || device == nullptr || params == nullptr)
        return -1;
    __try
    {
        return fn(device, params);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_code != nullptr)
            *crash_code = static_cast<unsigned long>(GetExceptionCode());
        return kSehCrashStatus;
    }
}

__declspec(noinline) static int se_d3d_get_sleep_status(
    PFN_NvAPI_D3D_GetSleepStatus fn, IUnknown *device, SleepStatusParams *params,
    unsigned long *crash_code)
{
    if (crash_code != nullptr)
        *crash_code = 0;
    if (fn == nullptr || device == nullptr || params == nullptr)
        return -1;
    __try
    {
        return fn(device, params);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_code != nullptr)
            *crash_code = static_cast<unsigned long>(GetExceptionCode());
        return kSehCrashStatus;
    }
}

__declspec(noinline) static int se_d3d_sleep(
    PFN_NvAPI_D3D_Sleep fn, IUnknown *device, unsigned long *crash_code)
{
    if (crash_code != nullptr)
        *crash_code = 0;
    if (fn == nullptr || device == nullptr)
        return -1;
    __try
    {
        return fn(device);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_code != nullptr)
            *crash_code = static_cast<unsigned long>(GetExceptionCode());
        return kSehCrashStatus;
    }
}

__declspec(noinline) static int se_d3d_set_latency_marker(
    PFN_NvAPI_D3D_SetLatencyMarker fn, IUnknown *device, const LatencyMarkerParams *params,
    unsigned long *crash_code)
{
    if (crash_code != nullptr)
        *crash_code = 0;
    if (fn == nullptr || device == nullptr || params == nullptr)
        return -1;
    __try
    {
        return fn(device, params);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_code != nullptr)
            *crash_code = static_cast<unsigned long>(GetExceptionCode());
        return kSehCrashStatus;
    }
}

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
// 2026-12-25（NGX Reflex Phase 2）：诊断侧 GetLatency 纯 POD SEH 包装（防 MSVC C2712）；
// 仅在 DIAGNOSTICS=ON 时编入，生产构建零开销。
__declspec(noinline) static int se_d3d_get_latency(
    PFN_NvAPI_D3D_GetLatency fn, IUnknown *device, LatencyResultParams *params,
    unsigned long *crash_code)
{
    if (crash_code != nullptr)
        *crash_code = 0;
    if (fn == nullptr || device == nullptr || params == nullptr)
        return -1;
    __try
    {
        return fn(device, params);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_code != nullptr)
            *crash_code = static_cast<unsigned long>(GetExceptionCode());
        return kSehCrashStatus;
    }
}
#endif

// ---- 运行态 ----
struct ResolvedApi
{
    HMODULE module = nullptr;
    // 2026-12-23（NgxReflex 默认挂载）：LoadLibraryW(nvapi64) 为 true；借用已加载 fakenvapi 为 false。
    bool module_owned = false;
    const char *provider = "nvapi64";
    PFN_NvAPI_Initialize initialize = nullptr;
    PFN_NvAPI_Unload unload = nullptr;
    PFN_NvAPI_D3D_SetSleepMode set_sleep_mode = nullptr;
    PFN_NvAPI_D3D_GetSleepStatus get_sleep_status = nullptr;
    PFN_NvAPI_D3D_Sleep sleep = nullptr;
    PFN_NvAPI_D3D_SetLatencyMarker set_latency_marker = nullptr;
    PFN_NvAPI_D3D_GetLatency get_latency = nullptr;
};

std::mutex g_mutex;
ResolvedApi g_api;                 // 仅持 g_mutex 访问；激活成功时写入一次
ComPtr<IUnknown> g_device;         // 仅持 g_mutex 访问；退出时无锁 Detach()（D3D11/D3D12 通用）
FrameState g_frame;                // 仅持 g_mutex 访问
LatchState g_latch;                // 仅持 g_mutex 访问
bool g_sleep_mode_enabled = false; // 仅持 g_mutex 访问
bool g_sleep_reapply_pending = false; // 仅持 g_mutex 访问：跨设备重绑后强制重下发 SleepMode

std::atomic<const void *> g_bound_swapchain { nullptr };
std::atomic<ConflictProbeFn> g_conflict_probe { nullptr };
std::atomic<int> g_mode { static_cast<int>(Mode::Off) };
std::atomic<bool> g_armed { false };
std::atomic<bool> g_disabled { false };
std::atomic<bool> g_yielded { false };
std::atomic<bool> g_activation_claimed { false };
std::atomic<bool> g_rebind_needed { false };
std::atomic<bool> g_exiting { false };
// 2026-12-25（Reflex Boost 热切）：分离脏位与驱动已生效 Boost，未热切时热路径仅 1 次 acquire 读。
std::atomic<bool> g_sleep_mode_dirty { false };
std::atomic<bool> g_applied_boost { false };
// 2026-12-25（NGX Reflex Phase 2）：Render 线程首 RT/DSV/UAV 绑定快出口与线程归属过滤。
// 仅 Present/Render 线程可消费 g_render_submit_pending，跨线程绝不清零，避免吞掉本帧起点。
std::atomic<bool> g_render_submit_pending { false };
std::atomic<DWORD> g_present_thread_id { 0 };

// 2027-01-01（PCL Stats 接入）：唯一锁序 g_pcl_lifecycle_mutex -> g_mutex，严禁反向；
// g_pcl_lifecycle_mutex 仅保护 ETW 注册/注销与 ping 线程启停（冷路径），热路径永不触碰。
// g_pcl_quit_event_atomic 供 detach_on_process_exit 在 loader-lock 下无锁 SetEvent。
std::mutex g_pcl_lifecycle_mutex;
bool g_pcl_provider_registered = false; // 仅持 g_pcl_lifecycle_mutex 访问
HANDLE g_pcl_quit_event = nullptr;      // 仅持 g_pcl_lifecycle_mutex 访问
HANDLE g_pcl_ping_thread = nullptr;     // 仅持 g_pcl_lifecycle_mutex 访问
std::atomic<HANDLE> g_pcl_quit_event_atomic { nullptr };
std::atomic<bool> g_pcl_stats_enabled { false };
std::atomic<bool> g_pcl_etw_active { false };
std::atomic<std::uint32_t> g_pcl_ping_msg { 0u };
std::atomic<bool> g_pcl_ping_pending { false };
std::atomic<std::uint64_t> g_pcl_ping_rx_count { 0u };
std::atomic<bool> g_pcl_ping_emitted_logged { false };
std::atomic<bool> g_pcl_ping_nvapi_warn_logged { false };
std::atomic<PclPingObserverSetterFn> g_pcl_observer_setter { nullptr };

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
// 专用锁 + 静态缓冲：15,400 B 不放栈上，且不占 g_mutex；uint32 计数规避 MSVC 19.52 /O2 64 位位掩码误优化。
std::mutex g_diag_latency_mutex;
LatencyResultParams g_diag_latency_buf {};
std::atomic<std::uint32_t> g_diag_sleep_count { 0 };
std::atomic<std::uint32_t> g_diag_latency_warn_count { 0 };
#endif

// ============================================================================
// PCL Stats（2027-01-01）：对齐 sl.pcl.dll 的 ETW TraceLogging + Ping WndProc 握手
// ============================================================================

// 分层锁屏障：调用方已持 g_pcl_lifecycle_mutex；短暂获取并释放内层 g_mutex，
// 确保渲染线程与 ETW CAPTURE_STATE 回调都不再处于 TraceLoggingWrite 内才开始注销。
void pcl_etw_barrier_locked() noexcept
{
    std::lock_guard barrier_lock(g_mutex);
}

VOID NTAPI pcl_stats_enable_callback(LPCGUID source_id, ULONG is_enabled, UCHAR level,
                                     ULONGLONG match_any_keyword, ULONGLONG match_all_keyword,
                                     PEVENT_FILTER_DESCRIPTOR filter_data,
                                     PVOID callback_context)
{
    (void)source_id;
    (void)level;
    (void)match_any_keyword;
    (void)match_all_keyword;
    (void)filter_data;
    // 按 TraceLoggingRegisterEx(..., &pcl_stats_enable_callback, nullptr) 约定传入 nullptr，绝不解引用。
    (void)callback_context;
    if (is_enabled == EVENT_CONTROL_CODE_DISABLE_PROVIDER)
    {
        g_pcl_stats_enabled.store(false, std::memory_order_release);
    }
    else if (is_enabled == EVENT_CONTROL_CODE_ENABLE_PROVIDER)
    {
        g_pcl_stats_enabled.store(true, std::memory_order_release);
    }
    else if (is_enabled == EVENT_CONTROL_CODE_CAPTURE_STATE)
    {
        // 2027-01-01（MAJOR-2）：与 stop_pcl_stats() 的 TraceLoggingUnregister 串行化；
        // 回调只取 g_mutex，不取 g_pcl_lifecycle_mutex，不产生锁序反转。
        std::lock_guard lock(g_mutex);
        if (g_pcl_etw_active.load(std::memory_order_acquire) &&
            !g_exiting.load(std::memory_order_acquire))
        {
            TraceLoggingWrite(g_ngx_reflex_pcl_provider, "PCLStatsFlags",
                              TraceLoggingUInt32(0u, "Flags"));
        }
    }
}

DWORD WINAPI pcl_ping_thread_proc(LPVOID param)
{
    HANDLE quit_event = static_cast<HANDLE>(param);
    // 2027-01-01（xorshift32）：线程局部随机源规避 CRT rand() 全局锁；零种子保护避免序列退化。
    std::uint32_t rng = static_cast<std::uint32_t>(GetTickCount64()) ^
                        static_cast<std::uint32_t>(GetCurrentThreadId()) ^ 0x9E3779B9u;
    if (rng == 0u)
        rng = 0x9E3779B9u;
    for (;;)
    {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        const DWORD wait_rc = WaitForSingleObject(quit_event, compute_pcl_ping_interval_ms(rng));
        if (wait_rc != WAIT_TIMEOUT)
            break;
        if (g_exiting.load(std::memory_order_acquire) ||
            !g_pcl_etw_active.load(std::memory_order_acquire))
            break;
        // 浮窗/FrameView 未开启时零 GetForegroundWindow、零 PostMessageW、零 ETW 写入。
        if (!g_pcl_stats_enabled.load(std::memory_order_acquire))
            continue;
        const std::uint32_t ping_msg = g_pcl_ping_msg.load(std::memory_order_acquire);
        if (!is_valid_pcl_ping_message(ping_msg))
            continue;
        HWND fg = GetForegroundWindow();
        DWORD fg_pid = 0;
        if (fg == nullptr || GetWindowThreadProcessId(fg, &fg_pid) == 0 ||
            fg_pid != GetCurrentProcessId())
            continue;
        // 严格对齐 sl.pcl.dll：先写 PCLStatsInput（MsgId），再向游戏窗口投递 ping 消息。
        TraceLoggingWrite(g_ngx_reflex_pcl_provider, "PCLStatsInput",
                          TraceLoggingUInt32(ping_msg, "MsgId"));
        PostMessageW(fg, static_cast<UINT>(ping_msg), 0, 0);
    }
    return 0;
}

// 2027-01-01（启动期已发 PCLStatsInit 后的完整回滚）：仅在持有 g_pcl_lifecycle_mutex 时调用。
void rollback_pcl_stats_after_init_locked(HANDLE qe) noexcept
{
    g_pcl_etw_active.store(false, std::memory_order_release);
    pcl_etw_barrier_locked();
    TraceLoggingWrite(g_ngx_reflex_pcl_provider, "PCLStatsShutdown");
    TraceLoggingUnregister(g_ngx_reflex_pcl_provider);
    g_pcl_provider_registered = false;
    g_pcl_quit_event_atomic.store(nullptr, std::memory_order_release);
    g_pcl_quit_event = nullptr;
    g_pcl_ping_msg.store(0u, std::memory_order_release);
    CloseHandle(qe);
}

void start_pcl_stats() noexcept
{
    std::lock_guard lifecycle_lock(g_pcl_lifecycle_mutex);
    if (g_exiting.load(std::memory_order_acquire) ||
        g_yielded.load(std::memory_order_acquire) ||
        g_disabled.load(std::memory_order_acquire) ||
        !g_armed.load(std::memory_order_acquire))
        return;
    const PclPingObserverSetterFn setter =
        g_pcl_observer_setter.load(std::memory_order_acquire);
    if (g_pcl_provider_registered)
    {
        const std::uint32_t existing_msg = g_pcl_ping_msg.load(std::memory_order_acquire);
        if (setter != nullptr && is_valid_pcl_ping_message(existing_msg))
            setter(existing_msg, &on_pcl_ping_message);
        return;
    }
    const UINT reg_msg = RegisterWindowMessageW(L"PC_Latency_Stats_Ping");
    if (reg_msg == 0u ||
        !is_valid_pcl_ping_message(static_cast<std::uint32_t>(reg_msg)))
    {
        LOG_WARN(blog::cat::upscale, "ngx_reflex pcl_ping_unavailable reason=reg_msg_failed");
        return;
    }
    HANDLE qe = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (qe == nullptr)
    {
        LOG_WARN(blog::cat::upscale, "ngx_reflex pcl_ping_unavailable reason=create_event_failed");
        return;
    }
    const HRESULT reg_hr = TraceLoggingRegisterEx(g_ngx_reflex_pcl_provider,
                                                  &pcl_stats_enable_callback, nullptr);
    if (reg_hr != S_OK)
    {
        CloseHandle(qe);
        LOG_WARN(blog::cat::upscale,
                 "ngx_reflex pcl_ping_unavailable reason=etw_register_failed hr=" +
                     std::to_string(static_cast<long>(reg_hr)));
        return;
    }
    g_pcl_provider_registered = true;
    g_pcl_quit_event = qe;
    g_pcl_quit_event_atomic.store(qe, std::memory_order_seq_cst);
    // 2027-01-01（MAJOR-3，Dekker seq_cst 握手）：与 detach_on_process_exit 的
    // g_exiting.store(true, seq_cst) + g_pcl_quit_event_atomic.load(seq_cst) 配对；
    // 命中即完整回滚，绝不建线程或发布 observer。
    if (g_exiting.load(std::memory_order_seq_cst) ||
        g_yielded.load(std::memory_order_acquire) ||
        g_disabled.load(std::memory_order_acquire) ||
        !g_armed.load(std::memory_order_acquire))
    {
        g_pcl_quit_event_atomic.store(nullptr, std::memory_order_release);
        g_pcl_quit_event = nullptr;
        TraceLoggingUnregister(g_ngx_reflex_pcl_provider);
        g_pcl_provider_registered = false;
        CloseHandle(qe);
        return;
    }
    const std::uint32_t ping_msg = static_cast<std::uint32_t>(reg_msg);
    g_pcl_ping_msg.store(ping_msg, std::memory_order_release);
    g_pcl_ping_pending.store(false, std::memory_order_release);
    g_pcl_etw_active.store(true, std::memory_order_release);
    TraceLoggingWrite(g_ngx_reflex_pcl_provider, "PCLStatsInit");
    if (g_exiting.load(std::memory_order_seq_cst))
    {
        rollback_pcl_stats_after_init_locked(qe);
        return;
    }
    HANDLE thread = CreateThread(nullptr, 0, &pcl_ping_thread_proc, qe, 0, nullptr);
    if (thread == nullptr)
    {
        rollback_pcl_stats_after_init_locked(qe);
        LOG_WARN(blog::cat::upscale, "ngx_reflex pcl_ping_unavailable reason=create_thread_failed");
        return;
    }
    g_pcl_ping_thread = thread;
    if (setter != nullptr)
        setter(ping_msg, &on_pcl_ping_message);
    LOG_INFO(blog::cat::upscale,
             "ngx_reflex pcl_ping_ready msg=" + std::to_string(static_cast<unsigned long>(ping_msg)));
}

void stop_pcl_stats() noexcept
{
    // 2027-01-01（严格幂等）：绝不在 DllMain / loader-lock 下调用；
    // 线程句柄与 quit_event 关闭后均显式置空，重复调用不会二次 CloseHandle。
    std::lock_guard lifecycle_lock(g_pcl_lifecycle_mutex);
    const PclPingObserverSetterFn setter =
        g_pcl_observer_setter.load(std::memory_order_acquire);
    if (setter != nullptr)
        setter(0u, &on_pcl_ping_message); // 条件清零，绝不误清 NgxDlssG 的 observer
    g_pcl_ping_msg.store(0u, std::memory_order_release);
    g_pcl_ping_pending.store(false, std::memory_order_release);
    g_pcl_stats_enabled.store(false, std::memory_order_release);
    if (g_pcl_quit_event != nullptr)
        SetEvent(g_pcl_quit_event);
    bool thread_stopped = (g_pcl_ping_thread == nullptr);
    if (g_pcl_ping_thread != nullptr)
    {
        const DWORD wait_rc = WaitForSingleObject(g_pcl_ping_thread, 1000u);
        if (wait_rc == WAIT_OBJECT_0)
        {
            CloseHandle(g_pcl_ping_thread);
            g_pcl_ping_thread = nullptr;
            thread_stopped = true;
        }
    }
    if (!thread_stopped)
    {
        // 2027-01-01（MAJOR-1）：等待超时说明线程可能仍持有 event/ETW，保留句柄与注册不释放防 UAF。
        return;
    }
    g_pcl_etw_active.store(false, std::memory_order_release);
    pcl_etw_barrier_locked();
    if (g_pcl_provider_registered)
    {
        TraceLoggingWrite(g_ngx_reflex_pcl_provider, "PCLStatsShutdown");
        TraceLoggingUnregister(g_ngx_reflex_pcl_provider);
        g_pcl_provider_registered = false;
    }
    g_pcl_quit_event_atomic.store(nullptr, std::memory_order_release);
    if (g_pcl_quit_event != nullptr)
    {
        CloseHandle(g_pcl_quit_event);
        g_pcl_quit_event = nullptr;
    }
}

// 2027-01-01（PCL Stats 接入）：主渲染路径发射 PCLStatsEvent；调用前提为持 g_mutex。
// 无 ETW 会话时仅常数级标志判断跳过，无计时探针、无日志、无分配。
void emit_pcl_stats_event_locked(LatencyMarker marker, std::uint64_t frame_id) noexcept
{
    if (!g_pcl_etw_active.load(std::memory_order_acquire) ||
        g_exiting.load(std::memory_order_acquire))
        return;
    TraceLoggingWrite(g_ngx_reflex_pcl_provider, "PCLStatsEvent",
                      TraceLoggingUInt32(static_cast<std::uint32_t>(marker), "Marker"),
                      TraceLoggingUInt64(static_cast<UINT64>(frame_id), "FrameID"));
}

// 锁内只收集日志字段，所有字符串拼接与日志输出由调用方在释放 g_mutex 后执行。
struct PclPingLog
{
    bool log_emitted = false;
    bool log_nvapi_warn = false;
    int nvapi_rc = 0;
    unsigned long nvapi_crash = 0;
    std::uint64_t rx_count = 0;
};

// 2027-01-01（PC_LATENCY_PING=8）：调用前提为持 g_mutex 且处于 marker 成功分支；
// 先发 ETW PCLStatsEvent(8)，再 fail-open 调 NVAPI SetLatencyMarker(8)（失败绝不锁存 disabled）。
void emit_pending_pcl_ping_locked(std::uint64_t frame_id, PclPingLog *log_out) noexcept
{
    if (frame_id == 0u || !g_pcl_ping_pending.exchange(false, std::memory_order_acq_rel))
        return;
    emit_pcl_stats_event_locked(LatencyMarker::PcLatencyPing, frame_id);
    int nvapi_rc = -1;
    unsigned long nvapi_crash = 0;
    if (g_api.set_latency_marker != nullptr && g_device)
    {
        LatencyMarkerParams params {};
        params.version = kLatencyMarkerParamsVersion;
        params.frameID = frame_id;
        params.markerType = static_cast<std::uint32_t>(LatencyMarker::PcLatencyPing);
        nvapi_rc = se_d3d_set_latency_marker(
            g_api.set_latency_marker, g_device.Get(), &params, &nvapi_crash);
    }
    if (!g_pcl_ping_emitted_logged.exchange(true, std::memory_order_acq_rel))
    {
        if (log_out != nullptr)
        {
            log_out->log_emitted = true;
            log_out->nvapi_rc = nvapi_rc;
            log_out->nvapi_crash = nvapi_crash;
            log_out->rx_count = g_pcl_ping_rx_count.load(std::memory_order_relaxed);
        }
    }
    if ((nvapi_rc != 0 || nvapi_crash != 0) &&
        !g_pcl_ping_nvapi_warn_logged.exchange(true, std::memory_order_acq_rel))
    {
        if (log_out != nullptr)
        {
            log_out->log_nvapi_warn = true;
            log_out->nvapi_rc = nvapi_rc;
            log_out->nvapi_crash = nvapi_crash;
        }
    }
}

// 2027-01-01（PCL Stats loader-lock 纪律）：DllMain 退出路径只做原子置位 + SetEvent，
// 绝不取锁、绝不等待线程、绝不 TraceLoggingUnregister（随进程回收）。
void pcl_stats_detach_atomic() noexcept
{
    g_pcl_etw_active.store(false, std::memory_order_release);
    g_pcl_stats_enabled.store(false, std::memory_order_release);
    g_pcl_ping_msg.store(0u, std::memory_order_release);
    g_pcl_ping_pending.store(false, std::memory_order_release);
    HANDLE qe = g_pcl_quit_event_atomic.load(std::memory_order_seq_cst);
    if (qe != nullptr)
        SetEvent(qe);
}

std::string hex32(unsigned long value)
{
    char buf[16] {};
    std::snprintf(buf, sizeof(buf), "0x%08lX", value);
    return std::string(buf);
}

// 2027-01-01（PCL Stats 锁外日志）：字符串拼接与日志输出必须在释放 g_mutex 后执行。
void log_pcl_ping(const PclPingLog &ping_log)
{
    if (ping_log.log_emitted)
    {
        LOG_INFO(blog::cat::upscale,
                 "ngx_reflex pcl_ping_emitted nvapi_rc=" + std::to_string(ping_log.nvapi_rc) +
                     " rx=" + std::to_string(ping_log.rx_count));
    }
    if (ping_log.log_nvapi_warn)
    {
        std::string detail = "ngx_reflex pcl_ping_nvapi_warn rc=" +
                             std::to_string(ping_log.nvapi_rc);
        if (ping_log.nvapi_crash != 0)
            detail += " ex=" + hex32(ping_log.nvapi_crash);
        detail += " rx=" + std::to_string(ping_log.rx_count);
        LOG_WARN(blog::cat::upscale, detail);
    }
}

// 失败锁存参数包：锁内只装 POD/局部引用，解锁后才调 SetSleepMode(disable) 与写日志。
struct FailurePlan
{
    bool active = false;
    const char *reason = nullptr;
    int rc = 0;
    unsigned long crash = 0;
    bool do_disable_sleep_mode = false;
    ComPtr<IUnknown> device;
    PFN_NvAPI_D3D_SetSleepMode set_sleep_mode = nullptr;
};

void sleep_mode_disable_call(IUnknown *device, PFN_NvAPI_D3D_SetSleepMode set_sleep_mode)
{
    if (device == nullptr || set_sleep_mode == nullptr)
        return;
    SleepModeParams disable {};
    disable.version = kSleepModeParamsVersion;
    disable.bLowLatencyMode = 0;
    disable.bLowLatencyBoost = 0;
    disable.minimumIntervalUs = 0;
    disable.bUseMarkersToOptimize = 0;
    unsigned long crash = 0;
    (void)se_d3d_set_sleep_mode(set_sleep_mode, device, &disable, &crash);
}

void execute_failure_plan(const FailurePlan &plan)
{
    if (!plan.active)
        return;
    if (plan.do_disable_sleep_mode)
        sleep_mode_disable_call(plan.device.Get(), plan.set_sleep_mode);
    std::string detail;
    if (plan.rc != 0)
        detail += " rc=" + std::to_string(plan.rc);
    if (plan.crash != 0)
        detail += " ex=" + hex32(plan.crash);
    LOG_ERROR(blog::cat::upscale, std::string("ngx_reflex disabled reason=") + plan.reason + detail);
    // 2027-01-01（PCL Stats 接入）：在 g_mutex 外优雅停 ping 线程并注销 ETW（幂等）。
    stop_pcl_stats();
}

// 激活期（尚未进入 g_armed）失败：置原子标志并只记一次错误。
void fail_activation(const char *reason, const std::string &detail)
{
    g_armed.store(false, std::memory_order_release);
    if (!g_disabled.exchange(true, std::memory_order_acq_rel))
        LOG_ERROR(blog::cat::upscale, std::string("ngx_reflex disabled reason=") + reason + detail);
}

bool resolve_symbols(PFN_QueryInterface query, ResolvedApi &api, unsigned long &query_crash)
{
    query_crash = 0;
    auto resolve_required = [&](unsigned int id) -> void *
    {
        unsigned long crash = 0;
        void *fn = se_query_interface(query, id, &crash);
        if (crash != 0 && query_crash == 0)
            query_crash = crash;
        return fn;
    };
    auto resolve_optional = [&](unsigned int id) -> void *
    {
        unsigned long crash = 0;
        return se_query_interface(query, id, &crash);
    };
    api.initialize = reinterpret_cast<PFN_NvAPI_Initialize>(resolve_required(kNvApiIdInitialize));
    api.unload = reinterpret_cast<PFN_NvAPI_Unload>(resolve_optional(kNvApiIdUnload));
    api.set_sleep_mode = reinterpret_cast<PFN_NvAPI_D3D_SetSleepMode>(
        resolve_required(kNvApiIdD3dSetSleepMode));
    // 2026-12-23（NgxReflex 默认挂载）：fakenvapi 可能不实现 GetSleepStatus，改为可选符号。
    api.get_sleep_status = reinterpret_cast<PFN_NvAPI_D3D_GetSleepStatus>(
        resolve_optional(kNvApiIdD3dGetSleepStatus));
    api.sleep = reinterpret_cast<PFN_NvAPI_D3D_Sleep>(resolve_required(kNvApiIdD3dSleep));
    api.set_latency_marker = reinterpret_cast<PFN_NvAPI_D3D_SetLatencyMarker>(
        resolve_required(kNvApiIdD3dSetLatencyMarker));
    api.get_latency = reinterpret_cast<PFN_NvAPI_D3D_GetLatency>(
        resolve_optional(kNvApiIdD3dGetLatency));
    return query_crash == 0 && api.initialize != nullptr && api.set_sleep_mode != nullptr &&
           api.sleep != nullptr && api.set_latency_marker != nullptr;
}

// 2026-12-23（NgxReflex 默认挂载 + 代理交换链接入）：explicit_device 非空时直接绑定该设备
// （代理交换链路径传入 ID3D12Device*）；否则从交换链先取 D3D11 设备，失败再取 D3D12 设备。
bool acquire_device(void *swapchain, void *explicit_device, ComPtr<IUnknown> &out,
                    HRESULT &out_hr, bool &out_d3d12)
{
    out_d3d12 = false;
    if (explicit_device != nullptr)
    {
        out = static_cast<IUnknown *>(explicit_device);
        out_hr = out ? S_OK : E_INVALIDARG;
        out_d3d12 = out != nullptr;
        return out != nullptr;
    }
    if (swapchain == nullptr)
    {
        out_hr = E_INVALIDARG;
        return false;
    }
    IDXGISwapChain *const sc = static_cast<IDXGISwapChain *>(swapchain);
    out_hr = sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void **>(out.GetAddressOf()));
    if (SUCCEEDED(out_hr) && out)
        return true;
    out.Reset();
    out_hr = sc->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void **>(out.GetAddressOf()));
    if (SUCCEEDED(out_hr) && out)
    {
        out_d3d12 = true;
        return true;
    }
    out.Reset();
    return false;
}

bool try_arm(void *swapchain, void *explicit_device)
{
    if (swapchain == nullptr || g_exiting.load(std::memory_order_acquire) ||
        g_yielded.load(std::memory_order_acquire))
        return false;
    if (g_activation_claimed.exchange(true, std::memory_order_acq_rel))
        return false;

    // 1) 冲突探测：仅首次激活执行一次（可能读 OptiScaler.ini，必须在状态锁外）。
    const ConflictProbeFn probe_fn = g_conflict_probe.load(std::memory_order_acquire);
    const ConflictProbe probe = probe_fn != nullptr ? probe_fn() : ConflictProbe {};
    const ConflictDecision decision = decide_conflict(probe);
    if (decision.yield)
    {
        g_yielded.store(true, std::memory_order_release);
        LOG_INFO(blog::cat::upscale,
                 std::string("ngx_reflex yield reason=") + conflict_reason_token(decision.reason));
        return false;
    }

    // 2) 动态加载 nvapi64.dll；失败时借用进程内已加载的 fakenvapi.dll（OptiScaler 场景）。
    bool module_owned = true;
    HMODULE module = LoadLibraryW(L"nvapi64.dll");
    if (module == nullptr)
    {
        module = GetModuleHandleW(L"fakenvapi.dll");
        module_owned = false;
    }
    if (module == nullptr)
    {
        fail_activation("nvapi_load_failed", "");
        return false;
    }
    const auto query = reinterpret_cast<PFN_QueryInterface>(
        GetProcAddress(module, "nvapi_QueryInterface"));
    if (query == nullptr)
    {
        // 2026-12-20（代码复审 MINOR-3）：激活失败路径必须释放 LoadLibraryW 引用；
        // 2026-12-23：借用模块（fakenvapi）不得 FreeLibrary。
        if (module_owned)
            FreeLibrary(module);
        fail_activation("query_interface_missing", "");
        return false;
    }
    ResolvedApi api {};
    api.module = module;
    api.module_owned = module_owned;
    api.provider = module_owned ? "nvapi64" : "fakenvapi";
    unsigned long query_crash = 0;
    if (!resolve_symbols(query, api, query_crash))
    {
        if (module_owned)
            FreeLibrary(module);
        api.module = nullptr;
        if (query_crash != 0)
            fail_activation("query_interface_crash", " ex=" + hex32(query_crash));
        else
            fail_activation("symbols_missing", "");
        return false;
    }

    // 3) NvAPI_Initialize（状态锁外）。
    unsigned long init_crash = 0;
    const int init_rc = se_nvapi_initialize(api.initialize, &init_crash);
    if (init_rc != 0 || init_crash != 0)
    {
        if (module_owned)
            FreeLibrary(module);
        api.module = nullptr;
        std::string detail = " rc=" + std::to_string(init_rc);
        if (init_crash != 0)
            detail += " ex=" + hex32(init_crash);
        fail_activation("init_failed", detail);
        return false;
    }

    // 2026-12-20（代码复审 MINOR-3）：NvAPI_Initialize 成功后的激活失败路径先尝试 NvAPI_Unload
    // 再释放 DLL 引用；成功激活时模块与函数表保留到进程结束（loader-lock 纪律不走卸载）。
    const auto release_initialized_api = [&api]() -> void
    {
        if (api.unload != nullptr)
        {
            unsigned long unload_crash = 0;
            (void)se_nvapi_unload(api.unload, &unload_crash);
        }
        if (api.module != nullptr)
        {
            if (api.module_owned)
                FreeLibrary(api.module);
            api.module = nullptr;
        }
    };

    // 4) 取目标设备：显式设备优先（代理交换链 D3D12），否则从交换链探测 D3D11/D3D12；
    //    局部 ComPtr + GetAddressOf()，禁止 &g_device。
    ComPtr<IUnknown> next;
    bool device_is_d3d12 = false;
    HRESULT get_device_hr = E_FAIL;
    if (!acquire_device(swapchain, explicit_device, next, get_device_hr, device_is_d3d12))
    {
        release_initialized_api();
        fail_activation("get_device_failed",
                        " rc=" + std::to_string(static_cast<int>(get_device_hr)));
        return false;
    }

    if (g_exiting.load(std::memory_order_acquire))
    {
        // 2026-12-20（loader-lock 纪律）：g_exiting 表示 DllMain(DLL_PROCESS_DETACH) 正在持有
        // 加载器锁；此处不得 NvAPI_Unload / FreeLibrary / SetSleepMode（会阻塞进程退出）。
        // 进程正在结束，驱动句柄随进程回收，直接放弃激活即可。
        return false;
    }

    // 5) 开启低延迟模式（状态锁外）：minimumIntervalUs 固定 0（Phase 1 不做帧率上限）。
    // 2026-12-25（Reflex Boost 热切）：先清脏再读 g_mode，避免武装与热切并发丢更新。
    (void)g_sleep_mode_dirty.exchange(false, std::memory_order_acq_rel);
    const int mode_value = g_mode.load(std::memory_order_acquire);
    const bool boost = mode_value == static_cast<int>(Mode::Boost);
    SleepModeParams enable {};
    enable.version = kSleepModeParamsVersion;
    enable.bLowLatencyMode = 1;
    enable.bLowLatencyBoost = boost ? 1 : 0;
    enable.minimumIntervalUs = 0;
    enable.bUseMarkersToOptimize = 1;
    unsigned long set_crash = 0;
    const int set_rc = se_d3d_set_sleep_mode(api.set_sleep_mode, next.Get(), &enable, &set_crash);
    if (set_rc != 0 || set_crash != 0)
    {
        // 失败锁存前尽力关闭一次驱动低延迟（SEH 包装；忽略返回值/异常）。
        sleep_mode_disable_call(next.Get(), api.set_sleep_mode);
        release_initialized_api();
        std::string detail = " rc=" + std::to_string(set_rc);
        if (set_crash != 0)
            detail += " ex=" + hex32(set_crash);
        fail_activation("set_sleep_mode_failed", detail);
        return false;
    }

    // 6) 查询诊断状态（非 0 仅影响诊断字段，不锁存 disabled）。
    SleepStatusParams status {};
    status.version = kSleepStatusParamsVersion;
    unsigned long status_crash = 0;
    int status_rc = -1;
    if (api.get_sleep_status != nullptr)
        status_rc = se_d3d_get_sleep_status(
            api.get_sleep_status, next.Get(), &status, &status_crash);
    const bool status_ok = status_rc == 0 && status_crash == 0;
    const unsigned int low_lat = status_ok ? static_cast<unsigned int>(status.bLowLatencyMode) : 0u;
    const unsigned int fs_vrr = status_ok ? static_cast<unsigned int>(status.bFsVrr) : 0u;
    const unsigned int cpl_vsync = status_ok ? static_cast<unsigned int>(status.bCplVsyncOn) : 0u;

    // 7) 提交运行态（短状态锁内只赋值；旧设备未提前释放，且在锁外析构）。
    // 2026-12-20（Stage B，SDS §3.3）：锁内复查 g_exiting / g_yielded；
    // g_exiting 时不得调用 SetSleepMode/NvAPI_Unload/FreeLibrary（loader-lock 纪律）；
    // !g_exiting && g_yielded 时锁外撤销刚设置的驱动 sleep mode 并释放已初始化 API。
    bool exiting = false;
    bool yielded = false;
    ComPtr<IUnknown> old_device;
    {
        std::lock_guard lock(g_mutex);
        exiting = g_exiting.load(std::memory_order_acquire);
        yielded = g_yielded.load(std::memory_order_acquire);
        if (!exiting && !yielded)
        {
            g_api = api;
            old_device.Attach(g_device.Detach());
            g_device = next;
            g_bound_swapchain.store(swapchain, std::memory_order_release);
            g_frame = FrameState {};
            g_latch = LatchState {};
            g_sleep_mode_enabled = true;
            g_sleep_reapply_pending = false;
            g_applied_boost.store(boost, std::memory_order_release);
            g_rebind_needed.store(false, std::memory_order_release);
            // 2026-12-25（NGX Reflex Phase 2）：在 g_armed=true 之前写入 Present 线程与待发起点标志。
            g_present_thread_id.store(GetCurrentThreadId(), std::memory_order_release);
            g_render_submit_pending.store(true, std::memory_order_release);
            g_armed.store(true, std::memory_order_release);
        }
    }
    if (exiting)
    {
        // 2026-12-20（loader-lock 纪律）：激活与退出竞态时不调 SetSleepMode/NvAPI_Unload/FreeLibrary
        // （DllMain 已持有加载器锁），进程正在结束，资源交由 OS/驱动回收。
        return false;
    }
    if (yielded)
    {
        sleep_mode_disable_call(next.Get(), api.set_sleep_mode);
        release_initialized_api();
        return false;
    }

    std::string armed = "ngx_reflex armed mode=";
    armed += boost ? "boost" : "on";
    armed += " provider=";
    armed += api.provider;
    armed += " dev=";
    armed += device_is_d3d12 ? "d3d12" : "d3d11";
    armed += " set_sleep_rc=0 status_rc=" + std::to_string(status_rc);
    armed += " low_lat=" + std::to_string(low_lat);
    armed += " vrr=" + std::to_string(fs_vrr);
    armed += " cpl_vsync=" + std::to_string(cpl_vsync);
    LOG_INFO(blog::cat::upscale, armed);
    // 2027-01-01（PCL Stats 接入）：已提交 g_armed 且释放 g_mutex 后启动 ETW/ping 线程（fail-open）。
    start_pcl_stats();
    return true;
}

bool rebind_device(void *swapchain, void *explicit_device)
{
    ComPtr<IUnknown> next;
    bool device_is_d3d12 = false;
    HRESULT hr = E_FAIL;
    if (!acquire_device(swapchain, explicit_device, next, hr, device_is_d3d12))
    {
        FailurePlan plan {};
        {
            std::lock_guard lock(g_mutex);
            if (g_armed.load(std::memory_order_relaxed) &&
                !g_exiting.load(std::memory_order_relaxed))
            {
                const LatchDecision decision = latch_disable(g_latch);
                g_armed.store(false, std::memory_order_release);
                g_sleep_mode_dirty.store(false, std::memory_order_release);
                g_applied_boost.store(false, std::memory_order_release);
                g_sleep_reapply_pending = false;
                g_render_submit_pending.store(false, std::memory_order_release);
                g_pcl_ping_pending.store(false, std::memory_order_release);
                g_present_thread_id.store(0, std::memory_order_release);
                if (decision.newly_disabled)
                    g_disabled.store(true, std::memory_order_release);
                if (decision.newly_disabled)
                {
                    plan.active = true;
                    plan.reason = "get_device_failed";
                    plan.rc = static_cast<int>(hr);
                    if (decision.should_disable_sleep_mode && g_sleep_mode_enabled)
                    {
                        g_sleep_mode_enabled = false;
                        plan.do_disable_sleep_mode = true;
                        plan.device = g_device;
                        plan.set_sleep_mode = g_api.set_sleep_mode;
                    }
                }
            }
        }
        if (plan.active)
            execute_failure_plan(plan);
        return false;
    }

    ComPtr<IUnknown> old_device;
    bool keep_armed = false;
    {
        std::lock_guard lock(g_mutex);
        if (g_armed.load(std::memory_order_relaxed) && !g_exiting.load(std::memory_order_relaxed))
        {
            old_device.Attach(g_device.Detach());
            g_device = next; // 新设备成功后才替换，旧引用不提前释放且在锁外析构
            g_bound_swapchain.store(swapchain, std::memory_order_release);
            g_rebind_needed.store(false, std::memory_order_release);
            if (g_sleep_mode_enabled && old_device.Get() != next.Get())
            {
                g_sleep_reapply_pending = true;
                g_sleep_mode_dirty.store(true, std::memory_order_release);
            }
            g_render_submit_pending.store(false, std::memory_order_release);
            g_pcl_ping_pending.store(false, std::memory_order_release);
            g_present_thread_id.store(GetCurrentThreadId(), std::memory_order_release);
            (void)frame_reset_binding(g_frame);
            keep_armed = true;
        }
    }
    if (keep_armed)
    {
        // 2027-01-01（PCL Stats 重绑恢复）：设备重绑成功后锁外重新注册 WndProc observer；
        // 仅当 ETW 已激活且未退让/未退出（停止期 observer 可能已被条件清理）。
        const std::uint32_t ping_msg = g_pcl_ping_msg.load(std::memory_order_acquire);
        const PclPingObserverSetterFn setter =
            g_pcl_observer_setter.load(std::memory_order_acquire);
        if (g_pcl_etw_active.load(std::memory_order_acquire) &&
            is_valid_pcl_ping_message(ping_msg) &&
            !g_yielded.load(std::memory_order_acquire) &&
            !g_exiting.load(std::memory_order_acquire) &&
            setter != nullptr)
            setter(ping_msg, &on_pcl_ping_message);
    }
    return keep_armed;
}

bool emit_markers_locked(const FrameActions &actions, int &failure_rc, unsigned long &failure_crash,
                         bool emit_ping_before_present, PclPingLog *ping_log) noexcept
{
    if (g_api.set_latency_marker == nullptr || !g_device)
        return false;
    for (std::size_t i = 0; i < actions.marker_count; ++i)
    {
        const LatencyMarker marker = actions.markers[i];
        // 2027-01-01（PCL Stats 接入）：PC_LATENCY_PING(8) 严格插在 0 之后、PresentStart(4) 之前。
        if (emit_ping_before_present && marker == LatencyMarker::PresentStart &&
            ping_log != nullptr)
            emit_pending_pcl_ping_locked(actions.frame_id, ping_log);
        LatencyMarkerParams params {};
        params.version = kLatencyMarkerParamsVersion;
        params.frameID = actions.frame_id;
        params.markerType = static_cast<std::uint32_t>(marker);
        unsigned long crash = 0;
        const int rc = se_d3d_set_latency_marker(
            g_api.set_latency_marker, g_device.Get(), &params, &crash);
        if (rc != 0 || crash != 0)
        {
            failure_rc = rc;
            failure_crash = crash;
            return true;
        }
        emit_pcl_stats_event_locked(marker, actions.frame_id);
    }
    return false;
}

// 必须在已持有 g_mutex 时调用：先置 g_armed=false/g_disabled=true，再由调用方解锁后执行 plan。
void latch_disable_locked(FailurePlan &plan, const char *reason, int rc, unsigned long crash)
{
    const LatchDecision decision = latch_disable(g_latch);
    g_armed.store(false, std::memory_order_release);
    g_sleep_mode_dirty.store(false, std::memory_order_release);
    g_applied_boost.store(false, std::memory_order_release);
    g_sleep_reapply_pending = false;
    g_render_submit_pending.store(false, std::memory_order_release);
    g_present_thread_id.store(0, std::memory_order_release);
    if (decision.newly_disabled)
        g_disabled.store(true, std::memory_order_release);
    if (!decision.newly_disabled)
        return;
    plan.active = true;
    plan.reason = reason;
    plan.rc = rc;
    plan.crash = crash;
    if (decision.should_disable_sleep_mode && g_sleep_mode_enabled)
    {
        g_sleep_mode_enabled = false;
        plan.do_disable_sleep_mode = true;
        plan.device = g_device;
        plan.set_sleep_mode = g_api.set_sleep_mode;
    }
}

} // namespace

void set_mode(Mode mode) noexcept
{
    g_mode.store(static_cast<int>(mode), std::memory_order_release);
}

bool requested() noexcept
{
    return g_mode.load(std::memory_order_acquire) != static_cast<int>(Mode::Off);
}

bool is_armed() noexcept
{
    return g_armed.load(std::memory_order_acquire) &&
           !g_yielded.load(std::memory_order_acquire) &&
           !g_disabled.load(std::memory_order_acquire) &&
           !g_exiting.load(std::memory_order_acquire);
}

bool is_boost_active() noexcept
{
    return is_armed() && g_applied_boost.load(std::memory_order_acquire);
}

bool set_boost_live(bool boost) noexcept
{
    if (!is_armed())
        return false;
    const Mode target_mode = boost ? Mode::Boost : Mode::On;
    const int target = static_cast<int>(target_mode);
    int cur = g_mode.load(std::memory_order_acquire);
    for (;;)
    {
        if (!can_hot_switch_boost(static_cast<Mode>(cur), target_mode))
            return false;
        if (cur == target)
            return true;
        if (g_mode.compare_exchange_weak(cur, target, std::memory_order_acq_rel,
                                         std::memory_order_acquire))
        {
            g_sleep_mode_dirty.store(true, std::memory_order_release);
            return true;
        }
    }
}

void set_conflict_probe(ConflictProbeFn probe) noexcept
{
    g_conflict_probe.store(probe, std::memory_order_release);
}

void set_pcl_ping_observer_setter(PclPingObserverSetterFn setter) noexcept
{
    g_pcl_observer_setter.store(setter, std::memory_order_release);
}

void on_pcl_ping_message() noexcept
{
    // 2027-01-01（PCL Stats 接入）：WndProc 无锁回调，零锁、零日志、零 API 调用；
    // 仅在已武装且未退让/未禁用/未退出时登记待发 PC_LATENCY_PING。
    if (!g_armed.load(std::memory_order_acquire) ||
        g_disabled.load(std::memory_order_acquire) ||
        g_yielded.load(std::memory_order_acquire) ||
        g_exiting.load(std::memory_order_acquire))
        return;
    g_pcl_ping_pending.store(true, std::memory_order_release);
    g_pcl_ping_rx_count.fetch_add(1u, std::memory_order_relaxed);
}

// 2026-12-20（Stage B，SDS §3.3）：DLSS-G 激活接管后让 NgxReflex 自动退让。
// 幂等：仅首次打 yield 日志；若竞态中已 armed 且未退出，按 FailurePlan 模式锁外关闭驱动 sleep mode。
void set_yielded() noexcept
{
    if (!g_yielded.exchange(true, std::memory_order_acq_rel))
    {
        const bool armed_now = g_armed.load(std::memory_order_acquire);
        LOG_INFO(blog::cat::upscale,
                 std::string("ngx_reflex yield reason=ngx_dlssg armed=") +
                     (armed_now ? "1" : "0"));
    }

    FailurePlan plan {};
    {
        std::lock_guard lock(g_mutex);
        g_sleep_mode_dirty.store(false, std::memory_order_release);
        g_applied_boost.store(false, std::memory_order_release);
        g_sleep_reapply_pending = false;
        g_render_submit_pending.store(false, std::memory_order_release);
        g_present_thread_id.store(0, std::memory_order_release);
        if (g_armed.load(std::memory_order_relaxed) &&
            !g_exiting.load(std::memory_order_relaxed))
        {
            g_armed.store(false, std::memory_order_release);
            g_disabled.store(true, std::memory_order_release);
            plan.active = true;
            plan.reason = "ngx_dlssg";
            if (g_sleep_mode_enabled)
            {
                g_sleep_mode_enabled = false;
                plan.do_disable_sleep_mode = true;
                plan.device = g_device;
                plan.set_sleep_mode = g_api.set_sleep_mode;
            }
        }
    }
    if (plan.active)
        execute_failure_plan(plan);
    // 2027-01-01（PCL Stats 接入）：退让给 DLSS-G 后停自身 ETW/ping 线程并条件清理 observer（幂等）。
    stop_pcl_stats();
}

void on_render_submit_start() noexcept
{
    // 热路径快出口：无待发起点时仅 1 次 atomic acquire 读，无锁无 COM。
    if (!g_render_submit_pending.load(std::memory_order_acquire))
        return;
    // 跨线程过滤：绝不清零 pending，避免非 Present/Render 线程吞掉本帧首绑定标记。
    const DWORD ptid = g_present_thread_id.load(std::memory_order_acquire);
    if (ptid == 0 || GetCurrentThreadId() != ptid)
        return;
    // 锁外状态守卫：绝不清零 pending，统一在持有 g_mutex 复查后处理。
    if (g_yielded.load(std::memory_order_acquire) ||
        !g_armed.load(std::memory_order_acquire) ||
        g_rebind_needed.load(std::memory_order_acquire))
        return;

    FailurePlan plan {};
    PclPingLog ping_log {};
    {
        std::lock_guard lock(g_mutex);
        if (!g_armed.load(std::memory_order_relaxed) ||
            g_exiting.load(std::memory_order_relaxed) ||
            g_yielded.load(std::memory_order_relaxed) ||
            g_rebind_needed.load(std::memory_order_relaxed))
            return;
        g_render_submit_pending.store(false, std::memory_order_release);
        const FrameActions actions = frame_render_submit_start(g_frame);
        if (actions.marker_count > 0)
        {
            int rc = 0;
            unsigned long crash = 0;
            if (emit_markers_locked(actions, rc, crash, false, nullptr))
            {
                const char *reason = crash != 0 ? "set_latency_marker_crash"
                                                : "set_latency_marker_failed";
                latch_disable_locked(plan, reason, rc, crash);
            }
            else
            {
                // 2027-01-01（PCL Stats 接入）：仅在成功分支消费 pending（0 之后、4 之前）。
                emit_pending_pcl_ping_locked(actions.frame_id, &ping_log);
            }
        }
    }
    log_pcl_ping(ping_log);
    if (plan.active)
        execute_failure_plan(plan);
}

void on_upscale_submit() noexcept
{
    on_render_submit_start();
}

void on_resize(void *swapchain) noexcept
{
    (void)swapchain;
    if (!requested())
        return;
    if (g_exiting.load(std::memory_order_acquire))
        return;
    g_rebind_needed.store(true, std::memory_order_release);
    g_render_submit_pending.store(false, std::memory_order_release);
    g_pcl_ping_pending.store(false, std::memory_order_release);
    if (!g_armed.load(std::memory_order_acquire))
        return;
    std::lock_guard lock(g_mutex);
    g_render_submit_pending.store(false, std::memory_order_release);
    g_pcl_ping_pending.store(false, std::memory_order_release);
    if (g_armed.load(std::memory_order_relaxed))
        (void)frame_reset_binding(g_frame);
}

void on_present_pre(void *swapchain, void *explicit_device) noexcept
{
    if (g_yielded.load(std::memory_order_acquire))
        return;
    if (!requested())
        return;
    if (swapchain == nullptr && explicit_device == nullptr)
        return;
    if (g_exiting.load(std::memory_order_acquire))
        return;
    if (!g_armed.load(std::memory_order_acquire))
    {
        if (g_disabled.load(std::memory_order_acquire) ||
            g_yielded.load(std::memory_order_acquire))
            return;
        if (!try_arm(swapchain, explicit_device))
            return;
    }
    if (g_rebind_needed.load(std::memory_order_acquire) ||
        g_bound_swapchain.load(std::memory_order_acquire) != swapchain)
    {
        if (!rebind_device(swapchain, explicit_device))
            return;
    }

    // 2026-12-25（Reflex Boost 热切）：未热切时仅 1 次 acquire 读；
    // 锁外调用 SetSleepMode，失败回滚 g_mode 且不锁存 disabled。
    if (g_sleep_mode_dirty.load(std::memory_order_acquire) &&
        g_sleep_mode_dirty.exchange(false, std::memory_order_acq_rel))
    {
        ComPtr<IUnknown> dev;
        PFN_NvAPI_D3D_SetSleepMode set_fn = nullptr;
        Mode mode_val = Mode::Off;
        bool applied = false;
        bool need_apply = false;
        {
            std::lock_guard lock(g_mutex);
            if (g_armed.load(std::memory_order_relaxed) &&
                !g_exiting.load(std::memory_order_relaxed) &&
                !g_yielded.load(std::memory_order_relaxed) &&
                g_device && g_api.set_sleep_mode != nullptr)
            {
                mode_val = static_cast<Mode>(g_mode.load(std::memory_order_acquire));
                applied = g_applied_boost.load(std::memory_order_acquire);
                const bool reapply = g_sleep_reapply_pending;
                g_sleep_reapply_pending = false;
                if (mode_val == Mode::On || mode_val == Mode::Boost)
                {
                    const bool want_boost = (mode_val == Mode::Boost);
                    if (want_boost != applied || reapply)
                    {
                        dev = g_device;
                        set_fn = g_api.set_sleep_mode;
                        need_apply = true;
                    }
                }
            }
        }
        if (need_apply && dev && set_fn != nullptr)
        {
            const bool want_boost = (mode_val == Mode::Boost);
            SleepModeParams params {};
            params.version = kSleepModeParamsVersion;
            params.bLowLatencyMode = 1;
            params.bLowLatencyBoost = want_boost ? 1 : 0;
            params.minimumIntervalUs = 0;
            params.bUseMarkersToOptimize = 1;
            unsigned long crash = 0;
            const int rc = se_d3d_set_sleep_mode(set_fn, dev.Get(), &params, &crash);
            if (rc == 0 && crash == 0)
            {
                bool committed = false;
                {
                    std::lock_guard lock(g_mutex);
                    if (!g_exiting.load(std::memory_order_relaxed) &&
                        !g_yielded.load(std::memory_order_relaxed) &&
                        g_armed.load(std::memory_order_relaxed) &&
                        g_device.Get() == dev.Get())
                    {
                        g_applied_boost.store(want_boost, std::memory_order_release);
                        committed = true;
                    }
                }
                if (committed)
                {
                    LOG_INFO(blog::cat::upscale,
                             std::string("ngx_reflex live_mode mode=") +
                                 (want_boost ? "boost" : "on") + " rc=0");
                }
            }
            else
            {
                int expected_mode = static_cast<int>(mode_val);
                const int rollback_mode = static_cast<int>(applied ? Mode::Boost : Mode::On);
                (void)g_mode.compare_exchange_strong(expected_mode, rollback_mode,
                                                     std::memory_order_acq_rel,
                                                     std::memory_order_acquire);
                static std::atomic<std::uint32_t> s_live_mode_warn_count { 0 };
                const std::uint32_t n =
                    s_live_mode_warn_count.fetch_add(1u, std::memory_order_relaxed) + 1u;
                if (n <= 4u || (n & 255u) == 0u)
                {
                    std::string detail = "ngx_reflex live_mode failed rc=" + std::to_string(rc);
                    if (crash != 0)
                        detail += " ex=" + hex32(crash);
                    LOG_WARN(blog::cat::upscale, detail);
                }
            }
        }
    }

    FailurePlan plan {};
    PclPingLog ping_log {};
    {
        std::lock_guard lock(g_mutex);
        if (!g_armed.load(std::memory_order_relaxed) ||
            g_exiting.load(std::memory_order_relaxed) ||
            g_yielded.load(std::memory_order_relaxed))
            return;
        // 2026-12-25（复核 MINOR-1）：确认已武装且未退出/未退让后再写入 Present/Render 线程 ID。
        g_present_thread_id.store(GetCurrentThreadId(), std::memory_order_release);
        const FrameActions actions = frame_present_pre(g_frame);
        g_render_submit_pending.store(false, std::memory_order_release);
        if (actions.marker_count > 0)
        {
            int rc = 0;
            unsigned long crash = 0;
            if (emit_markers_locked(actions, rc, crash,
                                    /*emit_ping_before_present=*/true, &ping_log))
            {
                const char *reason = crash != 0 ? "set_latency_marker_crash"
                                                : "set_latency_marker_failed";
                latch_disable_locked(plan, reason, rc, crash);
            }
        }
    }
    log_pcl_ping(ping_log);
    if (plan.active)
        execute_failure_plan(plan);
}

void on_present_post(void *swapchain, std::int32_t present_hr) noexcept
{
    (void)swapchain;
    if (g_yielded.load(std::memory_order_acquire))
        return;
    if (!g_armed.load(std::memory_order_acquire))
        return;
    FailurePlan failure {};
    bool should_sleep = false;
    PFN_NvAPI_D3D_Sleep sleep_fn = nullptr;
    ComPtr<IUnknown> sleep_device;
    {
        std::lock_guard lock(g_mutex);
        if (!g_armed.load(std::memory_order_relaxed) ||
            g_exiting.load(std::memory_order_relaxed) ||
            g_yielded.load(std::memory_order_relaxed))
            return;
        // 2026-12-25（复核 MINOR-1）：确认已武装且未退出/未退让后再写入 Present/Render 线程 ID。
        g_present_thread_id.store(GetCurrentThreadId(), std::memory_order_release);
        const FrameActions actions = frame_present_post(g_frame, present_hr);
        if (actions.marker_count > 0)
        {
            int rc = 0;
            unsigned long crash = 0;
            if (emit_markers_locked(actions, rc, crash, false, nullptr))
            {
                const char *reason = crash != 0 ? "set_latency_marker_crash"
                                                : "set_latency_marker_failed";
                latch_disable_locked(failure, reason, rc, crash);
            }
            else if (actions.should_sleep && g_api.sleep != nullptr)
            {
                should_sleep = true;
                sleep_fn = g_api.sleep;
                sleep_device = g_device; // 局部强引用保证锁外 Sleep 期间设备有效
            }
            else if (!g_rebind_needed.load(std::memory_order_relaxed))
            {
                // 失败 Present 未 Sleep 且未等待重绑：由下一帧首 RT 绑定补发 [0,1,2]。
                g_render_submit_pending.store(true, std::memory_order_release);
            }
        }
    }
    if (failure.active)
    {
        execute_failure_plan(failure);
        return;
    }
    if (!should_sleep || !sleep_device || sleep_fn == nullptr)
        return;

    // NvAPI_D3D_Sleep 必须在状态锁外调用（可能阻塞至 GPU 帧边界）。
    unsigned long sleep_crash = 0;
    const int sleep_rc = se_d3d_sleep(sleep_fn, sleep_device.Get(), &sleep_crash);
    if (sleep_rc == 0 && sleep_crash == 0)
    {
        FailurePlan sim_failure {};
        PclPingLog ping_log {};
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
        PFN_NvAPI_D3D_GetLatency get_latency_fn = nullptr;
#endif
        {
            std::lock_guard lock(g_mutex);
            if (!g_armed.load(std::memory_order_relaxed) ||
                g_exiting.load(std::memory_order_relaxed) ||
                g_yielded.load(std::memory_order_relaxed) ||
                g_rebind_needed.load(std::memory_order_relaxed))
                return;
            (void)latch_on_sleep_success(g_latch);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
            get_latency_fn = g_api.get_latency;
#endif
            const FrameActions sim_actions = frame_sim_start_after_sleep(g_frame);
            if (sim_actions.marker_count > 0)
            {
                int rc = 0;
                unsigned long crash = 0;
                if (emit_markers_locked(sim_actions, rc, crash, false, nullptr))
                {
                    const char *reason = crash != 0 ? "set_latency_marker_crash"
                                                    : "set_latency_marker_failed";
                    latch_disable_locked(sim_failure, reason, rc, crash);
                }
                else
                {
                    // 2027-01-01（PCL Stats 接入）：仅在 Sleep 后 SimulationStart(0) 成功分支消费 pending，
                    // 严格限定在 marker_count > 0 且 emit 成功内，避免 4 后误发 8。
                    emit_pending_pcl_ping_locked(sim_actions.frame_id, &ping_log);
                    g_render_submit_pending.store(true, std::memory_order_release);
                }
            }
        }
        log_pcl_ping(ping_log);
        if (sim_failure.active)
        {
            execute_failure_plan(sim_failure);
            return;
        }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
        // 2026-12-25（NGX Reflex Phase 2）：诊断遥测在 g_mutex 外执行，每 256 次 Sleep 采样一次；
        // 不检查输出 version（驱动成功也会清零），失败仅限频 WARN，绝不锁存 Reflex disabled。
        if (get_latency_fn != nullptr && sleep_device)
        {
            const std::uint32_t n =
                g_diag_sleep_count.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if ((n & 255u) == 0u)
            {
                int lat_rc = 0;
                unsigned long lat_crash = 0;
                LatencySummary summary {};
                {
                    std::lock_guard diag_lock(g_diag_latency_mutex);
                    std::memset(&g_diag_latency_buf, 0, sizeof(g_diag_latency_buf));
                    g_diag_latency_buf.version = kLatencyResultParamsVersion;
                    lat_rc = se_d3d_get_latency(
                        get_latency_fn, sleep_device.Get(), &g_diag_latency_buf, &lat_crash);
                    if (lat_rc == 0 && lat_crash == 0)
                        summary = summarize_latency_report(g_diag_latency_buf);
                }
                if (lat_rc == 0 && lat_crash == 0)
                {
                    LOG_INFO(blog::cat::upscale,
                             "ngx_reflex latency_stats valid=" + std::to_string(summary.valid_count) +
                                 " pcl_n=" + std::to_string(summary.pcl_count) +
                                 " fid=" + std::to_string(summary.latest_frame_id) +
                                 " sim_us=" + std::to_string(summary.sim_us) +
                                 " submit_us=" + std::to_string(summary.submit_us) +
                                 " present_us=" + std::to_string(summary.present_us) +
                                 " drv_us=" + std::to_string(summary.drv_us) +
                                 " osq_us=" + std::to_string(summary.osq_us) +
                                 " gpu_us=" + std::to_string(summary.gpu_us) +
                                 " gpu_active_us=" + std::to_string(summary.gpu_active_us) +
                                 " gpu_frame_us=" + std::to_string(summary.gpu_frame_us) +
                                 " pcl_us=" + std::to_string(summary.pcl_us));
                }
                else if (g_diag_latency_warn_count.fetch_add(1u, std::memory_order_relaxed) < 4u)
                {
                    std::string detail =
                        "ngx_reflex get_latency failed rc=" + std::to_string(lat_rc);
                    if (lat_crash != 0)
                        detail += " ex=" + hex32(lat_crash);
                    LOG_WARN(blog::cat::upscale, detail);
                }
            }
        }
#endif
        return;
    }

    FailurePlan sleep_failure {};
    {
        std::lock_guard lock(g_mutex);
        if (!g_armed.load(std::memory_order_relaxed) ||
            g_exiting.load(std::memory_order_relaxed) ||
            g_yielded.load(std::memory_order_relaxed) ||
            g_rebind_needed.load(std::memory_order_relaxed) ||
            g_latch.disabled)
            return;
        const LatchDecision decision = latch_on_sleep_failure(g_latch);
        if (decision.newly_disabled)
        {
            g_armed.store(false, std::memory_order_release);
            g_disabled.store(true, std::memory_order_release);
            g_sleep_mode_dirty.store(false, std::memory_order_release);
            g_applied_boost.store(false, std::memory_order_release);
            g_sleep_reapply_pending = false;
            g_render_submit_pending.store(false, std::memory_order_release);
            g_present_thread_id.store(0, std::memory_order_release);
            sleep_failure.active = true;
            sleep_failure.reason = "sleep_failed_threshold";
            sleep_failure.rc = sleep_rc;
            sleep_failure.crash = sleep_crash;
            if (decision.should_disable_sleep_mode && g_sleep_mode_enabled)
            {
                g_sleep_mode_enabled = false;
                sleep_failure.do_disable_sleep_mode = true;
                sleep_failure.device = g_device;
                sleep_failure.set_sleep_mode = g_api.set_sleep_mode;
            }
        }
        else
        {
            // Sleep 失败且未达阈值：不发 SIMULATION_START，交由下一帧首 RT 绑定补发 [0,1,2]。
            g_render_submit_pending.store(true, std::memory_order_release);
        }
    }
    if (sleep_failure.active)
        execute_failure_plan(sleep_failure);
}

void pre_exit_shutdown() noexcept
{
    // 2027-01-01（PCL Stats 接入）：供 hooked_exit_process 在非 loader-lock 下调用，
    // 置退出标志后优雅停 ping 线程并注销 ETW；幂等，未武装/非 N 卡/未启动时空转。
    g_exiting.store(true, std::memory_order_seq_cst);
    g_armed.store(false, std::memory_order_release);
    stop_pcl_stats();
}

void detach_on_process_exit() noexcept
{
    // 2027-01-01（MAJOR-3）：g_exiting 必须 seq_cst，与 start_pcl_stats 的
    // g_pcl_quit_event_atomic seq_cst 存储/加载组成 Dekker 握手。
    g_exiting.store(true, std::memory_order_seq_cst);
    g_armed.store(false, std::memory_order_release);
    g_sleep_mode_dirty.store(false, std::memory_order_release);
    g_applied_boost.store(false, std::memory_order_release);
    g_render_submit_pending.store(false, std::memory_order_release);
    g_present_thread_id.store(0, std::memory_order_release);
    pcl_stats_detach_atomic();
    (void)g_device.Detach();
}

void shutdown() noexcept
{
    g_exiting.store(true, std::memory_order_seq_cst);
    g_armed.store(false, std::memory_order_release);
    g_sleep_mode_dirty.store(false, std::memory_order_release);
    g_applied_boost.store(false, std::memory_order_release);
    g_render_submit_pending.store(false, std::memory_order_release);
    g_present_thread_id.store(0, std::memory_order_release);
    pcl_stats_detach_atomic();
    (void)g_device.Detach();
}

} // namespace ngx_reflex
