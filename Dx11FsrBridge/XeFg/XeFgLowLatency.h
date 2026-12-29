#pragma once

// XeFgLowLatency.h —— 跨厂商原生 D3D12 低延迟控制器（AMD Anti-Lag 2 + NVIDIA Reflex + PCL Markers）。
// 全路径 SEH（__try/__except）隔离，零 C++ 异常依赖（兼容 Release 无 /EHsc 构建）。

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <d3d12.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <immintrin.h>
#include <mutex>

namespace xefg_native
{

using LogCallbackFn = void (*)(int level, const char *msg);

// 2026-12-30（固定 4× 预排队）：约 20 个源帧/秒时，多排一组就会提前约 50 ms 采样输入。
// 由交换链的 m_pkt_mtx 保护，只给提交该组的线程一次等待机会。栅栏值仅用于区分组，
// 不能用节流结束来判断 GPU 资源可复用。覆盖已被领取的等待目标时必须唤醒旧线程。
struct FirstGeneratedGate
{
    using Clock = std::chrono::steady_clock;
    struct Ticket
    {
        std::uint64_t fence = 0u;
        Clock::time_point deadline {};
    };

    Ticket pending {};
    std::uint32_t producer = 0u;

    bool replace(std::uint64_t fence, std::uint32_t thread, Clock::time_point queued) noexcept
    {
        const bool wake = pending.fence != 0u && producer == 0u;
        pending = {fence, queued + std::chrono::milliseconds(65)};
        producer = thread;
        return wake;
    }

    Ticket take(std::uint32_t thread) noexcept
    {
        if (!producer || producer != thread)
            return {};
        producer = 0u;
        return pending;
    }

    bool cancel() noexcept
    {
        const bool wake = pending.fence != 0u && producer == 0u;
        pending = {};
        producer = 0u;
        return wake;
    }

    bool finish(std::uint64_t fence) noexcept
    {
        return pending.fence == fence && cancel();
    }
};

// ---- AMD Anti-Lag 2 (amdxc64.dll IAmdExtAntiLagApi, 精确 0x20 字节布局) ----
inline constexpr GUID kIidAmdExtAntiLagApi = {
    0x44085fbe, 0xe839, 0x40c5, { 0xbf, 0x38, 0x0e, 0xbc, 0x5a, 0xb4, 0xd0, 0xa6 }
};

struct AmdAntiLag2UpdateData
{
    std::uint32_t uiSize;     // +0x00: 0x20
    std::uint32_t uiVersion;  // +0x04: 1
    std::uint32_t uiMode;     // +0x08: 1=Active, 2=Check/Off
    std::uint32_t reserved0;
    std::uint32_t reserved1;
    std::uint32_t reserved2;
    std::uint32_t reserved3;
    std::uint32_t maxFPS;     // +0x1C: 0=unlimited
};
static_assert(sizeof(AmdAntiLag2UpdateData) == 0x20, "AmdAntiLag2UpdateData must be 32 bytes");

struct IAmdExtAntiLagApi : public IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE UpdateAntiLagState(void *pData) = 0;
};

using PFN_AmdExtD3DCreateInterface = HRESULT (__cdecl *)(IUnknown *pOuter, REFIID riid, void **ppvObject);

