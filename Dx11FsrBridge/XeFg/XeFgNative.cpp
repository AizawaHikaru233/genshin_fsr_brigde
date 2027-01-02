// XeFgNative.cpp —— 原生内置 XeFG（dlssg-to-xefg）进程内提供者与工厂代理实现。
// 直接编译进 Dx11FsrBridge.dll：无需外部 sl.interposer.dll、无需占位文件、无需二进制补丁。

#include "XeFgNative.h"
#include "XeFgSwapChain.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>

namespace xefg_native
{

namespace
{

inline bool is_valid_matrix_const(const sl::float4x4 &m) noexcept
{
    bool any_non_zero = false;
    for (int r = 0; r < 4; ++r)
    {
        const float vals[4] = { m.row[r].x, m.row[r].y, m.row[r].z, m.row[r].w };
        for (float v : vals)
        {
            if (!is_valid_float_const(v))
                return false;
            if (v != 0.0f)
                any_non_zero = true;
        }
    }
    return any_non_zero;
}

struct NativeFrameToken final : public sl::FrameToken
{
    std::atomic<std::uint32_t> value { 0u };
    NativeFrameToken() : sl::FrameToken() {}
    operator uint32_t() const override
    {
        return value.load(std::memory_order_relaxed);
    }
};

SharedNativeState g_state {};
std::mutex g_lifecycle_mtx;
std::mutex g_cfg_mtx;
std::mutex g_proxy_mtx;
std::unordered_map<void *, void *> g_proxy_to_native;
NativeFrameToken g_token_ring[16] {};
std::atomic<std::uint32_t> g_token_counter { 0u };

struct SavedEnvSlot
{
    const char *name = nullptr;
    bool had_value = false;
    bool skip_restore = false;
    std::string value;
};

constexpr const char *kXeFgEnvNames[] = {
    "DLSSG_TO_XEFG_PORT",
    "DLSSG_TO_XEFG_WMMA",
    "DLSSG_TO_XEFG_WMMA_LAYOUT",
    "DLSSG_TO_XEFG_CUDA",
    "DLSSG_TO_XEFG_DOT",
    "DLSSG_TO_XEFG_MODEL",
    "DLSSG_TO_XEFG_CLEAN_UI",
    "DLSSG_TO_XEFG_SHARP",
    "DLSSG_TO_XEFG_TWEAKS",
};

struct SavedEnvState
{
    bool saved = false;
    SavedEnvSlot slots[sizeof(kXeFgEnvNames) / sizeof(kXeFgEnvNames[0])] {};
};
SavedEnvState g_saved_env {};

void save_xefg_env_vars_once()
{
    if (g_saved_env.saved)
        return;
    constexpr std::size_t kCount = sizeof(kXeFgEnvNames) / sizeof(kXeFgEnvNames[0]);
    for (std::size_t i = 0; i < kCount; ++i)
    {
        g_saved_env.slots[i].name = kXeFgEnvNames[i];
        g_saved_env.slots[i].skip_restore = false;
        char buf[512] {};
        SetLastError(0);
        const DWORD n = GetEnvironmentVariableA(kXeFgEnvNames[i], buf, static_cast<DWORD>(sizeof(buf)));
        if (n > 0u && n < static_cast<DWORD>(sizeof(buf)))
        {
            g_saved_env.slots[i].had_value = true;
            g_saved_env.slots[i].value.assign(buf, n);
        }
        else if (n == 0u && GetLastError() == ERROR_ENVVAR_NOT_FOUND)
        {
            g_saved_env.slots[i].had_value = false;
            g_saved_env.slots[i].value.clear();
        }
        else if (n >= static_cast<DWORD>(sizeof(buf)))
        {
            DWORD cap = n;
            bool read_ok = false;
            for (int retry = 0; retry < 3; ++retry)
            {
                std::string big(static_cast<std::size_t>(cap), '\0');
                SetLastError(0);
                const DWORD n2 = GetEnvironmentVariableA(kXeFgEnvNames[i], big.data(), cap);
                if (n2 > 0u && n2 < cap)
                {
                    g_saved_env.slots[i].had_value = true;
                    g_saved_env.slots[i].value.assign(big.data(), n2);
                    read_ok = true;
                    break;
                }
                if (n2 == 0u && GetLastError() == ERROR_ENVVAR_NOT_FOUND)
                {
                    g_saved_env.slots[i].had_value = false;
                    g_saved_env.slots[i].value.clear();
                    read_ok = true;
                    break;
                }
                if (n2 >= cap)
                {
                    cap = n2;
                    continue;
                }
                break;
            }
            if (!read_ok)
            {
                // 动态扩容重试仍失败时跳过恢复，绝不置 had_value=false 误删用户原环境变量。
                g_saved_env.slots[i].had_value = false;
                g_saved_env.slots[i].value.clear();
                g_saved_env.slots[i].skip_restore = true;
            }
        }
        else
        {
            g_saved_env.slots[i].had_value = true;
            g_saved_env.slots[i].value.clear();
        }
    }
    g_saved_env.saved = true;
}

void restore_xefg_env_vars() noexcept
{
    if (!g_saved_env.saved)
        return;
    constexpr std::size_t kCount = sizeof(kXeFgEnvNames) / sizeof(kXeFgEnvNames[0]);
    for (std::size_t i = 0; i < kCount; ++i)
    {
        const SavedEnvSlot &s = g_saved_env.slots[i];
        if (s.name && !s.skip_restore)
            SetEnvironmentVariableA(s.name, s.had_value ? s.value.c_str() : nullptr);
    }
    g_saved_env.saved = false;
}

void release_shared_inputs_and_fence() noexcept
{
    ID3D12Resource *old_res[3] {};
    {
        std::lock_guard<std::mutex> lk(g_state.state_mtx);
        old_res[0] = g_state.current_inputs.depth.resource;
        old_res[1] = g_state.current_inputs.mvecs.resource;
        old_res[2] = g_state.current_inputs.hudless.resource;
        g_state.current_inputs.depth = {};
        g_state.current_inputs.mvecs = {};
        g_state.current_inputs.hudless = {};
        g_state.inputs_completion_fence.store(nullptr, std::memory_order_seq_cst);
        g_state.last_inputs_fence_value.store(0u, std::memory_order_seq_cst);
    }
    for (ID3D12Resource *r : old_res)
    {
        if (r)
            r->Release();
    }

    // 仅在无存活代理且并发 impl_dlssg_get_state 读者全部排空后才统一释放围栏引用，
    // 消除 D3D12SwapChainProxy 并发读到旧裸指针后的 UAF 窗口。
    if (g_state.live_proxy_count.load(std::memory_order_seq_cst) != 0u)
        return;

    for (std::uint32_t i = 0; i < 50u; ++i)
    {
        if (g_state.get_state_in_flight.load(std::memory_order_seq_cst) == 0u)
            break;
        Sleep(1);
    }
    if (g_state.live_proxy_count.load(std::memory_order_seq_cst) != 0u ||
        g_state.get_state_in_flight.load(std::memory_order_seq_cst) != 0u)
        return;

    constexpr std::uint32_t kMaxFences = 2u + SharedNativeState::kMaxRetiredFenceRefs;
    ID3D12Fence *old_fences[kMaxFences] {};
    std::uint32_t old_fence_count = 0u;
    {
        std::lock_guard<std::mutex> lk(g_state.state_mtx);
        if (g_state.live_proxy_count.load(std::memory_order_acquire) == 0u &&
            g_state.inputs_completion_fence.load(std::memory_order_acquire) == nullptr)
        {
            for (int i = 0; i < 2; ++i)
            {
                if (g_state.inputs_fence_refs[i])
                {
                    old_fences[old_fence_count++] = g_state.inputs_fence_refs[i];
                    g_state.inputs_fence_refs[i] = nullptr;
                }
            }
            for (std::uint32_t i = 0; i < g_state.retired_fence_count && i < SharedNativeState::kMaxRetiredFenceRefs; ++i)
            {
                if (g_state.retired_fence_refs[i])
                {
                    old_fences[old_fence_count++] = g_state.retired_fence_refs[i];
                    g_state.retired_fence_refs[i] = nullptr;
                }
            }
            g_state.retired_fence_count = 0u;
        }
    }
    for (std::uint32_t i = 0; i < old_fence_count; ++i)
        old_fences[i]->Release();
}

bool file_exists_w(const std::wstring &p) noexcept
{
    const DWORD attr = GetFileAttributesW(p.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool get_bridge_module_dir(std::wstring &out_dir)
{
    HMODULE mod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&get_bridge_module_dir), &mod) == FALSE ||
        mod == nullptr)
        return false;
    wchar_t path[MAX_PATH * 4] {};
    const DWORD len = GetModuleFileNameW(mod, path, static_cast<DWORD>(sizeof(path) / sizeof(path[0])));
    if (len == 0 || len >= static_cast<DWORD>(sizeof(path) / sizeof(path[0])))
        return false;
    std::wstring full(path, len);
    const std::size_t slash = full.find_last_of(L"\\/");
    if (slash == std::wstring::npos)
        return false;
    out_dir = full.substr(0, slash);
    return true;
}

std::string wide_to_utf8(const std::wstring &ws)
{
    if (ws.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), out.data(), n, nullptr, nullptr);
    return out;
}

bool is_abs_path_w(const std::wstring &p) noexcept
{
    if (p.size() >= 3u && p[1] == L':' && (p[2] == L'\\' || p[2] == L'/'))
        return true;
    if (p.size() >= 2u && (p[0] == L'\\' || p[0] == L'/') && (p[1] == L'\\' || p[1] == L'/'))
        return true;
    return false;
}

