#pragma once

// XeFgSwapChain.h —— 原生内置 XeFG 三队列解耦交换链代理与 GPU 锚定帧节拍调度器。
// 采用三队列解耦引擎（主渲染 m_cmd_queue / 异步计算 m_compute_queue / 独立呈现 m_present_queue；
// AMD/Intel 使用 HIGH 优先级，NVIDIA 使用 NORMAL 同级并发），
// 直接使用仓库内置 third_party/streamline 头文件，零 C++ 异常依赖（兼容无 /EHsc Release）。

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>

#include <sl.h>
#include <sl_consts.h>
#include <sl_core_types.h>
#include <sl_dlss_g.h>

#include "XeFgConfig.h"
#include "XeFgLowLatency.h"
#include "XeFgNgxParams.h"
#include "XeFgSoftLowLatency.h"

namespace xefg_native
{

inline constexpr std::uint32_t kMaxGeneratedFrames = 5u; // 支持 2x..6x MFG（1 真实帧 + 最多 5 生成帧）
inline constexpr std::uint32_t kEvalSlotCount = 3u;      // 三重评估槽，匹配 3 缓冲交换链
inline constexpr std::uint32_t kPresentCmdCount = 12u;   // 12 槽拷贝命令环（容纳连续 2 个完整 6x 帧）
inline constexpr std::uint32_t kMaxVirtualBuffers = 8u;

inline void xefg_logf(LogCallbackFn fn, int level, const char *fmt, ...) noexcept
{
    if (!fn)
        return;
    char buf[512] {};
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fn(level, buf);
}

inline void xefg_logf(const std::atomic<LogCallbackFn> &fn_atom, int level, const char *fmt, ...) noexcept
{
    LogCallbackFn fn = fn_atom.load(std::memory_order_acquire);
    if (!fn)
        return;
    char buf[512] {};
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fn(level, buf);
}

struct TaggedResource
{
    ID3D12Resource *resource = nullptr;
    std::uint32_t state = D3D12_RESOURCE_STATE_COMMON;
    sl::Extent extent {};
    bool valid = false;
};

inline ID3D12Resource *swap_tagged_resource_locked(
    TaggedResource &dst, ID3D12Resource *new_res,
    std::uint32_t new_state, const sl::Extent &new_extent) noexcept
{
    if (new_res)
        new_res->AddRef();
    ID3D12Resource *old_res = dst.resource;
    dst.resource = new_res;
    dst.state = new_state;
    dst.extent = new_extent;
    dst.valid = (new_res != nullptr);
    return old_res;
}

inline void release_tagged_resource(TaggedResource &dst) noexcept
{
    if (dst.resource)
    {
        dst.resource->Release();
        dst.resource = nullptr;
    }
    dst.state = D3D12_RESOURCE_STATE_COMMON;
    dst.extent = {};
    dst.valid = false;
}

struct CompactConstants
{
    bool reset = false;
    bool depth_inverted = true;
    bool camera_motion_included = true;
    bool mvec_jittered = false;
    bool ortho_projection = false;
    bool has_near = false;
    bool has_far = false;
    bool has_fov = false;
    bool has_aspect = false;
    bool has_view_to_clip = false;
    bool has_camera_pose = false;
    float mvec_scale_x = 1.0f;
    float mvec_scale_y = 1.0f;
    float jitter_x = 0.0f;
    float jitter_y = 0.0f;
    float camera_near = 0.0f;
    float camera_far = 0.0f;
    float camera_fov = 0.0f;
    float camera_aspect = 0.0f;
    sl::float4x4 camera_view_to_clip {};
    float camera_pos[3] {};
    float camera_right[3] {};
    float camera_up[3] {};
    float camera_fwd[3] {};
};

struct FrameInputSnapshot
{
    std::uint32_t frame_index = 0u;
    CompactConstants constants {};
    bool has_constants = false;
    TaggedResource depth {};
    TaggedResource mvecs {};
    TaggedResource hudless {};
};

struct DlssgRuntimeOptions
{
    sl::DLSSGMode mode = sl::DLSSGMode::eOff;
    std::uint32_t num_frames_to_generate = 1u;
    sl::DLSSGFlags flags {};
    float dynamic_target_fps = 0.0f;
    sl::PFunOnAPIErrorCallback *on_error_callback = nullptr;
};

class XeFgSwapChainProxy;
struct DeferredProxyCleanup;

struct SharedNativeState
{
    ID3D12Device *device = nullptr;
    XeFgNgxApi ngx {};
    Config config {};
    GpuInfo gpu {};
    AntiLag2Controller antilag2 {};
    NvReflexController nv_reflex {};
    std::wstring dll_dir;
    std::wstring xess_path;
    std::atomic<LogCallbackFn> log_fn { nullptr };
    std::atomic<bool> cfg_low_latency_enabled { true };
    std::atomic<bool> cfg_soft_low_latency_enabled { true };
    std::atomic<std::uint32_t> cfg_antilag2_max_fps { 0u };
    std::atomic<bool> cfg_needs_hudless { true };
    std::atomic<std::uint32_t> gpu_vendor_id { 0u };