class AntiLag2Controller
{
public:
    bool init(ID3D12Device *dev, std::uint32_t max_fps, LogCallbackFn log_fn) noexcept
    {
        if (!dev)
            return false;
        if (m_api_active.load(std::memory_order_acquire))
            return true;

        HMODULE h_amd = GetModuleHandleW(L"amdxc64.dll");
        if (!h_amd)
            return false;
        auto fn_create = reinterpret_cast<PFN_AmdExtD3DCreateInterface>(
            GetProcAddress(h_amd, "AmdExtD3DCreateInterface"));
        if (!fn_create)
            return false;

        IAmdExtAntiLagApi *api = nullptr;
        bool faulted = false;
        HRESULT hr = create_safe(fn_create, dev, &api, &faulted);
        if (faulted || FAILED(hr) || !api)
        {
            if (api)
                release_safe(api);
            return false;
        }

        AmdAntiLag2UpdateData probe {};
        probe.uiSize = 0x20u;
        probe.uiVersion = 1u;
        probe.uiMode = 2u;
        update_safe(api, &probe, &faulted);
        if (faulted)
        {
            release_safe(api);
            return false;
        }

        AmdAntiLag2UpdateData act {};
        act.uiSize = 0x20u;
        act.uiVersion = 1u;
        act.uiMode = 1u;
        act.maxFPS = max_fps;
        hr = update_safe(api, &act, &faulted);
        if (faulted || FAILED(hr))
        {
            release_safe(api);
            return false;
        }

        bool activated = false;
        {
            std::lock_guard<std::mutex> lk(m_mtx);
            if (!m_api)
            {
                m_api = api;
                m_max_fps.store(max_fps, std::memory_order_relaxed);
                m_applied_enabled.store(true, std::memory_order_relaxed);
                m_applied_max_fps.store(max_fps, std::memory_order_relaxed);
                m_fail_streak.store(0u, std::memory_order_relaxed);
                m_api_active.store(true, std::memory_order_seq_cst);
                activated = true;
            }
        }
        if (!activated)
        {
            release_safe(api);
            return true;
        }
        if (log_fn)
        {
            char buf[96] {};
            std::snprintf(buf, sizeof(buf), "xefg antilag2 active=1 api=dx12 max_fps=%u", max_fps);
            log_fn(3, buf);
        }
        return true;
    }

    void set_max_fps(std::uint32_t max_fps) noexcept
    {
        m_max_fps.store(max_fps, std::memory_order_relaxed);
    }

    void update(bool enabled, std::uint32_t max_fps_override = 0u) noexcept
    {
        if (!m_api_active.load(std::memory_order_acquire))
            return;
        // Dekker seq_cst 握手：保证 update 在锁外执行驱动节拍 Sleep 时不会被 shutdown 并发释放 m_api。
        m_in_flight.fetch_add(1u, std::memory_order_seq_cst);
        if (!m_api_active.load(std::memory_order_seq_cst))
        {
            m_in_flight.fetch_sub(1u, std::memory_order_release);
            return;
        }

        bool called = false;
        bool faulted = false;
        HRESULT hr = S_OK;
        {
            // 2026-12-29（并发串行化）：m_update_mtx 在 in_flight 门控内串行化驱动调用与已生效状态更新，
            // shutdown() 等待 drain_in_flight() 时绝不持有该锁，避免跨线程乱序写且无死锁风险。
            std::lock_guard<std::mutex> update_lk(m_update_mtx);
            if (m_api_active.load(std::memory_order_acquire))
            {
                IAmdExtAntiLagApi *api = m_api;
                const std::uint32_t eff_fps =
                    max_fps_override ? max_fps_override : m_max_fps.load(std::memory_order_relaxed);
                const bool need_reconfig =
                    (enabled != m_applied_enabled.load(std::memory_order_relaxed)) ||
                    (eff_fps != m_applied_max_fps.load(std::memory_order_relaxed));

                AmdAntiLag2UpdateData d {};
                AmdAntiLag2UpdateData *p_data = nullptr;
                if (need_reconfig)
                {
                    d.uiSize = 0x20u;
                    d.uiVersion = 1u;
                    d.uiMode = enabled ? 1u : 2u;
                    d.maxFPS = eff_fps;
                    p_data = &d;
                }
                // 遵循 AMD Anti-Lag 2 SDK 稳态契约（与 AmdAntiLag2.cpp 一致）：
                // 参数未变时传 nullptr 仅插入驱动低延迟节拍，避免每帧重设状态。
                hr = api ? update_safe(api, p_data, &faulted) : E_FAIL;
                called = true;
                if (!faulted && SUCCEEDED(hr) && need_reconfig)
                {
                    m_applied_enabled.store(enabled, std::memory_order_relaxed);
                    m_applied_max_fps.store(eff_fps, std::memory_order_relaxed);
                }
            }
        }
        m_in_flight.fetch_sub(1u, std::memory_order_release);
        if (!called)
            return;

        if (faulted || FAILED(hr))
        {
            if (m_fail_streak.fetch_add(1u, std::memory_order_relaxed) + 1u >= 4u)
                shutdown();
        }
        else if (m_fail_streak.load(std::memory_order_relaxed) != 0u)
        {
            m_fail_streak.store(0u, std::memory_order_relaxed);
        }
    }

