#include "NgxProviderProbe.h"

#include <cstdio>
#include <tlhelp32.h>

// advapi32 → RegGetValueW（与唯一调用方 try_nvidia_registry 同 TU，避免单独编译时缺符号）
#pragma comment(lib, "advapi32.lib")

namespace
{

ngxprobe::NgxEntries g_entries;
std::wstring g_entry_module_path;

// 2026-12-06（M-5a）：provider 一旦成功绑定 10 个导出入口即进程期缓存（与十个函数指针同寿，
//   shutdown_all() 故意不清）。全部读写均在持 ffx12::g_mutex 的 dispatch 调用栈内发生（非 atomic）。
//   设备重建再进 ensure_init_prepare() 时直接复用已绑定入口与 hit 元数据，避免重复调用
//   LoadLibraryW（防引用计数泄漏）、读注册表、模块快照与 GetProcAddress。
//   ★ 刻意不在 try_nvidia_registry / try_external 内前置 GetModuleHandleW 也不调 FreeLibrary：
//     OptiScaler 仅劫持 kernel32!LoadLibraryW 且返回自身非新增引用句柄，前置 GetModuleHandleW 会绕过
//     其劫持钩子，FreeLibrary 会打乱其引用计数。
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

// ---- 枚举已加载模块，找导出 NVSDK_NGX_D3D11_Init_Ext 的那个 ----
// ★ 为什么不用"按文件名找 _nvngx.dll"：OptiScaler 劫持 LoadLibraryW 后返回的是它自己的 HMODULE。
bool scan_loaded_modules(ngxprobe::ProviderHit *hit, unsigned *scanned, ngxprobe::LogErrorFn log_err)
{
    if (scanned != nullptr)
        *scanned = 0;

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
        if (me.hModule == nullptr)
            continue;
        // 先做一次最便宜的存在性检查，避免对上百个模块各做 10 次 GetProcAddress
        if (GetProcAddress(me.hModule, "NVSDK_NGX_D3D11_Init_Ext") == nullptr)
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

// ---- 来源②：external 的全部两条路（先裸名装载，再枚举）----
// ★ 成功也**不** FreeLibrary：劫持路径返回的句柄不是正常 LoadLibrary 语义下的新增引用，
//   对它 FreeLibrary 会打乱对方的引用计数。
bool try_external(ProviderHit *hit, std::wstring *detail, LogErrorFn log_err)
{
    const HMODULE module = LoadLibraryW(L"_nvngx.dll");
    const unsigned load_err = (module == nullptr) ? static_cast<unsigned>(GetLastError()) : 0u;
    if (module != nullptr && bind_entries_from(module, nullptr, log_err))
    {
        if (hit != nullptr)
        {
            hit->kind = L"nvngx_load";
            hit->path = L"_nvngx.dll";
        }
        return true;
    }

    unsigned count = 0;
    if (scan_loaded_modules(hit, &count, log_err))
        return true;

    if (detail != nullptr)
    {
        wchar_t buf[96] {};
        swprintf_s(buf, L"nvngx_load=0x%X modules=%u", load_err, count);
        *detail = buf;
    }
    return false;
}

} // namespace ngxprobe
