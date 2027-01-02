// XeFgSwapChain.cpp —— 原生内置 XeFG 三队列解耦交换链代理与 GPU 锚定帧节拍调度器实现。
// 零 C++ 异常依赖（兼容无 /EHsc Release），无独立日志文件（全部统一写入 Dx11FsrBridge.log）。

#include "XeFgSwapChain.h"
#include "XeFgFourPace.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <immintrin.h>
#include <new>
#include <process.h>

namespace xefg_native
{

namespace
{

inline DXGI_FORMAT strip_srgb(DXGI_FORMAT fmt) noexcept
{
    switch (fmt)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return fmt;
    }
}

inline D3D12_RESOURCE_BARRIER make_transition(
    ID3D12Resource *res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept
{
    D3D12_RESOURCE_BARRIER b {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

inline bool formats_compatible(DXGI_FORMAT a, DXGI_FORMAT b) noexcept
{
    return strip_srgb(a) == strip_srgb(b);
}

inline bool is_depth_stencil_format(DXGI_FORMAT fmt) noexcept
{
    return fmt == DXGI_FORMAT_D32_FLOAT ||
           fmt == DXGI_FORMAT_D24_UNORM_S8_UINT ||
           fmt == DXGI_FORMAT_D16_UNORM ||
           fmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
}

inline bool is_dual_plane_depth_format(DXGI_FORMAT fmt) noexcept
{
    return fmt == DXGI_FORMAT_D24_UNORM_S8_UINT ||
           fmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
           fmt == DXGI_FORMAT_R24G8_TYPELESS ||
           fmt == DXGI_FORMAT_R32G8X24_TYPELESS;
}

__declspec(noinline) NgxResult ngx_evaluate_feature_safe(
    PFN_NgxD3D12EvaluateFeature fn,
    ID3D12GraphicsCommandList *cl,
    NgxHandle *handle,
    NgxParameter *params,
    bool *faulted) noexcept
{
    __try
    {
        return fn(cl, handle, params, nullptr);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (faulted)
            *faulted = true;
        return kNgxResultFail;
    }
}

__declspec(noinline) NgxResult ngx_create_feature_safe(
    PFN_NgxD3D12CreateFeature fn,
    ID3D12GraphicsCommandList *cl,
    NgxFeature feat,
    NgxParameter *params,
    NgxHandle **out_handle,
    bool *faulted) noexcept
{
    __try
    {
        return fn(cl, feat, params, out_handle);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (faulted)
            *faulted = true;
        return kNgxResultFail;
    }
}

__declspec(noinline) void ngx_release_feature_safe(
    PFN_NgxD3D12ReleaseFeature fn,
    NgxHandle *handle) noexcept
{
    __try
    {
        fn(handle);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}

__declspec(noinline) void ngx_shutdown1_safe_sc(
    PFN_NgxD3D12Shutdown1 fn,
    ID3D12Device *device) noexcept
{
    __try
    {
        fn(device);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}

inline bool is_compute_legal_state(std::uint32_t state) noexcept
{
    if (state == UINT_MAX || state == D3D12_RESOURCE_STATE_COMMON)
        return true;
    constexpr std::uint32_t kComputeAllowed =
        D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
        D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT |
        D3D12_RESOURCE_STATE_COPY_DEST |
        D3D12_RESOURCE_STATE_COPY_SOURCE;
    return (state & ~kComputeAllowed) == 0u;
}

struct BarrierEntry
{
    ID3D12Resource *res;
    D3D12_RESOURCE_STATES orig_state;
};

inline void collect_unique_barriers(
    BarrierEntry *out, std::uint32_t &count, std::uint32_t cap,
    ID3D12Resource *res, std::uint32_t state) noexcept
{
    if (!res || count >= cap)
        return;
    if (state == UINT_MAX || state == D3D12_RESOURCE_STATE_COMMON)
        return;
    for (std::uint32_t i = 0; i < count; ++i)
    {
        if (out[i].res == res)
            return;
    }
    out[count++] = { res, static_cast<D3D12_RESOURCE_STATES>(state) };
}

double get_qpc_freq_us() noexcept
{
    static const double inv_freq_us = []() noexcept {
        LARGE_INTEGER f {};
        QueryPerformanceFrequency(&f);
        return (f.QuadPart > 0) ? (1000000.0 / static_cast<double>(f.QuadPart)) : 1.0;
    }();
    return inv_freq_us;
}

} // namespace

#define XEFG_LOG_ERR(fmt, ...)  do { if (m_shared) xefg_logf(m_shared->log_fn, 1, fmt, ##__VA_ARGS__); } while (0)
#define XEFG_LOG_WARN(fmt, ...) do { if (m_shared) xefg_logf(m_shared->log_fn, 2, fmt, ##__VA_ARGS__); } while (0)
#define XEFG_LOG_INFO(fmt, ...) do { if (m_shared) xefg_logf(m_shared->log_fn, 3, fmt, ##__VA_ARGS__); } while (0)
#define XEFG_LOG_DBG(fmt, ...)  do { if (m_shared) xefg_logf(m_shared->log_fn, 4, fmt, ##__VA_ARGS__); } while (0)

struct DeferredProxyCleanup
{
    DeferredProxyCleanup *next = nullptr;
    ID3D12Device *device = nullptr;
    ID3D12Fence *fences[3] {};
    std::uint64_t wait_vals[3] {};
    bool needs_signal[3] {};
    ID3D12CommandQueue *signal_queues[3] {}; // 非独立拥有引用，指向 queues[] 中已持有的对应队列
    HANDLE events[5] {};
    IDXGISwapChain4 *real_sc4 = nullptr;
    IDXGISwapChain3 *real_sc = nullptr;
    ID3D12CommandQueue *queues[3] {};
    NgxHandle *ngx_handle = nullptr;
    std::uint64_t ngx_epoch = 0u;
    static constexpr std::uint32_t kMaxResources = 64u;
    static constexpr std::uint32_t kMaxCmdObjs = 96u;
    ID3D12Resource *resources[kMaxResources] {};
    std::uint32_t resource_count = 0u;
    IUnknown *cmd_objs[kMaxCmdObjs] {};
    std::uint32_t cmd_obj_count = 0u;

    void add_resource(ID3D12Resource *&res) noexcept
    {
        if (res && resource_count < kMaxResources)
            resources[resource_count++] = res;
        res = nullptr;
    }

    void add_cmd_obj(IUnknown *obj) noexcept
    {
        if (obj && cmd_obj_count < kMaxCmdObjs)
            cmd_objs[cmd_obj_count++] = obj;
    }

    bool try_advance_and_is_ready() noexcept
    {
        if (device && FAILED(device->GetDeviceRemovedReason()))
            return true;
        // 阶段 1：对全部存在未追踪提交的队列并行尝试补发 Signal，避免前一条队列未完成推迟后续队列补发。
        bool any_untracked = false;
        for (int i = 0; i < 3; ++i)
        {
            if (!needs_signal[i])
                continue;
            if (!signal_queues[i] || !fences[i])
            {
                any_untracked = true;
                continue;
            }
            const std::uint64_t cur_v = fences[i]->GetCompletedValue();
            if (cur_v == UINT64_MAX)
                return true;
            const std::uint64_t next_v = std::max(wait_vals[i], cur_v) + 1u;
            if (SUCCEEDED(signal_queues[i]->Signal(fences[i], next_v)))
            {
                wait_vals[i] = next_v;
                needs_signal[i] = false;
            }
            else
            {
                any_untracked = true;
            }
        }
        if (any_untracked)
            return device && FAILED(device->GetDeviceRemovedReason());

        // 阶段 2：全部队列均已追踪，统一核查目标围栏是否完成。
        for (int i = 0; i < 3; ++i)
        {
            if (fences[i] && wait_vals[i] > 0u)
            {
                const std::uint64_t cv = fences[i]->GetCompletedValue();
                if (cv == UINT64_MAX)
                    return true;
                if (cv < wait_vals[i])
                    return false;
            }
        }
        return true;
    }

    void release_all(SharedNativeState *shared) noexcept
    {
        if (ngx_handle && shared)
        {
            std::lock_guard<std::mutex> nlk(shared->ngx_api_mtx);
            const std::uint64_t cur_epoch = shared->ngx_epoch.load(std::memory_order_acquire);
            if (ngx_epoch == cur_epoch &&
                shared->ngx.initialized &&
                shared->ngx.ReleaseFeature &&
                shared->ngx.module)
            {
                ngx_release_feature_safe(shared->ngx.ReleaseFeature, ngx_handle);
            }
            ngx_handle = nullptr;
        }
        for (std::uint32_t i = 0; i < cmd_obj_count; ++i)
        {
            if (cmd_objs[i]) { cmd_objs[i]->Release(); cmd_objs[i] = nullptr; }
        }
        cmd_obj_count = 0u;
        for (std::uint32_t i = 0; i < resource_count; ++i)
        {
            if (resources[i]) { resources[i]->Release(); resources[i] = nullptr; }
        }
        resource_count = 0u;
        for (int i = 0; i < 3; ++i)
        {
            if (fences[i]) { fences[i]->Release(); fences[i] = nullptr; }
            wait_vals[i] = 0u;
            needs_signal[i] = false;
            signal_queues[i] = nullptr;
        }
        for (int i = 0; i < 5; ++i)
        {
            if (events[i]) { CloseHandle(events[i]); events[i] = nullptr; }
        }
        if (real_sc4) { real_sc4->Release(); real_sc4 = nullptr; }
        if (real_sc) { real_sc->Release(); real_sc = nullptr; }
        for (int i = 0; i < 3; ++i)
        {
            if (queues[i]) { queues[i]->Release(); queues[i] = nullptr; }
        }
        if (device) { device->Release(); device = nullptr; }
    }
};

void reap_deferred_cleanups(SharedNativeState *shared, std::uint32_t wait_ms) noexcept
{
    if (!shared || shared->process_detaching.load(std::memory_order_acquire))
        return;
    if (shared->deferred_count.load(std::memory_order_acquire) == 0u &&
        !shared->has_pending_ngx_shutdown.load(std::memory_order_acquire))
        return;

    const ULONGLONG deadline = (wait_ms > 0u) ? (GetTickCount64() + wait_ms) : 0ull;
    while (true)
    {
        DeferredProxyCleanup *ready_list = nullptr;
        std::uint32_t remaining = 0u;
        {
            std::lock_guard<std::mutex> lk(shared->deferred_mtx);
            DeferredProxyCleanup **pp = &shared->deferred_head;
            while (*pp != nullptr)
            {
                DeferredProxyCleanup *cur = *pp;
                if (cur->try_advance_and_is_ready())
                {
                    *pp = cur->next;
                    cur->next = ready_list;
                    ready_list = cur;
                    shared->deferred_count.fetch_sub(1u, std::memory_order_acq_rel);
                }
                else
                {
                    ++remaining;
                    pp = &cur->next;
                }
            }
        }
        while (ready_list != nullptr)
        {
            DeferredProxyCleanup *next = ready_list->next;
            ready_list->release_all(shared);
            delete ready_list;
            ready_list = next;
            xefg_logf(shared->log_fn, 3, "xefg deferred swapchain resources reaped");
        }
        // 当所有延迟项均已完成释放（含旧代 ReleaseFeature）且无存活代理时，收尾被延后的旧代 NGX Shutdown1。
        // 保持 has_pending_ngx_shutdown=true 直至 ngx_api_mtx 内 Shutdown1 彻底完成且校验 epoch 匹配后再清零，
        // 杜绝并发 sl_set_d3d_device / sl_shutdown 提前越过守卫重置 API 或初始化新代导致跨代误关。
        if (remaining == 0u &&
            shared->has_pending_ngx_shutdown.load(std::memory_order_acquire) &&
            shared->live_proxy_count.load(std::memory_order_acquire) == 0u)
        {
            ID3D12Device *pending_dev = nullptr;
            std::uint64_t pending_epoch = 0u;
            {
                std::lock_guard<std::mutex> lk(shared->deferred_mtx);
                if (shared->deferred_head == nullptr &&
                    shared->pending_ngx_shutdown_device != nullptr &&
                    shared->live_proxy_count.load(std::memory_order_acquire) == 0u)
                {
                    pending_dev = shared->pending_ngx_shutdown_device;
                    pending_epoch = shared->pending_ngx_shutdown_epoch;
                    shared->pending_ngx_shutdown_device = nullptr;
                    shared->pending_ngx_shutdown_epoch = 0u;
                }
            }
            if (pending_dev)
            {
                {
                    std::lock_guard<std::mutex> nlk(shared->ngx_api_mtx);
                    if (shared->ngx_epoch.load(std::memory_order_acquire) == pending_epoch &&
                        shared->ngx.initialized && shared->ngx.Shutdown1 && shared->ngx.module)
                    {
                        ngx_shutdown1_safe_sc(shared->ngx.Shutdown1, pending_dev);
                        shared->ngx.initialized = false;
                        shared->ngx_epoch.fetch_add(1u, std::memory_order_acq_rel);
                    }
                }
                {
                    std::lock_guard<std::mutex> lk(shared->deferred_mtx);
                    if (shared->pending_ngx_shutdown_device == nullptr)
                        shared->has_pending_ngx_shutdown.store(false, std::memory_order_release);
                }
                pending_dev->Release();
                xefg_logf(shared->log_fn, 3, "xefg deferred old-gen NGX Shutdown1 completed");
            }
        }
        const bool still_pending =
            (remaining > 0u) || shared->has_pending_ngx_shutdown.load(std::memory_order_acquire);
        if (!still_pending || wait_ms == 0u || GetTickCount64() >= deadline ||
            shared->process_detaching.load(std::memory_order_acquire))
            break;
        Sleep(1);
    }
}

bool has_deferred_cleanups(const SharedNativeState *shared) noexcept
{
    return shared &&
           (shared->deferred_count.load(std::memory_order_acquire) > 0u ||
            shared->has_pending_ngx_shutdown.load(std::memory_order_acquire));
}

double XeFgSwapChainProxy::NowUs()
{
    LARGE_INTEGER c {};
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * get_qpc_freq_us();
}

bool XeFgSwapChainProxy::IsTrueBacklog() const noexcept
{
    const std::uint64_t next_fv = m_head_queued_gen0_fv.load(std::memory_order_acquire);
    if (next_fv == 0u || !m_eval_fence)
        return false;
    // 仅当下一包 gen[0] 已在 GPU 上真正完成时才视为真积压；
    // 避免下一帧还在 GPU 渲染时提前打断当前帧的均匀节拍。
    return m_eval_fence->GetCompletedValue() >= next_fv;
}

bool XeFgSwapChainProxy::PreciseSleepOrWake(double target_us, bool allow_backlog_abort)
{
    if (m_worker_stop_atomic.load(std::memory_order_relaxed) ||
        m_worker_drain_atomic.load(std::memory_order_acquire))
        return true;
    if (allow_backlog_abort && IsTrueBacklog())
        return true;

    HANDLE h_timer = m_pace_timer;

    while (true)
    {
        const double now = NowUs();
        const double rem = target_us - now;
        if (rem <= 0.0)
            return false;

        if (m_worker_stop_atomic.load(std::memory_order_relaxed) ||
            m_worker_drain_atomic.load(std::memory_order_acquire))
            return true;
        if (allow_backlog_abort && IsTrueBacklog())
            return true;

        if (rem > 350.0 && h_timer && m_pace_timer_high_res)
        {
            const double sleep_us = std::min(rem - 250.0, 1500.0);
            LARGE_INTEGER due {};
            due.QuadPart = -static_cast<LONGLONG>(sleep_us * 10.0);
            if (SetWaitableTimer(h_timer, &due, 0, nullptr, nullptr, FALSE))
            {
                if (m_pkt_wake_event)
                {
                    HANDLE handles[2] = { h_timer, m_pkt_wake_event };
                    const DWORD wr = WaitForMultipleObjects(2, handles, FALSE, 100);
                    if (wr == WAIT_OBJECT_0 + 1)
                    {
                        CancelWaitableTimer(h_timer);
                        return true;
                    }
                }
                else
                {
                    WaitForSingleObject(h_timer, 100);
                }
                continue;
            }
        }
        const double coarse_sleep_threshold_us = m_pace_timer_high_res ? 2000.0 : 16500.0;
        if (rem > coarse_sleep_threshold_us)
        {
            if (m_pkt_wake_event)
            {
                if (WaitForSingleObject(m_pkt_wake_event, 1) == WAIT_OBJECT_0)
                    return true;
            }
            else
            {
                Sleep(1);
            }
            continue;
        }
        break;
    }

    // 分频自旋：距目标 >120us 时让出时间片降低高倍率 CPU 占用，末段每 16 次 _mm_pause 测 QPC、
    // 每 256 次查一次跨 DLL GPU Fence，兼顾微秒级节拍精度与低单核开销。
    std::uint32_t spin_iter = 0u;
    while (true)
    {
        for (int k = 0; k < 16; ++k)
            _mm_pause();
        const double now_spin = NowUs();
        if (now_spin >= target_us)
            return false;
        if ((++spin_iter & 15u) == 0u)
        {
            if (m_worker_stop_atomic.load(std::memory_order_relaxed) ||
                m_worker_drain_atomic.load(std::memory_order_acquire))
                return true;
            if (allow_backlog_abort && IsTrueBacklog())
                return true;
            if ((target_us - now_spin) > 120.0)
                SwitchToThread();
        }
    }
}

XeFgSwapChainProxy::XeFgSwapChainProxy(
    SharedNativeState *shared,
    IDXGISwapChain3 *real_swapchain,
    ID3D12CommandQueue *cmd_queue,
    ID3D12CommandQueue *present_queue,
    std::uint32_t virtual_buffer_count,
    bool allow_tearing)
    : m_shared(shared)
    , m_real_swapchain(real_swapchain)
    , m_cmd_queue(cmd_queue)
    , m_present_queue(present_queue ? present_queue : cmd_queue)
    , m_dedicated_present_queue(present_queue != nullptr && present_queue != cmd_queue)
    , m_virtual_count(std::clamp(virtual_buffer_count, 2u, kMaxVirtualBuffers))
    , m_allow_tearing(allow_tearing)
{
    if (m_real_swapchain)
    {
        m_real_swapchain->AddRef();
        m_real_swapchain->QueryInterface(IID_PPV_ARGS(&m_real_swapchain4));
        m_real_swapchain->GetDesc1(&m_desc);
        (void)m_real_swapchain->GetHwnd(&m_hwnd);
        m_width = m_desc.Width;
        m_height = m_desc.Height;
        m_format = strip_srgb(m_desc.Format);
        BOOL init_fs = FALSE;
        if (SUCCEEDED(m_real_swapchain->GetFullscreenState(&init_fs, nullptr)))
            m_is_fullscreen.store(init_fs != FALSE, std::memory_order_release);
    }
    if (m_cmd_queue)
    {
        m_cmd_queue->AddRef();
        m_cmd_queue->GetDevice(IID_PPV_ARGS(&m_device));
    }
    if (m_present_queue)
        m_present_queue->AddRef();
    if (!m_device && m_shared && m_shared->device)
    {
        m_device = m_shared->device;
        m_device->AddRef();
    }
    if (m_shared)
    {
        m_shared->live_proxy_count.fetch_add(1u, std::memory_order_acq_rel);
        std::lock_guard<std::mutex> lk(m_shared->state_mtx);
        m_shared->active_swapchain = this;
    }
    XEFG_LOG_INFO("xefg swapchain_proxy created %ux%u fmt=%u virtual_bufs=%u real_bufs=%u tearing=%d dedicated_pqueue=%d",
                  m_width, m_height, static_cast<std::uint32_t>(m_format),
                  m_virtual_count, m_desc.BufferCount,
                  m_allow_tearing ? 1 : 0, m_dedicated_present_queue ? 1 : 0);
}

XeFgSwapChainProxy::~XeFgSwapChainProxy()
{
    m_shutting_down_proxy.store(true, std::memory_order_release);
    const bool detaching = m_shared && m_shared->process_detaching.load(std::memory_order_acquire);

    // 析构入口先归零外部输入围栏值并摘除全局指针；
    // inputs_fence_refs 保持 AddRef 由 sl_shutdown()/设备重建统一释放，杜绝 D3D12SwapChainProxy 并发 QI UAF。
    if (m_shared)
    {
        m_shared->last_inputs_fence_value.store(0u, std::memory_order_release);
        if (!detaching)
        {
            if (m_shared->unregister_proxy_fn)
                m_shared->unregister_proxy_fn(static_cast<IDXGISwapChain4 *>(this));
            std::lock_guard<std::mutex> lk(m_shared->state_mtx);
            if (m_shared->active_swapchain == this)
                m_shared->active_swapchain = nullptr;
        }
    }

    // Loader-Lock（DLL_PROCESS_DETACH）期间禁止阻塞 wait/join/WaitGpuIdle 或释放外部 COM 对象。
    if (detaching)
    {
        m_worker_stop_atomic.store(true, std::memory_order_release);
        m_worker_drain_atomic.store(true, std::memory_order_release);
        if (m_pkt_wake_event)
            SetEvent(m_pkt_wake_event);
        if (m_soft_ll_wake_event)
            SetEvent(m_soft_ll_wake_event);
        if (m_shared)
            m_shared->live_proxy_count.fetch_sub(1u, std::memory_order_acq_rel);
        return;
    }

    // 此时 m_alive_count 已归零（后台线程已彻底退出 PresentThreadMain 并置 m_worker_running = false）。
    // 若由 worker 线程自身触发 delete this，先关闭并清零自身线程句柄，确保随后 ShutdownAndDrain() 中
    // StopPresentThread() 见到 !m_worker_running && !m_worker_handle 返回 true，正常执行 WaitGpuIdle()。
    if (m_worker_handle && m_worker_thread_id != 0u && GetCurrentThreadId() == m_worker_thread_id)
    {
        CloseHandle(m_worker_handle);
        m_worker_handle = nullptr;
        m_worker_thread_id = 0u;
    }
    const DrainOutcome outcome = DrainAndStopDetailed(true);
    const bool process_exiting = m_shared && m_shared->process_exiting.load(std::memory_order_acquire);
    const bool can_release_now = outcome.worker_stopped && (outcome.gpu_idle || outcome.device_removed);
    if (!can_release_now)
    {
        if (m_pace_timer) { CancelWaitableTimer(m_pace_timer); CloseHandle(m_pace_timer); m_pace_timer = nullptr; }
        if (m_soft_ll_timer) { CancelWaitableTimer(m_soft_ll_timer); CloseHandle(m_soft_ll_timer); m_soft_ll_timer = nullptr; }
        if (m_pkt_wake_event) { CloseHandle(m_pkt_wake_event); m_pkt_wake_event = nullptr; }
        if (m_soft_ll_wake_event) { CloseHandle(m_soft_ll_wake_event); m_soft_ll_wake_event = nullptr; }

        // 进程内非设备移除场景下的暂时排空超时：后台线程已停但 GPU 仍在飞时，
        // 将 D3D12 资源与真实翻转交换链移交延迟回收队列，待围栏完成或设备移除后回收（避免永久占锁同 HWND）。
        if (outcome.worker_stopped && !process_exiting && m_shared)
        {
            static_assert(
                DeferredProxyCleanup::kMaxResources >=
                    kEvalSlotCount * (3u + 3u + kMaxGeneratedFrames) + kMaxVirtualBuffers * 2u,
                "DeferredProxyCleanup::resources capacity insufficient");
            static_assert(
                DeferredProxyCleanup::kMaxCmdObjs >=
                    kEvalSlotCount * (kMaxGeneratedFrames * 2u) + (kPresentCmdCount + kBridgeCmdCount) * 2u,
                "DeferredProxyCleanup::cmd_objs capacity insufficient");
            auto *bundle = new (std::nothrow) DeferredProxyCleanup();
            if (bundle)
            {
                std::lock_guard<std::mutex> elk(m_eval_mtx);
                bundle->ngx_handle = m_ngx_handle;
                bundle->ngx_epoch = m_ngx_handle_epoch;
                m_ngx_handle = nullptr;
                m_ngx_handle_epoch = 0u;
                for (std::uint32_t s = 0; s < kEvalSlotCount; ++s)
                {
                    for (std::uint32_t k = 0; k < 3u; ++k)
                        bundle->add_resource(m_slots[s].retained_inputs[k]);
                    bundle->add_resource(m_slots[s].input_depth);
                    bundle->add_resource(m_slots[s].input_mvecs);
                    bundle->add_resource(m_slots[s].input_hudless);
                    for (std::uint32_t i = 0; i < kMaxGeneratedFrames; ++i)
                    {
                        bundle->add_resource(m_slots[s].interp_out[i]);
                        bundle->add_cmd_obj(m_slots[s].list[i]);
                        m_slots[s].list[i] = nullptr;
                        bundle->add_cmd_obj(m_slots[s].alloc[i]);
                        m_slots[s].alloc[i] = nullptr;
                    }
                }
                m_virtual_initialized = false;
                for (std::uint32_t i = 0; i < kMaxVirtualBuffers; ++i)
                {
                    bundle->add_resource(m_virtual_bb[i]);
                    bundle->add_resource(m_real_bb[i]);
                }
                m_real_buf_count = 0u;
                for (std::uint32_t i = 0; i < kPresentCmdCount; ++i)
                {
                    bundle->add_cmd_obj(m_present_list[i]);
                    m_present_list[i] = nullptr;
                    bundle->add_cmd_obj(m_present_alloc[i]);
                    m_present_alloc[i] = nullptr;
                }
                for (std::uint32_t i = 0; i < kBridgeCmdCount; ++i)
                {
                    bundle->add_cmd_obj(m_bridge_list[i]);
                    m_bridge_list[i] = nullptr;
                    bundle->add_cmd_obj(m_bridge_alloc[i]);
                    m_bridge_alloc[i] = nullptr;
                }
                bundle->fences[0] = m_d2c_fence;     bundle->wait_vals[0] = m_d2c_fence_val;     m_d2c_fence = nullptr;
                bundle->fences[1] = m_eval_fence;    bundle->wait_vals[1] = m_eval_fence_val;    m_eval_fence = nullptr;
                bundle->fences[2] = m_present_fence; bundle->wait_vals[2] = m_present_fence_val; m_present_fence = nullptr;
                bundle->needs_signal[0] = m_queue_untracked[0].load(std::memory_order_acquire);
                bundle->needs_signal[1] = m_queue_untracked[1].load(std::memory_order_acquire);
                bundle->needs_signal[2] = m_queue_untracked[2].load(std::memory_order_acquire);
                bundle->signal_queues[0] = m_cmd_queue;
                bundle->signal_queues[1] = m_eval_queue ? m_eval_queue : m_cmd_queue;
                bundle->signal_queues[2] = m_present_queue;
                bundle->events[0] = m_d2c_fence_event;          m_d2c_fence_event = nullptr;
                bundle->events[1] = m_eval_fence_event;         m_eval_fence_event = nullptr;
                bundle->events[2] = m_worker_eval_event;        m_worker_eval_event = nullptr;
                bundle->events[3] = m_present_fence_event;      m_present_fence_event = nullptr;
                bundle->events[4] = m_main_present_fence_event; m_main_present_fence_event = nullptr;
                bundle->real_sc4 = m_real_swapchain4; m_real_swapchain4 = nullptr;
                bundle->real_sc = m_real_swapchain;   m_real_swapchain = nullptr;
                bundle->queues[0] = m_compute_queue;  m_compute_queue = nullptr;
                bundle->queues[1] = m_present_queue;  m_present_queue = nullptr;
                bundle->queues[2] = m_cmd_queue;      m_cmd_queue = nullptr;
                m_eval_queue = nullptr;
                bundle->device = m_device;            m_device = nullptr;

                {
                    std::lock_guard<std::mutex> dlk(m_shared->deferred_mtx);
                    bundle->next = m_shared->deferred_head;
                    m_shared->deferred_head = bundle;
                    m_shared->deferred_count.fetch_add(1u, std::memory_order_acq_rel);
                }
                XEFG_LOG_WARN("xefg swapchain_proxy gpu_idle timed out during in-process teardown; deferred cleanup queued");
                m_shared->live_proxy_count.fetch_sub(1u, std::memory_order_acq_rel);
                return;
            }
        }

        XEFG_LOG_WARN("xefg swapchain_proxy drain/gpu_idle incomplete (stopped=%d idle=%d removed=%d exiting=%d); skipping unsafe D3D12 teardown",
                      outcome.worker_stopped ? 1 : 0, outcome.gpu_idle ? 1 : 0,
                      outcome.device_removed ? 1 : 0, process_exiting ? 1 : 0);
        if (m_shared)
            m_shared->live_proxy_count.fetch_sub(1u, std::memory_order_acq_rel);
        return;
    }

    {
        std::lock_guard<std::mutex> elk(m_eval_mtx);
        DestroyNgxFeature();
        DestroyEvalSlots();
        DestroyVirtualBackBuffers();
        ReleaseRealBackBuffers();
    }

    for (std::uint32_t i = 0; i < kPresentCmdCount; ++i)
    {
        if (m_present_list[i]) { m_present_list[i]->Release(); m_present_list[i] = nullptr; }
        if (m_present_alloc[i]) { m_present_alloc[i]->Release(); m_present_alloc[i] = nullptr; }
    }
    for (std::uint32_t i = 0; i < kBridgeCmdCount; ++i)
    {
        if (m_bridge_list[i]) { m_bridge_list[i]->Release(); m_bridge_list[i] = nullptr; }
        if (m_bridge_alloc[i]) { m_bridge_alloc[i]->Release(); m_bridge_alloc[i] = nullptr; }
    }
    if (m_d2c_fence) { m_d2c_fence->Release(); m_d2c_fence = nullptr; }
    if (m_eval_fence) { m_eval_fence->Release(); m_eval_fence = nullptr; }
    if (m_present_fence) { m_present_fence->Release(); m_present_fence = nullptr; }
    if (m_d2c_fence_event) { CloseHandle(m_d2c_fence_event); m_d2c_fence_event = nullptr; }
    if (m_eval_fence_event) { CloseHandle(m_eval_fence_event); m_eval_fence_event = nullptr; }
    if (m_worker_eval_event) { CloseHandle(m_worker_eval_event); m_worker_eval_event = nullptr; }
    if (m_present_fence_event) { CloseHandle(m_present_fence_event); m_present_fence_event = nullptr; }
    if (m_main_present_fence_event) { CloseHandle(m_main_present_fence_event); m_main_present_fence_event = nullptr; }
    if (m_pkt_wake_event) { CloseHandle(m_pkt_wake_event); m_pkt_wake_event = nullptr; }
    if (m_pace_timer) { CancelWaitableTimer(m_pace_timer); CloseHandle(m_pace_timer); m_pace_timer = nullptr; }
    if (m_soft_ll_wake_event) { CloseHandle(m_soft_ll_wake_event); m_soft_ll_wake_event = nullptr; }
    if (m_soft_ll_timer) { CancelWaitableTimer(m_soft_ll_timer); CloseHandle(m_soft_ll_timer); m_soft_ll_timer = nullptr; }

    if (m_compute_queue) { m_compute_queue->Release(); m_compute_queue = nullptr; }
    m_eval_queue = nullptr;
    if (m_real_swapchain4) { m_real_swapchain4->Release(); m_real_swapchain4 = nullptr; }
    if (m_real_swapchain) { m_real_swapchain->Release(); m_real_swapchain = nullptr; }
    if (m_present_queue) { m_present_queue->Release(); m_present_queue = nullptr; }
    if (m_cmd_queue) { m_cmd_queue->Release(); m_cmd_queue = nullptr; }
    if (m_device) { m_device->Release(); m_device = nullptr; }
    XEFG_LOG_INFO("xefg swapchain_proxy destroyed");
    if (m_shared)
        m_shared->live_proxy_count.fetch_sub(1u, std::memory_order_acq_rel);
}

bool XeFgSwapChainProxy::TryAddRef() noexcept
{
    ULONG cur = m_ref_count.load(std::memory_order_acquire);
    while (cur > 0u)
    {
        if (m_ref_count.compare_exchange_weak(
                cur, cur + 1u, std::memory_order_acq_rel, std::memory_order_acquire))
            return true;
    }
    return false;
}

bool XeFgSwapChainProxy::InitializeResources()
{
    if (!m_device || !m_cmd_queue || !m_real_swapchain)
        return false;

    const bool want_async = (!m_shared) || m_shared->config.async_compute;
    m_use_async_compute = false;
    m_eval_queue = m_cmd_queue;
    m_eval_queue_type = D3D12_COMMAND_LIST_TYPE_DIRECT;

    if (want_async)
    {
        // AMD RDNA ACE 适合 HIGH 优先级异步计算；NVIDIA WDDM 下 HIGH 与 NORMAL 游戏队列
        // 易触发跨优先级上下文抢占导致 3x+ gen[1] 延后，故仅对 NVIDIA 采用 NORMAL 同级真并发。
        const bool is_nvidia = (m_shared && m_shared->gpu_vendor_id.load(std::memory_order_acquire) == 0x10DEu);
        D3D12_COMMAND_QUEUE_DESC cqd {};
        cqd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        cqd.Priority = is_nvidia ? D3D12_COMMAND_QUEUE_PRIORITY_NORMAL
                                 : D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
        HRESULT hr = m_device->CreateCommandQueue(&cqd, IID_PPV_ARGS(&m_compute_queue));
        if (FAILED(hr) && !is_nvidia)
        {
            cqd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
            hr = m_device->CreateCommandQueue(&cqd, IID_PPV_ARGS(&m_compute_queue));
        }
        if (SUCCEEDED(hr) && m_compute_queue)
        {
            m_use_async_compute = true;
            m_eval_queue = m_compute_queue;
            m_eval_queue_type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
            XEFG_LOG_INFO("xefg async_compute queue created (priority=%s)",
                          cqd.Priority == D3D12_COMMAND_QUEUE_PRIORITY_HIGH ? "HIGH" : "NORMAL");
        }
        else
        {
            XEFG_LOG_WARN("xefg async_compute queue failed hr=0x%08lX; falling back to DIRECT",
                          static_cast<unsigned long>(hr));
        }
    }
    else
    {
        XEFG_LOG_INFO("xefg async_compute disabled by config; using DIRECT queue");
    }

    if (FAILED(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_d2c_fence))))
    {
        XEFG_LOG_ERR("xefg CreateFence(d2c) failed");
        return false;
    }
    if (FAILED(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_eval_fence))))
    {
        XEFG_LOG_ERR("xefg CreateFence(eval) failed");
        return false;
    }
    if (FAILED(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_present_fence))))
    {
        XEFG_LOG_ERR("xefg CreateFence(present) failed");
        return false;
    }
    m_d2c_fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_eval_fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_worker_eval_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_present_fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_main_present_fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_pkt_wake_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
    constexpr DWORD kHighResTimer = 0x00000002;