    void shutdown() noexcept
    {
        // 先关门控并在锁外等待在途调用归零，避免持 m_mtx 期间 Sleep(1)。
        m_api_active.store(false, std::memory_order_seq_cst);
        const bool drained = drain_in_flight();

        IAmdExtAntiLagApi *api_to_release = nullptr;
        {
            std::lock_guard<std::mutex> lk(m_mtx);
            // 锁外排空期间若有另一线程已完成新会话 init()，当前旧 shutdown() 不得误拆新会话状态。
            if (m_api_active.load(std::memory_order_acquire))
                return;
            // Dekker 协议下 m_api_active=false (seq_cst) 后 drain_in_flight()==true 已保证无线程处于驱动调用体中，
            // 不再二次读 m_in_flight 以免瞬态试探加减误判跳过 Release()。
            if (drained && m_api)
            {
                api_to_release = m_api;
                m_api = nullptr;
            }
        }
        if (api_to_release)
            release_safe(api_to_release);
    }

    // Loader-Lock 安全：进程退出时仅关闭原子门控，不加锁、不阻塞、不释放外部 COM/DLL。
    void detach_on_process_exit() noexcept
    {
        m_api_active.store(false, std::memory_order_seq_cst);
    }

    bool is_active() const noexcept
    {
        return m_api_active.load(std::memory_order_acquire);
    }

private:
    bool drain_in_flight() noexcept
    {
        for (int spin = 0; spin < 4096; ++spin)
        {
            if (m_in_flight.load(std::memory_order_seq_cst) == 0u)
                return true;
            _mm_pause();
        }
        for (int ms = 0; ms < 200; ++ms)
        {
            if (m_in_flight.load(std::memory_order_seq_cst) == 0u)
                return true;
            Sleep(1);
        }
        return m_in_flight.load(std::memory_order_seq_cst) == 0u;
    }

    __declspec(noinline) static HRESULT create_safe(PFN_AmdExtD3DCreateInterface fn, ID3D12Device *dev,
                                                    IAmdExtAntiLagApi **out, bool *faulted) noexcept
    {
        __try
        {
            return fn(dev, kIidAmdExtAntiLagApi, reinterpret_cast<void **>(out));
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            if (faulted)
                *faulted = true;
            *out = nullptr;
            return E_FAIL;
        }
    }

    __declspec(noinline) static HRESULT update_safe(IAmdExtAntiLagApi *api, AmdAntiLag2UpdateData *data, bool *faulted) noexcept
    {
        __try
        {
            return api->UpdateAntiLagState(data);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            if (faulted)
                *faulted = true;
            return E_FAIL;
        }
    }

