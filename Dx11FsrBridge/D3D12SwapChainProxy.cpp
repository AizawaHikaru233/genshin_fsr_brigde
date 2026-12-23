/*
Copyright (c) FufuLauncher Dev Team. All rights reserved.
Licensed under the AGPL-3.0 License.
*/
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include "D3D12SwapChainProxy.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <vector>

#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
#include "ffx_framegeneration.h"
#include "dx12/ffx_api_framegeneration_dx12.h"
#endif

namespace d3d12_proxy
{
    namespace
    {
        using Microsoft::WRL::ComPtr;

        DXGI_FORMAT sanitize_swapchain_format(DXGI_FORMAT fmt)
        {
            switch (fmt)
            {
                case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
                    return DXGI_FORMAT_R8G8B8A8_UNORM;
                case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
                    return DXGI_FORMAT_B8G8R8A8_UNORM;
                default:
                    return fmt;
            }
        }

        DXGI_FORMAT game_format_from_real(DXGI_FORMAT real_fmt, DXGI_FORMAT hint)
        {
            if (hint != DXGI_FORMAT_UNKNOWN)
                return hint;
            if (real_fmt == DXGI_FORMAT_R8G8B8A8_UNORM)
                return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            if (real_fmt == DXGI_FORMAT_B8G8R8A8_UNORM)
                return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
            return real_fmt;
        }

        bool is_srgb_format(DXGI_FORMAT fmt)
        {
            return fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                   fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        }

        struct CmdSlot
        {
            ComPtr<ID3D12CommandAllocator> allocator;
            ComPtr<ID3D12GraphicsCommandList> list;
            HANDLE event = nullptr;
            UINT64 fence_value = 0;
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
            // 2026-12-23（FFX FG 重塑）：保持本帧 Ffx12Backend 导出的纯原生 D3D12 捕获槽资源存活，
            // 直到 Present 后 next_v_post 完成（释放该命令槽时才能由后端复用）。
            ComPtr<ID3D12Resource> retained_fg_depth;
            ComPtr<ID3D12Resource> retained_fg_mv;
            ComPtr<ID3D12Resource> retained_fg_hudless;
            // 2026-12-23（Phase 2B 本地 HUDLess）：为每个命令槽准备同尺寸同格式的默认堆 D3D12 纹理，
            // 避免跨 API NT 共享纹理直接交给 FFX FG 采样损坏。
            ComPtr<ID3D12Resource> fg_local_hudless;
            UINT fg_local_hudless_w = 0;
            UINT fg_local_hudless_h = 0;
            DXGI_FORMAT fg_local_hudless_fmt = DXGI_FORMAT_UNKNOWN;
            // 2026-12-23（独立 UI 合成）：保持本帧 UI 源纹理存活，并准备原生 D3D12 默认堆 UI 目标纹理。
            ComPtr<ID3D12Resource> retained_fg_ui;
            ComPtr<ID3D12Resource> fg_local_ui;
            UINT fg_local_ui_w = 0;
            UINT fg_local_ui_h = 0;
            DXGI_FORMAT fg_local_ui_fmt = DXGI_FORMAT_UNKNOWN;
#endif
        };

        struct RetainedFgFrame
        {
            ComPtr<ID3D12Resource> depth;
            ComPtr<ID3D12Resource> motion_vectors;
            ComPtr<ID3D12Resource> hudless;
            ComPtr<ID3D12Resource> ui;
            ComPtr<ID3D12Fence> upscale_fence;
            DXGI_FORMAT depth_format = DXGI_FORMAT_UNKNOWN;
            DXGI_FORMAT mv_format = DXGI_FORMAT_UNKNOWN;
            DXGI_FORMAT hudless_format = DXGI_FORMAT_UNKNOWN;
            std::uint64_t upscale_fence_value = 0;
            std::uint32_t render_width = 0;
            std::uint32_t render_height = 0;
            std::uint32_t display_width = 0;
            std::uint32_t display_height = 0;
            float jitter_x = 0.0f;
            float jitter_y = 0.0f;
            float mv_scale_x = 1.0f;
            float mv_scale_y = 1.0f;
            float frame_time_delta_ms = 16.67f;
            float camera_near = 0.25f;
            float camera_far = 6000.0f;
            float camera_fov_vertical = 0.785398f;
            float camera_position[3] { 0.0f, 0.0f, 0.0f };
            float camera_up[3] { 0.0f, 1.0f, 0.0f };
            float camera_right[3] { 1.0f, 0.0f, 0.0f };
            float camera_forward[3] { 0.0f, 0.0f, 1.0f };
            bool camera_pose_valid = false;
            bool reset = false;
            bool valid = false;
            // 2026-12-23（MLFI 4.0.2 静态世界 MV 去量化）：逐帧回传去量化激活标志与相机来源静态字面量。
            bool mv_dequant_active = false;
            const char *camera_src = "none";
            // 2026-12-23（独立 UI 合成）：SDR 离屏 UI 为 premul alpha 且纯 3D 在 m_bb_d12；
            // HDR10 Phase 2C 为 straight alpha 且纯 3D 在 hudless。
            bool ui_premul_alpha = false;
            bool ui_scene_in_hudless = false;
        };

#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
        struct FgRuntimeApi
        {
            HMODULE module = nullptr;
            bool owned = false;
            PfnFfxCreateContext create = nullptr;
            PfnFfxDestroyContext destroy = nullptr;
            PfnFfxDispatch dispatch = nullptr;
            PfnFfxQuery query = nullptr;
            PfnFfxConfigure configure = nullptr;
        };

        // 2026-12-20（Phase 2A）：对第三方 FFX FG CreateContext 套 SEH 保护（无 C++ 展开对象），
        // 避免外部 DLL 异常/崩溃直接击穿游戏进程。
        ffxReturnCode_t seh_ffx_create_context(
            PfnFfxCreateContext fn,
            ffxContext *ctx,
            ffxCreateContextDescHeader *desc,
            bool *out_seh_fault)
        {
            if (out_seh_fault != nullptr)
                *out_seh_fault = false;
            if (fn == nullptr || ctx == nullptr || desc == nullptr)
                return FFX_API_RETURN_ERROR;
            __try
            {
                return fn(ctx, desc, nullptr);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                if (out_seh_fault != nullptr)
                    *out_seh_fault = true;
                return FFX_API_RETURN_ERROR;
            }
        }
#endif

        struct PresentJob
        {
            UINT64 v1 = 0;
            UINT64 v2 = 0;
            UINT sync_interval = 0;
            UINT flags = 0;
            bool use_present1 = false;
            bool has_params = false;
            bool has_scroll_rect = false;
            bool has_scroll_offset = false;
            RECT scroll_rect {};
            POINT scroll_offset {};
            std::vector<RECT> dirty_rects;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
            bool prof_sample = false;
#endif
        };

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
        // 2026-12-21（P0）：present_streamline 1/256 采样快照（m_mutex 内只填标量，锁外再格式化）。
        struct PresentStreamlineProf
        {
            UINT64 n = 0;
            long long sig11_us = -1;
            long long exec12_us = -1;
            long long present_us = -1;
            long long avg_dt_us = -1;
            std::uint32_t wait_v2_hits = 0;
            std::uint32_t wait_slot_hits = 0;
            std::uint32_t entry_fb_hits = 0;
            std::uint32_t wait_fail_hits = 0;
        };
#endif

        class SwapChainProxy;
        std::atomic<SwapChainProxy *> g_active_proxy { nullptr };
        // 2026-12-21（退出期生命周期互斥）：仅在冷路径（init / 正常 destroy / ExitProcess 前置清理）
        // 保护 g_active_proxy 切换与引用计数递增，绝不在热路径或 loader lock 内获取。
        std::mutex g_active_proxy_lifecycle_mutex;
        // 2026-12-20（DLSS-G Preset B UIAlpha）：当前代理共享后缓冲的 D3D11 原始指针（仅作合成 Draw(3) 识别标识）。
        std::atomic<ID3D11Texture2D *> g_active_bb_d11 { nullptr };
        // 2026-12-20（Stage B）：进程退出期标志（DllMain DETACH 置位后析构/线程只 Detach 不 Release）。
        std::atomic<bool> g_exiting { false };
        // 2026-12-23（SDR 独立 UI 重定向）：零重入原始 D3D11 OM 虚函数指针。
        std::atomic<OrigOmSetRenderTargetsFn> g_orig_om_set_rt { nullptr };
        std::atomic<OrigOmSetRenderTargetsAndUavsFn> g_orig_om_set_rt_uavs { nullptr };
        std::atomic<OrigOmSetBlendStateFn> g_orig_om_set_blend { nullptr };

        // 2026-12-23（SDR 独立 UI 重定向）：为离屏清零 UI RT 决定影子 BlendState（仅改 Alpha 通道）。
        // 保留 additive glow（Dest=ONE, Op=ADD）的 alpha 不变（SrcA=ZERO, DstA=ONE），其余按 premul alpha-over 累加。
        bool decide_sdr_ui_shadow_blend(const D3D11_BLEND_DESC &in, D3D11_BLEND_DESC &out) noexcept
        {
            const D3D11_RENDER_TARGET_BLEND_DESC &rt = in.RenderTarget[0];
            if (!rt.BlendEnable || in.IndependentBlendEnable || in.AlphaToCoverageEnable ||
                rt.RenderTargetWriteMask == 0u)
                return false;
            if (rt.SrcBlend == D3D11_BLEND_DEST_ALPHA || rt.SrcBlend == D3D11_BLEND_INV_DEST_ALPHA ||
                rt.SrcBlend == D3D11_BLEND_SRC_ALPHA_SAT ||
                rt.DestBlend == D3D11_BLEND_DEST_ALPHA || rt.DestBlend == D3D11_BLEND_INV_DEST_ALPHA ||
                rt.DestBlend == D3D11_BLEND_SRC_ALPHA_SAT)
                return false;

            const bool is_additive_rgb =
                (rt.DestBlend == D3D11_BLEND_ONE && rt.BlendOp == D3D11_BLEND_OP_ADD);
            if (is_additive_rgb)
            {
                if (rt.SrcBlendAlpha == D3D11_BLEND_ZERO &&
                    rt.DestBlendAlpha == D3D11_BLEND_ONE &&
                    rt.BlendOpAlpha == D3D11_BLEND_OP_ADD &&
                    (rt.RenderTargetWriteMask & D3D11_COLOR_WRITE_ENABLE_ALPHA) != 0u)
                    return false;
                out = in;
                out.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
                out.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
                out.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
                out.RenderTarget[0].RenderTargetWriteMask |= D3D11_COLOR_WRITE_ENABLE_ALPHA;
                return true;
            }

            if (rt.SrcBlendAlpha == D3D11_BLEND_ONE &&
                (rt.DestBlendAlpha == D3D11_BLEND_INV_SRC_ALPHA ||
                 rt.DestBlendAlpha == D3D11_BLEND_ONE) &&
                rt.BlendOpAlpha == D3D11_BLEND_OP_ADD &&
                (rt.RenderTargetWriteMask & D3D11_COLOR_WRITE_ENABLE_ALPHA) != 0u)
                return false;
            out = in;
            out.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
            out.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
            out.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
            out.RenderTarget[0].RenderTargetWriteMask |= D3D11_COLOR_WRITE_ENABLE_ALPHA;
            return true;
        }

        // 2026-12-23（Phase 2B）：仅用于 HDR10 管线 PS SRV[1]（bottom-up 纯 3D）垂直翻转为 top-down；
        // SDR（fmt=28/29）禁止走 SRV[1] 路径，统一用 bb_copy 避免误读非纯 3D SRV。
        const char *const k_hudless_yflip_hlsl = R"(
Texture2D<float4> g_src : register(t0);
RWTexture2D<float4> g_dst : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    uint w, h;
    g_dst.GetDimensions(w, h);
    if (tid.x >= w || tid.y >= h)
        return;
    g_dst[tid.xy] = g_src.Load(int3(tid.x, (h - 1) - tid.y, 0));
}
)";

        // 2026-12-20（Phase 2C 独立 UI 通道）：同时垂直翻转 PS SRV[1]（纯 3D）与 PS SRV[0]（纯 2D UI），
        // 并按交换链色彩空间把 UI RGB 转码到与 BackBuffer 一致的空间（HDR10: 203 nit BT.2020 ST.2084 PQ）。
        // 第 600 帧实测：实心白 UI 在 HDR10 映射为 148/255 ≈ 0.5804 PQ，与 ITU-R BT.2408 203 nit 一致。
        const char *const k_hudless_ui_yflip_hlsl = R"(