#else
    constexpr DWORD kHighResTimer = CREATE_WAITABLE_TIMER_HIGH_RESOLUTION;
#endif
    // 仅在系统支持高分辨率定时器时启用亚毫秒休眠；不支持时不回退到 15.6ms 粗粒度定时器以免节拍崩坏。
    m_pace_timer = CreateWaitableTimerExW(nullptr, nullptr, kHighResTimer, TIMER_ALL_ACCESS);
    m_pace_timer_high_res = (m_pace_timer != nullptr);
    m_soft_ll_wake_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    m_soft_ll_timer = CreateWaitableTimerExW(nullptr, nullptr, kHighResTimer, TIMER_ALL_ACCESS);

    if (m_shared && (m_d2c_fence || m_eval_fence))
    {
        ID3D12Fence *dup_refs[2] {};
        std::uint32_t dup_count = 0u;
        ID3D12Fence *evicted_refs[2] {};
        std::uint32_t evicted_count = 0u;
        if (m_d2c_fence)
            m_d2c_fence->AddRef();
        if (m_eval_fence)
            m_eval_fence->AddRef();
        {
            std::lock_guard<std::mutex> lk(m_shared->state_mtx);
            ID3D12Fence *prev_refs[2] = { m_shared->inputs_fence_refs[0], m_shared->inputs_fence_refs[1] };
            m_shared->inputs_fence_refs[0] = m_d2c_fence;
            m_shared->inputs_fence_refs[1] = m_eval_fence;
            m_shared->inputs_completion_fence.store(
                m_use_async_compute && m_d2c_fence ? m_d2c_fence : m_eval_fence,
                std::memory_order_release);
            m_shared->last_inputs_fence_value.store(0u, std::memory_order_release);

            // 旧围栏绝不立即 Release：去重移入 retired_fence_refs 保活至全部代理销毁且读者排空，消除 UAF。
            for (ID3D12Fence *old_f : prev_refs)
            {
                if (!old_f)
                    continue;
                bool already_kept = (old_f == m_d2c_fence || old_f == m_eval_fence);
                if (!already_kept)
                {
                    for (std::uint32_t r = 0; r < m_shared->retired_fence_count; ++r)
                    {
                        if (m_shared->retired_fence_refs[r] == old_f)
                        {
                            already_kept = true;
                            break;
                        }
                    }
                }
                if (already_kept)
                {
                    dup_refs[dup_count++] = old_f;
                }
                else if (m_shared->retired_fence_count < SharedNativeState::kMaxRetiredFenceRefs)
                {
                    m_shared->retired_fence_refs[m_shared->retired_fence_count++] = old_f;
                }
                else
                {
                    // 极端情况（>64 次交换链重建未 sl_shutdown）：淘汰最早退役项并在锁外确认无读者后再释放。
                    evicted_refs[evicted_count++] = m_shared->retired_fence_refs[0];
                    for (std::uint32_t r = 1u; r < SharedNativeState::kMaxRetiredFenceRefs; ++r)
                        m_shared->retired_fence_refs[r - 1u] = m_shared->retired_fence_refs[r];
                    m_shared->retired_fence_refs[SharedNativeState::kMaxRetiredFenceRefs - 1u] = old_f;
                }
            }
        }
        for (std::uint32_t i = 0; i < dup_count; ++i)
            dup_refs[i]->Release();
        if (evicted_count > 0u)
        {
            for (std::uint32_t ms = 0; ms < 50u; ++ms)
            {
                if (m_shared->get_state_in_flight.load(std::memory_order_seq_cst) == 0u)
                    break;
                Sleep(1);
            }
            if (m_shared->get_state_in_flight.load(std::memory_order_seq_cst) == 0u)
            {
                for (std::uint32_t i = 0; i < evicted_count; ++i)
                    evicted_refs[i]->Release();
            }
        }
    }

    for (std::uint32_t i = 0; i < kPresentCmdCount; ++i)
    {
        if (FAILED(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_present_alloc[i]))))
        {
            XEFG_LOG_ERR("xefg CreateCommandAllocator(present %u) failed", i);
            return false;
        }
        if (FAILED(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_present_alloc[i], nullptr, IID_PPV_ARGS(&m_present_list[i]))))
        {
            XEFG_LOG_ERR("xefg CreateCommandList(present %u) failed", i);
            return false;
        }
        m_present_list[i]->Close();
        m_present_alloc_fence[i] = 0u;
    }

    CacheRealBackBuffers();
    m_virtual_initialized = CreateVirtualBackBuffers();
    if (!m_virtual_initialized)
    {
        XEFG_LOG_ERR("xefg CreateVirtualBackBuffers failed");
        return false;
    }
    return true;
}

void XeFgSwapChainProxy::CacheRealBackBuffers()
{
    ReleaseRealBackBuffers();
    if (!m_real_swapchain)
        return;
    const std::uint32_t count = std::min<std::uint32_t>(m_desc.BufferCount, kMaxVirtualBuffers);
    for (std::uint32_t i = 0; i < count; ++i)
    {
        if (SUCCEEDED(m_real_swapchain->GetBuffer(i, IID_PPV_ARGS(&m_real_bb[i]))))
            m_real_buf_count = i + 1u;
        else
            break;
    }
}

void XeFgSwapChainProxy::ReleaseRealBackBuffers()
{
    for (std::uint32_t i = 0; i < kMaxVirtualBuffers; ++i)
    {
        if (m_real_bb[i])
        {
            m_real_bb[i]->Release();
            m_real_bb[i] = nullptr;
        }
    }
    m_real_buf_count = 0u;
}

