/*
Copyright (c) FufuLauncher Dev Team. All rights reserved.
Licensed under the AGPL-3.0 License.
*/
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <cstdint>
#include <string>

namespace d3d12_proxy
{
    using LogFn = void (*)(const std::string &line);
    using HdrStateFn = void (*)(bool hdr10);
    using OutputSizeFn = void (*)(std::uint32_t width, std::uint32_t height);

    using OrigCreateSwapChainForHwndFn = HRESULT (STDMETHODCALLTYPE *)(
        IDXGIFactory2 *,
        IUnknown *,
        HWND,
        const DXGI_SWAP_CHAIN_DESC1 *,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *,
        IDXGIOutput *,
        IDXGISwapChain1 **);

    struct FgFrameData
    {
        ID3D12Resource *depth = nullptr;
        ID3D12Resource *motion_vectors = nullptr;
        DXGI_FORMAT depth_format = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT mv_format = DXGI_FORMAT_UNKNOWN;
        ID3D12Fence *upscale_fence = nullptr;
        std::uint64_t upscale_fence_value = 0;
        std::uint32_t render_width = 0;
        std::uint32_t render_height = 0;
        float jitter_x = 0.0f;
        float jitter_y = 0.0f;
        float mv_scale_x = 1.0f;
        float mv_scale_y = 1.0f;
        float frame_time_delta_ms = 16.67f;
        float camera_near = 0.25f;
        float camera_far = 6000.0f;
        float camera_fov_vertical = 0.785398f;
        bool reset = false;
        bool valid = false;
    };

    struct CreateCallbacks
    {
        LogFn log = nullptr;
        HdrStateFn on_hdr = nullptr;
        OutputSizeFn on_size = nullptr;
        bool enable_frame_gen = false;
        std::wstring fg_dll_dir;
    };

    struct CreateResult
    {
        IDXGISwapChain1 *proxy_swapchain = nullptr;
        ID3D12Device *d12_device = nullptr;
    };

    // 2026-12-20（Phase 1：DX11 帧生成呈现层前置原型）：
    // 在原神 D3D11 设备同适配器上创建 D3D12 Flip SwapChain 与共享 NT BackBuffer，
    // 返回实现 IDXGISwapChain4 的代理对象；任何失败都完整回滚并返回失败 HR,
    // 由调用方 fail-open 回退原生 D3D11 交换链。
    HRESULT create_swap_chain_for_hwnd(
        IDXGIFactory2 *factory,
        OrigCreateSwapChainForHwndFn orig_create_fn,
        ID3D11Device *d11_device,
        HWND hwnd,
        const DXGI_SWAP_CHAIN_DESC1 *req_desc,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreen_desc,
        IDXGIOutput *restrict_to_output,
        const CreateCallbacks &callbacks,
        CreateResult &out);

    // 2026-12-20（1-Copy 延迟等待）：每帧 3D 超分派发后、最终合成/UI 写入后缓冲前调用，
    // 若上一帧的 D3D12 CopyResource 尚未完成则在此插入 D3D11 Wait(v2)（通常早已完成，零停顿）。
    // 未启用代理时仅一次空指针原子读，零开销。
    void notify_midframe_before_backbuffer_write();

    // 2026-12-20（Phase 2A）：查询原生 FFX FG 交换链/上下文是否成功启用。
    bool is_frame_gen_active();

    // 2026-12-20（Phase 2A）：由 Ffx12Backend 在超分派发成功后导出共享 Depth/MV 与相机参数供本帧 FG 使用。
    void submit_midframe_fg_data(const FgFrameData &data);
}