std::wstring canonicalize_dir_w(const std::wstring &raw, const std::wstring &base_dir)
{
    std::wstring combined = raw;
    if (!is_abs_path_w(combined) && !base_dir.empty())
        combined = base_dir + L"\\" + combined;
    wchar_t full[MAX_PATH * 4] {};
    const DWORD n = GetFullPathNameW(
        combined.c_str(), static_cast<DWORD>(sizeof(full) / sizeof(full[0])), full, nullptr);
    if (n > 0u && n < static_cast<DWORD>(sizeof(full) / sizeof(full[0])))
        return std::wstring(full, n);
    return combined;
}

__declspec(noinline) NgxResult ngx_init_ext_safe(PFN_NgxD3D12InitExt fn, unsigned long long app_id,
                                                 const wchar_t *data_path, ID3D12Device *dev,
                                                 std::uint32_t sdk_ver, bool *faulted) noexcept
{
    __try
    {
        return fn(app_id, data_path, dev, sdk_ver, nullptr);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (faulted)
            *faulted = true;
        return kNgxResultFail;
    }
}

__declspec(noinline) void ngx_shutdown1_safe(PFN_NgxD3D12Shutdown1 fn, ID3D12Device *dev) noexcept
{
    __try
    {
        fn(dev);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}

void wait_proxies_destroyed_bounded(std::uint32_t max_ms) noexcept
{
    for (std::uint32_t i = 0; i < max_ms; ++i)
    {
        if (g_state.live_proxy_count.load(std::memory_order_acquire) == 0u)
            return;
        Sleep(1);
    }
}

void reset_ngx_api_handles(bool allow_free_library) noexcept
{
    HMODULE mod_to_free = nullptr;
    HMODULE xess_to_free = nullptr;
    {
        std::lock_guard<std::mutex> nlk(g_state.ngx_api_mtx);
        g_state.ngx_ready.store(false, std::memory_order_release);
        g_state.ngx.initialized = false;
        g_state.ngx.Init_Ext = nullptr;
        g_state.ngx.Shutdown1 = nullptr;
        g_state.ngx.CreateFeature = nullptr;
        g_state.ngx.ReleaseFeature = nullptr;
        g_state.ngx.EvaluateFeature = nullptr;
        if (allow_free_library &&
            g_state.live_proxy_count.load(std::memory_order_acquire) == 0u &&
            !has_deferred_cleanups(&g_state))
        {
            mod_to_free = g_state.ngx.module;
            xess_to_free = g_state.ngx.xess_module;
            g_state.ngx.module = nullptr;
            g_state.ngx.xess_module = nullptr;
        }
    }
    if (mod_to_free)
        FreeLibrary(mod_to_free);
    if (xess_to_free)
        FreeLibrary(xess_to_free);
}

void shutdown_ngx_and_low_latency()
{
    g_state.ngx_ready.store(false, std::memory_order_release);
    g_state.antilag2.shutdown();
    g_state.nv_reflex.shutdown();
    std::lock_guard<std::mutex> nlk(g_state.ngx_api_mtx);
    if (g_state.ngx.initialized)
    {
        if (g_state.ngx.Shutdown1)
            ngx_shutdown1_safe(g_state.ngx.Shutdown1, g_state.device);
        g_state.ngx.initialized = false;
    }
    g_state.ngx_epoch.fetch_add(1u, std::memory_order_acq_rel);
}

void unregister_proxy(void *proxy)
{
    if (g_state.process_detaching.load(std::memory_order_acquire))
        return;
    std::lock_guard<std::mutex> lk(g_proxy_mtx);
    g_proxy_to_native.erase(proxy);
}

GpuInfo detect_gpu_from_d3d12_device(ID3D12Device *dev, BackendMode override_mode)
{
    std::uint32_t vendor_id = 0u;
    std::uint32_t device_id = 0u;
    std::string desc;
    if (dev)
    {
        const LUID luid = dev->GetAdapterLuid();
        IDXGIFactory4 *fac = nullptr;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&fac))) && fac)
        {
            IDXGIAdapter1 *ad = nullptr;
            if (SUCCEEDED(fac->EnumAdapterByLuid(luid, IID_PPV_ARGS(&ad))) && ad)
            {
                DXGI_ADAPTER_DESC1 d {};
                if (SUCCEEDED(ad->GetDesc1(&d)))
                {
                    vendor_id = d.VendorId;
                    device_id = d.DeviceId;
                    desc = wide_to_utf8(d.Description);
                }
                ad->Release();
            }
            fac->Release();
        }
    }
    return classify_gpu(vendor_id, device_id, desc, override_mode);
}

void apply_xefg_env_vars(const GpuInfo &gpu, const Config &cfg)
{
    auto set_env = [](const char *k, const char *v)
    {
        SetEnvironmentVariableA(k, v);
    };
    // 每次初始化前显式清理可能由父进程继承的旧环境变量，避免跨运行污染。
    set_env("DLSSG_TO_XEFG_WMMA_LAYOUT", nullptr);
    const char *applied_wmma_layout = "";

    switch (gpu.selected_mode)
    {
    case BackendMode::WmmaAmd:
        set_env("DLSSG_TO_XEFG_PORT", "1");
        set_env("DLSSG_TO_XEFG_WMMA", "1");
        set_env("DLSSG_TO_XEFG_CUDA", "0");
        // 清除父进程遗留值而不强写 DOT="0"：避免封堵上游在支持 DP4a 回退的驱动（如 vkd3d-proton RADV）或误选的 RDNA2 卡上的回退链。
        set_env("DLSSG_TO_XEFG_DOT", nullptr);
        if (!cfg.wmma_layout.empty())
            applied_wmma_layout = cfg.wmma_layout.c_str();
        else if (!gpu.auto_wmma_layout.empty())
            // 显式注入 rdna3/rdna4 跳过运行时 WMMA 自检着色器，避免 RDNA4 + FSR4/D3D11 互操作 TDR
            applied_wmma_layout = gpu.auto_wmma_layout.c_str();
        if (applied_wmma_layout[0] != '\0')
            set_env("DLSSG_TO_XEFG_WMMA_LAYOUT", applied_wmma_layout);
        break;
    case BackendMode::Dp4aAmd:
        set_env("DLSSG_TO_XEFG_PORT", "1");
        set_env("DLSSG_TO_XEFG_WMMA", "0");
        set_env("DLSSG_TO_XEFG_CUDA", "0");
        set_env("DLSSG_TO_XEFG_DOT", "1");
        break;
    case BackendMode::CudaNvidia:
        set_env("DLSSG_TO_XEFG_PORT", "1");
        set_env("DLSSG_TO_XEFG_CUDA", "1");
        // 兼容 build-29（旧版将 CUDA 初始化挂在 WMMA 开关下）；新版已解耦，设 "1" 对 NVIDIA 无害。
        set_env("DLSSG_TO_XEFG_WMMA", "1");
        // 清除父进程遗留值而不强写 DOT="0"，保留上游默认内核回退策略。
        set_env("DLSSG_TO_XEFG_DOT", nullptr);
        break;
    case BackendMode::Stock:
        set_env("DLSSG_TO_XEFG_PORT", "0");
        set_env("DLSSG_TO_XEFG_WMMA", nullptr);
        set_env("DLSSG_TO_XEFG_CUDA", nullptr);
        set_env("DLSSG_TO_XEFG_DOT", nullptr);
        break;
    case BackendMode::Auto:
    default:
        set_env("DLSSG_TO_XEFG_PORT", "1");
        set_env("DLSSG_TO_XEFG_WMMA", nullptr);
        set_env("DLSSG_TO_XEFG_CUDA", nullptr);
        set_env("DLSSG_TO_XEFG_DOT", nullptr);
        break;
    }

    set_env("DLSSG_TO_XEFG_MODEL", !cfg.model.empty() ? cfg.model.c_str() : nullptr);
    set_env("DLSSG_TO_XEFG_CLEAN_UI", cfg.clean_ui ? "1" : "0");
    // XeFgSharp 默认 1（与 dlssg-to-xefg 内置 Sharp blend 默认一致）；0 显式写 "0" 关闭。
    set_env("DLSSG_TO_XEFG_SHARP", cfg.sharp ? "1" : "0");
    set_env("DLSSG_TO_XEFG_TWEAKS", !cfg.tweaks.empty() ? cfg.tweaks.c_str() : nullptr);

    xefg_logf(g_state.log_fn, 3,
              "xefg gpu_mode vendor=0x%04X device=0x%04X desc=\"%s\" arch=\"%s\" mode=\"%s\" wmma_layout=\"%s\"",
              gpu.vendor_id, gpu.device_id, gpu.description.c_str(), gpu.detected_arch.c_str(),
              gpu.mode_label.c_str(), applied_wmma_layout);
}