Texture2D<float4> g_scene_src : register(t0);
Texture2D<float4> g_ui_src    : register(t1);
RWTexture2D<float4> g_scene_dst : register(u0);
RWTexture2D<float4> g_ui_dst    : register(u1);
cbuffer UiParams : register(b0)
{
    float g_hdr10;
    float g_ui_is_srgb_view;
    float g_paper_white_scale;
    float g_pad;
};
float3 srgb_to_linear(float3 c)
{
    float3 lo = c / 12.92;
    float3 hi = pow(max((c + 0.055) / 1.055, 0.0), 2.4);
    return lerp(hi, lo, step(c, 0.04045));
}
float3 linear_to_srgb(float3 c)
{
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 1e-12), 1.0 / 2.4) - 0.055;
    return lerp(hi, lo, step(c, 0.0031308));
}
float3 linear_to_pq(float3 nits_norm)
{
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    float3 y = max(nits_norm, 0.0);
    float3 ym1 = (y > 0.0) ? pow(max(y, 1e-12), m1) : 0.0;
    float3 num = c1 + c2 * ym1;
    float3 den = 1.0 + c3 * ym1;
    float3 ratio = max(num / den, 0.0);
    return (ratio > 0.0) ? pow(max(ratio, 1e-12), m2) : 0.0;
}
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    uint w, h;
    g_scene_dst.GetDimensions(w, h);
    if (tid.x >= w || tid.y >= h)
        return;
    int3 src = int3(tid.x, (h - 1) - tid.y, 0);
    g_scene_dst[tid.xy] = g_scene_src.Load(src);
    float4 ui = g_ui_src.Load(src);
    float3 rgb = saturate(ui.rgb);
    // 2026-12-20（实机截图取证，ui_fmt=28）：原神 PS SRV[0].a 存储的是透射率 (1 - alpha)，
    // 空白 3D 区 ui.a=1.0、不透明 UI 区 ui.a=0.0；反转后交由 RegisterUiResourceDX12 直通 Alpha 合成。
    float alpha = saturate(1.0 - ui.a);
    if (g_hdr10 > 0.5)
    {
        float3 lin709 = (g_ui_is_srgb_view < 0.5) ? srgb_to_linear(rgb) : rgb;
        float3 lin2020 = float3(
            0.6274040 * lin709.r + 0.3292820 * lin709.g + 0.0433136 * lin709.b,
            0.0690970 * lin709.r + 0.9195400 * lin709.g + 0.0113612 * lin709.b,
            0.0163916 * lin709.r + 0.0880132 * lin709.g + 0.8955950 * lin709.b);
        float3 pq = linear_to_pq(max(lin2020, 0.0) * g_paper_white_scale);
        g_ui_dst[tid.xy] = float4(saturate(pq), alpha);
    }
    else
    {
        float3 srgb = (g_ui_is_srgb_view > 0.5) ? linear_to_srgb(rgb) : rgb;
        g_ui_dst[tid.xy] = float4(saturate(srgb), alpha);
    }
}
)";

        class SwapChainProxy final : public IDXGISwapChain4
        {
        public:
            SwapChainProxy() = default;
            ~SwapChainProxy() { destroy(); }

            // 2026-12-20（1-Copy 延迟等待）：在帧中 3D 超分派发后、最终合成/UI 写入后缓冲前调用。
            // 若上一帧 D3D12 拷贝尚未完成则在此插入 D3D11 Wait(v2)（通常早已完成，零停顿）。
            void on_midframe_before_backbuffer_write()
            {
                m_midframe_seen_this_frame.store(true, std::memory_order_release);
                const UINT64 need_v2 = m_pending_bb_wait_v2.exchange(0, std::memory_order_acq_rel);
                if (need_v2 == 0)
                    return;
                if (m_fence12_d12 && m_fence11_d12 && m_d11_ctx4 &&
                    m_fence12_d12->GetCompletedValue() < need_v2)
                {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    m_prof_wait_v2_hits.fetch_add(1, std::memory_order_relaxed);
#endif
                    if (FAILED(m_d11_ctx4->Wait(m_fence11_d12.Get(), need_v2)))
                    {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                        m_prof_wait_fail_hits.fetch_add(1, std::memory_order_relaxed);
#endif
                    }
                }
            }

            // 2026-12-20（Phase 2A）：记录本帧 Ffx12Backend 导出的共享 Depth/MV 与相机参数。
            // 2026-12-23（FFX FG 重塑）：记录本帧 Ffx12Backend 在 UpscaleEnd 同命令列表内捕获的
            // 翻转 Depth/MV 与翻转超分输出（HUDLess，pre-overlay）及相机参数。
            void on_midframe_fg_data(const FgFrameData &data)
            {
                if (!m_fg_active.load(std::memory_order_acquire) || !data.valid ||
                    data.depth == nullptr || data.motion_vectors == nullptr)
                    return;
                // 2026-12-23（SDR 独立 UI 重定向）：若上一帧未及在 Present 收尾，先安全退出重定向。
                if (m_sdr_ui_redirect_active.load(std::memory_order_acquire))
                    end_sdr_ui_redirect_locked(m_d11_ctx.Get());
                std::lock_guard<std::mutex> fg_lock(m_fg_stage_mutex);
                m_staged_fg.depth = data.depth;
                m_staged_fg.motion_vectors = data.motion_vectors;
                m_staged_fg.hudless = data.hudless;
                m_staged_fg.ui.Reset();
                m_staged_fg.ui_premul_alpha = false;
                m_staged_fg.ui_scene_in_hudless = false;
                m_staged_fg.upscale_fence = data.upscale_fence;
                m_staged_fg.depth_format = data.depth_format;
                m_staged_fg.mv_format = data.mv_format;
                m_staged_fg.hudless_format = data.hudless_format;
                m_staged_fg.upscale_fence_value = data.upscale_fence_value;
                m_staged_fg.render_width = data.render_width;
                m_staged_fg.render_height = data.render_height;
                m_staged_fg.display_width = data.display_width;
                m_staged_fg.display_height = data.display_height;
                m_staged_fg.jitter_x = data.jitter_x;
                m_staged_fg.jitter_y = data.jitter_y;
                m_staged_fg.mv_scale_x = data.mv_scale_x;
                m_staged_fg.mv_scale_y = data.mv_scale_y;
                m_staged_fg.frame_time_delta_ms = data.frame_time_delta_ms;
                m_staged_fg.camera_near = data.camera_near;
                m_staged_fg.camera_far = data.camera_far;
                m_staged_fg.camera_fov_vertical = data.camera_fov_vertical;
                std::memcpy(m_staged_fg.camera_position, data.camera_position, sizeof(m_staged_fg.camera_position));
                std::memcpy(m_staged_fg.camera_up, data.camera_up, sizeof(m_staged_fg.camera_up));
                std::memcpy(m_staged_fg.camera_right, data.camera_right, sizeof(m_staged_fg.camera_right));
                std::memcpy(m_staged_fg.camera_forward, data.camera_forward, sizeof(m_staged_fg.camera_forward));
                m_staged_fg.camera_pose_valid = data.camera_pose_valid;
                m_staged_fg.mv_dequant_active = data.mv_dequant_active;
                m_staged_fg.camera_src = data.camera_src;
                m_staged_fg.reset = data.reset;
                m_staged_fg.valid = true;
                // 2026-12-23（Phase 2B HUDLess 恢复）：不再采用 UpscaleEnd pre-postFX 超分输出作为 HUDLessColor，
                // 改由后处理完成、UI 绘制前的全屏合成 draw 抓取（bb_copy / HDR10 srv1_yflip），避免假 UI 提取。
                m_staged_fg.hudless.Reset();
                m_staged_fg.hudless_format = DXGI_FORMAT_UNKNOWN;
                if (m_hudless_enabled.load(std::memory_order_acquire))
                    m_hudless_armed.store(true, std::memory_order_release);
            }

            bool is_fg_active() const
            {
                return m_fg_active.load(std::memory_order_acquire);
            }

            bool is_hudless_active() const
            {
                return m_hudless_enabled.load(std::memory_order_acquire);
            }

            // 2026-12-23（Phase 2B）：追踪 RTV[0] 是否指向代理后缓冲 m_bb_d11。
            // 命中缓存时零 COM 调用；未命中时仅做一次 GetResource + Release。
            void on_om_set_render_targets(UINT count, ID3D11RenderTargetView *const *rtvs)
            {
                if (!m_hudless_enabled.load(std::memory_order_acquire) ||
                    count == 0 || rtvs == nullptr || rtvs[0] == nullptr || !m_bb_d11)
                {
                    m_bb_rtv_bound.store(false, std::memory_order_relaxed);
                    return;
                }
                if (m_non_bb_cache_clear_req.exchange(false, std::memory_order_acq_rel))
                {
                    m_cached_bb_rtv = nullptr;
                    m_non_bb_rtv_cache.fill(nullptr);
                    m_non_bb_rtv_cursor = 0;
                }
                ID3D11RenderTargetView *rtv0 = rtvs[0];
                if (rtv0 == m_cached_bb_rtv)
                {
                    m_bb_rtv_bound.store(true, std::memory_order_relaxed);
                    return;
                }
                for (ID3D11RenderTargetView *cached : m_non_bb_rtv_cache)
                {
                    if (cached == rtv0)
                    {
                        m_bb_rtv_bound.store(false, std::memory_order_relaxed);
                        return;
                    }
                }
                ID3D11Resource *res = nullptr;
                rtv0->GetResource(&res);
                const bool is_bb = (res == m_bb_d11.Get());
                if (res != nullptr)
                    res->Release();
                if (is_bb)
                {
                    m_cached_bb_rtv = rtv0;
                    m_bb_rtv_bound.store(true, std::memory_order_relaxed);
                }
                else
                {
                    m_non_bb_rtv_cache[m_non_bb_rtv_cursor++ % m_non_bb_rtv_cache.size()] = rtv0;
                    m_bb_rtv_bound.store(false, std::memory_order_relaxed);
                }
            }

            bool should_capture_hudless_now() const
            {
                return m_hudless_armed.load(std::memory_order_relaxed) &&
                       m_bb_rtv_bound.load(std::memory_order_relaxed);
            }

            // 2026-12-23（Phase 2B）：复核当前 3 顶点 draw 是否以全屏不透明方式写入 m_bb_d11。
            // 每条返回路径均显式 Release() 获取到的 COM 接口。
            bool verify_hudless_draw_target(ID3D11DeviceContext *context)
            {
                if (context == nullptr || !m_bb_d11 || !m_hudless_armed.load(std::memory_order_acquire))
                    return false;

                ID3D11RenderTargetView *rtv0 = nullptr;
                context->OMGetRenderTargets(1, &rtv0, nullptr);
                if (rtv0 == nullptr)
                    return false;
                ID3D11Resource *res = nullptr;
                rtv0->GetResource(&res);
                const bool is_bb = (res == m_bb_d11.Get());
                if (res != nullptr)
                    res->Release();
                rtv0->Release();
                if (!is_bb)
                    return false;
                ++m_hudless_diag_bb_seen;

                UINT vp_count = 1;
                D3D11_VIEWPORT vp {};
                context->RSGetViewports(&vp_count, &vp);
                if (vp_count < 1 ||
                    static_cast<UINT>(vp.Width + 0.5f) != m_display_w ||
                    static_cast<UINT>(vp.Height + 0.5f) != m_display_h)
                {
                    ++m_hudless_diag_vp_reject;
                    return false;
                }

                ID3D11BlendState *blend = nullptr;
                FLOAT blend_factor[4] {};
                UINT sample_mask = 0;
                context->OMGetBlendState(&blend, blend_factor, &sample_mask);
                if (blend != nullptr)
                {
                    D3D11_BLEND_DESC bd {};
                    blend->GetDesc(&bd);
                    blend->Release();
                    if (bd.RenderTarget[0].BlendEnable != FALSE)
                    {
                        ++m_hudless_diag_blend_reject;
                        return false;
                    }
                }
                return true;
            }

            bool is_sdr_ui_redirect_active() const noexcept
            {
                return m_sdr_ui_redirect_active.load(std::memory_order_acquire);
            }

            // 2026-12-23（SDR 独立 UI 重定向）：判断 RTV[0] 是否指向代理后缓冲 m_bb_d11（复用既有缓存）。
            bool is_bb_rtv_cached(ID3D11RenderTargetView *rtv0) noexcept
            {
                if (rtv0 == nullptr || !m_bb_d11)
                    return false;
                if (m_non_bb_cache_clear_req.exchange(false, std::memory_order_acq_rel))
                {
                    m_cached_bb_rtv = nullptr;
                    m_non_bb_rtv_cache.fill(nullptr);
                    m_non_bb_rtv_cursor = 0;
                }
                if (rtv0 == m_cached_bb_rtv)
                    return true;
                for (ID3D11RenderTargetView *cached : m_non_bb_rtv_cache)
                {
                    if (cached == rtv0)
                        return false;
                }
                ID3D11Resource *res = nullptr;
                rtv0->GetResource(&res);
                const bool is_bb = (res == m_bb_d11.Get());
                if (res != nullptr)
                    res->Release();
                if (is_bb)
                    m_cached_bb_rtv = rtv0;
                else
                    m_non_bb_rtv_cache[m_non_bb_rtv_cursor++ % m_non_bb_rtv_cache.size()] = rtv0;
                return is_bb;
            }

            // 2026-12-23（SDR 独立 UI 重定向）：按 D3D11_BLEND_DESC 缓存影子 BlendState（上限 32）。
            ID3D11BlendState *get_or_create_sdr_shadow_blend(const D3D11_BLEND_DESC &shadow_desc) noexcept
            {
                for (const ShadowBlendEntry &e : m_sdr_ui_shadow_cache)
                {
                    if (std::memcmp(&e.desc, &shadow_desc, sizeof(D3D11_BLEND_DESC)) == 0)
                        return e.bs.Get();
                }
                if (!m_d11_dev || m_sdr_ui_shadow_cache.size() >= 32u)
                    return nullptr;
                ComPtr<ID3D11BlendState> bs;
                if (FAILED(m_d11_dev->CreateBlendState(&shadow_desc, &bs)) || !bs)
                    return nullptr;
                ShadowBlendEntry entry {};
                entry.desc = shadow_desc;
                entry.bs = bs;
                m_sdr_ui_shadow_cache.push_back(std::move(entry));
                return m_sdr_ui_shadow_cache.back().bs.Get();
            }

            void end_sdr_ui_redirect_locked(ID3D11DeviceContext *ctx) noexcept
            {
                if (!m_sdr_ui_redirect_active.exchange(false, std::memory_order_acq_rel))
                    return;
                const OrigOmSetRenderTargetsFn orig_rt = g_orig_om_set_rt.load(std::memory_order_acquire);
                const OrigOmSetBlendStateFn orig_bs = g_orig_om_set_blend.load(std::memory_order_acquire);
                if (ctx != nullptr)
                {
                    if (m_sdr_ui_shadow_bound && orig_bs != nullptr)
                    {
                        orig_bs(ctx, m_sdr_ui_orig_bs.Get(), m_sdr_ui_orig_bf, m_sdr_ui_orig_mask);
                    }
                    if (m_sdr_ui_bb_bound && orig_rt != nullptr)
                    {
                        orig_rt(ctx, 0u, nullptr, nullptr);
                    }
                }
                m_sdr_ui_bb_bound = false;
                m_sdr_ui_shadow_bound = false;
                m_sdr_ui_orig_need_shadow = false;
                m_sdr_ui_orig_bs.Reset();
            }

            void on_sdr_om_set_render_targets(
                ID3D11DeviceContext *ctx, UINT count,
                ID3D11RenderTargetView *const *rtvs, ID3D11DepthStencilView *dsv) noexcept
            {
                const OrigOmSetRenderTargetsFn orig_rt = g_orig_om_set_rt.load(std::memory_order_acquire);
                const OrigOmSetBlendStateFn orig_bs = g_orig_om_set_blend.load(std::memory_order_acquire);
                if (orig_rt == nullptr || ctx == nullptr)
                    return;
                if (!m_sdr_ui_redirect_active.load(std::memory_order_acquire))
                {
                    orig_rt(ctx, count, rtvs, dsv);
                    return;
                }
                const bool target_bb = (count == 1u && rtvs != nullptr && rtvs[0] != nullptr &&
                                        is_bb_rtv_cached(rtvs[0]));
                if (target_bb && m_sdr_ui_slot < k_hudless_ring && m_ui_rtv[m_sdr_ui_slot])
                {
                    ID3D11RenderTargetView *sub_rtv = m_ui_rtv[m_sdr_ui_slot].Get();
                    orig_rt(ctx, 1u, &sub_rtv, dsv);
                    if (!m_sdr_ui_bb_bound)
                    {
                        m_sdr_ui_bb_bound = true;
                        if (m_sdr_ui_orig_need_shadow && m_sdr_ui_orig_bs && orig_bs != nullptr)
                        {
                            D3D11_BLEND_DESC orig_desc {};
                            D3D11_BLEND_DESC shadow_desc {};
                            m_sdr_ui_orig_bs->GetDesc(&orig_desc);
                            if (decide_sdr_ui_shadow_blend(orig_desc, shadow_desc))
                            {
                                ID3D11BlendState *sbs = get_or_create_sdr_shadow_blend(shadow_desc);
                                if (sbs != nullptr)
                                {
                                    orig_bs(ctx, sbs, m_sdr_ui_orig_bf, m_sdr_ui_orig_mask);
                                    m_sdr_ui_shadow_bound = true;
                                }
                            }
                        }
                    }
                    return;
                }
                if (m_sdr_ui_bb_bound && m_sdr_ui_shadow_bound && orig_bs != nullptr)
                {
                    orig_bs(ctx, m_sdr_ui_orig_bs.Get(), m_sdr_ui_orig_bf, m_sdr_ui_orig_mask);
                    m_sdr_ui_shadow_bound = false;
                }
                m_sdr_ui_bb_bound = false;
                orig_rt(ctx, count, rtvs, dsv);
            }

            void on_sdr_om_set_render_targets_and_uavs(
                ID3D11DeviceContext *ctx, UINT rt_count,
                ID3D11RenderTargetView *const *rtvs, ID3D11DepthStencilView *dsv,
                UINT uav_start, UINT uav_count,
                ID3D11UnorderedAccessView *const *uavs, const UINT *uav_init_counts) noexcept
            {
                const OrigOmSetRenderTargetsAndUavsFn orig_rt_uavs =
                    g_orig_om_set_rt_uavs.load(std::memory_order_acquire);
                const OrigOmSetBlendStateFn orig_bs = g_orig_om_set_blend.load(std::memory_order_acquire);
                if (orig_rt_uavs == nullptr || ctx == nullptr)
                    return;
                if (!m_sdr_ui_redirect_active.load(std::memory_order_acquire) ||
                    rt_count == static_cast<UINT>(-1))
                {
                    orig_rt_uavs(ctx, rt_count, rtvs, dsv, uav_start, uav_count, uavs, uav_init_counts);
                    return;
                }
                const bool target_bb = (rt_count == 1u && rtvs != nullptr && rtvs[0] != nullptr &&
                                        is_bb_rtv_cached(rtvs[0]));
                if (target_bb && m_sdr_ui_slot < k_hudless_ring && m_ui_rtv[m_sdr_ui_slot])
                {
                    ID3D11RenderTargetView *sub_rtv = m_ui_rtv[m_sdr_ui_slot].Get();
                    orig_rt_uavs(ctx, 1u, &sub_rtv, dsv, uav_start, uav_count, uavs, uav_init_counts);
                    if (!m_sdr_ui_bb_bound)
                    {
                        m_sdr_ui_bb_bound = true;
                        if (m_sdr_ui_orig_need_shadow && m_sdr_ui_orig_bs && orig_bs != nullptr)
                        {
                            D3D11_BLEND_DESC orig_desc {};
                            D3D11_BLEND_DESC shadow_desc {};
                            m_sdr_ui_orig_bs->GetDesc(&orig_desc);
                            if (decide_sdr_ui_shadow_blend(orig_desc, shadow_desc))
                            {
                                ID3D11BlendState *sbs = get_or_create_sdr_shadow_blend(shadow_desc);
                                if (sbs != nullptr)
                                {
                                    orig_bs(ctx, sbs, m_sdr_ui_orig_bf, m_sdr_ui_orig_mask);
                                    m_sdr_ui_shadow_bound = true;
                                }
                            }
                        }
                    }
                    return;
                }
                if (m_sdr_ui_bb_bound && m_sdr_ui_shadow_bound && orig_bs != nullptr)
                {
                    orig_bs(ctx, m_sdr_ui_orig_bs.Get(), m_sdr_ui_orig_bf, m_sdr_ui_orig_mask);
                    m_sdr_ui_shadow_bound = false;
                }
                m_sdr_ui_bb_bound = false;
                orig_rt_uavs(ctx, rt_count, rtvs, dsv, uav_start, uav_count, uavs, uav_init_counts);
            }

            void on_sdr_om_set_blend_state(
                ID3D11DeviceContext *ctx, ID3D11BlendState *bs,
                const FLOAT bf[4], UINT sample_mask) noexcept
            {
                const OrigOmSetBlendStateFn orig_bs = g_orig_om_set_blend.load(std::memory_order_acquire);
                if (orig_bs == nullptr || ctx == nullptr)
                    return;
                if (!m_sdr_ui_redirect_active.load(std::memory_order_acquire))
                {
                    orig_bs(ctx, bs, bf, sample_mask);
                    return;
                }
                D3D11_BLEND_DESC orig_desc {};
                D3D11_BLEND_DESC shadow_desc {};
                bool need_shadow = false;
                if (bs != nullptr)
                {
                    bs->GetDesc(&orig_desc);
                    need_shadow = decide_sdr_ui_shadow_blend(orig_desc, shadow_desc);
                }
                m_sdr_ui_orig_bs = bs;
                m_sdr_ui_orig_bf[0] = (bf != nullptr) ? bf[0] : 1.0f;
                m_sdr_ui_orig_bf[1] = (bf != nullptr) ? bf[1] : 1.0f;
                m_sdr_ui_orig_bf[2] = (bf != nullptr) ? bf[2] : 1.0f;
                m_sdr_ui_orig_bf[3] = (bf != nullptr) ? bf[3] : 1.0f;
                m_sdr_ui_orig_mask = sample_mask;
                m_sdr_ui_orig_need_shadow = need_shadow;
                if (m_sdr_ui_bb_bound && need_shadow)
                {
                    ID3D11BlendState *sbs = get_or_create_sdr_shadow_blend(shadow_desc);
                    if (sbs != nullptr)
                    {
                        orig_bs(ctx, sbs, m_sdr_ui_orig_bf, sample_mask);
                        m_sdr_ui_shadow_bound = true;
                        return;
                    }
                }
                orig_bs(ctx, bs, bf, sample_mask);
                m_sdr_ui_shadow_bound = false;
            }

            // 2026-12-23（独立 UI 合成）：在后缓冲合成 draw 刚完成、UI draw 开始前抓取纯 3D / 独立 UI。
            // HDR10：PS SRV[1]+SRV[0] 经 k_hudless_ui_yflip_hlsl 翻转转码（mode=srv1_ui_sep），失败退 srv1_yflip；
            // SDR：清零离屏 m_ui_rtv[slot] 并重定向后续 2D UI draw（mode=sdr_ui_redirect），失败退 bb_copy。
            void capture_hudless_after_draw(ID3D11DeviceContext *context, bool indexed)
            {
                if (context == nullptr || !m_bb_d11 || !m_hudless_armed.load(std::memory_order_acquire))
                    return;
                const std::size_t slot = static_cast<std::size_t>(m_hudless_cursor++ % k_hudless_ring);
                if (!m_hudless_d11[slot] || !m_hudless_d12[slot])
                    return;

                const bool hdr10 = m_hdr10.load(std::memory_order_acquire);
                bool used_srv1_yflip = false;
                bool used_srv0_ui = false;
                bool used_sdr_redirect = false;
                DXGI_FORMAT logged_ui_fmt = DXGI_FORMAT_UNKNOWN;
                if (hdr10 && m_hudless_yflip_cs && m_hudless_uav[slot])
                {
                    ID3D11ShaderResourceView *ps_srvs[2] = { nullptr, nullptr };
                    context->PSGetShaderResources(0, 2, ps_srvs);
                    ID3D11ShaderResourceView *srv0 = ps_srvs[0];
                    ID3D11ShaderResourceView *srv1 = ps_srvs[1];
                    if (srv1 != nullptr)
                    {
                        bool match_srv1 = false;
                        ID3D11Resource *sr1 = nullptr;
                        srv1->GetResource(&sr1);
                        if (sr1 != nullptr)
                        {
                            ID3D11Texture2D *t2 = nullptr;
                            if (SUCCEEDED(sr1->QueryInterface(IID_PPV_ARGS(&t2))) && t2 != nullptr)
                            {
                                D3D11_TEXTURE2D_DESC td {};
                                t2->GetDesc(&td);
                                match_srv1 = (td.Width == m_display_w && td.Height == m_display_h);
                                t2->Release();
                            }
                            sr1->Release();
                        }

                        bool match_srv0 = false;
                        bool srv0_is_srgb = false;
                        if (match_srv1 && srv0 != nullptr && m_cb.enable_separate_ui &&
                            m_ui_ring_ready && m_hudless_ui_yflip_cs &&
                            m_ui_uav[slot] && m_ui_d12[slot] && m_ui_cb)
                        {
                            ID3D11Resource *sr0 = nullptr;
                            srv0->GetResource(&sr0);
                            if (sr0 != nullptr)
                            {
                                ID3D11Texture2D *t0 = nullptr;
                                if (SUCCEEDED(sr0->QueryInterface(IID_PPV_ARGS(&t0))) && t0 != nullptr)
                                {
                                    D3D11_TEXTURE2D_DESC td0 {};
                                    t0->GetDesc(&td0);
                                    const bool fmt_ok =
                                        (td0.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
                                         td0.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
                                         td0.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                                         td0.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
                                         td0.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                                         td0.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
                                    match_srv0 = (td0.Width == m_display_w && td0.Height == m_display_h && fmt_ok);
                                    t0->Release();
                                }
                                sr0->Release();
                            }
                            if (match_srv0)
                            {
                                D3D11_SHADER_RESOURCE_VIEW_DESC sd0 {};
                                srv0->GetDesc(&sd0);
                                logged_ui_fmt = sd0.Format;
                                srv0_is_srgb = (sd0.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                                                sd0.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
                            }
                        }

                        if (match_srv1 && match_srv0)
                        {
                            const int hdr10_i = 1;
                            const int srgb_i = srv0_is_srgb ? 1 : 0;
                            if (hdr10_i != m_ui_cb_hdr10 || srgb_i != m_ui_cb_srgb)
                            {
                                const float cb_data[4] = {
                                    1.0f,
                                    srgb_i ? 1.0f : 0.0f,
                                    203.0f / 10000.0f,
                                    0.0f
                                };
                                context->UpdateSubresource(m_ui_cb.Get(), 0, nullptr, cb_data, 0, 0);
                                m_ui_cb_hdr10 = hdr10_i;
                                m_ui_cb_srgb = srgb_i;
                            }

                            ID3D11ComputeShader *old_cs = nullptr;
                            ID3D11ShaderResourceView *old_srvs[2] = { nullptr, nullptr };
                            ID3D11UnorderedAccessView *old_uavs[2] = { nullptr, nullptr };
                            ID3D11Buffer *old_cb0 = nullptr;
                            context->CSGetShader(&old_cs, nullptr, nullptr);
                            context->CSGetShaderResources(0, 2, old_srvs);
                            context->CSGetUnorderedAccessViews(0, 2, old_uavs);
                            context->CSGetConstantBuffers(0, 1, &old_cb0);

                            ID3D11ShaderResourceView *in_srvs[2] = { srv1, srv0 };
                            ID3D11UnorderedAccessView *out_uavs[2] = { m_hudless_uav[slot].Get(), m_ui_uav[slot].Get() };
                            ID3D11Buffer *cb0 = m_ui_cb.Get();
                            context->CSSetShader(m_hudless_ui_yflip_cs.Get(), nullptr, 0);
                            context->CSSetConstantBuffers(0, 1, &cb0);
                            context->CSSetShaderResources(0, 2, in_srvs);
                            context->CSSetUnorderedAccessViews(0, 2, out_uavs, nullptr);
                            context->Dispatch((m_display_w + 7u) / 8u, (m_display_h + 7u) / 8u, 1u);

                            ID3D11UnorderedAccessView *null_uavs[2] = { nullptr, nullptr };
                            ID3D11ShaderResourceView *null_srvs[2] = { nullptr, nullptr };
                            context->CSSetUnorderedAccessViews(0, 2, null_uavs, nullptr);
                            context->CSSetShaderResources(0, 2, null_srvs);
                            context->CSSetConstantBuffers(0, 1, &old_cb0);
                            context->CSSetShader(old_cs, nullptr, 0);
                            context->CSSetShaderResources(0, 2, old_srvs);
                            context->CSSetUnorderedAccessViews(0, 2, old_uavs, nullptr);
                            if (old_cb0 != nullptr)
                                old_cb0->Release();
                            if (old_uavs[0] != nullptr)
                                old_uavs[0]->Release();
                            if (old_uavs[1] != nullptr)
                                old_uavs[1]->Release();
                            if (old_srvs[0] != nullptr)
                                old_srvs[0]->Release();
                            if (old_srvs[1] != nullptr)
                                old_srvs[1]->Release();
                            if (old_cs != nullptr)
                                old_cs->Release();

                            used_srv1_yflip = true;
                            used_srv0_ui = true;
                        }
                        else if (match_srv1)
                        {
                            ID3D11ComputeShader *old_cs = nullptr;
                            ID3D11ShaderResourceView *old_srv0 = nullptr;
                            ID3D11UnorderedAccessView *old_uav0 = nullptr;
                            context->CSGetShader(&old_cs, nullptr, nullptr);
                            context->CSGetShaderResources(0, 1, &old_srv0);
                            context->CSGetUnorderedAccessViews(0, 1, &old_uav0);

                            ID3D11ShaderResourceView *in_srvs[1] = { srv1 };
                            ID3D11UnorderedAccessView *out_uavs[1] = { m_hudless_uav[slot].Get() };
                            context->CSSetShader(m_hudless_yflip_cs.Get(), nullptr, 0);
                            context->CSSetShaderResources(0, 1, in_srvs);
                            context->CSSetUnorderedAccessViews(0, 1, out_uavs, nullptr);
                            context->Dispatch((m_display_w + 7u) / 8u, (m_display_h + 7u) / 8u, 1u);

                            ID3D11UnorderedAccessView *null_uav[1] = { nullptr };
                            ID3D11ShaderResourceView *null_srv[1] = { nullptr };
                            context->CSSetUnorderedAccessViews(0, 1, null_uav, nullptr);
                            context->CSSetShaderResources(0, 1, null_srv);
                            context->CSSetShader(old_cs, nullptr, 0);
                            context->CSSetShaderResources(0, 1, &old_srv0);
                            context->CSSetUnorderedAccessViews(0, 1, &old_uav0, nullptr);
                            if (old_uav0 != nullptr)
                                old_uav0->Release();
                            if (old_srv0 != nullptr)
                                old_srv0->Release();
                            if (old_cs != nullptr)
                                old_cs->Release();
                            used_srv1_yflip = true;
                        }
                    }
                    if (srv0 != nullptr)
                        srv0->Release();
                    if (srv1 != nullptr)
                        srv1->Release();
                }

                // SDR 独立 UI 重定向：3D blit 刚写完 m_bb_d11，切到清零的离屏 UI RT 承接后续所有 2D UI。
                if (!hdr10 && m_cb.enable_separate_ui && m_sdr_ui_ring_ready &&
                    m_ui_rtv[slot] && m_ui_d12[slot] && m_fg_active.load(std::memory_order_acquire))
                {
                    const OrigOmSetRenderTargetsFn orig_rt = g_orig_om_set_rt.load(std::memory_order_acquire);
                    const OrigOmSetBlendStateFn orig_bs = g_orig_om_set_blend.load(std::memory_order_acquire);
                    if (orig_rt != nullptr && orig_bs != nullptr)
                    {
                        const FLOAT clear_zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                        context->ClearRenderTargetView(m_ui_rtv[slot].Get(), clear_zero);

                        ID3D11RenderTargetView *cur_rtv0 = nullptr;
                        ID3D11DepthStencilView *cur_dsv = nullptr;
                        context->OMGetRenderTargets(1, &cur_rtv0, &cur_dsv);
                        if (cur_rtv0 != nullptr)
                            cur_rtv0->Release();
                        ID3D11RenderTargetView *ui_rtv = m_ui_rtv[slot].Get();
                        orig_rt(context, 1u, &ui_rtv, cur_dsv);
                        if (cur_dsv != nullptr)
                            cur_dsv->Release();

                        ID3D11BlendState *cur_bs = nullptr;
                        FLOAT cur_bf[4] { 1.0f, 1.0f, 1.0f, 1.0f };
                        UINT cur_mask = 0xFFFFFFFFu;
                        context->OMGetBlendState(&cur_bs, cur_bf, &cur_mask);
                        m_sdr_ui_orig_bs.Attach(cur_bs);
                        std::memcpy(m_sdr_ui_orig_bf, cur_bf, sizeof(cur_bf));
                        m_sdr_ui_orig_mask = cur_mask;
                        m_sdr_ui_orig_need_shadow = false;
                        m_sdr_ui_shadow_bound = false;
                        if (cur_bs != nullptr)
                        {
                            D3D11_BLEND_DESC orig_desc {};
                            D3D11_BLEND_DESC shadow_desc {};
                            cur_bs->GetDesc(&orig_desc);
                            if (decide_sdr_ui_shadow_blend(orig_desc, shadow_desc))
                            {
                                m_sdr_ui_orig_need_shadow = true;
                                ID3D11BlendState *sbs = get_or_create_sdr_shadow_blend(shadow_desc);
                                if (sbs != nullptr)
                                {
                                    orig_bs(context, sbs, cur_bf, cur_mask);
                                    m_sdr_ui_shadow_bound = true;
                                }
                            }
                        }

                        m_sdr_ui_slot = slot;
                        m_sdr_ui_bb_bound = true;
                        m_sdr_ui_redirect_active.store(true, std::memory_order_release);
                        used_sdr_redirect = true;
                    }
                }

                if (!used_srv1_yflip && !used_sdr_redirect)
                    context->CopyResource(m_hudless_d11[slot].Get(), m_bb_d11.Get());

                {
                    std::lock_guard<std::mutex> fg_lock(m_fg_stage_mutex);
                    if (used_sdr_redirect)
                    {
                        m_staged_fg.hudless.Reset();
                        m_staged_fg.hudless_format = DXGI_FORMAT_UNKNOWN;
                        m_staged_fg.ui = m_ui_d12[slot];
                        m_staged_fg.ui_premul_alpha = true;
                        m_staged_fg.ui_scene_in_hudless = false;
                    }
                    else if (used_srv0_ui)
                    {
                        m_staged_fg.hudless = m_hudless_d12[slot];
                        m_staged_fg.hudless_format = m_real_format;
                        m_staged_fg.ui = m_ui_d12[slot];
                        m_staged_fg.ui_premul_alpha = false;
                        m_staged_fg.ui_scene_in_hudless = true;
                    }
                    else
                    {
                        m_staged_fg.hudless = m_hudless_d12[slot];
                        m_staged_fg.hudless_format = m_real_format;
                        m_staged_fg.ui.Reset();
                        m_staged_fg.ui_premul_alpha = false;
                        m_staged_fg.ui_scene_in_hudless = false;
                    }
                    m_staged_fg.display_width = m_display_w;
                    m_staged_fg.display_height = m_display_h;
                }
                m_hudless_armed.store(false, std::memory_order_release);
                m_hudless_miss_frames = 0;
                if (m_cb.log && m_hudless_cap_logs < 3)
                {
                    ++m_hudless_cap_logs;
                    const char *mode_str = used_sdr_redirect ? "sdr_ui_redirect"
                                         : (used_srv0_ui ? "srv1_ui_sep"
                                         : (used_srv1_yflip ? "srv1_yflip" : "bb_copy"));
                    std::string msg = std::string("d3d12_proxy_hudless captured n=") +
                                      std::to_string(m_hudless_cap_logs) +
                                      " api=" + (indexed ? "ix" : "dr") +
                                      " mode=" + mode_str +
                                      " slot=" + std::to_string(slot) +
                                      " size=" + std::to_string(m_display_w) + "x" +
                                      std::to_string(m_display_h) +
                                      " fmt=" + std::to_string(static_cast<unsigned>(m_real_format));
                    if (used_srv0_ui)
                        msg += " ui_fmt=" + std::to_string(static_cast<unsigned>(logged_ui_fmt));
                    m_cb.log(msg);
                }
            }

            HRESULT init(
                IDXGIFactory2 *factory,
                OrigCreateSwapChainForHwndFn orig_create_fn,
                ID3D11Device *d11_device,
                HWND hwnd,
                const DXGI_SWAP_CHAIN_DESC1 *req_desc,
                const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreen_desc,
                IDXGIOutput *restrict_to_output,
                const CreateCallbacks &callbacks)
            {
                if (factory == nullptr || orig_create_fn == nullptr || d11_device == nullptr ||
                    hwnd == nullptr || req_desc == nullptr ||
                    req_desc->Width == 0 || req_desc->Height == 0)
                {
                    return E_INVALIDARG;
                }
                m_hwnd = hwnd;
                m_cb = callbacks;
                m_streamline_mode = (callbacks.streamline.create_swapchain != nullptr);
                m_reflex_mode = !m_streamline_mode &&
                                (callbacks.reflex.on_present_pre != nullptr ||
                                 callbacks.reflex.on_present_post != nullptr ||
                                 callbacks.reflex.on_resize != nullptr);
                m_ffx_fg_mode = false;

                // 2026-12-20（Stage B，SDS §3.2）：Phase 1 锁外完成 D3D11/D3D12 设备准备与
                // Streamline 升级建链（回调可能重入 DXGI 工厂钩子或做文件/模块初始化，不能持 m_mutex）。
                ComPtr<IDXGIDevice> dxgi_dev;
                if (FAILED(d11_device->QueryInterface(IID_PPV_ARGS(&dxgi_dev))) || !dxgi_dev)
                    return E_FAIL;
                ComPtr<IDXGIAdapter> adapter;
                if (FAILED(dxgi_dev->GetAdapter(&adapter)) || !adapter)
                    return E_FAIL;
                if (FAILED(d11_device->QueryInterface(IID_PPV_ARGS(&m_d11_dev))) || !m_d11_dev)
                    return E_FAIL;
                if (FAILED(m_d11_dev.As(&m_d11_dev5)) || !m_d11_dev5)
                    return E_FAIL;
                m_d11_dev->GetImmediateContext(&m_d11_ctx);
                if (!m_d11_ctx || FAILED(m_d11_ctx.As(&m_d11_ctx4)) || !m_d11_ctx4)
                    return E_FAIL;

                if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0,
                                             IID_PPV_ARGS(&m_d12_dev))) ||
                    !m_d12_dev)
                    return E_FAIL;

                // 查询 tearing 支持（在 Phase 1 完成，供 d12_desc 与后续建链共用）。
                bool allow_tearing = false;
                ComPtr<IDXGIFactory5> f5;
                if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&f5))) && f5)
                {
                    BOOL support = FALSE;
                    if (SUCCEEDED(f5->CheckFeatureSupport(
                            DXGI_FEATURE_PRESENT_ALLOW_TEARING, &support, sizeof(support))))
                        allow_tearing = (support != FALSE);
                }

                // 按游戏请求参数构建真实 D3D12 Flip SwapChain 描述（保留 _SRGB 映射）。
                m_game_desc1 = *req_desc;
                DXGI_SWAP_CHAIN_DESC1 d12_desc = *req_desc;
                d12_desc.Format = sanitize_swapchain_format(req_desc->Format);
                d12_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                d12_desc.SampleDesc.Count = 1;
                d12_desc.SampleDesc.Quality = 0;
                d12_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                const UINT req_bc = req_desc->BufferCount == 0 ? 3u : req_desc->BufferCount;
                // 2026-12-20：Flip-Discard 双缓冲在无 VSync 下会频繁等待 DWM 释放后缓冲，
                // 这里强制至少 3 缓冲以消除 Present 排队停顿。
                d12_desc.BufferCount = std::clamp(std::max<UINT>(req_bc, 3u), 3u, 16u);
                if (allow_tearing)
                    d12_desc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
                else
                    d12_desc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

                if (m_streamline_mode)
                {
                    // Streamline 模式：由升级回调产出 proxy 设备/队列/工厂与真实交换链；
                    // 禁止 fresh_factory 兜底（Streamline 只认升级后的工厂与代理队列）。
                    ID3D12Device *proxy_d12 = nullptr;
                    ID3D12CommandQueue *proxy_queue = nullptr;
                    IDXGIFactory2 *proxy_factory = nullptr;
                    IDXGISwapChain1 *sc1 = nullptr;
                    HRESULT out_hr = E_FAIL;
                    const bool ok = callbacks.streamline.create_swapchain(
                        callbacks.streamline.user, factory, m_d12_dev.Get(), &d12_desc, hwnd,
                        fullscreen_desc, restrict_to_output, &proxy_d12, &proxy_queue,
                        &proxy_factory, &sc1, &out_hr);
                    ComPtr<ID3D12Device> local_proxy_d12;
                    ComPtr<ID3D12CommandQueue> local_proxy_queue;
                    ComPtr<IDXGIFactory2> local_proxy_factory;
                    ComPtr<IDXGISwapChain1> local_sc1;
                    local_proxy_d12.Attach(proxy_d12);
                    local_proxy_queue.Attach(proxy_queue);
                    local_proxy_factory.Attach(proxy_factory);
                    local_sc1.Attach(sc1);
                    if (!ok || FAILED(out_hr) || !local_proxy_d12 || !local_proxy_queue ||
                        !local_proxy_factory || !local_sc1)
                    {
                        return FAILED(out_hr) ? out_hr : E_FAIL;
                    }
                    ComPtr<IDXGISwapChain4> local_sc4;
                    const HRESULT qi_hr = local_sc1.As(&local_sc4);
                    if (FAILED(qi_hr) || !local_sc4)
                        return FAILED(qi_hr) ? qi_hr : E_FAIL;
                    m_d12_dev_proxy.Attach(local_proxy_d12.Detach());
                    m_present_queue.Attach(local_proxy_queue.Detach());
                    m_proxy_factory.Attach(local_proxy_factory.Detach());
                    m_real_sc.Attach(local_sc4.Detach());
                    // local_sc1 在作用域结束释放其 IDXGISwapChain1 引用；m_real_sc 持有独立引用。
                }
                else
                {
                    // 非 Streamline 模式：保持原逻辑（m_d12_dev 建 PRESENT 队列 + 原工厂 + fresh_factory 兜底）。
                    D3D12_COMMAND_QUEUE_DESC qd {};
                    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
                    qd.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
                    if (FAILED(m_d12_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&m_present_queue))) ||
                        !m_present_queue)
                        return E_FAIL;

                    HRESULT hr = E_FAIL;
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                    // 2026-12-20（Phase 2A）：若启用 Ffx12FrameGen 且运行时就绪，优先创建官方 FFX FG SwapChain；
                    // 任何失败均 fail-open 回落到 Phase 1 普通 D3D12 Flip SwapChain。
                    // 与 Streamline 互斥：Streamline 模式走上方 m_streamline_mode 分支，不进入本块。
                    if (!m_streamline_mode && m_cb.enable_frame_gen && load_fg_runtime_locked())
                    {
                        IDXGISwapChain4 *raw_fg_sc = nullptr;
                        ffxCreateContextDescFrameGenerationSwapChainVersionDX12 sc_ver {};
                        sc_ver.header.type =
                            FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
                        sc_ver.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;
                        ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 sc_desc {};
                        sc_desc.header.type =
                            FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
                        sc_desc.header.pNext = &sc_ver.header;
                        sc_desc.swapchain = &raw_fg_sc;
                        sc_desc.hwnd = hwnd;
                        sc_desc.desc = &d12_desc;
                        sc_desc.fullscreenDesc =
                            const_cast<DXGI_SWAP_CHAIN_FULLSCREEN_DESC *>(fullscreen_desc);
                        sc_desc.dxgiFactory = factory;
                        sc_desc.gameQueue = m_present_queue.Get();

                        bool seh_fault = false;
                        const ffxReturnCode_t rc = seh_ffx_create_context(
                            m_fg_api.create, &m_fg_sc_ctx, &sc_desc.header, &seh_fault);
                        if (rc == FFX_API_RETURN_OK && raw_fg_sc != nullptr)
                        {
                            m_real_sc.Attach(raw_fg_sc);
                            m_fg_sc_active = true;
                            m_fg_ctx_failed = false;
                            // 2026-12-20（Phase 2A 延迟建上下文）：先置位 m_fg_active，确保外层
                            // is_frame_gen_active() 立即为 true 并注册 Ffx12Backend 导出回调。
                            m_fg_active.store(true, std::memory_order_release);
                            hr = S_OK;
                            if (m_cb.log)
                                m_cb.log("d3d12_proxy_fg swapchain_ready=1");
                        }
                        else
                        {
                            m_fg_sc_ctx = nullptr;
                            if (m_cb.log)
                            {
                                m_cb.log("d3d12_proxy_fg swapchain_create_failed rc=" +
                                         std::to_string(static_cast<int>(rc)) +
                                         " seh=" + std::to_string(seh_fault ? 1 : 0) +
                                         " fallback=phase1_passthrough");
                            }
                        }
                    }