bool XeFgSwapChainProxy::CreateVirtualBackBuffers()
{
    DestroyVirtualBackBuffers();
    if (!m_device || m_width == 0u || m_height == 0u || m_format == DXGI_FORMAT_UNKNOWN)
        return false;

    D3D12_HEAP_PROPERTIES hp {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC rd {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = m_width;
    rd.Height = m_height;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = m_format;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    // 与原生 DXGI Backbuffer 保持一致仅声明 ALLOW_RENDER_TARGET（不挂 ALLOW_UNORDERED_ACCESS），
    // 避免 RT|UAV 混合标志导致 AMD RDNA3/4 与 NVIDIA 驱动降级/禁用硬件 DCC 无损显存压缩。
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    for (std::uint32_t i = 0; i < m_virtual_count; ++i)
    {
        const HRESULT hr = m_device->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(&m_virtual_bb[i]));
        if (FAILED(hr))
        {
            XEFG_LOG_ERR("xefg CreateCommittedResource(virtualBB %u) failed hr=0x%08lX",
                         i, static_cast<unsigned long>(hr));
            DestroyVirtualBackBuffers();
            return false;
        }
        m_virtual_busy[i] = false;
        m_virtual_copy_fence[i] = 0u;
    }
    m_virtual_idx = 0u;
    return true;
}

void XeFgSwapChainProxy::DestroyVirtualBackBuffers()
{
    m_virtual_initialized = false;
    for (std::uint32_t i = 0; i < kMaxVirtualBuffers; ++i)
    {
        if (m_virtual_bb[i])
        {
            m_virtual_bb[i]->Release();
            m_virtual_bb[i] = nullptr;
        }
        m_virtual_busy[i] = false;
        m_virtual_copy_fence[i] = 0u;
    }
}

void XeFgSwapChainProxy::ClearSharedInputs() noexcept
{
    m_input_banks.reset();
    if (!m_shared)
        return;
    ID3D12Resource *old_res[3] {};
    {
        std::lock_guard<std::mutex> lk(m_shared->state_mtx);
        old_res[0] = m_shared->current_inputs.depth.resource;
        old_res[1] = m_shared->current_inputs.mvecs.resource;
        old_res[2] = m_shared->current_inputs.hudless.resource;
        m_shared->current_inputs.depth = {};
        m_shared->current_inputs.mvecs = {};
        m_shared->current_inputs.hudless = {};
    }
    for (ID3D12Resource *r : old_res)
    {
        if (r)
            r->Release();
    }
}

bool XeFgSwapChainProxy::FlushZeroCopyEvalFence() noexcept
{
    if (!m_input_banks.has_pending_zero_copy() || !m_eval_fence)
    {
        m_input_banks.reset();
        return true;
    }
    const bool detaching = m_shared && m_shared->process_detaching.load(std::memory_order_acquire);
    if (detaching)
    {
        m_input_banks.reset();
        return false;
    }
    // 主线程（持 m_eval_mtx）专用 m_eval_fence_event 等待上一轮在飞零拷贝 eval 完成，
    // 确保随后退化、排空或归零 last_inputs_fence_value 时外部覆写共享纹理绝无 WAR/RAW 竞态。
    const std::uint64_t wait_fv = m_input_banks.last_submitted_eval_fv;
    const bool ok = WaitForFence(m_eval_fence, m_eval_fence_event, wait_fv);
    if (!ok)
    {
        const std::uint64_t comp = m_eval_fence->GetCompletedValue();
        const HRESULT rem = m_device ? m_device->GetDeviceRemovedReason() : S_OK;
        XEFG_LOG_WARN("xefg FlushZeroCopyEvalFence timed out wait_fv=%llu comp=%llu dev_removed=0x%08lX",
                      static_cast<unsigned long long>(wait_fv),
                      static_cast<unsigned long long>(comp),
                      static_cast<unsigned long>(rem));
        if (FAILED(rem) || comp == UINT64_MAX)
            m_input_banks.reset();
        return false;
    }
    m_input_banks.reset();
    return true;
}

void XeFgSwapChainProxy::RefreshFullscreenState() noexcept
{
    if (!m_real_swapchain)
        return;
    BOOL fs = FALSE;
    if (SUCCEEDED(m_real_swapchain->GetFullscreenState(&fs, nullptr)))
        m_is_fullscreen.store(fs != FALSE, std::memory_order_release);
}

void XeFgSwapChainProxy::ReleaseSlotRetainedInputs(EvalSlot &slot) noexcept
{
    for (std::uint32_t k = 0; k < 3u; ++k)
    {
        if (slot.retained_inputs[k])
        {
            slot.retained_inputs[k]->Release();
            slot.retained_inputs[k] = nullptr;
        }
    }
}

bool XeFgSwapChainProxy::EnsureEvalSlotResources(std::uint32_t slot_idx, std::uint32_t count)
{
    if (slot_idx >= kEvalSlotCount || count == 0u || count > kMaxGeneratedFrames)
        return false;
    EvalSlot &slot = m_slots[slot_idx];

    D3D12_HEAP_PROPERTIES hp {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC rd {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = m_width;
    rd.Height = m_height;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = m_format;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    // interp_out 仅作为 XeFG Compute UAV 输出与 CopyResource 源，不挂 ALLOW_RENDER_TARGET 以避免 RT|UAV 压缩退化。
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    for (std::uint32_t i = 0; i < count; ++i)
    {
        if (!slot.alloc[i])
        {
            if (FAILED(m_device->CreateCommandAllocator(m_eval_queue_type, IID_PPV_ARGS(&slot.alloc[i]))))
            {
                XEFG_LOG_ERR("xefg CreateCommandAllocator(eval s=%u i=%u type=%u) failed",
                             slot_idx, i, static_cast<std::uint32_t>(m_eval_queue_type));
                return false;
            }
        }
        if (!slot.list[i])
        {
            if (FAILED(m_device->CreateCommandList(0, m_eval_queue_type, slot.alloc[i], nullptr, IID_PPV_ARGS(&slot.list[i]))))
            {
                XEFG_LOG_ERR("xefg CreateCommandList(eval s=%u i=%u type=%u) failed",
                             slot_idx, i, static_cast<std::uint32_t>(m_eval_queue_type));
                return false;
            }
            slot.list[i]->Close();
        }
        if (slot.interp_out[i])
        {
            const D3D12_RESOURCE_DESC existing = slot.interp_out[i]->GetDesc();
            if (existing.Width != m_width || existing.Height != m_height || existing.Format != m_format)
            {
                if (slot.copy_fence_val > 0u && m_present_fence)
                {
                    if (!WaitForFence(m_present_fence, m_main_present_fence_event, slot.copy_fence_val))
                        return false;
                    slot.copy_fence_val = 0u;
                }
                slot.interp_out[i]->Release();
                slot.interp_out[i] = nullptr;
            }
        }
        if (!slot.interp_out[i])
        {
            const HRESULT hr = m_device->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON,
                nullptr, IID_PPV_ARGS(&slot.interp_out[i]));
            if (FAILED(hr))
            {
                XEFG_LOG_ERR("xefg CreateCommittedResource(interpOut s=%u i=%u) failed hr=0x%08lX",
                             slot_idx, i, static_cast<unsigned long>(hr));
                return false;
            }
        }
    }
    return true;
}

bool XeFgSwapChainProxy::EnsureSlotInputSnapshot(
    EvalSlot &slot,
    const D3D12_RESOURCE_DESC &depth_desc,
    const D3D12_RESOURCE_DESC &mvecs_desc,
    const D3D12_RESOURCE_DESC *hudless_desc)
{
    if (!m_device)
        return false;

    auto ensure_tex = [&](ID3D12Resource *&dst, const D3D12_RESOURCE_DESC &src_desc, const char *tag) -> bool
    {
        if (dst)
        {
            const D3D12_RESOURCE_DESC cur = dst->GetDesc();
            if (cur.Width == src_desc.Width && cur.Height == src_desc.Height && cur.Format == src_desc.Format)
                return true;
            dst->Release();
            dst = nullptr;
        }
        D3D12_HEAP_PROPERTIES hp {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = src_desc.Width;
        rd.Height = src_desc.Height;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = src_desc.Format;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        const bool is_ds_fmt = is_depth_stencil_format(src_desc.Format);
        rd.Flags = is_ds_fmt ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_NONE;
        const HRESULT hr = m_device->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(&dst));
        if (FAILED(hr))
        {
            XEFG_LOG_WARN("xefg CreateCommittedResource(input_%s %llux%u fmt=%u) failed hr=0x%08lX",
                          tag, static_cast<unsigned long long>(src_desc.Width), src_desc.Height,
                          static_cast<std::uint32_t>(src_desc.Format), static_cast<unsigned long>(hr));
            return false;
        }
        return true;
    };

    if (!ensure_tex(slot.input_depth, depth_desc, "depth"))
        return false;
    if (!ensure_tex(slot.input_mvecs, mvecs_desc, "mvecs"))
        return false;
    if (hudless_desc)
    {
        if (!ensure_tex(slot.input_hudless, *hudless_desc, "hudless"))
            return false;
    }
    else if (slot.input_hudless)
    {
        slot.input_hudless->Release();
        slot.input_hudless = nullptr;
    }
    return true;
}

void XeFgSwapChainProxy::DestroyEvalSlots()
{
    for (std::uint32_t s = 0; s < kEvalSlotCount; ++s)
    {
        ReleaseSlotRetainedInputs(m_slots[s]);
        if (m_slots[s].input_depth) { m_slots[s].input_depth->Release(); m_slots[s].input_depth = nullptr; }
        if (m_slots[s].input_mvecs) { m_slots[s].input_mvecs->Release(); m_slots[s].input_mvecs = nullptr; }
        if (m_slots[s].input_hudless) { m_slots[s].input_hudless->Release(); m_slots[s].input_hudless = nullptr; }
        for (std::uint32_t i = 0; i < kMaxGeneratedFrames; ++i)
        {
            if (m_slots[s].list[i]) { m_slots[s].list[i]->Release(); m_slots[s].list[i] = nullptr; }
            if (m_slots[s].alloc[i]) { m_slots[s].alloc[i]->Release(); m_slots[s].alloc[i] = nullptr; }
            if (m_slots[s].interp_out[i]) { m_slots[s].interp_out[i]->Release(); m_slots[s].interp_out[i] = nullptr; }
        }
        m_slots[s].input_copy_fence_val = 0u;
        m_slots[s].last_fence_val = 0u;
        m_slots[s].copy_fence_val = 0u;
        m_slots[s].busy = false;
    }
    m_input_banks.reset();
}

bool XeFgSwapChainProxy::FallbackEvalQueueToDirect(const char *reason)
{
    if (!m_use_async_compute)
        return false;
    XEFG_LOG_WARN("xefg async_compute auto fallback -> DIRECT (reason=%s)", reason ? reason : "unknown");

    if (!DrainPresentThread())
        return false;
    if (!WaitGpuIdle())
        return false;
    DestroyNgxFeature();
    DestroyEvalSlots();

    m_use_async_compute = false;
    m_eval_queue = m_cmd_queue;
    m_eval_queue_type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (m_compute_queue)
    {
        m_compute_queue->Release();
        m_compute_queue = nullptr;
    }
    m_reset_next_frame = true;
    return true;
}

bool XeFgSwapChainProxy::EnsureNgxFeature(const FrameInputSnapshot &snap, bool has_hudless)
{
    if (!m_shared || !m_shared->ngx_ready.load(std::memory_order_acquire))
        return false;

    const std::uint64_t cur_epoch = m_shared->ngx_epoch.load(std::memory_order_acquire);
    // dlssg-to-xefg 的 CreateFeature 仅分配句柄，真实 XeFG 上下文按每帧 Evaluate 参数惰性建/切，
    // 不必因 has_hudless 瞬时切换（如加载画面→大世界）排空三队列并重建 Feature 句柄。
    if (m_ngx_handle && m_ngx_handle_epoch == cur_epoch &&
        m_ngx_width == m_width && m_ngx_height == m_height &&
        m_ngx_format == m_format)
        return true;

    if (m_ngx_handle)
    {
        if (!DrainPresentThread())
            return false;
        if (!WaitGpuIdle())
            return false;
        DestroyNgxFeature();
    }

    for (int attempt = 0; attempt < 2; ++attempt)
    {
        if (!EnsureEvalSlotResources(0u, 1u))
            return false;

        if (m_slots[0].last_fence_val > 0u)
        {
            if (!WaitForFence(m_eval_fence, m_eval_fence_event, m_slots[0].last_fence_val))
                return false;
        }
        if (m_slots[0].input_copy_fence_val > 0u && m_d2c_fence)
        {
            if (!WaitForFence(m_d2c_fence, m_d2c_fence_event, m_slots[0].input_copy_fence_val))
                return false;
            m_slots[0].input_copy_fence_val = 0u;
        }
        ReleaseSlotRetainedInputs(m_slots[0]);

        ID3D12CommandAllocator *alloc = m_slots[0].alloc[0];
        ID3D12GraphicsCommandList *cl = m_slots[0].list[0];
        if (FAILED(alloc->Reset()) || FAILED(cl->Reset(alloc, nullptr)))
            return false;

        m_eval_params.Reset();
        m_eval_params.Set("CreationNodeMask", 1u);
        m_eval_params.Set("VisibilityNodeMask", 1u);
        m_eval_params.Set("Width", m_width);
        m_eval_params.Set("Height", m_height);
        m_eval_params.Set("DLSSG.Width", m_width);
        m_eval_params.Set("DLSSG.Height", m_height);
        m_eval_params.Set("DLSSG.BackbufferFormat", static_cast<unsigned int>(m_format));
        m_eval_params.Set("DLSSG.ColorBufferFormat", static_cast<unsigned int>(m_format));
        if (snap.depth.valid && snap.depth.resource)
            m_eval_params.Set("DLSSG.DepthBufferFormat", static_cast<unsigned int>(snap.depth.resource->GetDesc().Format));
        if (snap.mvecs.valid && snap.mvecs.resource)
            m_eval_params.Set("DLSSG.MvecBufferFormat", static_cast<unsigned int>(snap.mvecs.resource->GetDesc().Format));
        if (has_hudless && snap.hudless.valid && snap.hudless.resource)
        {
            const D3D12_RESOURCE_DESC hd = snap.hudless.resource->GetDesc();
            if (hd.Width == m_width && hd.Height == m_height && formats_compatible(hd.Format, m_format))
                m_eval_params.Set("DLSSG.HUDLessBufferFormat", static_cast<unsigned int>(hd.Format));
        }
        m_eval_params.Set("DLSSG.MultiFrameCountMax", kMaxGeneratedFrames);
        m_eval_params.Set("DLSSG.EnableAutoDynamicRes", 0u);

        NgxHandle *handle = nullptr;
        NgxResult res = kNgxResultFail;
        bool create_faulted = false;
        bool can_create = false;
        std::uint64_t created_epoch = 0u;
        {
            std::lock_guard<std::mutex> nlk(m_shared->ngx_api_mtx);
            can_create = m_shared->ngx_ready.load(std::memory_order_acquire) &&
                         m_shared->ngx.initialized && (m_shared->ngx.CreateFeature != nullptr);
            if (can_create)
            {
                created_epoch = m_shared->ngx_epoch.load(std::memory_order_acquire);
                res = ngx_create_feature_safe(
                    m_shared->ngx.CreateFeature, cl, kNgxFeatureFrameGeneration, &m_eval_params, &handle, &create_faulted);
            }
        }
        if (!can_create)
        {
            // 在释放 ngx_api_mtx 后关闭已 Reset 的命令列表，防止 m_slots[0].list[0] 残留为 open 状态。
            cl->Close();
            return false;
        }
        if (create_faulted)
            res = kNgxResultFail;
        auto release_temp_handle = [&]()
        {
            if (handle && m_shared)
            {
                std::lock_guard<std::mutex> nlk(m_shared->ngx_api_mtx);
                if (m_shared->ngx_epoch.load(std::memory_order_acquire) == created_epoch &&
                    m_shared->ngx.initialized && m_shared->ngx.ReleaseFeature && m_shared->ngx.module)
                    ngx_release_feature_safe(m_shared->ngx.ReleaseFeature, handle);
                handle = nullptr;
            }
        };
        if (FAILED(cl->Close()))
        {
            release_temp_handle();
            return false;
        }

        std::uint64_t fv = 0u;
        HRESULT sig_hr = E_FAIL;
        if (m_use_async_compute)
        {
            ID3D12CommandList *lists[] = { cl };
            m_eval_queue->ExecuteCommandLists(1, lists);
            const std::uint64_t next_fv = m_eval_fence_val + 1u;
            sig_hr = m_eval_queue->Signal(m_eval_fence, next_fv);
            if (SUCCEEDED(sig_hr))
                fv = m_eval_fence_val = next_fv;
        }
        else
        {
            std::lock_guard<std::mutex> qlk(m_queue_mtx);
            ID3D12CommandList *lists[] = { cl };
            m_cmd_queue->ExecuteCommandLists(1, lists);
            const std::uint64_t next_fv = m_eval_fence_val + 1u;
            sig_hr = m_cmd_queue->Signal(m_eval_fence, next_fv);
            if (SUCCEEDED(sig_hr))
                fv = m_eval_fence_val = next_fv;
        }
        if (FAILED(sig_hr))
        {
            m_queue_untracked[1].store(true, std::memory_order_release);
            release_temp_handle();
            return false;
        }
        m_queue_untracked[1].store(false, std::memory_order_release);
        m_slots[0].last_fence_val = fv;
        if (!WaitForFence(m_eval_fence, m_eval_fence_event, fv))
        {
            release_temp_handle();
            return false;
        }

        if (res == kNgxResultSuccess && handle)
        {
            if (!m_shared->ngx_ready.load(std::memory_order_acquire) ||
                m_shared->ngx_epoch.load(std::memory_order_acquire) != created_epoch)
            {
                release_temp_handle();
                return false;
            }
            m_ngx_handle = handle;
            m_ngx_handle_epoch = created_epoch;
            m_ngx_width = m_width;
            m_ngx_height = m_height;
            m_ngx_format = m_format;
            m_frames_evaluated = 0u;
            m_reset_next_frame = true;
            XEFG_LOG_INFO("xefg ngx feature created handle=%p %ux%u fmt=%u hudless=%d queue=%s",
                          static_cast<void *>(m_ngx_handle), m_width, m_height,
                          static_cast<std::uint32_t>(m_format), has_hudless ? 1 : 0,
                          m_use_async_compute ? "COMPUTE" : "DIRECT");
            return true;
        }
        release_temp_handle();

        XEFG_LOG_ERR("xefg CreateFeature failed res=0x%08X (%ux%u fmt=%u queue=%s)",
                     res, m_width, m_height, static_cast<std::uint32_t>(m_format),
                     m_use_async_compute ? "COMPUTE" : "DIRECT");

        if (attempt == 0 && m_use_async_compute && (!m_device || SUCCEEDED(m_device->GetDeviceRemovedReason())))
        {
            if (FallbackEvalQueueToDirect("CreateFeature_failed"))
                continue;
        }
        return false;
    }
    return false;
}

void XeFgSwapChainProxy::DestroyNgxFeature()
{
    NgxHandle *released_handle = nullptr;
    if (m_ngx_handle && m_shared)
    {
        std::lock_guard<std::mutex> nlk(m_shared->ngx_api_mtx);
        const std::uint64_t cur_epoch = m_shared->ngx_epoch.load(std::memory_order_acquire);
        if (m_ngx_handle_epoch == cur_epoch &&
            m_shared->ngx.initialized &&
            m_shared->ngx.ReleaseFeature && m_shared->ngx.module)
        {
            released_handle = m_ngx_handle;
            ngx_release_feature_safe(m_shared->ngx.ReleaseFeature, m_ngx_handle);
        }
    }
    if (released_handle)
        XEFG_LOG_INFO("xefg releasing ngx feature handle=%p", static_cast<void *>(released_handle));
    m_ngx_handle = nullptr;
    m_ngx_handle_epoch = 0u;
    m_ngx_width = 0u;
    m_ngx_height = 0u;
    m_ngx_format = DXGI_FORMAT_UNKNOWN;
    m_frames_evaluated = 0u;
    m_reset_next_frame = true;
}

void XeFgSwapChainProxy::ReleaseNgxResources()
{
    std::lock_guard<std::mutex> elk(m_eval_mtx);
    if (!DrainPresentThread())
        return;
    if (!WaitGpuIdle())
        return;
    DestroyNgxFeature();
}

bool XeFgSwapChainProxy::WaitForFence(ID3D12Fence *fence, HANDLE evt, std::uint64_t value)
{
    if (!fence || value == 0u)
        return true;
    const std::uint64_t cur = fence->GetCompletedValue();
    if (cur == UINT64_MAX)
        return false;
    if (cur >= value)
        return true;

    if (evt)
    {
        // 单次 ResetEvent + 单次 SetEventOnCompletion，唤醒后始终复核 GetCompletedValue() >= value，
        // 避免跨 Event 共享脏标志或重复注册事件产生残留信号导致过早假返回。
        ResetEvent(evt);
        if (SUCCEEDED(fence->SetEventOnCompletion(value, evt)))
        {
            for (int tries = 0; tries < 25; ++tries)
            {
                const DWORD wr = WaitForSingleObject(evt, 200);
                const std::uint64_t now_v = fence->GetCompletedValue();
                if (now_v == UINT64_MAX)
                    return false;
                if (now_v >= value)
                    return true;
                if (wr == WAIT_TIMEOUT && m_device && FAILED(m_device->GetDeviceRemovedReason()))
                    return false;
                if (wr != WAIT_TIMEOUT && wr != WAIT_OBJECT_0)
                    break;
            }
            const std::uint64_t end_v = fence->GetCompletedValue();
            return end_v >= value && end_v != UINT64_MAX;
        }
    }

    for (int ms = 0; ms < 5000; ++ms)
    {
        const std::uint64_t now_v = fence->GetCompletedValue();
        if (now_v == UINT64_MAX)
            return false;
        if (now_v >= value)
            return true;
        if ((ms & 63) == 0 && m_device && FAILED(m_device->GetDeviceRemovedReason()))
            return false;
        Sleep(1);
    }
    return false;
}

bool XeFgSwapChainProxy::EnsureStateBridgeResources()
{
    bool all_ready = true;
    for (std::uint32_t i = 0; i < kBridgeCmdCount; ++i)
    {
        if (!m_bridge_alloc[i] || !m_bridge_list[i])
        {
            all_ready = false;
            break;
        }
    }
    if (all_ready)
        return true;

    for (std::uint32_t i = 0; i < kBridgeCmdCount; ++i)
    {
        if (!m_bridge_alloc[i])
        {
            if (FAILED(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_bridge_alloc[i]))))
                return false;
        }
        if (!m_bridge_list[i])
        {
            if (FAILED(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_bridge_alloc[i], nullptr, IID_PPV_ARGS(&m_bridge_list[i]))))
                return false;
            m_bridge_list[i]->Close();
            m_bridge_alloc_fence[i] = 0u;
        }
    }
    return true;
}

bool XeFgSwapChainProxy::WaitGpuIdle()
{
    bool all_ok = true;
    if (m_cmd_queue && m_d2c_fence)
    {
        std::uint64_t dv = 0u;
        HRESULT hr = E_FAIL;
        {
            std::lock_guard<std::mutex> qlk(m_queue_mtx);
            const std::uint64_t next_dv = m_d2c_fence_val + 1u;
            hr = m_cmd_queue->Signal(m_d2c_fence, next_dv);
            if (SUCCEEDED(hr))
                dv = m_d2c_fence_val = next_dv;
        }
        if (SUCCEEDED(hr) && dv > 0u)
            m_queue_untracked[0].store(false, std::memory_order_release);
        else
            m_queue_untracked[0].store(true, std::memory_order_release);
        if (FAILED(hr) || dv == 0u || !WaitForFence(m_d2c_fence, m_d2c_fence_event, dv))
            all_ok = false;
    }
    if (m_eval_queue && m_eval_fence)
    {
        std::uint64_t fv = 0u;
        HRESULT hr = E_FAIL;
        if (m_use_async_compute)
        {
            const std::uint64_t next_fv = m_eval_fence_val + 1u;
            hr = m_eval_queue->Signal(m_eval_fence, next_fv);
            if (SUCCEEDED(hr))
                fv = m_eval_fence_val = next_fv;
        }
        else
        {
            std::lock_guard<std::mutex> qlk(m_queue_mtx);
            const std::uint64_t next_fv = m_eval_fence_val + 1u;
            hr = m_cmd_queue->Signal(m_eval_fence, next_fv);
            if (SUCCEEDED(hr))
                fv = m_eval_fence_val = next_fv;
        }
        if (SUCCEEDED(hr) && fv > 0u)
            m_queue_untracked[1].store(false, std::memory_order_release);
        else
            m_queue_untracked[1].store(true, std::memory_order_release);
        if (FAILED(hr) || fv == 0u || !WaitForFence(m_eval_fence, m_eval_fence_event, fv))
            all_ok = false;
    }
    if (m_present_queue && m_present_fence)
    {
        std::uint64_t pv = 0u;
        HRESULT hr = E_FAIL;
        {
            std::lock_guard<std::mutex> plk(m_dedicated_present_queue ? m_present_queue_mtx : m_queue_mtx);
            const std::uint64_t next_pv = m_present_fence_val + 1u;
            hr = m_present_queue->Signal(m_present_fence, next_pv);
            if (SUCCEEDED(hr))
                pv = m_present_fence_val = next_pv;
        }
        if (SUCCEEDED(hr) && pv > 0u)
            m_queue_untracked[2].store(false, std::memory_order_release);
        else
            m_queue_untracked[2].store(true, std::memory_order_release);
        if (FAILED(hr) || pv == 0u || !WaitForFence(m_present_fence, m_main_present_fence_event, pv))
            all_ok = false;
    }
    return all_ok;
}

unsigned __stdcall XeFgSwapChainProxy::PresentThreadEntry(void *arg) noexcept
{
    if (auto *self = static_cast<XeFgSwapChainProxy *>(arg))
    {
        self->PresentThreadMain();
        if (self->m_alive_count.fetch_sub(1u, std::memory_order_acq_rel) == 1u)
            delete self;
    }
    return 0u;
}

bool XeFgSwapChainProxy::EnsurePresentThread()
{
    std::lock_guard<std::mutex> slk(m_stop_mtx);
    std::lock_guard<std::mutex> lk(m_pkt_mtx);
    if (m_shutting_down_proxy.load(std::memory_order_acquire) ||
        (m_shared && (m_shared->shutting_down.load(std::memory_order_acquire) ||
                      m_shared->process_detaching.load(std::memory_order_acquire))))
        return false;
    if (m_worker_running)
        return !m_worker_stop;
    if (m_worker_handle)
    {
        if (WaitForSingleObject(m_worker_handle, 0) != WAIT_OBJECT_0)
            return false;
        CloseHandle(m_worker_handle);
        m_worker_handle = nullptr;
        m_worker_thread_id = 0u;
    }
    m_worker_stop = false;
    m_worker_stop_atomic.store(false, std::memory_order_release);
    m_worker_drain_atomic.store(false, std::memory_order_release);
    // 后台线程启动前递增 m_alive_count 保活，确保离开 PresentThreadMain 前 this 不会被析构。
    m_alive_count.fetch_add(1u, std::memory_order_acq_rel);
    // 使用 Win32 _beginthreadex 而非 std::thread，满足仓库无 C++ 异常约束（AGENTS.md §二.3）。
    unsigned tid = 0u;
    const uintptr_t h = _beginthreadex(nullptr, 0u, &XeFgSwapChainProxy::PresentThreadEntry, this, 0u, &tid);
    if (h == 0u)
    {
        m_alive_count.fetch_sub(1u, std::memory_order_acq_rel);
        XEFG_LOG_ERR("xefg _beginthreadex(present_worker) failed");
        return false;
    }
    m_worker_handle = reinterpret_cast<HANDLE>(h);
    m_worker_thread_id = static_cast<std::uint32_t>(tid);
    m_worker_running = true;
    return true;
}

bool XeFgSwapChainProxy::DrainPresentThread()
{
    if (m_shared && m_shared->process_detaching.load(std::memory_order_acquire))
        return false;

    bool drained = true;
    {
        std::unique_lock<std::mutex> lk(m_pkt_mtx);
        if (m_worker_running)
        {
            if (m_first_gate.cancel())
                m_done_cv.notify_all();
            m_worker_drain_atomic.store(true, std::memory_order_release);
            if (m_pkt_wake_event)
                SetEvent(m_pkt_wake_event);
            if (m_soft_ll_wake_event)
                SetEvent(m_soft_ll_wake_event);
            if (m_pkt_count > 0u || m_worker_busy)
            {
                ++m_done_waiters;
                // 有上限等待（500ms）：防止模式切换时主线程与后台 Present() 经 HWND SendMessage 交叉死锁。
                drained = m_done_cv.wait_for(
                    lk, std::chrono::milliseconds(500),
                    [&]() { return (m_pkt_count == 0u && !m_worker_busy) || !m_worker_running; });
                --m_done_waiters;
                if (!drained)
                    XEFG_LOG_WARN("xefg DrainPresentThread timed out (500ms); refusing unsafe buffer release");
            }
            if (drained)
            {
                m_worker_drain_atomic.store(false, std::memory_order_release);
                if (m_pkt_wake_event)
                    ResetEvent(m_pkt_wake_event);
            }
        }
    }
    if (drained)
    {
        if (!FlushZeroCopyEvalFence())
            return false;
        if (m_shared)
        {
            std::lock_guard<std::mutex> slk(m_shared->state_mtx);
            m_shared->last_inputs_fence_value.store(0u, std::memory_order_release);
        }
    }
    return drained;
}

bool XeFgSwapChainProxy::StopPresentThread()
{
    if (m_shared && m_shared->process_detaching.load(std::memory_order_acquire))
    {
        m_worker_stop_atomic.store(true, std::memory_order_release);
        m_worker_drain_atomic.store(true, std::memory_order_release);
        if (m_pkt_wake_event)
            SetEvent(m_pkt_wake_event);
        return false;
    }

    // 串行化停机状态机：防止 sl_shutdown / sl_free_resources / Release 并发双重等待同一线程句柄。
    std::lock_guard<std::mutex> slk(m_stop_mtx);
    HANDLE h_worker = nullptr;
    bool self_thread = false;
    bool missing_handle_while_running = false;
    {
        std::lock_guard<std::mutex> lk(m_pkt_mtx);
        if (!m_worker_running && !m_worker_handle)
            return true;
        m_worker_stop = true;
        if (m_first_gate.cancel())
            m_done_cv.notify_all();
        m_worker_stop_atomic.store(true, std::memory_order_release);
        m_worker_drain_atomic.store(true, std::memory_order_release);
        if (m_worker_thread_id != 0u && GetCurrentThreadId() == m_worker_thread_id)
        {
            self_thread = true;
        }
        else if (!m_worker_handle && m_worker_running)
        {
            missing_handle_while_running = true;
        }
        else
        {
            h_worker = m_worker_handle;
            m_worker_handle = nullptr;
        }
    }
    if (m_pkt_wake_event)
        SetEvent(m_pkt_wake_event);
    if (m_soft_ll_wake_event)
        SetEvent(m_soft_ll_wake_event);
    m_pkt_cv.notify_all();
    if (self_thread || missing_handle_while_running || !h_worker)
        return false;

    const DWORD wr = WaitForSingleObject(h_worker, 2000);
    if (wr != WAIT_OBJECT_0)
    {
        XEFG_LOG_WARN("xefg StopPresentThread wait returned %lu; keeping handle pinned until worker exits",
                      static_cast<unsigned long>(wr));
        std::lock_guard<std::mutex> lk(m_pkt_mtx);
        m_worker_handle = h_worker;
        return false;
    }
    CloseHandle(h_worker);
    {
        std::lock_guard<std::mutex> lk(m_pkt_mtx);
        m_worker_handle = nullptr;
        m_worker_thread_id = 0u;
        m_worker_running = false;
        m_worker_stop = false;
        m_worker_stop_atomic.store(false, std::memory_order_relaxed);
        m_worker_drain_atomic.store(false, std::memory_order_relaxed);
        m_worker_busy = false;
        m_pkt_head = 0u;
        m_pkt_count = 0u;
        for (std::uint32_t s = 0; s < kEvalSlotCount; ++s)
            m_slots[s].busy = false;
        for (std::uint32_t i = 0; i < kMaxVirtualBuffers; ++i)
            m_virtual_busy[i] = false;
        m_head_queued_gen0_fv.store(0u, std::memory_order_relaxed);
        if (m_pkt_wake_event)
            ResetEvent(m_pkt_wake_event);
    }
    m_done_cv.notify_all();
    return true;
}

