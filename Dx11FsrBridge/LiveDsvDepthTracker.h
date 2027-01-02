#pragma once
// LiveDsvDepthTracker.h — 同帧实时场景 DSV 深度追踪器（零 BridgeLogger / Detours / NgxBackend 依赖）。
//
// 目的（CO-LIVE-DSV-DEPTH-01，基于 E2 Session-04 证据 H3-LIVE-DEPTH）：
//   当游戏通过 CopyResource(dst = frozen_depth, src = live_dsv) 生成冻结深度快照后，
//   若同帧未发生覆写或 D3D11_CLEAR_DEPTH，且 live_dsv 同时具备 SRV|DSV 与合法深度族，
//   允许 NGX 超分/帧生成在上采样时刻切回 live_dsv，恢复被冻结深度丢失的前景真实 32 位深度。
//   任何失效条件、格式/尺寸守卫未过或未命中时均 fail-open 回退冻结深度。

#include <cstddef>
#include <cstdint>
#include <d3d11.h>

namespace live_dsv_depth
{

void set_enabled(bool enabled) noexcept;
bool enabled() noexcept;

void on_present_boundary() noexcept;
void on_copy_resource(ID3D11DeviceContext *context, ID3D11Resource *dst, ID3D11Resource *src) noexcept;
void on_clear_dsv(ID3D11DepthStencilView *dsv, UINT flags) noexcept;

// 若命中当前帧合法映射，返回带 +1 引用的 live_dsv（调用方负责 Release），并可选写出其 DXGI_FORMAT。
ID3D11Texture2D *resolve_live_depth(ID3D11DeviceContext *context,
                                    ID3D11Texture2D *frozen_depth,
                                    std::uint32_t expected_w,
                                    std::uint32_t expected_h,
                                    DXGI_FORMAT *out_fmt = nullptr) noexcept;

// DLL_PROCESS_DETACH 专用：纯原子停机，零锁 / 零 COM / 零堆操作。
void detach_on_process_exit() noexcept;

#if defined(LIVE_DSV_DEPTH_TEST)
void reset_for_test() noexcept;
std::size_t entry_count_for_test() noexcept;
#endif

} // namespace live_dsv_depth