#endif
                    if (!m_real_sc && orig_create_fn != nullptr && factory != nullptr)
                    {
                        ComPtr<IDXGISwapChain1> sc1;
                        hr = orig_create_fn(factory, m_present_queue.Get(), hwnd,
                                            &d12_desc, fullscreen_desc, restrict_to_output, &sc1);
                        if (SUCCEEDED(hr) && sc1)
                            hr = sc1.As(&m_real_sc);
                    }
                    if (FAILED(hr) || !m_real_sc)
                    {
                        // 兜底：全新出厂 DXGI 工厂，避免旧工厂上 CreateSwapChainForHwnd
                        // 命中已安装的克隆/Detours 钩子或外部 provider 冲突。
                        ComPtr<IDXGIFactory4> fresh_factory;
                        if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&fresh_factory))) &&
                            fresh_factory)
                        {
                            ComPtr<IDXGISwapChain1> sc1;
                            hr = fresh_factory->CreateSwapChainForHwnd(
                                m_present_queue.Get(), hwnd, &d12_desc,
                                fullscreen_desc, restrict_to_output, &sc1);
                            if (SUCCEEDED(hr) && sc1)
                                hr = sc1.As(&m_real_sc);
                        }
                    }
                    if (FAILED(hr) || !m_real_sc)
                        return FAILED(hr) ? hr : E_FAIL;
                }

                // 2026-12-20（Stage B，SDS §3.2）：Phase 2 持 m_mutex 建共享围栏/事件/命令环
                // （均在原生 m_d12_dev 上）与共享 BackBuffer（GetBuffer/GetCurrentBackBufferIndex 均在 m_real_sc 上）。
                std::lock_guard<std::mutex> lock(m_mutex);

                // 2026-12-20：初始化全屏状态，供窗口化 tearing 判据使用。
                m_fullscreen.store(fullscreen_desc != nullptr && fullscreen_desc->Windowed == FALSE,
                                   std::memory_order_release);
                {
                    BOOL real_fs = FALSE;
                    if (SUCCEEDED(m_real_sc->GetFullscreenState(&real_fs, nullptr)))
                        m_fullscreen.store(real_fs != FALSE, std::memory_order_release);
                }

                // 双独立共享围栏（D3D11.4 ↔ D3D12）：
                // 2026-12-20：D3D11 线程与 D3D12 呈现路径各自信号专用围栏，避免单围栏单调递增竞态。
                if (!create_shared_fence_pair_locked(m_fence12_d11, m_fence11_d11) ||
                    !create_shared_fence_pair_locked(m_fence12_d12, m_fence11_d12))
                    return E_FAIL;

                m_idle_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                // 2026-12-20：v1 自动重置事件与线程停止手动重置事件，供呈现线程 CPU 等待 D3D11 帧完成。
                m_v1_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                m_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                if (m_idle_event == nullptr || m_v1_event == nullptr || m_stop_event == nullptr)
                    return E_FAIL;

                // 4 槽命令环。
                for (CmdSlot &slot : m_slots)
                {
                    slot.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                    if (slot.event == nullptr)
                        return E_FAIL;
                    if (FAILED(m_d12_dev->CreateCommandAllocator(
                            D3D12_COMMAND_LIST_TYPE_DIRECT,
                            IID_PPV_ARGS(&slot.allocator))) ||
                        !slot.allocator ||
                        FAILED(m_d12_dev->CreateCommandList(
                            0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                            slot.allocator.Get(), nullptr,
                            IID_PPV_ARGS(&slot.list))) ||
                        !slot.list ||
                        FAILED(slot.list->Close()))
                    {
                        return E_FAIL;
                    }
                    slot.fence_value = 0;
                }
                m_cursor = 0;
                m_allow_tearing = allow_tearing;

                // 拉取真实 BackBuffer 并创建共享位图。
                if (FAILED(create_shared_backbuffer_locked(req_desc->Format,
                                                           d12_desc.Width,
                                                           d12_desc.Height)))
                    return E_FAIL;
                m_display_w = d12_desc.Width;
                m_display_h = d12_desc.Height;
                m_real_format = d12_desc.Format;
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                // 2026-12-20（Phase 2A 延迟建上下文）：启动期会连续经过 SetColorSpace1 与首次 ResizeBuffers，
                // 延迟到首次真实 Present 时按最终分辨率与 HDR10 状态创建一次，避免重复三次建/毁（每次 ~130 ms）。
#endif

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                // 2026-12-20（Diag 1/256 采样剖析）：初始化 D3D11/D3D12 GPU Timestamp 查询（尽力而为，不阻断创建）。
                {
                    LARGE_INTEGER freq {};
                    if (SUCCEEDED(QueryPerformanceFrequency(&freq)) && freq.QuadPart > 0)
                        m_prof_qpc_freq = static_cast<UINT64>(freq.QuadPart);
                    D3D12_QUERY_HEAP_DESC qhd {};
                    qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
                    qhd.Count = 2;
                    (void)m_d12_dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&m_d12_ts_heap));
                    D3D12_HEAP_PROPERTIES hp {};
                    hp.Type = D3D12_HEAP_TYPE_READBACK;
                    D3D12_RESOURCE_DESC bd {};
                    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    bd.Width = 16;
                    bd.Height = 1;
                    bd.DepthOrArraySize = 1;
                    bd.MipLevels = 1;
                    bd.SampleDesc.Count = 1;
                    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                    (void)m_d12_dev->CreateCommittedResource(
                        &hp, D3D12_HEAP_FLAG_NONE, &bd,
                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                        IID_PPV_ARGS(&m_d12_ts_readback));
                    (void)m_present_queue->GetTimestampFrequency(&m_d12_ts_freq);
                }
#endif

                // 2026-12-23（FFX FG 重塑）：仅纯 FFX-FG 交换链（非 Streamline / 非 Reflex）走同步 Present 路径，
                // 与 Ffx12Backend 的同步超分配合保证 FG 输入/输出同帧对齐。
                m_ffx_fg_mode = (!m_streamline_mode && m_fg_sc_active);
                if (m_cb.log)
                {
                    m_cb.log("d3d12_proxy_swapchain created size=" +
                             std::to_string(d12_desc.Width) + "x" +
                             std::to_string(d12_desc.Height) +
                             " format=" + std::to_string(static_cast<unsigned>(req_desc->Format)) +
                             " real_format=" +
                             std::to_string(static_cast<unsigned>(d12_desc.Format)) +
                             " buffers=" + std::to_string(d12_desc.BufferCount) +
                             " mode=" + (m_streamline_mode ? "streamline" :
                                         (m_ffx_fg_mode ? "ffx_fg" :
                                          (m_reflex_mode ? "1copy_reflex" : "1copy"))) +
                             " tearing=" + std::to_string(allow_tearing ? 1 : 0) +
                             " fs=" + std::to_string(m_fullscreen.load(std::memory_order_acquire) ? 1 : 0) +
                             " req_se=" + std::to_string(static_cast<unsigned>(req_desc->SwapEffect)) +
                             " req_flags=" + std::to_string(req_desc->Flags));
                }
                if (!m_streamline_mode && !m_reflex_mode && !m_ffx_fg_mode)
                {
                    // 2026-12-20（异步呈现线程）：启动后 D3D12 拷贝与 Present 不再阻塞游戏 D3D11 渲染线程。
                    // Streamline 模式必须同步 Present（pre → copy → Present → post），不启动后台线程。
                    // 2026-12-21（NGX Reflex 代理补齐）：Reflex 激活时也需同步 Present，
                    // 保证 PresentStart/PresentEnd 严格包裹真实 m_real_sc->Present 且 NvAPI_D3D_Sleep 落在游戏渲染线程。
                    // 2026-12-23（FFX FG 重塑）：FFX FG 模式同样同步 Present（configure/PrepareV2/Present 同帧）。
                    m_worker_stop.store(false, std::memory_order_release);
                    m_worker_busy = false;
                    ResetEvent(m_stop_event);
                    m_worker_thread = CreateThread(nullptr, 0, &SwapChainProxy::worker_thread_proc, this, 0, nullptr);
                    if (m_worker_thread == nullptr)
                        return E_FAIL;
                    // 2026-12-20：呈现线程绝大部分时间在睡眠等 GPU/CV，仅执行 ~45 us CPU 提交；
                    // 提高优先级避免游戏 CPU 繁忙时被调度延迟 0.2-0.5 ms 导致帧时间小锯齿。
                    (void)SetThreadPriority(m_worker_thread, THREAD_PRIORITY_HIGHEST);
                }
                else
                {
                    m_worker_stop.store(false, std::memory_order_release);
                    m_worker_busy = false;
                    m_worker_thread = nullptr;
                }
                m_streamline_ready = m_streamline_mode;
                m_init_ok = true;
                {
                    std::lock_guard<std::mutex> lc(g_active_proxy_lifecycle_mutex);
                    g_active_proxy.store(this, std::memory_order_release);
                }
                if (m_reflex_mode && m_cb.reflex.on_resize != nullptr && m_real_sc)
                    m_cb.reflex.on_resize(m_real_sc.Get());
                return S_OK;
            }

            // 2026-12-21（退出期前置清理）：无锁 CAS 递增引用计数，避免已归零对象被复活。
            bool try_add_ref() noexcept
            {
                ULONG cur = m_ref.load(std::memory_order_acquire);
                while (cur != 0)
                {
                    if (m_ref.compare_exchange_weak(
                            cur, cur + 1, std::memory_order_acq_rel, std::memory_order_acquire))
                        return true;
                }
                return false;
            }

            // 2026-12-21（退出期前置清理）：在宿主 ExitProcess 进入 LdrShutdownProcess 之前执行，
            // 无 loader lock 约束下按与正常 destroy 相同的顺序释放全部 COM/Streamline/NGX 资源，
            // 但不 delete 代理对象本身（引用计数由调用方 try_add_ref/Release 配对维护）。
            // before_d3d12_release 在释放 m_real_sc/m_d12_dev 之前调用，供 Streamline 在设备仍存活时
            // 执行 slShutdown()（遵循官方契约，避免释放设备后 slShutdown 访问悬空设备导致堆损坏）。
            void shutdown_before_process_exit_member(void (*before_d3d12_release)())
            {
                if (m_torn_down.exchange(true, std::memory_order_acq_rel))
                    return;
                if (m_streamline_mode && m_streamline_ready &&
                    m_cb.streamline.on_suspend_pre != nullptr)
                {
                    m_cb.streamline.on_suspend_pre(m_cb.streamline.user, this, "process_exit");
                }
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    stop_present_thread_locked();
                    (void)wait_idle_locked();
                }
                if (m_streamline_mode && m_streamline_ready &&
                    m_cb.streamline.on_destroy != nullptr)
                {
                    m_cb.streamline.on_destroy(m_cb.streamline.user, this);
                }
                if (m_init_ok && !m_on_destroy_called && m_cb.on_destroy != nullptr)
                {
                    m_on_destroy_called = true;
                    m_cb.on_destroy();
                }
                if (before_d3d12_release != nullptr)
                    before_d3d12_release();
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    {
                        std::lock_guard<std::mutex> fg_lock(m_fg_stage_mutex);
                        m_staged_fg = {};
                    }
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                    m_fg_active.store(false, std::memory_order_release);
                    destroy_fg_context_locked();
                    destroy_fg_swapchain_context_locked();