XeFgSwapChainProxy::DrainOutcome XeFgSwapChainProxy::DrainAndStopDetailed(bool permanent_shutdown)
{
    DrainOutcome out {};
    if (permanent_shutdown)
        m_shutting_down_proxy.store(true, std::memory_order_release);
    if (m_shared && m_shared->process_detaching.load(std::memory_order_acquire))
    {
        StopPresentThread();
        return out;
    }
    // 先持 m_eval_mtx 再停线程（遵循 m_eval_mtx -> m_stop_mtx -> m_pkt_mtx 锁序），
    // 与 PresentImpl 彻底串行，防止提前停线程导致 PresentImpl 抢入 PresentPacketSyncInline 或丢包。
    // 全屏退出统一由外层 D3D12SwapChainProxy 在 StateCallLockOwnerScope 重入守卫下完成，
    // 不在此处隐式调用 SetFullscreenState(FALSE) 以免重入外层 m_mutex。
    std::lock_guard<std::mutex> elk(m_eval_mtx);
    out.drained = DrainPresentThread();
    out.worker_stopped = StopPresentThread();
    if (out.worker_stopped)
    {
        out.gpu_idle = WaitGpuIdle();
        if (!out.gpu_idle && m_device && FAILED(m_device->GetDeviceRemovedReason()))
            out.device_removed = true;
    }
    return out;
}

bool XeFgSwapChainProxy::DrainAndStop(bool permanent_shutdown)
{
    const DrainOutcome out = DrainAndStopDetailed(permanent_shutdown);
    return out.worker_stopped && (out.gpu_idle || out.device_removed);
}

bool XeFgSwapChainProxy::ShutdownAndDrain()
{
    return DrainAndStop(true);
}

HRESULT XeFgSwapChainProxy::CopyResourceToRealBB(
    ID3D12Resource *src_res,
    UINT cmd_ring_idx,
    std::uint64_t wait_eval_fence_val,
    std::uint64_t wait_d2c_fence_val,
    std::uint64_t *out_fence_val)
{
    if (!m_real_swapchain || !src_res || !m_present_queue)
        return E_POINTER;

    const UINT real_idx = m_real_swapchain->GetCurrentBackBufferIndex();
    ID3D12Resource *real_bb = (real_idx < m_real_buf_count) ? m_real_bb[real_idx] : nullptr;
    bool temp_ref = false;
    if (!real_bb)
    {
        const HRESULT hr = m_real_swapchain->GetBuffer(real_idx, IID_PPV_ARGS(&real_bb));
        if (FAILED(hr) || !real_bb)
        {
            XEFG_LOG_ERR("xefg realSwapChain->GetBuffer(%u) failed hr=0x%08lX",
                         real_idx, static_cast<unsigned long>(hr));
            return FAILED(hr) ? hr : E_FAIL;
        }
        temp_ref = true;
    }

    if (m_present_alloc_fence[cmd_ring_idx] > 0u)
    {
        if (!WaitForFence(m_present_fence, m_present_fence_event, m_present_alloc_fence[cmd_ring_idx]))
        {
            if (temp_ref)
                real_bb->Release();
            return DXGI_ERROR_DEVICE_REMOVED;
        }
    }

    ID3D12CommandAllocator *alloc = m_present_alloc[cmd_ring_idx];
    ID3D12GraphicsCommandList *cl = m_present_list[cmd_ring_idx];
    HRESULT hr = alloc->Reset();
    if (SUCCEEDED(hr))
        hr = cl->Reset(alloc, nullptr);
    if (FAILED(hr))
    {
        if (temp_ref)
            real_bb->Release();
        return hr;
    }

    // src_res 处于 COMMON，D3D12 CopyResource 自动隐式提升并在 ExecuteCommandLists 结束衰落回 COMMON，
    // 省去冗余 barrier 以避免全屏 L2 缓存冲刷。
    D3D12_RESOURCE_BARRIER pre = make_transition(real_bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->ResourceBarrier(1, &pre);
    cl->CopyResource(real_bb, src_res);
    D3D12_RESOURCE_BARRIER post = make_transition(real_bb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    cl->ResourceBarrier(1, &post);
    hr = cl->Close();
    if (FAILED(hr))
    {
        if (temp_ref)
            real_bb->Release();
        return hr;
    }

    std::uint64_t fv = 0u;
    {
        std::lock_guard<std::mutex> qlk(m_dedicated_present_queue ? m_present_queue_mtx : m_queue_mtx);
        if (wait_d2c_fence_val > 0u && m_d2c_fence &&
            m_d2c_fence->GetCompletedValue() < wait_d2c_fence_val)
            m_present_queue->Wait(m_d2c_fence, wait_d2c_fence_val);
        if (wait_eval_fence_val > 0u && m_eval_fence &&
            m_eval_fence->GetCompletedValue() < wait_eval_fence_val)
            m_present_queue->Wait(m_eval_fence, wait_eval_fence_val);
        ID3D12CommandList *lists[] = { cl };
        m_present_queue->ExecuteCommandLists(1, lists);
        const std::uint64_t next_fv = m_present_fence_val + 1u;
        hr = m_present_queue->Signal(m_present_fence, next_fv);
        if (SUCCEEDED(hr))
        {
            fv = m_present_fence_val = next_fv;
            m_queue_untracked[2].store(false, std::memory_order_release);
        }
        else
        {
            m_queue_untracked[2].store(true, std::memory_order_release);
        }
    }
    if (FAILED(hr))
    {
        if (temp_ref)
            real_bb->Release();
        return hr;
    }
    m_present_alloc_fence[cmd_ring_idx] = fv;
    if (out_fence_val)
        *out_fence_val = fv;

    if (temp_ref)
        real_bb->Release();
    return S_OK;
}

void XeFgSwapChainProxy::WaitVirtualBackBufferFence(std::uint64_t copy_fv)
{
    if (copy_fv > 0u && m_present_fence && m_present_fence->GetCompletedValue() < copy_fv)
    {
        if (m_dedicated_present_queue && m_cmd_queue)
        {
            std::lock_guard<std::mutex> qlk(m_queue_mtx);
            m_cmd_queue->Wait(m_present_fence, copy_fv);
        }
        else
        {
            WaitForFence(m_present_fence, m_main_present_fence_event, copy_fv);
        }
    }
}

void XeFgSwapChainProxy::WaitVirtualBackBufferReady(std::uint32_t bb_idx)
{
    if (bb_idx >= kMaxVirtualBuffers)
        return;
    std::uint64_t copy_fv = 0u;
    {
        std::lock_guard<std::mutex> lk(m_pkt_mtx);
        copy_fv = m_virtual_copy_fence[bb_idx];
    }
    WaitVirtualBackBufferFence(copy_fv);
}

HRESULT XeFgSwapChainProxy::PresentRealWithTearingFallback(
    UINT sync_interval, UINT flags, bool auto_attach_tearing) noexcept
{
    if (m_hwnd != nullptr && !IsWindow(m_hwnd))
    {
        m_shutting_down_proxy.store(true, std::memory_order_release);
        return DXGI_ERROR_INVALID_CALL;
    }
    UINT p_flags = flags;
    const bool is_fs = m_is_fullscreen.load(std::memory_order_acquire);
    if (sync_interval > 0u || is_fs || !m_allow_tearing || (p_flags & DXGI_PRESENT_RESTART) != 0u)
    {
        p_flags &= ~DXGI_PRESENT_ALLOW_TEARING;
    }
    else if (auto_attach_tearing)
    {
        p_flags |= DXGI_PRESENT_ALLOW_TEARING;
    }

    HRESULT hr = m_real_swapchain->Present(sync_interval, p_flags);
    if (hr == DXGI_ERROR_INVALID_CALL && (p_flags & DXGI_PRESENT_ALLOW_TEARING) != 0u)
    {
        RefreshFullscreenState();
        p_flags &= ~DXGI_PRESENT_ALLOW_TEARING;
        hr = m_real_swapchain->Present(sync_interval, p_flags);
    }
    return hr;
}

void XeFgSwapChainProxy::UpdateLastPresentHr(HRESULT hr) noexcept
{
    if (!FAILED(hr) && hr != DXGI_STATUS_OCCLUDED)
        return;
    HRESULT cur = m_last_present_hr.load(std::memory_order_acquire);
    while (!FAILED(cur) || FAILED(hr))
    {
        if (m_last_present_hr.compare_exchange_weak(
                cur, hr, std::memory_order_acq_rel, std::memory_order_acquire))
            return;
    }
}

HRESULT XeFgSwapChainProxy::CopyAndPresentSync(
    ID3D12Resource *src_bb, std::uint32_t cur_bb_idx, UINT SyncInterval, UINT Flags)
{
    std::uint64_t d2c_val = 0u;
    if (m_dedicated_present_queue && m_cmd_queue && m_d2c_fence)
    {
        std::lock_guard<std::mutex> qlk(m_queue_mtx);
        const std::uint64_t next_dv = m_d2c_fence_val + 1u;
        if (SUCCEEDED(m_cmd_queue->Signal(m_d2c_fence, next_dv)))
            d2c_val = m_d2c_fence_val = next_dv;
    }
    const UINT ring_idx = (m_present_cmd_cursor++) % kPresentCmdCount;
    std::uint64_t copy_fv = 0u;
    HRESULT hr = CopyResourceToRealBB(src_bb, ring_idx, 0u, d2c_val, &copy_fv);
    if (FAILED(hr))
        return hr;

    if (cur_bb_idx < kMaxVirtualBuffers)
    {
        std::lock_guard<std::mutex> lk(m_pkt_mtx);
        m_virtual_copy_fence[cur_bb_idx] = copy_fv;
    }

    hr = PresentRealWithTearingFallback(SyncInterval, Flags, false);
    m_last_real_present_us = NowUs();
    return hr;
}

HRESULT XeFgSwapChainProxy::PresentPacketSyncInline(const PresentPacket &pkt)
{
    // 非独立 Present 队列回退路径（m_dedicated_present_queue == false）：
    // 在主线程同步完成生成帧与真实帧的拷贝与 Present，避免后台线程与主线程交错写入同一 m_cmd_queue。
    std::uint64_t last_gen_copy_fv = 0u;

    for (std::uint32_t g = 0; g < pkt.num_generated; ++g)
    {
        const UINT ring_idx = (m_present_cmd_cursor++) % kPresentCmdCount;
        std::uint64_t copy_fv = 0u;
        const HRESULT copy_hr = CopyResourceToRealBB(pkt.gen_res[g], ring_idx, pkt.gen_fence_val[g], 0u, &copy_fv);
        if (FAILED(copy_hr))
        {
            if (last_gen_copy_fv > 0u)
                m_slots[pkt.slot_idx].copy_fence_val = last_gen_copy_fv;
            if (pkt.final_fence_val > 0u)
                WaitForFence(m_eval_fence, m_eval_fence_event, pkt.final_fence_val);
            return copy_hr;
        }
        last_gen_copy_fv = copy_fv;
        m_slots[pkt.slot_idx].copy_fence_val = last_gen_copy_fv;
        const HRESULT p_hr = PresentRealWithTearingFallback(0u, 0u, true);
        if (FAILED(p_hr))
        {
            if (pkt.final_fence_val > 0u)
                WaitForFence(m_eval_fence, m_eval_fence_event, pkt.final_fence_val);
            return p_hr;
        }
    }
    m_slots[pkt.slot_idx].copy_fence_val = last_gen_copy_fv;

    std::uint64_t real_copy_fv = 0u;
    const bool skip_real = (pkt.only_interpolated && pkt.num_generated > 0u);
    if (!skip_real)
    {
        const UINT ring_idx = (m_present_cmd_cursor++) % kPresentCmdCount;
        const HRESULT copy_hr = CopyResourceToRealBB(pkt.real_bb, ring_idx, pkt.final_fence_val, 0u, &real_copy_fv);
        if (FAILED(copy_hr))
        {
            if (pkt.final_fence_val > 0u)
                WaitForFence(m_eval_fence, m_eval_fence_event, pkt.final_fence_val);
            return copy_hr;
        }
        m_virtual_copy_fence[pkt.virtual_bb_idx] = real_copy_fv;
        const HRESULT p_hr = PresentRealWithTearingFallback(pkt.sync_interval, pkt.flags, true);
        m_last_real_present_us = NowUs();
        return p_hr;
    }
    if (!WaitForFence(m_eval_fence, m_eval_fence_event, pkt.final_fence_val))
    {
        UpdateLastPresentHr(DXGI_ERROR_DEVICE_HUNG);
        return DXGI_ERROR_DEVICE_HUNG;
    }
    m_virtual_copy_fence[pkt.virtual_bb_idx] = 0u;
    return S_OK;
}

// 只等首图，不等整组呈现。预算从入队起算，包含驱动 Sleep，超时仅取消本次节流。
void XeFgSwapChainProxy::WaitForFirstGenerated() noexcept
{
    std::unique_lock<std::mutex> lk(m_pkt_mtx);
    const auto ticket = m_first_gate.take(GetCurrentThreadId());
    if (!ticket.fence)
        return;
    (void)m_done_cv.wait_until(lk, ticket.deadline, [&]()
    {
        return m_first_gate.pending.fence != ticket.fence || !m_worker_running || m_worker_stop ||
               m_worker_stop_atomic.load(std::memory_order_acquire) ||
               m_worker_drain_atomic.load(std::memory_order_acquire) ||
               m_shutting_down_proxy.load(std::memory_order_acquire);
    });
    m_first_gate.finish(ticket.fence);
}

void XeFgSwapChainProxy::WaitSoftLowLatency(SoftLlMode mode, std::uint32_t max_output_fps) noexcept
{
    const double start_us = NowUs();
    const bool want_jit = (mode == SoftLlMode::JitOnly || mode == SoftLlMode::JitAndCap);
    const std::uint32_t cap_fps =
        (mode == SoftLlMode::CapOnly || mode == SoftLlMode::JitAndCap) ? max_output_fps : 0u;

    SoftLowLatencyController::SleepPlan plan {};
    bool should_sleep = false;
    bool instant_early_wake = false;
    {
        std::lock_guard<std::mutex> lk(m_pkt_mtx);
        m_soft_ll_stats.last_mode = mode;
        m_soft_ll_stats.last_cap_fps = cap_fps;
        if (mode == SoftLlMode::Off)
        {
            m_soft_ll.reset();
            m_soft_ll.on_sleep_complete(0.0, start_us, false);
            m_soft_ll_idle_abort_armed = false;
            ++m_soft_ll_stats.sleep_samples;
            return;
        }
        const std::uint32_t mult = m_shared
                                       ? m_shared->active_multiplier.load(std::memory_order_acquire)
                                       : 1u;
        const bool stopping = m_worker_stop ||
                              m_worker_stop_atomic.load(std::memory_order_acquire) ||
                              m_worker_drain_atomic.load(std::memory_order_acquire) ||
                              m_shutting_down_proxy.load(std::memory_order_acquire) ||
                              (m_shared && (m_shared->shutting_down.load(std::memory_order_acquire) ||
                                            m_shared->process_detaching.load(std::memory_order_acquire)));
        if (stopping)
        {
            m_soft_ll_idle_abort_armed = false;
            m_soft_ll.on_sleep_complete(0.0, start_us, true);
            return;
        }
        // 方案 2（JIT 背压转移）依赖独立后台呈现线程；方案 4（软件限帧）不依赖后台线程，
        // 即使处于 1x（无 FG）或同步内联回退路径（!m_worker_running）也必须照常生效。
        const bool has_worker = m_worker_running;
        const bool eff_want_jit = want_jit && has_worker;
        plan = m_soft_ll.plan_sleep(start_us, eff_want_jit, cap_fps, mult);

        if (plan.planned_sleep_us > 150.0)
        {
            if (has_worker && plan.allow_idle_abort && m_pkt_count == 0u && !m_worker_busy)
            {
                instant_early_wake = true;
            }
            else if (m_soft_ll_timer != nullptr || plan.cap_dominant)
            {
                m_soft_ll_idle_abort_armed = has_worker && plan.allow_idle_abort;
                if (m_soft_ll_wake_event)
                    ResetEvent(m_soft_ll_wake_event);
                should_sleep = true;
            }
        }
    }

    bool interrupted = instant_early_wake;
    bool wait_aborted = false;
    if (should_sleep)
    {
        // 纯方案 2（JIT）无需尾部自旋（零额外 CPU 压力，误差由安全垫吸收）；
        // 方案 4（限帧主导）提前 120us 唤醒并用极短 _mm_pause 对齐，保证限帧帧时间直线度。
        const double spin_tail_us = plan.cap_dominant ? 120.0 : 0.0;
        bool timer_failed = (m_soft_ll_timer == nullptr);
        while (true)
        {
            if (m_worker_stop_atomic.load(std::memory_order_acquire) ||
                m_worker_drain_atomic.load(std::memory_order_acquire) ||
                m_shutting_down_proxy.load(std::memory_order_acquire) ||
                (m_shared && (m_shared->shutting_down.load(std::memory_order_acquire) ||
                              m_shared->process_detaching.load(std::memory_order_acquire))))
            {
                interrupted = true;
                break;
            }
            const double now = NowUs();
            const double rem = plan.target_us - now;
            if (rem <= spin_tail_us)
                break;

            if (!timer_failed && m_soft_ll_timer != nullptr)
            {
                const double sleep_us =
                    std::min(rem - spin_tail_us, SoftLowLatencyController::kMaxSleepSliceUs);
                if (sleep_us <= 100.0)
                    break;
                LARGE_INTEGER due {};
                due.QuadPart = -static_cast<LONGLONG>(sleep_us * 10.0);
                if (!SetWaitableTimer(m_soft_ll_timer, &due, 0, nullptr, nullptr, FALSE))
                {
                    // 高精度定时器设置失败：降级为可中断 1ms 粗等（绝不直接跌入长周期满核自旋）。
                    timer_failed = true;
                    continue;
                }

                if (m_soft_ll_wake_event)
                {
                    HANDLE handles[2] = { m_soft_ll_timer, m_soft_ll_wake_event };
                    const DWORD wr = WaitForMultipleObjects(2, handles, FALSE, 120);
                    if (wr == WAIT_OBJECT_0 + 1)
                    {
                        CancelWaitableTimer(m_soft_ll_timer);
                        interrupted = true;
                        break;
                    }
                    if (wr != WAIT_OBJECT_0 && wr != WAIT_TIMEOUT)
                    {
                        CancelWaitableTimer(m_soft_ll_timer);
                        wait_aborted = true;
                        break;
                    }
                }
                else
                {
                    const DWORD wr = WaitForSingleObject(m_soft_ll_timer, 120);
                    if (wr != WAIT_OBJECT_0 && wr != WAIT_TIMEOUT)
                    {
                        CancelWaitableTimer(m_soft_ll_timer);
                        wait_aborted = true;
                        break;
                    }
                }
                continue;
            }

            // 降级路径：每次最多粗等 1ms 并保留退出/排空唤醒，剩余 <=2ms 时退出循环。
            if (rem > 2000.0)
            {
                if (m_soft_ll_wake_event)
                {
                    const DWORD wr = WaitForSingleObject(m_soft_ll_wake_event, 1);
                    if (wr == WAIT_OBJECT_0)
                    {
                        interrupted = true;
                        break;
                    }
                    if (wr != WAIT_TIMEOUT)
                    {
                        wait_aborted = true;
                        break;
                    }
                }
                else
                {
                    Sleep(1);
                }
                continue;
            }
            break;
        }

        // 尾部微调自旋硬上限 2ms，彻底杜绝任何定时失败路径演变为长周期忙等。
        const double spin_rem = plan.target_us - NowUs();
        if (!interrupted && !wait_aborted && plan.cap_dominant && spin_rem > 0.0 && spin_rem <= 2000.0)
        {
            while (NowUs() < plan.target_us)
            {
                if (m_worker_stop_atomic.load(std::memory_order_relaxed) ||
                    m_worker_drain_atomic.load(std::memory_order_acquire) ||
                    m_shutting_down_proxy.load(std::memory_order_relaxed) ||
                    (m_shared && (m_shared->shutting_down.load(std::memory_order_relaxed) ||
                                  m_shared->process_detaching.load(std::memory_order_relaxed))))
                {
                    interrupted = true;
                    break;
                }
                for (int k = 0; k < 16; ++k)
                    _mm_pause();
            }
        }
    }

    const double wake_us = NowUs();
    const double actual_slept = std::max(0.0, wake_us - start_us);
    {
        std::lock_guard<std::mutex> lk(m_pkt_mtx);
        m_soft_ll_idle_abort_armed = false;
        m_soft_ll.on_sleep_complete(actual_slept, wake_us, interrupted);
        m_soft_ll_stats.sleep_sum_us += actual_slept;
        ++m_soft_ll_stats.sleep_samples;
        if (interrupted)
            ++m_soft_ll_stats.early_wakes;
    }
}

void XeFgSwapChainProxy::PresentThreadMain()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    XEFG_LOG_INFO("xefg present_worker started");

    m_last_gen0_ready_us = 0.0;
    m_gpu_period_us = 0.0;
    m_gpu_period_atomic_us.store(0.0, std::memory_order_relaxed);
    m_gpu_dt_count = 0u;
    m_gpu_dt_cursor = 0u;

    std::uint64_t stat_base_frames = 0u;
    std::uint64_t stat_real_presents = 0u;
    std::uint64_t stat_gpu_wait_hits = 0u;
    std::uint64_t stat_wake_aborts = 0u;
    std::uint64_t stat_early_gen0 = 0u;
    double stat_window_start_us = 0.0;
    double stat_min_gap_us = 1e9;
    double stat_max_gap_us = 0.0;
    FourPace four;
    double gen1_late_ema_us = 0.0;
    std::uint32_t last_phase_mult = 0u;

    auto record_present_gap = [&](double now_us) {
        if (m_last_real_present_us > 0.0)
        {
            const double gap = now_us - m_last_real_present_us;
            if (gap > 50.0 && gap < 150000.0)
            {
                if (gap < stat_min_gap_us) stat_min_gap_us = gap;
                if (gap > stat_max_gap_us) stat_max_gap_us = gap;
            }
        }
        m_last_real_present_us = now_us;
        ++stat_real_presents;
    };

    while (true)
    {
        PresentPacket pkt {};
        bool notify_after_pop = false;
        bool watch_first = false;
        {
            std::unique_lock<std::mutex> lk(m_pkt_mtx);
            m_pkt_cv.wait(lk, [&]() { return m_worker_stop || m_pkt_count > 0u; });
            if (m_worker_stop && m_pkt_count == 0u)
                break;
            pkt = m_pkt_ring[m_pkt_head];
            watch_first = pkt.fixed_four && pkt.gen_fence_val[0] != 0u &&
                          m_first_gate.pending.fence == pkt.gen_fence_val[0];
            m_pkt_head = (m_pkt_head + 1u) % kPktRingCap;
            --m_pkt_count;
            const std::uint64_t next_gen0 =
                (m_pkt_count > 0u && m_pkt_ring[m_pkt_head].num_generated > 0u)
                    ? m_pkt_ring[m_pkt_head].gen_fence_val[0]
                    : 0ull;
            m_head_queued_gen0_fv.store(next_gen0, std::memory_order_release);
            m_worker_busy = true;
            notify_after_pop = (m_done_waiters > 0u);
        }
        if (notify_after_pop)
            m_done_cv.notify_all();

        const std::uint32_t total_presents =
            pkt.num_generated + (pkt.only_interpolated && pkt.num_generated > 0u ? 0u : 1u);

        // 0) 后台线程等待 gen[0]，在开始排帧前唤醒可能正在等待的 Reflex 生产线程。
        bool waited_for_gen0 = false;
        bool fence_ok = true;
        if (pkt.num_generated > 0u && pkt.gen_fence_val[0] > 0u && m_eval_fence)
        {
            if (m_eval_fence->GetCompletedValue() < pkt.gen_fence_val[0])
            {
                waited_for_gen0 = true;
                fence_ok = WaitForFence(m_eval_fence, m_worker_eval_event, pkt.gen_fence_val[0]);
            }
            else
            {
                ++stat_early_gen0;
            }
        }

        const double ready_us = NowUs();
        if (watch_first)
        {
            // 等待期间可能已有新组入队。失败时也结束节流，保留原有设备错误处理。
            bool wake = false;
            {
                std::lock_guard<std::mutex> lk(m_pkt_mtx);
                wake = m_first_gate.finish(pkt.gen_fence_val[0]);
            }
            if (wake)
                m_done_cv.notify_all();
        }
        if (stat_window_start_us == 0.0)
            stat_window_start_us = ready_us;

        if (pkt.num_generated > 0u && m_last_gen0_ready_us > 0.0)
        {
            const double gpu_dt = ready_us - m_last_gen0_ready_us;
            const double max_gpu_dt_us = std::clamp(
                std::max(50000.0, m_active_cap_period_us.load(std::memory_order_relaxed) * 1.25),
                50000.0, 650000.0);
            if (gpu_dt >= 1500.0 && gpu_dt <= max_gpu_dt_us)
            {
                m_gpu_dt_history[m_gpu_dt_cursor] = gpu_dt;
                m_gpu_dt_cursor = (m_gpu_dt_cursor + 1u) % kDtWindowSize;
                if (m_gpu_dt_count < kDtWindowSize)
                    ++m_gpu_dt_count;

                double filtered = gpu_dt;
                if (m_gpu_dt_count >= 4u)
                {
                    double sum = 0.0, lo = m_gpu_dt_history[0], hi = m_gpu_dt_history[0];
                    for (std::uint32_t k = 0; k < m_gpu_dt_count; ++k)
                    {
                        const double v = m_gpu_dt_history[k];
                        sum += v;
                        if (v < lo) lo = v;
                        if (v > hi) hi = v;
                    }
                    filtered = (sum - lo - hi) / static_cast<double>(m_gpu_dt_count - 2u);
                }
                m_gpu_period_us = (m_gpu_period_us <= 0.0) ? filtered : (m_gpu_period_us * 0.50 + filtered * 0.50);
                m_gpu_period_atomic_us.store(m_gpu_period_us, std::memory_order_relaxed);
            }
        }
        if (pkt.num_generated > 0u)
            m_last_gen0_ready_us = ready_us;

        double base_period_us = (m_gpu_period_us > 1500.0) ? m_gpu_period_us : pkt.dt_real_us;
        if (!waited_for_gen0 && pkt.num_generated > 0u)
            base_period_us = std::min(base_period_us, pkt.dt_real_us) * 0.94;

        double step_us = (total_presents > 1u)
            ? std::clamp((base_period_us * 0.98) / static_cast<double>(total_presents), 350.0, 100000.0)
            : 0.0;

        // 2026-12-30（固定 3×/4× 跨组长短帧）：使用入队时的模式，避免切档后用新倍率处理旧组。
        const bool pace_group = pkt.fixed_group_pace && fence_ok &&
            !m_worker_drain_atomic.load(std::memory_order_acquire) && !IsTrueBacklog();
        FourPace::Plan plan {};
        if (pace_group)
        {
            plan = four.begin(ready_us, m_last_real_present_us, pkt.dt_real_us,
                              waited_for_gen0, pkt.num_generated + 1u);
            base_period_us = four.period; // 日志记录实际采用的周期，step 另含相位纠偏。
            step_us = plan.step;
        }
        else
            four.reset();
        bool pacing_aborted = false;
        bool failed_packet = false;
        double planned_real = 0.0;

        std::uint64_t last_gen_copy_fv = 0u;
        double anchor_us = ready_us;
        double last_pkt_present_us = 0.0;
        bool had_late_gen = false;
        double applied_phase_us = 0.0;

        auto report_present_result = [&](HRESULT hr)
        {
            if (FAILED(hr))
                failed_packet = true;
            UpdateLastPresentHr(hr);
            if (FAILED(hr) && m_shared)
            {
                sl::PFunOnAPIErrorCallback *cb = nullptr;
                {
                    std::lock_guard<std::mutex> slk(m_shared->state_mtx);
                    cb = m_shared->dlssg_opts.on_error_callback;
                }
                if (cb)
                {
                    sl::APIError err {};
                    err.hres = hr;
                    cb(err);
                }
            }
        };

        if (pkt.num_generated != last_phase_mult)
        {
            last_phase_mult = pkt.num_generated;
            gen1_late_ema_us = 0.0;
        }
        if (pkt.num_generated < 2u || pace_group)
            gen1_late_ema_us = 0.0;

        // 1) 呈递全部生成帧 0..N-1（绝不丢弃生成帧）
        // 睡前预提交 4K CopyResource 到独立 Present 队列，使拷贝与节拍等待 100% 重叠，醒后直达 Present。
        for (std::uint32_t g = 0; g < pkt.num_generated; ++g)
        {
            if (m_shared && m_shared->shutting_down.load(std::memory_order_relaxed))
                break;

            const UINT ring_idx = (m_present_cmd_cursor++) % kPresentCmdCount;
            std::uint64_t copy_fv = 0u;
            const HRESULT copy_hr =
                CopyResourceToRealBB(pkt.gen_res[g], ring_idx, pkt.gen_fence_val[g], 0u, &copy_fv);
            const bool copy_ok = SUCCEEDED(copy_hr);
            if (copy_ok)
                last_gen_copy_fv = copy_fv;
            else
                report_present_result(copy_hr);

            double target_g_us = 0.0;
            if (g == 0u)
            {
                if (pace_group)
                {
                    if (plan.first > NowUs() && PreciseSleepOrWake(plan.first, true))
                    {
                        pacing_aborted = true;
                        ++stat_wake_aborts;
                    }
                    // 睡眠超调只在超过一拍的 15% 时重置，正常的唤醒误差不累计。
                    anchor_us = std::max(plan.first, NowUs() - 0.15 * step_us);
                    target_g_us = anchor_us;
                }
                else if (!waited_for_gen0 && m_last_real_present_us > 0.0 && step_us > 0.0)
                {
                    const double target = m_last_real_present_us + step_us;
                    const double now = NowUs();
                    if (target > now && (target - now) <= step_us * 1.15)
                    {
                        if (PreciseSleepOrWake(target, true))
                            ++stat_wake_aborts;
                    }
                }
                else if (waited_for_gen0 && pkt.num_generated >= 2u &&
                         gen1_late_ema_us >= 250.0 && step_us > 0.0 && !IsTrueBacklog())
                {
                    // 高倍率持续 g=1 晚点时的自适应首拍微相位平滑：把 gen[0]->gen[1] 空洞温和均摊到首拍前；
                    // 一旦 gwait=0（A 卡稳态或 2x/3x）gen1_late_ema_us 迅速归零，零延迟副作用。
                    const double planned_phase_us = std::min(gen1_late_ema_us * 0.50, step_us * 0.40);
                    const double target = ready_us + planned_phase_us;
                    const double now = NowUs();
                    if (target > now && (target - now) <= step_us * 0.50)
                    {
                        if (PreciseSleepOrWake(target, true))
                            ++stat_wake_aborts;
                    }
                    anchor_us = NowUs();
                    applied_phase_us = std::clamp(anchor_us - ready_us, 0.0, planned_phase_us);
                    target_g_us = anchor_us;
                }
                if (target_g_us == 0.0)
                {
                    anchor_us = NowUs();
                    target_g_us = anchor_us;
                }
            }
            else if (step_us > 0.0)
            {
                double target = anchor_us + step_us * static_cast<double>(g);
                // 固定 3×/4× 纠偏时也要防止相邻两拍连发，其他档仍只在 GPU 晚到后限制最短间隔。
                if ((pace_group || had_late_gen) && last_pkt_present_us > 0.0 && !IsTrueBacklog())
                {
                    const double min_target = last_pkt_present_us + step_us * 0.78;
                    if (min_target > target)
                        target = min_target;
                }
                target_g_us = target;
                const double now = NowUs();
                if (!pacing_aborted && target > now && target - now <= step_us * 2.0 &&
                    PreciseSleepOrWake(target, true))
                {
                    pacing_aborted = pace_group;
                    ++stat_wake_aborts;
                }
            }

            if (m_shared && m_shared->shutting_down.load(std::memory_order_relaxed))
                break;

            // 仅在 g >= 1 确实发生 GPU 晚点(gwait > 0)时于后台线程等待生成帧就绪后再 Present，
            // 避免提前入队导致与下一拍在 GPU 上背靠背输出形成长-短锯齿（gwait=0 路径零开销）。
            const bool eval_incomplete = (m_eval_fence && pkt.gen_fence_val[g] > 0u &&
                                          m_eval_fence->GetCompletedValue() < pkt.gen_fence_val[g]);
            if (eval_incomplete)
            {
                ++stat_gpu_wait_hits;
                if (g >= 1u && !m_worker_drain_atomic.load(std::memory_order_acquire) &&
                    !m_worker_stop_atomic.load(std::memory_order_relaxed))
                {
                    if (!WaitForFence(m_eval_fence, m_worker_eval_event, pkt.gen_fence_val[g]))
                        fence_ok = false;
                    had_late_gen = true;
                    const double actual_us = NowUs();
                    if (target_g_us > 0.0 && actual_us > target_g_us && step_us > 0.0)
                    {
                        const double late_us = actual_us - target_g_us;
                        anchor_us += late_us * 0.85;
                        if (g == 1u)
                        {
                            const double raw_late = std::min(late_us + applied_phase_us, step_us * 0.65);
                            gen1_late_ema_us = gen1_late_ema_us * 0.85 + raw_late * 0.15;
                        }
                    }
                }
            }
            else if (g == 1u && gen1_late_ema_us > 0.0)
            {
                // gen[1] 准时到达时快速衰减首拍偏置直至归零
                gen1_late_ema_us *= 0.70;
                if (gen1_late_ema_us < 150.0)
                    gen1_late_ema_us = 0.0;
            }

            if (copy_ok)
            {
                const HRESULT hr = PresentRealWithTearingFallback(0u, 0u, true);
                report_present_result(hr);
                const double presented_us = NowUs();
                last_pkt_present_us = presented_us;
                record_present_gap(presented_us);
                if (g == 0u && pkt.wake_us > 0.0)
                {
                    const double in2g0 = presented_us - pkt.wake_us;
                    if (in2g0 > 0.0 && in2g0 < 1000000.0)
                    {
                        std::lock_guard<std::mutex> lk(m_pkt_mtx);
                        m_soft_ll_stats.in2g0_sum_us += in2g0;
                        ++m_soft_ll_stats.in2g0_samples;
                    }
                }
            }
        }

        // 生成帧拷贝提交后立即归还评估槽，释放主线程流水线（仅当主线程在等时唤醒）
        bool notify_after_slot = false;
        {
            std::lock_guard<std::mutex> lk(m_pkt_mtx);
            m_slots[pkt.slot_idx].copy_fence_val = last_gen_copy_fv;
            m_slots[pkt.slot_idx].busy = false;
            notify_after_slot = (m_done_waiters > 0u);
        }
        if (notify_after_slot)
            m_done_cv.notify_all();

        // 2) 在锁相末拍 anchor + N * step 呈递真实帧（同样睡前预提交 4K CopyResource，醒后直达 Present）
        std::uint64_t real_copy_fv = 0u;
        bool real_bb_wait_ok = true;
        const bool skip_real = (pkt.only_interpolated && pkt.num_generated > 0u);
        if (!skip_real && (!m_shared || !m_shared->shutting_down.load(std::memory_order_relaxed)))
        {
            const UINT ring_idx = (m_present_cmd_cursor++) % kPresentCmdCount;
            const HRESULT real_copy_hr =
                CopyResourceToRealBB(pkt.real_bb, ring_idx, pkt.final_fence_val, 0u, &real_copy_fv);
            const bool real_copy_ok = SUCCEEDED(real_copy_hr);
            if (!real_copy_ok)
                report_present_result(real_copy_hr);

            if (pkt.num_generated > 0u && step_us > 0.0)
            {
                double target = anchor_us + step_us * static_cast<double>(pkt.num_generated);
                planned_real = target;
                if ((pace_group || had_late_gen) && last_pkt_present_us > 0.0 && !IsTrueBacklog())
                {
                    const double min_target = last_pkt_present_us + step_us * 0.78;
                    if (min_target > target)
                        target = min_target;
                }
                const double now = NowUs();
                if (!pacing_aborted && target > now && target - now <= step_us * 2.0 &&
                    PreciseSleepOrWake(target, true))
                {
                    pacing_aborted = pace_group;
                    ++stat_wake_aborts;
                }
            }

            if (real_copy_ok && (!m_shared || !m_shared->shutting_down.load(std::memory_order_relaxed)))
            {
                const HRESULT hr = PresentRealWithTearingFallback(pkt.sync_interval, pkt.flags, true);
                report_present_result(hr);
                const double real_presented_us = NowUs();
                record_present_gap(real_presented_us);
                if (pkt.wake_us > 0.0)
                {
                    const double in2real = real_presented_us - pkt.wake_us;
                    if (in2real > 0.0 && in2real < 1000000.0)
                    {
                        std::lock_guard<std::mutex> lk(m_pkt_mtx);
                        m_soft_ll_stats.in2real_sum_us += in2real;
                        ++m_soft_ll_stats.in2real_samples;
                    }
                }
            }
            else if (!real_copy_ok)
            {
                // 拷贝失败时 real_copy_fv == 0，先等待 m_eval_fence 确保 EvaluateFeature 已读完 virtual_bb。
                if (!WaitForFence(m_eval_fence, m_worker_eval_event, pkt.final_fence_val))
                {
                    real_bb_wait_ok = false;
                    report_present_result(DXGI_ERROR_DEVICE_HUNG);
                }
            }
        }
        else
        {
            if (!WaitForFence(m_eval_fence, m_worker_eval_event, pkt.final_fence_val))
            {
                real_bb_wait_ok = false;
                report_present_result(DXGI_ERROR_DEVICE_HUNG);
            }
        }

        if (pace_group)
        {
            if (pacing_aborted || !fence_ok || failed_packet || !real_bb_wait_ok || planned_real <= 0.0 ||
                m_worker_drain_atomic.load(std::memory_order_acquire) || IsTrueBacklog())
                four.reset();
            else
                four.finish(planned_real, m_last_real_present_us, step_us);
        }

        if (++stat_base_frames >= 300u)
        {
            const double win_sec = (NowUs() - stat_window_start_us) / 1000000.0;
            if (win_sec > 0.1)
            {
                XEFG_LOG_DBG(
                    "xefg pacing mult=%ux base=%.1f out=%.1f period=%.2fms step=%.2fms gap=[%.2f..%.2f]ms gwait=%llu abort=%llu early0=%llu pq=%d",
                    pkt.num_generated + 1u,
                    static_cast<double>(stat_base_frames) / win_sec,
                    static_cast<double>(stat_real_presents) / win_sec,
                    base_period_us / 1000.0,
                    step_us / 1000.0,
                    (stat_min_gap_us < 1e8 ? stat_min_gap_us : 0.0) / 1000.0,
                    stat_max_gap_us / 1000.0,
                    static_cast<unsigned long long>(stat_gpu_wait_hits),
                    static_cast<unsigned long long>(stat_wake_aborts),
                    static_cast<unsigned long long>(stat_early_gen0),
                    m_dedicated_present_queue ? 1 : 0);

                SoftLlTelemetry sll_snap {};
                {
                    std::lock_guard<std::mutex> lk(m_pkt_mtx);
                    sll_snap = m_soft_ll_stats;
                    m_soft_ll_stats.sleep_sum_us = 0.0;
                    m_soft_ll_stats.sleep_samples = 0u;
                    m_soft_ll_stats.pw_sum_us = 0.0;
                    m_soft_ll_stats.pw_samples = 0u;
                    m_soft_ll_stats.in2g0_sum_us = 0.0;
                    m_soft_ll_stats.in2g0_samples = 0u;
                    m_soft_ll_stats.in2real_sum_us = 0.0;
                    m_soft_ll_stats.in2real_samples = 0u;
                    m_soft_ll_stats.bubble_hits = 0u;
                    m_soft_ll_stats.early_wakes = 0u;
                }
                const double avg_sleep = sll_snap.sleep_samples > 0u
                    ? (sll_snap.sleep_sum_us / static_cast<double>(sll_snap.sleep_samples)) / 1000.0 : 0.0;
                const double avg_pw = sll_snap.pw_samples > 0u
                    ? (sll_snap.pw_sum_us / static_cast<double>(sll_snap.pw_samples)) / 1000.0 : 0.0;
                const double avg_in2g0 = sll_snap.in2g0_samples > 0u
                    ? (sll_snap.in2g0_sum_us / static_cast<double>(sll_snap.in2g0_samples)) / 1000.0 : 0.0;
                const double avg_in2real = sll_snap.in2real_samples > 0u
                    ? (sll_snap.in2real_sum_us / static_cast<double>(sll_snap.in2real_samples)) / 1000.0 : 0.0;
                XEFG_LOG_DBG(
                    "xefg soft_ll mode=%s cap=%u mult=%ux sleep=%.2fms pw=%.2fms margin=%.2fms in2g0=%.2fms in2real=%.2fms bubble=%llu early_wake=%llu",
                    soft_ll_mode_name(sll_snap.last_mode),
                    sll_snap.last_cap_fps,
                    pkt.num_generated + 1u,
                    avg_sleep,
                    avg_pw,
                    sll_snap.last_margin_us / 1000.0,
                    avg_in2g0,
                    avg_in2real,
                    static_cast<unsigned long long>(sll_snap.bubble_hits),
                    static_cast<unsigned long long>(sll_snap.early_wakes));
            }
            stat_base_frames = 0u;
            stat_real_presents = 0u;
            stat_gpu_wait_hits = 0u;
            stat_wake_aborts = 0u;
            stat_early_gen0 = 0u;
            stat_window_start_us = NowUs();
            stat_min_gap_us = 1e9;
            stat_max_gap_us = 0.0;
        }

        // 3) 归还虚拟后缓冲（受 m_virtual_copy_fence 保护，仅当主线程在等时唤醒）
        bool notify_after_bb = false;
        {
            std::lock_guard<std::mutex> lk(m_pkt_mtx);
            if (real_bb_wait_ok)
                m_virtual_copy_fence[pkt.virtual_bb_idx] = real_copy_fv;
            m_virtual_busy[pkt.virtual_bb_idx] = false;
            m_worker_busy = false;
            // 若此前 DrainPresentThread 超时残留了 drain 标志，在队列彻底排空且无等待者时自动复位，防永久劣化节拍器；
            // 仅在确实处于 drain 态时触发，稳态零内核 ResetEvent 调用。
            if (m_pkt_count == 0u && m_done_waiters == 0u && !m_worker_stop &&
                m_worker_drain_atomic.load(std::memory_order_relaxed))
            {
                m_worker_drain_atomic.store(false, std::memory_order_release);
                if (m_pkt_wake_event)
                    ResetEvent(m_pkt_wake_event);
            }
            if (m_pkt_count == 0u && !m_worker_busy && m_soft_ll_idle_abort_armed)
            {
                m_soft_ll_idle_abort_armed = false;
                // 在 m_pkt_mtx 锁内置位，避免解锁后与下一帧 WaitSoftLowLatency 的 ResetEvent 交错造成跨帧误唤醒。
                if (m_soft_ll_wake_event)
                    SetEvent(m_soft_ll_wake_event);
            }
            notify_after_bb = (m_done_waiters > 0u);
        }
        if (notify_after_bb)
            m_done_cv.notify_all();
    }

    {
        std::lock_guard<std::mutex> lk(m_pkt_mtx);
        m_worker_running = false;
        m_worker_busy = false;
        m_pkt_head = 0u;
        m_pkt_count = 0u;
        for (std::uint32_t s = 0; s < kEvalSlotCount; ++s)
            m_slots[s].busy = false;
        for (std::uint32_t i = 0; i < kMaxVirtualBuffers; ++i)
            m_virtual_busy[i] = false;
        m_head_queued_gen0_fv.store(0u, std::memory_order_relaxed);
    }
    m_done_cv.notify_all();
    XEFG_LOG_INFO("xefg present_worker stopped");
}

float XeFgSwapChainProxy::DetectDisplayRefreshRate()
{
    if (m_cached_refresh_hz > 10.0f)
        return m_cached_refresh_hz;

    DEVMODEW dm {};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency >= 30u)
        m_cached_refresh_hz = static_cast<float>(dm.dmDisplayFrequency);
    else
        m_cached_refresh_hz = 120.0f;
    return m_cached_refresh_hz;
}