bool init_xefg_ngx(ID3D12Device *device)
{
    if (!device)
        return false;
    if (g_state.ngx.initialized)
        return true;

    // 先校验运行库文件再修改进程环境变量，避免缺文件回落 FFX FG 时污染进程环境。
    std::wstring dll_dir;
    std::wstring xess_path;
    if (!check_runtime_files(dll_dir, xess_path))
    {
        xefg_logf(g_state.log_fn, 1, "xefg init_failed step=runtime_files_missing");
        return false;
    }

    const Config cfg = get_config();
    const GpuInfo gpu = detect_gpu_from_d3d12_device(device, cfg.backend);
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        g_state.gpu = gpu;
    }
    g_state.gpu_vendor_id.store(gpu.vendor_id, std::memory_order_release);

    save_xefg_env_vars_once();
    apply_xefg_env_vars(gpu, cfg);
    g_state.dll_dir = dll_dir;
    g_state.xess_path = xess_path;

    // 先预加载 libxess_fg.dll，确保中文路径与跨目录复用（payload/OptiScaler/libxess_fg.dll）稳定解析
    if (!g_state.ngx.xess_module)
    {
        g_state.ngx.xess_module = LoadLibraryExW(xess_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!g_state.ngx.xess_module)
        {
            xefg_logf(g_state.log_fn, 1, "xefg init_failed step=load_libxess_fg gle=%lu path=%s",
                      GetLastError(), wide_to_utf8(xess_path).c_str());
            restore_xefg_env_vars();
            return false;
        }
    }

    const std::wstring xefg_path = dll_dir + L"\\dlssg_to_xefg_intel_is_better.dll";
    if (!g_state.ngx.module)
    {
        g_state.ngx.module = LoadLibraryExW(xefg_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!g_state.ngx.module)
        {
            xefg_logf(g_state.log_fn, 1, "xefg init_failed step=load_dlssg_to_xefg gle=%lu path=%s",
                      GetLastError(), wide_to_utf8(xefg_path).c_str());
            reset_ngx_api_handles(true);
            restore_xefg_env_vars();
            return false;
        }
    }

    HMODULE m = g_state.ngx.module;
    {
        std::lock_guard<std::mutex> nlk(g_state.ngx_api_mtx);
        g_state.ngx.Init_Ext = reinterpret_cast<PFN_NgxD3D12InitExt>(GetProcAddress(m, "NVSDK_NGX_D3D12_Init_Ext"));
        g_state.ngx.Shutdown1 = reinterpret_cast<PFN_NgxD3D12Shutdown1>(GetProcAddress(m, "NVSDK_NGX_D3D12_Shutdown1"));
        g_state.ngx.CreateFeature = reinterpret_cast<PFN_NgxD3D12CreateFeature>(GetProcAddress(m, "NVSDK_NGX_D3D12_CreateFeature"));
        g_state.ngx.ReleaseFeature = reinterpret_cast<PFN_NgxD3D12ReleaseFeature>(GetProcAddress(m, "NVSDK_NGX_D3D12_ReleaseFeature"));
        g_state.ngx.EvaluateFeature = reinterpret_cast<PFN_NgxD3D12EvaluateFeature>(GetProcAddress(m, "NVSDK_NGX_D3D12_EvaluateFeature"));
    }

    if (!g_state.ngx.Init_Ext || !g_state.ngx.CreateFeature ||
        !g_state.ngx.ReleaseFeature || !g_state.ngx.EvaluateFeature)
    {
        xefg_logf(g_state.log_fn, 1, "xefg init_failed step=missing_ngx_exports");
        reset_ngx_api_handles(true);
        restore_xefg_env_vars();
        return false;
    }

    bool init_faulted = false;
    const NgxResult res = ngx_init_ext_safe(
        g_state.ngx.Init_Ext, 231313132ull, dll_dir.c_str(), device, 0x00000015u, &init_faulted);
    if (init_faulted || res != kNgxResultSuccess)
    {
        xefg_logf(g_state.log_fn, 1, "xefg init_failed step=ngx_init_ext faulted=%d res=0x%08X",
                  init_faulted ? 1 : 0, res);
        reset_ngx_api_handles(true);
        restore_xefg_env_vars();
        return false;
    }
    {
        std::lock_guard<std::mutex> nlk(g_state.ngx_api_mtx);
        g_state.ngx.initialized = true;
        g_state.ngx_epoch.fetch_add(1u, std::memory_order_acq_rel);
    }
    g_state.ngx_ready.store(true, std::memory_order_release);
    xefg_logf(g_state.log_fn, 3, "xefg dlssg_to_xefg initialized ok dir=%s",
              wide_to_utf8(dll_dir).c_str());

    // 2027-01-02（XeFG + AMD Anti-Lag 2 冲突治理）：遵循 Bridge FbLowLatency / FbLowLatencyBackend，
    // AMD GPU 在 XeFG 模式下跳过 DX12 Anti-Lag 2（避免驱动在 Present 内忙等/插入等待与异步呈现线程冲突）；
    // DX11 回退路径的 Anti-Lag 2 由 Dx11FsrBridge.cpp 的 hooked_present 按 XeFG 实际接管态动态屏蔽。
    switch (select_xefg_low_latency_action(
        cfg.low_latency_enabled, cfg.low_latency_backend, gpu.vendor_id))
    {
    case LowLatencyAction::InitNvReflex:
        g_state.nv_reflex.init(device, cfg.low_latency_boost,
                               g_state.log_fn.load(std::memory_order_acquire));
        break;
    case LowLatencyAction::SkipAmdAntiLag:
        xefg_logf(g_state.log_fn, 3,
                  "xefg antilag2 skipped reason=xefg_present_pacing (disable Radeon Anti-Lag in Adrenalin)");
        break;
    case LowLatencyAction::None:
        break;
    }
    return true;
}

// ============================================================================
// IDXGIFactory2..7 代理：拦截交换链创建并注入三队列 XeFgSwapChainProxy
// ============================================================================
class XeFgFactoryProxy final : public IDXGIFactory7
{
public:
    explicit XeFgFactoryProxy(IDXGIFactory2 *real_f2) : m_f2(real_f2)
    {
        if (m_f2)
        {
            m_f2->AddRef();
            m_f2->QueryInterface(IID_PPV_ARGS(&m_f3));
            m_f2->QueryInterface(IID_PPV_ARGS(&m_f4));
            m_f2->QueryInterface(IID_PPV_ARGS(&m_f5));
            m_f2->QueryInterface(IID_PPV_ARGS(&m_f6));
            m_f2->QueryInterface(IID_PPV_ARGS(&m_f7));
        }
    }