#endif
                    destroy_release_all();
                }
            }

            // ---- IUnknown ----
            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
            {
                if (ppv == nullptr)
                    return E_POINTER;
                *ppv = nullptr;
                if (riid == __uuidof(IUnknown) ||
                    riid == __uuidof(IDXGIObject) ||
                    riid == __uuidof(IDXGIDeviceSubObject) ||
                    riid == __uuidof(IDXGISwapChain) ||
                    riid == __uuidof(IDXGISwapChain1) ||
                    riid == __uuidof(IDXGISwapChain2) ||
                    riid == __uuidof(IDXGISwapChain3) ||
                    riid == __uuidof(IDXGISwapChain4))
                {
                    *ppv = static_cast<IDXGISwapChain4 *>(this);
                    AddRef();
                    return S_OK;
                }
                return E_NOINTERFACE;
            }

            ULONG STDMETHODCALLTYPE AddRef() override
            {
                return m_ref.fetch_add(1, std::memory_order_relaxed) + 1;
            }

            ULONG STDMETHODCALLTYPE Release() override
            {
                const ULONG r = m_ref.fetch_sub(1, std::memory_order_acq_rel) - 1;
                if (r == 0)
                    delete this;
                return r;
            }

            // ---- IDXGIObject ----
            HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID name, UINT data_size, const void *data) override
            {
                return m_real_sc ? m_real_sc->SetPrivateData(name, data_size, data) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID name, const IUnknown *unk) override
            {
                return m_real_sc ? m_real_sc->SetPrivateDataInterface(name, unk) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID name, UINT *data_size, void *data) override
            {
                return m_real_sc ? m_real_sc->GetPrivateData(name, data_size, data) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void **ppParent) override
            {
                return m_real_sc ? m_real_sc->GetParent(riid, ppParent) : E_FAIL;
            }

            // ---- IDXGIDeviceSubObject ----
            HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void **ppDevice) override
            {
                if (m_d11_dev)
                    return m_d11_dev->QueryInterface(riid, ppDevice);
                return E_FAIL;
            }

            // ---- IDXGISwapChain ----
            HRESULT STDMETHODCALLTYPE Present(UINT sync_interval, UINT flags) override
            {
                return present_locked(sync_interval, flags, nullptr, false);
            }

            HRESULT STDMETHODCALLTYPE GetBuffer(UINT buffer, REFIID riid, void **ppSurface) override
            {
                if (ppSurface == nullptr)
                    return E_POINTER;
                *ppSurface = nullptr;
                if (buffer == 0 && m_bb_d11)
                    return m_bb_d11->QueryInterface(riid, ppSurface);
                return DXGI_ERROR_INVALID_CALL;
            }

            HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL fullscreen, IDXGIOutput *target) override
            {
                const bool sl = m_streamline_mode;
                if (sl && m_cb.streamline.on_suspend_pre != nullptr)
                    m_cb.streamline.on_suspend_pre(m_cb.streamline.user, this, "set_fullscreen_state");
                HRESULT hr = E_FAIL;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_real_sc)
                    {
                        drain_present_thread_locked();
                        hr = m_real_sc->SetFullscreenState(fullscreen, target);
                        if (SUCCEEDED(hr))
                            m_fullscreen.store(fullscreen != FALSE, std::memory_order_release);
                    }
                }
                if (sl && m_cb.streamline.on_state_post != nullptr)
                    m_cb.streamline.on_state_post(m_cb.streamline.user, this, SUCCEEDED(hr), 0, 0, 0);
                return hr;
            }

            HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL *fullscreen, IDXGIOutput **target) override
            {
                if (!m_real_sc)
                    return E_FAIL;
                if (fullscreen != nullptr)
                    *fullscreen = m_fullscreen.load(std::memory_order_acquire) ? TRUE : FALSE;
                if (target != nullptr)
                {
                    *target = nullptr;
                    return m_real_sc->GetFullscreenState(nullptr, target);
                }
                return S_OK;
            }

            HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC *desc) override
            {
                if (desc == nullptr)
                    return E_POINTER;
                std::memset(desc, 0, sizeof(*desc));
                if (!m_real_sc)
                    return E_FAIL;
                DXGI_SWAP_CHAIN_DESC1 real1 {};
                if (FAILED(m_real_sc->GetDesc1(&real1)))
                    return E_FAIL;
                std::memset(desc, 0, sizeof(*desc));
                desc->BufferDesc.Width = m_game_desc1.Width;
                desc->BufferDesc.Height = m_game_desc1.Height;
                desc->BufferDesc.RefreshRate.Numerator = 0;
                desc->BufferDesc.RefreshRate.Denominator = 0;
                desc->BufferDesc.Format = m_game_desc1.Format;
                desc->BufferDesc.ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED;
                desc->BufferDesc.Scaling = DXGI_MODE_SCALING_UNSPECIFIED;
                desc->SampleDesc = m_game_desc1.SampleDesc;
                desc->BufferUsage = m_game_desc1.BufferUsage;
                desc->BufferCount = m_game_desc1.BufferCount;
                desc->OutputWindow = m_hwnd;
                desc->Windowed = m_fullscreen.load(std::memory_order_acquire) ? FALSE : TRUE;
                desc->SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
                desc->Flags = 0;
                return S_OK;
            }

            HRESULT STDMETHODCALLTYPE ResizeBuffers(
                UINT buffer_count, UINT width, UINT height,
                DXGI_FORMAT new_format, UINT swap_chain_flags) override
            {
                const bool sl = m_streamline_mode;
                if (sl && m_cb.streamline.on_suspend_pre != nullptr)
                    m_cb.streamline.on_suspend_pre(m_cb.streamline.user, this, "resize_buffers");
                HRESULT hr = E_FAIL;
                std::uint32_t post_w = 0;
                std::uint32_t post_h = 0;
                std::uint32_t post_fmt = 0;
                ComPtr<IDXGISwapChain4> reflex_sc;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (!m_real_sc)
                    {
                        hr = E_FAIL;
                    }
                    else if (!wait_idle_locked())
                    {
                        hr = E_FAIL;
                    }
                    else
                    {
                        const DXGI_FORMAT game_fmt = (new_format == DXGI_FORMAT_UNKNOWN)
                            ? m_game_desc1.Format
                            : new_format;
                        const DXGI_FORMAT real_fmt = sanitize_swapchain_format(game_fmt);
                        const UINT req_bc = (buffer_count == 0) ? m_game_desc1.BufferCount : buffer_count;
                        const UINT real_count = std::clamp(std::max<UINT>(req_bc, 3u), 3u, 16u);
                        UINT real_flags = swap_chain_flags;
                        if (m_allow_tearing)
                            real_flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
                        release_backbuffers_locked();
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                        destroy_fg_context_locked();
#endif
                        hr = m_real_sc->ResizeBuffers(
                            real_count, width, height, real_fmt, real_flags);
                        if (SUCCEEDED(hr))
                        {
                            DXGI_SWAP_CHAIN_DESC1 real1 {};
                            if (FAILED(m_real_sc->GetDesc1(&real1)))
                            {
                                hr = E_FAIL;
                            }
                            else
                            {
                                m_game_desc1.Width = real1.Width;
                                m_game_desc1.Height = real1.Height;
                                m_game_desc1.Format = game_format_from_real(real1.Format, game_fmt);
                                m_game_desc1.BufferCount = real1.BufferCount;
                                m_game_desc1.Flags = swap_chain_flags;
                                m_display_w = real1.Width;
                                m_display_h = real1.Height;
                                m_real_format = real1.Format;
                                if (FAILED(create_shared_backbuffer_locked(
                                        m_game_desc1.Format, real1.Width, real1.Height)))
                                {
                                    hr = E_FAIL;
                                }
                                else
                                {
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                                    // 2026-12-20（Phase 2A 延迟建上下文）：Resize 后不立即重建，交由下次真实 Present 触发一次创建；
                                    // 保持 m_fg_active 与交换链存活状态一致，避免丢弃重建前首帧已导出的 m_staged_fg。
                                    m_fg_ctx_failed = false;
                                    m_fg_active.store(m_fg_sc_active, std::memory_order_release);
#endif
                                    if (m_cb.on_size)
                                        m_cb.on_size(real1.Width, real1.Height);
                                    post_w = real1.Width;
                                    post_h = real1.Height;
                                    post_fmt = static_cast<std::uint32_t>(real1.Format);
                                    hr = S_OK;
                                    if (m_reflex_mode)
                                        reflex_sc = m_real_sc;
                                }
                            }
                        }
                    }
                }
                if (sl && m_cb.streamline.on_state_post != nullptr)
                    m_cb.streamline.on_state_post(m_cb.streamline.user, this, SUCCEEDED(hr),
                                                  post_w, post_h, post_fmt);
                if (m_reflex_mode && SUCCEEDED(hr) && reflex_sc &&
                    m_cb.reflex.on_resize != nullptr)
                    m_cb.reflex.on_resize(reflex_sc.Get());
                return hr;
            }

            HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC *new_target) override
            {
                const bool sl = m_streamline_mode;
                if (sl && m_cb.streamline.on_suspend_pre != nullptr)
                    m_cb.streamline.on_suspend_pre(m_cb.streamline.user, this, "resize_target");
                HRESULT hr = E_FAIL;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_real_sc)
                    {
                        drain_present_thread_locked();
                        hr = m_real_sc->ResizeTarget(new_target);
                    }
                }
                if (sl && m_cb.streamline.on_state_post != nullptr)
                    m_cb.streamline.on_state_post(m_cb.streamline.user, this, SUCCEEDED(hr), 0, 0, 0);
                return hr;
            }
            HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput **output) override
            {
                return m_real_sc ? m_real_sc->GetContainingOutput(output) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS *stats) override
            {
                return m_real_sc ? m_real_sc->GetFrameStatistics(stats) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT *last_present_count) override
            {
                return m_real_sc ? m_real_sc->GetLastPresentCount(last_present_count) : E_FAIL;
            }

            // ---- IDXGISwapChain1 ----
            HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1 *desc) override
            {
                if (desc == nullptr)
                    return E_POINTER;
                if (!m_real_sc || FAILED(m_real_sc->GetDesc1(desc)))
                    return E_FAIL;
                desc->Format = m_game_desc1.Format;
                desc->BufferCount = m_game_desc1.BufferCount;
                return S_OK;
            }
            HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC *desc) override
            {
                return m_real_sc ? m_real_sc->GetFullscreenDesc(desc) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetHwnd(HWND *hwnd) override
            {
                if (hwnd != nullptr)
                {
                    *hwnd = m_hwnd;
                    return S_OK;
                }
                return E_POINTER;
            }
            HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID riid, void **ppUnk) override
            {
                if (ppUnk != nullptr)
                    *ppUnk = nullptr;
                return E_NOINTERFACE;
            }
            HRESULT STDMETHODCALLTYPE Present1(
                UINT sync_interval, UINT present_flags,
                const DXGI_PRESENT_PARAMETERS *params) override
            {
                return present_locked(sync_interval, present_flags, params, true);
            }
            BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override
            {
                return m_real_sc ? m_real_sc->IsTemporaryMonoSupported() : FALSE;
            }
            HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput **output) override
            {
                return m_real_sc ? m_real_sc->GetRestrictToOutput(output) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA *color) override
            {
                return m_real_sc ? m_real_sc->SetBackgroundColor(color) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA *color) override
            {
                return m_real_sc ? m_real_sc->GetBackgroundColor(color) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION rotation) override
            {
                return m_real_sc ? m_real_sc->SetRotation(rotation) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION *rotation) override
            {
                return m_real_sc ? m_real_sc->GetRotation(rotation) : E_FAIL;
            }

            // ---- IDXGISwapChain2 ----
            HRESULT STDMETHODCALLTYPE SetSourceSize(UINT w, UINT h) override
            {
                return m_real_sc ? m_real_sc->SetSourceSize(w, h) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetSourceSize(UINT *w, UINT *h) override
            {
                return m_real_sc ? m_real_sc->GetSourceSize(w, h) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT max_latency) override
            {
                return m_real_sc ? m_real_sc->SetMaximumFrameLatency(max_latency) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *max_latency) override
            {
                return m_real_sc ? m_real_sc->GetMaximumFrameLatency(max_latency) : E_FAIL;
            }
            HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override
            {
                return m_real_sc ? m_real_sc->GetFrameLatencyWaitableObject() : nullptr;
            }
            HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F *matrix) override
            {
                return m_real_sc ? m_real_sc->SetMatrixTransform(matrix) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F *matrix) override
            {
                return m_real_sc ? m_real_sc->GetMatrixTransform(matrix) : E_FAIL;
            }

            // ---- IDXGISwapChain3 ----
            UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override
            {
                return 0;
            }
            HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(
                DXGI_COLOR_SPACE_TYPE color_space, UINT *support) override
            {
                return m_real_sc ? m_real_sc->CheckColorSpaceSupport(color_space, support) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE color_space) override
            {
                const bool sl = m_streamline_mode;
                if (sl && m_cb.streamline.on_suspend_pre != nullptr)
                    m_cb.streamline.on_suspend_pre(m_cb.streamline.user, this, "set_color_space1");
                HRESULT hr = E_FAIL;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_real_sc)
                    {
                        drain_present_thread_locked();
                        hr = m_real_sc->SetColorSpace1(color_space);
                        if (SUCCEEDED(hr))
                        {
                            const bool hdr10 =
                                (color_space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
                                 color_space == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020);
                            m_hdr10.store(hdr10, std::memory_order_release);
                            if (m_cb.log && m_last_logged_color_space != static_cast<int>(color_space))
                            {
                                m_last_logged_color_space = static_cast<int>(color_space);
                                m_cb.log("d3d12_proxy_colorspace cs=" +
                                         std::to_string(static_cast<int>(color_space)) +
                                         " hdr10=" + std::to_string(hdr10 ? 1 : 0));
                            }
                            if (m_cb.on_hdr)
                                m_cb.on_hdr(hdr10);
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                            // 2026-12-20（Phase 2A 延迟建上下文）：HDR10/SDR 切换时仅销毁旧上下文并清除失败标记，
                            // 由下次真实 Present 按新 HDR 状态重建一次，避免启动期重复建/毁。
                            if (m_fg_sc_active)
                            {
                                if (m_fg_ctx != nullptr && m_fg_ctx_hdr10 != hdr10)
                                    destroy_fg_context_locked();
                                m_fg_ctx_failed = false;
                                m_fg_active.store(true, std::memory_order_release);
                            }
#endif
                        }
                    }
                }
                if (sl && m_cb.streamline.on_state_post != nullptr)
                    m_cb.streamline.on_state_post(m_cb.streamline.user, this, SUCCEEDED(hr), 0, 0, 0);
                return hr;
            }
            HRESULT STDMETHODCALLTYPE ResizeBuffers1(
                UINT buffer_count, UINT width, UINT height,
                DXGI_FORMAT format, UINT swap_chain_flags,
                const UINT *creation_node_mask,
                IUnknown *const *present_queue) override
            {
                // 强制回落到通用 ResizeBuffers（我们的 PRESENT 队列始终是根显式队列）。
                (void)creation_node_mask;
                (void)present_queue;
                return ResizeBuffers(buffer_count, width, height, format, swap_chain_flags);
            }

            // ---- IDXGISwapChain4 ----
            HRESULT STDMETHODCALLTYPE SetHDRMetaData(
                DXGI_HDR_METADATA_TYPE type, UINT size, void *metadata) override
            {
                const bool sl = m_streamline_mode;
                if (sl && m_cb.streamline.on_suspend_pre != nullptr)
                    m_cb.streamline.on_suspend_pre(m_cb.streamline.user, this, "set_hdr_metadata");
                HRESULT hr = E_FAIL;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_real_sc)
                    {
                        drain_present_thread_locked();
                        hr = m_real_sc->SetHDRMetaData(type, size, metadata);
                    }
                }
                if (sl && m_cb.streamline.on_state_post != nullptr)
                    m_cb.streamline.on_state_post(m_cb.streamline.user, this, SUCCEEDED(hr), 0, 0, 0);
                return hr;
            }

            ID3D12Device *d12_device_borrowed() const
            {
                return m_d12_dev.Get();
            }

            bool get_d12_completed_value(std::uint64_t &out) noexcept
            {
                if (!m_streamline_mode || !m_fence12_d12)
                    return false;
                out = m_fence12_d12->GetCompletedValue();
                return true;
            }

            void detach_for_process_exit() noexcept
            {
                detach_com_on_process_exit();
            }

        private:
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
            // 2026-12-20（Phase 2A）：优先借用进程内已加载的 FG DLL（兼容 OptiScaler Hook），
            // 否则按桥目录/AMD/OptiScaler/系统路径 LoadLibraryW。
            bool load_fg_runtime_locked()
            {
                if (m_fg_api.module != nullptr && m_fg_api.create != nullptr)
                    return true;
                auto try_bind = [this](HMODULE mod, bool owned, const char *how) -> bool
                {
                    if (mod == nullptr)
                        return false;
                    auto p_create = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(mod, "ffxCreateContext"));
                    auto p_destroy = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(mod, "ffxDestroyContext"));
                    auto p_dispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(mod, "ffxDispatch"));
                    auto p_query = reinterpret_cast<PfnFfxQuery>(GetProcAddress(mod, "ffxQuery"));
                    auto p_configure = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(mod, "ffxConfigure"));
                    if (!p_create || !p_destroy || !p_dispatch || !p_query || !p_configure)
                    {
                        if (owned)
                            FreeLibrary(mod);
                        return false;
                    }
                    m_fg_api.module = mod;
                    m_fg_api.owned = owned;
                    m_fg_api.create = p_create;
                    m_fg_api.destroy = p_destroy;
                    m_fg_api.dispatch = p_dispatch;
                    m_fg_api.query = p_query;
                    m_fg_api.configure = p_configure;
                    if (m_cb.log)
                        m_cb.log(std::string("d3d12_proxy_fg runtime=") + how);
                    return true;
                };

                if (try_bind(GetModuleHandleW(L"amd_fidelityfx_framegeneration_dx12.dll"), false, "borrowed_fg"))
                    return true;

                std::vector<std::filesystem::path> candidates;
                if (!m_cb.fg_dll_dir.empty())
                {
                    const std::filesystem::path base(m_cb.fg_dll_dir);
                    candidates.push_back(base / L"amd_fidelityfx_framegeneration_dx12.dll");
                    candidates.push_back(base.parent_path() / L"AMD" / L"amd_fidelityfx_framegeneration_dx12.dll");
                    candidates.push_back(base.parent_path() / L"OptiScaler" / L"amd_fidelityfx_framegeneration_dx12.dll");
                }
                candidates.push_back(L"amd_fidelityfx_framegeneration_dx12.dll");
                for (const std::filesystem::path &path : candidates)
                {
                    HMODULE mod = LoadLibraryW(path.c_str());
                    if (try_bind(mod, true, "loaded_fg"))
                        return true;
                }
                if (try_bind(GetModuleHandleW(L"amd_fidelityfx_loader_dx12.dll"), false, "borrowed_loader"))
                    return true;
                if (m_cb.log)
                    m_cb.log("d3d12_proxy_fg runtime=missing fallback=phase1_passthrough");
                return false;
            }

            bool create_fg_context_locked(UINT width, UINT height, DXGI_FORMAT real_fmt, bool hdr10)
            {
                if (!m_fg_sc_active || !m_d12_dev || !m_fg_api.create || !m_fg_api.configure ||
                    width == 0 || height == 0)
                    return false;
                destroy_fg_context_locked();

                // 枚举并记录可用的 FG 版本（如 4.0.2 / 3.1.6）。
                if (m_fg_api.query != nullptr)
                {
                    std::uint64_t count = 0;
                    ffxQueryDescGetVersions q {};
                    q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
                    q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
                    q.device = m_d12_dev.Get();
                    q.outputCount = &count;
                    if (m_fg_api.query(nullptr, &q.header) == FFX_API_RETURN_OK && count > 0 && count <= 32)
                    {
                        std::vector<std::uint64_t> ids(static_cast<std::size_t>(count));
                        std::vector<const char *> names(static_cast<std::size_t>(count));
                        q.versionIds = ids.data();
                        q.versionNames = names.data();
                        if (m_fg_api.query(nullptr, &q.header) == FFX_API_RETURN_OK && m_cb.log)
                        {
                            std::string list;
                            for (std::uint64_t i = 0; i < count; ++i)
                            {
                                if (i > 0)
                                    list += ",";
                                list += (names[static_cast<std::size_t>(i)] != nullptr)
                                    ? names[static_cast<std::size_t>(i)]
                                    : "?";
                            }
                            m_cb.log("d3d12_proxy_fg versions=" + list);
                        }
                    }
                }

                ffxCreateBackendDX12Desc backend_desc {};
                backend_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
                backend_desc.device = m_d12_dev.Get();

                ffxCreateContextDescFrameGenerationVersion fg_ver {};
                fg_ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
                fg_ver.header.pNext = &backend_desc.header;
                fg_ver.version = FFX_FRAMEGENERATION_VERSION;

                ffxCreateContextDescFrameGeneration fg_desc {};
                fg_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
                fg_desc.header.pNext = &fg_ver.header;
                fg_desc.displaySize = { width, height };
                fg_desc.maxRenderSize = { width, height };
                fg_desc.backBufferFormat = ffxApiGetSurfaceFormatDX12(real_fmt);
                // 2026-12-23（Phase 2B 恢复）：HUDLess 纹理格式与交换链 backBufferFormat 完全一致，
                // 无需额外 B8G8R8A8->R8G8B8A8 格式重映射。
                m_fg_hudless_expected_fmt = real_fmt;
                fg_desc.flags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED |
                                (hdr10 ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0u);

                bool seh_fault = false;
                const ffxReturnCode_t rc = seh_ffx_create_context(
                    m_fg_api.create, &m_fg_ctx, &fg_desc.header, &seh_fault);
                if (rc != FFX_API_RETURN_OK || m_fg_ctx == nullptr)
                {
                    m_fg_ctx = nullptr;
                    m_fg_active.store(false, std::memory_order_release);
                    if (m_cb.log)
                    {
                        m_cb.log("d3d12_proxy_fg context_create_failed rc=" +
                                 std::to_string(static_cast<int>(rc)) +
                                 " seh=" + std::to_string(seh_fault ? 1 : 0));
                    }
                    return false;
                }
                m_fg_ctx_hdr10 = hdr10;
                m_fg_frame_id = 0;
                m_fg_configured_enabled = false;
                m_fg_last_dispatched_frame_id.store(0, std::memory_order_release);
                m_fg_active.store(true, std::memory_order_release);
                if (m_cb.log)
                {
                    m_cb.log("d3d12_proxy_fg context_ready=1 size=" +
                             std::to_string(width) + "x" + std::to_string(height) +
                             " fmt=" + std::to_string(static_cast<unsigned>(real_fmt)) +
                             " hdr10=" + std::to_string(hdr10 ? 1 : 0));
                }
                return true;
            }

            // 2026-12-23（独立 UI 合成）：注销已注册的独立 UI 资源，避免交换链在 Resize/Destroy/回退帧持悬空指针。
            void unregister_fg_ui_locked()
            {
                if (!m_fg_ui_registered)
                    return;
                if (m_fg_sc_ctx != nullptr && m_fg_api.configure != nullptr)
                {
                    ffxConfigureDescFrameGenerationSwapChainRegisterUiResourceDX12 ui_reg {};
                    ui_reg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_REGISTERUIRESOURCE_DX12;
                    ui_reg.uiResource = FfxApiResource {};
                    ui_reg.flags = 0;
                    (void)m_fg_api.configure(&m_fg_sc_ctx, &ui_reg.header);
                }
                m_fg_ui_registered = false;
            }

            void destroy_fg_context_locked()
            {
                unregister_fg_ui_locked();
                if (m_fg_ctx == nullptr)
                {
                    m_fg_configured_enabled = false;
                    m_fg_last_dispatched_frame_id.store(0, std::memory_order_release);
                    return;
                }
                // 2026-12-20：按 AMD SDK 关停规范，销毁 FG 上下文前仅在当前已启用时 Configure(enabled=false)
                // 等待在途任务，避免禁用态重复递增 frameID。
                if (m_fg_configured_enabled && m_fg_api.configure != nullptr && m_real_sc)
                {
                    ffxConfigureDescFrameGeneration cfg {};
                    cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
                    cfg.swapChain = m_real_sc.Get();
                    cfg.frameGenerationEnabled = false;
                    cfg.frameID = ++m_fg_frame_id;
                    (void)m_fg_api.configure(&m_fg_ctx, &cfg.header);
                }
                m_fg_configured_enabled = false;
                m_fg_last_dispatched_frame_id.store(0, std::memory_order_release);
                if (m_fg_api.destroy != nullptr)
                    (void)m_fg_api.destroy(&m_fg_ctx, nullptr);
                m_fg_ctx = nullptr;
            }

            void destroy_fg_swapchain_context_locked()
            {
                if (m_fg_sc_ctx != nullptr && m_fg_api.destroy != nullptr)
                    (void)m_fg_api.destroy(&m_fg_sc_ctx, nullptr);
                m_fg_sc_ctx = nullptr;
                m_fg_sc_active = false;
            }

            static ffxReturnCode_t fg_dispatch_callback(
                ffxDispatchDescFrameGeneration *params,
                void *user_ctx)
            {
                if (params == nullptr || user_ctx == nullptr)
                    return FFX_API_RETURN_ERROR;
                SwapChainProxy *self = static_cast<SwapChainProxy *>(user_ctx);
                if (self->m_fg_ctx == nullptr || self->m_fg_api.dispatch == nullptr)
                    return FFX_API_RETURN_ERROR;
                // 2026-12-20（Phase 2A）：防止重试/退游路径以相同 frameID 重复触发 FG Dispatch。
                if (params->frameID != 0 &&
                    self->m_fg_last_dispatched_frame_id.exchange(params->frameID, std::memory_order_acq_rel) == params->frameID)
                {
                    return FFX_API_RETURN_OK;
                }
                const bool hdr10 = self->m_hdr10.load(std::memory_order_acquire);
                params->backbufferTransferFunction = hdr10
                    ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ
                    : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
                params->minMaxLuminance[0] = 0.0f;
                params->minMaxLuminance[1] = hdr10 ? 1000.0f : 1.0f;
                params->reset = self->m_last_fg_reset.load(std::memory_order_acquire);
                const ffxReturnCode_t rc = self->m_fg_api.dispatch(&self->m_fg_ctx, &params->header);
                const std::uint32_t n = self->m_fg_cb_log_count.fetch_add(1, std::memory_order_relaxed) + 1;
                if (self->m_cb.log && (n <= 3 || rc != FFX_API_RETURN_OK && n <= 8))
                {
                    self->m_cb.log("d3d12_proxy_fg_cb n=" + std::to_string(n) +
                                   " num=" + std::to_string(params->numGeneratedFrames) +
                                   " frame_id=" + std::to_string(params->frameID) +
                                   " tf=" + std::to_string(params->backbufferTransferFunction) +
                                   " rc=" + std::to_string(static_cast<int>(rc)));
                }
                return rc;
            }
#endif

            // 2026-12-20：创建一对跨 D3D11.4 ↔ D3D12 共享围栏（D3D12 侧为原对象、D3D11 侧为打开句柄）。
            bool create_shared_fence_pair_locked(ComPtr<ID3D12Fence> &f12, ComPtr<ID3D11Fence> &f11)
            {
                if (!m_d12_dev || !m_d11_dev5)
                    return false;
                if (FAILED(m_d12_dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&f12))) || !f12)
                    return false;
                HANDLE fence_handle = nullptr;
                if (FAILED(m_d12_dev->CreateSharedHandle(
                        f12.Get(), nullptr, GENERIC_ALL, nullptr, &fence_handle)) ||
                    fence_handle == nullptr)
                    return false;
                const HRESULT open_hr = m_d11_dev5->OpenSharedFence(
                    fence_handle, IID_PPV_ARGS(&f11));
                CloseHandle(fence_handle);
                return SUCCEEDED(open_hr) && f11 != nullptr;
            }

            static DWORD WINAPI worker_thread_proc(LPVOID param)
            {
                if (param != nullptr)
                    static_cast<SwapChainProxy *>(param)->worker_thread_loop();
                return 0;
            }

            // 2026-12-20（异步呈现线程主循环）：串行化所有 D3D12 Present 工作，不在主线程持 m_mutex。
            void worker_thread_loop()
            {
                for (;;)
                {
                    if (g_exiting.load(std::memory_order_acquire))
                        return;
                    PresentJob job {};
                    {
                        std::unique_lock<std::mutex> qlock(m_queue_mutex);
                        m_worker_cv.wait(qlock, [this]() {
                            return m_worker_stop.load(std::memory_order_acquire) || !m_present_jobs.empty();
                        });
                        if (m_worker_stop.load(std::memory_order_acquire))
                            return;
                        job = std::move(m_present_jobs.front());
                        m_present_jobs.pop_front();
                        m_worker_busy = true;
                    }

                    execute_present_job(job);

                    // 2026-12-20：锁外 notify；若队列已有下一帧则直接接续执行，避免多余睡眠唤醒往返。
                    for (;;)
                    {
                        bool popped_next = false;
                        {
                            std::lock_guard<std::mutex> qlock(m_queue_mutex);
                            if (m_worker_stop.load(std::memory_order_acquire))
                            {
                                m_worker_busy = false;
                                break;
                            }
                            if (!m_present_jobs.empty())
                            {
                                job = std::move(m_present_jobs.front());
                                m_present_jobs.pop_front();
                                popped_next = true;
                            }
                            else
                            {
                                m_worker_busy = false;
                            }
                        }
                        m_space_cv.notify_all();
                        if (!popped_next)
                            break;
                        execute_present_job(job);
                    }
                    if (m_worker_stop.load(std::memory_order_acquire))
                        return;
                }
            }


            void execute_present_job(const PresentJob &job)
            {
                if (g_exiting.load(std::memory_order_acquire))
                    return;
                if (m_worker_stop.load(std::memory_order_acquire))
                    return;
                if (!m_real_sc || !m_present_queue || !m_fence12_d11 || !m_fence12_d12 ||
                    !m_bb_d12)
                    return;

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                auto qpc_now = []() -> UINT64
                {
                    LARGE_INTEGER c {};
                    QueryPerformanceCounter(&c);
                    return static_cast<UINT64>(c.QuadPart);
                };
                auto us_between = [](UINT64 freq, UINT64 a, UINT64 b) -> long long
                {
                    if (freq == 0 || b < a)
                        return -1;
                    return static_cast<long long>(((b - a) * 1000000ULL) / freq);
                };
                UINT64 prof_t_v1_start = 0;
                UINT64 prof_t_start = 0;
                long long prof_copy12_gpu_us = -1;
                bool prof_d12_ts = false;
                if (job.prof_sample)
                {
                    if (m_d12_ts_inflight && m_d12_ts_readback && m_d12_ts_freq != 0 && m_fence12_d12 &&
                        m_fence12_d12->GetCompletedValue() >= m_prof_last_d12_ts_v2)
                    {
                        D3D12_RANGE read_range { 0, 16 };
                        void *mapped = nullptr;
                        if (SUCCEEDED(m_d12_ts_readback->Map(0, &read_range, &mapped)) && mapped != nullptr)
                        {
                            const UINT64 *ts = static_cast<const UINT64 *>(mapped);
                            if (ts[1] >= ts[0])
                                prof_copy12_gpu_us = static_cast<long long>(((ts[1] - ts[0]) * 1000000ULL) / m_d12_ts_freq);
                            D3D12_RANGE empty_range { 0, 0 };
                            m_d12_ts_readback->Unmap(0, &empty_range);
                        }
                        m_d12_ts_inflight = false;
                    }
                    prof_t_v1_start = qpc_now();
                }
#endif

                // 2026-12-20（消除 Dxgkrnl Present 7-10ms 阻塞抖动）：在工作线程先等 D3D11 v1 完成，
                // 再向 D3D12 队列提交 CopyResource + Present，避免 m_present_queue 带未就绪跨设备围栏进 Present。
                bool v1_ready_on_cpu = (m_fence12_d11->GetCompletedValue() >= job.v1);
                if (!v1_ready_on_cpu && m_v1_event != nullptr && m_stop_event != nullptr)
                {
                    if (SUCCEEDED(m_fence12_d11->SetEventOnCompletion(job.v1, m_v1_event)))
                    {
                        HANDLE waits[2] = { m_v1_event, m_stop_event };
                        const DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 1000);
                        if (wr == WAIT_OBJECT_0 + 1 || m_worker_stop.load(std::memory_order_acquire))
                            return;
                        v1_ready_on_cpu = (m_fence12_d11->GetCompletedValue() >= job.v1);
                    }
                }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                if (job.prof_sample && prof_t_v1_start != 0)
                {
                    const UINT64 t_v1_end = qpc_now();
                    m_prof_last_wait_v1_us.store(us_between(m_prof_qpc_freq, prof_t_v1_start, t_v1_end),
                                                 std::memory_order_relaxed);
                    prof_t_start = t_v1_end;
                }