    std::mutex state_mtx;
    std::mutex ngx_api_mtx; // 保护 CreateFeature / ReleaseFeature / Shutdown1 / 模块句柄并发访问
    DlssgRuntimeOptions dlssg_opts {};
    FrameInputSnapshot current_inputs {};
    XeFgSwapChainProxy *active_swapchain = nullptr;

    std::atomic<bool> ngx_ready { false };           // 设备切换/关停前先关闭此门控阻断并发重建 feature
    std::atomic<std::uint64_t> ngx_epoch { 0u };     // NGX 初始化/关停代次，防止跨设备误调 EvaluateFeature/ReleaseFeature
    std::atomic<std::uint32_t> live_proxy_count { 0u }; // 含析构阶段在内的存活代理计数，防并发 FreeLibrary AV
    std::atomic<std::uint32_t> get_state_in_flight { 0u }; // impl_dlssg_get_state 活跃读者计数（Dekker seq_cst）
    std::atomic<std::uint32_t> active_multiplier { 1u };
    std::atomic<bool> fg_active { false };
    std::atomic<bool> shutting_down { false };
    std::atomic<bool> process_exiting { false };
    std::atomic<bool> process_detaching { false };
    std::atomic<bool> reflex_enabled { false };
    std::atomic<bool> reflex_boost { false };
    std::atomic<bool> reflex_use_markers { false };
    std::atomic<std::uint32_t> reflex_frame_limit_us { 0u };

    void (*unregister_proxy_fn)(void *) = nullptr;
    // 持久 AddRef 持有最新有效 inputs_completion_fence（m_d2c_fence 与 m_eval_fence）及已换下的旧围栏，
    // 直至全部代理销毁且 get_state_in_flight 排空后统一释放，杜绝并发读取裸指针 UAF。
    static constexpr std::uint32_t kMaxRetiredFenceRefs = 64u;
    ID3D12Fence *inputs_fence_refs[2] {};
    ID3D12Fence *retired_fence_refs[kMaxRetiredFenceRefs] {};
    std::uint32_t retired_fence_count = 0u;
    std::atomic<ID3D12Fence *> inputs_completion_fence { nullptr };
    std::atomic<std::uint64_t> last_inputs_fence_value { 0u };

