// SPDX-License-Identifier: GPL-3.0-or-later
// gdds_interop.h — GDDS DirectStorage GPU 解压互操作层
//
// 链路（Phase 1 GPU 实测通过）：
//   自建同适配器 D3D12 设备 → DirectStorage 队列（qd.Device 必须设）
//   → TEXTURE_REGION 请求 GPU GDeflate 解压直写共享纹理
//   → 共享 fence（D3D12 Signal → D3D11 Wait）→ 替换纹理就绪
//
// 设计决策：
//   - 自建同适配器 D3D12 设备（不绑定 Bridge）——性能影响最低（无 fence
//     共锁、失败隔离），多设备实例合法（OptiScaler/ReShade 并存无异常）
//   - 惰性初始化：仅首次遇 .gdds 时创建（不增加无 GDDS 场景的启动开销）
//   - 跨 API 交接：共享纹理回 COMMON；UncompressedSize 由统一层
//     GetCopyableFootprints 计算（非插件猜测）

#pragma once

#include <windows.h>
#include <d3d11.h>
#include <cstdint>

#include "dds_loader.h" // TextureLoadResult / TextureLoaderFn

namespace tloader_gdds
{

// 惰性初始化：D3D12 设备（同适配器）+ DirectStorage 工厂/队列 + 共享 fence。
// 线程安全；重复调用幂等。game_device 为游戏 D3D11 设备（取适配器 LUID）。
// 失败具有终态性：任一环节失败后本模块标记不可用（Active() 返回 false），
// 不再重复初始化——调用方据 Active() 跳过 GDDS 请求，不影响 DDS 路径。
bool Initialize(ID3D11Device *game_device);

// GDDS 文件 → 共享纹理（GPU GDeflate 解压直写，零拷贝）。
// 成功返回替换纹理（AddRef 后，调用方必须 Release）；失败返回 nullptr。
// *out_skipped（可为 nullptr）：因 max_texture_side 等配置主动跳过（非错误）
// 时为 true——调用方据此记 [skip] 而非 [fail]。
// 注意：DS 完成事件已保证 GPU 侧写入完成；D3D11 侧可见性需由**渲染线程**
// 在绑定前执行 WaitOnRenderThread(ready_fence_value) 建立（立即上下文非线程
// 安全——严禁在后台线程调用 ctx4->Wait，会与游戏渲染提交竞态导致 TDR）。
// 返回的纹理对应的 fence 值写入 *out_ready_fence（可为 nullptr）。
ID3D11Texture2D *LoadGddsTexture(const wchar_t *gdds_path, uint64_t *out_ready_fence,
                                 bool *out_skipped = nullptr);

// TextureLoaderFn 适配入口：Initialize（若未初始化且未失败）→ LoadGddsTexture →
// 填充统一 TextureLoadResult（format/width/height/array/mips/ready_fence）。
HRESULT LoadGddsTextureEntry(ID3D11Device *device, const wchar_t *path,
                             TextureLoadResult *out);

// 2026-12-22 两阶段流水线：Begin 在渲染线程创建共享纹理并把多个请求提交给 DirectStorage；
// Finish 在后台线程等待完成并 Signal 共享 fence。渲染线程之后用 TakeGddsResult 非阻塞取结果。
// 与同步 LoadGddsTexture 互斥使用（async_load=2 时仅流水线调用这两个入口）。
// Begin 必须传入目标 D3D11 设备，并在 g_mutex 内校验与已初始化的 g_game_device 一致。
// out_skipped：因 max_texture_side 跳过时置 true，调用方应记 [skip] 而非 [fail]。
struct GddsJob;
GddsJob *BeginGddsLoad(const wchar_t *path, ID3D11Device *device,
                       bool *out_skipped = nullptr);
void FinishGddsLoad(GddsJob *job);
// 返回 0=未完成 1=成功 2=失败；成功时 out 接收结果（texture 所有权转交调用方）。
int TakeGddsResult(GddsJob *job, TextureLoadResult *out);
void DestroyGddsJob(GddsJob *job);
// FreeLibrary 卸载前调用：让 FinishGddsLoad 的在途等待尽快放弃（仍在飞行的请求保活对象）。
void RequestAbortPendingWaits() noexcept;
// 仅 DLL_PROCESS_DETACH（FreeLibrary 路径，且工作线程已退出）：放弃静态 COM 持有而不 Release，
// 避免在 loader lock 内析构 DStorage 导致互锁。进程终止路径由 OS 直接回收，不调用本函数。
void DetachGlobalsForUnload() noexcept;

// 渲染线程在绑定替换纹理前调用：等待 GDDS 写入完成（幂等，仅当 fence 值
// 未达到时阻塞；DS 已完成后通常立即返回）。必须在游戏渲染线程（拥有立即
// 上下文的线程）调用。
void WaitOnRenderThread(ID3D11DeviceContext *immediate_ctx, uint64_t fence_value);

// 进程退出清理（D3D12 设备/DS 队列/共享 fence）。
void Shutdown();

// 是否可用（初始化成功且未失败）。GDDS 不可用时调用方应跳过 GDDS 请求。
bool Active();

// 是否已进入失败终态（初始化曾失败，不再重试）。
// 调用方可在入队前短路：GDDS 失败后不再投递 GDDS 任务（避免队列堆积/日志刷屏），
// DDS 路径完全不受影响。
bool Failed();

} // namespace tloader_gdds
