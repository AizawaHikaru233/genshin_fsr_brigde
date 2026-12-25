// ============================================================================
// AmdFfxDriverUpgrade.cpp — AMD 驱动内置 FSR4 帧生成 Provider 升级代理
//
// 2026-12-25：参考 AizawaHikaru233/dlssg-to-fsr3 (1c7a47a) 实现。
//   · 遵循仓库 Detours 规范（§二.6）：DetourAttach 与 shutdown(false) 的 DetourDetach 配对；
//   · 遵循错误处理规范（§二.3）：所有外部驱动导出调用均经独立 SEH 包装，绝不向外抛异常。
// ============================================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <detours.h>

#include "AmdFfxDriverUpgrade.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>

namespace amd_ffx_driver_upgrade
{

namespace
{

constexpr std::uint64_t k_ffx_create_fg_desc_type = 0x00020001ull;

struct MagicData
{
    std::uint32_t values[4];
    MagicData *next;
};

using AmdExtD3DCreateInterfaceFn = HRESULT(__cdecl *)(IUnknown *outer, REFIID iid, void **object);
using UpdateFfxApiProviderFn = HRESULT(STDMETHODCALLTYPE *)(void *data, std::uint32_t size);
using UpdateFfxApiProviderExFn = HRESULT(STDMETHODCALLTYPE *)(void *data, std::uint32_t size, MagicData *magic);

// AMD 驱动内部 IAmdExtFfxApi 接口（与 amd_fidelityfx_loader_dx12.dll 约定一致）。
MIDL_INTERFACE("b58d6601-7401-4234-8180-6febfc0e484c")
IAmdExtFfxApi : public IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE UpdateFfxApiProvider(void *data, std::uint32_t size) = 0;
};

std::atomic_bool g_enabled { false };
std::atomic_bool g_hooked { false };
std::atomic_bool g_fg_upgraded { false };
std::atomic_bool g_init_done { false };
std::mutex g_init_mutex;
std::mutex g_driver_api_mutex;

void (*g_log_fn)(const std::string &) = nullptr;
AmdExtD3DCreateInterfaceFn g_orig_create_interface = nullptr;
UpdateFfxApiProviderFn g_update_provider = nullptr;
UpdateFfxApiProviderExFn g_update_provider_ex = nullptr;
HMODULE g_driver_provider_mod = nullptr;

void log_msg(const std::string &s) noexcept
{
    if (g_log_fn != nullptr)
    {
        try
        {
            g_log_fn(s);
        }
        catch (...)
        {
        }
    }
}

std::string hex32(std::uint32_t v)
{
    char buf[16] {};
    std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned>(v));
    return buf;
}

__declspec(noinline) HRESULT seh_call_update_ex(UpdateFfxApiProviderExFn fn,
                                                void *data,
                                                std::uint32_t size,
                                                MagicData *magic,
                                                bool *out_seh) noexcept
{
    *out_seh = false;
    __try
    {
        return fn(data, size, magic);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *out_seh = true;
        return E_FAIL;
    }
}

__declspec(noinline) HRESULT seh_call_update(UpdateFfxApiProviderFn fn,
                                             void *data,
                                             std::uint32_t size,
                                             bool *out_seh) noexcept
{
    *out_seh = false;
    __try
    {
        return fn(data, size);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *out_seh = true;
        return E_FAIL;
    }
}

__declspec(noinline) HRESULT seh_call_orig_update(IAmdExtFfxApi *orig,
                                                  void *data,
                                                  std::uint32_t size,
                                                  bool *out_seh) noexcept
{
    *out_seh = false;
    __try
    {
        return orig->UpdateFfxApiProvider(data, size);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *out_seh = true;
        return E_FAIL;
    }
}

