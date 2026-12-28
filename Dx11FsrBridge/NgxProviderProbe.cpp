#include "NgxProviderProbe.h"
#include "Ngx12Backend.h"

#include <cstdio>
#include <tlhelp32.h>

// advapi32 → RegGetValueW（与唯一调用方 try_nvidia_registry 同 TU，避免单独编译时缺符号）
#pragma comment(lib, "advapi32.lib")

namespace
{

ngxprobe::NgxEntries g_entries;
std::wstring g_entry_module_path;

// 2026-12-06（M-5a）：provider 一旦成功绑定 10 个导出入口即进程期缓存（与十个函数指针同寿，
//   shutdown_all() 故意不清）。全部读写均在持 ffx::g_mutex 的 dispatch 调用栈内发生（非 atomic）。
//   设备重建再进 ensure_init_prepare() 时直接复用已绑定入口与 hit 元数据，避免重复调用
//   LoadLibraryW（防引用计数泄漏）、读注册表、模块快照与 GetProcAddress。
//   ★ 2026-12-28（Issue #36 审查修复）：try_nvidia_registry 内刻意不前置 GetModuleHandleW(L"_nvngx.dll")，
//     避免绕过 OptiScaler 劫持钩子；两路径均不调 FreeLibrary，避免打乱对方引用计数。
bool g_provider_bound = false;
ngxprobe::ProviderHit g_provider_hit_cached;

// 统一的入口绑定：把「取地址 + 判空 + 记缺失名」收进一次调用。
// ★ 不在首个缺失处提前返回：§4.2 第 3 行要求「打印所有 null 的名字」。
template <typename T>
bool bind_one_entry(HMODULE module, const char *name, T &slot, std::string &miss)
{
    slot = reinterpret_cast<T>(GetProcAddress(module, name));
    if (slot != nullptr)
        return true;
    if (!miss.empty())
        miss += ",";
    miss += name;
    return false;
}

// ---- 10 个入口的统一绑定 ----
// 返回 true = 10 个都在。失败时把**十个指针全部清回 nullptr**（防半套状态）。
bool bind_entries_from(HMODULE module, std::string *missing, ngxprobe::LogErrorFn log_err)
{
    // ★ 名字一律用 §3.4.3 表里核实过的导出名；**不从 nvsdk_ngx.h 抄**（头文件与真实 DLL 有 4 处差异）。
    std::string miss;
    bool ok = true;
    // ★ 一律用 &= 而非 &&：每个缺失名都要记进 miss。
    ok &= bind_one_entry(module, "NVSDK_NGX_D3D11_Init_Ext",              g_entries.init_ext, miss);
    ok &= bind_one_entry(module, "NVSDK_NGX_D3D11_GetCapabilityParameters", g_entries.get_caps, miss);
    ok &= bind_one_entry(module, "NVSDK_NGX_D3D11_CreateFeature",          g_entries.create,   miss);
    ok &= bind_one_entry(module, "NVSDK_NGX_D3D11_ReleaseFeature",         g_entries.release,  miss);
    ok &= bind_one_entry(module, "NVSDK_NGX_D3D11_EvaluateFeature",        g_entries.eval,     miss);
    ok &= bind_one_entry(module, "NVSDK_NGX_D3D11_Shutdown1",              g_entries.shutdown, miss);
    ok &= bind_one_entry(module, "NVSDK_NGX_D3D11_AllocateParameters",     g_entries.alloc,    miss);
    ok &= bind_one_entry(module, "NVSDK_NGX_D3D11_DestroyParameters",      g_entries.destroy,  miss);
    ok &= bind_one_entry(module, "NVSDK_NGX_D3D11_GetScratchBufferSize",   g_entries.scratch,  miss);
    ok &= bind_one_entry(module, "NVSDK_NGX_D3D11_GetFeatureRequirements", g_entries.req,      miss);
    if (!ok)
    {
        g_entries = ngxprobe::NgxEntries {};
        if (log_err != nullptr)
            log_err(L"ngx_core missing_entry names=%hs", miss.c_str());
        if (missing != nullptr)
            *missing = miss;
        return false;
    }
    if (missing != nullptr)
        missing->clear();

    // 2026-11-15：把**入口模块**的完整路径记到全局（供 init 行的 entry= 字段与 proxy 归因）。
    //   取不到（0 或截断）时清空，让 init 行打 entry=(unknown)，不留下上一次的旧值。
    const std::wstring entry_path = ngxprobe::module_path(module);
    g_entry_module_path.clear();
    if (!entry_path.empty())
        g_entry_module_path.assign(entry_path);
    return true;
}

// 2026-12-28（Issue #36 审查修复）：若目标模块同目录存在 OptiScaler.ini 且显式关闭了
// [Inputs] EnableDlssInputs=false/0，则跳过直绑，交回后续路径（尊重用户配置）。
bool optiscaler_dlss_inputs_disabled_for_module(const std::wstring &mod_path)
{
    const std::size_t slash = mod_path.find_last_of(L"\\/");
    if (slash == std::wstring::npos)
        return false;
    const std::wstring ini_path = mod_path.substr(0, slash + 1u) + L"OptiScaler.ini";
    if (GetFileAttributesW(ini_path.c_str()) == INVALID_FILE_ATTRIBUTES)
        return false;
    wchar_t buf[32] {};
    GetPrivateProfileStringW(L"Inputs", L"EnableDlssInputs", L"auto",
                             buf, static_cast<DWORD>(std::size(buf)), ini_path.c_str());
    return ngx12::is_optiscaler_dlss_inputs_disabled_value(buf);
}

// ---- 枚举已加载模块，找导出 NVSDK_NGX_D3D11_Init_Ext + GetCapabilityParameters 的外部代理 ----
// ★ 2026-12-28（Issue #36）：排除驱动本体 _nvngx.dll、System32 目录模块与 nvngx_dlss*.dll snippet，
//   以及同目录 OptiScaler.ini 显式关闭 EnableDlssInputs 的模块。
bool scan_loaded_modules(ngxprobe::ProviderHit *hit, unsigned *scanned, ngxprobe::LogErrorFn log_err,
                         HMODULE skip_module = nullptr)
{
    if (scanned != nullptr)
        *scanned = 0;

    wchar_t sys_dir[MAX_PATH] {};
    GetSystemDirectoryW(sys_dir, MAX_PATH);

    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32,
                                                 GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE)
        return false;

