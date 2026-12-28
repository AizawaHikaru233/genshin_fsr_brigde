// XeFgSwapChain.cpp —— 原生内置 XeFG 三队列解耦交换链代理与 GPU 锚定帧节拍调度器实现。
// 零 C++ 异常依赖（兼容无 /EHsc Release），无独立日志文件（全部统一写入 Dx11FsrBridge.log）。

#include "XeFgSwapChain.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <immintrin.h>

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
#if defined(DX11FSRBRIDGE_RELEASE_RUNTIME)
#define XEFG_LOG_DBG(fmt, ...)  do {} while (0)
#else
#define XEFG_LOG_DBG(fmt, ...)  do { if (m_shared) xefg_logf(m_shared->log_fn, 4, fmt, ##__VA_ARGS__); } while (0)
#endif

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

        if (rem > 350.0 && h_timer)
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
        if (rem > 2000.0)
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

    // 分频自旋：每 16 次 _mm_pause (~0.5us) 测一次 QPC，每 256 次 (~8-10us) 才查一次跨 DLL GPU Fence，
    // 显著降低 3x-6x 下高优先级线程的 CPU 占用与总线监听开销，同时保持微秒级节拍精度。
    std::uint32_t spin_iter = 0u;
    while (true)
    {
        for (int k = 0; k < 16; ++k)
            _mm_pause();
        if (NowUs() >= target_us)
            return false;
        if ((++spin_iter & 15u) == 0u)
        {
            if (m_worker_stop_atomic.load(std::memory_order_relaxed) ||
                m_worker_drain_atomic.load(std::memory_order_acquire))
                return true;
            if (allow_backlog_abort && IsTrueBacklog())
                return true;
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
    // 析构入口先摘除全局指针与外部输入围栏引用，防止并发 sl_shutdown/sl_free_resources 拿到正在析构的对象。
    if (m_shared)
    {
        if (m_shared->unregister_proxy_fn)
            m_shared->unregister_proxy_fn(static_cast<IDXGISwapChain4 *>(this));
        {
            std::lock_guard<std::mutex> lk(m_shared->state_mtx);
            if (m_shared->active_swapchain == this)
                m_shared->active_swapchain = nullptr;
        }
        ID3D12Fence *expected = m_eval_fence;
        if (expected)
            m_shared->inputs_completion_fence.compare_exchange_strong(
                expected, nullptr, std::memory_order_acq_rel, std::memory_order_relaxed);
    }

    ShutdownAndDrain();

    DestroyNgxFeature();
    DestroyEvalSlots();
    DestroyVirtualBackBuffers();
    ReleaseRealBackBuffers();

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
    if (m_pace_timer) { CloseHandle(m_pace_timer); m_pace_timer = nullptr; }

    if (m_compute_queue) { m_compute_queue->Release(); m_compute_queue = nullptr; }
    m_eval_queue = nullptr;
    if (m_real_swapchain4) { m_real_swapchain4->Release(); m_real_swapchain4 = nullptr; }
    if (m_real_swapchain) { m_real_swapchain->Release(); m_real_swapchain = nullptr; }
    if (m_present_queue) { m_present_queue->Release(); m_present_queue = nullptr; }
    if (m_cmd_queue) { m_cmd_queue->Release(); m_cmd_queue = nullptr; }
    if (m_device) { m_device->Release(); m_device = nullptr; }
    XEFG_LOG_INFO("xefg swapchain_proxy destroyed");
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
    m_pace_timer = CreateWaitableTimerExW(nullptr, nullptr, kHighResTimer, TIMER_ALL_ACCESS);
    if (!m_pace_timer)
        m_pace_timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);

    if (m_shared)
        m_shared->inputs_completion_fence.store(m_eval_fence, std::memory_order_release);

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
    if (!m_shared)
        return;
    std::lock_guard<std::mutex> lk(m_shared->state_mtx);
    m_shared->current_inputs.depth = {};
    m_shared->current_inputs.mvecs = {};
    m_shared->current_inputs.hudless = {};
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

void XeFgSwapChainProxy::DestroyEvalSlots()
{
    for (std::uint32_t s = 0; s < kEvalSlotCount; ++s)
    {
        for (std::uint32_t i = 0; i < kMaxGeneratedFrames; ++i)
        {
            if (m_slots[s].list[i]) { m_slots[s].list[i]->Release(); m_slots[s].list[i] = nullptr; }
            if (m_slots[s].alloc[i]) { m_slots[s].alloc[i]->Release(); m_slots[s].alloc[i] = nullptr; }
            if (m_slots[s].interp_out[i]) { m_slots[s].interp_out[i]->Release(); m_slots[s].interp_out[i] = nullptr; }
        }
        m_slots[s].last_fence_val = 0u;
        m_slots[s].copy_fence_val = 0u;
        m_slots[s].busy = false;
    }
}

bool XeFgSwapChainProxy::FallbackEvalQueueToDirect(const char *reason)
{
    if (!m_use_async_compute)
        return false;
    XEFG_LOG_WARN("xefg async_compute auto fallback -> DIRECT (reason=%s)", reason ? reason : "unknown");

    DrainPresentThread();
    WaitGpuIdle();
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

bool XeFgSwapChainProxy::EnsureNgxFeature(const FrameInputSnapshot &snap)
{
    if (!m_shared || !m_shared->ngx.initialized || !m_shared->ngx.CreateFeature)
        return false;

    if (m_ngx_handle && m_ngx_width == m_width && m_ngx_height == m_height && m_ngx_format == m_format)
        return true;

    if (m_ngx_handle)
    {
        DrainPresentThread();
        WaitGpuIdle();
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
        if (snap.hudless.valid && snap.hudless.resource)
        {
            const D3D12_RESOURCE_DESC hd = snap.hudless.resource->GetDesc();
            if (hd.Width == m_width && hd.Height == m_height && formats_compatible(hd.Format, m_format))
                m_eval_params.Set("DLSSG.HUDLessBufferFormat", static_cast<unsigned int>(hd.Format));
        }
        m_eval_params.Set("DLSSG.MultiFrameCountMax", kMaxGeneratedFrames);
        m_eval_params.Set("DLSSG.EnableAutoDynamicRes", 0u);

        NgxHandle *handle = nullptr;
        const NgxResult res = m_shared->ngx.CreateFeature(cl, kNgxFeatureFrameGeneration, &m_eval_params, &handle);
        if (FAILED(cl->Close()))
            return false;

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
            return false;
        m_slots[0].last_fence_val = fv;
        WaitForFence(m_eval_fence, m_eval_fence_event, fv);

        if (res == kNgxResultSuccess && handle)
        {
            m_ngx_handle = handle;
            m_ngx_width = m_width;
            m_ngx_height = m_height;
            m_ngx_format = m_format;
            m_frames_evaluated = 0u;
            m_reset_next_frame = true;
            XEFG_LOG_INFO("xefg ngx feature created handle=%p %ux%u fmt=%u queue=%s",
                          static_cast<void *>(m_ngx_handle), m_width, m_height,
                          static_cast<std::uint32_t>(m_format),
                          m_use_async_compute ? "COMPUTE" : "DIRECT");
            return true;
        }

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
    if (m_ngx_handle && m_shared && m_shared->ngx.ReleaseFeature)
    {
        XEFG_LOG_INFO("xefg releasing ngx feature handle=%p", static_cast<void *>(m_ngx_handle));
        m_shared->ngx.ReleaseFeature(m_ngx_handle);
    }
    m_ngx_handle = nullptr;
    m_ngx_width = 0u;
    m_ngx_height = 0u;
    m_ngx_format = DXGI_FORMAT_UNKNOWN;
    m_frames_evaluated = 0u;
    m_reset_next_frame = true;
}

void XeFgSwapChainProxy::ReleaseNgxResources()
{
    DrainPresentThread();
    WaitGpuIdle();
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
        // 仅在上次等待超时后才 ResetEvent，避免每帧无谓内核态切换；常态 WAIT_OBJECT_0 已自动复位。
        if (m_fence_evt_dirty.load(std::memory_order_relaxed))
            ResetEvent(evt);
        if (SUCCEEDED(fence->SetEventOnCompletion(value, evt)))
        {
            const DWORD wr0 = WaitForSingleObject(evt, 5000);
            if (wr0 == WAIT_OBJECT_0)
            {
                if (!m_fence_evt_dirty.load(std::memory_order_relaxed))
                    return true;
                const std::uint64_t now_v = fence->GetCompletedValue();
                if (now_v == UINT64_MAX)
                    return false;
                if (now_v >= value)
                {
                    m_fence_evt_dirty.store(false, std::memory_order_relaxed);
                    return true;
                }
            }
            m_fence_evt_dirty.store(true, std::memory_order_relaxed);
            for (int tries = 0; tries < 25; ++tries)
            {
                const std::uint64_t now_v = fence->GetCompletedValue();
                if (now_v == UINT64_MAX)
                    return false;
                if (now_v >= value)
                    return true;
                if (m_device && FAILED(m_device->GetDeviceRemovedReason()))
                    return false;
                ResetEvent(evt);
                if (FAILED(fence->SetEventOnCompletion(value, evt)))
                    break;
                const DWORD wr = WaitForSingleObject(evt, 200);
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

void XeFgSwapChainProxy::WaitGpuIdle()
{
    if (m_cmd_queue && m_d2c_fence)
    {
        std::uint64_t dv = 0u;
        {
            std::lock_guard<std::mutex> qlk(m_queue_mtx);
            const std::uint64_t next_dv = m_d2c_fence_val + 1u;
            if (SUCCEEDED(m_cmd_queue->Signal(m_d2c_fence, next_dv)))
                dv = m_d2c_fence_val = next_dv;
        }
        if (dv > 0u)
            WaitForFence(m_d2c_fence, m_d2c_fence_event, dv);
    }
    if (m_eval_queue && m_eval_fence)
    {
        std::uint64_t fv = 0u;
        if (m_use_async_compute)
        {
            const std::uint64_t next_fv = m_eval_fence_val + 1u;
            if (SUCCEEDED(m_eval_queue->Signal(m_eval_fence, next_fv)))
                fv = m_eval_fence_val = next_fv;
        }
        else
        {
            std::lock_guard<std::mutex> qlk(m_queue_mtx);
            const std::uint64_t next_fv = m_eval_fence_val + 1u;
            if (SUCCEEDED(m_cmd_queue->Signal(m_eval_fence, next_fv)))
                fv = m_eval_fence_val = next_fv;
        }
        if (fv > 0u)
            WaitForFence(m_eval_fence, m_eval_fence_event, fv);
    }
    if (m_present_queue && m_present_fence)
    {
        std::uint64_t pv = 0u;
        {
            std::lock_guard<std::mutex> plk(m_dedicated_present_queue ? m_present_queue_mtx : m_queue_mtx);
            const std::uint64_t next_pv = m_present_fence_val + 1u;
            if (SUCCEEDED(m_present_queue->Signal(m_present_fence, next_pv)))
                pv = m_present_fence_val = next_pv;
        }
        if (pv > 0u)
            WaitForFence(m_present_fence, m_main_present_fence_event, pv);
    }
}

void XeFgSwapChainProxy::EnsurePresentThread()
{
    std::lock_guard<std::mutex> lk(m_pkt_mtx);
    if (m_worker_running)
        return;
    m_worker_stop = false;
    m_worker_stop_atomic.store(false, std::memory_order_release);
    m_worker_drain_atomic.store(false, std::memory_order_release);
    m_worker_running = true;
    m_worker_thread = std::thread(&XeFgSwapChainProxy::PresentThreadMain, this);
}

void XeFgSwapChainProxy::DrainPresentThread()
{
    {
        std::unique_lock<std::mutex> lk(m_pkt_mtx);
        if (!m_worker_running)
            return;
        m_worker_drain_atomic.store(true, std::memory_order_release);
        if (m_pkt_wake_event)
            SetEvent(m_pkt_wake_event);
        if (m_pkt_count > 0u || m_worker_busy)
        {
            ++m_done_waiters;
            m_done_cv.wait(lk, [&]() { return (m_pkt_count == 0u && !m_worker_busy) || !m_worker_running; });
            --m_done_waiters;
        }
        m_worker_drain_atomic.store(false, std::memory_order_release);
        if (m_pkt_wake_event)
            ResetEvent(m_pkt_wake_event);
    }
    // 归零外部输入围栏前先确保 GPU 侧已读完上一帧输入，避免 FG-ON->OFF 瞬态覆写仍在使用的深度/MV。
    if (m_prev_inputs_fence_val > 0u && m_eval_fence)
        WaitForFence(m_eval_fence, m_eval_fence_event, m_prev_inputs_fence_val);
    m_prev_inputs_fence_val = 0u;
    if (m_shared)
        m_shared->last_inputs_fence_value.store(0u, std::memory_order_release);
}

void XeFgSwapChainProxy::StopPresentThread()
{
    {
        std::lock_guard<std::mutex> lk(m_pkt_mtx);
        if (!m_worker_running)
            return;
        m_worker_stop = true;
        m_worker_stop_atomic.store(true, std::memory_order_release);
        m_worker_drain_atomic.store(true, std::memory_order_release);
    }
    if (m_pkt_wake_event)
        SetEvent(m_pkt_wake_event);
    m_pkt_cv.notify_all();
    if (m_worker_thread.joinable())
        m_worker_thread.join();
    {
        std::lock_guard<std::mutex> lk(m_pkt_mtx);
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
}

void XeFgSwapChainProxy::ShutdownAndDrain()
{
    DrainPresentThread();
    StopPresentThread();
    WaitGpuIdle();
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
            fv = m_present_fence_val = next_fv;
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

    UINT p_flags = Flags;
    if (SyncInterval > 0u || m_is_fullscreen.load(std::memory_order_acquire) || !m_allow_tearing)
        p_flags &= ~DXGI_PRESENT_ALLOW_TEARING;
    hr = m_real_swapchain->Present(SyncInterval, p_flags);
    m_last_real_present_us = NowUs();
    return hr;
}

void XeFgSwapChainProxy::PresentThreadMain()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    XEFG_LOG_INFO("xefg present_worker started");

    m_last_gen0_ready_us = 0.0;
    m_gpu_period_us = 0.0;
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
    double gen1_late_ema_us = 0.0;
    std::uint32_t last_phase_mult = 0u;

    auto record_present_gap = [&](double now_us) {
        if (m_last_real_present_us > 0.0)
        {
            const double gap = now_us - m_last_real_present_us;
            if (gap > 50.0 && gap < 50000.0)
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
        {
            std::unique_lock<std::mutex> lk(m_pkt_mtx);
            m_pkt_cv.wait(lk, [&]() { return m_worker_stop || m_pkt_count > 0u; });
            if (m_worker_stop && m_pkt_count == 0u)
                break;
            pkt = m_pkt_ring[m_pkt_head];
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

        // 0) 以 gen[0] 真实 GPU 完成时刻作为节拍锚点（后台线程等待，零主线程阻塞）
        bool waited_for_gen0 = false;
        if (pkt.num_generated > 0u && pkt.gen_fence_val[0] > 0u && m_eval_fence)
        {
            if (m_eval_fence->GetCompletedValue() < pkt.gen_fence_val[0])
            {
                waited_for_gen0 = true;
                WaitForFence(m_eval_fence, m_worker_eval_event, pkt.gen_fence_val[0]);
            }
            else
            {
                ++stat_early_gen0;
            }
        }

        const double ready_us = NowUs();
        if (stat_window_start_us == 0.0)
            stat_window_start_us = ready_us;

        if (pkt.num_generated > 0u && m_last_gen0_ready_us > 0.0)
        {
            const double gpu_dt = ready_us - m_last_gen0_ready_us;
            if (gpu_dt >= 1500.0 && gpu_dt <= 50000.0)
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
            }
        }
        if (pkt.num_generated > 0u)
            m_last_gen0_ready_us = ready_us;

        double base_period_us = (m_gpu_period_us > 1500.0) ? m_gpu_period_us : pkt.dt_real_us;
        if (!waited_for_gen0 && pkt.num_generated > 0u)
            base_period_us = std::min(base_period_us, pkt.dt_real_us) * 0.94;

        const double step_us = (total_presents > 1u)
            ? std::clamp((base_period_us * 0.98) / static_cast<double>(total_presents), 350.0, 20000.0)
            : 0.0;

        const bool is_fs_now = m_is_fullscreen.load(std::memory_order_acquire);
        const UINT gen_flags = (m_allow_tearing && !is_fs_now) ? DXGI_PRESENT_ALLOW_TEARING : 0u;
        std::uint64_t last_gen_copy_fv = 0u;
        double anchor_us = ready_us;
        double last_pkt_present_us = 0.0;
        bool had_late_gen = false;
        double applied_phase_us = 0.0;

        auto report_present_result = [&](HRESULT hr)
        {
            if (FAILED(hr) || hr == DXGI_STATUS_OCCLUDED)
                m_last_present_hr.store(hr, std::memory_order_release);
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
        if (pkt.num_generated < 2u)
            gen1_late_ema_us = 0.0;

        // 1) 呈递全部生成帧 0..N-1（绝不丢弃生成帧）
        // 睡前预提交 4K CopyResource 到独立 Present 队列，使拷贝与节拍等待 100% 重叠，醒后直达 Present。
        for (std::uint32_t g = 0; g < pkt.num_generated; ++g)
        {
            if (m_shared && m_shared->shutting_down.load(std::memory_order_relaxed))
                break;

            const UINT ring_idx = (m_present_cmd_cursor++) % kPresentCmdCount;
            std::uint64_t copy_fv = 0u;
            const bool copy_ok = SUCCEEDED(
                CopyResourceToRealBB(pkt.gen_res[g], ring_idx, pkt.gen_fence_val[g], 0u, &copy_fv));
            if (copy_ok)
                last_gen_copy_fv = copy_fv;

            double target_g_us = 0.0;
            if (g == 0u)
            {
                if (!waited_for_gen0 && m_last_real_present_us > 0.0 && step_us > 0.0)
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
                // 仅当本包前一拍确实发生了 GPU 晚点(had_late_gen)且无真积压时，保底最小帧间隔防 5x/6x 尾拍连发；
                // 不再用旧 anchor 做过严 max_target 截断（PreciseSleepOrWake 已自带 IsTrueBacklog 立即唤醒保护）。
                if (had_late_gen && last_pkt_present_us > 0.0 && !IsTrueBacklog())
                {
                    const double min_target = last_pkt_present_us + step_us * 0.78;
                    if (min_target > target)
                        target = min_target;
                }
                target_g_us = target;
                const double now = NowUs();
                if (target > now && (target - now) <= step_us * 2.0)
                {
                    if (PreciseSleepOrWake(target, true))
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
                    WaitForFence(m_eval_fence, m_worker_eval_event, pkt.gen_fence_val[g]);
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
                const HRESULT hr = m_real_swapchain->Present(0, gen_flags);
                report_present_result(hr);
                const double presented_us = NowUs();
                last_pkt_present_us = presented_us;
                record_present_gap(presented_us);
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
        const bool skip_real = (pkt.only_interpolated && pkt.num_generated > 0u);
        if (!skip_real && (!m_shared || !m_shared->shutting_down.load(std::memory_order_relaxed)))
        {
            const UINT ring_idx = (m_present_cmd_cursor++) % kPresentCmdCount;
            const bool real_copy_ok = SUCCEEDED(
                CopyResourceToRealBB(pkt.real_bb, ring_idx, pkt.final_fence_val, 0u, &real_copy_fv));

            if (pkt.num_generated > 0u && step_us > 0.0)
            {
                double target = anchor_us + step_us * static_cast<double>(pkt.num_generated);
                if (had_late_gen && last_pkt_present_us > 0.0 && !IsTrueBacklog())
                {
                    const double min_target = last_pkt_present_us + step_us * 0.78;
                    if (min_target > target)
                        target = min_target;
                }
                const double now = NowUs();
                if (target > now && (target - now) <= step_us * 2.0)
                {
                    if (PreciseSleepOrWake(target, true))
                        ++stat_wake_aborts;
                }
            }

            if (real_copy_ok && (!m_shared || !m_shared->shutting_down.load(std::memory_order_relaxed)))
            {
                const UINT real_sync = pkt.sync_interval;
                UINT real_flags = pkt.flags;
                if (real_sync > 0u || is_fs_now || !m_allow_tearing)
                    real_flags &= ~DXGI_PRESENT_ALLOW_TEARING;
                else if (m_allow_tearing && !is_fs_now)
                    real_flags |= DXGI_PRESENT_ALLOW_TEARING;

                const HRESULT hr = m_real_swapchain->Present(real_sync, real_flags);
                report_present_result(hr);
                record_present_gap(NowUs());
            }
            else if (!real_copy_ok)
            {
                // 拷贝失败时 real_copy_fv == 0，先等待 m_eval_fence 确保 EvaluateFeature 已读完 virtual_bb。
                WaitForFence(m_eval_fence, m_worker_eval_event, pkt.final_fence_val);
            }
        }
        else
        {
            WaitForFence(m_eval_fence, m_worker_eval_event, pkt.final_fence_val);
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
            m_virtual_copy_fence[pkt.virtual_bb_idx] = real_copy_fv;
            m_virtual_busy[pkt.virtual_bb_idx] = false;
            m_worker_busy = false;
            notify_after_bb = (m_done_waiters > 0u);
        }
        if (notify_after_bb)
            m_done_cv.notify_all();
    }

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

std::uint32_t XeFgSwapChainProxy::ResolveFrameGenCount(const DlssgRuntimeOptions &opts)
{
    if (opts.mode == sl::DLSSGMode::eDynamic)
    {
        const float target_fps = (std::isfinite(opts.dynamic_target_fps) && opts.dynamic_target_fps > 1.0f)
            ? opts.dynamic_target_fps
            : DetectDisplayRefreshRate();
        const double base_fps = (m_ema_render_us > 1000.0) ? (1000000.0 / m_ema_render_us) : 60.0;
        const double ratio = std::clamp(
            static_cast<double>(target_fps) / base_fps,
            2.0,
            static_cast<double>(kMaxGeneratedFrames + 1u));
        const int desired_mult = std::clamp(
            static_cast<int>(std::lround(ratio)), 2, static_cast<int>(kMaxGeneratedFrames + 1u));
        const std::uint32_t desired_n = static_cast<std::uint32_t>(desired_mult - 1);

        if (desired_n != m_dynamic_current_n)
        {
            if (desired_n == m_dynamic_pending_n)
            {
                if (++m_dynamic_stable_frames >= 20u)
                {
                    XEFG_LOG_INFO("xefg dynamic_mfg switch %ux -> %ux (base=%.1f target=%.1f)",
                                  m_dynamic_current_n + 1u, desired_n + 1u, base_fps, target_fps);
                    m_dynamic_current_n = desired_n;
                    m_dynamic_stable_frames = 0u;
                }
            }
            else
            {
                m_dynamic_pending_n = desired_n;
                m_dynamic_stable_frames = 1u;
            }
        }
        else
        {
            m_dynamic_stable_frames = 0u;
        }
        return m_dynamic_current_n;
    }

    return std::clamp(opts.num_frames_to_generate, 1u, kMaxGeneratedFrames);
}

HRESULT XeFgSwapChainProxy::PresentImpl(UINT SyncInterval, UINT Flags)
{
    if (Flags & DXGI_PRESENT_TEST)
    {
        DrainPresentThread();
        return m_real_swapchain->Present(SyncInterval, Flags);
    }
    if (!m_virtual_initialized || !m_virtual_bb[m_virtual_idx])
        return m_real_swapchain->Present(SyncInterval, Flags);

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
            DrainPresentThread();
            return m_real_swapchain->Present(SyncInterval, DXGI_PRESENT_TEST);
        }
    }

    const double enter_us = NowUs();
    if (m_last_present_enter_us > 0.0)
    {
        const double dt_us = enter_us - m_last_present_enter_us;
        if (dt_us >= 1500.0 && dt_us <= 50000.0)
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
        }
    }
    m_last_present_enter_us = enter_us;

    DlssgRuntimeOptions opts {};
    FrameInputSnapshot snap {};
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
        // 消费当帧原始 ID3D12Resource* 标签，防止切场景/缩放后未重新 SetTag 时解引用已释放资源。
        m_shared->current_inputs.depth = {};
        m_shared->current_inputs.mvecs = {};
        m_shared->current_inputs.hudless = {};
    }

    const bool want_fg = m_shared &&
                         (opts.mode != sl::DLSSGMode::eOff) &&
                         m_shared->ngx.initialized &&
                         !m_shared->shutting_down.load(std::memory_order_relaxed) &&
                         (m_width >= 64u && m_height >= 64u);
    const bool has_inputs = snap.depth.valid && snap.mvecs.valid &&
                            snap.depth.resource != nullptr && snap.mvecs.resource != nullptr;

    ID3D12Resource *cur_bb = m_virtual_bb[m_virtual_idx];
    const std::uint32_t cur_bb_idx = m_virtual_idx;

    if (!want_fg || !has_inputs)
    {
        DrainPresentThread();
        if (!want_fg && m_ngx_handle && !(opts.flags & sl::DLSSGFlags::eRetainResourcesWhenOff))
        {
            WaitGpuIdle();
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

    if (!EnsureNgxFeature(snap))
    {
        DrainPresentThread();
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

    const std::uint32_t N = ResolveFrameGenCount(opts);
    EnsurePresentThread();

    const std::uint32_t slot_idx = (m_eval_slot_cursor++) % kEvalSlotCount;

    std::uint64_t slot_copy_fv = 0u;
    {
        std::unique_lock<std::mutex> lk(m_pkt_mtx);
        if (m_slots[slot_idx].busy)
        {
            ++m_done_waiters;
            m_done_cv.wait(lk, [&]() { return !m_slots[slot_idx].busy || !m_worker_running || m_worker_stop; });
            --m_done_waiters;
        }
        slot_copy_fv = m_slots[slot_idx].copy_fence_val;
    }
    // 仅在 CPU 等 m_eval_fence 以安全 Reset 命令分配器；
    // interp_out 的拷贝保护(slot_copy_fv) 改由 GPU 队列级 Wait 完成，消除主线程 CPU 气泡。
    if (m_slots[slot_idx].last_fence_val > 0u)
    {
        if (!WaitForFence(m_eval_fence, m_eval_fence_event, m_slots[slot_idx].last_fence_val))
        {
            DrainPresentThread();
            return DXGI_ERROR_DEVICE_REMOVED;
        }
    }

    if (!EnsureEvalSlotResources(slot_idx, N))
    {
        DrainPresentThread();
        const HRESULT hr = CopyAndPresentSync(cur_bb, cur_bb_idx, SyncInterval, Flags);
        m_virtual_idx = (m_virtual_idx + 1u) % m_virtual_count;
        WaitVirtualBackBufferReady(m_virtual_idx);
        return hr;
    }

    EvalSlot &slot = m_slots[slot_idx];

    ID3D12Resource *hudless_res = nullptr;
    if (snap.hudless.valid && snap.hudless.resource)
    {
        const D3D12_RESOURCE_DESC hd = snap.hudless.resource->GetDesc();
        if (hd.Width == m_width && hd.Height == m_height && formats_compatible(hd.Format, m_format))
            hudless_res = snap.hudless.resource;
    }

    if (m_frames_evaluated == 0u)
    {
        const auto dd = snap.depth.resource->GetDesc();
        const auto md = snap.mvecs.resource->GetDesc();
        XEFG_LOG_INFO(
            "xefg first_eval bb=%ux%u(fmt=%u) depth=%ux%u(fmt=%u,st=0x%X) mv=%ux%u(fmt=%u,st=0x%X) hud=%p(st=0x%X) queue=%s",
            m_width, m_height, static_cast<std::uint32_t>(m_format),
            static_cast<std::uint32_t>(dd.Width), dd.Height, static_cast<std::uint32_t>(dd.Format), snap.depth.state,
            static_cast<std::uint32_t>(md.Width), md.Height, static_cast<std::uint32_t>(md.Format), snap.mvecs.state,
            static_cast<void *>(hudless_res), snap.hudless.state,
            m_use_async_compute ? "COMPUTE" : "DIRECT");
    }

    BarrierEntry tagged_barriers[4] {};
    std::uint32_t tagged_barrier_count = 0u;
    collect_unique_barriers(tagged_barriers, tagged_barrier_count, 4u, snap.depth.resource, snap.depth.state);
    collect_unique_barriers(tagged_barriers, tagged_barrier_count, 4u, snap.mvecs.resource, snap.mvecs.state);
    if (hudless_res)
        collect_unique_barriers(tagged_barriers, tagged_barrier_count, 4u, hudless_res, snap.hudless.state);

    bool need_direct_state_bridge = false;
    if (m_use_async_compute && tagged_barrier_count > 0u)
    {
        for (std::uint32_t b = 0; b < tagged_barrier_count; ++b)
        {
            if (!is_compute_legal_state(static_cast<std::uint32_t>(tagged_barriers[b].orig_state)))
            {
                need_direct_state_bridge = true;
                break;
            }
        }
    }

    if (m_use_async_compute)
    {
        std::uint64_t d2c_val = 0u;
        ID3D12GraphicsCommandList *bridge_pre_cl = nullptr;
        UINT bridge_pre_idx = 0u;
        if (need_direct_state_bridge && EnsureStateBridgeResources())
        {
            bridge_pre_idx = (m_bridge_cmd_cursor++) % kBridgeCmdCount;
            if (m_bridge_alloc_fence[bridge_pre_idx] > 0u)
                WaitForFence(m_d2c_fence, m_d2c_fence_event, m_bridge_alloc_fence[bridge_pre_idx]);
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
        {
            std::lock_guard<std::mutex> qlk(m_queue_mtx);
            if (bridge_pre_cl)
            {
                ID3D12CommandList *pl[] = { bridge_pre_cl };
                m_cmd_queue->ExecuteCommandLists(1, pl);
            }
            const std::uint64_t next_dv = m_d2c_fence_val + 1u;
            if (SUCCEEDED(m_cmd_queue->Signal(m_d2c_fence, next_dv)))
                d2c_val = m_d2c_fence_val = next_dv;
        }
        if (bridge_pre_cl && d2c_val > 0u)
            m_bridge_alloc_fence[bridge_pre_idx] = d2c_val;
        if (d2c_val > 0u)
            m_compute_queue->Wait(m_d2c_fence, d2c_val);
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
    std::uint64_t final_fv = 0u;

    m_eval_params.Reset();
    XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.Backbuffer", cur_bb);
    if (hudless_res)
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.HUDLess", hudless_res);
    XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.Depth", snap.depth.resource);
    XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.MVecs", snap.mvecs.resource);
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

        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.MvecScaleX", c.mvec_scale_x);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.MvecScaleY", c.mvec_scale_y);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.JitterOffsetX", c.jitter_x);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.JitterOffsetY", c.jitter_y);

        if (c.has_near)   XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.CameraNear", c.camera_near);
        if (c.has_far)    XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.CameraFar", c.camera_far);
        if (c.has_fov)    XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.CameraFOV", c.camera_fov);
        if (c.has_aspect) XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.CameraAspectRatio", c.camera_aspect);

        if (c.has_view_to_clip)
            XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.CameraViewToClip",
                              const_cast<void *>(static_cast<const void *>(&c.camera_view_to_clip)));
    }
    else
    {
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.DepthInverted", 1u);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.CameraMotionIncluded", 1u);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.MvecScaleX", 1.0f);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.MvecScaleY", 1.0f);
    }

    if (snap.depth.extent.width > 0u && snap.depth.extent.height > 0u)
    {
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.DepthSubrectBaseX", snap.depth.extent.left);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.DepthSubrectBaseY", snap.depth.extent.top);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.DepthSubrectWidth", snap.depth.extent.width);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.DepthSubrectHeight", snap.depth.extent.height);
    }
    if (snap.mvecs.extent.width > 0u && snap.mvecs.extent.height > 0u)
    {
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.MvecSubrectBaseX", snap.mvecs.extent.left);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.MvecSubrectBaseY", snap.mvecs.extent.top);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.MvecSubrectWidth", snap.mvecs.extent.width);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.MvecSubrectHeight", snap.mvecs.extent.height);
    }
    if (hudless_res && snap.hudless.extent.width > 0u && snap.hudless.extent.height > 0u)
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

        if (i == 1u && tagged_barrier_count > 0u && !need_direct_state_bridge)
        {
            D3D12_RESOURCE_BARRIER pre[4] {};
            for (std::uint32_t b = 0; b < tagged_barrier_count; ++b)
                pre[b] = make_transition(tagged_barriers[b].res, tagged_barriers[b].orig_state, D3D12_RESOURCE_STATE_COMMON);
            cl->ResourceBarrier(tagged_barrier_count, pre);
        }

        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.OutputInterpolated", slot.interp_out[i - 1u]);
        XEFG_NGX_SET_FAST(m_eval_params, "DLSSG.MultiFrameIndex", i);
        XEFG_NGX_SET_FAST(m_eval_params, "FrameInterpolation.InterpolationTime",
                          static_cast<float>(i) / static_cast<float>(N + 1u));

        const NgxResult res = m_shared->ngx.EvaluateFeature(cl, m_ngx_handle, &m_eval_params, nullptr);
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

        if (i == N && tagged_barrier_count > 0u && !need_direct_state_bridge)
        {
            D3D12_RESOURCE_BARRIER post[4] {};
            for (std::uint32_t b = 0; b < tagged_barrier_count; ++b)
                post[b] = make_transition(tagged_barriers[b].res, D3D12_RESOURCE_STATE_COMMON, tagged_barriers[b].orig_state);
            cl->ResourceBarrier(tagged_barrier_count, post);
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
            eval_all_ok = false;
            break;
        }

        pkt.gen_res[i - 1u] = slot.interp_out[i - 1u];
        pkt.gen_fence_val[i - 1u] = fv;
        final_fv = fv;
    }

    if (need_direct_state_bridge && tagged_barrier_count > 0u && final_fv > 0u && EnsureStateBridgeResources())
    {
        const UINT b_idx = (m_bridge_cmd_cursor++) % kBridgeCmdCount;
        if (m_bridge_alloc_fence[b_idx] > 0u)
            WaitForFence(m_d2c_fence, m_d2c_fence_event, m_bridge_alloc_fence[b_idx]);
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
                m_cmd_queue->Wait(m_eval_fence, final_fv);
                ID3D12CommandList *pl[] = { p_cl };
                m_cmd_queue->ExecuteCommandLists(1, pl);
                const std::uint64_t next_dv = m_d2c_fence_val + 1u;
                if (SUCCEEDED(m_cmd_queue->Signal(m_d2c_fence, next_dv)))
                {
                    m_d2c_fence_val = next_dv;
                    m_bridge_alloc_fence[b_idx] = next_dv;
                }
            }
        }
    }

    slot.last_fence_val = final_fv;
    pkt.final_fence_val = final_fv;
    pkt.num_generated = (eval_all_ok && m_frames_evaluated > 0u && !is_reset) ? N : 0u;

    if (!eval_all_ok && m_frames_evaluated == 0u && m_use_async_compute &&
        (!m_device || SUCCEEDED(m_device->GetDeviceRemovedReason())))
    {
        FallbackEvalQueueToDirect("first_EvaluateFeature_failed");
        const HRESULT hr = CopyAndPresentSync(cur_bb, cur_bb_idx, SyncInterval, Flags);
        m_virtual_idx = (m_virtual_idx + 1u) % m_virtual_count;
        WaitVirtualBackBufferReady(m_virtual_idx);
        return hr;
    }

    if (m_shared)
    {
        // 1 帧流水线化上报上一帧 final_fv 给 D3D12SwapChainProxy::dlssg_inputs_fence_wait，
        // 既保护双缓冲输入不被覆写，又彻底避免 4x-6x 下 D3D11/FSR4 被 N 次 Async Compute 串行卡顿。
        m_shared->last_inputs_fence_value.store(m_prev_inputs_fence_val, std::memory_order_release);
        m_shared->fg_active.store(pkt.num_generated > 0u, std::memory_order_relaxed);
        m_shared->active_multiplier.store(pkt.num_generated + 1u, std::memory_order_relaxed);
    }
    m_prev_inputs_fence_val = final_fv;

    m_reset_next_frame = false;
    ++m_frames_evaluated;

    {
        std::lock_guard<std::mutex> lk(m_pkt_mtx);
        slot.busy = true;
        m_virtual_busy[cur_bb_idx] = true;
        const bool was_empty = (m_pkt_count == 0u);
        const std::uint32_t tail = (m_pkt_head + m_pkt_count) % kPktRingCap;
        m_pkt_ring[tail] = pkt;
        ++m_pkt_count;
        if (was_empty)
            m_head_queued_gen0_fv.store(pkt.num_generated > 0u ? pkt.gen_fence_val[0] : 0ull, std::memory_order_release);
    }
    m_pkt_cv.notify_one();

    m_virtual_idx = (m_virtual_idx + 1u) % m_virtual_count;
    std::uint64_t next_virt_copy_fv = 0u;
    {
        std::unique_lock<std::mutex> lk(m_pkt_mtx);
        if (m_virtual_busy[m_virtual_idx] || m_pkt_count > 1u)
        {
            ++m_done_waiters;
            m_done_cv.wait(lk, [&]() {
                return (!m_virtual_busy[m_virtual_idx] && m_pkt_count <= 1u) ||
                       !m_worker_running || m_worker_stop;
            });
            --m_done_waiters;
        }
        next_virt_copy_fv = m_virtual_copy_fence[m_virtual_idx];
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
    return m_real_swapchain ? m_real_swapchain->QueryInterface(riid, ppvObject) : E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE XeFgSwapChainProxy::AddRef()
{
    return m_ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
}

ULONG STDMETHODCALLTYPE XeFgSwapChainProxy::Release()
{
    const ULONG r = m_ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (r == 0)
        delete this;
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
    DrainPresentThread();
    WaitGpuIdle();
    ClearSharedInputs();
    const HRESULT hr = m_real_swapchain->SetFullscreenState(Fullscreen, pTarget);
    if (SUCCEEDED(hr))
    {
        m_is_fullscreen.store(Fullscreen != FALSE, std::memory_order_release);
        m_reset_next_frame = true;
        m_cached_refresh_hz = 0.0f;
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::GetFullscreenState(BOOL *pFullscreen, IDXGIOutput **ppTarget) { return m_real_swapchain->GetFullscreenState(pFullscreen, ppTarget); }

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
    XEFG_LOG_INFO("xefg ResizeBuffers req bufs=%u %ux%u fmt=%u flags=0x%X",
                  BufferCount, Width, Height, static_cast<std::uint32_t>(NewFormat), SwapChainFlags);
    DrainPresentThread();
    WaitGpuIdle();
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
        m_width = m_desc.Width;
        m_height = m_desc.Height;
        m_format = strip_srgb(m_desc.Format);
        m_allow_tearing = (m_desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
        if (BufferCount > 0u)
            m_virtual_count = std::clamp(BufferCount, 2u, kMaxVirtualBuffers);
        CacheRealBackBuffers();
        m_virtual_initialized = CreateVirtualBackBuffers();
        m_reset_next_frame = true;
        m_frames_evaluated = 0u;
        m_cached_refresh_hz = 0.0f;
        m_last_present_hr.store(S_OK, std::memory_order_release);
        XEFG_LOG_INFO("xefg ResizeBuffers ok %ux%u fmt=%u virtual=%u real=%u tearing=%d",
                      m_width, m_height, static_cast<std::uint32_t>(m_format),
                      m_virtual_count, m_real_buf_count, m_allow_tearing ? 1 : 0);
    }
    else
    {
        XEFG_LOG_ERR("xefg ResizeBuffers failed hr=0x%08lX", static_cast<unsigned long>(hr));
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
    XEFG_LOG_INFO("xefg SetColorSpace1 cs=%u", static_cast<std::uint32_t>(ColorSpace));
    DrainPresentThread();
    const HRESULT hr = m_real_swapchain->SetColorSpace1(ColorSpace);
    if (SUCCEEDED(hr))
        m_reset_next_frame = true;
    return hr;
}

HRESULT STDMETHODCALLTYPE XeFgSwapChainProxy::ResizeBuffers1(
    UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format, UINT SwapChainFlags,
    const UINT *pCreationNodeMask, IUnknown *const *ppPresentQueue)
{
    XEFG_LOG_INFO("xefg ResizeBuffers1 req bufs=%u %ux%u fmt=%u flags=0x%X",
                  BufferCount, Width, Height, static_cast<std::uint32_t>(Format), SwapChainFlags);
    DrainPresentThread();
    WaitGpuIdle();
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
        m_width = m_desc.Width;
        m_height = m_desc.Height;
        m_format = strip_srgb(m_desc.Format);
        m_allow_tearing = (m_desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
        if (BufferCount > 0u)
            m_virtual_count = std::clamp(BufferCount, 2u, kMaxVirtualBuffers);
        CacheRealBackBuffers();
        m_virtual_initialized = CreateVirtualBackBuffers();
        m_reset_next_frame = true;
        m_frames_evaluated = 0u;
        m_cached_refresh_hz = 0.0f;
        m_last_present_hr.store(S_OK, std::memory_order_release);
        XEFG_LOG_INFO("xefg ResizeBuffers1 ok %ux%u fmt=%u virtual=%u real=%u tearing=%d",
                      m_width, m_height, static_cast<std::uint32_t>(m_format),
                      m_virtual_count, m_real_buf_count, m_allow_tearing ? 1 : 0);
    }
    else
    {
        XEFG_LOG_ERR("xefg ResizeBuffers1 failed hr=0x%08lX", static_cast<unsigned long>(hr));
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
        DrainPresentThread();
        return m_real_swapchain4->SetHDRMetaData(Type, Size, pMetaData);
    }
    return E_NOINTERFACE;
}

#undef XEFG_LOG_ERR
#undef XEFG_LOG_WARN
#undef XEFG_LOG_INFO
#undef XEFG_LOG_DBG

} // namespace xefg_native
