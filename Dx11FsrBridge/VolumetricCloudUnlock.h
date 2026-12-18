#pragma once
// VolumetricCloudUnlock.h —— PC 端 PS5 体积云解锁（正式可选模块，默认开启）。
//
// 【它是什么】
//   原神 7.3.0 的体积云渲染管理器 CloudManager（原生引擎）在 PC 端始终存在且每帧运行，
//   唯一阻止庆云顶等区域渲染 PS5 同款体积云海的门控在托管层 il2cpp：
//     - Cloud_Switcher::TryUseVolumetricCloud / OnEnable
//     - Cloud_Switcher_ByHeight::TryUseVolumetricCloud / OnEnable
//   两者均执行 `cmp byte ptr [reg+0x18], 0; sete dl; jmp rel32`，把 `!m_PS5Only`
//   传入 `UseVolumetricCloud(this, use)`。整个 230MB il2cpp 节内该 8 字节模式唯一命中
//   这两处，且两个目标函数序言均不含 RIP 相对寻址。
//
// 【纪律】
//   - 默认开启（ini 键 VolumetricCloudUnlock 默认 1）：置 0 时零 PE 扫描、零 Detour、零日志。
//   - 仅在显式开启时按语义定位并 Detour 两个 UseVolumetricCloud；钩子内仅做纯内存+SEH 读取，
//     绝不调用任何 Unity 虚函数或引擎 API。
//   - 仅在 m_CloudRenderer 与云采样材质均有效、且 m_PS5Only != 0 时将 use 提升为 1；
//     资源缺失时原样透传并计数（skipped_asset）。
//   - 定位重复命中或序言失配时 fail-closed 归零对应 RVA，不盲目挂钩。
//   - 不依赖 <d3d11.h> / Detours 头即可编译单测（VOLUMETRIC_CLOUD_UNLOCK_NO_DETOURS）。

#include <cstddef>
#include <cstdint>

namespace volumetric_cloud_unlock
{

using LogSink = void (*)(const char *line);

struct Targets
{
    std::uint32_t switcher_try_rva = 0;
    std::uint32_t switcher_use_rva = 0;
    std::uint32_t by_height_try_rva = 0;
    std::uint32_t by_height_use_rva = 0;
    std::uint32_t switcher_hits = 0;
    std::uint32_t by_height_hits = 0;
};

// 纯函数语义扫描：在 il2cpp 节字节中定位 Cloud_Switcher 与 Cloud_Switcher_ByHeight
// 的 TryUseVolumetricCloud -> UseVolumetricCloud 目标（同步校验目标函数序言）。
Targets find_targets(const std::uint8_t *section_bytes,
                     std::size_t section_size,
                     std::uint32_t section_rva);

// 安装钩子：enabled 为 false 时立即返回 false（零扫描/零 Detour）。
// 返回是否至少挂上一个目标。
bool install(std::uint64_t exe_base, bool enabled, LogSink sink);

// 还原 Detour（DLL_PROCESS_DETACH 且 reserved == nullptr 时调用，遵循 loader-lock 纪律）。
void uninstall();

// 进程退出汇总输出（atexit / DETACH 均可调用，仅原子操作，不取锁）。
void shutdown();

bool installed();

} // namespace volumetric_cloud_unlock
