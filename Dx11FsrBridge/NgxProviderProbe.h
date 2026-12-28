#pragma once
// 2026-12-07：NGX Provider 探测、模块路径读取与导出入口绑定模块。
// 为什么从 NgxBackend.cpp 拆出：module_path、注册表 / _nvngx.dll / 模块快照枚举、
// 10 个导出入口绑定与进程期缓存均只依赖 Win32/NGX 导出接口，外移可缩短主文件并隔离
// <tlhelp32.h> 与 advapi32 依赖；保留 provider_stage_reason 在 NgxBackend.cpp 以维持守卫口径。

#include <cstddef>
#include <string>
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include "NgxProviderPick.h"
#include "third_party/ngx/nvsdk_ngx_defs.h"

namespace ngxprobe
{

// 十个函数指针类型（§3.4.6，直接写 __cdecl，避免向调用方泄漏宏）
using PFN_NGX_Init_Ext =
    NVSDK_NGX_Result (__cdecl *)(unsigned long long, const wchar_t *,
                                 ID3D11Device *, NVSDK_NGX_Version,
                                 const NVSDK_NGX_FeatureCommonInfo *);

using PFN_NGX_GetCapabilityParameters =
    NVSDK_NGX_Result (__cdecl *)(NVSDK_NGX_Parameter **);

using PFN_NGX_AllocateParameters =
    NVSDK_NGX_Result (__cdecl *)(NVSDK_NGX_Parameter **);

using PFN_NGX_DestroyParameters =
    NVSDK_NGX_Result (__cdecl *)(NVSDK_NGX_Parameter *);

using PFN_NGX_GetScratchBufferSize =
    NVSDK_NGX_Result (__cdecl *)(NVSDK_NGX_Feature, const NVSDK_NGX_Parameter *, std::size_t *);

using PFN_NGX_CreateFeature =
    NVSDK_NGX_Result (__cdecl *)(ID3D11DeviceContext *, NVSDK_NGX_Feature,
                                 NVSDK_NGX_Parameter *, NVSDK_NGX_Handle **);

using PFN_NGX_ReleaseFeature =
    NVSDK_NGX_Result (__cdecl *)(NVSDK_NGX_Handle *);

using PFN_NGX_EvaluateFeature =
    NVSDK_NGX_Result (__cdecl *)(ID3D11DeviceContext *, const NVSDK_NGX_Handle *,
                                 const NVSDK_NGX_Parameter *,
                                 PFN_NVSDK_NGX_ProgressCallback);

using PFN_NGX_Shutdown1 =
    NVSDK_NGX_Result (__cdecl *)(ID3D11Device *);

using PFN_NGX_GetFeatureRequirements =
    NVSDK_NGX_Result (__cdecl *)(IDXGIAdapter *,
                                 const NVSDK_NGX_FeatureDiscoveryInfo *,
                                 NVSDK_NGX_FeatureRequirement *);

struct NgxEntries
{
    PFN_NGX_Init_Ext                init_ext = nullptr;
    PFN_NGX_GetCapabilityParameters get_caps = nullptr;
    PFN_NGX_AllocateParameters      alloc    = nullptr;
    PFN_NGX_DestroyParameters       destroy  = nullptr;
    PFN_NGX_GetScratchBufferSize    scratch  = nullptr;
    PFN_NGX_CreateFeature           create   = nullptr;
    PFN_NGX_ReleaseFeature          release  = nullptr;
    PFN_NGX_EvaluateFeature         eval     = nullptr;
    PFN_NGX_Shutdown1               shutdown = nullptr;
    PFN_NGX_GetFeatureRequirements  req      = nullptr;
};

struct ProviderHit
{
    const wchar_t *kind = L"unknown";   // nvidia_registry / nvngx_load / loaded_module
    std::wstring path;                  // 诊断用（可为空）
};

using LogErrorFn = void (*)(const wchar_t *, ...);

std::wstring module_path(HMODULE mod);
const NgxEntries &entries() noexcept;
const std::wstring &entry_module_path() noexcept;
bool is_bound() noexcept;
const ProviderHit &cached_hit() noexcept;
void mark_bound(const ProviderHit &hit);

ngx_provider_pick::RegistryStage try_nvidia_registry(ProviderHit *hit, unsigned *rc, LogErrorFn log_err);
bool try_loaded_external_proxy(ProviderHit *hit, LogErrorFn log_err);
bool try_external(ProviderHit *hit, std::wstring *detail, LogErrorFn log_err);

} // namespace ngxprobe