    ~XeFgFactoryProxy()
    {
        unregister_proxy(static_cast<IDXGIFactory7 *>(this));
        if (m_f7) m_f7->Release();
        if (m_f6) m_f6->Release();
        if (m_f5) m_f5->Release();
        if (m_f4) m_f4->Release();
        if (m_f3) m_f3->Release();
        if (m_f2) m_f2->Release();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) ||
            riid == __uuidof(IDXGIFactory) || riid == __uuidof(IDXGIFactory1) ||
            riid == __uuidof(IDXGIFactory2) ||
            (riid == __uuidof(IDXGIFactory3) && m_f3) ||
            (riid == __uuidof(IDXGIFactory4) && m_f4) ||
            (riid == __uuidof(IDXGIFactory5) && m_f5) ||
            (riid == __uuidof(IDXGIFactory6) && m_f6) ||
            (riid == __uuidof(IDXGIFactory7) && m_f7))
        {
            AddRef();
            *ppv = static_cast<IDXGIFactory7 *>(this);
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return m_ref.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG r = m_ref.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete this;
        return r;
    }

    // IDXGIObject
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID n, UINT s, const void *d) override { return m_f2->SetPrivateData(n, s, d); }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID n, const IUnknown *u) override { return m_f2->SetPrivateDataInterface(n, u); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID n, UINT *s, void *d) override { return m_f2->GetPrivateData(n, s, d); }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID r, void **p) override { return m_f2->GetParent(r, p); }

    // IDXGIFactory / 1
    HRESULT STDMETHODCALLTYPE EnumAdapters(UINT i, IDXGIAdapter **a) override { return m_f2->EnumAdapters(i, a); }
    HRESULT STDMETHODCALLTYPE MakeWindowAssociation(HWND h, UINT f) override { return m_f2->MakeWindowAssociation(h, f); }
    HRESULT STDMETHODCALLTYPE GetWindowAssociation(HWND *h) override { return m_f2->GetWindowAssociation(h); }
    HRESULT STDMETHODCALLTYPE CreateSoftwareAdapter(HMODULE m, IDXGIAdapter **a) override { return m_f2->CreateSoftwareAdapter(m, a); }
    HRESULT STDMETHODCALLTYPE EnumAdapters1(UINT i, IDXGIAdapter1 **a) override { return m_f2->EnumAdapters1(i, a); }
    BOOL STDMETHODCALLTYPE IsCurrent() override { return m_f2->IsCurrent(); }
    BOOL STDMETHODCALLTYPE IsWindowedStereoEnabled() override { return m_f2->IsWindowedStereoEnabled(); }
    HRESULT STDMETHODCALLTYPE RegisterStereoStatusWindow(HWND h, UINT m, DWORD *c) override { return m_f2->RegisterStereoStatusWindow(h, m, c); }
    HRESULT STDMETHODCALLTYPE RegisterStereoStatusEvent(HANDLE e, DWORD *c) override { return m_f2->RegisterStereoStatusEvent(e, c); }
    void STDMETHODCALLTYPE UnregisterStereoStatus(DWORD c) override { m_f2->UnregisterStereoStatus(c); }
    HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusWindow(HWND h, UINT m, DWORD *c) override { return m_f2->RegisterOcclusionStatusWindow(h, m, c); }
    HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusEvent(HANDLE e, DWORD *c) override { return m_f2->RegisterOcclusionStatusEvent(e, c); }
    void STDMETHODCALLTYPE UnregisterOcclusionStatus(DWORD c) override { m_f2->UnregisterOcclusionStatus(c); }

    HRESULT STDMETHODCALLTYPE CreateSwapChain(IUnknown *pDevice, DXGI_SWAP_CHAIN_DESC *pDesc, IDXGISwapChain **ppSwapChain) override
    {
        return m_f2->CreateSwapChain(pDevice, pDesc, ppSwapChain);
    }

    HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd(
        IUnknown *pDevice, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc,
        IDXGIOutput *pRestrictToOutput, IDXGISwapChain1 **ppSwapChain) override
    {
        if (!pDevice || !pDesc || !ppSwapChain)
            return E_INVALIDARG;

        // 若上一次进程内代理析构因 GPU 暂时超时移交了旧翻转交换链，创建前先有界等待回收，避免占锁同 HWND。
        reap_deferred_cleanups(&g_state, 500u);

        ID3D12CommandQueue *cmd_queue = nullptr;
        if (FAILED(pDevice->QueryInterface(IID_PPV_ARGS(&cmd_queue))) || !cmd_queue)
            return m_f2->CreateSwapChainForHwnd(pDevice, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput, ppSwapChain);

        // 为真实交换链创建独立 DIRECT Present 队列（三队列彻底解耦）：
        // AMD/Intel 使用 HIGH 优先级；NVIDIA WDDM 使用 NORMAL 与游戏渲染同优先级并发，避免跨优先级上下文抢占。
        ID3D12CommandQueue *present_queue = nullptr;
        ID3D12Device *q_dev = nullptr;
        if (SUCCEEDED(cmd_queue->GetDevice(IID_PPV_ARGS(&q_dev))) && q_dev)
        {
            const bool is_nvidia = (g_state.gpu_vendor_id.load(std::memory_order_acquire) == 0x10DEu);
            D3D12_COMMAND_QUEUE_DESC pqd {};
            pqd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            pqd.Priority = is_nvidia ? D3D12_COMMAND_QUEUE_PRIORITY_NORMAL
                                     : D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
            if (FAILED(q_dev->CreateCommandQueue(&pqd, IID_PPV_ARGS(&present_queue))) && !is_nvidia)
            {
                pqd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
                (void)q_dev->CreateCommandQueue(&pqd, IID_PPV_ARGS(&present_queue));
            }
            q_dev->Release();
        }

        const bool used_private_present_q = (present_queue != nullptr);
        IUnknown *sc_owner_queue = present_queue ? static_cast<IUnknown *>(present_queue) : pDevice;
        DXGI_SWAP_CHAIN_DESC1 real_desc = *pDesc;
        const std::uint32_t virtual_bufs = std::clamp<std::uint32_t>(pDesc->BufferCount, 2u, kMaxVirtualBuffers);
        real_desc.BufferCount = std::max<UINT>(real_desc.BufferCount, 3u);
        const bool allow_tearing = (pDesc->Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;

        IDXGISwapChain1 *real_sc1 = nullptr;
        HRESULT hr = m_f2->CreateSwapChainForHwnd(sc_owner_queue, hWnd, &real_desc, pFullscreenDesc, pRestrictToOutput, &real_sc1);
        bool sc_bound_to_private_q = used_private_present_q;
        if (FAILED(hr) && present_queue)
        {
            present_queue->Release();
            present_queue = nullptr;
            sc_bound_to_private_q = false;
            hr = m_f2->CreateSwapChainForHwnd(pDevice, hWnd, &real_desc, pFullscreenDesc, pRestrictToOutput, &real_sc1);
        }
        if (FAILED(hr) || !real_sc1)
        {
            if (present_queue)
                present_queue->Release();
            cmd_queue->Release();
            return hr;
        }

        // 代理初始化失败时的安全回退：绝不把绑定在私有 present_queue 的交换链直接交还调用方。
        auto fallback_to_caller_queue = [&]() -> HRESULT
        {
            if (sc_bound_to_private_q)
            {
                real_sc1->Release();
                real_sc1 = nullptr;
                return m_f2->CreateSwapChainForHwnd(pDevice, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput, ppSwapChain);
            }
            *ppSwapChain = real_sc1;
            return S_OK;
        };

        IDXGISwapChain3 *real_sc3 = nullptr;
        if (FAILED(real_sc1->QueryInterface(IID_PPV_ARGS(&real_sc3))) || !real_sc3)
        {
            if (present_queue)
                present_queue->Release();
            cmd_queue->Release();
            return fallback_to_caller_queue();
        }

        auto *proxy = new (std::nothrow) XeFgSwapChainProxy(
            &g_state, real_sc3, cmd_queue, present_queue, virtual_bufs, allow_tearing);
        real_sc3->Release();
        if (present_queue)
            present_queue->Release();
        cmd_queue->Release();
        if (!proxy)
        {
            real_sc1->Release();
            return E_OUTOFMEMORY;
        }

        if (!proxy->InitializeResources())
        {
            proxy->Release();
            return fallback_to_caller_queue();
        }

        {
            std::lock_guard<std::mutex> lk(g_proxy_mtx);
            g_proxy_to_native[static_cast<IDXGISwapChain4 *>(proxy)] = real_sc1;
        }
        real_sc1->Release(); // proxy 持有 real_sc3 引用
        *ppSwapChain = static_cast<IDXGISwapChain1 *>(proxy);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE CreateSwapChainForCoreWindow(IUnknown *d, IUnknown *w, const DXGI_SWAP_CHAIN_DESC1 *desc, IDXGIOutput *o, IDXGISwapChain1 **sc) override { return m_f2->CreateSwapChainForCoreWindow(d, w, desc, o, sc); }
    HRESULT STDMETHODCALLTYPE GetSharedResourceAdapterLuid(HANDLE h, LUID *l) override { return m_f2->GetSharedResourceAdapterLuid(h, l); }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForComposition(IUnknown *d, const DXGI_SWAP_CHAIN_DESC1 *desc, IDXGIOutput *o, IDXGISwapChain1 **sc) override { return m_f2->CreateSwapChainForComposition(d, desc, o, sc); }
    UINT STDMETHODCALLTYPE GetCreationFlags() override { return m_f3 ? m_f3->GetCreationFlags() : 0u; }
    HRESULT STDMETHODCALLTYPE EnumAdapterByLuid(LUID l, REFIID r, void **p) override { return m_f4 ? m_f4->EnumAdapterByLuid(l, r, p) : E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE EnumWarpAdapter(REFIID r, void **p) override { return m_f4 ? m_f4->EnumWarpAdapter(r, p) : E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE CheckFeatureSupport(DXGI_FEATURE f, void *d, UINT s) override { return m_f5 ? m_f5->CheckFeatureSupport(f, d, s) : E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE EnumAdapterByGpuPreference(UINT a, DXGI_GPU_PREFERENCE p, REFIID r, void **o) override { return m_f6 ? m_f6->EnumAdapterByGpuPreference(a, p, r, o) : E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE RegisterAdaptersChangedEvent(HANDLE e, DWORD *c) override { return m_f7 ? m_f7->RegisterAdaptersChangedEvent(e, c) : E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE UnregisterAdaptersChangedEvent(DWORD c) override { return m_f7 ? m_f7->UnregisterAdaptersChangedEvent(c) : E_NOINTERFACE; }

private:
    std::atomic<ULONG> m_ref { 1 };
    IDXGIFactory2 *m_f2 = nullptr;
    IDXGIFactory3 *m_f3 = nullptr;
    IDXGIFactory4 *m_f4 = nullptr;
    IDXGIFactory5 *m_f5 = nullptr;
    IDXGIFactory6 *m_f6 = nullptr;
    IDXGIFactory7 *m_f7 = nullptr;
};

// ============================================================================
// Feature Functions (DLSS-G / Reflex / PCL)
// ============================================================================
sl::Result impl_dlssg_set_options(const sl::ViewportHandle &, const sl::DLSSGOptions &options)
{
    bool changed = false;
    sl::DLSSGMode new_mode = sl::DLSSGMode::eOff;
    std::uint32_t new_n = 1u;
    float new_dyn_fps = 0.0f;
    {
        std::lock_guard<std::mutex> lk(g_state.state_mtx);
        const auto prev_mode = g_state.dlssg_opts.mode;
        const auto prev_n = g_state.dlssg_opts.num_frames_to_generate;
        const std::uint32_t clamped_n = std::clamp<std::uint32_t>(options.numFramesToGenerate, 1u, kMaxGeneratedFrames);
        const float dyn_fps = (options.structVersion >= sl::kStructVersion5) ? options.dynamicTargetFrameRate : 0.0f;

        g_state.dlssg_opts.mode = options.mode;
        g_state.dlssg_opts.num_frames_to_generate = clamped_n;
        g_state.dlssg_opts.flags = options.flags;
        g_state.dlssg_opts.on_error_callback = options.onErrorCallback;
        g_state.dlssg_opts.dynamic_target_fps = dyn_fps;

        changed = (prev_mode != g_state.dlssg_opts.mode || prev_n != g_state.dlssg_opts.num_frames_to_generate);
        new_mode = g_state.dlssg_opts.mode;
        new_n = g_state.dlssg_opts.num_frames_to_generate;
        new_dyn_fps = g_state.dlssg_opts.dynamic_target_fps;
    }
    if (changed)
    {
        xefg_logf(g_state.log_fn, 3, "xefg set_options mode=%u num_gen=%u (%ux) dyn_target=%.1f",
                  static_cast<unsigned>(new_mode),
                  new_n,
                  new_n + 1u,
                  new_dyn_fps);
    }
    return sl::Result::eOk;
}

sl::Result impl_dlssg_get_state(const sl::ViewportHandle &, sl::DLSSGState &state, const sl::DLSSGOptions *)
{
    struct ScopedGetStateInFlight
    {
        std::atomic<std::uint32_t> &counter;
        explicit ScopedGetStateInFlight(std::atomic<std::uint32_t> &c) noexcept : counter(c)
        {
            counter.fetch_add(1u, std::memory_order_seq_cst);
        }
        ~ScopedGetStateInFlight()
        {
            counter.fetch_sub(1u, std::memory_order_seq_cst);
        }
    } in_flight_guard { g_state.get_state_in_flight };

    if (g_state.shutting_down.load(std::memory_order_seq_cst))
        return sl::Result::eErrorNotInitialized;

    state.estimatedVRAMUsageInBytes = 256ull * 1024ull * 1024ull;
    state.status = sl::DLSSGStatus::eOk;
    state.minWidthOrHeight = 64u;
    state.numFramesActuallyPresented = std::clamp<std::uint32_t>(
        g_state.active_multiplier.load(std::memory_order_relaxed), 1u, kMaxGeneratedFrames + 1u);

    if (state.structVersion >= sl::kStructVersion2)
    {
        state.numFramesToGenerateMax = kMaxGeneratedFrames;
        // 报告 eFalse 使 NgxDlssG 在帧生成激活期间按约定钳制 sync_interval=0，
        // 避免生成帧 Present(0) 与末拍 Present(1) 混用造成 VSync 节拍错乱。
        state.bIsVsyncSupportAvailable = sl::Boolean::eFalse;
        {
            std::lock_guard<std::mutex> lk(g_state.state_mtx);
            state.inputsProcessingCompletionFence =
                g_state.inputs_completion_fence.load(std::memory_order_acquire);
            state.lastPresentInputsProcessingCompletionFenceValue =
                g_state.last_inputs_fence_value.load(std::memory_order_acquire);
        }
    }
    if (state.structVersion >= sl::kStructVersion4)
    {
        state.bIsDynamicMFGSupported = sl::Boolean::eTrue;
    }
    return sl::Result::eOk;
}

sl::Result impl_reflex_set_options(const sl::ReflexOptions &options)
{
    const bool en = (options.mode != sl::ReflexMode::eOff);
    const bool boost = (options.mode == sl::ReflexMode::eLowLatencyWithBoost);
    const bool use_markers = options.useMarkersToOptimize;

    const bool prev_en = g_state.reflex_enabled.exchange(en, std::memory_order_acq_rel);
    g_state.reflex_boost.store(boost, std::memory_order_relaxed);
    g_state.reflex_use_markers.store(use_markers, std::memory_order_relaxed);
    const std::uint32_t prev_lim = g_state.reflex_frame_limit_us.exchange(options.frameLimitUs, std::memory_order_relaxed);

    const bool cfg_ll_on = g_state.cfg_low_latency_enabled.load(std::memory_order_acquire);
    if (g_state.nv_reflex.is_active())
    {
        g_state.nv_reflex.set_sleep_mode(en && cfg_ll_on, boost, options.frameLimitUs, use_markers);
    }
    else if (g_state.antilag2.is_active() && (en != prev_en || options.frameLimitUs != prev_lim))
    {
        std::uint32_t max_fps = g_state.cfg_antilag2_max_fps.load(std::memory_order_relaxed);
        if (options.frameLimitUs > 0u)
        {
            const std::uint32_t cap = 1000000u / options.frameLimitUs;
            if (cap > 0u)
                max_fps = cap;
        }
        g_state.antilag2.update(en && cfg_ll_on, max_fps);
    }
    return sl::Result::eOk;
}

sl::Result impl_reflex_sleep(const sl::FrameToken &)
{
    const bool en = g_state.reflex_enabled.load(std::memory_order_acquire) &&
                    g_state.cfg_low_latency_enabled.load(std::memory_order_acquire);
    const std::uint32_t lim_us = g_state.reflex_frame_limit_us.load(std::memory_order_relaxed);

    if (g_state.nv_reflex.is_active())
    {
        g_state.nv_reflex.sleep();
        // 2026-12-30（低帧率预排队）：仅在 4× 原生 Reflex 路径领取交换链的等待目标。
        // 此处已离开代理 Present 的资源锁，持临时引用等待，禁止持有 state_mtx 等待。
        if (en && g_state.nv_reflex.is_active() &&
            g_state.active_multiplier.load(std::memory_order_acquire) == 4u &&
            !g_state.shutting_down.load(std::memory_order_acquire) &&
            !g_state.process_detaching.load(std::memory_order_acquire))
        {
            XeFgSwapChainProxy *sc = nullptr;
            {
                std::lock_guard<std::mutex> lk(g_state.state_mtx);
                if (!g_state.shutting_down.load(std::memory_order_acquire) &&
                    !g_state.process_detaching.load(std::memory_order_acquire) &&
                    g_state.active_swapchain && g_state.active_swapchain->TryAddRef())
                    sc = g_state.active_swapchain;
            }
            if (sc)
            {
                sc->WaitForFirstGenerated();
                sc->Release();
            }
        }
    }
    else if (g_state.antilag2.is_active())
    {
        std::uint32_t max_fps = g_state.cfg_antilag2_max_fps.load(std::memory_order_relaxed);
        if (lim_us > 0u)
        {
            const std::uint32_t cap = 1000000u / lim_us;
            if (cap > 0u)
                max_fps = cap;
        }
        g_state.antilag2.update(en, max_fps);
    }
    else if (!g_state.shutting_down.load(std::memory_order_acquire) &&
             !g_state.process_detaching.load(std::memory_order_acquire))
    {
        // 无原生驱动低延迟（如 AMD 跳过 Anti-Lag 2）时走帧首纯软件低延迟（方案 2）与/或软件限帧（方案 4）。
        // 即使模式为 Off 也记录采样放行时间戳，供 fg=debug 延迟遥测做开/关 A/B 对照。
        const bool cfg_ll_en = g_state.cfg_low_latency_enabled.load(std::memory_order_acquire);
        const bool cfg_sll_en = g_state.cfg_soft_low_latency_enabled.load(std::memory_order_acquire);
        const std::uint32_t max_fps = resolve_effective_soft_cap_fps(
            g_state.cfg_antilag2_max_fps.load(std::memory_order_relaxed),
            lim_us);
        const SoftLlMode mode = decide_soft_ll_mode(false, cfg_ll_en, cfg_sll_en, max_fps);
        XeFgSwapChainProxy *sc = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_state.state_mtx);
            if (!g_state.shutting_down.load(std::memory_order_acquire) &&
                !g_state.process_detaching.load(std::memory_order_acquire) &&
                g_state.active_swapchain && g_state.active_swapchain->TryAddRef())
                sc = g_state.active_swapchain;
        }
        if (sc)
        {
            sc->WaitSoftLowLatency(mode, max_fps);
            sc->Release();
        }
    }
    return sl::Result::eOk;
}

std::uint32_t get_pcl_ping_window_message() noexcept
{
    static const std::uint32_t s_msg =
        static_cast<std::uint32_t>(RegisterWindowMessageW(L"PC_Latency_Ping"));
    return s_msg;
}

sl::Result impl_reflex_get_state(sl::ReflexState &state)
{
    state.lowLatencyAvailable = g_state.nv_reflex.is_active() || g_state.antilag2.is_active();
    state.latencyReportAvailable = false;
    state.statsWindowMessage = g_state.nv_reflex.is_active() ? get_pcl_ping_window_message() : 0u;
    state.flashIndicatorDriverControlled = false;
    return sl::Result::eOk;
}

sl::Result impl_pcl_set_marker(sl::PCLMarker marker, const sl::FrameToken &frame)
{
    if (g_state.nv_reflex.is_active())
    {
        g_state.nv_reflex.set_latency_marker(
            static_cast<std::uint64_t>(static_cast<std::uint32_t>(frame)),
            static_cast<std::uint32_t>(marker));
    }
    return sl::Result::eOk;
}

sl::Result impl_pcl_set_options(const sl::PCLOptions &) { return sl::Result::eOk; }
sl::Result impl_pcl_get_state(sl::PCLState &state)
{
    state.statsWindowMessage = g_state.nv_reflex.is_active() ? get_pcl_ping_window_message() : 0u;
    return sl::Result::eOk;
}

bool refresh_needs_hudless(const Config &cfg) noexcept
{
    // 缓冲区 64 字节对齐上游 dlssg-to-xefg Settings::Variable(char value[64])。
    char ui_buf[64] {};
    const DWORD ui_len = GetEnvironmentVariableA(
        "DLSSG_TO_XEFG_UI_INTERPOLATION", ui_buf, static_cast<DWORD>(sizeof(ui_buf)));
    const char *ui_env = (ui_len > 0u && ui_len < sizeof(ui_buf)) ? ui_buf : nullptr;

    const bool needed = should_capture_hudless_for_xefg(cfg.clean_ui, cfg.sharp, ui_env);
    g_state.cfg_needs_hudless.store(needed, std::memory_order_release);
    return needed;
}

} // namespace

// ============================================================================
// Public API
// ============================================================================
void set_config(const Config &cfg)
{
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        g_state.config = cfg;
    }
    g_state.cfg_low_latency_enabled.store(cfg.low_latency_enabled, std::memory_order_release);
    g_state.cfg_soft_low_latency_enabled.store(cfg.soft_low_latency, std::memory_order_release);
    g_state.cfg_antilag2_max_fps.store(cfg.antilag2_max_fps, std::memory_order_release);
    (void)refresh_needs_hudless(cfg);
}

Config get_config()
{
    std::lock_guard<std::mutex> lk(g_cfg_mtx);
    return g_state.config;
}

void set_log_callback(LogFn fn) noexcept
{
    g_state.log_fn.store(fn, std::memory_order_release);
}

void set_antilag2_max_fps(std::uint32_t max_fps) noexcept
{
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        g_state.config.antilag2_max_fps = max_fps;
    }
    const std::uint32_t prev = g_state.cfg_antilag2_max_fps.exchange(max_fps, std::memory_order_acq_rel);
    // 仅更新缓存值，由下一帧渲染线程 impl_reflex_sleep 统一下发，避免在 OSD 线程触发驱动 Sleep。
    g_state.antilag2.set_max_fps(max_fps);
    if (prev != max_fps && !g_state.nv_reflex.is_active() && !g_state.antilag2.is_active())
    {
        xefg_logf(g_state.log_fn, 3, "xefg soft_ll max_fps=%u", max_fps);
    }
}

void set_soft_low_latency(bool enabled) noexcept
{
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        g_state.config.soft_low_latency = enabled;
    }
    const bool prev = g_state.cfg_soft_low_latency_enabled.exchange(enabled, std::memory_order_acq_rel);
    if (prev != enabled)
    {
        xefg_logf(g_state.log_fn, 3, "xefg soft_ll live_toggle enabled=%d", enabled ? 1 : 0);
    }
}