    __declspec(noinline) static void release_safe(IAmdExtAntiLagApi *api) noexcept
    {
        __try
        {
            api->Release();
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
    }

    std::mutex m_mtx;
    std::mutex m_update_mtx;
    IAmdExtAntiLagApi *m_api = nullptr;
    std::atomic<bool> m_api_active { false };
    std::atomic<std::uint32_t> m_in_flight { 0u };
    std::atomic<std::uint32_t> m_max_fps { 0u };
    std::atomic<bool> m_applied_enabled { false };
    std::atomic<std::uint32_t> m_applied_max_fps { 0u };
    std::atomic<std::uint32_t> m_fail_streak { 0u };
};

// ---- NVIDIA 原生 Reflex (nvapi64.dll, 精确 44B/88B 结构体布局) ----
inline constexpr std::uint32_t kNvApiIdInitialize = 0x0150E828u;
inline constexpr std::uint32_t kNvApiIdUnload = 0xD22BDD7Eu;
inline constexpr std::uint32_t kNvApiIdD3DSetSleepMode = 0xAC1CA9E0u;
inline constexpr std::uint32_t kNvApiIdD3DSleep = 0x852CD1D2u;
inline constexpr std::uint32_t kNvApiIdD3DSetLatencyMarker = 0xD9984C05u;

#pragma pack(push, 8)
struct NvSetSleepModeParamsV1
{
    std::uint32_t version;               // +0x00: 0x0001002C
    std::uint8_t bLowLatencyMode;        // +0x04
    std::uint8_t bLowLatencyBoost;       // +0x05
    std::uint8_t pad0[2];
    std::uint32_t minimumIntervalUs;     // +0x08
    std::uint8_t bUseMarkersToOptimize;  // +0x0C
    std::uint8_t rsvd[31];
};
static_assert(sizeof(NvSetSleepModeParamsV1) == 0x2C, "NV_SET_SLEEP_MODE_PARAMS_V1 must be 44 bytes");

struct NvLatencyMarkerParamsV1
{
    std::uint32_t version;               // +0x00: 0x00010058
    std::uint32_t pad0;
    std::uint64_t frameID;               // +0x08
    std::uint32_t markerType;            // +0x10
    std::uint8_t rsvd[64];
    std::uint32_t pad1;
};
static_assert(sizeof(NvLatencyMarkerParamsV1) == 0x58, "NV_LATENCY_MARKER_PARAMS_V1 must be 88 bytes");
#pragma pack(pop)

inline constexpr std::uint32_t kNvSetSleepModeVer1 =
    (1u << 16) | static_cast<std::uint32_t>(sizeof(NvSetSleepModeParamsV1));
inline constexpr std::uint32_t kNvLatencyMarkerVer1 =
    (1u << 16) | static_cast<std::uint32_t>(sizeof(NvLatencyMarkerParamsV1));

using PFN_NvApiQueryInterface = void *(__cdecl *)(std::uint32_t id);
using PFN_NvApiInitialize = int (__cdecl *)();
using PFN_NvApiUnload = int (__cdecl *)();
using PFN_NvApiD3DSetSleepMode = int (__cdecl *)(IUnknown *pDev, NvSetSleepModeParamsV1 *pParams);
using PFN_NvApiD3DSleep = int (__cdecl *)(IUnknown *pDev);
using PFN_NvApiD3DSetLatencyMarker = int (__cdecl *)(IUnknown *pDev, NvLatencyMarkerParamsV1 *pParams);

class NvReflexController
{
public:
    bool init(ID3D12Device *dev, bool boost, LogCallbackFn log_fn) noexcept
    {
        if (!dev)
            return false;
        if (m_active_atomic.load(std::memory_order_acquire))
            return true;

        // 先用 GetModuleHandleExW 钉住已加载的 nvapi64.dll，未加载时限定 System32 加载；
        // 仍失败时回退钉住进程内已加载的 fakenvapi.dll（与 NgxReflex.cpp 对齐），GetModuleHandleExW(0u) 增引用计数由 FreeLibrary 配对释放。
        HMODULE h_nv = nullptr;
        if (!GetModuleHandleExW(0u, L"nvapi64.dll", &h_nv))
            h_nv = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!h_nv)
        {
            if (!GetModuleHandleExW(0u, L"fakenvapi.dll", &h_nv))
                h_nv = nullptr;
        }
        if (!h_nv)
            return false;

        auto fn_query = reinterpret_cast<PFN_NvApiQueryInterface>(GetProcAddress(h_nv, "nvapi_QueryInterface"));
        if (!fn_query)
        {
            FreeLibrary(h_nv);
            return false;
        }