std::uint32_t XeFgSwapChainProxy::ResolveFrameGenCount(
    const DlssgRuntimeOptions &opts,
    std::uint32_t active_cap_fps,
    bool cap_dominant)
{
    if (opts.mode == sl::DLSSGMode::eDynamic)
    {
        const double raw_target_fps = (std::isfinite(opts.dynamic_target_fps) && opts.dynamic_target_fps > 1.0f)
            ? static_cast<double>(opts.dynamic_target_fps)
            : static_cast<double>(DetectDisplayRefreshRate());
        const DynamicMfgController::ResolveResult res =
            m_dynamic_mfg.resolve(raw_target_fps, active_cap_fps, cap_dominant, kMaxGeneratedFrames);
        if (res.switched)
        {
            XEFG_LOG_INFO("xefg dynamic_mfg switch %ux -> %ux (base=%.1f target=%.1f cap=%u)",
                          res.prev_num_generated + 1u,
                          res.num_generated + 1u,
                          res.base_fps,
                          res.effective_target_fps,
                          active_cap_fps);
        }
        return res.num_generated;
    }

    return std::clamp(opts.num_frames_to_generate, 1u, kMaxGeneratedFrames);
}

HRESULT XeFgSwapChainProxy::PresentImpl(UINT SyncInterval, UINT Flags)
{
    std::lock_guard<std::mutex> eval_lk(m_eval_mtx);

    if (Flags & DXGI_PRESENT_TEST)
    {
        if (!DrainPresentThread())
            return DXGI_ERROR_DEVICE_HUNG;
        return m_real_swapchain->Present(SyncInterval, Flags);
    }
    if (!m_virtual_initialized || !m_virtual_bb[m_virtual_idx])
    {
        if (!FlushZeroCopyEvalFence())
            return DXGI_ERROR_DEVICE_HUNG;
        if (m_shared)
        {
            std::lock_guard<std::mutex> slk(m_shared->state_mtx);
            m_shared->last_inputs_fence_value.store(0u, std::memory_order_release);
        }
        // 虚拟后缓冲未就绪直通路径：若真实交换链挂在私有 m_present_queue，必须插入跨队列 Fence 同步。
        if (m_dedicated_present_queue && m_cmd_queue && m_d2c_fence && m_present_queue)
        {
            std::uint64_t d2c_val = 0u;
            {
                std::lock_guard<std::mutex> qlk(m_queue_mtx);
                const std::uint64_t next_dv = m_d2c_fence_val + 1u;
                if (SUCCEEDED(m_cmd_queue->Signal(m_d2c_fence, next_dv)))
                    d2c_val = m_d2c_fence_val = next_dv;
            }
            if (d2c_val > 0u)
            {
                std::lock_guard<std::mutex> plk(m_present_queue_mtx);
                m_present_queue->Wait(m_d2c_fence, d2c_val);
            }
        }
        return PresentRealWithTearingFallback(SyncInterval, Flags, false);
    }

    if (m_last_present_hr.load(std::memory_order_relaxed) != S_OK)
    {
        const HRESULT prev_hr = m_last_present_hr.exchange(S_OK, std::memory_order_acq_rel);
        if (FAILED(prev_hr))
        {
            DrainPresentThread();
            if (m_device)
            {
                const HRESULT rem = m_device->GetDeviceRemovedReason();
                if (FAILED(rem))
                    return rem;
            }
            return prev_hr;
        }
        if (prev_hr == DXGI_STATUS_OCCLUDED)
        {
            if (!DrainPresentThread())
                return DXGI_ERROR_DEVICE_HUNG;
            return m_real_swapchain->Present(SyncInterval, DXGI_PRESENT_TEST);
        }
    }

    const bool native_ll = m_shared &&
        (m_shared->nv_reflex.is_active() || m_shared->antilag2.is_active());
    const bool cfg_ll_en = m_shared &&
        m_shared->cfg_low_latency_enabled.load(std::memory_order_acquire);
    const bool cfg_sll_en = m_shared &&
        m_shared->cfg_soft_low_latency_enabled.load(std::memory_order_acquire);
    const std::uint32_t raw_cfg_cap = m_shared
        ? m_shared->cfg_antilag2_max_fps.load(std::memory_order_relaxed)
        : 0u;
    const std::uint32_t reflex_lim_us = m_shared
        ? m_shared->reflex_frame_limit_us.load(std::memory_order_relaxed)
        : 0u;
    const std::uint32_t resolved_soft_cap =
        resolve_effective_soft_cap_fps(raw_cfg_cap, reflex_lim_us);
    const SoftLlMode cur_sll_mode =
        decide_soft_ll_mode(native_ll, cfg_ll_en, cfg_sll_en, resolved_soft_cap);
    const bool soft_cap_active =
        (cur_sll_mode == SoftLlMode::CapOnly || cur_sll_mode == SoftLlMode::JitAndCap);
    const std::uint32_t active_cap_fps = soft_cap_active
        ? resolved_soft_cap
        : (reflex_lim_us > 0u ? resolve_effective_soft_cap_fps(0u, reflex_lim_us) : 0u);
    const std::uint32_t cur_mult_est = m_shared
        ? m_shared->active_multiplier.load(std::memory_order_relaxed)
        : 1u;
    const double active_cap_period_us = (active_cap_fps > 0u)
        ? SoftLowLatencyController::compute_cap_source_period_us(active_cap_fps, cur_mult_est)
        : 0.0;
    m_active_cap_period_us.store(active_cap_period_us, std::memory_order_relaxed);
    bool raw_cap_dominant = false;
    double raw_applied_sleep_us = 0.0;
    double raw_last_wake_us = 0.0;
    {
        std::lock_guard<std::mutex> lk(m_pkt_mtx);
        raw_cap_dominant = m_soft_ll.last_cap_dominant();
        raw_applied_sleep_us = m_soft_ll.last_applied_sleep_us();
        raw_last_wake_us = m_soft_ll.last_wake_us();
    }

    const double enter_us = NowUs();
    // 仅当本次 WaitSoftLowLatency 的唤醒时刻确实落在 (m_last_present_enter_us, enter_us] 内，
    // 才将其计入本帧主动睡眠与限帧主导态，避免跳调 slReflexSleep 或双 Present 重复扣减旧睡眠。
    const bool sleep_belongs_to_frame =
        (raw_last_wake_us > 0.0) &&
        (raw_last_wake_us <= enter_us) &&
        (m_last_present_enter_us <= 0.0 || raw_last_wake_us > m_last_present_enter_us);
    const bool last_cap_dominant = sleep_belongs_to_frame && raw_cap_dominant;
    const double last_applied_sleep_us = sleep_belongs_to_frame ? raw_applied_sleep_us : 0.0;

    if (m_last_present_enter_us > 0.0)
    {
        const double dt_us = enter_us - m_last_present_enter_us;
        const double max_dt_us = std::clamp(
            std::max(50000.0, active_cap_period_us * 1.25),
            50000.0, 650000.0);
        if (dt_us >= 1500.0 && dt_us <= max_dt_us)
        {
            m_dt_history[m_dt_history_cursor] = dt_us;
            m_dt_history_cursor = (m_dt_history_cursor + 1u) % kDtWindowSize;
            if (m_dt_history_count < kDtWindowSize)
                ++m_dt_history_count;

            if (m_dt_history_count >= 4u)
            {
                double sum = 0.0, lo = m_dt_history[0], hi = m_dt_history[0];
                for (std::uint32_t k = 0; k < m_dt_history_count; ++k)
                {
                    const double v = m_dt_history[k];
                    sum += v;
                    if (v < lo) lo = v;
                    if (v > hi) hi = v;
                }
                const double trimmed = (sum - lo - hi) / static_cast<double>(m_dt_history_count - 2u);
                m_ema_render_us = m_ema_render_us * 0.50 + trimmed * 0.50;
            }
            else
            {
                m_ema_render_us = dt_us;
            }
            m_dynamic_mfg.on_present_interval(dt_us, last_applied_sleep_us, last_cap_dominant, max_dt_us);
        }
        else
        {
            m_dynamic_mfg.on_interval_outlier();
        }
    }
    m_last_present_enter_us = enter_us;

    DlssgRuntimeOptions opts {};
    FrameInputSnapshot snap {};
    // RAII 接管本帧从 m_shared->current_inputs 移出的 AddRef 引用，确保任意早退路径不泄漏 COM 引用。
    struct ScopedSnapInputs
    {
        FrameInputSnapshot &s;
        bool owned = true;
        ~ScopedSnapInputs()
        {
            if (owned)
            {
                release_tagged_resource(s.depth);
                release_tagged_resource(s.mvecs);
                release_tagged_resource(s.hudless);
            }
        }
    } snap_guard { snap };

    if (m_shared)
    {
        std::lock_guard<std::mutex> lk(m_shared->state_mtx);
        opts = m_shared->dlssg_opts;
        if (opts.mode == sl::DLSSGMode::eDynamic &&
            opts.dynamic_target_fps <= 1.0f &&
            m_shared->config.dynamic_target_fps > 0u)
        {
            opts.dynamic_target_fps = static_cast<float>(m_shared->config.dynamic_target_fps);
        }
        snap = m_shared->current_inputs;
        // 移交当帧 AddRef 标签资源所有权给 snap_guard，防止切场景/缩放后解引用悬空或已释放纹理。
        m_shared->current_inputs.depth = {};
        m_shared->current_inputs.mvecs = {};
        m_shared->current_inputs.hudless = {};
    }

    const bool want_fg = m_shared &&
                         (opts.mode != sl::DLSSGMode::eOff) &&
                         m_shared->ngx_ready.load(std::memory_order_acquire) &&
                         !m_shared->shutting_down.load(std::memory_order_relaxed) &&
                         !m_shutting_down_proxy.load(std::memory_order_relaxed) &&
                         (m_width >= 64u && m_height >= 64u);

    D3D12_RESOURCE_DESC depth_desc {};
    D3D12_RESOURCE_DESC mvecs_desc {};
    bool has_inputs = false;
    if (snap.depth.valid && snap.mvecs.valid &&
        snap.depth.resource != nullptr && snap.mvecs.resource != nullptr)
    {
        depth_desc = snap.depth.resource->GetDesc();
        mvecs_desc = snap.mvecs.resource->GetDesc();
        has_inputs = (depth_desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                      depth_desc.Width > 0u && depth_desc.Height > 0u &&
                      depth_desc.SampleDesc.Count == 1u &&
                      mvecs_desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                      mvecs_desc.Width > 0u && mvecs_desc.Height > 0u &&
                      mvecs_desc.SampleDesc.Count == 1u);
    }

    ID3D12Resource *hudless_res = nullptr;
    D3D12_RESOURCE_DESC hudless_desc {};
    if (snap.hudless.valid && snap.hudless.resource)
    {
        hudless_desc = snap.hudless.resource->GetDesc();
        if (hudless_desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
            hudless_desc.Width == m_width && hudless_desc.Height == m_height &&
            hudless_desc.SampleDesc.Count == 1u &&
            formats_compatible(hudless_desc.Format, m_format))
            hudless_res = snap.hudless.resource;
    }

    ID3D12Resource *cur_bb = m_virtual_bb[m_virtual_idx];
    const std::uint32_t cur_bb_idx = m_virtual_idx;

    if (!want_fg || !has_inputs)
    {
        if (!DrainPresentThread())
            return DXGI_ERROR_DEVICE_HUNG;
        if (!want_fg && m_ngx_handle && !(opts.flags & sl::DLSSGFlags::eRetainResourcesWhenOff))
        {
            if (WaitGpuIdle())
                DestroyNgxFeature();
        }
        if (m_shared)
        {
            m_shared->fg_active.store(false, std::memory_order_relaxed);
            m_shared->active_multiplier.store(1u, std::memory_order_relaxed);
        }
        const HRESULT hr = CopyAndPresentSync(cur_bb, cur_bb_idx, SyncInterval, Flags);
        m_virtual_idx = (m_virtual_idx + 1u) % m_virtual_count;
        WaitVirtualBackBufferReady(m_virtual_idx);
        return hr;
    }

    if (m_frames_evaluated == 0u && m_device)
    {
        const HRESULT rem = m_device->GetDeviceRemovedReason();
        if (FAILED(rem))
        {
            XEFG_LOG_ERR("xefg device ALREADY removed before eval hr=0x%08lX", static_cast<unsigned long>(rem));
            return rem;
        }
    }

    if (!EnsureNgxFeature(snap, hudless_res != nullptr))
    {
        if (!DrainPresentThread())
            return DXGI_ERROR_DEVICE_HUNG;
        if (m_shared)
        {
            m_shared->fg_active.store(false, std::memory_order_relaxed);
            m_shared->active_multiplier.store(1u, std::memory_order_relaxed);
        }
        const HRESULT hr = CopyAndPresentSync(cur_bb, cur_bb_idx, SyncInterval, Flags);
        m_virtual_idx = (m_virtual_idx + 1u) % m_virtual_count;
        WaitVirtualBackBufferReady(m_virtual_idx);
        return hr;
    }

    const std::uint32_t N = ResolveFrameGenCount(opts, active_cap_fps, last_cap_dominant);
    const bool use_worker_thread = m_dedicated_present_queue && EnsurePresentThread();

    const std::uint32_t slot_idx = (m_eval_slot_cursor++) % kEvalSlotCount;

    std::uint64_t slot_copy_fv = 0u;
    double slot_wait_us = 0.0;
    bool queue_empty_on_enter = false;
    {
        std::unique_lock<std::mutex> lk(m_pkt_mtx);
        queue_empty_on_enter = (m_pkt_count == 0u && !m_worker_busy && m_frames_evaluated > 1u);
        if (m_slots[slot_idx].busy)
        {
            const double w_start = NowUs();
            ++m_done_waiters;
            const bool slot_ready = m_done_cv.wait_for(
                lk, std::chrono::milliseconds(2000),
                [&]() {
                    return !m_slots[slot_idx].busy || !m_worker_running || m_worker_stop ||
                           m_shutting_down_proxy.load(std::memory_order_acquire);
                });
            --m_done_waiters;
            slot_wait_us = std::max(0.0, NowUs() - w_start);
            if (!slot_ready || m_slots[slot_idx].busy)
            {
                XEFG_LOG_WARN("xefg PresentImpl wait slot %u timed out or shutting down", slot_idx);
                return m_shutting_down_proxy.load(std::memory_order_acquire) ? S_OK : DXGI_ERROR_DEVICE_HUNG;
            }
        }
        slot_copy_fv = m_slots[slot_idx].copy_fence_val;
    }
    // 仅在 CPU 等完本槽的 m_eval_fence 与 m_d2c_fence 后，才安全 Reset 命令分配器并释放上一轮保留的源输入纹理引用；
    // interp_out 的拷贝保护(slot_copy_fv) 改由 GPU 队列级 Wait 完成，消除主线程 CPU 气泡。
    if (m_slots[slot_idx].last_fence_val > 0u)
    {
        if (!WaitForFence(m_eval_fence, m_eval_fence_event, m_slots[slot_idx].last_fence_val))
        {
            DrainPresentThread();
            return DXGI_ERROR_DEVICE_REMOVED;
        }
    }
    if (m_slots[slot_idx].input_copy_fence_val > 0u && m_d2c_fence)
    {
        if (!WaitForFence(m_d2c_fence, m_d2c_fence_event, m_slots[slot_idx].input_copy_fence_val))
        {
            DrainPresentThread();
            return DXGI_ERROR_DEVICE_REMOVED;
        }
        m_slots[slot_idx].input_copy_fence_val = 0u;
    }
    ReleaseSlotRetainedInputs(m_slots[slot_idx]);

    if (!EnsureEvalSlotResources(slot_idx, N))
    {
        if (!DrainPresentThread())
            return DXGI_ERROR_DEVICE_HUNG;
        const HRESULT hr = CopyAndPresentSync(cur_bb, cur_bb_idx, SyncInterval, Flags);
        m_virtual_idx = (m_virtual_idx + 1u) % m_virtual_count;
        WaitVirtualBackBufferReady(m_virtual_idx);
        return hr;
    }

    EvalSlot &slot = m_slots[slot_idx];

    if (m_frames_evaluated == 0u)
    {
        XEFG_LOG_INFO(
            "xefg first_eval bb=%ux%u(fmt=%u) depth=%ux%u(fmt=%u,st=0x%X) mv=%ux%u(fmt=%u,st=0x%X) hud=%p(st=0x%X) queue=%s",
            m_width, m_height, static_cast<std::uint32_t>(m_format),
            static_cast<std::uint32_t>(depth_desc.Width), depth_desc.Height, static_cast<std::uint32_t>(depth_desc.Format), snap.depth.state,
            static_cast<std::uint32_t>(mvecs_desc.Width), mvecs_desc.Height, static_cast<std::uint32_t>(mvecs_desc.Format), snap.mvecs.state,
            static_cast<void *>(hudless_res), snap.hudless.state,
            m_use_async_compute ? "COMPUTE" : "DIRECT");
    }

    // Async Compute 输入处理双路径：
    //   1) 双缓冲零拷贝：上游交替提交两套互异且处于 COMMON 的非 DS 纹理时，跳过快照 CopyResource，
    //      直接以 m_compute_queue 读取源纹理并上报上一轮另一套 bank 的 eval 围栏；
    //   2) 快照拷贝回退：单缓冲/别名/非 COMMON/DS 纹理时，在 m_cmd_queue 上快照拷贝至本槽独立纹理，
    //      并以 m_d2c_fence 上报 inputsProcessingCompletionFence（零 WAR/RAW 竞态）。
    ID3D12Resource *eval_depth_res = snap.depth.resource;
    ID3D12Resource *eval_mvecs_res = snap.mvecs.resource;
    ID3D12Resource *eval_hudless_res = hudless_res;
    bool input_snapshot_copied = false;
    std::uint64_t input_snapshot_d2c_fv = 0u;
    const InputBankKey cur_bank_key { snap.depth.resource, snap.mvecs.resource, hudless_res };
    const bool depth_is_ds = ((depth_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) ||
                             is_depth_stencil_format(depth_desc.Format);
    const bool mvecs_is_ds = ((mvecs_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) ||
                             is_depth_stencil_format(mvecs_desc.Format);
    const bool hud_is_ds = hudless_res &&
                           (((hudless_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) ||
                            is_depth_stencil_format(hudless_desc.Format));
    const bool all_common =
        (snap.depth.state == D3D12_RESOURCE_STATE_COMMON) &&
        (snap.mvecs.state == D3D12_RESOURCE_STATE_COMMON) &&
        (!hudless_res || snap.hudless.state == D3D12_RESOURCE_STATE_COMMON);
    const bool hw_zero_copy_ok =
        m_use_async_compute && !depth_is_ds && !mvecs_is_ds && !hud_is_ds && all_common;
    const InputBankDecision bank_dec = m_input_banks.evaluate(cur_bank_key, hw_zero_copy_ok);
    if (bank_dec.need_flush_prev_eval)
    {
        if (!FlushZeroCopyEvalFence())
            return DXGI_ERROR_DEVICE_HUNG;
    }
    const bool use_zero_copy = bank_dec.allow_zero_copy;

    BarrierEntry tagged_barriers[4] {};
    std::uint32_t tagged_barrier_count = 0u;
    collect_unique_barriers(tagged_barriers, tagged_barrier_count, 4u, snap.depth.resource, snap.depth.state);
    collect_unique_barriers(tagged_barriers, tagged_barrier_count, 4u, snap.mvecs.resource, snap.mvecs.state);
    if (hudless_res)
        collect_unique_barriers(tagged_barriers, tagged_barrier_count, 4u, hudless_res, snap.hudless.state);

    bool need_direct_state_bridge = false;
    bool direct_bridge_pre_ok = false;
    if (m_use_async_compute)
    {
        std::uint64_t d2c_val = 0u;
        ID3D12GraphicsCommandList *bridge_pre_cl = nullptr;
        UINT bridge_pre_idx = 0u;

        const D3D12_RESOURCE_DESC *hud_desc_ptr = hudless_res ? &hudless_desc : nullptr;
        if (!use_zero_copy &&
            EnsureStateBridgeResources() &&
            EnsureSlotInputSnapshot(slot, depth_desc, mvecs_desc, hud_desc_ptr))
        {
            bridge_pre_idx = (m_bridge_cmd_cursor++) % kBridgeCmdCount;
            const bool bridge_ready =
                (m_bridge_alloc_fence[bridge_pre_idx] == 0u) ||
                WaitForFence(m_d2c_fence, m_d2c_fence_event, m_bridge_alloc_fence[bridge_pre_idx]);
            if (bridge_ready)
            {
                ID3D12CommandAllocator *p_alloc = m_bridge_alloc[bridge_pre_idx];
                ID3D12GraphicsCommandList *p_cl = m_bridge_list[bridge_pre_idx];
                if (SUCCEEDED(p_alloc->Reset()) && SUCCEEDED(p_cl->Reset(p_alloc, nullptr)))
                {
                    // 按 D3D12 Common state decay 规范：DIRECT 队列上无 ALLOW_SIMULTANEOUS_ACCESS 的写状态（COPY_DEST）
                    // 不会自动衰落回 COMMON，且 ALLOW_DEPTH_STENCIL 禁止隐式提升；直接复用已获取的 D3D12_RESOURCE_DESC
                    // 对本帧 3 路源纹理去重收集（不过滤 COMMON），零重复 GetDesc() 虚调用。
                    struct SnapSrcEntry
                    {
                        ID3D12Resource *res = nullptr;
                        D3D12_RESOURCE_STATES orig_state = D3D12_RESOURCE_STATE_COMMON;
                        bool is_ds = false;
                    };
                    SnapSrcEntry snap_srcs[3] {};
                    std::uint32_t snap_src_count = 0u;
                    auto add_snap_src = [&](ID3D12Resource *res, std::uint32_t st, const D3D12_RESOURCE_DESC &desc) noexcept
                    {
                        if (!res || st == UINT_MAX || snap_src_count >= 3u)
                            return;
                        for (std::uint32_t k = 0; k < snap_src_count; ++k)
                        {
                            if (snap_srcs[k].res == res)
                                return;
                        }
                        const bool is_ds = ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) ||
                                           is_depth_stencil_format(desc.Format);
                        snap_srcs[snap_src_count++] = { res, static_cast<D3D12_RESOURCE_STATES>(st), is_ds };
                    };
                    add_snap_src(snap.depth.resource, snap.depth.state, depth_desc);
                    add_snap_src(snap.mvecs.resource, snap.mvecs.state, mvecs_desc);
                    if (hudless_res)
                        add_snap_src(hudless_res, snap.hudless.state, hudless_desc);

                    D3D12_RESOURCE_BARRIER pre[7] {};
                    UINT pre_cnt = 0u;
                    bool src_needs_transition[3] {};
                    for (std::uint32_t b = 0; b < snap_src_count; ++b)
                    {
                        if (snap_srcs[b].orig_state != D3D12_RESOURCE_STATE_COPY_SOURCE &&
                            (snap_srcs[b].orig_state != D3D12_RESOURCE_STATE_COMMON || snap_srcs[b].is_ds))
                        {
                            src_needs_transition[b] = true;
                            pre[pre_cnt++] = make_transition(
                                snap_srcs[b].res, snap_srcs[b].orig_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
                        }
                    }
                    pre[pre_cnt++] = make_transition(slot.input_depth, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                    pre[pre_cnt++] = make_transition(slot.input_mvecs, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                    if (hudless_res && slot.input_hudless)
                        pre[pre_cnt++] = make_transition(slot.input_hudless, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                    p_cl->ResourceBarrier(pre_cnt, pre);

                    auto record_copy = [&](ID3D12Resource *dst, ID3D12Resource *src,
                                           const D3D12_RESOURCE_DESC &desc, const sl::Extent &ext)
                    {
                        // D3D12 规范禁止对 ALLOW_DEPTH_STENCIL 纹理或 MSAA 纹理使用局部 CopyTextureRegion；
                        // 仅单子资源（MipLevels==1 && DepthOrArraySize==1 && SampleDesc.Count==1）走 CopyResource。
                        const bool disallow_subrect =
                            ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) ||
                            is_depth_stencil_format(desc.Format) ||
                            is_dual_plane_depth_format(desc.Format) ||
                            desc.SampleDesc.Count != 1u;
                        const bool use_subrect =
                            !disallow_subrect &&
                            is_valid_subrect(ext, desc.Width, desc.Height) &&
                            (ext.left > 0u || ext.top > 0u || ext.width < desc.Width || ext.height < desc.Height);
                        if (use_subrect)
                        {
                            D3D12_TEXTURE_COPY_LOCATION dst_loc {};
                            dst_loc.pResource = dst;
                            dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                            dst_loc.SubresourceIndex = 0u;
                            D3D12_TEXTURE_COPY_LOCATION src_loc {};
                            src_loc.pResource = src;
                            src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                            src_loc.SubresourceIndex = 0u;
                            D3D12_BOX box {};
                            box.left = ext.left;
                            box.top = ext.top;
                            box.front = 0u;
                            box.right = ext.left + ext.width;
                            box.bottom = ext.top + ext.height;
                            box.back = 1u;
                            p_cl->CopyTextureRegion(&dst_loc, ext.left, ext.top, 0u, &src_loc, &box);
                        }
                        else if (desc.MipLevels == 1u && desc.DepthOrArraySize == 1u && desc.SampleDesc.Count == 1u)
                        {
                            p_cl->CopyResource(dst, src);
                        }
                        else
                        {
                            D3D12_TEXTURE_COPY_LOCATION dst_loc {};
                            dst_loc.pResource = dst;
                            dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                            dst_loc.SubresourceIndex = 0u;
                            D3D12_TEXTURE_COPY_LOCATION src_loc {};
                            src_loc.pResource = src;
                            src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                            src_loc.SubresourceIndex = 0u;
                            p_cl->CopyTextureRegion(&dst_loc, 0u, 0u, 0u, &src_loc, nullptr);
                            if (is_dual_plane_depth_format(desc.Format))
                            {
                                dst_loc.SubresourceIndex = 1u;
                                src_loc.SubresourceIndex =
                                    static_cast<UINT>(desc.MipLevels) * static_cast<UINT>(desc.DepthOrArraySize);
                                p_cl->CopyTextureRegion(&dst_loc, 0u, 0u, 0u, &src_loc, nullptr);
                            }
                        }
                    };
                    record_copy(slot.input_depth, snap.depth.resource, depth_desc, snap.depth.extent);
                    record_copy(slot.input_mvecs, snap.mvecs.resource, mvecs_desc, snap.mvecs.extent);
                    if (hudless_res && slot.input_hudless)
                        record_copy(slot.input_hudless, hudless_res, hudless_desc, snap.hudless.extent);

                    D3D12_RESOURCE_BARRIER post[7] {};
                    UINT post_cnt = 0u;
                    for (std::uint32_t b = 0; b < snap_src_count; ++b)
                    {
                        if (src_needs_transition[b])
                        {
                            post[post_cnt++] = make_transition(
                                snap_srcs[b].res, D3D12_RESOURCE_STATE_COPY_SOURCE, snap_srcs[b].orig_state);
                        }
                    }
                    post[post_cnt++] = make_transition(slot.input_depth, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
                    post[post_cnt++] = make_transition(slot.input_mvecs, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
                    if (hudless_res && slot.input_hudless)
                        post[post_cnt++] = make_transition(slot.input_hudless, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
                    p_cl->ResourceBarrier(post_cnt, post);

                    if (SUCCEEDED(p_cl->Close()))
                    {
                        bridge_pre_cl = p_cl;
                        input_snapshot_copied = true;
                    }
                }
            }
        }

        if (!use_zero_copy && !input_snapshot_copied && tagged_barrier_count > 0u)
        {
            for (std::uint32_t b = 0; b < tagged_barrier_count; ++b)
            {
                if (!is_compute_legal_state(static_cast<std::uint32_t>(tagged_barriers[b].orig_state)))
                {
                    need_direct_state_bridge = true;
                    break;
                }
            }
            if (need_direct_state_bridge && EnsureStateBridgeResources())
            {
                bridge_pre_idx = (m_bridge_cmd_cursor++) % kBridgeCmdCount;
                const bool bridge_ready =
                    (m_bridge_alloc_fence[bridge_pre_idx] == 0u) ||
                    WaitForFence(m_d2c_fence, m_d2c_fence_event, m_bridge_alloc_fence[bridge_pre_idx]);
                if (bridge_ready)
                {
                    ID3D12CommandAllocator *p_alloc = m_bridge_alloc[bridge_pre_idx];
                    ID3D12GraphicsCommandList *p_cl = m_bridge_list[bridge_pre_idx];
                    if (SUCCEEDED(p_alloc->Reset()) && SUCCEEDED(p_cl->Reset(p_alloc, nullptr)))
                    {
                        D3D12_RESOURCE_BARRIER pre[4] {};
                        for (std::uint32_t b = 0; b < tagged_barrier_count; ++b)
                            pre[b] = make_transition(tagged_barriers[b].res, tagged_barriers[b].orig_state, D3D12_RESOURCE_STATE_COMMON);
                        p_cl->ResourceBarrier(tagged_barrier_count, pre);
                        if (SUCCEEDED(p_cl->Close()))
                            bridge_pre_cl = p_cl;
                    }
                }
            }
        }

        // 若需跨队列状态桥接但前置桥接命令列表未能准备就绪，绝不允许 Compute 队列在非法状态资源上执行 EvaluateFeature。
        if (need_direct_state_bridge && !bridge_pre_cl)
        {
            XEFG_LOG_WARN("xefg direct_state_bridge pre-transition unavailable; skipping FG eval for this frame");
            if (!DrainPresentThread())
                return DXGI_ERROR_DEVICE_HUNG;
            if (m_shared)
            {
                {
                    std::lock_guard<std::mutex> slk(m_shared->state_mtx);
                    m_shared->last_inputs_fence_value.store(0u, std::memory_order_release);
                }
                m_shared->fg_active.store(false, std::memory_order_relaxed);
                m_shared->active_multiplier.store(1u, std::memory_order_relaxed);
            }
            const HRESULT hr = CopyAndPresentSync(cur_bb, cur_bb_idx, SyncInterval, Flags);
            m_virtual_idx = (m_virtual_idx + 1u) % m_virtual_count;
            WaitVirtualBackBufferReady(m_virtual_idx);
            return hr;
        }

        HRESULT bridge_sig_hr = S_OK;
        {
            std::lock_guard<std::mutex> qlk(m_queue_mtx);
            if (bridge_pre_cl)
            {
                ID3D12CommandList *pl[] = { bridge_pre_cl };
                m_cmd_queue->ExecuteCommandLists(1, pl);
                if (!input_snapshot_copied)
                    direct_bridge_pre_ok = true;
            }
            const std::uint64_t next_dv = m_d2c_fence_val + 1u;
            bridge_sig_hr = m_cmd_queue->Signal(m_d2c_fence, next_dv);
            if (SUCCEEDED(bridge_sig_hr))
            {
                d2c_val = m_d2c_fence_val = next_dv;
                m_queue_untracked[0].store(false, std::memory_order_release);
            }
            else if (bridge_pre_cl)
            {
                m_queue_untracked[0].store(true, std::memory_order_release);
            }
        }
        if (bridge_pre_cl && d2c_val == 0u)
        {
            // bridge_pre_cl 已提交执行但 Signal(m_d2c_fence) 失败：持留输入纹理并立即中止本帧评估。
            m_input_banks.reset();
            slot.retained_inputs[0] = snap.depth.resource;
            slot.retained_inputs[1] = snap.mvecs.resource;
            slot.retained_inputs[2] = snap.hudless.resource;
            snap_guard.owned = false;
            XEFG_LOG_ERR("xefg bridge_pre Signal(d2c) failed hr=0x%08lX; aborting frame eval",
                         static_cast<unsigned long>(bridge_sig_hr));
            return FAILED(bridge_sig_hr) ? bridge_sig_hr : DXGI_ERROR_DEVICE_REMOVED;
        }
        if (need_direct_state_bridge && !direct_bridge_pre_ok)
        {
            XEFG_LOG_WARN("xefg direct_state_bridge pre-transition failed; skipping FG eval for this frame");
            if (!DrainPresentThread())
                return DXGI_ERROR_DEVICE_HUNG;
            if (m_shared)
            {
                {
                    std::lock_guard<std::mutex> slk(m_shared->state_mtx);
                    m_shared->last_inputs_fence_value.store(0u, std::memory_order_release);
                }
                m_shared->fg_active.store(false, std::memory_order_relaxed);
                m_shared->active_multiplier.store(1u, std::memory_order_relaxed);
            }
            const HRESULT hr = CopyAndPresentSync(cur_bb, cur_bb_idx, SyncInterval, Flags);
            m_virtual_idx = (m_virtual_idx + 1u) % m_virtual_count;
            WaitVirtualBackBufferReady(m_virtual_idx);
            return hr;
        }
        if (bridge_pre_cl && d2c_val > 0u)
        {
            m_bridge_alloc_fence[bridge_pre_idx] = d2c_val;
            slot.input_copy_fence_val = d2c_val;
        }
        if (input_snapshot_copied && d2c_val > 0u)
        {
            input_snapshot_d2c_fv = d2c_val;
            eval_depth_res = slot.input_depth;
            eval_mvecs_res = slot.input_mvecs;
            eval_hudless_res = hudless_res ? slot.input_hudless : nullptr;
            tagged_barrier_count = 0u;
        }
        else
        {
            input_snapshot_copied = false;
        }
        if (d2c_val > 0u)
            m_compute_queue->Wait(m_d2c_fence, d2c_val);
        else if (FAILED(bridge_sig_hr))
        {
            m_input_banks.reset();
            XEFG_LOG_ERR("xefg d2c Signal failed hr=0x%08lX; aborting frame eval",
                         static_cast<unsigned long>(bridge_sig_hr));
            return bridge_sig_hr;
        }
    }

    // GPU 队列级等待上一轮 interp_out 拷贝完成（零主线程 CPU 停顿）
    if (slot_copy_fv > 0u && m_present_fence &&
        m_present_fence->GetCompletedValue() < slot_copy_fv)
    {
        if (m_use_async_compute)
        {
            m_compute_queue->Wait(m_present_fence, slot_copy_fv);
        }
        else if (m_dedicated_present_queue && m_cmd_queue)
        {
            std::lock_guard<std::mutex> qlk(m_queue_mtx);
            m_cmd_queue->Wait(m_present_fence, slot_copy_fv);
        }
    }

    const bool is_reset = m_reset_next_frame ||
                          (snap.has_constants && snap.constants.reset);
    const CompactConstants &c = snap.constants;

    PresentPacket pkt {};
    pkt.slot_idx = slot_idx;
    pkt.virtual_bb_idx = cur_bb_idx;
    pkt.real_bb = cur_bb;
    pkt.sync_interval = SyncInterval;
    pkt.flags = Flags;
    pkt.dt_real_us = m_ema_render_us;
    pkt.only_interpolated = (opts.flags & sl::DLSSGFlags::eShowOnlyInterpolatedFrame);

    bool eval_all_ok = true;
    bool any_eval_exec_untracked = false;
    HRESULT eval_sig_err = S_OK;
    std::uint64_t final_fv = 0u;

    const bool eval_inputs_in_common = input_snapshot_copied || need_direct_state_bridge;
    auto resolve_eval_input_state = [&](std::uint32_t raw_state) noexcept -> D3D12_RESOURCE_STATES
    {
        if (eval_inputs_in_common || raw_state == UINT_MAX)
            return D3D12_RESOURCE_STATE_COMMON;
        return static_cast<D3D12_RESOURCE_STATES>(raw_state);
    };
    eval_hudless_res = sanitize_eval_hudless(eval_hudless_res, cur_bb, slot.interp_out, N);
    const D3D12_RESOURCE_STATES eval_depth_state = resolve_eval_input_state(snap.depth.state);
    const D3D12_RESOURCE_STATES eval_mvecs_state = resolve_eval_input_state(snap.mvecs.state);
    const D3D12_RESOURCE_STATES eval_hudless_state =
        eval_hudless_res ? resolve_eval_input_state(snap.hudless.state) : D3D12_RESOURCE_STATE_COMMON;

    m_eval_params.Reset();
    XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.Backbuffer", cur_bb);
    if (eval_hudless_res)
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.HUDLess", eval_hudless_res);
    XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.Depth", eval_depth_res);
    XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.MVecs", eval_mvecs_res);
    XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.OutputReal", static_cast<ID3D12Resource *>(nullptr));
    XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.EnableInterp", 1u);
    XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.MultiFrameCount", N);
    XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.Reset", (is_reset || m_frames_evaluated == 0u) ? 1u : 0u);

    if (snap.has_constants)
    {
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.DepthInverted", c.depth_inverted ? 1u : 0u);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.CameraMotionIncluded", c.camera_motion_included ? 1u : 0u);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.MvecJittered", c.mvec_jittered ? 1u : 0u);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.OrthoProjection", c.ortho_projection ? 1u : 0u);

        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.JitterOffsetX", c.jitter_x);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.JitterOffsetY", c.jitter_y);

        if (c.has_near)   XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.CameraNear", c.camera_near);
        if (c.has_far)    XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.CameraFar", c.camera_far);
        if (c.has_fov)    XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.CameraFOV", c.camera_fov);
        if (c.has_aspect) XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.CameraAspectRatio", c.camera_aspect);

        if (c.has_view_to_clip)
            XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.CameraViewToClip",
                              const_cast<void *>(static_cast<const void *>(&c.camera_view_to_clip)));
        if (c.has_camera_pose)
            (void)set_camera_pose_params(m_eval_params, c.camera_pos, c.camera_right, c.camera_up, c.camera_fwd);
    }
    else
    {
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.DepthInverted", 1u);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.CameraMotionIncluded", 1u);
    }

    if (is_valid_subrect(snap.depth.extent, depth_desc.Width, depth_desc.Height))
    {
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.DepthSubrectBaseX", snap.depth.extent.left);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.DepthSubrectBaseY", snap.depth.extent.top);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.DepthSubrectWidth", snap.depth.extent.width);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.DepthSubrectHeight", snap.depth.extent.height);
    }
    set_motion_params(m_eval_params, snap.mvecs.extent, mvecs_desc, snap.has_constants,
                      c.mvec_scale_x, c.mvec_scale_y);
    if (eval_hudless_res && is_valid_subrect(snap.hudless.extent, hudless_desc.Width, hudless_desc.Height))
    {
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.HUDLessSubrectBaseX", snap.hudless.extent.left);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.HUDLessSubrectBaseY", snap.hudless.extent.top);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.HUDLessSubrectWidth", snap.hudless.extent.width);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.HUDLessSubrectHeight", snap.hudless.extent.height);
    }

    // 1 基 MultiFrameIndex (1..N)
    for (std::uint32_t i = 1u; i <= N; ++i)
    {
        ID3D12CommandAllocator *alloc = slot.alloc[i - 1u];
        ID3D12GraphicsCommandList *cl = slot.list[i - 1u];
        if (FAILED(alloc->Reset()) || FAILED(cl->Reset(alloc, nullptr)))
        {
            eval_all_ok = false;
            break;
        }

        // 在单条命令列表内严格成对满足 dlssg-to-xefg 资源状态契约：
        // Backbuffer=NON_PIXEL_SHADER_RESOURCE、Depth/MVecs/HUDLess=COPY_DEST（仅首子帧）、
        // OutputInterpolated=UNORDERED_ACCESS，调用结束后立即恢复原状态（默认 COMMON），
        // 消除 Compute 队列上的显式屏障状态失配及跨子帧半截转换风险。
        const EvalBarrierPlan eval_barriers = build_eval_barriers(
            i == 1u, cur_bb, slot.interp_out[i - 1u],
            eval_depth_res, eval_depth_state,
            eval_mvecs_res, eval_mvecs_state,
            eval_hudless_res, eval_hudless_state);
        if (eval_barriers.count > 0u)
        {
            D3D12_RESOURCE_BARRIER pre[5] {};
            for (std::uint32_t b = 0; b < eval_barriers.count; ++b)
                pre[b] = make_transition(eval_barriers.items[b].res,
                                         eval_barriers.items[b].before,
                                         eval_barriers.items[b].after);
            cl->ResourceBarrier(eval_barriers.count, pre);
        }

        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.OutputInterpolated", slot.interp_out[i - 1u]);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.MultiFrameIndex", i);
        // 不传递均匀插值的 FrameInterpolation.InterpolationTime：上游默认按 MultiFrameIndex / (MultiFrameCount + 1)
        // 均匀插值并在 3x..6x 自动共享光流网，避免 2x 下触发 libxess_fg.dll 的运行时 .text PatchTime()。

        NgxResult res = kNgxResultFail;
        bool eval_faulted = false;
        {
            std::lock_guard<std::mutex> nlk(m_shared->ngx_api_mtx);
            if (m_shared->ngx_ready.load(std::memory_order_acquire) &&
                m_shared->ngx.initialized &&
                m_shared->ngx.EvaluateFeature &&
                m_ngx_handle &&
                m_ngx_handle_epoch == m_shared->ngx_epoch.load(std::memory_order_acquire))
            {
                res = ngx_evaluate_feature_safe(
                    m_shared->ngx.EvaluateFeature, cl, m_ngx_handle, &m_eval_params, &eval_faulted);
            }
        }
        if (eval_faulted)
        {
            res = kNgxResultFail;
            XEFG_LOG_ERR("xefg EvaluateFeature SEH faulted frame=%llu idx=%u/%u",
                         static_cast<unsigned long long>(m_frames_evaluated), i, N);
        }
        if (m_frames_evaluated == 0u && i == 1u && m_device)
        {
            const HRESULT rem = m_device->GetDeviceRemovedReason();
            XEFG_LOG_INFO("xefg first_eval_result ngx_res=0x%08X dev_removed=0x%08lX",
                          res, static_cast<unsigned long>(rem));
        }
        if (res != kNgxResultSuccess)
        {
            eval_all_ok = false;
            if (m_frames_evaluated < 5u || (m_frames_evaluated % 120u) == 0u)
            {
                XEFG_LOG_WARN("xefg EvaluateFeature failed res=0x%08X frame=%llu idx=%u/%u",
                              res, static_cast<unsigned long long>(m_frames_evaluated), i, N);
            }
        }

        if (eval_barriers.count > 0u)
        {
            D3D12_RESOURCE_BARRIER post[5] {};
            for (std::uint32_t b = 0; b < eval_barriers.count; ++b)
                post[b] = make_transition(eval_barriers.items[b].res,
                                          eval_barriers.items[b].after,
                                          eval_barriers.items[b].before);
            cl->ResourceBarrier(eval_barriers.count, post);
        }

        if (FAILED(cl->Close()))
        {
            eval_all_ok = false;
            break;
        }

        std::uint64_t fv = 0u;
        HRESULT sig_hr = E_FAIL;
        if (m_use_async_compute)
        {
            ID3D12CommandList *lists[] = { cl };
            m_compute_queue->ExecuteCommandLists(1, lists);
            const std::uint64_t next_fv = m_eval_fence_val + 1u;
            sig_hr = m_compute_queue->Signal(m_eval_fence, next_fv);
            if (SUCCEEDED(sig_hr))
                fv = m_eval_fence_val = next_fv;
        }
        else
        {
            std::lock_guard<std::mutex> qlk(m_queue_mtx);
            ID3D12CommandList *lists[] = { cl };
            m_cmd_queue->ExecuteCommandLists(1, lists);
            const std::uint64_t next_fv = m_eval_fence_val + 1u;
            sig_hr = m_cmd_queue->Signal(m_eval_fence, next_fv);
            if (SUCCEEDED(sig_hr))
                fv = m_eval_fence_val = next_fv;
        }
        if (FAILED(sig_hr))
        {
            m_queue_untracked[1].store(true, std::memory_order_release);
            any_eval_exec_untracked = true;
            eval_sig_err = sig_hr;
            eval_all_ok = false;
            break;
        }
        m_queue_untracked[1].store(false, std::memory_order_release);

        pkt.gen_res[i - 1u] = slot.interp_out[i - 1u];
        pkt.gen_fence_val[i - 1u] = fv;
        final_fv = fv;
    }

    if (any_eval_exec_untracked)
    {
        // ExecuteCommandLists 已提交但 Signal 失败：严禁 Reset 在飞分配器，保留输入引用并直接返回设备异常。
        m_input_banks.reset();
        slot.last_fence_val = final_fv;
        slot.retained_inputs[0] = snap.depth.resource;
        slot.retained_inputs[1] = snap.mvecs.resource;
        slot.retained_inputs[2] = snap.hudless.resource;
        snap_guard.owned = false;
        XEFG_LOG_ERR("xefg eval Signal failed hr=0x%08lX after ExecuteCommandLists; skipping unsafe allocator reset",
                     static_cast<unsigned long>(eval_sig_err));
        return FAILED(eval_sig_err) ? eval_sig_err : DXGI_ERROR_DEVICE_REMOVED;
    }

    if (direct_bridge_pre_ok && tagged_barrier_count > 0u)
    {
        bool post_bridge_ok = false;
        HRESULT post_sig_hr = S_OK;
        if (EnsureStateBridgeResources())
        {
            const UINT b_idx = (m_bridge_cmd_cursor++) % kBridgeCmdCount;
            const bool bridge_ready =
                (m_bridge_alloc_fence[b_idx] == 0u) ||
                WaitForFence(m_d2c_fence, m_d2c_fence_event, m_bridge_alloc_fence[b_idx]);
            if (bridge_ready)
            {
                ID3D12CommandAllocator *p_alloc = m_bridge_alloc[b_idx];
                ID3D12GraphicsCommandList *p_cl = m_bridge_list[b_idx];
                if (SUCCEEDED(p_alloc->Reset()) && SUCCEEDED(p_cl->Reset(p_alloc, nullptr)))
                {
                    D3D12_RESOURCE_BARRIER post[4] {};
                    for (std::uint32_t b = 0; b < tagged_barrier_count; ++b)
                        post[b] = make_transition(tagged_barriers[b].res, D3D12_RESOURCE_STATE_COMMON, tagged_barriers[b].orig_state);
                    p_cl->ResourceBarrier(tagged_barrier_count, post);
                    if (SUCCEEDED(p_cl->Close()))
                    {
                        std::lock_guard<std::mutex> qlk(m_queue_mtx);
                        if (final_fv > 0u)
                            m_cmd_queue->Wait(m_eval_fence, final_fv);
                        ID3D12CommandList *pl[] = { p_cl };
                        m_cmd_queue->ExecuteCommandLists(1, pl);
                        const std::uint64_t next_dv = m_d2c_fence_val + 1u;
                        post_sig_hr = m_cmd_queue->Signal(m_d2c_fence, next_dv);
                        if (SUCCEEDED(post_sig_hr))
                        {
                            m_d2c_fence_val = next_dv;
                            m_bridge_alloc_fence[b_idx] = next_dv;
                            slot.input_copy_fence_val = next_dv;
                            m_queue_untracked[0].store(false, std::memory_order_release);
                            post_bridge_ok = true;
                        }
                        else
                        {
                            m_queue_untracked[0].store(true, std::memory_order_release);
                        }
                    }
                }
            }
        }
        if (!post_bridge_ok)
        {
            XEFG_LOG_WARN("xefg direct_state_bridge post-restore barrier failed sig_hr=0x%08lX",
                          static_cast<unsigned long>(post_sig_hr));
            if (FAILED(post_sig_hr))
            {
                m_input_banks.reset();
                slot.last_fence_val = final_fv;
                slot.retained_inputs[0] = snap.depth.resource;
                slot.retained_inputs[1] = snap.mvecs.resource;
                slot.retained_inputs[2] = snap.hudless.resource;
                snap_guard.owned = false;
                return post_sig_hr;
            }
        }
    }

    slot.last_fence_val = final_fv;
    pkt.final_fence_val = final_fv;
    pkt.num_generated = (eval_all_ok && final_fv > 0u && m_frames_evaluated > 0u && !is_reset) ? N : 0u;
    pkt.fixed_four = opts.mode == sl::DLSSGMode::eOn && pkt.num_generated == 3u && !pkt.only_interpolated;
    pkt.fixed_group_pace = opts.mode == sl::DLSSGMode::eOn &&
                           (pkt.num_generated == 2u || pkt.num_generated == 3u) &&
                           !pkt.only_interpolated;

    // 只要 eval 队列或 m_cmd_queue（快照拷贝/状态桥接）已提交对源输入纹理的引用，就移交给 slot 持留，
    // 直至下次槽复用等完 last_fence_val 与 input_copy_fence_val 后才统一 Release。
    if (final_fv > 0u || slot.input_copy_fence_val > 0u)
    {
        slot.retained_inputs[0] = snap.depth.resource;
        slot.retained_inputs[1] = snap.mvecs.resource;
        slot.retained_inputs[2] = snap.hudless.resource;
        snap_guard.owned = false;
    }

    if (!eval_all_ok && m_frames_evaluated == 0u && m_use_async_compute &&
        (!m_device || SUCCEEDED(m_device->GetDeviceRemovedReason())))
    {
        if (!FallbackEvalQueueToDirect("first_EvaluateFeature_failed"))
            return DXGI_ERROR_DEVICE_HUNG;
        const HRESULT hr = CopyAndPresentSync(cur_bb, cur_bb_idx, SyncInterval, Flags);
        m_virtual_idx = (m_virtual_idx + 1u) % m_virtual_count;
        WaitVirtualBackBufferReady(m_virtual_idx);
        return hr;
    }

    // 若本轮未成功发出任何 eval fence（final_fv == 0），绝不以 wait_eval=0/wait_d2c=0 入队，
    // 直接走带 d2c 同步的同步回退路径呈递真实帧。
    if (final_fv == 0u)
    {
        if (!DrainPresentThread())
            return DXGI_ERROR_DEVICE_HUNG;
        if (m_shared)
        {
            {
                std::lock_guard<std::mutex> slk(m_shared->state_mtx);
                m_shared->last_inputs_fence_value.store(0u, std::memory_order_release);
            }
            m_shared->fg_active.store(false, std::memory_order_relaxed);
            m_shared->active_multiplier.store(1u, std::memory_order_relaxed);
        }
        const HRESULT hr = CopyAndPresentSync(cur_bb, cur_bb_idx, SyncInterval, Flags);
        m_virtual_idx = (m_virtual_idx + 1u) % m_virtual_count;
        WaitVirtualBackBufferReady(m_virtual_idx);
        return hr;
    }

    // 非独立 Present 队列回退路径需在发布本帧外部围栏前先排空后台线程，
    // 避免 DrainPresentThread() 清零刚发布的 last_inputs_fence_value。
    if (!use_worker_thread)
    {
        if (!DrainPresentThread())
            return DXGI_ERROR_DEVICE_HUNG;
    }

    bool log_zero_copy_active = false;
    std::uint64_t published_zero_copy_fv = 0u;
    if (m_shared)
    {
        // 围栏发布策略：
        //   1) Async Compute 快照拷贝路径上报 (m_d2c_fence, input_snapshot_d2c_fv)，拷贝完成即可渲染下一帧；
        //   2) 双缓冲零拷贝路径经 InputBankTracker::commit_zero_copy() 上报 (m_eval_fence, bank_eval_fv[prev])，
        //      冷启动或排空后自动安全回报 final_fv；
        //   3) 非快照/DIRECT 路径如实上报 (m_eval_fence, final_fv)。
        {
            std::lock_guard<std::mutex> slk(m_shared->state_mtx);
            if (input_snapshot_copied && m_d2c_fence && input_snapshot_d2c_fv > 0u)
            {
                m_input_banks.commit_snapshot();
                m_shared->inputs_completion_fence.store(m_d2c_fence, std::memory_order_release);
                m_shared->last_inputs_fence_value.store(input_snapshot_d2c_fv, std::memory_order_release);
            }
            else if (use_zero_copy)
            {
                const std::uint64_t publish_fv =
                    m_input_banks.commit_zero_copy(bank_dec, cur_bank_key, final_fv);
                m_shared->inputs_completion_fence.store(m_eval_fence, std::memory_order_release);
                m_shared->last_inputs_fence_value.store(publish_fv, std::memory_order_release);
                if (m_input_banks.has_two_banks && !m_logged_zero_copy_active)
                {
                    m_logged_zero_copy_active = true;
                    log_zero_copy_active = true;
                    published_zero_copy_fv = publish_fv;
                }
            }
            else
            {
                m_input_banks.commit_snapshot();
                m_shared->inputs_completion_fence.store(m_eval_fence, std::memory_order_release);
                m_shared->last_inputs_fence_value.store(final_fv, std::memory_order_release);
            }
        }
        m_shared->fg_active.store(pkt.num_generated > 0u, std::memory_order_relaxed);
        m_shared->active_multiplier.store(pkt.num_generated + 1u, std::memory_order_relaxed);
    }
    if (log_zero_copy_active)
    {
        XEFG_LOG_INFO("xefg double_buffer_zero_copy active (0 MB snapshot copy, bank_eval_fv=%llu)",
                      static_cast<unsigned long long>(published_zero_copy_fv));
    }

    m_reset_next_frame = false;
    ++m_frames_evaluated;

    if (!use_worker_thread)
    {
        const HRESULT hr = PresentPacketSyncInline(pkt);
        m_virtual_idx = (m_virtual_idx + 1u) % m_virtual_count;
        WaitVirtualBackBufferReady(m_virtual_idx);
        return hr;
    }

    {
        std::lock_guard<std::mutex> lk(m_pkt_mtx);
        const double last_wake = m_soft_ll.last_wake_us();
        if (last_wake > 0.0 && enter_us >= last_wake && (enter_us - last_wake) < 200000.0)
            pkt.wake_us = last_wake;
        slot.busy = true;
        m_virtual_busy[cur_bb_idx] = true;
        const bool was_empty = (m_pkt_count == 0u);
        const std::uint32_t tail = (m_pkt_head + m_pkt_count) % kPktRingCap;
        const bool limit_queue = pkt.fixed_four && pkt.gen_fence_val[0] != 0u && m_shared &&
            m_shared->reflex_enabled.load(std::memory_order_acquire) &&
            m_shared->cfg_low_latency_enabled.load(std::memory_order_acquire) &&
            m_shared->nv_reflex.is_active();
        const bool wake = limit_queue
            ? m_first_gate.replace(pkt.gen_fence_val[0], GetCurrentThreadId(), FirstGeneratedGate::Clock::now())
            : m_first_gate.cancel();
        if (wake)
            m_done_cv.notify_all();
        m_pkt_ring[tail] = pkt;
        ++m_pkt_count;
        if (was_empty)
            m_head_queued_gen0_fv.store(pkt.num_generated > 0u ? pkt.gen_fence_val[0] : 0ull, std::memory_order_release);
    }
    m_pkt_cv.notify_one();

    m_virtual_idx = (m_virtual_idx + 1u) % m_virtual_count;
    std::uint64_t next_virt_copy_fv = 0u;
    double bb_wait_us = 0.0;
    {
        std::unique_lock<std::mutex> lk(m_pkt_mtx);
        if (m_virtual_busy[m_virtual_idx] || m_pkt_count > 1u)
        {
            const double w_start = NowUs();
            ++m_done_waiters;
            const bool bb_ready = m_done_cv.wait_for(
                lk, std::chrono::milliseconds(2000),
                [&]() {
                    return (!m_virtual_busy[m_virtual_idx] && m_pkt_count <= 1u) ||
                           !m_worker_running || m_worker_stop ||
                           m_shutting_down_proxy.load(std::memory_order_acquire);
                });
            --m_done_waiters;
            bb_wait_us = std::max(0.0, NowUs() - w_start);
            if (!bb_ready || m_virtual_busy[m_virtual_idx])
            {
                XEFG_LOG_WARN("xefg PresentImpl wait virtual_bb %u timed out or shutting down", m_virtual_idx);
                return m_shutting_down_proxy.load(std::memory_order_acquire) ? S_OK : DXGI_ERROR_DEVICE_HUNG;
            }
        }
        next_virt_copy_fv = m_virtual_copy_fence[m_virtual_idx];

        const std::uint32_t cur_mult = pkt.num_generated + 1u;
        const bool mult_changed = (m_soft_ll_prev_mult != 0u && m_soft_ll_prev_mult != cur_mult);
        m_soft_ll_prev_mult = cur_mult;
        const SoftLlMode sll_mode = cur_sll_mode;
        const double total_pw_us = slot_wait_us + bb_wait_us;
        const double gpu_p = m_gpu_period_atomic_us.load(std::memory_order_relaxed);
        SoftLowLatencyController::FrameFeedback fb {};
        fb.period_us = (gpu_p > 1500.0) ? gpu_p : m_ema_render_us;
        fb.backpressure_us = total_pw_us;
        fb.bubble_detected = queue_empty_on_enter;
        fb.reset_frame = is_reset || mult_changed;
        fb.soft_ll_enabled = (sll_mode == SoftLlMode::JitOnly || sll_mode == SoftLlMode::JitAndCap);
        m_soft_ll.on_frame_feedback(fb);
        m_soft_ll_stats.pw_sum_us += total_pw_us;
        ++m_soft_ll_stats.pw_samples;
        m_soft_ll_stats.last_margin_us = m_soft_ll.current_margin_us();
        if (queue_empty_on_enter && fb.soft_ll_enabled && !m_soft_ll.last_cap_dominant())
            ++m_soft_ll_stats.bubble_hits;
    }
    WaitVirtualBackBufferFence(next_virt_copy_fv);

    return S_OK;
}