void set_low_latency_boost(bool boost) noexcept
{
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        g_state.config.low_latency_boost = boost;
    }
    g_state.reflex_boost.store(boost, std::memory_order_relaxed);
    if (g_state.nv_reflex.is_active())
    {
        const bool en = g_state.cfg_low_latency_enabled.load(std::memory_order_acquire) &&
                        g_state.reflex_enabled.load(std::memory_order_acquire);
        const std::uint32_t lim = g_state.reflex_frame_limit_us.load(std::memory_order_relaxed);
        const bool mk = g_state.reflex_use_markers.load(std::memory_order_relaxed);
        g_state.nv_reflex.set_sleep_mode(en, boost, lim, mk);
    }
}

void sleep_soft_cap_if_active() noexcept
{
    if (g_state.shutting_down.load(std::memory_order_acquire) ||
        g_state.process_detaching.load(std::memory_order_acquire) ||
        g_state.nv_reflex.is_active() ||
        g_state.antilag2.is_active())
        return;
    const std::uint32_t max_fps = resolve_effective_soft_cap_fps(
        g_state.cfg_antilag2_max_fps.load(std::memory_order_relaxed),
        g_state.reflex_frame_limit_us.load(std::memory_order_relaxed));
    if (max_fps == 0u)
        return;
    XeFgSwapChainProxy *sc = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_state.state_mtx);
        if (!g_state.shutting_down.load(std::memory_order_acquire) &&
            !g_state.process_detaching.load(std::memory_order_acquire) &&
            g_state.active_swapchain && g_state.active_swapchain->TryAddRef())
            sc = g_state.active_swapchain;
    }
    if (sc)
    {
        sc->WaitSoftLowLatency(SoftLlMode::CapOnly, max_fps);
        sc->Release();
    }
}