    bool found = false;
    unsigned count = 0;
    MODULEENTRY32W me {};
    me.dwSize = sizeof(me);
    for (BOOL ok = Module32FirstW(snap, &me); ok != FALSE; ok = Module32NextW(snap, &me))
    {
        ++count;
        if (me.hModule == nullptr || me.hModule == skip_module)
            continue;
        if (!ngx12::is_external_ngx_proxy_candidate_path(me.szExePath, sys_dir))
            continue;
        if (optiscaler_dlss_inputs_disabled_for_module(me.szExePath))
            continue;
        // 先做最便宜的存在性检查，要求同时导出 Core 初始化与能力查询入口，避免扫描无关模块与 snippet
        if (GetProcAddress(me.hModule, "NVSDK_NGX_D3D11_Init_Ext") == nullptr ||
            GetProcAddress(me.hModule, "NVSDK_NGX_D3D11_GetCapabilityParameters") == nullptr)
            continue;
        if (!bind_entries_from(me.hModule, nullptr, log_err))
            continue;   // 只导出了部分入口 ⇒ 不是完整 provider，继续找
        if (hit != nullptr)
        {
            hit->kind = L"loaded_module";
            hit->path = me.szExePath;
        }
        found = true;
        break;
    }
    CloseHandle(snap);
    if (scanned != nullptr)
        *scanned = count;
    return found;
}

bool try_loaded_external_proxy_impl(ngxprobe::ProviderHit *hit, unsigned *scanned, ngxprobe::LogErrorFn log_err)
{
    if (scanned != nullptr)
        *scanned = 0;

    wchar_t sys_dir[MAX_PATH] {};
    GetSystemDirectoryW(sys_dir, MAX_PATH);

    // 快路径：常见文件名 OptiScaler.dll 已加载时直接绑定，跳过全进程快照；
    // 无论快路径为何未命中，后续快照均跳过同一 HMODULE，避免重复 probing 与重复日志。
    HMODULE opti = GetModuleHandleW(L"OptiScaler.dll");
    if (opti != nullptr)
    {
        const std::wstring path = ngxprobe::module_path(opti);
        if (ngx12::is_external_ngx_proxy_candidate_path(path.c_str(), sys_dir) &&
            !optiscaler_dlss_inputs_disabled_for_module(path) &&
            GetProcAddress(opti, "NVSDK_NGX_D3D11_Init_Ext") != nullptr &&
            GetProcAddress(opti, "NVSDK_NGX_D3D11_GetCapabilityParameters") != nullptr &&
            bind_entries_from(opti, nullptr, log_err))
        {
            if (hit != nullptr)
            {
                hit->kind = L"loaded_module";
                hit->path = path;
            }
            return true;
        }
    }

    return scan_loaded_modules(hit, scanned, log_err, opti);
}

} // namespace