    // 进程内非设备移除场景下，若代理析构时 GPU 仍未在限时内排空，将仍在飞的 D3D12 资源与交换链
    // 移交至此延迟回收链表，待围栏完成或设备移除后在重建/关停路径主动回收，避免 UAF 与 HWND 永久占锁。
    std::mutex deferred_mtx;
    DeferredProxyCleanup *deferred_head = nullptr;
    ID3D12Device *pending_ngx_shutdown_device = nullptr;
    std::uint64_t pending_ngx_shutdown_epoch = 0u;
    std::atomic<std::uint32_t> deferred_count { 0u };
    std::atomic<bool> has_pending_ngx_shutdown { false };
};

void reap_deferred_cleanups(SharedNativeState *shared, std::uint32_t wait_ms) noexcept;
bool has_deferred_cleanups(const SharedNativeState *shared) noexcept;

class XeFgSwapChainProxy final : public IDXGISwapChain4
{
public:
    XeFgSwapChainProxy(
        SharedNativeState *shared,
        IDXGISwapChain3 *real_swapchain,
        ID3D12CommandQueue *cmd_queue,
        ID3D12CommandQueue *present_queue,
        std::uint32_t virtual_buffer_count,
        bool allow_tearing);
    ~XeFgSwapChainProxy();

    struct DrainOutcome
    {
        bool drained = false;
        bool worker_stopped = false;
        bool gpu_idle = false;
        bool device_removed = false;
    };

    bool InitializeResources();
    DrainOutcome DrainAndStopDetailed(bool permanent_shutdown);
    bool DrainAndStop(bool permanent_shutdown);
    bool ShutdownAndDrain();
    void ReleaseNgxResources();
    bool TryAddRef() noexcept;
    void WaitForFirstGenerated() noexcept;
    void WaitSoftLowLatency(SoftLlMode mode, std::uint32_t max_output_fps) noexcept;

    IDXGISwapChain3 *GetNativeSwapChain() const noexcept { return m_real_swapchain; }
    ID3D12CommandQueue *GetCommandQueue() const noexcept { return m_cmd_queue; }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // IDXGIObject
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID Name, UINT DataSize, const void *pData) override;
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID Name, const IUnknown *pUnknown) override;
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID Name, UINT *pDataSize, void *pData) override;
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void **ppParent) override;

    // IDXGIDeviceSubObject
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void **ppDevice) override;

    // IDXGISwapChain
    HRESULT STDMETHODCALLTYPE Present(UINT SyncInterval, UINT Flags) override;
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT Buffer, REFIID riid, void **ppSurface) override;
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL Fullscreen, IDXGIOutput *pTarget) override;
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL *pFullscreen, IDXGIOutput **ppTarget) override;
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC *pDesc) override;
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags) override;
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC *pNewTargetParameters) override;
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput **ppOutput) override;
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS *pStats) override;
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT *pLastPresentCount) override;

    // IDXGISwapChain1
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1 *pDesc) override;
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pDesc) override;
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND *pHwnd) override;
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID refiid, void **ppUnk) override;
    HRESULT STDMETHODCALLTYPE Present1(UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS *pPresentParameters) override;
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override;
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput **ppRestrictToOutput) override;
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA *pColor) override;
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA *pColor) override;
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION Rotation) override;
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION *pRotation) override;

    // IDXGISwapChain2
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT Width, UINT Height) override;
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT *pWidth, UINT *pHeight) override;
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT MaxLatency) override;
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *pMaxLatency) override;
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override;
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F *pMatrix) override;
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F *pMatrix) override;

    // IDXGISwapChain3
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override;
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace, UINT *pColorSpaceSupport) override;
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace) override;
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format, UINT SwapChainFlags, const UINT *pCreationNodeMask, IUnknown *const *ppPresentQueue) override;

    // IDXGISwapChain4
    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size, void *pMetaData) override;