        auto fn_init = reinterpret_cast<PFN_NvApiInitialize>(query_safe(fn_query, kNvApiIdInitialize));
        auto fn_unload = reinterpret_cast<PFN_NvApiUnload>(query_safe(fn_query, kNvApiIdUnload));
        auto fn_set = reinterpret_cast<PFN_NvApiD3DSetSleepMode>(query_safe(fn_query, kNvApiIdD3DSetSleepMode));
        auto fn_sleep = reinterpret_cast<PFN_NvApiD3DSleep>(query_safe(fn_query, kNvApiIdD3DSleep));
        auto fn_marker = reinterpret_cast<PFN_NvApiD3DSetLatencyMarker>(query_safe(fn_query, kNvApiIdD3DSetLatencyMarker));
        if (!fn_init || !fn_set || !fn_sleep)
        {
            FreeLibrary(h_nv);
            return false;
        }

        bool faulted = false;
        int st = call_init_safe(fn_init, &faulted);
        if (faulted || st != 0)
        {
            FreeLibrary(h_nv);
            return false;
        }

        const bool use_markers_init = (fn_marker != nullptr);
        NvSetSleepModeParamsV1 params {};
        params.version = kNvSetSleepModeVer1;
        params.bLowLatencyMode = 1u;
        params.bLowLatencyBoost = boost ? 1u : 0u;
        params.minimumIntervalUs = 0u;
        params.bUseMarkersToOptimize = use_markers_init ? 1u : 0u;
        st = call_set_safe(fn_set, dev, &params, &faulted);
        if (faulted || st != 0)
        {
            if (fn_unload)
                call_unload_safe(fn_unload);
            FreeLibrary(h_nv);
            return false;
        }

        bool activated = false;
        {
            std::lock_guard<std::mutex> lk(m_mtx);
            if (!m_active)
            {
                dev->AddRef();
                m_module = h_nv;
                m_device = dev;
                m_fn_unload = fn_unload;
                m_fn_set = fn_set;
                m_fn_sleep = fn_sleep;
                m_fn_marker = fn_marker;
                m_nvapi_inited = true;
                m_active = true;
                m_last_enabled = true;
                m_last_boost = boost;
                m_last_min_us = 0u;
                m_last_markers = use_markers_init;
                m_has_last = true;
                m_fail_streak.store(0u, std::memory_order_relaxed);
                m_sleep_enabled_atomic.store(true, std::memory_order_release);
                m_boost_atomic.store(boost, std::memory_order_release);
                m_marker_fn_atomic.store(fn_marker, std::memory_order_release);
                m_active_atomic.store(true, std::memory_order_seq_cst);
                activated = true;
            }
        }
        if (!activated)
        {
            if (fn_unload)
                call_unload_safe(fn_unload);
            FreeLibrary(h_nv);
            return true;
        }

        if (log_fn)
        {
            char buf[96] {};
            std::snprintf(buf, sizeof(buf), "xefg nv_reflex active=1 boost=%d markers=%d",
                          boost ? 1 : 0, fn_marker != nullptr ? 1 : 0);
            log_fn(3, buf);
        }
        return true;
    }