namespace ngxprobe
{

// 2026-12-06：GetModuleFileNameW 的返回值 == 缓冲长度表示「被截断」，不是「路径就这么长」。
//   ★ 成功条件必须是 n != 0 && n < size：只写 n < size 会把 n == 0 的真失败误判成成功。
//   ★ 缓冲在堆上增长（最高约 64 KB），只在截断时倍增，n == 0 立即放弃。
std::wstring module_path(HMODULE mod)
{
    std::wstring buf(MAX_PATH, L'\0');
    for (;;)
    {
        const DWORD n = GetModuleFileNameW(mod, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0)
            return std::wstring {};
        if (n < buf.size())
        {
            buf.resize(n);
            return buf;
        }
        if (buf.size() >= 32768u)
            return std::wstring {};
        buf.resize(buf.size() * 2);
    }
}

const NgxEntries &entries() noexcept
{
    return g_entries;
}

const std::wstring &entry_module_path() noexcept
{
    return g_entry_module_path;
}

bool is_bound() noexcept
{
    return g_provider_bound && g_entries.init_ext != nullptr;
}

const ProviderHit &cached_hit() noexcept
{
    return g_provider_hit_cached;
}

void mark_bound(const ProviderHit &hit)
{
    g_provider_hit_cached = hit;
    g_provider_bound = true;
}

// ---- 来源①：真 NGX（注册表 FullPath → _nvngx.dll）----
// ★ 句柄不存：v1 不调 Shutdown1、也从不 FreeLibrary（模块与进程同寿）。
ngx_provider_pick::RegistryStage try_nvidia_registry(ProviderHit *hit, unsigned *rc, LogErrorFn log_err)
{
    if (rc != nullptr)
        *rc = 0;

    wchar_t full_path[1024] {};
    DWORD cb = sizeof(full_path);
    const LSTATUS reg = RegGetValueW(HKEY_LOCAL_MACHINE,
                                     L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore",
                                     L"FullPath", RRF_RT_REG_SZ, nullptr,
                                     full_path, &cb);
    if (reg != ERROR_SUCCESS || full_path[0] == L'\0')
    {
        if (rc != nullptr)
            *rc = static_cast<unsigned>(reg);
        return ngx_provider_pick::RegistryStage::NoRegistry;
    }

    const std::wstring nvngx_path = std::wstring(full_path) + L"\\_nvngx.dll";
    const HMODULE module = LoadLibraryW(nvngx_path.c_str());
    if (module == nullptr)
    {
        if (rc != nullptr)
            *rc = static_cast<unsigned>(GetLastError());
        return ngx_provider_pick::RegistryStage::LoadFailed;
    }

    if (!bind_entries_from(module, nullptr, log_err))
        return ngx_provider_pick::RegistryStage::MissingEntry;

    if (hit != nullptr)
    {
        hit->kind = L"nvidia_registry";
        hit->path = nvngx_path;
    }
    return ngx_provider_pick::RegistryStage::Ok;
}

bool try_loaded_external_proxy(ProviderHit *hit, LogErrorFn log_err)
{
    return try_loaded_external_proxy_impl(hit, nullptr, log_err);
}

// ---- 来源②：external 的全部两条路（先直绑已加载外部代理，再裸名装载兜底）----
// ★ 2026-12-28（Issue #36）：先直绑非 _nvngx.dll 的已加载外部代理，避免驱动 _nvngx.dll
//   已被 OptiScaler 提前装入时，未命中的 LoadLibraryW("_nvngx.dll") 把真驱动误判为外部代理。
// ★ 成功或拒绝都不 FreeLibrary：劫持路径返回的句柄不是正常 LoadLibrary 语义下的新增引用，
//   对它 FreeLibrary 会打乱对方的引用计数。
bool try_external(ProviderHit *hit, std::wstring *detail, LogErrorFn log_err)
{
    unsigned count = 0;
    if (try_loaded_external_proxy_impl(hit, &count, log_err))
        return true;

    wchar_t sys_dir[MAX_PATH] {};
    GetSystemDirectoryW(sys_dir, MAX_PATH);
    const HMODULE module = LoadLibraryW(L"_nvngx.dll");
    const unsigned load_err = (module == nullptr) ? static_cast<unsigned>(GetLastError()) : 0u;
    bool rejected_driver = false;
    if (module != nullptr)
    {
        const std::wstring mod_path = module_path(module);
        if (ngx12::is_external_ngx_proxy_candidate_path(mod_path.c_str(), sys_dir) &&
            !optiscaler_dlss_inputs_disabled_for_module(mod_path) &&
            bind_entries_from(module, nullptr, log_err))
        {
            if (hit != nullptr)
            {
                hit->kind = L"nvngx_load";
                hit->path = L"_nvngx.dll";
            }
            return true;
        }
        rejected_driver = !ngx12::is_external_ngx_proxy_candidate_path(mod_path.c_str(), sys_dir) ||
                          optiscaler_dlss_inputs_disabled_for_module(mod_path);
    }

    if (detail != nullptr)
    {
        wchar_t buf[96] {};
        if (rejected_driver)
            swprintf_s(buf, L"nvngx_load=rejected modules=%u", count);
        else
            swprintf_s(buf, L"nvngx_load=0x%X modules=%u", load_err, count);
        *detail = buf;
    }
    return false;
}

} // namespace ngxprobe
