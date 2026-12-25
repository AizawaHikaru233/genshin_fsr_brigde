#pragma once

// AmdFfxDriverUpgrade.h — AMD 驱动内置 FSR4 帧生成（FFX API Provider）升级代理。
//
// 2026-12-25：参考 AizawaHikaru233/dlssg-to-fsr3 (1c7a47a) 的 FSR4DriverUpgrade 机制：
//   · Detour 挂接 amdxc64.dll!AmdExtD3DCreateInterface，仅拦截 IAmdExtFfxApi；
//   · 当 amd_fidelityfx_loader_dx12.dll 为 FRAMEGENERATION 请求驱动升级时，自动加载活跃/最新
//     amdxcffx64.dll 并调用 UpdateFfxApiProviderEx(data, size, magic={0,1,1,0})，
//     在无白名单游戏（如原神）中无需 OptiScaler 也能直接启用驱动内置 FSR4 帧生成模型；
//   · 非 FG 请求（如超分）原样转发原驱动接口，互不干扰。

#include <string>

struct ID3D12Device;

namespace amd_ffx_driver_upgrade
{

// 在 D3D12 设备就绪、加载 FFX FG loader 前调用（进程内幂等，仅安装一次）。
void initialize(ID3D12Device *device, void (*log_fn)(const std::string &) = nullptr) noexcept;

// 查询驱动侧 FSR4 FG 提供者升级是否已被成功接受。
bool is_fg_provider_upgraded() noexcept;

// DllMain(DLL_PROCESS_DETACH) 卸载清理：
//   process_exiting=true 时遵循 loader-lock 纪律（不调 DetourDetach / Release / FreeLibrary）；
//   false 时安全摘钩并释放接口引用。
void shutdown(bool process_exiting) noexcept;

} // namespace amd_ffx_driver_upgrade