void mark_process_exiting() noexcept
{
    g_state.process_exiting.store(true, std::memory_order_release);
}

void detach_on_process_exit() noexcept
{
    // Loader-Lock 安全：进程卸载阶段只置位原子退出标志，绝不持锁、阻塞或释放 COM/DLL。
    g_state.process_detaching.store(true, std::memory_order_release);
    g_state.process_exiting.store(true, std::memory_order_release);
    g_state.shutting_down.store(true, std::memory_order_release);
    g_state.log_fn.store(nullptr, std::memory_order_release);
    g_state.antilag2.detach_on_process_exit();
    g_state.nv_reflex.detach_on_process_exit();
}

bool check_runtime_files(std::wstring &out_dll_dir, std::wstring &out_xess_path)
{
    out_dll_dir.clear();
    out_xess_path.clear();

    std::wstring bridge_dir;
    if (!get_bridge_module_dir(bridge_dir))
        return false;

    std::wstring payload_dir;
    const std::size_t slash = bridge_dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos)
        payload_dir = bridge_dir.substr(0, slash);

    std::vector<std::wstring> dir_cands;
    {
        Config cfg = get_config();
        if (!cfg.dll_dir.empty())
            // 将相对 XeFgDllDir 解析为绝对路径，避免 LoadLibraryExW(LOAD_WITH_ALTERED_SEARCH_PATH) UB。
            dir_cands.push_back(canonicalize_dir_w(cfg.dll_dir, bridge_dir));
    }
    dir_cands.push_back(bridge_dir + L"\\XeFG");
    dir_cands.push_back(bridge_dir + L"\\Streamline");
    dir_cands.push_back(bridge_dir);

    for (std::wstring cand : dir_cands)
    {
        while (cand.size() > 3u && (cand.back() == L'\\' || cand.back() == L'/'))
            cand.pop_back();
        if (cand.empty())
            continue;
        if (!file_exists_w(cand + L"\\dlssg_to_xefg_intel_is_better.dll"))
            continue;

        // 找到 dlssg_to_xefg 后，优先同目录 libxess_fg.dll，其次自动复用 payload\OptiScaler\libxess_fg.dll
        std::wstring xess = cand + L"\\libxess_fg.dll";
        if (!file_exists_w(xess) && !payload_dir.empty())
        {
            const std::wstring opti_xess = payload_dir + L"\\OptiScaler\\libxess_fg.dll";
            if (file_exists_w(opti_xess))
                xess = opti_xess;
        }
        if (!file_exists_w(xess))
            continue;

        out_dll_dir = cand;
        out_xess_path = xess;
        return true;
    }
    return false;
}

std::string active_mode_label()
{
    std::lock_guard<std::mutex> lk(g_cfg_mtx);
    return g_state.gpu.mode_label;
}

int active_low_latency_kind() noexcept
{
    if (g_state.nv_reflex.is_active())
        return 2;
    if (g_state.antilag2.is_active())
        return 1;
    const std::uint32_t eff_cap = resolve_effective_soft_cap_fps(
        g_state.cfg_antilag2_max_fps.load(std::memory_order_relaxed),
        g_state.reflex_frame_limit_us.load(std::memory_order_relaxed));
    // 方案 2（JIT 背压转移）仅在 XeFG 实际插帧激活时运行；1x 关闭 FG 时仅保留方案 4 软件限帧。
    const bool jit_running =
        g_state.fg_active.load(std::memory_order_relaxed) &&
        g_state.cfg_soft_low_latency_enabled.load(std::memory_order_acquire);
    const SoftLlMode mode = decide_soft_ll_mode(
        false,
        g_state.cfg_low_latency_enabled.load(std::memory_order_acquire),
        jit_running,
        eff_cap);
    if (mode == SoftLlMode::JitOnly || mode == SoftLlMode::JitAndCap)
        return 3;
    if (mode == SoftLlMode::CapOnly)
        return 4;
    return 0;
}

bool is_reflex_boost_active() noexcept
{
    return g_state.nv_reflex.is_active() && g_state.nv_reflex.is_boost();
}

bool is_swapchain_active() noexcept
{
    return g_state.live_proxy_count.load(std::memory_order_acquire) > 0u;
}

bool needs_hudless() noexcept
{
    return g_state.cfg_needs_hudless.load(std::memory_order_acquire);
}

// ============================================================================
// 进程内 11 Streamline Core 接口实现
// ============================================================================
sl::Result sl_init(const sl::Preferences &, std::uint64_t sdk_version)
{
    std::lock_guard<std::mutex> llk(g_lifecycle_mtx);
    g_state.process_detaching.store(false, std::memory_order_release);
    g_state.process_exiting.store(false, std::memory_order_release);
    g_state.shutting_down.store(false, std::memory_order_release);
    g_state.unregister_proxy_fn = &unregister_proxy;
    Config cfg = get_config();
    const bool hudless_needed = refresh_needs_hudless(cfg);
    xefg_logf(g_state.log_fn, 3,
              "xefg native sl_init sdk=0x%llX backend=%s model=\"%s\" async=%d clean_ui=%d sharp=%d hudless_capture=%d",
              static_cast<unsigned long long>(sdk_version),
              backend_mode_to_key(cfg.backend),
              cfg.model.c_str(),
              cfg.async_compute ? 1 : 0,
              cfg.clean_ui ? 1 : 0,
              cfg.sharp ? 1 : 0,
              hudless_needed ? 1 : 0);
    return sl::Result::eOk;
}