// ============================================================================
// IUnknown
// ============================================================================
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::QueryInterface(REFIID riid, void **ppvObject)
{
    if (!ppvObject)
        return E_POINTER;
    *ppvObject = nullptr;
    if (riid == __uuidof(IUnknown) ||
        riid == __uuidof(IDXGIObject) ||
        riid == __uuidof(IDXGIDeviceSubObject) ||
        riid == __uuidof(IDXGISwapChain) ||
        riid == __uuidof(IDXGISwapChain1) ||
        riid == __uuidof(IDXGISwapChain2) ||
        riid == __uuidof(IDXGISwapChain3) ||
        (riid == __uuidof(IDXGISwapChain4) && m_real_swapchain4 != nullptr))
    {
        AddRef();
        *ppvObject = static_cast<IDXGISwapChain4 *>(this);
        return S_OK;
    }
    // 维护 COM 同一性：未知 IID 返回 E_NOINTERFACE，绝不透传内部 m_real_swapchain 造成逃逸代理。
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE XeFgSwapChainProxy::AddRef()
{
    return m_ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
}

ULONG STDMETHODCALLTYPE XeFgSwapChainProxy::Release()
{
    const ULONG r = m_ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (r == 0)
    {
        m_shutting_down_proxy.store(true, std::memory_order_release);
        const bool detaching = m_shared && m_shared->process_detaching.load(std::memory_order_acquire);
        if (m_shared)
        {
            if (!detaching)
            {
                if (m_shared->unregister_proxy_fn)
                    m_shared->unregister_proxy_fn(static_cast<IDXGISwapChain4 *>(this));
                std::lock_guard<std::mutex> lk(m_shared->state_mtx);
                if (m_shared->active_swapchain == this)
                    m_shared->active_swapchain = nullptr;
                m_shared->last_inputs_fence_value.store(0u, std::memory_order_release);
            }
            else
            {
                m_shared->last_inputs_fence_value.store(0u, std::memory_order_release);
            }
        }
        // 先尝试停机后台线程；只有 m_alive_count 归零（外部引用与后台线程保活均已释放）才 delete this，
        // 即使 StopPresentThread(2000ms) 超时也绝不让后台线程访问已析构对象。
        StopPresentThread();
        if (m_alive_count.fetch_sub(1u, std::memory_order_acq_rel) == 1u)
            delete this;
    }
    return r;
}

// ============================================================================
// IDXGIObject & IDXGIDeviceSubObject
// ============================================================================
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::SetPrivateData(REFGUID Name, UINT DataSize, const void *pData) { return m_real_swapchain->SetPrivateData(Name, DataSize, pData); }
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::SetPrivateDataInterface(REFGUID Name, const IUnknown *pUnknown) { return m_real_swapchain->SetPrivateDataInterface(Name, pUnknown); }
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::GetPrivateData(REFGUID Name, UINT *pDataSize, void *pData) { return m_real_swapchain->GetPrivateData(Name, pDataSize, pData); }
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::GetParent(REFIID riid, void **ppParent) { return m_real_swapchain->GetParent(riid, ppParent); }
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::GetDevice(REFIID riid, void **ppDevice) { return m_real_swapchain->GetDevice(riid, ppDevice); }

// ============================================================================
// IDXGISwapChain
// ============================================================================
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::Present(UINT SyncInterval, UINT Flags) { return PresentImpl(SyncInterval, Flags); }

HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::GetBuffer(UINT Buffer, REFIID riid, void **ppSurface)
{
    if (!ppSurface)
        return E_POINTER;
    if (m_virtual_initialized)
    {
        if (Buffer < m_virtual_count && m_virtual_bb[Buffer])
            return m_virtual_bb[Buffer]->QueryInterface(riid, ppSurface);
        *ppSurface = nullptr;
        return DXGI_ERROR_INVALID_CALL;
    }
    return m_real_swapchain->GetBuffer(Buffer, riid, ppSurface);
}

HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::SetFullscreenState(BOOL Fullscreen, IDXGIOutput *pTarget)
{
    std::lock_guard<std::mutex> elk(m_eval_mtx);
    if (!DrainPresentThread() || !WaitGpuIdle())
        return DXGI_ERROR_DEVICE_HUNG;
    ClearSharedInputs();
    const HRESULT hr = m_real_swapchain->SetFullscreenState(Fullscreen, pTarget);
    if (SUCCEEDED(hr))
    {
        m_is_fullscreen.store(Fullscreen != FALSE, std::memory_order_release);
        RefreshFullscreenState();
        m_reset_next_frame = true;
        m_cached_refresh_hz = 0.0f;
        m_dynamic_mfg.reset();
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::GetFullscreenState(BOOL *pFullscreen, IDXGIOutput **ppTarget)
{
    const HRESULT hr = m_real_swapchain->GetFullscreenState(pFullscreen, ppTarget);
    if (SUCCEEDED(hr) && pFullscreen)
        m_is_fullscreen.store(*pFullscreen != FALSE, std::memory_order_release);
    return hr;
}

HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::GetDesc(DXGI_SWAP_CHAIN_DESC *pDesc)
{
    const HRESULT hr = m_real_swapchain->GetDesc(pDesc);
    if (SUCCEEDED(hr) && pDesc && m_virtual_initialized)
        pDesc->BufferCount = m_virtual_count;
    return hr;
}

HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::ResizeBuffers(
    UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags)
{
    std::lock_guard<std::mutex> elk(m_eval_mtx);
    XEFG_LOG_INFO("xefg ResizeBuffers req bufs=%u %ux%u fmt=%u flags=0x%X",
                  BufferCount, Width, Height, static_cast<std::uint32_t>(NewFormat), SwapChainFlags);
    if (!DrainPresentThread() || !WaitGpuIdle())
        return DXGI_ERROR_DEVICE_HUNG;
    ClearSharedInputs();
    DestroyNgxFeature();
    DestroyEvalSlots();
    DestroyVirtualBackBuffers();
    ReleaseRealBackBuffers();

    const UINT real_bufs = std::clamp<UINT>(
        (BufferCount > 0u) ? std::max(BufferCount, 3u) : m_desc.BufferCount,
        2u, DXGI_MAX_SWAP_CHAIN_BUFFERS);
    UINT real_flags = SwapChainFlags;
    if (m_allow_tearing)
        real_flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

    HRESULT hr = m_real_swapchain->ResizeBuffers(real_bufs, Width, Height, NewFormat, real_flags);
    if (FAILED(hr) && real_flags != SwapChainFlags)
        hr = m_real_swapchain->ResizeBuffers(real_bufs, Width, Height, NewFormat, SwapChainFlags);
    if (SUCCEEDED(hr))
    {
        m_real_swapchain->GetDesc1(&m_desc);
        (void)m_real_swapchain->GetHwnd(&m_hwnd);
        m_width = m_desc.Width;
        m_height = m_desc.Height;
        m_format = strip_srgb(m_desc.Format);
        m_allow_tearing = (m_desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
        RefreshFullscreenState();
        if (BufferCount > 0u)
            m_virtual_count = std::clamp(BufferCount, 2u, kMaxVirtualBuffers);
        CacheRealBackBuffers();
        m_virtual_initialized = CreateVirtualBackBuffers();
        m_reset_next_frame = true;
        m_frames_evaluated = 0u;
        m_cached_refresh_hz = 0.0f;
        m_dynamic_mfg.reset();
        m_last_present_hr.store(S_OK, std::memory_order_release);
        if (!m_virtual_initialized)
        {
            XEFG_LOG_ERR("xefg ResizeBuffers CreateVirtualBackBuffers failed %ux%u fmt=%u",
                         m_width, m_height, static_cast<std::uint32_t>(m_format));
            return E_OUTOFMEMORY;
        }
        XEFG_LOG_INFO("xefg ResizeBuffers ok %ux%u fmt=%u virtual=%u real=%u tearing=%d fs=%d",
                      m_width, m_height, static_cast<std::uint32_t>(m_format),
                      m_virtual_count, m_real_buf_count, m_allow_tearing ? 1 : 0,
                      m_is_fullscreen.load(std::memory_order_relaxed) ? 1 : 0);
    }
    else
    {
        XEFG_LOG_ERR("xefg ResizeBuffers failed hr=0x%08lX; attempting buffer recovery",
                     static_cast<unsigned long>(hr));
        if (SUCCEEDED(m_real_swapchain->GetDesc1(&m_desc)))
        {
            m_width = m_desc.Width;
            m_height = m_desc.Height;
            m_format = strip_srgb(m_desc.Format);
            m_allow_tearing = (m_desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
            RefreshFullscreenState();
            CacheRealBackBuffers();
            m_virtual_initialized = CreateVirtualBackBuffers();
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::ResizeTarget(const DXGI_MODE_DESC *pNewTargetParameters) { return m_real_swapchain->ResizeTarget(pNewTargetParameters); }
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::GetContainingOutput(IDXGIOutput **ppOutput) { return m_real_swapchain->GetContainingOutput(ppOutput); }
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::GetFrameStatistics(DXGI_FRAME_STATISTICS *pStats) { return m_real_swapchain->GetFrameStatistics(pStats); }
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::GetLastPresentCount(UINT *pLastPresentCount) { return m_real_swapchain->GetLastPresentCount(pLastPresentCount); }

// ============================================================================
// IDXGISwapChain1
// ============================================================================
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::GetDesc1(DXGI_SWAP_CHAIN_DESC1 *pDesc)
{
    const HRESULT hr = m_real_swapchain->GetDesc1(pDesc);
    if (SUCCEEDED(hr) && pDesc && m_virtual_initialized)
        pDesc->BufferCount = m_virtual_count;
    return hr;
}
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pDesc) { return m_real_swapchain->GetFullscreenDesc(pDesc); }
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::GetHwnd(HWND *pHwnd) { return m_real_swapchain->GetHwnd(pHwnd); }
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::GetCoreWindow(REFIID refiid, void **ppUnk) { return m_real_swapchain->GetCoreWindow(refiid, ppUnk); }
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::Present1(UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS *) { return PresentImpl(SyncInterval, PresentFlags); }
BOOL STDMETHODCALLTYPE XeFgSwapChainProxy::IsTemporaryMonoSupported() { return m_real_swapchain->IsTemporaryMonoSupported(); }
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::GetRestrictToOutput(IDXGIOutput **ppRestrictToOutput) { return m_real_swapchain->GetRestrictToOutput(ppRestrictToOutput); }
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::SetBackgroundColor(const DXGI_RGBA *pColor) { return m_real_swapchain->SetBackgroundColor(pColor); }
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::GetBackgroundColor(DXGI_RGBA *pColor) { return m_real_swapchain->GetBackgroundColor(pColor); }
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::SetRotation(DXGI_MODE_ROTATION Rotation) { return m_real_swapchain->SetRotation(Rotation); }
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::GetRotation(DXGI_MODE_ROTATION *pRotation) { return m_real_swapchain->GetRotation(pRotation); }

// ============================================================================
// IDXGISwapChain2
// ============================================================================
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::SetSourceSize(UINT Width, UINT Height) { return m_real_swapchain->SetSourceSize(Width, Height); }
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::GetSourceSize(UINT *pWidth, UINT *pHeight) { return m_real_swapchain->GetSourceSize(pWidth, pHeight); }
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::SetMaximumFrameLatency(UINT MaxLatency) { return m_real_swapchain->SetMaximumFrameLatency(MaxLatency); }
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::GetMaximumFrameLatency(UINT *pMaxLatency) { return m_real_swapchain->GetMaximumFrameLatency(pMaxLatency); }
HANDLE STDMETHODCALLTYPE XeFgSwapChainProxy::GetFrameLatencyWaitableObject() { return m_real_swapchain->GetFrameLatencyWaitableObject(); }
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::SetMatrixTransform(const DXGI_MATRIX_3X2_F *pMatrix) { return m_real_swapchain->SetMatrixTransform(pMatrix); }
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::GetMatrixTransform(DXGI_MATRIX_3X2_F *pMatrix) { return m_real_swapchain->GetMatrixTransform(pMatrix); }

// ============================================================================
// IDXGISwapChain3
// ============================================================================
UINT STDMETHODCALLTYPE XeFgSwapChainProxy::GetCurrentBackBufferIndex()
{
    if (m_virtual_initialized)
        return m_virtual_idx;
    return m_real_swapchain->GetCurrentBackBufferIndex();
}

HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace, UINT *pColorSpaceSupport) { return m_real_swapchain->CheckColorSpaceSupport(ColorSpace, pColorSpaceSupport); }

HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace)
{
    std::lock_guard<std::mutex> elk(m_eval_mtx);
    XEFG_LOG_INFO("xefg SetColorSpace1 cs=%u", static_cast<std::uint32_t>(ColorSpace));
    if (!DrainPresentThread() || !WaitGpuIdle())
        return DXGI_ERROR_DEVICE_HUNG;
    const HRESULT hr = m_real_swapchain->SetColorSpace1(ColorSpace);
    if (SUCCEEDED(hr))
        m_reset_next_frame = true;
    return hr;
}

HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::ResizeBuffers1(
    UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format, UINT SwapChainFlags,
    const UINT *pCreationNodeMask, IUnknown *const *ppPresentQueue)
{
    std::lock_guard<std::mutex> elk(m_eval_mtx);
    XEFG_LOG_INFO("xefg ResizeBuffers1 req bufs=%u %ux%u fmt=%u flags=0x%X",
                  BufferCount, Width, Height, static_cast<std::uint32_t>(Format), SwapChainFlags);
    if (!DrainPresentThread() || !WaitGpuIdle())
        return DXGI_ERROR_DEVICE_HUNG;
    ClearSharedInputs();
    DestroyNgxFeature();
    DestroyEvalSlots();
    DestroyVirtualBackBuffers();
    ReleaseRealBackBuffers();

    const UINT caller_bufs = (BufferCount > 0u) ? BufferCount : m_virtual_count;
    const UINT real_bufs = std::clamp<UINT>(
        (BufferCount > 0u) ? std::max(BufferCount, 3u) : m_desc.BufferCount,
        2u, DXGI_MAX_SWAP_CHAIN_BUFFERS);
    UINT real_flags = SwapChainFlags;
    if (m_allow_tearing)
        real_flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

    // 使用定长栈数组零堆分配（兼容无 /EHsc Release），保留调用方 [0..caller_bufs-1] 并在扩充时仅补齐尾部。
    UINT masks[DXGI_MAX_SWAP_CHAIN_BUFFERS] {};
    IUnknown *queues[DXGI_MAX_SWAP_CHAIN_BUFFERS] {};
    const UINT *use_masks = pCreationNodeMask;
    IUnknown *const *use_queues = ppPresentQueue;
    if (pCreationNodeMask && real_bufs != caller_bufs && caller_bufs > 0u)
    {
        for (UINT i = 0; i < real_bufs; ++i)
            masks[i] = (i < caller_bufs) ? pCreationNodeMask[i] : pCreationNodeMask[0];
        use_masks = masks;
    }
    if (ppPresentQueue)
    {
        if (m_dedicated_present_queue && m_present_queue)
        {
            for (UINT i = 0; i < real_bufs; ++i)
                queues[i] = static_cast<IUnknown *>(m_present_queue);
            use_queues = queues;
        }
        else if (real_bufs != caller_bufs && caller_bufs > 0u)
        {
            for (UINT i = 0; i < real_bufs; ++i)
                queues[i] = (i < caller_bufs) ? ppPresentQueue[i] : ppPresentQueue[0];
            use_queues = queues;
        }
    }

    HRESULT hr = m_real_swapchain->ResizeBuffers1(real_bufs, Width, Height, Format, real_flags, use_masks, use_queues);
    if (FAILED(hr) && real_flags != SwapChainFlags)
        hr = m_real_swapchain->ResizeBuffers1(real_bufs, Width, Height, Format, SwapChainFlags, use_masks, use_queues);
    if (SUCCEEDED(hr))
    {
        m_real_swapchain->GetDesc1(&m_desc);
        (void)m_real_swapchain->GetHwnd(&m_hwnd);
        m_width = m_desc.Width;
        m_height = m_desc.Height;
        m_format = strip_srgb(m_desc.Format);
        m_allow_tearing = (m_desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
        RefreshFullscreenState();
        if (BufferCount > 0u)
            m_virtual_count = std::clamp(BufferCount, 2u, kMaxVirtualBuffers);
        CacheRealBackBuffers();
        m_virtual_initialized = CreateVirtualBackBuffers();
        m_reset_next_frame = true;
        m_frames_evaluated = 0u;
        m_cached_refresh_hz = 0.0f;
        m_dynamic_mfg.reset();
        m_last_present_hr.store(S_OK, std::memory_order_release);
        if (!m_virtual_initialized)
        {
            XEFG_LOG_ERR("xefg ResizeBuffers1 CreateVirtualBackBuffers failed %ux%u fmt=%u",
                         m_width, m_height, static_cast<std::uint32_t>(m_format));
            return E_OUTOFMEMORY;
        }
        XEFG_LOG_INFO("xefg ResizeBuffers1 ok %ux%u fmt=%u virtual=%u real=%u tearing=%d fs=%d",
                      m_width, m_height, static_cast<std::uint32_t>(m_format),
                      m_virtual_count, m_real_buf_count, m_allow_tearing ? 1 : 0,
                      m_is_fullscreen.load(std::memory_order_relaxed) ? 1 : 0);
    }
    else
    {
        XEFG_LOG_ERR("xefg ResizeBuffers1 failed hr=0x%08lX; attempting buffer recovery",
                     static_cast<unsigned long>(hr));
        if (SUCCEEDED(m_real_swapchain->GetDesc1(&m_desc)))
        {
            m_width = m_desc.Width;
            m_height = m_desc.Height;
            m_format = strip_srgb(m_desc.Format);
            m_allow_tearing = (m_desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
            RefreshFullscreenState();
            CacheRealBackBuffers();
            m_virtual_initialized = CreateVirtualBackBuffers();
        }
    }
    return hr;
}

// ============================================================================
// IDXGISwapChain4
// ============================================================================
HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size, void *pMetaData)
{
    if (m_real_swapchain4)
    {
        std::lock_guard<std::mutex> elk(m_eval_mtx);
        if (!DrainPresentThread() || !WaitGpuIdle())
            return DXGI_ERROR_DEVICE_HUNG;
        return m_real_swapchain4->SetHDRMetaData(Type, Size, pMetaData);
    }
    return E_NOINTERFACE;
}

#undef XEFG_LOG_ERR
#undef XEFG_LOG_WARN
#undef XEFG_LOG_INFO
#undef XEFG_LOG_DBG

} // namespace xefg_native