#endif

                // 1) D3D11 帧已就绪（CPU 侧）；若极少数情况未能 CPU 确认则回落到队列 Wait(v1)。
                bool signaled_v2 = false;
                const bool queue_ready = v1_ready_on_cpu ||
                    SUCCEEDED(m_present_queue->Wait(m_fence12_d11.Get(), job.v1));
                CmdSlot *active_slot = nullptr;
                bool slot_ok = false;
                if (queue_ready)
                {
                    // 2) 拿空闲命令环槽（提前到 configure 之前，供 Phase 2B HUDLessColor 本地拷贝就绪）
                    active_slot = &m_slots[m_cursor++ % m_slots.size()];
                    if (active_slot->allocator && active_slot->list)
                    {
                        slot_ok = true;
                        if (active_slot->fence_value != 0 &&
                            m_fence12_d12->GetCompletedValue() < active_slot->fence_value)
                        {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                            m_prof_wait_slot_hits.fetch_add(1, std::memory_order_relaxed);
#endif
                            const ULONGLONG deadline = GetTickCount64() + 1000;
                            while (m_fence12_d12->GetCompletedValue() < active_slot->fence_value)
                            {
                                if (GetTickCount64() >= deadline)
                                {
                                    slot_ok = false;
                                    break;
                                }
                                if (active_slot->event == nullptr ||
                                    FAILED(m_fence12_d12->SetEventOnCompletion(
                                        active_slot->fence_value, active_slot->event)))
                                {
                                    slot_ok = false;
                                    break;
                                }
                                if (WaitForSingleObject(active_slot->event, 1000) != WAIT_OBJECT_0)
                                {
                                    slot_ok = false;
                                    break;
                                }
                            }
                        }
                    }
                }
                if (queue_ready && active_slot != nullptr && active_slot->allocator && active_slot->list)
                {
                    CmdSlot &slot = *active_slot;
                    if (slot_ok && SUCCEEDED(slot.allocator->Reset()) &&
                        SUCCEEDED(slot.list->Reset(slot.allocator.Get(), nullptr)))
                    {
                        ID3D12GraphicsCommandList *cmd = slot.list.Get();
                        const UINT idx = m_real_sc->GetCurrentBackBufferIndex() % m_real_bbs.size();
                        ID3D12Resource *dst = m_real_bbs[idx].Get();
                        ID3D12Resource *const copy_src = m_bb_d12.Get();

                        D3D12_RESOURCE_BARRIER barriers[2] {};
                        UINT pre_count = 2;
                        barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        barriers[0].Transition.pResource = copy_src;
                        barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                        barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                        barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        barriers[1].Transition.pResource = dst;
                        barriers[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                        barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                        cmd->ResourceBarrier(pre_count, barriers);

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                        prof_d12_ts = (job.prof_sample && m_d12_ts_heap && m_d12_ts_readback && m_d12_ts_freq != 0);
                        if (prof_d12_ts)
                            cmd->EndQuery(m_d12_ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
#endif
                        cmd->CopyResource(dst, copy_src);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                        if (prof_d12_ts)
                        {
                            cmd->EndQuery(m_d12_ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
                            cmd->ResolveQueryData(m_d12_ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2,
                                                  m_d12_ts_readback.Get(), 0);
                        }
#endif
                        // 2026-12-20：post-barrier 与原屏障索引/资源一一对应。
                        D3D12_RESOURCE_BARRIER post_barriers[2] {};
                        UINT post_count = 2;
                        post_barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        post_barriers[0].Transition.pResource = copy_src;
                        post_barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        post_barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                        post_barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                        post_barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        post_barriers[1].Transition.pResource = dst;
                        post_barriers[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        post_barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                        post_barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                        cmd->ResourceBarrier(post_count, post_barriers);

                        if (SUCCEEDED(slot.list->Close()))
                        {
                            ID3D12CommandList *lists[] = {cmd};
                            m_present_queue->ExecuteCommandLists(1, lists);
                            if (SUCCEEDED(m_present_queue->Signal(m_fence12_d12.Get(), job.v2)))
                            {
                                slot.fence_value = job.v2;
                                signaled_v2 = true;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                                if (prof_d12_ts)
                                {
                                    m_d12_ts_inflight = true;
                                    m_prof_last_d12_ts_v2 = job.v2;
                                }
#endif
                            }
                        }
                    }
                }
                if (!signaled_v2 && m_fence12_d12)
                    (void)m_fence12_d12->Signal(job.v2);

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                if (job.prof_sample && prof_t_start != 0)
                {
                    const UINT64 t_exec_end = qpc_now();
                    m_prof_last_exec12_us.store(us_between(m_prof_qpc_freq, prof_t_start, t_exec_end),
                                                std::memory_order_relaxed);
                    m_prof_last_copy12_gpu_us.store(prof_copy12_gpu_us, std::memory_order_relaxed);
                }
#endif

                // 4) 真实 Present：窗口化无 VSync 时若游戏未带 tearing 标志则补上；
                //    若驱动/状态拒绝则自动去掉重试。
                UINT eff_flags = job.flags;
                bool auto_added_tearing = false;
                const bool fullscreen = m_fullscreen.load(std::memory_order_acquire);
                if (m_allow_tearing && job.sync_interval == 0 && !fullscreen &&
                    (eff_flags & (DXGI_PRESENT_TEST | DXGI_PRESENT_RESTART)) == 0)
                {
                    if ((eff_flags & DXGI_PRESENT_ALLOW_TEARING) == 0)
                    {
                        eff_flags |= DXGI_PRESENT_ALLOW_TEARING;
                        auto_added_tearing = true;
                    }
                }
                else if ((eff_flags & DXGI_PRESENT_ALLOW_TEARING) != 0)
                {
                    eff_flags &= ~DXGI_PRESENT_ALLOW_TEARING;
                }

                DXGI_PRESENT_PARAMETERS local_params {};
                const DXGI_PRESENT_PARAMETERS *use_params = nullptr;
                RECT local_scroll_rect {};
                POINT local_scroll_offset {};
                if (job.use_present1 && job.has_params)
                {
                    local_params.DirtyRectsCount = static_cast<UINT>(job.dirty_rects.size());
                    local_params.pDirtyRects = job.dirty_rects.empty() ? nullptr : const_cast<RECT *>(job.dirty_rects.data());
                    if (job.has_scroll_rect)
                    {
                        local_scroll_rect = job.scroll_rect;
                        local_params.pScrollRect = &local_scroll_rect;
                    }
                    if (job.has_scroll_offset)
                    {
                        local_scroll_offset = job.scroll_offset;
                        local_params.pScrollOffset = &local_scroll_offset;
                    }
                    use_params = &local_params;
                }

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                UINT64 prof_t_present_start = 0;
                if (job.prof_sample)
                    prof_t_present_start = qpc_now();
#endif
                HRESULT hr = (job.use_present1 && job.has_params)
                    ? m_real_sc->Present1(job.sync_interval, eff_flags, use_params)
                    : (job.use_present1
                        ? m_real_sc->Present1(job.sync_interval, eff_flags, nullptr)
                        : m_real_sc->Present(job.sync_interval, eff_flags));
                if (hr == DXGI_ERROR_INVALID_CALL && auto_added_tearing)
                {
                    BOOL real_fs = FALSE;
                    if (SUCCEEDED(m_real_sc->GetFullscreenState(&real_fs, nullptr)))
                        m_fullscreen.store(real_fs != FALSE, std::memory_order_release);
                    eff_flags &= ~DXGI_PRESENT_ALLOW_TEARING;
                    hr = (job.use_present1 && job.has_params)
                        ? m_real_sc->Present1(job.sync_interval, eff_flags, use_params)
                        : (job.use_present1
                            ? m_real_sc->Present1(job.sync_interval, eff_flags, nullptr)
                            : m_real_sc->Present(job.sync_interval, eff_flags));
                }

                if (m_cb.log && m_present_log_count < 3)
                {
                    ++m_present_log_count;
                    m_cb.log("d3d12_proxy_present n=" + std::to_string(m_present_log_count) +
                             " sync=" + std::to_string(job.sync_interval) +
                             " in_flags=" + std::to_string(job.flags) +
                             " eff_flags=" + std::to_string(eff_flags) +
                             " fs=" + std::to_string(m_fullscreen.load(std::memory_order_acquire) ? 1 : 0) +
                             " hr=" + std::to_string(static_cast<long>(hr)));
                }
                if (FAILED(hr))
                    m_last_present_hr.store(hr, std::memory_order_release);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                if (job.prof_sample && prof_t_present_start != 0)
                {
                    const UINT64 t_present_end = qpc_now();
                    m_prof_last_present_us.store(us_between(m_prof_qpc_freq, prof_t_present_start, t_present_end),
                                                 std::memory_order_relaxed);
                }
#endif
            }

            void drain_present_thread_locked()
            {
                std::unique_lock<std::mutex> qlock(m_queue_mutex);
                m_space_cv.wait(qlock, [this]() {
                    return (m_present_jobs.empty() && !m_worker_busy) ||
                           m_worker_stop.load(std::memory_order_acquire);
                });
            }

            void stop_present_thread_locked()
            {
                HANDLE h = nullptr;
                {
                    std::lock_guard<std::mutex> qlock(m_queue_mutex);
                    m_worker_stop.store(true, std::memory_order_release);
                    h = m_worker_thread;
                    m_worker_thread = nullptr;
                }
                m_worker_cv.notify_all();
                m_space_cv.notify_all();
                if (m_stop_event != nullptr)
                    SetEvent(m_stop_event);
                if (h != nullptr)
                {
                    WaitForSingleObject(h, 2000);
                    CloseHandle(h);
                }
            }

            bool wait_idle_locked()
            {
                drain_present_thread_locked();
                if (m_d11_ctx)
                    m_d11_ctx->Flush();
                if (!m_present_queue || !m_fence12_d11 || !m_fence12_d12)
                    return true;
                if (m_fence12_d11->GetCompletedValue() < m_d11_fence_val)
                {
                    if (m_idle_event == nullptr ||
                        FAILED(m_fence12_d11->SetEventOnCompletion(m_d11_fence_val, m_idle_event)) ||
                        WaitForSingleObject(m_idle_event, 1000) != WAIT_OBJECT_0)
                        return false;
                }
                if (m_fence12_d12->GetCompletedValue() < m_d12_fence_val)
                {
                    if (m_idle_event == nullptr ||
                        FAILED(m_fence12_d12->SetEventOnCompletion(m_d12_fence_val, m_idle_event)) ||
                        WaitForSingleObject(m_idle_event, 1000) != WAIT_OBJECT_0)
                        return false;
                }
                return true;
            }

            void release_backbuffers_locked()
            {
                end_sdr_ui_redirect_locked(m_d11_ctx.Get());
                m_hudless_enabled.store(false, std::memory_order_release);
                m_hudless_armed.store(false, std::memory_order_release);
                m_bb_rtv_bound.store(false, std::memory_order_release);
                m_cached_bb_rtv = nullptr;
                m_non_bb_rtv_cache.fill(nullptr);
                m_non_bb_rtv_cursor = 0;
                m_non_bb_cache_clear_req.store(false, std::memory_order_release);
                m_hudless_cursor = 0;
                m_ui_ring_ready = false;
                m_sdr_ui_ring_ready = false;
                m_sdr_ui_orig_bs.Reset();
                m_sdr_ui_orig_need_shadow = false;
                m_sdr_ui_shadow_bound = false;
                m_sdr_ui_bb_bound = false;
                for (std::size_t i = 0; i < k_hudless_ring; ++i)
                {
                    m_hudless_uav[i].Reset();
                    m_hudless_d12[i].Reset();
                    m_hudless_d11[i].Reset();
                    m_ui_rtv[i].Reset();
                    m_ui_uav[i].Reset();
                    m_ui_d12[i].Reset();
                    m_ui_d11[i].Reset();
                }
                for (CmdSlot &slot : m_slots)
                {
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                    slot.retained_fg_depth.Reset();
                    slot.retained_fg_mv.Reset();
                    slot.retained_fg_hudless.Reset();
                    slot.retained_fg_ui.Reset();
                    slot.fg_local_hudless.Reset();
                    slot.fg_local_hudless_w = 0;
                    slot.fg_local_hudless_h = 0;
                    slot.fg_local_hudless_fmt = DXGI_FORMAT_UNKNOWN;
                    slot.fg_local_ui.Reset();
                    slot.fg_local_ui_w = 0;
                    slot.fg_local_ui_h = 0;
                    slot.fg_local_ui_fmt = DXGI_FORMAT_UNKNOWN;
#endif
                }
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                m_fg_local_hudless_logged = false;
                m_fg_dequant_logged = false;
                m_fg_ui_sep_logged = false;
                m_fg_upscale_end_logged = false;
                m_fg_world_pose_logged = false;
#endif
                m_real_bbs.clear();
                m_bb_d12.Reset();
                ID3D11Texture2D *bb_raw = m_bb_d11.Get();
                if (bb_raw != nullptr &&
                    g_active_bb_d11.load(std::memory_order_relaxed) == bb_raw)
                    g_active_bb_d11.store(nullptr, std::memory_order_release);
                m_bb_d11.Reset();
                m_pending_bb_wait_v2.store(0, std::memory_order_release);
                m_midframe_seen_this_frame.store(false, std::memory_order_release);
            }

            bool create_shared_backbuffer_locked(DXGI_FORMAT game_fmt, UINT width, UINT height)
            {
                if (!m_real_sc || !m_d12_dev || !m_d11_dev || width == 0 || height == 0)
                    return false;
                release_backbuffers_locked();

                DXGI_SWAP_CHAIN_DESC1 real1 {};
                if (FAILED(m_real_sc->GetDesc1(&real1)))
                    return false;
                const UINT count = std::max<UINT>(real1.BufferCount, 2u);
                m_real_bbs.reserve(count);
                for (UINT i = 0; i < count; ++i)
                {
                    ComPtr<ID3D12Resource> bb;
                    if (FAILED(m_real_sc->GetBuffer(i, IID_PPV_ARGS(&bb))) || !bb)
                    {
                        release_backbuffers_locked();
                        return false;
                    }
                    m_real_bbs.push_back(bb);
                }

                // 2026-12-20（1-Copy 直共享后缓冲）：游戏直接向 SHARED_NTHANDLE 纹理绘制，
                // 省去 D3D11 侧 4K CopyResource（66 MB/帧），由 D3D12 直接拷贝至真实后缓冲。
                D3D11_TEXTURE2D_DESC td {};
                td.Width = width;
                td.Height = height;
                td.MipLevels = 1;
                td.ArraySize = 1;
                td.Format = game_fmt;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
                if (FAILED(m_d11_dev->CreateTexture2D(&td, nullptr, &m_bb_d11)) || !m_bb_d11)
                {
                    release_backbuffers_locked();
                    return false;
                }
                ComPtr<IDXGIResource1> dxgi_res;
                if (FAILED(m_bb_d11.As(&dxgi_res)) || !dxgi_res)
                {
                    release_backbuffers_locked();
                    return false;
                }
                HANDLE bb_handle = nullptr;
                if (FAILED(dxgi_res->CreateSharedHandle(
                        nullptr, GENERIC_ALL, nullptr, &bb_handle)) ||
                    bb_handle == nullptr)
                {
                    release_backbuffers_locked();
                    return false;
                }
                const HRESULT open_hr = m_d12_dev->OpenSharedHandle(
                    bb_handle, IID_PPV_ARGS(&m_bb_d12));
                CloseHandle(bb_handle);
                if (FAILED(open_hr) || !m_bb_d12)
                {
                    release_backbuffers_locked();
                    return false;
                }
                g_active_bb_d11.store(m_bb_d11.Get(), std::memory_order_release);

#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                // 2026-12-23（Phase 2B 恢复）：为异步 FG 创建 4 槽共享 HUD-less 环形纹理（格式严格等于 m_real_format）。
                // 任一槽创建失败仅 fail-open 关闭 HUD-less，不阻断主交换链。
                if (m_fg_sc_active && m_cb.enable_hudless)
                {
                    const DXGI_FORMAT real_fmt = sanitize_swapchain_format(game_fmt);
                    bool hudless_ok = true;
                    for (std::size_t i = 0; i < k_hudless_ring; ++i)
                    {
                        D3D11_TEXTURE2D_DESC hd {};
                        hd.Width = width;
                        hd.Height = height;
                        hd.MipLevels = 1;
                        hd.ArraySize = 1;
                        hd.Format = real_fmt;
                        hd.SampleDesc.Count = 1;
                        hd.Usage = D3D11_USAGE_DEFAULT;
                        hd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
                        hd.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
                        if (FAILED(m_d11_dev->CreateTexture2D(&hd, nullptr, &m_hudless_d11[i])) || !m_hudless_d11[i])
                        {
                            hudless_ok = false;
                            break;
                        }
                        D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc {};
                        uav_desc.Format = real_fmt;
                        uav_desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
                        if (FAILED(m_d11_dev->CreateUnorderedAccessView(
                                m_hudless_d11[i].Get(), &uav_desc, &m_hudless_uav[i])) ||
                            !m_hudless_uav[i])
                        {
                            hudless_ok = false;
                            break;
                        }
                        ComPtr<IDXGIResource1> h_res;
                        if (FAILED(m_hudless_d11[i].As(&h_res)) || !h_res)
                        {
                            hudless_ok = false;
                            break;
                        }
                        HANDLE h_handle = nullptr;
                        if (FAILED(h_res->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &h_handle)) ||
                            h_handle == nullptr)
                        {
                            hudless_ok = false;
                            break;
                        }
                        const HRESULT h_open_hr = m_d12_dev->OpenSharedHandle(
                            h_handle, IID_PPV_ARGS(&m_hudless_d12[i]));
                        CloseHandle(h_handle);
                        if (FAILED(h_open_hr) || !m_hudless_d12[i])
                        {
                            hudless_ok = false;
                            break;
                        }
                    }
                    if (hudless_ok)
                    {
                        if (!m_hudless_yflip_cs)
                        {
                            ComPtr<ID3DBlob> blob, err;
                            if (SUCCEEDED(D3DCompile(k_hudless_yflip_hlsl, std::strlen(k_hudless_yflip_hlsl),
                                                     "hudless_yflip", nullptr, nullptr, "main", "cs_5_0",
                                                     D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err)) && blob)
                            {
                                (void)m_d11_dev->CreateComputeShader(
                                    blob->GetBufferPointer(), blob->GetBufferSize(),
                                    nullptr, &m_hudless_yflip_cs);
                            }
                        }
                        m_hudless_cursor = 0;
                        m_hudless_miss_frames = 0;
                        m_hudless_miss_logged = false;
                        m_hudless_diag_bb_seen = 0;
                        m_hudless_diag_vp_reject = 0;
                        m_hudless_diag_blend_reject = 0;
                        m_hudless_cap_logs = 0;
                        m_non_bb_cache_clear_req.store(true, std::memory_order_release);
                        m_hudless_enabled.store(true, std::memory_order_release);

                        // 2026-12-23（独立 UI 合成）：按交换链格式分配独立 UI 环。
                        // SDR（RGBA8 UNORM/SRGB）：RTV 共享环承接 3D blit 后的 2D UI draw；
                        // HDR10（R10G10B10A2）：UAV 共享环 + 双目标 CS 同步翻转并做 203 nit PQ 转码。
                        if (m_cb.enable_separate_ui)
                        {
                            const bool sdr_rgba8_bb =
                                (game_fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                                 game_fmt == DXGI_FORMAT_R8G8B8A8_UNORM);
                            if (sdr_rgba8_bb)
                            {
                                bool sdr_ok = true;
                                for (std::size_t i = 0; i < k_hudless_ring; ++i)
                                {
                                    D3D11_TEXTURE2D_DESC ud {};
                                    ud.Width = width;
                                    ud.Height = height;
                                    ud.MipLevels = 1;
                                    ud.ArraySize = 1;
                                    ud.Format = game_fmt;
                                    ud.SampleDesc.Count = 1;
                                    ud.Usage = D3D11_USAGE_DEFAULT;
                                    ud.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                                    ud.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
                                    if (FAILED(m_d11_dev->CreateTexture2D(&ud, nullptr, &m_ui_d11[i])) ||
                                        !m_ui_d11[i])
                                    {
                                        sdr_ok = false;
                                        break;
                                    }
                                    if (FAILED(m_d11_dev->CreateRenderTargetView(
                                            m_ui_d11[i].Get(), nullptr, &m_ui_rtv[i])) || !m_ui_rtv[i])
                                    {
                                        sdr_ok = false;
                                        break;
                                    }
                                    ComPtr<IDXGIResource1> u_res;
                                    if (FAILED(m_ui_d11[i].As(&u_res)) || !u_res)
                                    {
                                        sdr_ok = false;
                                        break;
                                    }
                                    HANDLE u_handle = nullptr;
                                    if (FAILED(u_res->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &u_handle)) ||
                                        u_handle == nullptr)
                                    {
                                        sdr_ok = false;
                                        break;
                                    }
                                    const HRESULT u_open_hr = m_d12_dev->OpenSharedHandle(
                                        u_handle, IID_PPV_ARGS(&m_ui_d12[i]));
                                    CloseHandle(u_handle);
                                    if (FAILED(u_open_hr) || !m_ui_d12[i])
                                    {
                                        sdr_ok = false;
                                        break;
                                    }
                                }
                                if (sdr_ok)
                                {
                                    m_sdr_ui_ring_ready = true;
                                }
                                else
                                {
                                    for (std::size_t i = 0; i < k_hudless_ring; ++i)
                                    {
                                        m_ui_rtv[i].Reset();
                                        m_ui_d12[i].Reset();
                                        m_ui_d11[i].Reset();
                                    }
                                    m_sdr_ui_ring_ready = false;
                                }
                            }
                            else
                            {
                                bool ui_ok = true;
                                for (std::size_t i = 0; i < k_hudless_ring; ++i)
                                {
                                    D3D11_TEXTURE2D_DESC ud {};
                                    ud.Width = width;
                                    ud.Height = height;
                                    ud.MipLevels = 1;
                                    ud.ArraySize = 1;
                                    ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                                    ud.SampleDesc.Count = 1;
                                    ud.Usage = D3D11_USAGE_DEFAULT;
                                    ud.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
                                    ud.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
                                    if (FAILED(m_d11_dev->CreateTexture2D(&ud, nullptr, &m_ui_d11[i])) ||
                                        !m_ui_d11[i])
                                    {
                                        ui_ok = false;
                                        break;
                                    }
                                    D3D11_UNORDERED_ACCESS_VIEW_DESC u_uav_desc {};
                                    u_uav_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                                    u_uav_desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
                                    if (FAILED(m_d11_dev->CreateUnorderedAccessView(
                                            m_ui_d11[i].Get(), &u_uav_desc, &m_ui_uav[i])) || !m_ui_uav[i])
                                    {
                                        ui_ok = false;
                                        break;
                                    }
                                    ComPtr<IDXGIResource1> u_res;
                                    if (FAILED(m_ui_d11[i].As(&u_res)) || !u_res)
                                    {
                                        ui_ok = false;
                                        break;
                                    }
                                    HANDLE u_handle = nullptr;
                                    if (FAILED(u_res->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &u_handle)) ||
                                        u_handle == nullptr)
                                    {
                                        ui_ok = false;
                                        break;
                                    }
                                    const HRESULT u_open_hr = m_d12_dev->OpenSharedHandle(
                                        u_handle, IID_PPV_ARGS(&m_ui_d12[i]));
                                    CloseHandle(u_handle);
                                    if (FAILED(u_open_hr) || !m_ui_d12[i])
                                    {
                                        ui_ok = false;
                                        break;
                                    }
                                }
                                if (ui_ok && !m_hudless_ui_yflip_cs)
                                {
                                    ComPtr<ID3DBlob> blob, err;
                                    if (SUCCEEDED(D3DCompile(k_hudless_ui_yflip_hlsl,
                                                             std::strlen(k_hudless_ui_yflip_hlsl),
                                                             "hudless_ui_yflip", nullptr, nullptr, "main", "cs_5_0",
                                                             D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err)) &&
                                        blob)
                                    {
                                        (void)m_d11_dev->CreateComputeShader(
                                            blob->GetBufferPointer(), blob->GetBufferSize(),
                                            nullptr, &m_hudless_ui_yflip_cs);
                                    }
                                    if (!m_hudless_ui_yflip_cs)
                                        ui_ok = false;
                                }
                                if (ui_ok && !m_ui_cb)
                                {
                                    D3D11_BUFFER_DESC cbd {};
                                    cbd.ByteWidth = 16;
                                    cbd.Usage = D3D11_USAGE_DEFAULT;
                                    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                                    const float cb_init[4] = { 0.0f, 0.0f, 203.0f / 10000.0f, 0.0f };
                                    D3D11_SUBRESOURCE_DATA init_data { cb_init, 0, 0 };
                                    if (FAILED(m_d11_dev->CreateBuffer(&cbd, &init_data, &m_ui_cb)) || !m_ui_cb)
                                        ui_ok = false;
                                    m_ui_cb_hdr10 = -1;
                                    m_ui_cb_srgb = -1;
                                }
                                if (ui_ok)
                                {
                                    m_ui_ring_ready = true;
                                }
                                else
                                {
                                    for (std::size_t i = 0; i < k_hudless_ring; ++i)
                                    {
                                        m_ui_uav[i].Reset();
                                        m_ui_d12[i].Reset();
                                        m_ui_d11[i].Reset();
                                    }
                                    m_ui_ring_ready = false;
                                }
                            }
                        }
                        if (m_cb.log)
                        {
                            m_cb.log("d3d12_proxy_hudless ready=1 slots=" + std::to_string(k_hudless_ring) +
                                     " ui_sep_hdr=" + std::to_string(m_ui_ring_ready ? 1 : 0) +
                                     " ui_sep_sdr=" + std::to_string(m_sdr_ui_ring_ready ? 1 : 0) +
                                     " size=" + std::to_string(width) + "x" + std::to_string(height) +
                                     " fmt=" + std::to_string(static_cast<unsigned>(real_fmt)));
                        }
                    }
                    else
                    {
                        for (std::size_t i = 0; i < k_hudless_ring; ++i)
                        {
                            m_hudless_uav[i].Reset();
                            m_hudless_d12[i].Reset();
                            m_hudless_d11[i].Reset();
                        }
                        m_hudless_enabled.store(false, std::memory_order_release);
                    }
                }
#endif

                return true;
            }

