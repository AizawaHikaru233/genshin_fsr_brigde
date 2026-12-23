#include "NgxReflex.h"

#include <Windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>

#include "BridgeLogger.h"

namespace ngx_reflex
{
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
using PFN_NvAPI_D3D_GetLatency = int(__cdecl *)(IUnknown *device, void *params);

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

std::atomic<const void *> g_bound_swapchain { nullptr };
std::atomic<ConflictProbeFn> g_conflict_probe { nullptr };
std::atomic<int> g_mode { static_cast<int>(Mode::Off) };
std::atomic<bool> g_armed { false };
std::atomic<bool> g_disabled { false };
std::atomic<bool> g_yielded { false };
std::atomic<bool> g_activation_claimed { false };
std::atomic<bool> g_rebind_needed { false };
std::atomic<bool> g_exiting { false };

std::string hex32(unsigned long value)
{
    char buf[16] {};
    std::snprintf(buf, sizeof(buf), "0x%08lX", value);
    return std::string(buf);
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
            g_rebind_needed.store(false, std::memory_order_release);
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
            (void)frame_reset_binding(g_frame);
            keep_armed = true;
        }
    }
    return keep_armed;
}

bool emit_markers_locked(const FrameActions &actions, int &failure_rc, unsigned long &failure_crash)
{
    if (g_api.set_latency_marker == nullptr || !g_device)
        return false;
    for (std::size_t i = 0; i < actions.marker_count; ++i)
    {
        LatencyMarkerParams params {};
        params.version = kLatencyMarkerParamsVersion;
        params.frameID = actions.frame_id;
        params.markerType = static_cast<std::uint32_t>(actions.markers[i]);
        unsigned long crash = 0;
        const int rc = se_d3d_set_latency_marker(
            g_api.set_latency_marker, g_device.Get(), &params, &crash);
        if (rc != 0 || crash != 0)
        {
            failure_rc = rc;
            failure_crash = crash;
            return true;
        }
    }
    return false;
}

// 必须在已持有 g_mutex 时调用：先置 g_armed=false/g_disabled=true，再由调用方解锁后执行 plan。
void latch_disable_locked(FailurePlan &plan, const char *reason, int rc, unsigned long crash)
{
    const LatchDecision decision = latch_disable(g_latch);
    g_armed.store(false, std::memory_order_release);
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

void set_conflict_probe(ConflictProbeFn probe) noexcept
{
    g_conflict_probe.store(probe, std::memory_order_release);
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
}

void on_upscale_submit() noexcept
{
    if (g_yielded.load(std::memory_order_acquire))
        return;
    if (!g_armed.load(std::memory_order_acquire))
        return;
    FailurePlan plan {};
    {
        std::lock_guard lock(g_mutex);
        if (!g_armed.load(std::memory_order_relaxed) || g_exiting.load(std::memory_order_relaxed))
            return;
        const FrameActions actions = frame_upscale_submit(g_frame);
        if (actions.marker_count > 0)
        {
            int rc = 0;
            unsigned long crash = 0;
            if (emit_markers_locked(actions, rc, crash))
            {
                const char *reason = crash != 0 ? "set_latency_marker_crash"
                                                : "set_latency_marker_failed";
                latch_disable_locked(plan, reason, rc, crash);
            }
        }
    }
    if (plan.active)
        execute_failure_plan(plan);
}

void on_resize(void *swapchain) noexcept
{
    (void)swapchain;
    if (!requested())
        return;
    if (g_exiting.load(std::memory_order_acquire))
        return;
    g_rebind_needed.store(true, std::memory_order_release);
    if (!g_armed.load(std::memory_order_acquire))
        return;
    std::lock_guard lock(g_mutex);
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

    FailurePlan plan {};
    {
        std::lock_guard lock(g_mutex);
        if (!g_armed.load(std::memory_order_relaxed) || g_exiting.load(std::memory_order_relaxed))
            return;
        const FrameActions actions = frame_present_pre(g_frame);
        if (actions.marker_count > 0)
        {
            int rc = 0;
            unsigned long crash = 0;
            if (emit_markers_locked(actions, rc, crash))
            {
                const char *reason = crash != 0 ? "set_latency_marker_crash"
                                                : "set_latency_marker_failed";
                latch_disable_locked(plan, reason, rc, crash);
            }
        }
    }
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
        if (!g_armed.load(std::memory_order_relaxed) || g_exiting.load(std::memory_order_relaxed))
            return;
        const FrameActions actions = frame_present_post(g_frame, present_hr);
        if (actions.marker_count > 0)
        {
            int rc = 0;
            unsigned long crash = 0;
            if (emit_markers_locked(actions, rc, crash))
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
        std::lock_guard lock(g_mutex);
        if (g_armed.load(std::memory_order_relaxed))
            (void)latch_on_sleep_success(g_latch);
        return;
    }

    FailurePlan sleep_failure {};
    {
        std::lock_guard lock(g_mutex);
        if (g_armed.load(std::memory_order_relaxed) && !g_exiting.load(std::memory_order_relaxed) &&
            !g_latch.disabled)
        {
            const LatchDecision decision = latch_on_sleep_failure(g_latch);
            if (decision.newly_disabled)
            {
                g_armed.store(false, std::memory_order_release);
                g_disabled.store(true, std::memory_order_release);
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
        }
    }
    if (sleep_failure.active)
        execute_failure_plan(sleep_failure);
}

void detach_on_process_exit() noexcept
{
    g_exiting.store(true, std::memory_order_release);
    g_armed.store(false, std::memory_order_release);
    (void)g_device.Detach();
}

void shutdown() noexcept
{
    g_exiting.store(true, std::memory_order_release);
    g_armed.store(false, std::memory_order_release);
    (void)g_device.Detach();
}

} // namespace ngx_reflex