sl::Result sl_shutdown()
{
    if (g_state.process_detaching.load(std::memory_order_acquire))
    {
        g_state.shutting_down.store(true, std::memory_order_release);
        g_state.ngx_ready.store(false, std::memory_order_release);
        return sl::Result::eOk;
    }

    std::lock_guard<std::mutex> llk(g_lifecycle_mtx);
    g_state.shutting_down.store(true, std::memory_order_release);
    g_state.ngx_ready.store(false, std::memory_order_release);
    XeFgSwapChainProxy *sc = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_state.state_mtx);
        if (g_state.active_swapchain && g_state.active_swapchain->TryAddRef())
            sc = g_state.active_swapchain;
        g_state.active_swapchain = nullptr;
        g_state.current_inputs.has_constants = false;
        g_state.current_inputs.constants = {};
        g_state.dlssg_opts = {};
    }
    bool all_stopped = true;
    ULONG rem_refs = 0u;
    if (sc)
    {
        all_stopped = sc->ShutdownAndDrain();
        sc->ReleaseNgxResources();
        rem_refs = sc->Release();
    }

    // 仅当存在除本线程宿主外仍在析构中的其他代理时才等待（最多 500ms）；
    // 若仅有宿主 D3D12SwapChainProxy 仍持有当前代理（rem_refs > 0 && live_proxy_count <= 1），跳过无意义自等。
    const std::uint32_t expected_host_held = (rem_refs > 0u) ? 1u : 0u;
    if (g_state.live_proxy_count.load(std::memory_order_acquire) > expected_host_held)
        wait_proxies_destroyed_bounded(500u);
    // 先读 live_proxy_count 再读 deferred_count，与析构侧 deferred_count++ -> live_proxy_count-- 形成 acquire-release 配对，消除 TOCTOU。
    const bool no_live_proxies = (g_state.live_proxy_count.load(std::memory_order_acquire) == 0u);
    reap_deferred_cleanups(&g_state, 500u);
    const bool no_deferred = !has_deferred_cleanups(&g_state);
    const bool safe_to_shutdown_ngx = all_stopped && no_deferred;
    const bool safe_to_unload = safe_to_shutdown_ngx && no_live_proxies;

    if (safe_to_shutdown_ngx)
    {
        shutdown_ngx_and_low_latency();
        reset_ngx_api_handles(safe_to_unload);
        if (g_state.device)
        {
            g_state.device->Release();
            g_state.device = nullptr;
        }
    }
    else
    {
        xefg_logf(g_state.log_fn, 2, "xefg sl_shutdown drain incomplete (deferred=%d); skipping unsafe NGX Shutdown1",
                  no_deferred ? 0 : 1);
        g_state.ngx_ready.store(false, std::memory_order_release);
        g_state.antilag2.shutdown();
        g_state.nv_reflex.shutdown();
        const bool exiting = g_state.process_exiting.load(std::memory_order_acquire);
        if (!exiting)
        {
            // 非进程退出且排空/延迟清理未完成：保留旧代 NGX API/epoch 与 device（含已挂起上下文），
            // 供 reap_deferred_cleanups 延后完成 ReleaseFeature + Shutdown1，绝不清零函数指针导致孤儿。
            if (g_state.device)
            {
                ID3D12Device *old_dev = g_state.device;
                g_state.device = nullptr;
                const std::uint64_t old_epoch = g_state.ngx_epoch.load(std::memory_order_acquire);
                ID3D12Device *replaced_pending = nullptr;
                {
                    std::lock_guard<std::mutex> dlk(g_state.deferred_mtx);
                    replaced_pending = g_state.pending_ngx_shutdown_device;
                    g_state.pending_ngx_shutdown_device = old_dev;
                    g_state.pending_ngx_shutdown_epoch = old_epoch;
                    g_state.has_pending_ngx_shutdown.store(true, std::memory_order_release);
                }
                if (replaced_pending)
                    replaced_pending->Release();
            }
            reap_deferred_cleanups(&g_state, 0u);
            if (!has_deferred_cleanups(&g_state) &&
                g_state.live_proxy_count.load(std::memory_order_acquire) == 0u)
                reset_ngx_api_handles(true);
        }
        else
        {
            reset_ngx_api_handles(false);
            if (g_state.device)
            {
                g_state.device->Release();
                g_state.device = nullptr;
            }
        }
    }
    restore_xefg_env_vars();
    release_shared_inputs_and_fence();
    {
        std::lock_guard<std::mutex> lk(g_proxy_mtx);
        g_proxy_to_native.clear();
    }
    g_state.active_multiplier.store(1u, std::memory_order_relaxed);
    g_state.fg_active.store(false, std::memory_order_relaxed);
    xefg_logf(g_state.log_fn, 3, "xefg native sl_shutdown complete");
    return sl::Result::eOk;
}

sl::Result sl_is_feature_supported(sl::Feature feature, const sl::AdapterInfo &)
{
    if (feature == sl::kFeatureDLSS_G || feature == sl::kFeatureReflex || feature == sl::kFeaturePCL)
        return sl::Result::eOk;
    return sl::Result::eErrorFeatureMissing;
}

sl::Result sl_get_feature_function(sl::Feature feature, const char *function_name, void *&function)
{
    function = nullptr;
    if (!function_name)
        return sl::Result::eErrorInvalidParameter;
    if (feature == sl::kFeatureDLSS_G)
    {
        if (std::strcmp(function_name, "slDLSSGSetOptions") == 0) { function = reinterpret_cast<void *>(&impl_dlssg_set_options); return sl::Result::eOk; }
        if (std::strcmp(function_name, "slDLSSGGetState") == 0)   { function = reinterpret_cast<void *>(&impl_dlssg_get_state); return sl::Result::eOk; }
    }
    else if (feature == sl::kFeatureReflex)
    {
        if (std::strcmp(function_name, "slReflexSetOptions") == 0) { function = reinterpret_cast<void *>(&impl_reflex_set_options); return sl::Result::eOk; }
        if (std::strcmp(function_name, "slReflexSleep") == 0)      { function = reinterpret_cast<void *>(&impl_reflex_sleep); return sl::Result::eOk; }
        if (std::strcmp(function_name, "slReflexGetState") == 0)   { function = reinterpret_cast<void *>(&impl_reflex_get_state); return sl::Result::eOk; }
    }
    else if (feature == sl::kFeaturePCL)
    {
        if (std::strcmp(function_name, "slPCLSetMarker") == 0)  { function = reinterpret_cast<void *>(&impl_pcl_set_marker); return sl::Result::eOk; }
        if (std::strcmp(function_name, "slPCLSetOptions") == 0) { function = reinterpret_cast<void *>(&impl_pcl_set_options); return sl::Result::eOk; }
        if (std::strcmp(function_name, "slPCLGetState") == 0)   { function = reinterpret_cast<void *>(&impl_pcl_get_state); return sl::Result::eOk; }
    }
    return sl::Result::eErrorFeatureNotSupported;
}

sl::Result sl_set_d3d_device(void *d3d_device)
{
    if (!d3d_device)
        return sl::Result::eErrorInvalidParameter;
    ID3D12Device *dev = nullptr;
    if (FAILED(reinterpret_cast<IUnknown *>(d3d_device)->QueryInterface(IID_PPV_ARGS(&dev))) || !dev)
        return sl::Result::eErrorDeviceNotCreated;

    std::lock_guard<std::mutex> llk(g_lifecycle_mtx);
    if (g_state.shutting_down.load(std::memory_order_acquire))
    {
        dev->Release();
        return sl::Result::eErrorNotInitialized;
    }

    if (g_state.device && g_state.device != dev)
    {
        // 设备重建：先关闭 ngx_ready 门控并摘除 active_swapchain 阻断并发 PresentImpl 重建 feature，
        // 再停旧交换链并等待旧代延迟回收完成；若旧代在 2000ms 内仍未就绪，保留旧代 NGX 上下文与 epoch
        // 交由 reap_deferred_cleanups 延后收尾，绝不在未清理完的旧代上重置 API 或孤儿旧句柄。
        g_state.ngx_ready.store(false, std::memory_order_release);
        XeFgSwapChainProxy *sc = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_state.state_mtx);
            if (g_state.active_swapchain && g_state.active_swapchain->TryAddRef())
                sc = g_state.active_swapchain;
            g_state.active_swapchain = nullptr;
        }
        bool all_stopped = true;
        if (sc)
        {
            all_stopped = sc->ShutdownAndDrain();
            sc->ReleaseNgxResources();
            sc->Release();
        }
        wait_proxies_destroyed_bounded(200u);
        const bool no_live_proxies = (g_state.live_proxy_count.load(std::memory_order_acquire) == 0u);
        reap_deferred_cleanups(&g_state, 2000u);
        const bool no_deferred = !has_deferred_cleanups(&g_state);
        const bool safe_to_unload = all_stopped && no_deferred && no_live_proxies;
        if (all_stopped && no_deferred)
        {
            shutdown_ngx_and_low_latency();
            reset_ngx_api_handles(safe_to_unload);
            release_shared_inputs_and_fence();
            g_state.device->Release();
            g_state.device = nullptr;
        }
        else
        {
            g_state.antilag2.shutdown();
            g_state.nv_reflex.shutdown();
            release_shared_inputs_and_fence();
            ID3D12Device *old_dev = g_state.device;
            g_state.device = nullptr;
            const std::uint64_t old_epoch = g_state.ngx_epoch.load(std::memory_order_acquire);
            ID3D12Device *replaced_pending = nullptr;
            {
                std::lock_guard<std::mutex> dlk(g_state.deferred_mtx);
                replaced_pending = g_state.pending_ngx_shutdown_device;
                g_state.pending_ngx_shutdown_device = old_dev;
                g_state.pending_ngx_shutdown_epoch = old_epoch;
                g_state.has_pending_ngx_shutdown.store(old_dev != nullptr, std::memory_order_release);
            }
            if (replaced_pending)
                replaced_pending->Release();
            // 立即再触发一次零等待收尾，防止最后一个旧延迟项恰好在挂入前瞬间完成而无人唤醒。
            reap_deferred_cleanups(&g_state, 0u);
            if (has_deferred_cleanups(&g_state) ||
                g_state.live_proxy_count.load(std::memory_order_acquire) > 0u)
            {
                xefg_logf(g_state.log_fn, 2,
                          "xefg sl_set_d3d_device old-gen cleanup still pending; deferring old NGX shutdown and declining rebuild");
                dev->Release();
                return sl::Result::eErrorNGXFailed;
            }
            reset_ngx_api_handles(true);
        }
    }
    else if (!g_state.device && has_deferred_cleanups(&g_state))
    {
        // 上一次设备重建遗留了旧代清理上下文：必须等旧代清理彻底完成（含旧代 Shutdown1）后才能初始化新设备。
        reap_deferred_cleanups(&g_state, 2000u);
        if (has_deferred_cleanups(&g_state) ||
            g_state.live_proxy_count.load(std::memory_order_acquire) > 0u)
        {
            xefg_logf(g_state.log_fn, 2,
                      "xefg sl_set_d3d_device previous old-gen cleanup still pending; declining rebuild");
            dev->Release();
            return sl::Result::eErrorNGXFailed;
        }
        reset_ngx_api_handles(true);
    }
    if (!g_state.device)
        g_state.device = dev;
    else
        dev->Release();

    if (!init_xefg_ngx(g_state.device))
    {
        if (g_state.device)
        {
            g_state.device->Release();
            g_state.device = nullptr;
        }
        return sl::Result::eErrorNGXFailed;
    }
    return sl::Result::eOk;
}