#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
            // 2026-12-23（Phase 2B 本地 HUDLess）：为命令槽准备与 HUDLess 同尺寸同格式的原生默认堆 D3D12 纹理。
            // 仅由呈现线程在 slot fence 完成后调用，保证旧资源 GPU 空闲；失败返回 false 由调用方 fail-open 回退共享纹理。
            bool ensure_fg_local_hudless_slot(CmdSlot &slot, ID3D12Resource *src_hudless)
            {
                if (m_d12_dev == nullptr || src_hudless == nullptr)
                    return false;
                const D3D12_RESOURCE_DESC hd = src_hudless->GetDesc();
                if (hd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
                    hd.Width == 0 || hd.Height == 0 ||
                    hd.MipLevels != 1 || hd.DepthOrArraySize != 1 ||
                    hd.SampleDesc.Count != 1)
                {
                    return false;
                }
                const UINT width = static_cast<UINT>(hd.Width);
                const UINT height = static_cast<UINT>(hd.Height);
                if (slot.fg_local_hudless &&
                    slot.fg_local_hudless_w == width && slot.fg_local_hudless_h == height &&
                    slot.fg_local_hudless_fmt == hd.Format)
                {
                    return true;
                }
                slot.fg_local_hudless.Reset();
                slot.fg_local_hudless_w = 0;
                slot.fg_local_hudless_h = 0;
                slot.fg_local_hudless_fmt = DXGI_FORMAT_UNKNOWN;

                D3D12_HEAP_PROPERTIES hp {};
                hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC td {};
                td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                td.Width = width;
                td.Height = height;
                td.DepthOrArraySize = 1;
                td.MipLevels = 1;
                td.Format = hd.Format;
                td.SampleDesc.Count = 1;
                td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                td.Flags = D3D12_RESOURCE_FLAG_NONE;
                if (FAILED(m_d12_dev->CreateCommittedResource(
                        &hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                        IID_PPV_ARGS(&slot.fg_local_hudless))) || !slot.fg_local_hudless)
                {
                    slot.fg_local_hudless.Reset();
                    return false;
                }
                slot.fg_local_hudless_w = width;
                slot.fg_local_hudless_h = height;
                slot.fg_local_hudless_fmt = hd.Format;
                return true;
            }

            // 2026-12-23（独立 UI 合成）：为命令槽准备同尺寸、同真实格式（SDR SRGB / HDR10 UNORM）的
            // 原生默认堆 D3D12 纹理，供 RegisterUiResourceDX12 采样；并保留 sRGB 解码语义避免二次编码过曝。
            bool ensure_fg_local_ui_slot(CmdSlot &slot, UINT width, UINT height, DXGI_FORMAT fmt)
            {
                if (m_d12_dev == nullptr || width == 0 || height == 0 || fmt == DXGI_FORMAT_UNKNOWN)
                    return false;
                if (slot.fg_local_ui &&
                    slot.fg_local_ui_w == width && slot.fg_local_ui_h == height &&
                    slot.fg_local_ui_fmt == fmt)
                {
                    return true;
                }
                slot.fg_local_ui.Reset();
                slot.fg_local_ui_w = 0;
                slot.fg_local_ui_h = 0;
                slot.fg_local_ui_fmt = DXGI_FORMAT_UNKNOWN;

                D3D12_HEAP_PROPERTIES hp {};
                hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC td {};
                td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                td.Width = width;
                td.Height = height;
                td.DepthOrArraySize = 1;
                td.MipLevels = 1;
                td.Format = fmt;
                td.SampleDesc.Count = 1;
                td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                td.Flags = D3D12_RESOURCE_FLAG_NONE;
                if (FAILED(m_d12_dev->CreateCommittedResource(
                        &hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                        IID_PPV_ARGS(&slot.fg_local_ui))) || !slot.fg_local_ui)
                {
                    slot.fg_local_ui.Reset();
                    return false;
                }
                slot.fg_local_ui_w = width;
                slot.fg_local_ui_h = height;
                slot.fg_local_ui_fmt = fmt;
                return true;
            }
#endif

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
            // 2026-12-21（P0）：1copy 与 streamline 是两条独立 Present 路径，切换时窗口计数与
            // prev_qpc 都属于旧路径，必须清零避免把两条路径的增量混在同一个 256 帧窗口里。
            void note_present_prof_mode(std::uint32_t mode) noexcept
            {
                if (m_prof_mode == mode)
                    return;
                m_prof_mode = mode;
                m_prof_prev_qpc = 0;
                m_prof_wait_v2_hits.store(0, std::memory_order_relaxed);
                m_prof_wait_slot_hits.store(0, std::memory_order_relaxed);
                m_prof_entry_fallback_wait_hits.store(0, std::memory_order_relaxed);
                m_prof_wait_fail_hits.store(0, std::memory_order_relaxed);
            }
#endif

            // 2026-12-20（Stage B，SDS §3.2）：Streamline 同步 Present 路径。
            // 2026-12-21（NGX Reflex 代理补齐）：同步 Present 路径同时承载 Streamline 与 Reflex
            // 开启后的 1copy 代理，保证 PresentStart/PresentEnd 包裹真实 Present 且 Sleep 落在渲染线程。
            HRESULT present_sync(
                UINT sync_interval, UINT flags,
                const DXGI_PRESENT_PARAMETERS *params, bool use_present1)
            {
                // 2026-12-21（退出期前置清理）：代理已清理或进程已进入退出流程时直接返回，
                // 避免对已释放的 m_real_sc / Streamline 资源发 Present 或回调。
                if (m_torn_down.load(std::memory_order_acquire) ||
                    g_exiting.load(std::memory_order_acquire))
                    return S_OK;
                if ((flags & DXGI_PRESENT_TEST) != 0)
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (!m_real_sc)
                        return E_FAIL;
                    return use_present1
                        ? m_real_sc->Present1(0, DXGI_PRESENT_TEST, params)
                        : m_real_sc->Present(0, DXGI_PRESENT_TEST);
                }

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                // 2026-12-21（P0）：present_streamline 1/256 采样剖析；非采样帧零 QPC 调用。
                const UINT64 prof_n = m_prof_present_count.fetch_add(1, std::memory_order_relaxed) + 1;
                const bool prof_sample = ((prof_n & 255u) == 0u);
                auto prof_qpc = []() -> UINT64
                {
                    LARGE_INTEGER c {};
                    QueryPerformanceCounter(&c);
                    return static_cast<UINT64>(c.QuadPart);
                };
                auto prof_us = [this](UINT64 a, UINT64 b) -> long long
                {
                    if (m_prof_qpc_freq == 0 || a == 0 || b < a)
                        return -1;
                    return static_cast<long long>(((b - a) * 1000000ULL) / m_prof_qpc_freq);
                };
                UINT64 prof_t_sig11_start = 0;
                UINT64 prof_t_sig11_end = 0;
                UINT64 prof_t_exec12_end = 0;
                UINT64 prof_t_present_start = 0;
                UINT64 prof_t_present_end = 0;
                UINT64 prof_t_sample_end = 0;
                bool prof_has_sig11 = false;
                bool prof_has_exec12 = false;
                bool prof_has_present = false;
                PresentStreamlineProf prof_snap {};
                LogFn prof_log_fn = nullptr;
#endif

                if (m_streamline_mode && m_cb.streamline.on_present_pre != nullptr)
                    m_cb.streamline.on_present_pre(m_cb.streamline.user, this);
                ComPtr<IDXGISwapChain4> reflex_sc;
                if (m_reflex_mode && m_cb.reflex.on_present_pre != nullptr)
                {
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        reflex_sc = m_real_sc;
                    }
                    if (reflex_sc)
                        m_cb.reflex.on_present_pre(reflex_sc.Get());
                }
                // 2026-12-23（FFX FG 重塑）：取本帧 Ffx12Backend 在 UpscaleEnd 同命令列表内捕获的
                // 翻转 Depth/MV 与翻转超分输出（HUDLess）。
                RetainedFgFrame fg {};
                if (m_ffx_fg_mode)
                {
                    std::lock_guard<std::mutex> fg_lock(m_fg_stage_mutex);
                    fg = std::move(m_staged_fg);
                    m_staged_fg = {};
                }

                HRESULT hr = S_OK;
                std::uint64_t v_post = 0;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    note_present_prof_mode(m_streamline_mode ? 2 : 3);