    void set_sleep_mode(bool enabled, bool boost, std::uint32_t min_interval_us, bool use_markers) noexcept
    {
        if (!m_active_atomic.load(std::memory_order_acquire))
            return;
        m_in_flight.fetch_add(1u, std::memory_order_seq_cst);
        if (!m_active_atomic.load(std::memory_order_seq_cst))
        {
            m_in_flight.fetch_sub(1u, std::memory_order_release);
            return;
        }

        bool called = false;
        bool faulted = false;
        int st = 0;
        {
            // 2026-12-29（并发串行化）：固定锁序 m_set_mode_mtx（外层）-> m_mtx（内层），保证同一时刻
            // 只有一个线程调用 NvAPI_D3D_SetSleepMode 且缓存回写严格保序；
            // shutdown() 等待 drain_in_flight() 期间绝不持有 m_set_mode_mtx，无死锁可能。
            std::lock_guard<std::mutex> mode_lk(m_set_mode_mtx);
            if (m_active_atomic.load(std::memory_order_acquire))
            {
                PFN_NvApiD3DSetSleepMode fn_set = nullptr;
                IUnknown *dev = nullptr;
                bool eff_markers = false;
                bool need_call = false;
                {
                    std::lock_guard<std::mutex> lk(m_mtx);
                    if (m_active && m_device && m_fn_set)
                    {
                        eff_markers = use_markers && (m_fn_marker != nullptr);
                        if (!m_has_last || m_last_enabled != enabled || m_last_boost != boost ||
                            m_last_min_us != min_interval_us || m_last_markers != eff_markers)
                        {
                            fn_set = m_fn_set;
                            dev = m_device;
                            need_call = true;
                        }
                    }
                }

                if (need_call)
                {
                    // 在 m_mtx 锁外执行驱动 NvAPI_D3D_SetSleepMode，由 m_in_flight Dekker 握手保护模块与设备存活，
                    // 由 m_set_mode_mtx 串行化驱动调用与后续缓存回写。
                    NvSetSleepModeParamsV1 params {};
                    params.version = kNvSetSleepModeVer1;
                    params.bLowLatencyMode = enabled ? 1u : 0u;
                    params.bLowLatencyBoost = (enabled && boost) ? 1u : 0u;
                    params.minimumIntervalUs = min_interval_us;
                    params.bUseMarkersToOptimize = eff_markers ? 1u : 0u;

                    st = call_set_safe(fn_set, dev, &params, &faulted);
                    called = true;
                    if (!faulted && st == 0)
                    {
                        m_fail_streak.store(0u, std::memory_order_relaxed);
                        std::lock_guard<std::mutex> lk(m_mtx);
                        if (m_active && m_active_atomic.load(std::memory_order_acquire))
                        {
                            m_last_enabled = enabled;
                            m_last_boost = boost;
                            m_last_min_us = min_interval_us;
                            m_last_markers = eff_markers;
                            m_has_last = true;
                            m_sleep_enabled_atomic.store(enabled || (min_interval_us > 0u), std::memory_order_release);
                            m_boost_atomic.store(enabled && boost, std::memory_order_release);
                        }
                    }
                }
            }
        }
        m_in_flight.fetch_sub(1u, std::memory_order_release);

        if (called && (faulted || st != 0))
        {
            if (m_fail_streak.fetch_add(1u, std::memory_order_relaxed) + 1u >= 4u)
                shutdown();
        }
    }

    void sleep() noexcept
    {
        if (!m_active_atomic.load(std::memory_order_acquire) ||
            !m_sleep_enabled_atomic.load(std::memory_order_acquire))
            return;
        // Dekker seq_cst 握手：防止 x86-64 Store-Load 重排致 shutdown 在 sleep 执行期间卸载 nvapi64.dll。
        m_in_flight.fetch_add(1u, std::memory_order_seq_cst);
        if (!m_active_atomic.load(std::memory_order_seq_cst))
        {
            m_in_flight.fetch_sub(1u, std::memory_order_release);
            return;
        }
        PFN_NvApiD3DSleep fn_sleep = m_fn_sleep;
        IUnknown *dev = m_device;
        bool faulted = false;
        const int st = (fn_sleep && dev) ? call_sleep_safe(fn_sleep, dev, &faulted) : 0;
        m_in_flight.fetch_sub(1u, std::memory_order_release);
        if (faulted || st != 0)
        {
            if (m_fail_streak.fetch_add(1u, std::memory_order_relaxed) + 1u >= 4u)
                shutdown();
        }
        else if (m_fail_streak.load(std::memory_order_relaxed) != 0u)
        {
            m_fail_streak.store(0u, std::memory_order_relaxed);
        }
    }

