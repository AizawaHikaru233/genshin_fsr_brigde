#pragma once

// BridgeOsd.h — 基于 Dear ImGui 的轻量化内置 OSD 叠加层（仿 OptiScaler v10 风格）。
//
// 2026-12-25（v2 重构）：
//   · 引入 Dear ImGui 核心 + 定制 DX11 渲染器（原生支持 SDR / *_SRGB / HDR10 ST.2084 PQ /
//     FFX 帧生成独立 UI 通道预乘 Alpha），绕过 Bridge 自身钩子零递归、关闭态零 D3D 开销；
//   · 按 Insert 呼出/关闭，与 OptiScaler 同步：
//     - 未注入 OptiScaler：屏幕居中，拦截游戏鼠标与 Raw Input（防止镜头转动），ImGui 绘制光标，Esc 关闭；
//     - 已注入 OptiScaler：右侧避让，复用 OptiScaler 光标，仅拦截面板内鼠标，互不抢焦点；
//   · 3 标签页精简结构（实时控制 / 启动配置 / 性能），支持常驻轻量 FPS 小浮窗、中/EN 切换、
//     差异化保存写入 Dx11FsrBridge.ini（保留 UTF-8 中文注释且绝不覆写其他高级键）。

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include "BridgeOsdLogic.h"

#include <cstdint>
#include <string>

struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
struct ID3D11DepthStencilView;
struct ID3D11Texture2D;
struct IDXGISwapChain;

namespace bridge_osd
{

using bridge_osd_logic::EditableConfig;
using bridge_osd_logic::IniEdit;
using bridge_osd_logic::Language;
using bridge_osd_logic::RuntimeSnapshot;

using OriginalOmSetRenderTargetsFn = void(STDMETHODCALLTYPE *)(
    ID3D11DeviceContext *,
    UINT,
    ID3D11RenderTargetView *const *,
    ID3D11DepthStencilView *);
using OriginalDrawIndexedFn = void(STDMETHODCALLTYPE *)(
    ID3D11DeviceContext *,
    UINT,
    UINT,
    INT);

struct Callbacks
{
    OriginalOmSetRenderTargetsFn orig_om_set_rt = nullptr;
    OriginalDrawIndexedFn orig_draw_indexed = nullptr;
    void (*query_runtime)(RuntimeSnapshot &out) = nullptr;
    // 2026-12-25（OSD/FPS 浮窗 FG 呈现帧率检测）：热路径无锁查询当前帧真实呈现倍率（>=1）。
    std::uint32_t (*query_presented_mult)() noexcept = nullptr;
    void (*apply_live_config)(const EditableConfig &cfg) = nullptr;
    void (*log_fn)(const std::string &line) = nullptr;
};

// 启动期一次性配置（install_context_hooks 调用）。
void configure(bool enabled,
               const std::wstring &ini_path,
               const EditableConfig &initial_cfg,
               const Callbacks &cb);

// 无锁快判：OSD 总开关与当前是否需要绘制。
bool enabled() noexcept;
bool should_render() noexcept;

// 首次拿到游戏窗口时调用，安装 WndProc 子类化与输入过滤。
void on_hwnd_seen(HWND hwnd) noexcept;

// 2026-12-27（PCL Ping 握手）：注册或清除 WndProc 内的自定义延迟检测消息无锁观测回调；
// 由 NgxDlssG / NgxReflex 注入。msg==0 或 cb==nullptr 时清除；启用时先清 msg、写 cb、再发布 msg（均为 release）。
void set_pcl_ping_observer(UINT msg, void (*cb)() noexcept) noexcept;

// 2027-01-01（PCL Ping 握手隔离）：仅当当前 observer 等于 expected_cb 时条件清零，
// 避免 NgxDlssG 与 NgxReflex 互相误清对方的 WndProc 观察者。
void clear_pcl_ping_observer_if(void (*expected_cb)() noexcept) noexcept;

// D3D12 代理路径（FFX 帧生成 / D3D12 SwapChain 代理）在 Present 前 v1 Signal 前调用：
//   explicit_rtv 非空（FFX 独立 UI 通道 m_ui_rtv）→ 直接合到独立 UI 通道（premul_out=true）；
//   explicit_rtv 为空 → 为 target_tex（m_bb_d11）临时建/销毁 RTV 合成（premul_out=false）。
void render_on_target(ID3D11DeviceContext *ctx,
                      ID3D11RenderTargetView *explicit_rtv,
                      ID3D11Texture2D *target_tex,
                      std::uint32_t width,
                      std::uint32_t height,
                      bool is_hdr10,
                      bool target_is_srgb,
                      bool premul_out) noexcept;

// 原生 D3D11 交换链路径（hooked_present）在 Present 前调用。
// 关闭态零 GetBuffer / 零 D3D 调用早退。
void render_on_swapchain(IDXGISwapChain *swapchain, bool is_hdr10) noexcept;

// 交换链 ResizeBuffers 前释放缓存的后缓冲 RTV，避免阻塞 ResizeBuffers。
void on_swapchain_resize() noexcept;

// 进程退出/卸载：process_exiting=true 时 loader-lock 安全（仅置标志 + Detach 全局 ComPtr）；
// false 时为正常卸载（还原 WndProc 并释放资源）。
void shutdown_on_detach(bool process_exiting) noexcept;

} // namespace bridge_osd