HMODULE load_active_driver_provider()
{
    if (HMODULE loaded = GetModuleHandleW(L"amdxcffx64.dll"))
        return loaded;

    wchar_t sys_dir[MAX_PATH] {};
    const UINT slen = GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (slen == 0 || slen >= MAX_PATH)
        return nullptr;

    const std::filesystem::path driver_store =
        std::filesystem::path(sys_dir, sys_dir + slen) / L"DriverStore" / L"FileRepository";
    std::filesystem::path newest;
    std::filesystem::file_time_type newest_time {};
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator it(
             driver_store, std::filesystem::directory_options::skip_permission_denied, ec);
         it != std::filesystem::recursive_directory_iterator();
         it.increment(ec))
    {
        if (ec)
        {
            ec.clear();
            continue;
        }
        if (!it->is_regular_file(ec) || it->path().filename() != L"amdxcffx64.dll")
            continue;
        const auto wt = it->last_write_time(ec);
        if (!ec && (newest.empty() || wt > newest_time))
        {
            newest = it->path();
            newest_time = wt;
        }
    }
    if (newest.empty())
        return nullptr;

    HMODULE mod = LoadLibraryExW(
        newest.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (mod != nullptr)
        log_msg("amd_ffx_driver_upgrade loaded_amdxcffx64=1");
    return mod;
}

bool ensure_driver_upgrade_api()
{
    std::lock_guard<std::mutex> lock(g_driver_api_mutex);
    if (g_update_provider != nullptr || g_update_provider_ex != nullptr)
        return true;

    g_driver_provider_mod = load_active_driver_provider();
    if (g_driver_provider_mod == nullptr)
    {
        log_msg("amd_ffx_driver_upgrade amdxcffx64_missing=1");
        return false;
    }

    g_update_provider = reinterpret_cast<UpdateFfxApiProviderFn>(
        GetProcAddress(g_driver_provider_mod, "UpdateFfxApiProvider"));
    g_update_provider_ex = reinterpret_cast<UpdateFfxApiProviderExFn>(
        GetProcAddress(g_driver_provider_mod, "UpdateFfxApiProviderEx"));
    if (g_update_provider == nullptr && g_update_provider_ex == nullptr)
    {
        log_msg("amd_ffx_driver_upgrade exports_missing=1");
        return false;
    }
    return true;
}

class AmdExtFfxApiProxy final : public IAmdExtFfxApi
{
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **object) override
    {
        if (object == nullptr)
            return E_POINTER;
        if (iid == IID_IUnknown || iid == __uuidof(IAmdExtFfxApi))
        {
            *object = this;
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }

    void set_original(IAmdExtFfxApi *orig) noexcept
    {
        if (orig == nullptr)
            return;
        std::lock_guard<std::mutex> lock(m_lock);
        if (m_original != nullptr)
            return;
        orig->AddRef();
        m_original = orig;
    }

    void release_original(bool process_exiting) noexcept
    {
        std::lock_guard<std::mutex> lock(m_lock);
        if (m_original != nullptr)
        {
            if (!process_exiting)
                m_original->Release();
            m_original = nullptr;
        }
    }

    HRESULT STDMETHODCALLTYPE UpdateFfxApiProvider(void *data, std::uint32_t size) override
    {
        if (data == nullptr || size < sizeof(std::uint32_t) * 2 + sizeof(std::uint64_t))
            return E_INVALIDARG;

        const std::uint64_t desc_type =
            *reinterpret_cast<const std::uint64_t *>(static_cast<const std::uint8_t *>(data) + 8);
        if (desc_type != k_ffx_create_fg_desc_type)
        {
            IAmdExtFfxApi *orig = get_original();
            if (orig == nullptr)
                return E_NOINTERFACE;
            bool seh = false;
            const HRESULT hr = seh_call_orig_update(orig, data, size, &seh);
            orig->Release();
            return seh ? E_FAIL : hr;
        }

        if (!ensure_driver_upgrade_api())
            return E_NOINTERFACE;

        HRESULT hr = E_NOINTERFACE;
        bool seh = false;
        if (g_update_provider_ex != nullptr)
        {
            MagicData magic { { 0u, 1u, 1u, 0u }, nullptr };
            hr = seh_call_update_ex(g_update_provider_ex, data, size, &magic, &seh);
        }
        else if (g_update_provider != nullptr)
        {
            hr = seh_call_update(g_update_provider, data, size, &seh);
        }

        if (!seh && SUCCEEDED(hr))
        {
            g_fg_upgraded.store(true, std::memory_order_release);
            log_msg("amd_ffx_driver_upgrade fg_provider_upgraded=1 hr=" +
                    hex32(static_cast<std::uint32_t>(hr)));
        }
        else
        {
            log_msg("amd_ffx_driver_upgrade fg_provider_upgraded=0 seh=" +
                    std::to_string(seh ? 1 : 0) + " hr=" +
                    hex32(static_cast<std::uint32_t>(hr)));
        }
        return seh ? E_FAIL : hr;
    }

private:
    IAmdExtFfxApi *get_original() noexcept
    {
        std::lock_guard<std::mutex> lock(m_lock);
        if (m_original != nullptr)
            m_original->AddRef();
        return m_original;
    }

    std::mutex m_lock;
    IAmdExtFfxApi *m_original = nullptr;
};