#endif
                    if (!m_real_sc || !m_present_queue || !m_fence12_d11 || !m_fence11_d11 ||
                        !m_fence12_d12 || !m_fence11_d12 || !m_d11_ctx || !m_d11_ctx4 ||
                        !m_bb_d11 || !m_bb_d12 || m_real_bbs.empty())
                    {
                        hr = E_FAIL;
                    }
                    else
                    {
                        // 2026-12-23（FFX FG 重塑）：首次真实 Present 时按最终尺寸/HDR 状态懒建 FG 上下文。
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                        if (m_ffx_fg_mode && m_fg_sc_active && m_fg_ctx == nullptr && !m_fg_ctx_failed)
                        {
                            if (!create_fg_context_locked(m_display_w, m_display_h, m_real_format,
                                                          m_hdr10.load(std::memory_order_acquire)))
                                m_fg_ctx_failed = true;
                        }
                        const bool run_fg = m_ffx_fg_mode && m_fg_ctx != nullptr &&
                            m_fg_api.configure != nullptr && m_fg_api.dispatch != nullptr &&
                            fg.valid && fg.depth && fg.motion_vectors &&
                            fg.render_width > 0 && fg.render_height > 0 &&
                            fg.render_width <= m_display_w && fg.render_height <= m_display_h;
#else
                        const bool run_fg = false;
#endif
                        // 2026-12-20（复审 MAJOR-1）：同步 Streamline Present 直接返回真实 hr，
                        // 不读写异步 1copy 专用暂存 m_last_present_hr，避免失败跨帧重复上报。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                        if (prof_sample)
                        {
                            prof_t_sig11_start = prof_qpc();
                            prof_has_sig11 = true;
                        }
#endif
                        // 2026-12-23（SDR 独立 UI 重定向）：Signal(v1)/Flush 前收尾离屏 UI RT 并恢复 BlendState，
                        // 确保 D3D11 对 m_ui_d11[slot] 的写入在 v1 围栏前全部落盘。
                        end_sdr_ui_redirect_locked(m_d11_ctx.Get());
                        const UINT64 v1 = ++m_d11_fence_val;
                        if (FAILED(m_d11_ctx4->Signal(m_fence11_d11.Get(), v1)))
                        {
                            hr = E_FAIL;
                        }
                        else
                        {
                            m_d11_ctx->Flush();
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                            if (prof_sample)
                                prof_t_sig11_end = prof_qpc();
#endif
                            if (FAILED(m_present_queue->Wait(m_fence12_d11.Get(), v1)))
                            {
                                hr = E_FAIL;
                            }
                            else
                            {
                                const UINT64 v2 = ++m_d12_fence_val;
                                CmdSlot &slot = m_slots[m_cursor++ % m_slots.size()];
                                bool copy_ok = false;
                                if (slot.allocator && slot.list)
                                {
                                    bool slot_ok = true;
                                    if (slot.fence_value != 0 &&
                                        m_fence12_d12->GetCompletedValue() < slot.fence_value)
                                    {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                                        m_prof_wait_slot_hits.fetch_add(1, std::memory_order_relaxed);
#endif
                                        const ULONGLONG deadline = GetTickCount64() + 1000;
                                        while (m_fence12_d12->GetCompletedValue() < slot.fence_value)
                                        {
                                            if (GetTickCount64() >= deadline)
                                            {
                                                slot_ok = false;
                                                break;
                                            }
                                            if (slot.event == nullptr ||
                                                FAILED(m_fence12_d12->SetEventOnCompletion(
                                                    slot.fence_value, slot.event)))
                                            {
                                                slot_ok = false;
                                                break;
                                            }
                                            if (WaitForSingleObject(slot.event, 1000) != WAIT_OBJECT_0)
                                            {
                                                slot_ok = false;
                                                break;
                                            }
                                        }
                                    }
                                    if (slot_ok && SUCCEEDED(slot.allocator->Reset()) &&
                                        SUCCEEDED(slot.list->Reset(slot.allocator.Get(), nullptr)))
                                    {
                                        ID3D12GraphicsCommandList *cmd = slot.list.Get();
                                        const UINT idx =
                                            m_real_sc->GetCurrentBackBufferIndex() % m_real_bbs.size();
                                        ID3D12Resource *real_bb = m_real_bbs[idx].Get();
                                        bool attach_hudless = false;
                                        bool use_local_hudless = false;
                                        bool use_separate_ui = false;
                                        bool use_local_ui = false;
                                        ID3D12Resource *bb_copy_src = m_bb_d12.Get();
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                                        // 2026-12-23（独立 UI 合成 + Phase 2B 回退）：同步 FG 路径。
                                        UINT64 fg_frame_id = 0;
                                        if (m_ffx_fg_mode)
                                        {
                                            if (run_fg && fg.upscale_fence && fg.upscale_fence_value != 0 &&
                                                fg.upscale_fence->GetCompletedValue() < fg.upscale_fence_value)
                                            {
                                                (void)m_present_queue->Wait(fg.upscale_fence.Get(),
                                                                            fg.upscale_fence_value);
                                            }
                                            // 2026-12-23（Phase 2B 恢复）：若本帧既未捕获到独立 UI 也未捕获到 HUDLess 则计数诊断。
                                            if (run_fg && m_hudless_enabled.load(std::memory_order_acquire) &&
                                                !fg.hudless && !fg.ui)
                                            {
                                                m_hudless_armed.store(false, std::memory_order_release);
                                                ++m_hudless_miss_frames;
                                                if (m_hudless_miss_frames >= 120 && !m_hudless_miss_logged && m_cb.log)
                                                {
                                                    m_hudless_miss_logged = true;
                                                    m_cb.log("d3d12_proxy_hudless miss_120 bb_seen=" +
                                                             std::to_string(m_hudless_diag_bb_seen) +
                                                             " vp_rej=" + std::to_string(m_hudless_diag_vp_reject) +
                                                             " blend_rej=" + std::to_string(m_hudless_diag_blend_reject));
                                                }
                                            }
                                            // 2026-12-23（MLFI 4.0.2 静态世界 MV 去量化）：一次性可观测日志。
                                            if (run_fg && fg.mv_dequant_active && !m_fg_dequant_logged && m_cb.log)
                                            {
                                                m_fg_dequant_logged = true;
                                                m_cb.log(std::string("d3d12_proxy_fg_dequant active=1 src=") +
                                                         (fg.camera_src ? fg.camera_src : "none"));
                                            }
                                            // 保持本帧 FG 资源存活直到 Present 后 next_v_post 完成。
                                            if (run_fg)
                                            {
                                                slot.retained_fg_depth = fg.depth;
                                                slot.retained_fg_mv = fg.motion_vectors;
                                                slot.retained_fg_hudless = fg.hudless;
                                                slot.retained_fg_ui = fg.ui;
                                            }
                                            else
                                            {
                                                slot.retained_fg_depth.Reset();
                                                slot.retained_fg_mv.Reset();
                                                slot.retained_fg_hudless.Reset();
                                                slot.retained_fg_ui.Reset();
                                            }
                                            if (m_fg_ctx != nullptr && m_fg_api.configure != nullptr &&
                                                (run_fg || m_fg_configured_enabled))
                                            {
                                                fg_frame_id = ++m_fg_frame_id;
                                                m_last_fg_reset.store(fg.reset, std::memory_order_release);
                                                use_separate_ui = run_fg && m_cb.enable_separate_ui &&
                                                    fg.ui != nullptr && m_fg_sc_ctx != nullptr &&
                                                    (!fg.ui_scene_in_hudless || fg.hudless != nullptr);
                                                if (use_separate_ui)
                                                {
                                                    DXGI_FORMAT ui_dxgi_fmt = fg.ui->GetDesc().Format;
                                                    if (ui_dxgi_fmt == DXGI_FORMAT_UNKNOWN)
                                                        ui_dxgi_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
                                                    use_local_ui = ensure_fg_local_ui_slot(
                                                        slot, m_display_w, m_display_h, ui_dxgi_fmt);
                                                    bb_copy_src = fg.ui_scene_in_hudless
                                                        ? fg.hudless.Get()
                                                        : m_bb_d12.Get();
                                                }
                                                else
                                                {
                                                    attach_hudless = run_fg && m_cb.enable_hudless &&
                                                        fg.hudless && fg.display_width == m_display_w &&
                                                        fg.display_height == m_display_h &&
                                                        fg.hudless_format == m_fg_hudless_expected_fmt;
                                                    if (attach_hudless)
                                                    {
                                                        use_local_hudless =
                                                            ensure_fg_local_hudless_slot(slot, fg.hudless.Get());
                                                        if (!m_fg_local_hudless_logged && m_cb.log)
                                                        {
                                                            m_fg_local_hudless_logged = true;
                                                            m_cb.log(std::string("d3d12_proxy_fg_local_hudless active=") +
                                                                     (use_local_hudless ? "1" : "0"));
                                                        }
                                                    }
                                                }
                                                ffxConfigureDescFrameGeneration fg_cfg {};
                                                fg_cfg.header.type =
                                                    FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
                                                fg_cfg.swapChain = m_real_sc.Get();
                                                fg_cfg.presentCallback = nullptr;
                                                fg_cfg.frameGenerationCallback =
                                                    run_fg ? &SwapChainProxy::fg_dispatch_callback : nullptr;
                                                fg_cfg.frameGenerationCallbackUserContext =
                                                    run_fg ? this : nullptr;
                                                fg_cfg.frameGenerationEnabled = run_fg;
                                                fg_cfg.allowAsyncWorkloads = false;
                                                if (!use_separate_ui && attach_hudless)
                                                {
                                                    ID3D12Resource *const hudless_res = use_local_hudless
                                                        ? slot.fg_local_hudless.Get()
                                                        : fg.hudless.Get();
                                                    fg_cfg.HUDLessColor = ffxApiGetResourceDX12(
                                                        hudless_res, FFX_API_RESOURCE_STATE_COMMON);
                                                    fg_cfg.HUDLessColor.description.format =
                                                        ffxApiGetSurfaceFormatDX12(fg.hudless_format);
                                                }
                                                else
                                                {
                                                    fg_cfg.HUDLessColor = FfxApiResource {};
                                                }
                                                fg_cfg.flags = 0;
                                                fg_cfg.onlyPresentGenerated = false;
                                                fg_cfg.generationRect = {
                                                    0, 0,
                                                    static_cast<std::int32_t>(m_display_w),
                                                    static_cast<std::int32_t>(m_display_h)
                                                };
                                                fg_cfg.frameID = fg_frame_id;
                                                (void)m_fg_api.configure(&m_fg_ctx, &fg_cfg.header);
                                                m_fg_configured_enabled = run_fg;
                                                if (use_separate_ui)
                                                {
                                                    DXGI_FORMAT ui_dxgi_fmt = fg.ui->GetDesc().Format;
                                                    if (ui_dxgi_fmt == DXGI_FORMAT_UNKNOWN)
                                                        ui_dxgi_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
                                                    ID3D12Resource *const ui_res = use_local_ui
                                                        ? slot.fg_local_ui.Get()
                                                        : fg.ui.Get();
                                                    ffxConfigureDescFrameGenerationSwapChainRegisterUiResourceDX12 ui_reg {};
                                                    ui_reg.header.type =
                                                        FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_REGISTERUIRESOURCE_DX12;
                                                    ui_reg.uiResource = ffxApiGetResourceDX12(
                                                        ui_res, FFX_API_RESOURCE_STATE_COMMON);
                                                    ui_reg.uiResource.description.format =
                                                        ffxApiGetSurfaceFormatDX12(ui_dxgi_fmt);
                                                    ui_reg.flags = fg.ui_premul_alpha
                                                        ? FFX_FRAMEGENERATION_UI_COMPOSITION_FLAG_USE_PREMUL_ALPHA
                                                        : 0u;
                                                    const ffxReturnCode_t ui_rc =
                                                        m_fg_api.configure(&m_fg_sc_ctx, &ui_reg.header);
                                                    m_fg_ui_registered = true;
                                                    if (!m_fg_ui_sep_logged && m_cb.log)
                                                    {
                                                        m_fg_ui_sep_logged = true;
                                                        m_cb.log(std::string("d3d12_proxy_fg_ui_sep active=1 mode=") +
                                                                 (fg.ui_scene_in_hudless ? "hdr10_srv0" : "sdr_redirect") +
                                                                 " premul=" + (fg.ui_premul_alpha ? "1" : "0") +
                                                                 " local_ui=" + (use_local_ui ? "1" : "0") +
                                                                 " ui_fmt=" + std::to_string(static_cast<unsigned>(ui_dxgi_fmt)) +
                                                                 " rc=" + std::to_string(static_cast<int>(ui_rc)));
                                                    }
                                                }
                                                else
                                                {
                                                    unregister_fg_ui_locked();
                                                }
                                                if (run_fg && !m_fg_upscale_end_logged && m_cb.log)
                                                {
                                                    m_fg_upscale_end_logged = true;
                                                    m_cb.log("d3d12_proxy_fg_hudless_mode active=1 hudless=" +
                                                             std::to_string(attach_hudless ? 1 : 0) +
                                                             " local_hudless=" +
                                                             std::to_string(use_local_hudless ? 1 : 0) +
                                                             " ui_sep=" +
                                                             std::to_string(use_separate_ui ? 1 : 0) +
                                                             " source=" +
                                                             (use_separate_ui ? "separate_ui" : "phase2b") +
                                                             " size=" +
                                                             std::to_string(m_display_w) + "x" +
                                                             std::to_string(m_display_h) +
                                                             " fmt=" +
                                                             std::to_string(static_cast<unsigned>(
                                                                 m_real_format)));
                                                }
                                            }
                                        }
#endif
                                        D3D12_RESOURCE_BARRIER barriers[6] {};
                                        UINT pre_count = 2;
                                        barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                        barriers[0].Transition.pResource = bb_copy_src;
                                        barriers[0].Transition.Subresource =
                                            D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                        barriers[0].Transition.StateBefore =
                                            D3D12_RESOURCE_STATE_COMMON;
                                        barriers[0].Transition.StateAfter =
                                            D3D12_RESOURCE_STATE_COPY_SOURCE;
                                        barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                        barriers[1].Transition.pResource = real_bb;
                                        barriers[1].Transition.Subresource =
                                            D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                        barriers[1].Transition.StateBefore =
                                            D3D12_RESOURCE_STATE_PRESENT;
                                        barriers[1].Transition.StateAfter =
                                            D3D12_RESOURCE_STATE_COPY_DEST;
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                                        if (run_fg)
                                        {
                                            barriers[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                            barriers[2].Transition.pResource = fg.depth.Get();
                                            barriers[2].Transition.Subresource =
                                                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                            barriers[2].Transition.StateBefore =
                                                D3D12_RESOURCE_STATE_COMMON;
                                            barriers[2].Transition.StateAfter =
                                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                                            barriers[3].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                            barriers[3].Transition.pResource = fg.motion_vectors.Get();
                                            barriers[3].Transition.Subresource =
                                                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                            barriers[3].Transition.StateBefore =
                                                D3D12_RESOURCE_STATE_COMMON;
                                            barriers[3].Transition.StateAfter =
                                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                                            pre_count = 4;
                                        }
                                        if (use_separate_ui && use_local_ui)
                                        {
                                            barriers[4].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                            barriers[4].Transition.pResource = fg.ui.Get();
                                            barriers[4].Transition.Subresource =
                                                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                            barriers[4].Transition.StateBefore =
                                                D3D12_RESOURCE_STATE_COMMON;
                                            barriers[4].Transition.StateAfter =
                                                D3D12_RESOURCE_STATE_COPY_SOURCE;
                                            barriers[5].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                            barriers[5].Transition.pResource = slot.fg_local_ui.Get();
                                            barriers[5].Transition.Subresource =
                                                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                            barriers[5].Transition.StateBefore =
                                                D3D12_RESOURCE_STATE_COMMON;
                                            barriers[5].Transition.StateAfter =
                                                D3D12_RESOURCE_STATE_COPY_DEST;
                                            pre_count = 6;
                                        }
                                        else if (!use_separate_ui && attach_hudless && use_local_hudless)
                                        {
                                            barriers[4].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                            barriers[4].Transition.pResource = fg.hudless.Get();
                                            barriers[4].Transition.Subresource =
                                                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                            barriers[4].Transition.StateBefore =
                                                D3D12_RESOURCE_STATE_COMMON;
                                            barriers[4].Transition.StateAfter =
                                                D3D12_RESOURCE_STATE_COPY_SOURCE;
                                            barriers[5].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                            barriers[5].Transition.pResource = slot.fg_local_hudless.Get();
                                            barriers[5].Transition.Subresource =
                                                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                            barriers[5].Transition.StateBefore =
                                                D3D12_RESOURCE_STATE_COMMON;
                                            barriers[5].Transition.StateAfter =
                                                D3D12_RESOURCE_STATE_COPY_DEST;
                                            pre_count = 6;
                                        }
#endif
                                        cmd->ResourceBarrier(pre_count, barriers);
                                        cmd->CopyResource(real_bb, bb_copy_src);
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                                        if (use_separate_ui && use_local_ui)
                                            cmd->CopyResource(slot.fg_local_ui.Get(), fg.ui.Get());
                                        else if (!use_separate_ui && attach_hudless && use_local_hudless)
                                            cmd->CopyResource(slot.fg_local_hudless.Get(), fg.hudless.Get());
                                        if (run_fg)
                                        {
                                            ffxDispatchDescFrameGenerationPrepareV2 prep {};
                                            prep.header.type =
                                                FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
                                            prep.frameID = fg_frame_id;
                                            prep.flags = 0;
                                            prep.commandList = cmd;
                                            prep.renderSize = { fg.render_width, fg.render_height };
                                            prep.jitterOffset = { fg.jitter_x, fg.jitter_y };
                                            prep.motionVectorScale = { fg.mv_scale_x, fg.mv_scale_y };
                                            prep.frameTimeDelta = std::clamp(fg.frame_time_delta_ms, 0.1f, 250.0f);
                                            prep.reset = fg.reset;
                                            prep.cameraNear = fg.camera_near;
                                            prep.cameraFar = fg.camera_far;
                                            prep.cameraFovAngleVertical = fg.camera_fov_vertical;
                                            prep.viewSpaceToMetersFactor = 1.0f;
                                            prep.depth = ffxApiGetResourceDX12(
                                                fg.depth.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
                                            prep.depth.description.format =
                                                ffxApiGetSurfaceFormatDX12(fg.depth_format);
                                            prep.motionVectors = ffxApiGetResourceDX12(
                                                fg.motion_vectors.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
                                            prep.motionVectors.description.format =
                                                ffxApiGetSurfaceFormatDX12(fg.mv_format);
                                            prep.cameraPosition[0] = fg.camera_pose_valid ? fg.camera_position[0] : 0.0f;
                                            prep.cameraPosition[1] = fg.camera_pose_valid ? fg.camera_position[1] : 0.0f;
                                            prep.cameraPosition[2] = fg.camera_pose_valid ? fg.camera_position[2] : 0.0f;
                                            prep.cameraUp[0] = fg.camera_pose_valid ? fg.camera_up[0] : 0.0f;
                                            prep.cameraUp[1] = fg.camera_pose_valid ? fg.camera_up[1] : 1.0f;
                                            prep.cameraUp[2] = fg.camera_pose_valid ? fg.camera_up[2] : 0.0f;
                                            prep.cameraRight[0] = fg.camera_pose_valid ? fg.camera_right[0] : 1.0f;
                                            prep.cameraRight[1] = fg.camera_pose_valid ? fg.camera_right[1] : 0.0f;
                                            prep.cameraRight[2] = fg.camera_pose_valid ? fg.camera_right[2] : 0.0f;
                                            prep.cameraForward[0] = fg.camera_pose_valid ? fg.camera_forward[0] : 0.0f;
                                            prep.cameraForward[1] = fg.camera_pose_valid ? fg.camera_forward[1] : 0.0f;
                                            prep.cameraForward[2] = fg.camera_pose_valid ? fg.camera_forward[2] : 1.0f;
                                            if (m_cb.log &&
                                                ((m_fg_pose_logs < 4 &&
                                                  (fg_frame_id == 1 || fg_frame_id == 600 ||
                                                   fg_frame_id == 1200 || fg_frame_id == 1800)) ||
                                                 (!m_fg_world_pose_logged && prep.cameraFar > 1000.0f)))
                                            {
                                                if (!m_fg_world_pose_logged && prep.cameraFar > 1000.0f)
                                                    m_fg_world_pose_logged = true;
                                                else
                                                    ++m_fg_pose_logs;
                                                m_cb.log("d3d12_proxy_fg_pose fid=" +
                                                         std::to_string(fg_frame_id) +
                                                         " valid=" + std::to_string(fg.camera_pose_valid ? 1 : 0) +
                                                         " pos=" + std::to_string(prep.cameraPosition[0]) + "," +
                                                         std::to_string(prep.cameraPosition[1]) + "," +
                                                         std::to_string(prep.cameraPosition[2]) +
                                                         " fwd=" + std::to_string(prep.cameraForward[0]) + "," +
                                                         std::to_string(prep.cameraForward[1]) + "," +
                                                         std::to_string(prep.cameraForward[2]) +
                                                         " up=" + std::to_string(prep.cameraUp[0]) + "," +
                                                         std::to_string(prep.cameraUp[1]) + "," +
                                                         std::to_string(prep.cameraUp[2]) +
                                                         " fov=" + std::to_string(prep.cameraFovAngleVertical) +
                                                         " near=" + std::to_string(prep.cameraNear) +
                                                         " far=" + std::to_string(prep.cameraFar));
                                            }
                                            const ffxReturnCode_t prep_rc =
                                                m_fg_api.dispatch(&m_fg_ctx, &prep.header);
                                            if (prep_rc != FFX_API_RETURN_OK && m_cb.log &&
                                                m_fg_prep_err_logs < 3)
                                            {
                                                ++m_fg_prep_err_logs;
                                                m_cb.log("d3d12_proxy_fg prepare_failed rc=" +
                                                         std::to_string(static_cast<int>(prep_rc)));
                                            }
                                        }
#endif
                                        barriers[0].Transition.StateBefore =
                                            D3D12_RESOURCE_STATE_COPY_SOURCE;
                                        barriers[0].Transition.StateAfter =
                                            D3D12_RESOURCE_STATE_COMMON;
                                        barriers[1].Transition.StateBefore =
                                            D3D12_RESOURCE_STATE_COPY_DEST;
                                        barriers[1].Transition.StateAfter =
                                            D3D12_RESOURCE_STATE_PRESENT;
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                                        if (run_fg)
                                        {
                                            barriers[2].Transition.StateBefore =
                                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                                            barriers[2].Transition.StateAfter =
                                                D3D12_RESOURCE_STATE_COMMON;
                                            barriers[3].Transition.StateBefore =
                                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                                            barriers[3].Transition.StateAfter =
                                                D3D12_RESOURCE_STATE_COMMON;
                                        }
                                        if ((use_separate_ui && use_local_ui) ||
                                            (!use_separate_ui && attach_hudless && use_local_hudless))
                                        {
                                            barriers[4].Transition.StateBefore =
                                                D3D12_RESOURCE_STATE_COPY_SOURCE;
                                            barriers[4].Transition.StateAfter =
                                                D3D12_RESOURCE_STATE_COMMON;
                                            barriers[5].Transition.StateBefore =
                                                D3D12_RESOURCE_STATE_COPY_DEST;
                                            barriers[5].Transition.StateAfter =
                                                D3D12_RESOURCE_STATE_COMMON;
                                        }
#endif
                                        cmd->ResourceBarrier(pre_count, barriers);
                                        if (SUCCEEDED(slot.list->Close()))
                                        {
                                            ID3D12CommandList *lists[] = {cmd};
                                            m_present_queue->ExecuteCommandLists(1, lists);
                                            if (SUCCEEDED(m_present_queue->Signal(
                                                    m_fence12_d12.Get(), v2)))
                                            {
                                                slot.fence_value = v2;
                                                copy_ok = true;
                                            }
                                        }
                                    }
                                }
                                if (!copy_ok)
                                    (void)m_fence12_d12->Signal(v2);

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                                if (prof_sample)
                                {
                                    prof_t_exec12_end = prof_qpc();
                                    prof_has_exec12 = true;
                                }
#endif

                                // 沿用现行 tearing 标志与重试逻辑（:936-995）。
                                UINT eff_flags = flags;
                                bool auto_added_tearing = false;
                                const bool fullscreen =
                                    m_fullscreen.load(std::memory_order_acquire);
                                if (m_allow_tearing && sync_interval == 0 && !fullscreen &&
                                    (eff_flags & (DXGI_PRESENT_TEST | DXGI_PRESENT_RESTART)) == 0)
                                {
                                    if ((eff_flags & DXGI_PRESENT_ALLOW_TEARING) == 0)
                                    {
                                        eff_flags |= DXGI_PRESENT_ALLOW_TEARING;
                                        auto_added_tearing = true;
                                    }
                                }
                                else if ((eff_flags & DXGI_PRESENT_ALLOW_TEARING) != 0)
                                {
                                    eff_flags &= ~DXGI_PRESENT_ALLOW_TEARING;
                                }

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                                if (prof_sample)
                                    prof_t_present_start = prof_qpc();
#endif
                                hr = use_present1
                                    ? m_real_sc->Present1(sync_interval, eff_flags, params)
                                    : m_real_sc->Present(sync_interval, eff_flags);
                                if (hr == DXGI_ERROR_INVALID_CALL && auto_added_tearing)
                                {
                                    BOOL real_fs = FALSE;
                                    if (SUCCEEDED(m_real_sc->GetFullscreenState(&real_fs, nullptr)))
                                    {
                                        m_fullscreen.store(real_fs != FALSE,
                                                           std::memory_order_release);
                                    }
                                    eff_flags &= ~DXGI_PRESENT_ALLOW_TEARING;
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                                    // 2026-12-23（FFX FG 重塑）：tearing 重试前若 FG 已启用先禁用，避免同 frameID 二次回调。
                                    if (m_ffx_fg_mode && m_fg_ctx != nullptr &&
                                        m_fg_api.configure != nullptr && m_fg_configured_enabled)
                                    {
                                        ffxConfigureDescFrameGeneration fg_cfg {};
                                        fg_cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
                                        fg_cfg.swapChain = m_real_sc.Get();
                                        fg_cfg.frameGenerationCallback = nullptr;
                                        fg_cfg.frameGenerationCallbackUserContext = nullptr;
                                        fg_cfg.frameGenerationEnabled = false;
                                        fg_cfg.frameID = ++m_fg_frame_id;
                                        (void)m_fg_api.configure(&m_fg_ctx, &fg_cfg.header);
                                        m_fg_configured_enabled = false;
                                    }
#endif
                                    hr = use_present1
                                        ? m_real_sc->Present1(sync_interval, eff_flags, params)
                                        : m_real_sc->Present(sync_interval, eff_flags);
                                }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                                if (prof_sample)
                                {
                                    prof_t_present_end = prof_qpc();
                                    prof_has_present = true;
                                }
#endif

                                // Present 返回后（仍持锁，均为非阻塞提交）：v_post 信号并让 D3D11 Wait，
                                // 保证 CopyResource 完成前 D3D11 不会覆写共享 m_bb_d11；不设 m_pending_bb_wait_v2。
                                const UINT64 next_v_post = ++m_d12_fence_val;
                                if (SUCCEEDED(m_present_queue->Signal(m_fence12_d12.Get(), next_v_post)))
                                {
                                    slot.fence_value = next_v_post;
                                    if (SUCCEEDED(m_d11_ctx4->Wait(m_fence11_d12.Get(), next_v_post)))
                                    {
                                        v_post = next_v_post;
                                    }
                                    else
                                    {
                                        static std::atomic<std::uint32_t> s_wait_vpost_fail { 0 };
                                        const std::uint32_t n =
                                            s_wait_vpost_fail.fetch_add(1, std::memory_order_relaxed) + 1;
                                        if (m_cb.log && (n <= 4u || (n % 256u) == 0u))
                                            m_cb.log("d3d12_proxy wait_vpost_failed n=" +
                                                     std::to_string(n));
                                    }
                                }
                                else
                                {
                                    static std::atomic<std::uint32_t> s_sig_vpost_fail { 0 };
                                    const std::uint32_t n =
                                        s_sig_vpost_fail.fetch_add(1, std::memory_order_relaxed) + 1;
                                    if (m_cb.log && (n <= 4u || (n % 256u) == 0u))
                                        m_cb.log("d3d12_proxy signal_vpost_failed n=" +
                                                 std::to_string(n));
                                }

                                if (m_cb.log && m_present_log_count < 3)
                                {
                                    ++m_present_log_count;
                                    m_cb.log("d3d12_proxy_present n=" +
                                             std::to_string(m_present_log_count) +
                                             " sync=" + std::to_string(sync_interval) +
                                             " in_flags=" + std::to_string(flags) +
                                             " eff_flags=" + std::to_string(eff_flags) +
                                             " fs=" + std::to_string(
                                                 m_fullscreen.load(std::memory_order_acquire) ? 1 : 0) +
                                             " mode=" + (m_streamline_mode ? "streamline" :
                                                         (m_ffx_fg_mode ? "ffx_fg" : "1copy_reflex")) +
                                             " hr=" + std::to_string(static_cast<long>(hr)));
                                }
                            }
                        }
                    }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    if (prof_sample)
                    {
                        prof_t_sample_end = prof_qpc();
                        prof_snap.n = prof_n;
                        prof_snap.sig11_us =
                            prof_has_sig11 ? prof_us(prof_t_sig11_start, prof_t_sig11_end) : -1;
                        prof_snap.exec12_us =
                            prof_has_exec12 ? prof_us(prof_t_sig11_end, prof_t_exec12_end) : -1;
                        prof_snap.present_us =
                            prof_has_present ? prof_us(prof_t_present_start, prof_t_present_end) : -1;
                        if (m_prof_prev_qpc != 0 && m_prof_qpc_freq != 0 &&
                            prof_t_sample_end >= m_prof_prev_qpc)
                        {
                            prof_snap.avg_dt_us = static_cast<long long>(
                                (((prof_t_sample_end - m_prof_prev_qpc) * 1000000ULL) /
                                 m_prof_qpc_freq) / 256ULL);
                        }
                        m_prof_prev_qpc = prof_t_sample_end;
                        prof_snap.wait_v2_hits =
                            m_prof_wait_v2_hits.exchange(0, std::memory_order_relaxed);
                        prof_snap.wait_slot_hits =
                            m_prof_wait_slot_hits.exchange(0, std::memory_order_relaxed);
                        prof_snap.entry_fb_hits =
                            m_prof_entry_fallback_wait_hits.exchange(0, std::memory_order_relaxed);
                        prof_snap.wait_fail_hits =
                            m_prof_wait_fail_hits.exchange(0, std::memory_order_relaxed);
                        prof_log_fn = m_cb.log;
                    }
#endif
                }

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                if (prof_sample && prof_log_fn != nullptr)
                {
                    prof_log_fn(std::string("d3d12_proxy_prof mode=") +
                                (m_streamline_mode ? "streamline" : "1copy_reflex") +
                                " sig11_us=" +
                                std::to_string(prof_snap.sig11_us) +
                                " exec12_us=" + std::to_string(prof_snap.exec12_us) +
                                " present_us=" + std::to_string(prof_snap.present_us) +
                                " wait_v2_hits=" + std::to_string(prof_snap.wait_v2_hits) +
                                " wait_slot_hits=" + std::to_string(prof_snap.wait_slot_hits) +
                                " entry_fb_hits=" + std::to_string(prof_snap.entry_fb_hits) +
                                " wait_fail_hits=" + std::to_string(prof_snap.wait_fail_hits) +
                                " n=" + std::to_string(prof_snap.n) +
                                " avg_dt_us=" + std::to_string(prof_snap.avg_dt_us));
                }
#endif

                // 锁外调用 on_present_post（即使提前失败也闭合帧，避免 NgxDlssG present_pre_done 卡死）。
                if (m_streamline_mode && m_cb.streamline.on_present_post != nullptr)
                    m_cb.streamline.on_present_post(m_cb.streamline.user, this,
                                                    static_cast<std::int32_t>(hr), v_post);
                if (m_reflex_mode && reflex_sc && m_cb.reflex.on_present_post != nullptr)
                    m_cb.reflex.on_present_post(reflex_sc.Get(), static_cast<std::int32_t>(hr));
                return hr;
            }

            HRESULT present_locked(
                UINT sync_interval, UINT flags,
                const DXGI_PRESENT_PARAMETERS *params, bool use_present1)
            {
                if (m_streamline_mode || m_reflex_mode || m_ffx_fg_mode)
                    return present_sync(sync_interval, flags, params, use_present1);
                std::lock_guard<std::mutex> lock(m_mutex);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                note_present_prof_mode(1);
#endif
                if (flags & DXGI_PRESENT_TEST)
                {
                    if (!m_real_sc)
                        return E_FAIL;
                    drain_present_thread_locked();
                    return use_present1
                        ? m_real_sc->Present1(0, DXGI_PRESENT_TEST, params)
                        : m_real_sc->Present(0, DXGI_PRESENT_TEST);
                }
                if (!m_real_sc || !m_present_queue || !m_fence12_d11 || !m_fence11_d11 ||
                    !m_fence12_d12 || !m_fence11_d12 || !m_d11_ctx4 ||
                    !m_bb_d11 || !m_bb_d12 || m_real_bbs.empty())
                    return E_FAIL;

                const HRESULT prev_hr = m_last_present_hr.exchange(S_OK, std::memory_order_acq_rel);
                if (FAILED(prev_hr))
                    return prev_hr;

                // 2026-12-20（1-Copy）：若上一帧的延迟等待未在帧中被消费（非 3D 帧），
                // 先将其清空并确保上一帧已由后续 D3D11 帧对齐（此处保守同步避免悬空）。
                const UINT64 stale_v2 = m_pending_bb_wait_v2.exchange(0, std::memory_order_acq_rel);
                if (stale_v2 != 0)
                {
                    if (m_fence12_d12 && m_d11_ctx4 && m_fence12_d12->GetCompletedValue() < stale_v2)
                    {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                        m_prof_wait_v2_hits.fetch_add(1, std::memory_order_relaxed);
#endif
                        if (FAILED(m_d11_ctx4->Wait(m_fence11_d12.Get(), stale_v2)))
                            return E_FAIL;
                    }
                }

                // 2026-12-20：缩小 m_queue_mutex 临界区——仅在等待空位与最终入队瞬间持有。
                std::size_t inflight_now = 0;
                {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    UINT64 prof_qpc_q_enter = 0;
                    if ((m_prof_present_count.load(std::memory_order_relaxed) & 255u) == 255u)
                    {
                        LARGE_INTEGER c {};
                        QueryPerformanceCounter(&c);
                        prof_qpc_q_enter = static_cast<UINT64>(c.QuadPart);
                    }
#endif
                    {
                        std::unique_lock<std::mutex> qlock(m_queue_mutex);
                        m_space_cv.wait(qlock, [this]() {
                            const std::size_t pending = m_present_jobs.size() + (m_worker_busy ? 1u : 0u);
                            return m_worker_stop.load(std::memory_order_acquire) || pending < k_max_pending_presents;
                        });
                        if (m_worker_stop.load(std::memory_order_acquire))
                            return E_FAIL;
                    }

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    // 2026-12-20（Diag 1/256 采样剖析）：非采样帧不做任何计时或查询，保持零扰动。
                    const UINT64 prof_n = m_prof_present_count.fetch_add(1, std::memory_order_relaxed) + 1;
                    const bool prof_sample = ((prof_n & 255u) == 0);
                    long long prof_wait_q_us = -1;
                    UINT64 prof_qpc_start = 0;
                    UINT64 prof_qpc_sig11_end = 0;
                    auto qpc_now = []() -> UINT64
                    {
                        LARGE_INTEGER c {};
                        QueryPerformanceCounter(&c);
                        return static_cast<UINT64>(c.QuadPart);
                    };
                    if (prof_sample)
                    {
                        const UINT64 prof_qpc_queue_done = qpc_now();
                        if (m_prof_qpc_freq != 0 && prof_qpc_q_enter != 0 && prof_qpc_queue_done >= prof_qpc_q_enter)
                        {
                            prof_wait_q_us = static_cast<long long>(
                                ((prof_qpc_queue_done - prof_qpc_q_enter) * 1000000ULL) / m_prof_qpc_freq);
                        }
                        prof_qpc_start = qpc_now();
                    }
#endif

                    // 1) 1-Copy 模式：D3D11 主线程不再做 4K CopyResource，只 Signal(v1) 并预分配单调 v2。
                    const UINT64 v1 = ++m_d11_fence_val;
                    const UINT64 v2 = ++m_d12_fence_val;
                    if (FAILED(m_d11_ctx4->Signal(m_fence11_d11.Get(), v1)))
                        return E_FAIL;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    if (prof_sample)
                        prof_qpc_sig11_end = qpc_now();
#endif

                    PresentJob job {};
                    job.v1 = v1;
                    job.v2 = v2;
                    job.sync_interval = sync_interval;
                    job.flags = flags;
                    job.use_present1 = use_present1;
                    if (use_present1 && params != nullptr)
                    {
                        job.has_params = true;
                        if (params->pScrollRect != nullptr)
                        {
                            job.has_scroll_rect = true;
                            job.scroll_rect = *params->pScrollRect;
                        }
                        if (params->pScrollOffset != nullptr)
                        {
                            job.has_scroll_offset = true;
                            job.scroll_offset = *params->pScrollOffset;
                        }
                        if (params->pDirtyRects != nullptr && params->DirtyRectsCount > 0)
                        {
                            job.dirty_rects.assign(params->pDirtyRects,
                                                    params->pDirtyRects + params->DirtyRectsCount);
                        }
                    }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    job.prof_sample = prof_sample;
#endif
                    {
                        std::lock_guard<std::mutex> qlock(m_queue_mutex);
                        if (m_worker_stop.load(std::memory_order_acquire))
                            return E_FAIL;
                        m_present_jobs.push_back(std::move(job));
                        inflight_now = m_present_jobs.size() + (m_worker_busy ? 1u : 0u);
                    }
                    m_worker_cv.notify_one();

                    // 2026-12-20（1-Copy 延迟等待）：若本帧走过 3D 超分路径，将 Wait(v2) 推迟到
                    // 下一帧 Ffx12Backend::dispatch 后（此时 40 us 拷贝早已完成，零 GPU 停顿）；
                    // 菜单/加载等非 3D 帧无帧中回调，保守在 Present 末尾等待 v2。
                    if (m_midframe_seen_this_frame.exchange(false, std::memory_order_acq_rel))
                    {
                        m_pending_bb_wait_v2.store(v2, std::memory_order_release);
                    }
                    else
                    {
                        m_pending_bb_wait_v2.store(0, std::memory_order_release);
                        if (m_fence12_d12->GetCompletedValue() < v2)
                        {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                            m_prof_wait_v2_hits.fetch_add(1, std::memory_order_relaxed);
#endif
                            if (FAILED(m_d11_ctx4->Wait(m_fence11_d12.Get(), v2)))
                                return E_FAIL;
                        }
                    }

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    if (prof_sample)
                    {
                        const UINT64 prof_qpc_enqueue_end = qpc_now();
                        long long avg_dt_us = -1;
                        if (m_prof_prev_qpc != 0 && m_prof_qpc_freq != 0 && prof_qpc_enqueue_end >= m_prof_prev_qpc)
                        {
                            avg_dt_us = static_cast<long long>(
                                (((prof_qpc_enqueue_end - m_prof_prev_qpc) * 1000000ULL) / m_prof_qpc_freq) / 256ULL);
                        }
                        m_prof_prev_qpc = prof_qpc_enqueue_end;
                        if (m_cb.log)
                        {
                            auto us_between = [](UINT64 freq, UINT64 a, UINT64 b) -> long long
                            {
                                if (freq == 0 || b < a)
                                    return -1;
                                return static_cast<long long>(((b - a) * 1000000ULL) / freq);
                            };
                            m_cb.log("d3d12_proxy_prof n=" + std::to_string(prof_n) +
                                     " avg_dt_us=" + std::to_string(avg_dt_us) +
                                     " wait_q_us=" + std::to_string(prof_wait_q_us) +
                                     " wait_v1_us=" + std::to_string(m_prof_last_wait_v1_us.load(std::memory_order_relaxed)) +
                                     " sig11_cpu_us=" + std::to_string(us_between(m_prof_qpc_freq, prof_qpc_start, prof_qpc_sig11_end)) +
                                     " enqueue_cpu_us=" + std::to_string(us_between(m_prof_qpc_freq, prof_qpc_sig11_end, prof_qpc_enqueue_end)) +
                                     " exec12_cpu_us=" + std::to_string(m_prof_last_exec12_us.load(std::memory_order_relaxed)) +
                                     " present_cpu_us=" + std::to_string(m_prof_last_present_us.load(std::memory_order_relaxed)) +
                                     " copy12_gpu_us=" + std::to_string(m_prof_last_copy12_gpu_us.load(std::memory_order_relaxed)) +
                                     " wait_v2_hits=" + std::to_string(m_prof_wait_v2_hits.exchange(0, std::memory_order_relaxed)) +
                                     " wait_slot_hits=" + std::to_string(m_prof_wait_slot_hits.exchange(0, std::memory_order_relaxed)) +
                                     " inflight=" + std::to_string(inflight_now));
                        }
                    }
#endif
                }
                return S_OK;
            }

            void destroy()
            {
                if (m_torn_down.exchange(true, std::memory_order_acq_rel))
                    return;
                if (g_exiting.load(std::memory_order_acquire))
                {
                    SwapChainProxy *expected = this;
                    g_active_proxy.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
                    detach_com_on_process_exit();
                    // 进程退出期不调用 on_destroy 回调：避免在 loader lock 下阻塞取上层锁；
                    // 上层模块的 detach_on_process_exit 会自行清空外部设备绑定。
                    return;
                }
                // 2026-12-20（销毁归属判定）：先 CAS 确认当前销毁的代理是否为活跃代理；
                // 销毁旧代理 A 时若活跃代理已切换为 B，不得触发 on_destroy 误清空 B 的外部设备绑定。
                bool was_active = false;
                {
                    std::lock_guard<std::mutex> lc(g_active_proxy_lifecycle_mutex);
                    SwapChainProxy *expected = this;
                    was_active =
                        g_active_proxy.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
                }
                // 2026-12-20：正常析构顺序：
                // CAS g_active_proxy=nullptr → 锁外 on_suspend_pre("destroy") → 持锁停线程+等 GPU 空闲 →
                // 锁外 on_destroy → 释放全部资源。
                if (m_streamline_mode && m_streamline_ready &&
                    m_cb.streamline.on_suspend_pre != nullptr)
                {
                    m_cb.streamline.on_suspend_pre(m_cb.streamline.user, this, "destroy");
                }
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    stop_present_thread_locked();
                    (void)wait_idle_locked();
                }
                if (m_streamline_mode && m_streamline_ready &&
                    m_cb.streamline.on_destroy != nullptr)
                {
                    m_cb.streamline.on_destroy(m_cb.streamline.user, this);
                }
                // 2026-12-20：统一代理销毁回调在锁外调用，对 Streamline 与普通代理均生效；
                // 仅在 init 成功且本代理确为当前活跃代理（was_active）时触发一次，
                // 避免建链失败回退重试或旧代理延迟析构时误清空新活动代理的设备绑定。
                if (was_active && m_init_ok && !m_on_destroy_called && m_cb.on_destroy != nullptr)
                {
                    m_on_destroy_called = true;
                    m_cb.on_destroy();
                }
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    {
                        std::lock_guard<std::mutex> fg_lock(m_fg_stage_mutex);
                        m_staged_fg = {};
                    }
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                    // 2026-12-20（AMD SDK 关停顺序）：先永久清零 m_fg_active → 再禁并销毁 FG 上下文 → 再销毁 FG 交换链上下文 → 最后释放交换链 COM 引用。
                    m_fg_active.store(false, std::memory_order_release);
                    destroy_fg_context_locked();
                    destroy_fg_swapchain_context_locked();
#endif
                    destroy_release_all();
                }
            }

            void destroy_release_all()
            {
                // 2026-12-21（子资源先于设备释放）：先释放依赖 m_d12_dev 的子对象（命令槽、
                // 围栏、诊断查询缓冲），再释放 m_real_sc / m_present_queue / m_proxy_factory /
                // m_d12_dev_proxy / m_d12_dev，避免 D3D12 设备先归零导致子对象析构访问失效设备。
                release_backbuffers_locked();
                for (CmdSlot &slot : m_slots)
                {
                    slot.list.Reset();
                    slot.allocator.Reset();
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                    slot.retained_fg_depth.Reset();
                    slot.retained_fg_mv.Reset();
                    slot.retained_fg_hudless.Reset();
                    slot.retained_fg_ui.Reset();
                    slot.fg_local_hudless.Reset();
                    slot.fg_local_ui.Reset();
#endif
                    if (slot.event != nullptr)
                    {
                        CloseHandle(slot.event);
                        slot.event = nullptr;
                    }
                    slot.fence_value = 0;
                }
                m_fence11_d11.Reset();
                m_fence12_d11.Reset();
                m_fence11_d12.Reset();
                m_fence12_d12.Reset();
                m_hudless_yflip_cs.Reset();
                m_hudless_ui_yflip_cs.Reset();
                m_ui_cb.Reset();
                m_sdr_ui_shadow_cache.clear();
                m_d11_fence_val = 0;
                m_d12_fence_val = 0;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                m_d12_ts_readback.Reset();
                m_d12_ts_heap.Reset();
                m_d12_ts_inflight = false;
#endif
                if (m_real_sc)
                {
                    // 2026-12-21（退出期窗口安全）：仅在全屏状态下调用 SetFullscreenState(FALSE)，
                    // 避免窗口关闭或已销毁时对失效 HWND 发起模式切换。
                    if (m_fullscreen.load(std::memory_order_acquire))
                        m_real_sc->SetFullscreenState(FALSE, nullptr);
                    m_real_sc.Reset();
                }
                m_present_queue.Reset();
                m_proxy_factory.Reset();
                m_d12_dev_proxy.Reset();
                m_d12_dev.Reset();
                m_d11_ctx4.Reset();
                m_d11_ctx.Reset();
                m_d11_dev5.Reset();
                m_d11_dev.Reset();
                if (m_idle_event != nullptr)
                {
                    CloseHandle(m_idle_event);
                    m_idle_event = nullptr;
                }
                if (m_v1_event != nullptr)
                {
                    CloseHandle(m_v1_event);
                    m_v1_event = nullptr;
                }
                if (m_stop_event != nullptr)
                {
                    CloseHandle(m_stop_event);
                    m_stop_event = nullptr;
                }
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                if (m_fg_api.owned && m_fg_api.module != nullptr)
                    FreeLibrary(m_fg_api.module);
                m_fg_api = {};
#endif
            }

            // 2026-12-20（Stage B，loader-lock 纪律）：仅 Detach() 全部 ComPtr，零 COM Release /
            // 零 join / 零 CloseHandle / 零 Streamline 回调；进程退出时由 OS 回收资源。
            void detach_com_on_process_exit()
            {
                (void)m_d11_dev.Detach();
                (void)m_d11_dev5.Detach();
                (void)m_d11_ctx.Detach();
                (void)m_d11_ctx4.Detach();
                (void)m_d12_dev.Detach();
                (void)m_d12_dev_proxy.Detach();
                (void)m_present_queue.Detach();
                (void)m_proxy_factory.Detach();
                (void)m_real_sc.Detach();
                for (ComPtr<ID3D12Resource> &bb : m_real_bbs)
                    (void)bb.Detach();
                m_real_bbs.clear();
                if (g_active_bb_d11.load(std::memory_order_relaxed) == m_bb_d11.Get())
                    g_active_bb_d11.store(nullptr, std::memory_order_release);
                (void)m_bb_d11.Detach();
                (void)m_bb_d12.Detach();
                (void)m_staged_fg.hudless.Detach();
                (void)m_staged_fg.ui.Detach();
                (void)m_staged_fg.depth.Detach();
                (void)m_staged_fg.motion_vectors.Detach();
                (void)m_staged_fg.upscale_fence.Detach();
                for (std::size_t i = 0; i < k_hudless_ring; ++i)
                {
                    (void)m_hudless_uav[i].Detach();
                    (void)m_hudless_d12[i].Detach();
                    (void)m_hudless_d11[i].Detach();
                    (void)m_ui_rtv[i].Detach();
                    (void)m_ui_uav[i].Detach();
                    (void)m_ui_d12[i].Detach();
                    (void)m_ui_d11[i].Detach();
                }
                (void)m_hudless_yflip_cs.Detach();
                (void)m_hudless_ui_yflip_cs.Detach();
                (void)m_ui_cb.Detach();
                (void)m_sdr_ui_orig_bs.Detach();
                for (ShadowBlendEntry &e : m_sdr_ui_shadow_cache)
                    (void)e.bs.Detach();
                m_sdr_ui_shadow_cache.clear();
                (void)m_fence12_d11.Detach();
                (void)m_fence11_d11.Detach();
                (void)m_fence12_d12.Detach();
                (void)m_fence11_d12.Detach();
                for (CmdSlot &slot : m_slots)
                {
                    (void)slot.allocator.Detach();
                    (void)slot.list.Detach();
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                    (void)slot.retained_fg_depth.Detach();
                    (void)slot.retained_fg_mv.Detach();
                    (void)slot.retained_fg_hudless.Detach();
                    (void)slot.retained_fg_ui.Detach();
                    (void)slot.fg_local_hudless.Detach();
                    (void)slot.fg_local_ui.Detach();
#endif
                    slot.event = nullptr;
                    slot.fence_value = 0;
                }
                m_idle_event = nullptr;
                m_v1_event = nullptr;
                m_stop_event = nullptr;
                m_worker_thread = nullptr;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                (void)m_d12_ts_readback.Detach();
                (void)m_d12_ts_heap.Detach();
                m_d12_ts_inflight = false;
#endif
            }

            std::atomic<ULONG> m_ref { 1 };
            std::atomic<bool> m_torn_down { false };
            std::mutex m_mutex;
            ComPtr<ID3D11Device> m_d11_dev;
            ComPtr<ID3D11Device5> m_d11_dev5;
            ComPtr<ID3D11DeviceContext> m_d11_ctx;
            ComPtr<ID3D11DeviceContext4> m_d11_ctx4;
            ComPtr<ID3D12Device> m_d12_dev;
            ComPtr<ID3D12Device> m_d12_dev_proxy;
            ComPtr<ID3D12CommandQueue> m_present_queue;
            ComPtr<IDXGIFactory2> m_proxy_factory;
            ComPtr<IDXGISwapChain4> m_real_sc;
            std::vector<ComPtr<ID3D12Resource>> m_real_bbs;
            ComPtr<ID3D11Texture2D> m_bb_d11;
            ComPtr<ID3D12Resource> m_bb_d12;
            // 2026-12-21（P1）：帧中回调与 Present 可能分属不同线程，两个跨帧状态必须原子。
            std::atomic<UINT64> m_pending_bb_wait_v2 { 0 };
            std::atomic<bool> m_midframe_seen_this_frame { false };
            bool m_streamline_mode = false;
            bool m_reflex_mode = false;
            bool m_ffx_fg_mode = false;
            bool m_streamline_ready = false;
            bool m_init_ok = false;
            bool m_on_destroy_called = false;
            std::uint32_t m_present_log_count = 0;
            int m_last_logged_color_space = -1;
            ComPtr<ID3D12Fence> m_fence12_d11;
            ComPtr<ID3D11Fence> m_fence11_d11;
            UINT64 m_d11_fence_val = 0;
            ComPtr<ID3D12Fence> m_fence12_d12;
            ComPtr<ID3D11Fence> m_fence11_d12;
            UINT64 m_d12_fence_val = 0;
            HANDLE m_idle_event = nullptr;
            std::array<CmdSlot, 4> m_slots {};
            std::uint32_t m_cursor = 0;
            DXGI_SWAP_CHAIN_DESC1 m_game_desc1 {};
            HWND m_hwnd = nullptr;
            bool m_allow_tearing = false;
            std::atomic<bool> m_fullscreen { false };
            std::atomic<bool> m_hdr10 { false };
            std::atomic<bool> m_fg_active { false };
            UINT m_display_w = 0;
            UINT m_display_h = 0;
            DXGI_FORMAT m_real_format = DXGI_FORMAT_UNKNOWN;
            RetainedFgFrame m_staged_fg {};
            std::mutex m_fg_stage_mutex;
            static constexpr std::size_t k_hudless_ring = 4;
            std::array<ComPtr<ID3D11Texture2D>, k_hudless_ring> m_hudless_d11 {};
            std::array<ComPtr<ID3D11UnorderedAccessView>, k_hudless_ring> m_hudless_uav {};
            std::array<ComPtr<ID3D12Resource>, k_hudless_ring> m_hudless_d12 {};
            ComPtr<ID3D11ComputeShader> m_hudless_yflip_cs;
            std::uint32_t m_hudless_cursor = 0;
            std::atomic<bool> m_hudless_enabled { false };
            std::atomic<bool> m_hudless_armed { false };
            std::atomic<bool> m_bb_rtv_bound { false };
            std::atomic<bool> m_non_bb_cache_clear_req { false };
            ID3D11RenderTargetView *m_cached_bb_rtv = nullptr;
            std::array<ID3D11RenderTargetView *, 16> m_non_bb_rtv_cache {};
            std::size_t m_non_bb_rtv_cursor = 0;
            std::uint32_t m_hudless_cap_logs = 0;
            std::uint32_t m_hudless_miss_frames = 0;
            bool m_hudless_miss_logged = false;
            std::uint64_t m_hudless_diag_bb_seen = 0;
            std::uint64_t m_hudless_diag_vp_reject = 0;
            std::uint64_t m_hudless_diag_blend_reject = 0;
            std::array<ComPtr<ID3D11Texture2D>, k_hudless_ring> m_ui_d11 {};
            std::array<ComPtr<ID3D11RenderTargetView>, k_hudless_ring> m_ui_rtv {};
            std::array<ComPtr<ID3D11UnorderedAccessView>, k_hudless_ring> m_ui_uav {};
            std::array<ComPtr<ID3D12Resource>, k_hudless_ring> m_ui_d12 {};
            ComPtr<ID3D11ComputeShader> m_hudless_ui_yflip_cs;
            ComPtr<ID3D11Buffer> m_ui_cb;
            int m_ui_cb_hdr10 = -1;
            int m_ui_cb_srgb = -1;
            bool m_ui_ring_ready = false;
            bool m_sdr_ui_ring_ready = false;
            std::atomic<bool> m_sdr_ui_redirect_active { false };
            bool m_sdr_ui_bb_bound = false;
            std::size_t m_sdr_ui_slot = 0;
            ComPtr<ID3D11BlendState> m_sdr_ui_orig_bs;
            FLOAT m_sdr_ui_orig_bf[4] { 1.0f, 1.0f, 1.0f, 1.0f };
            UINT m_sdr_ui_orig_mask = 0xFFFFFFFFu;
            bool m_sdr_ui_orig_need_shadow = false;
            bool m_sdr_ui_shadow_bound = false;
            struct ShadowBlendEntry
            {
                D3D11_BLEND_DESC desc {};
                ComPtr<ID3D11BlendState> bs;
            };
            std::vector<ShadowBlendEntry> m_sdr_ui_shadow_cache;
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
            bool m_fg_local_hudless_logged = false;
            bool m_fg_dequant_logged = false;
            bool m_fg_ui_registered = false;
            bool m_fg_ui_sep_logged = false;
            FgRuntimeApi m_fg_api {};
            ffxContext m_fg_sc_ctx = nullptr;
            ffxContext m_fg_ctx = nullptr;
            bool m_fg_sc_active = false;
            bool m_fg_ctx_hdr10 = false;
            bool m_fg_ctx_failed = false;
            bool m_fg_configured_enabled = false;
            UINT64 m_fg_frame_id = 0;
            std::atomic<UINT64> m_fg_last_dispatched_frame_id { 0 };
            std::atomic<bool> m_last_fg_reset { false };
            std::atomic<std::uint32_t> m_fg_cb_log_count { 0 };
            std::uint32_t m_fg_prep_err_logs = 0;
            std::uint32_t m_fg_pose_logs = 0;
            bool m_fg_world_pose_logged = false;
            DXGI_FORMAT m_fg_hudless_expected_fmt = DXGI_FORMAT_UNKNOWN;
            bool m_fg_upscale_end_logged = false;