    void set_latency_marker(std::uint64_t frame_id, std::uint32_t marker_type) noexcept
    {
        if (marker_type == 6u || marker_type > 12u)
            return;
        if (!m_active_atomic.load(std::memory_order_acquire))
            return;
        m_in_flight.fetch_add(1u, std::memory_order_seq_cst);
        if (!m_active_atomic.load(std::memory_order_seq_cst))
        {
            m_in_flight.fetch_sub(1u, std::memory_order_release);
            return;
        }
        PFN_NvApiD3DSetLatencyMarker fn_marker = m_marker_fn_atomic.load(std::memory_order_acquire);
        IUnknown *dev = m_device;
        bool faulted = false;
        if (fn_marker && dev)
        {
            NvLatencyMarkerParamsV1 params {};
            params.version = kNvLatencyMarkerVer1;
            params.frameID = frame_id;
            params.markerType = marker_type;
            call_marker_safe(fn_marker, dev, &params, &faulted);
        }
        if (faulted)
        {
            // 2026-12-29：在释放 m_in_flight 之前清理缓存并失效 m_has_last（shutdown 排空期不持 m_mtx，无死锁），
            // 防止跨会话重入误清下一会话状态，并确保后续 set_sleep_mode 同步下发 bUseMarkersToOptimize=0。
            std::lock_guard<std::mutex> lk(m_mtx);
            if (m_active && m_active_atomic.load(std::memory_order_acquire))
            {
                m_marker_fn_atomic.store(nullptr, std::memory_order_release);
                m_fn_marker = nullptr;
                m_last_markers = false;
                m_has_last = false;
            }
        }
        m_in_flight.fetch_sub(1u, std::memory_order_release);
    }

    void shutdown() noexcept
    {
        // 先关闭主原子门控并在锁外排空在途调用，避免持 m_mtx 期间 Sleep(1)；
        // 其余原子状态统一在 m_mtx 锁内复查后清理，防锁外被抢占后覆盖新 init() 会话状态。
        m_active_atomic.store(false, std::memory_order_seq_cst);
        const bool drained = drain_in_flight();

        IUnknown *dev_to_release = nullptr;
        PFN_NvApiD3DSetSleepMode fn_set = nullptr;
        PFN_NvApiUnload fn_unload = nullptr;
        HMODULE mod_to_free = nullptr;
        bool was_active = false;
        bool was_inited = false;

        {
            std::lock_guard<std::mutex> lk(m_mtx);
            // 锁外排空期间若有另一线程已完成新会话 init()，当前旧 shutdown() 不得误清/卸载新会话状态。
            if (m_active_atomic.load(std::memory_order_acquire))
                return;
            // Dekker 协议下 m_active_atomic=false (seq_cst) 后 drain_in_flight()==true 已保证无线程处于驱动调用体中，
            // 不再二次读 m_in_flight 以免瞬态试探加减误判跳过释放/卸载。
            if (!drained)
            {
                // 若有在途线程未归零（如进程退出被 OS 终止），跳过卸载/释放以免跳入已解除映射内存。
                m_active = false;
                m_has_last = false;
                return;
            }
            was_active = m_active;
            was_inited = m_nvapi_inited;
            dev_to_release = m_device;
            fn_set = m_fn_set;
            fn_unload = m_fn_unload;
            mod_to_free = m_module;

            m_active = false;
            m_nvapi_inited = false;
            m_device = nullptr;
            m_fn_set = nullptr;
            m_fn_sleep = nullptr;
            m_fn_marker = nullptr;
            m_fn_unload = nullptr;
            m_module = nullptr;
            m_has_last = false;
            m_last_markers = false;
            m_sleep_enabled_atomic.store(false, std::memory_order_release);
            m_boost_atomic.store(false, std::memory_order_release);
            m_marker_fn_atomic.store(nullptr, std::memory_order_release);
        }

        if (was_active && dev_to_release && fn_set)
        {
            NvSetSleepModeParamsV1 off {};
            off.version = kNvSetSleepModeVer1;
            bool faulted = false;
            call_set_safe(fn_set, dev_to_release, &off, &faulted);
        }
        if (dev_to_release)
            dev_to_release->Release();
        if (was_inited && fn_unload)
            call_unload_safe(fn_unload);
        if (mod_to_free)
            FreeLibrary(mod_to_free);
    }