AmdExtFfxApiProxy g_proxy;

HRESULT __cdecl hooked_amd_ext_d3d_create_interface(IUnknown *outer, REFIID iid, void **object)
{
    if (g_enabled.load(std::memory_order_acquire) && iid == __uuidof(IAmdExtFfxApi))
    {
        if (g_orig_create_interface != nullptr)
        {
            void *orig = nullptr;
            const HRESULT orig_hr = g_orig_create_interface(outer, iid, &orig);
            if (SUCCEEDED(orig_hr) && orig != nullptr)
            {
                auto *iface = static_cast<IAmdExtFfxApi *>(orig);
                g_proxy.set_original(iface);
                iface->Release();
            }
        }
        if (object != nullptr)
            *object = &g_proxy;
        return S_OK;
    }
    return g_orig_create_interface != nullptr
               ? g_orig_create_interface(outer, iid, object)
               : E_NOINTERFACE;
}

} // namespace

void initialize(ID3D12Device *device, void (*log_fn)(const std::string &)) noexcept
{
    (void)device;
    if (g_init_done.load(std::memory_order_acquire))
        return;

    std::lock_guard<std::mutex> lock(g_init_mutex);
    if (g_init_done.load(std::memory_order_relaxed))
        return;
    g_init_done.store(true, std::memory_order_release);
    if (log_fn != nullptr)
        g_log_fn = log_fn;

    HMODULE amdxc64 = GetModuleHandleW(L"amdxc64.dll");
    if (amdxc64 == nullptr)
        return;

    auto create_fn = reinterpret_cast<AmdExtD3DCreateInterfaceFn>(
        GetProcAddress(amdxc64, "AmdExtD3DCreateInterface"));
    if (create_fn == nullptr)
        return;

    g_orig_create_interface = create_fn;
    g_enabled.store(true, std::memory_order_release);
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(reinterpret_cast<PVOID *>(&g_orig_create_interface),
                 reinterpret_cast<PVOID>(&hooked_amd_ext_d3d_create_interface));
    const LONG rc = DetourTransactionCommit();
    if (rc != NO_ERROR)
    {
        g_enabled.store(false, std::memory_order_release);
        g_orig_create_interface = nullptr;
        log_msg("amd_ffx_driver_upgrade hook_failed err=" + std::to_string(rc));
        return;
    }
    g_hooked.store(true, std::memory_order_release);
    log_msg("amd_ffx_driver_upgrade hook_installed=1");
}

bool is_fg_provider_upgraded() noexcept
{
    return g_hooked.load(std::memory_order_acquire) &&
           g_fg_upgraded.load(std::memory_order_acquire);
}

void shutdown(bool process_exiting) noexcept
{
    g_enabled.store(false, std::memory_order_release);
    if (process_exiting)
    {
        // loader-lock 安全：不调 DetourDetach / Release / FreeLibrary
        g_proxy.release_original(true);
        return;
    }

    std::lock_guard<std::mutex> lock(g_init_mutex);
    if (g_hooked.exchange(false, std::memory_order_acq_rel) &&
        g_orig_create_interface != nullptr)
    {
        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        DetourDetach(reinterpret_cast<PVOID *>(&g_orig_create_interface),
                     reinterpret_cast<PVOID>(&hooked_amd_ext_d3d_create_interface));
        (void)DetourTransactionCommit();
        g_orig_create_interface = nullptr;
    }
    g_proxy.release_original(false);
}

} // namespace amd_ffx_driver_upgrade