private:
    struct EvalSlot
    {
        ID3D12CommandAllocator *alloc[kMaxGeneratedFrames] {};
        ID3D12GraphicsCommandList *list[kMaxGeneratedFrames] {};
        ID3D12Resource *interp_out[kMaxGeneratedFrames] {};
        ID3D12Resource *input_depth = nullptr;   // Async Compute 每槽独立输入快照（消除单缓冲 WAR/RAW 竞态且保留并行度）
        ID3D12Resource *input_mvecs = nullptr;
        ID3D12Resource *input_hudless = nullptr;
        ID3D12Resource *retained_inputs[3] {};   // 持有源 Depth / MVecs / HUDLess 引用直至拷贝/评估围栏完成
        std::uint64_t input_copy_fence_val = 0u;
        std::uint64_t last_fence_val = 0u;
        std::uint64_t copy_fence_val = 0u;
        bool busy = false;
    };

    struct PresentPacket
    {
        std::uint32_t slot_idx = 0u;
        std::uint32_t virtual_bb_idx = 0u;
        ID3D12Resource *real_bb = nullptr;
        std::uint32_t num_generated = 0u;
        ID3D12Resource *gen_res[kMaxGeneratedFrames] {};
        std::uint64_t gen_fence_val[kMaxGeneratedFrames] {};
        std::uint64_t final_fence_val = 0u;
        UINT sync_interval = 0u;
        UINT flags = 0u;
        double dt_real_us = 16666.0;
        double wake_us = 0.0;          // 帧首采样放行时刻（供延迟遥测计算 in2g0 / in2real）
        bool only_interpolated = false;
        bool fixed_four = false;       // 仅固定 4×（驱动 FirstGeneratedGate 原生 Reflex 低基帧预排队限流）
        bool fixed_group_pace = false; // 固定 3×/4×（驱动 FourPace 跨组均匀节拍）
    };

    HRESULT PresentImpl(UINT SyncInterval, UINT Flags);
    HRESULT PresentRealWithTearingFallback(UINT sync_interval, UINT flags, bool auto_attach_tearing) noexcept;
    void UpdateLastPresentHr(HRESULT hr) noexcept;
    HRESULT CopyAndPresentSync(ID3D12Resource *src_bb, std::uint32_t cur_bb_idx, UINT SyncInterval, UINT Flags);
    HRESULT PresentPacketSyncInline(const PresentPacket &pkt);
    void WaitVirtualBackBufferFence(std::uint64_t copy_fv);
    void WaitVirtualBackBufferReady(std::uint32_t bb_idx);
    void ClearSharedInputs() noexcept;
    bool FlushZeroCopyEvalFence() noexcept;
    void RefreshFullscreenState() noexcept;
    void ReleaseSlotRetainedInputs(EvalSlot &slot) noexcept;
    HRESULT CopyResourceToRealBB(
        ID3D12Resource *src_res,
        UINT cmd_ring_idx,
        std::uint64_t wait_eval_fence_val,
        std::uint64_t wait_d2c_fence_val,
        std::uint64_t *out_fence_val);
    bool EnsureStateBridgeResources();

    bool CreateVirtualBackBuffers();
    void DestroyVirtualBackBuffers();
    void CacheRealBackBuffers();
    void ReleaseRealBackBuffers();
    bool EnsureEvalSlotResources(std::uint32_t slot_idx, std::uint32_t count);
    bool EnsureSlotInputSnapshot(
        EvalSlot &slot,
        const D3D12_RESOURCE_DESC &depth_desc,
        const D3D12_RESOURCE_DESC &mvecs_desc,
        const D3D12_RESOURCE_DESC *hudless_desc);
    void DestroyEvalSlots();
    bool EnsureNgxFeature(const FrameInputSnapshot &snap, bool has_hudless);
    void DestroyNgxFeature();
    bool FallbackEvalQueueToDirect(const char *reason);

    bool EnsurePresentThread();
    bool StopPresentThread();
    bool DrainPresentThread();
    bool WaitGpuIdle();
    static unsigned __stdcall PresentThreadEntry(void *arg) noexcept;
    void PresentThreadMain();

    std::uint32_t ResolveFrameGenCount(
        const DlssgRuntimeOptions &opts,
        std::uint32_t active_cap_fps,
        bool cap_dominant);
    float DetectDisplayRefreshRate();
    static double NowUs();
    bool IsTrueBacklog() const noexcept;
    bool PreciseSleepOrWake(double target_us, bool allow_backlog_abort);
    bool WaitForFence(ID3D12Fence *fence, HANDLE evt, std::uint64_t value);

    std::atomic<ULONG> m_ref_count { 1 };
    std::atomic<std::uint32_t> m_alive_count { 1u }; // COM 外侧 + 后台线程联合保活计数，确保离开 PresentThreadMain 前不析构 this
    std::atomic<bool> m_shutting_down_proxy { false };
    SharedNativeState *m_shared = nullptr;
    IDXGISwapChain3 *m_real_swapchain = nullptr;
    IDXGISwapChain4 *m_real_swapchain4 = nullptr;
    ID3D12Device *m_device = nullptr;
    ID3D12CommandQueue *m_cmd_queue = nullptr;
    ID3D12CommandQueue *m_present_queue = nullptr;
    ID3D12CommandQueue *m_compute_queue = nullptr;
    ID3D12CommandQueue *m_eval_queue = nullptr;
    D3D12_COMMAND_LIST_TYPE m_eval_queue_type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    bool m_use_async_compute = false;
    bool m_dedicated_present_queue = false;

    DXGI_SWAP_CHAIN_DESC1 m_desc {};
    HWND m_hwnd = nullptr;
    std::uint32_t m_width = 0u;
    std::uint32_t m_height = 0u;
    DXGI_FORMAT m_format = DXGI_FORMAT_UNKNOWN;
    std::uint32_t m_virtual_count = 3u;
    std::uint32_t m_virtual_idx = 0u;
    bool m_allow_tearing = false;
    std::atomic<bool> m_is_fullscreen { false };
    std::atomic<HRESULT> m_last_present_hr { S_OK };
    bool m_virtual_initialized = false;

    ID3D12Resource *m_virtual_bb[kMaxVirtualBuffers] {};
    bool m_virtual_busy[kMaxVirtualBuffers] {};
    std::uint64_t m_virtual_copy_fence[kMaxVirtualBuffers] {};
    ID3D12Resource *m_real_bb[kMaxVirtualBuffers] {};
    std::uint32_t m_real_buf_count = 0u;

    EvalSlot m_slots[kEvalSlotCount] {};
    std::uint32_t m_eval_slot_cursor = 0u;
    InputBankTracker m_input_banks {};
    bool m_logged_zero_copy_active = false;

    ID3D12Fence *m_d2c_fence = nullptr;
    HANDLE m_d2c_fence_event = nullptr;
    std::uint64_t m_d2c_fence_val = 0u;

    static constexpr std::uint32_t kBridgeCmdCount = 4u;
    ID3D12CommandAllocator *m_bridge_alloc[kBridgeCmdCount] {};
    ID3D12GraphicsCommandList *m_bridge_list[kBridgeCmdCount] {};
    std::uint64_t m_bridge_alloc_fence[kBridgeCmdCount] {};
    std::uint32_t m_bridge_cmd_cursor = 0u;

    ID3D12Fence *m_eval_fence = nullptr;
    HANDLE m_eval_fence_event = nullptr;
    HANDLE m_worker_eval_event = nullptr;
    std::uint64_t m_eval_fence_val = 0u;

    ID3D12CommandAllocator *m_present_alloc[kPresentCmdCount] {};
    ID3D12GraphicsCommandList *m_present_list[kPresentCmdCount] {};
    std::uint64_t m_present_alloc_fence[kPresentCmdCount] {};
    std::uint32_t m_present_cmd_cursor = 0u;
    ID3D12Fence *m_present_fence = nullptr;
    HANDLE m_present_fence_event = nullptr;
    HANDLE m_main_present_fence_event = nullptr;
    std::uint64_t m_present_fence_val = 0u;
    // 队列提交后 Signal 失败标记（0=d2c/cmd_queue, 1=eval_queue, 2=present_queue）：
    // 若提交与析构 WaitGpuIdle 补发均失败且设备未报移除，禁止延迟回收按旧围栏值提前放行。
    std::atomic<bool> m_queue_untracked[3] {};

    SimpleNgxParameter m_eval_params;

    NgxHandle *m_ngx_handle = nullptr;
    std::uint64_t m_ngx_handle_epoch = 0u;
    std::uint32_t m_ngx_width = 0u;
    std::uint32_t m_ngx_height = 0u;
    DXGI_FORMAT m_ngx_format = DXGI_FORMAT_UNKNOWN;
    std::uint64_t m_frames_evaluated = 0u;
    bool m_reset_next_frame = true;

    double m_last_present_enter_us = 0.0;
    double m_ema_render_us = 8333.0;
    static constexpr std::uint32_t kDtWindowSize = 8u;
    double m_dt_history[kDtWindowSize] {};
    std::uint32_t m_dt_history_count = 0u;
    std::uint32_t m_dt_history_cursor = 0u;
    double m_last_gen0_ready_us = 0.0;
    double m_gpu_period_us = 0.0;
    std::atomic<double> m_gpu_period_atomic_us { 0.0 };
    double m_gpu_dt_history[kDtWindowSize] {};
    std::uint32_t m_gpu_dt_count = 0u;
    std::uint32_t m_gpu_dt_cursor = 0u;
    double m_last_real_present_us = 0.0;
    DynamicMfgController m_dynamic_mfg {};
    std::atomic<double> m_active_cap_period_us { 0.0 };
    float m_cached_refresh_hz = 0.0f;

    std::mutex m_eval_mtx;
    std::mutex m_stop_mtx;
    std::mutex m_queue_mtx;
    std::mutex m_present_queue_mtx;
    std::mutex m_pkt_mtx;
    std::condition_variable m_pkt_cv;
    std::condition_variable m_done_cv;
    static constexpr std::uint32_t kPktRingCap = kEvalSlotCount + 1u;
    PresentPacket m_pkt_ring[kPktRingCap] {};
    std::uint32_t m_pkt_head = 0u;
    std::uint32_t m_pkt_count = 0u;
    std::atomic<std::uint64_t> m_head_queued_gen0_fv { 0u };
    std::atomic<bool> m_worker_stop_atomic { false };
    std::atomic<bool> m_worker_drain_atomic { false };
    HANDLE m_pkt_wake_event = nullptr;
    HANDLE m_pace_timer = nullptr;
    bool m_pace_timer_high_res = false;
    bool m_worker_running = false;
    bool m_worker_stop = false;
    bool m_worker_busy = false;
    std::uint32_t m_done_waiters = 0u;

    FirstGeneratedGate m_first_gate {};
    SoftLowLatencyController m_soft_ll {};
    HANDLE m_soft_ll_timer = nullptr;
    HANDLE m_soft_ll_wake_event = nullptr;
    bool m_soft_ll_idle_abort_armed = false;
    std::uint32_t m_soft_ll_prev_mult = 0u;
    struct SoftLlTelemetry
    {
        double sleep_sum_us = 0.0;
        std::uint64_t sleep_samples = 0u;
        double pw_sum_us = 0.0;
        std::uint64_t pw_samples = 0u;
        double in2g0_sum_us = 0.0;
        std::uint64_t in2g0_samples = 0u;
        double in2real_sum_us = 0.0;
        std::uint64_t in2real_samples = 0u;
        std::uint64_t bubble_hits = 0u;
        std::uint64_t early_wakes = 0u;
        double last_margin_us = 0.0;
        SoftLlMode last_mode = SoftLlMode::Off;
        std::uint32_t last_cap_fps = 0u;
    } m_soft_ll_stats {};
    HANDLE m_worker_handle = nullptr;
    std::uint32_t m_worker_thread_id = 0u;
};

} // namespace xefg_native