    // Loader-Lock 安全：进程退出时仅关闭原子门控，不加锁、不调用 FreeLibrary / NvAPI。
    void detach_on_process_exit() noexcept
    {
        m_active_atomic.store(false, std::memory_order_seq_cst);
        m_sleep_enabled_atomic.store(false, std::memory_order_relaxed);
        m_boost_atomic.store(false, std::memory_order_relaxed);
        m_marker_fn_atomic.store(nullptr, std::memory_order_relaxed);
    }

    bool is_active() const noexcept
    {
        return m_active_atomic.load(std::memory_order_acquire);
    }
    bool is_boost() const noexcept
    {
        return m_active_atomic.load(std::memory_order_acquire) &&
               m_boost_atomic.load(std::memory_order_acquire);
    }

private:
    bool drain_in_flight() noexcept
    {
        for (int spin = 0; spin < 4096; ++spin)
        {
            if (m_in_flight.load(std::memory_order_seq_cst) == 0u)
                return true;
            _mm_pause();
        }
        for (int ms = 0; ms < 200; ++ms)
        {
            if (m_in_flight.load(std::memory_order_seq_cst) == 0u)
                return true;
            Sleep(1);
        }
        return m_in_flight.load(std::memory_order_seq_cst) == 0u;
    }

    __declspec(noinline) static void *query_safe(PFN_NvApiQueryInterface fn, std::uint32_t id) noexcept
    {
        __try
        {
            return fn(id);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return nullptr;
        }
    }
    __declspec(noinline) static int call_init_safe(PFN_NvApiInitialize fn, bool *faulted) noexcept
    {
        __try
        {
            return fn();
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            if (faulted)
                *faulted = true;
            return -1;
        }
    }
    __declspec(noinline) static void call_unload_safe(PFN_NvApiUnload fn) noexcept
    {
        __try
        {
            fn();
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
    }
    __declspec(noinline) static int call_set_safe(PFN_NvApiD3DSetSleepMode fn, IUnknown *dev, NvSetSleepModeParamsV1 *p, bool *faulted) noexcept
    {
        __try
        {
            return fn(dev, p);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            if (faulted)
                *faulted = true;
            return -1;
        }
    }
    __declspec(noinline) static int call_sleep_safe(PFN_NvApiD3DSleep fn, IUnknown *dev, bool *faulted) noexcept
    {
        __try
        {
            return fn(dev);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            if (faulted)
                *faulted = true;
            return -1;
        }
    }
    __declspec(noinline) static int call_marker_safe(PFN_NvApiD3DSetLatencyMarker fn, IUnknown *dev, NvLatencyMarkerParamsV1 *p, bool *faulted) noexcept
    {
        __try
        {
            return fn(dev, p);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            if (faulted)
                *faulted = true;
            return -1;
        }
    }

    std::mutex m_mtx;
    std::mutex m_set_mode_mtx;
    std::atomic<bool> m_active_atomic { false };
    std::atomic<bool> m_sleep_enabled_atomic { false };
    std::atomic<bool> m_boost_atomic { false };
    std::atomic<PFN_NvApiD3DSetLatencyMarker> m_marker_fn_atomic { nullptr };
    std::atomic<std::uint32_t> m_in_flight { 0u };
    std::atomic<std::uint32_t> m_fail_streak { 0u };
    HMODULE m_module = nullptr;
    bool m_nvapi_inited = false;
    bool m_active = false;
    IUnknown *m_device = nullptr;
    PFN_NvApiUnload m_fn_unload = nullptr;
    PFN_NvApiD3DSetSleepMode m_fn_set = nullptr;
    PFN_NvApiD3DSleep m_fn_sleep = nullptr;
    PFN_NvApiD3DSetLatencyMarker m_fn_marker = nullptr;
    bool m_has_last = false;
    bool m_last_enabled = false;
    bool m_last_boost = false;
    std::uint32_t m_last_min_us = 0u;
    bool m_last_markers = false;
};

} // namespace xefg_native