#endif
            CreateCallbacks m_cb {};
            static constexpr std::size_t k_max_pending_presents = 2;
            std::mutex m_queue_mutex;
            std::condition_variable m_worker_cv;
            std::condition_variable m_space_cv;
            std::deque<PresentJob> m_present_jobs;
            bool m_worker_busy = false;
            std::atomic<bool> m_worker_stop { false };
            HANDLE m_worker_thread = nullptr;
            HANDLE m_v1_event = nullptr;
            HANDLE m_stop_event = nullptr;
            std::atomic<HRESULT> m_last_present_hr { S_OK };
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
            // 2026-12-20：Diag 1/256 帧采样剖析（Release 构型不展开，零开销）。
            ComPtr<ID3D12QueryHeap> m_d12_ts_heap;
            ComPtr<ID3D12Resource> m_d12_ts_readback;
            UINT64 m_d12_ts_freq = 0;
            bool m_d12_ts_inflight = false;
            std::atomic<UINT64> m_prof_present_count { 0 };
            UINT64 m_prof_qpc_freq = 0;
            UINT64 m_prof_prev_qpc = 0;
            // 2026-12-21（复审）：midframe 回调与 Present 可能分属不同线程，计数一律原子。
            std::atomic<std::uint32_t> m_prof_wait_v2_hits { 0 };
            std::atomic<std::uint32_t> m_prof_wait_slot_hits { 0 };
            std::atomic<std::uint32_t> m_prof_entry_fallback_wait_hits { 0 };
            std::atomic<std::uint32_t> m_prof_wait_fail_hits { 0 };
            std::uint32_t m_prof_mode = 0; // 0=未采样 1=1copy 2=streamline（m_mutex 保护）
            UINT64 m_prof_last_d12_ts_v2 = 0;
            std::atomic<long long> m_prof_last_exec12_us { -1 };
            std::atomic<long long> m_prof_last_present_us { -1 };
            std::atomic<long long> m_prof_last_copy12_gpu_us { -1 };
            std::atomic<long long> m_prof_last_wait_v1_us { -1 };
#endif
        };
    }

    void notify_midframe_before_backbuffer_write()
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        if (proxy != nullptr)
            proxy->on_midframe_before_backbuffer_write();
    }

    ID3D11Texture2D *get_backbuffer_d11_raw() noexcept
    {
        return g_active_bb_d11.load(std::memory_order_acquire);
    }

    bool is_frame_gen_active()
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        return proxy != nullptr && proxy->is_fg_active();
    }

    void submit_midframe_fg_data(const FgFrameData &data)
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        if (proxy != nullptr)
            proxy->on_midframe_fg_data(data);
    }

    bool get_d12_completed_value(std::uint64_t &out) noexcept
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        if (proxy == nullptr)
            return false;
        return proxy->get_d12_completed_value(out);
    }

    void detach_on_process_exit() noexcept
    {
        // 2026-12-20（Stage B，loader-lock 安全）：无锁原子置位 + exchange 活动代理 + Detach 全部 ComPtr。
        g_exiting.store(true, std::memory_order_release);
        g_active_bb_d11.store(nullptr, std::memory_order_release);
        SwapChainProxy *proxy = g_active_proxy.exchange(nullptr, std::memory_order_acq_rel);
        if (proxy != nullptr)
            proxy->detach_for_process_exit();
    }

    // 2026-12-23（Phase 2B 恢复）：5 个 HUDLess 抓帧入口转发。
    bool is_hudless_enabled()
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        return proxy != nullptr && proxy->is_hudless_active();
    }

    void on_om_set_render_targets(UINT count, ID3D11RenderTargetView *const *rtvs)
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        if (proxy != nullptr)
            proxy->on_om_set_render_targets(count, rtvs);
    }

    bool should_capture_hudless_now()
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        return proxy != nullptr && proxy->should_capture_hudless_now();
    }

    bool verify_hudless_draw_target(ID3D11DeviceContext *context)
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        return proxy != nullptr && proxy->verify_hudless_draw_target(context);
    }

    void capture_hudless_after_draw(ID3D11DeviceContext *context, bool indexed)
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        if (proxy != nullptr)
            proxy->capture_hudless_after_draw(context, indexed);
    }

    // 2026-12-23（SDR 独立 UI 重定向）：零重入原始 D3D11 OM 虚函数注入与转发入口。
    void set_d3d11_orig_fns(
        OrigOmSetRenderTargetsFn orig_om_set_rt,
        OrigOmSetRenderTargetsAndUavsFn orig_om_set_rt_uavs,
        OrigOmSetBlendStateFn orig_om_set_blend) noexcept
    {
        if (orig_om_set_rt != nullptr)
            g_orig_om_set_rt.store(orig_om_set_rt, std::memory_order_release);
        if (orig_om_set_rt_uavs != nullptr)
            g_orig_om_set_rt_uavs.store(orig_om_set_rt_uavs, std::memory_order_release);
        if (orig_om_set_blend != nullptr)
            g_orig_om_set_blend.store(orig_om_set_blend, std::memory_order_release);
    }

    bool is_sdr_ui_redirect_active() noexcept
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        return proxy != nullptr && proxy->is_sdr_ui_redirect_active();
    }

    void on_sdr_om_set_render_targets(
        ID3D11DeviceContext *context, UINT count,
        ID3D11RenderTargetView *const *rtvs, ID3D11DepthStencilView *dsv) noexcept
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        if (proxy != nullptr)
        {
            proxy->on_sdr_om_set_render_targets(context, count, rtvs, dsv);
            return;
        }
        const OrigOmSetRenderTargetsFn orig_rt = g_orig_om_set_rt.load(std::memory_order_acquire);
        if (orig_rt != nullptr)
            orig_rt(context, count, rtvs, dsv);
    }

    void on_sdr_om_set_render_targets_and_uavs(
        ID3D11DeviceContext *context, UINT rt_count,
        ID3D11RenderTargetView *const *rtvs, ID3D11DepthStencilView *dsv,
        UINT uav_start, UINT uav_count,
        ID3D11UnorderedAccessView *const *uavs, const UINT *uav_init_counts) noexcept
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        if (proxy != nullptr)
        {
            proxy->on_sdr_om_set_render_targets_and_uavs(
                context, rt_count, rtvs, dsv, uav_start, uav_count, uavs, uav_init_counts);
            return;
        }
        const OrigOmSetRenderTargetsAndUavsFn orig_rt_uavs =
            g_orig_om_set_rt_uavs.load(std::memory_order_acquire);
        if (orig_rt_uavs != nullptr)
            orig_rt_uavs(context, rt_count, rtvs, dsv, uav_start, uav_count, uavs, uav_init_counts);
    }

    void on_sdr_om_set_blend_state(
        ID3D11DeviceContext *context, ID3D11BlendState *blend_state,
        const FLOAT blend_factor[4], UINT sample_mask) noexcept
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        if (proxy != nullptr)
        {
            proxy->on_sdr_om_set_blend_state(context, blend_state, blend_factor, sample_mask);
            return;
        }
        const OrigOmSetBlendStateFn orig_bs = g_orig_om_set_blend.load(std::memory_order_acquire);
        if (orig_bs != nullptr)
            orig_bs(context, blend_state, blend_factor, sample_mask);
    }

    void shutdown_before_process_exit(void (*before_d3d12_release)()) noexcept
    {
        // 2026-12-21（退出期前置清理）：在宿主 ExitProcess 进入 loader lock 前置位 g_exiting，
        // 使其他残留代理析构/Present 走无 Streamline 回调的快速路径，再摘除并排空活跃代理。
        g_exiting.store(true, std::memory_order_release);
        g_active_bb_d11.store(nullptr, std::memory_order_release);
        SwapChainProxy *proxy = nullptr;
        {
            std::lock_guard<std::mutex> lc(g_active_proxy_lifecycle_mutex);
            SwapChainProxy *cand = g_active_proxy.exchange(nullptr, std::memory_order_acq_rel);
            if (cand != nullptr && cand->try_add_ref())
                proxy = cand;
        }
        if (proxy != nullptr)
        {
            proxy->shutdown_before_process_exit_member(before_d3d12_release);
            proxy->Release();
        }
    }

    HRESULT create_swap_chain_for_hwnd(
        IDXGIFactory2 *factory,
        OrigCreateSwapChainForHwndFn orig_create_fn,
        ID3D11Device *d11_device,
        HWND hwnd,
        const DXGI_SWAP_CHAIN_DESC1 *req_desc,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreen_desc,
        IDXGIOutput *restrict_to_output,
        const CreateCallbacks &callbacks,
        CreateResult &out)
    {
        out.proxy_swapchain = nullptr;
        out.d12_device = nullptr;
        if (d11_device == nullptr || hwnd == nullptr || req_desc == nullptr)
            return E_INVALIDARG;

        SwapChainProxy *proxy = new (std::nothrow) SwapChainProxy();
        if (proxy == nullptr)
            return E_OUTOFMEMORY;

        HRESULT hr = proxy->init(factory, orig_create_fn, d11_device, hwnd,
                                 req_desc, fullscreen_desc, restrict_to_output, callbacks);
        if (FAILED(hr))
        {
            proxy->Release();
            return hr;
        }
        // 借出 IDXGISwapChain1*（持有代理的 1 份引用）以及内部 D3D12 设备（AddRef 保护）。
        ID3D12Device *d12 = proxy->d12_device_borrowed();
        if (d12 != nullptr)
            d12->AddRef();
        out.d12_device = d12;
        out.proxy_swapchain = static_cast<IDXGISwapChain1 *>(proxy);
        return S_OK;
    }
}