sl::Result sl_upgrade_interface(void **base_interface)
{
    if (!base_interface || !*base_interface)
        return sl::Result::eErrorInvalidParameter;
    IUnknown *unk = reinterpret_cast<IUnknown *>(*base_interface);
    IDXGIFactory2 *f2 = nullptr;
    if (SUCCEEDED(unk->QueryInterface(IID_PPV_ARGS(&f2))) && f2)
    {
        auto *proxy = new (std::nothrow) XeFgFactoryProxy(f2);
        f2->Release();
        if (!proxy)
            return sl::Result::eErrorInvalidState;
        {
            std::lock_guard<std::mutex> lk(g_proxy_mtx);
            g_proxy_to_native[static_cast<IDXGIFactory7 *>(proxy)] = *base_interface;
        }
        *base_interface = static_cast<IDXGIFactory2 *>(proxy);
        return sl::Result::eOk;
    }
    return sl::Result::eOk;
}

sl::Result sl_get_native_interface(void *proxy_interface, void **base_interface)
{
    if (!proxy_interface || !base_interface)
        return sl::Result::eErrorInvalidParameter;
    {
        std::lock_guard<std::mutex> lk(g_proxy_mtx);
        auto it = g_proxy_to_native.find(proxy_interface);
        if (it != g_proxy_to_native.end())
        {
            *base_interface = it->second;
            reinterpret_cast<IUnknown *>(*base_interface)->AddRef();
            return sl::Result::eOk;
        }
    }
    *base_interface = proxy_interface;
    reinterpret_cast<IUnknown *>(*base_interface)->AddRef();
    return sl::Result::eOk;
}

sl::Result sl_get_new_frame_token(sl::FrameToken *&token, const std::uint32_t *frame_index)
{
    std::uint32_t idx = 0u;
    if (frame_index)
    {
        idx = *frame_index;
        g_token_counter.store(idx, std::memory_order_relaxed);
    }
    else
    {
        idx = g_token_counter.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }
    NativeFrameToken &slot = g_token_ring[idx & 15u];
    slot.value.store(idx, std::memory_order_relaxed);
    token = &slot;
    return sl::Result::eOk;
}

sl::Result sl_set_tag_for_frame(const sl::FrameToken &frame, const sl::ViewportHandle &,
                                const sl::ResourceTag *resources, std::uint32_t num_resources,
                                sl::CommandBuffer *)
{
    if (!resources || num_resources == 0u || g_state.shutting_down.load(std::memory_order_acquire))
        return sl::Result::eOk;

    const std::uint32_t frame_idx = static_cast<std::uint32_t>(frame);
    constexpr std::uint32_t kBatchCap = 16u;
    std::uint32_t cursor = 0u;
    while (cursor < num_resources)
    {
        ID3D12Resource *to_release[kBatchCap] {};
        std::uint32_t release_count = 0u;
        {
            std::lock_guard<std::mutex> lk(g_state.state_mtx);
            // 持锁后复检 shutting_down，防止与 sl_shutdown() 并发交错泄漏 1~3 个纹理引用。
            if (g_state.shutting_down.load(std::memory_order_acquire))
                return sl::Result::eOk;
            g_state.current_inputs.frame_index = frame_idx;

            while (cursor < num_resources && release_count < kBatchCap)
            {
                const sl::ResourceTag &tag = resources[cursor++];
                ID3D12Resource *res = (tag.resource && tag.resource->native)
                                          ? reinterpret_cast<ID3D12Resource *>(tag.resource->native)
                                          : nullptr;
                const std::uint32_t st = tag.resource ? tag.resource->state : D3D12_RESOURCE_STATE_COMMON;
                ID3D12Resource *old_r = nullptr;
                switch (tag.type)
                {
                case sl::kBufferTypeDepth:
                    old_r = swap_tagged_resource_locked(g_state.current_inputs.depth, res, st, tag.extent);
                    break;
                case sl::kBufferTypeMotionVectors:
                    old_r = swap_tagged_resource_locked(g_state.current_inputs.mvecs, res, st, tag.extent);
                    break;
                case sl::kBufferTypeHUDLessColor:
                    old_r = swap_tagged_resource_locked(g_state.current_inputs.hudless, res, st, tag.extent);
                    break;
                default:
                    break;
                }
                if (old_r)
                    to_release[release_count++] = old_r;
            }
        }
        for (std::uint32_t i = 0; i < release_count; ++i)
            to_release[i]->Release();
    }
    return sl::Result::eOk;
}

sl::Result sl_set_constants(const sl::Constants &values, const sl::FrameToken &frame,
                            const sl::ViewportHandle &)
{
    const std::uint32_t frame_idx = static_cast<std::uint32_t>(frame);
    CompactConstants cc {};
    cc.reset = (values.reset == sl::Boolean::eTrue);
    cc.depth_inverted = (values.depthInverted == sl::Boolean::eTrue);
    cc.camera_motion_included = (values.cameraMotionIncluded == sl::Boolean::eTrue);
    cc.mvec_jittered = (values.motionVectorsJittered == sl::Boolean::eTrue);
    cc.ortho_projection = (values.orthographicProjection == sl::Boolean::eTrue);
    cc.mvec_scale_x = values.mvecScale.x;
    cc.mvec_scale_y = values.mvecScale.y;
    cc.jitter_x = is_valid_float_const(values.jitterOffset.x) ? values.jitterOffset.x : 0.0f;
    cc.jitter_y = is_valid_float_const(values.jitterOffset.y) ? values.jitterOffset.y : 0.0f;
    cc.has_near = is_valid_float_const(values.cameraNear);
    cc.camera_near = cc.has_near ? values.cameraNear : 0.0f;
    cc.has_far = is_valid_float_const(values.cameraFar);
    cc.camera_far = cc.has_far ? values.cameraFar : 0.0f;
    cc.has_fov = is_valid_float_const(values.cameraFOV);
    cc.camera_fov = cc.has_fov ? values.cameraFOV : 0.0f;
    cc.has_aspect = is_valid_float_const(values.cameraAspectRatio);
    cc.camera_aspect = cc.has_aspect ? values.cameraAspectRatio : 0.0f;
    const bool proj_is_identity = is_identity_matrix_4x4(values.cameraViewToClip);
    cc.has_view_to_clip = is_valid_matrix_const(values.cameraViewToClip) && !proj_is_identity;
    if (cc.has_view_to_clip)
        cc.camera_view_to_clip = values.cameraViewToClip;

    const float pos[3] = { values.cameraPos.x, values.cameraPos.y, values.cameraPos.z };
    const float right[3] = { values.cameraRight.x, values.cameraRight.y, values.cameraRight.z };
    const float up[3] = { values.cameraUp.x, values.cameraUp.y, values.cameraUp.z };
    const float fwd[3] = { values.cameraFwd.x, values.cameraFwd.y, values.cameraFwd.z };
    // 当上游相机提取失败时 NgxDlssG::build_constants 保留默认单位投影阵与原点单位正交基；
    // 此回退态不应作为真实位姿下发，避免 dlssg-to-xefg GetViewMatrix() 误判相机瞬移到原点。
    const bool is_fallback_pose =
        proj_is_identity && is_default_identity_camera_pose(pos, right, up, fwd);
    if (!is_fallback_pose &&
        is_valid_vec3_const(pos, false) &&
        is_valid_vec3_const(right, true) &&
        is_valid_vec3_const(up, true) &&
        is_valid_vec3_const(fwd, true))
    {
        cc.has_camera_pose = true;
        for (int k = 0; k < 3; ++k)
        {
            cc.camera_pos[k] = pos[k];
            cc.camera_right[k] = right[k];
            cc.camera_up[k] = up[k];
            cc.camera_fwd[k] = fwd[k];
        }
    }

    std::lock_guard<std::mutex> lk(g_state.state_mtx);
    g_state.current_inputs.frame_index = frame_idx;
    g_state.current_inputs.constants = cc;
    g_state.current_inputs.has_constants = true;
    return sl::Result::eOk;
}

sl::Result sl_free_resources(sl::Feature feature, const sl::ViewportHandle &)
{
    if (g_state.process_detaching.load(std::memory_order_acquire))
        return sl::Result::eOk;
    if (feature == sl::kFeatureDLSS_G)
    {
        std::lock_guard<std::mutex> llk(g_lifecycle_mtx);
        XeFgSwapChainProxy *sc = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_state.state_mtx);
            if (g_state.active_swapchain && g_state.active_swapchain->TryAddRef())
                sc = g_state.active_swapchain;
        }
        if (sc)
        {
            sc->DrainAndStop(false);
            sc->ReleaseNgxResources();
            sc->Release();
        }
    }
    return sl::Result::eOk;
}

} // namespace xefg_native
