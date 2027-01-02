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
#include "AmdAntiLag2.h"
#include "AmdFfxDriverUpgrade.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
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

        // 2026-12-27（FrameLatency 所有权守卫）：编译期锚定纯逻辑常量与 DXGI SDK 枚举一致。
        static_assert(
            d3d12_proxy::kFrameLatencyWaitableFlag ==
                static_cast<std::uint32_t>(DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT),
            "waitable flag mismatch");

        // 2026-12-27（DLSS-G 审计 Batch C）：SEH 保护对 Streamline 内部围栏指针的 QueryInterface。
        __declspec(noinline) static HRESULT se_qi_d3d12_fence(
            void *raw_iface, ID3D12Fence **out_fence) noexcept
        {
            if (raw_iface == nullptr || out_fence == nullptr)
                return E_INVALIDARG;
            *out_fence = nullptr;
            __try
            {
                return reinterpret_cast<IUnknown *>(raw_iface)->QueryInterface(
                    IID_PPV_ARGS(out_fence));
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                *out_fence = nullptr;
                return E_FAIL;
            }
        }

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
            // 2026-12-23（FFX FG 重塑）：保持本帧 FfxBackend 导出的纯原生 D3D12 捕获槽资源存活，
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
            // 2026-12-25（方案 2 直派发 FG）：第二段真实帧呈现命令列表 + 本地真实帧副本（解除 v2 等待半帧节拍的阻塞）。
            ComPtr<ID3D12CommandAllocator> direct_real_allocator;
            ComPtr<ID3D12GraphicsCommandList> direct_real_list;
            ComPtr<ID3D12Resource> direct_local_real;
            UINT direct_local_real_w = 0;
            UINT direct_local_real_h = 0;
            DXGI_FORMAT direct_local_real_fmt = DXGI_FORMAT_UNKNOWN;
            UINT64 direct_slot_fence_val = 0;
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
            // 2026-12-24（Perf #21）：缓存独立 UI 环格式，消除每帧 2 次 fg.ui->GetDesc()。
            DXGI_FORMAT ui_format = DXGI_FORMAT_UNKNOWN;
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
            // 2026-12-24（Perf #9）：本帧 HUDLess/UI 4 槽环索引（无效为 0xFFFFFFFFu），用于逐槽守护 v2 围栏。
            std::uint32_t hudless_slot = 0xFFFFFFFFu;
        };

        // 2026-12-24（Perf #5，对齐 7645280/2e7c0b9）：FFX FG 专用异步 Present 任务。
        // 主线程只做 Signal(v1)+入队，工作线程等 D3D11 v1 完成后才提交 D3D12 Present，
        // 消除未就绪跨设备围栏导致 Dxgkrnl Present 3-10 ms 抖动尖峰。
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
            RetainedFgFrame fg {};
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
        // 2026-12-25（OSD 帧生成热启停）：FFX FG 运行期插帧开关（默认 true，与启动配置一致）。
        std::atomic<bool> g_fg_runtime_enabled { true };
        // 2026-12-23（SDR 独立 UI 重定向）：零重入原始 D3D11 OM 虚函数指针。
        std::atomic<OrigOmSetRenderTargetsFn> g_orig_om_set_rt { nullptr };
        std::atomic<OrigOmSetRenderTargetsAndUavsFn> g_orig_om_set_rt_uavs { nullptr };
        std::atomic<OrigOmSetBlendStateFn> g_orig_om_set_blend { nullptr };

        // 2026-12-24（Perf #25）：局部定义 CLSID_D3D12DeviceFactory（与 Windows SDK d3d12.h 一致），
        // 避免引入 initguid.h 产生重复符号；经实机验证 d3d12.dll!D3D12GetInterface 返回 S_OK，
        // 且 ReShade64!D3D12GetInterface 为纯透传，从而创建零 ReShade 包装的原生 D3D12 设备。
        static constexpr GUID k_clsid_d3d12_device_factory =
            { 0x114863bf, 0xc386, 0x4aee, { 0xb3, 0x9d, 0x8f, 0x0b, 0xbb, 0x06, 0x29, 0x55 } };

        HRESULT create_d3d12_device_maybe_bypass_reshade(
            IDXGIAdapter *adapter,
            bool bypass_reshade,
            ID3D12Device **out_dev,
            bool &used_bypass)
        {
            used_bypass = false;
            if (out_dev == nullptr)
                return E_POINTER;
            *out_dev = nullptr;

            if (bypass_reshade)
            {
                HMODULE d3d12_mod = GetModuleHandleW(L"d3d12.dll");
                if (d3d12_mod != nullptr)
                {
                    auto p_get_iface = reinterpret_cast<PFN_D3D12_GET_INTERFACE>(
                        GetProcAddress(d3d12_mod, "D3D12GetInterface"));
                    if (p_get_iface != nullptr)
                    {
                        ComPtr<ID3D12DeviceFactory> dev_factory;
                        if (SUCCEEDED(p_get_iface(k_clsid_d3d12_device_factory,
                                                  IID_PPV_ARGS(&dev_factory))) &&
                            dev_factory)
                        {
                            const HRESULT hr = dev_factory->CreateDevice(
                                adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(out_dev));
                            if (SUCCEEDED(hr) && *out_dev != nullptr)
                            {
                                used_bypass = true;
                                return S_OK;
                            }
                            *out_dev = nullptr;
                        }
                    }
                }
            }

            return D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(out_dev));
        }

        // 2026-12-24（Perf #25B）：纯 C SEH 探测 COM 对象首虚表项，避免 SetPrivateData 传入非指针标量触发 AV。
        bool seh_read_com_vtable0(void *cand, void **out_fn0) noexcept
        {
            if (cand == nullptr || out_fn0 == nullptr)
                return false;
            *out_fn0 = nullptr;
            __try
            {
                void **vtbl = *reinterpret_cast<void ***>(cand);
                if (vtbl == nullptr)
                    return false;
                *out_fn0 = vtbl[0];
                return (*out_fn0 != nullptr);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                *out_fn0 = nullptr;
                return false;
            }
        }

        bool is_reshade_com_object(void *cand) noexcept
        {
            void *fn0 = nullptr;
            if (!seh_read_com_vtable0(cand, &fn0))
                return false;
            HMODULE mod = nullptr;
            if (!GetModuleHandleExW(
                    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    reinterpret_cast<LPCWSTR>(fn0), &mod) ||
                mod == nullptr)
            {
                return false;
            }
            return GetProcAddress(mod, "ReShadeRegisterAddon") != nullptr;
        }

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

        // 2026-12-24（Perf #29）：HDR10 单 RTV 回退 PS（仅无独立 UI 时直接把原生 PS t1 纯 3D 翻转写至 m_hudless_rtv）；
        // 取代原 4K UAV Compute Shader，去掉 BIND_UNORDERED_ACCESS 以恢复 AMD 硬件 DCC。
        const char *const k_hudless_yflip_ps_hlsl = R"(
Texture2D<float4> g_scene_src : register(t1);
float4 main(float4 pos : SV_Position) : SV_Target0
{
    uint w, h;
    g_scene_src.GetDimensions(w, h);
    int2 p = clamp(int2(pos.xy), int2(0, 0), int2(int(w) - 1, int(h) - 1));
    return g_scene_src.Load(int3(p.x, int(h) - 1 - p.y, 0));
}
)";

        // 2026-12-24（Perf #29）：HDR10 单遍 MRT Pixel Shader（2-RTV）直接替代游戏对 m_bb_d11 的 4K 合成 Draw + 4K 双 UAV CS。
        // 直绑原生 PS t0(UI)/t1(3D)/b0(原生 HDR UI)/b13(RenoDX)，仅补绑 b12(UiParams)，单次 Draw 同时输出：
        //   SV_Target0：垂直翻转纯 3D（R10G10B10A2_UNORM）→ m_hudless_rtv[slot]；
        //   SV_Target1：Fix #11/PQ 转码独立 UI（R8G8B8A8_UNORM）→ m_ui_rtv[slot]。
        // 保留 Perf #28 空白 UI 早退与 srgb_to_linear_ext 快路径。
        const char *const k_hudless_ui_mrt_ps_hlsl = R"(
Texture2D<float4> g_ui_src    : register(t0);
Texture2D<float4> g_scene_src : register(t1);
cbuffer GameCompositeCb0 : register(b0)
{
    float4 g_game_cb0[3];
};
cbuffer UiParams : register(b12)
{
    float g_hdr10;
    float g_ui_is_srgb_view;
    float g_has_cb0;
    float g_has_cb13;
};
cbuffer RenodxCb13 : register(b13)
{
    float4 g_renodx_cb13[7];
};
float3 srgb_to_linear_ext(float3 c)
{
    float3 lo = c / 12.92;
    float3 mid = pow(max((c + 0.055) / 1.055, 0.0), 2.4);
    if (all(c <= 1.0))
        return lerp(mid, lo, step(c, 0.04045));
    float3 hi = pow(max(c, 0.0), 2.2);
    float3 non_lo = lerp(hi, mid, step(c, 1.0));
    return lerp(non_lo, lo, step(c, 0.04045));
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
// 2026-12-25（Fix #12）：BT.709 sRGB -> BT.2020 线性 -> PQ（与原生 HDR10 UI 合成 Shader #3 一致）。
float3 srgb_rec709_to_pq_rec2020(float3 srgb_val, float paper_white_nits)
{
    float3 lin709 = srgb_to_linear_ext(max(srgb_val, 0.0));
    float3 lin2020 = float3(
        0.6274040 * lin709.r + 0.3292820 * lin709.g + 0.0433136 * lin709.b,
        0.0690970 * lin709.r + 0.9195400 * lin709.g + 0.0113612 * lin709.b,
        0.0163916 * lin709.r + 0.0880132 * lin709.g + 0.8955950 * lin709.b);
    return linear_to_pq(max(lin2020, 0.0) * (paper_white_nits / 10000.0));
}
struct MrtOut
{
    float4 scene : SV_Target0;
    float4 ui    : SV_Target1;
};
MrtOut main(float4 pos : SV_Position)
{
    uint w, h;
    g_scene_src.GetDimensions(w, h);
    int2 p = clamp(int2(pos.xy), int2(0, 0), int2(int(w) - 1, int(h) - 1));
    int3 src = int3(p.x, int(h) - 1 - p.y, 0);
    MrtOut o;
    o.scene = g_scene_src.Load(src);
    float4 ui = g_ui_src.Load(src);
    // 2026-12-25（Fix #12）：反汇编 Shader #3 证实原神 g_ui_src（t0, ui_fmt=28）为 sRGB 预乘 Alpha：
    // ui.a 为透射率 t = 1 - alpha，且纯加法光晕像素满足 ui.a == 1.0 && any(ui.rgb > 0.0)。
    // 早退条件与原生 Shader #3 对齐（跳过 ~90-95% 空白 3D 区，同时保留纯加法光晕）。
    float t = saturate(ui.a);
    float3 rgb = saturate(ui.rgb);
    if (t >= 1.0 && all(rgb <= 0.0))
    {
        o.ui = float4(0.0, 0.0, 0.0, 0.0);
        return o;
    }
    if (g_hdr10 > 0.5)
    {
        // 2026-12-24（Fix #11）：直绑 PS b0/b13（零 CPU 回读），复刻 RenoDX Shader #3 的
        // UI Gamma Correction（cb13[4].w）与 ToneMapUINits（cb13[0].z，含 VideoAutoHDR 回退），
        // 以及原生 HDR UI 亮度（cb0[2].wx），修复硬编码 203 nits 绕过亮度滑块的问题。
        float3 ui_srgb = (g_ui_is_srgb_view > 0.5) ? linear_to_srgb(rgb) : rgb;
        float ui_scale = 1.0;
        float paper_white_nits = 203.0;
        if (g_has_cb13 > 0.5 && g_renodx_cb13[0].w != 0.0)
        {
            float ui_gamma_mode = g_renodx_cb13[4].w;
            if (ui_gamma_mode == 1.0)
                ui_srgb = linear_to_srgb(pow(max(ui_srgb, 0.0), 2.2));
            else if (ui_gamma_mode == 2.0)
                ui_srgb = linear_to_srgb(pow(max(ui_srgb, 0.0), 2.4));
            bool video_auto_hdr = (g_renodx_cb13[6].y > 0.5 && g_renodx_cb13[6].w > 0.5);
            ui_scale = video_auto_hdr ? 1.0 : (max(1.0, g_renodx_cb13[0].z) / 203.0);
            paper_white_nits = 203.0;
        }
        else if (g_has_cb0 > 0.5 && g_game_cb0[2].x > 1.0 && g_game_cb0[2].w > 0.01)
        {
            ui_scale = g_game_cb0[2].w;
            paper_white_nits = g_game_cb0[2].x;
        }
        float3 u_scaled = max(ui_srgb * ui_scale, 0.0);
        if (t <= 0.0)
        {
            // 不透明 UI 快路径：与原生 Shader #3 100% 等价。
            float3 pq = srgb_rec709_to_pq_rec2020(u_scaled, paper_white_nits);
            o.ui = float4(saturate(pq), 1.0);
        }
        else
        {
            // 2026-12-25（Fix #12）：半透明 / 加法光晕 / AA 边缘像素改由预乘 Alpha 通道输出给 FFX Premul UI 合成。
            // 原生混合为 sRGB 空间 t * scene + u，转 PQ 后非线性；这里在 [s0=0.08, s1=0.75] 两点做 PQ 空间割线
            // 拟合（以中灰 sm=0.35 定截距），输出 a_pq = 1 - m 与 c_pq = saturate(ym - m * xm)，
            // 使 (1 - a_pq) * scene_PQ + c_pq 在任意场景背景下与原生 sRGB 预乘混合误差 ≤ 0.03。
            const float3 s01m = float3(0.08, 0.75, 0.35);
            float3 x01m = linear_to_pq(srgb_to_linear_ext(s01m) * (paper_white_nits / 10000.0));
            float3 y0 = srgb_rec709_to_pq_rec2020(t * s01m.x + u_scaled, paper_white_nits);
            float3 y1 = srgb_rec709_to_pq_rec2020(t * s01m.y + u_scaled, paper_white_nits);
            float3 ym = srgb_rec709_to_pq_rec2020(t * s01m.z + u_scaled, paper_white_nits);
            float3 mv = (y1 - y0) / max(x01m.y - x01m.x, 1e-5);
            float m = saturate((mv.r + mv.g + mv.b) * (1.0 / 3.0));
            float a_pq = 1.0 - m;
            float3 c_pq = saturate(ym - m * x01m.z);
            o.ui = float4(c_pq, a_pq);
        }
    }
    else
    {
        float3 srgb = (g_ui_is_srgb_view > 0.5) ? linear_to_srgb(rgb) : rgb;
        o.ui = float4(saturate(srgb), 1.0 - t);
    }
    return o;
}
)";

        // 2026-12-27（帧生成启动崩溃）：同线程重入保护。
        // ResizeTarget / SetFullscreenState 在持 m_mutex 调用真实 DXGI 时会同步派发窗口消息；
        // 游戏的 WM_ACTIVATE 处理可能再次进入本代理并调用 SetFullscreenState。std::mutex 不可重入，
        // 旧路径会在 msvcp140 的 _Mtx_lock 处抛 C++ 异常，最终以 0xC000041D 结束进程。
        // 这里只放行“同一线程、同一代理、真实 DXGI 调用期间”的嵌套状态调用：跳过重复的
        // drain_present_thread_locked / wait_fg_presents_locked 与 Streamline suspend/resume 回调，
        // 直接转发真实交换链。锁本身仍由最外层调用持有，其他线程仍被 m_mutex 挡住。
        thread_local const void *g_state_call_lock_owner = nullptr;
        struct StateCallLockOwnerScope
        {
            const void *previous = nullptr;
            explicit StateCallLockOwnerScope(const void *owner) noexcept
                : previous(g_state_call_lock_owner)
            {
                g_state_call_lock_owner = owner;
            }
            ~StateCallLockOwnerScope() noexcept
            {
                g_state_call_lock_owner = previous;
            }
            StateCallLockOwnerScope(const StateCallLockOwnerScope &) = delete;
            StateCallLockOwnerScope &operator=(const StateCallLockOwnerScope &) = delete;
        };

        class SwapChainProxy final : public IDXGISwapChain4
        {
        public:
            SwapChainProxy() = default;
            ~SwapChainProxy() { destroy(); }

        private:
            // 2026-12-31（延迟同步 Present 跨 API 围栏等待）：共用延迟 D3D11 Wait 消费路径。
            // 正常帧零额外开销；Wait 失败冷路径用局部事件做有界 CPU 兜底并限频记录 Release 日志。
            void consume_deferred_d11_wait_unlocked(UINT64 need_v)
            {
                if (need_v == 0 || !m_fence12_d12 || !m_fence11_d12 || !m_d11_ctx4)
                    return;
                if (!is_fence_wait_needed(m_fence12_d12->GetCompletedValue(), need_v))
                    return;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                m_prof_wait_v2_hits.fetch_add(1, std::memory_order_relaxed);
#endif
                const HRESULT wait_hr = m_d11_ctx4->Wait(m_fence11_d12.Get(), need_v);
                if (FAILED(wait_hr))
                {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    m_prof_wait_fail_hits.fetch_add(1, std::memory_order_relaxed);
#endif
                    if (is_fence_wait_needed(m_fence12_d12->GetCompletedValue(), need_v))
                    {
                        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                        if (ev != nullptr)
                        {
                            if (SUCCEEDED(m_fence12_d12->SetEventOnCompletion(need_v, ev)))
                                (void)WaitForSingleObject(ev, 500);
                            CloseHandle(ev);
                        }
                    }
                    static std::atomic<std::uint32_t> s_wait_def_fail { 0u };
                    const std::uint32_t n =
                        s_wait_def_fail.fetch_add(1u, std::memory_order_relaxed) + 1u;
                    if (m_cb.log != nullptr && (n <= 4u || (n % 256u) == 0u))
                    {
                        m_cb.log("d3d12_proxy wait_deferred_failed n=" + std::to_string(n) +
                                 " hr=" + std::to_string(static_cast<long>(wait_hr)));
                    }
                }
            }

        public:
            // 2026-12-31（延迟同步 Present 跨 API 围栏等待）：Streamline 模式下的防御性排空入口。
            // mode=streamline 已在 Present 内立即提交 WaitImmediate(next_v_post)，此处仅防御性消费可能残留的
            // 延迟围栏值；非 Streamline 模式必须先早退，避免误耗 mode=sync / ffx_fg 延后的 v2。
            void on_midframe_before_upscale_dispatch()
            {
                if (m_torn_down.load(std::memory_order_acquire) || !m_streamline_mode)
                    return;
                m_midframe_seen_this_frame.store(true, std::memory_order_release);
                const UINT64 need_v = m_pending_bb_wait_v2.exchange(0, std::memory_order_acq_rel);
                consume_deferred_d11_wait_unlocked(need_v);
            }

            // 2026-12-24（Perf #4，对齐 7645280）：FFX FG 激活帧的共享后缓冲/UI 拷贝在 Present 前 v2 即完成，
            // 将 D3D11 Wait(v2) 延迟至下一帧 ffx::dispatch（写后缓冲）前，解除 MLFI 4.0.2 对下一帧 3D 渲染的串行阻塞。
            void on_midframe_before_backbuffer_write()
            {
                if (m_torn_down.load(std::memory_order_acquire))
                    return;
                // 2026-12-24（Perf #5）：本帧进入过 3D 写后缓冲路径，供主线程决定是否延后 v2 等待。
                m_midframe_seen_this_frame.store(true, std::memory_order_release);
                const UINT64 need_v2 = m_pending_bb_wait_v2.exchange(0, std::memory_order_acq_rel);
                consume_deferred_d11_wait_unlocked(need_v2);
            }

            // 2026-12-20（Phase 2A）：记录本帧 FfxBackend 导出的共享 Depth/MV 与相机参数。
            // 2026-12-23（FFX FG 重塑）：记录本帧 FfxBackend 在 UpscaleEnd 同命令列表内捕获的
            // 翻转 Depth/MV 与翻转超分输出（HUDLess，pre-overlay）及相机参数。
            void on_midframe_fg_data(const FgFrameData &data)
            {
                if (!m_fg_active.load(std::memory_order_acquire) || !data.valid ||
                    data.depth == nullptr || data.motion_vectors == nullptr)
                {
                    // 2026-12-25（Fix #13）：无效帧同样撤销 armed，防止残留拦截状态泄露到后续帧。
                    m_hudless_armed.store(false, std::memory_order_release);
                    return;
                }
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
                m_staged_fg.hudless_slot = 0xFFFFFFFFu;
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
                // 2026-12-25（Fix #13，同源谓词）：与 execute_ffx_fg_present_job/present_sync 的 run_fg 保持一致；
                // 渲染精度 >1.0x（render > display，如 1.2x/1.5x/2.0x）或 FG 上下文未就绪时 run_fg 为 false，
                // 必须撤销 m_hudless_armed，防止 HDR10 try_hdr10_mrt_replace_draw 跳过写入 m_bb_d11 导致画面冻结在上一帧，
                // 以及 SDR sdr_ui_redirect 重定向离屏导致 2D UI 丢失。
                const bool fg_size_eligible =
                    (data.render_width > 0 && data.render_height > 0 &&
                     data.render_width <= m_display_w && data.render_height <= m_display_h);
                const bool can_arm_hudless =
                    m_hudless_enabled.load(std::memory_order_acquire) &&
                    g_fg_runtime_enabled.load(std::memory_order_acquire) &&
                    fg_size_eligible
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                    && (!m_ffx_fg_mode ||
                        (m_fg_ctx != nullptr && !m_fg_ctx_failed &&
                         m_fg_api.configure != nullptr && m_fg_api.dispatch != nullptr))
#endif
                    ;
                m_hudless_armed.store(can_arm_hudless, std::memory_order_release);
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
                return g_fg_runtime_enabled.load(std::memory_order_acquire) &&
                       m_hudless_armed.load(std::memory_order_relaxed) &&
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
                // 2026-12-25（Perf #32）：m_bb_d11 RTV 指针缓存快路径，命中时跳过 GetResource/Release。
                bool is_bb = false;
                if (m_cached_bb_rtv != nullptr && rtv0 == m_cached_bb_rtv)
                {
                    is_bb = true;
                }
                else
                {
                    ID3D11Resource *res = nullptr;
                    rtv0->GetResource(&res);
                    is_bb = (res == m_bb_d11.Get());
                    if (res != nullptr)
                        res->Release();
                }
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
                    // 2026-12-25（Perf #32）：不透明 BlendState 指针缓存，命中时跳过每次 GetDesc。
                    bool blend_disabled = false;
                    if (m_hudless_cached_opaque_bs != nullptr && blend == m_hudless_cached_opaque_bs)
                    {
                        blend_disabled = true;
                    }
                    else
                    {
                        D3D11_BLEND_DESC bd {};
                        blend->GetDesc(&bd);
                        blend_disabled = (bd.RenderTarget[0].BlendEnable == FALSE);
                        if (blend_disabled)
                            m_hudless_cached_opaque_bs = blend;
                    }
                    blend->Release();
                    if (!blend_disabled)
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

            // 2026-12-25（Feat OSD v2）：在 v1 Signal 前合成内置 OSD：
            //   若本帧走 FFX 独立 UI 通道（存在有效 ui_slot），优先合入 m_ui_rtv[ui_slot]（premul_out=true），
            //   避免被 MLFI 插帧拉伸/扭曲；否则合入共享后缓冲 m_bb_d11（premul_out=false）。
            void render_osd_before_signal_v1_locked(const RetainedFgFrame *explicit_fg) noexcept
            {
                if (m_cb.render_osd == nullptr || m_d11_ctx == nullptr ||
                    m_display_w == 0 || m_display_h == 0)
                    return;

                // 2026-12-25（热路径归零）：OSD 与 FPS 浮窗均关闭时不取 m_fg_stage_mutex，
                // 直接交给 render_osd 的 1/16 帧零锁快判早退。
                if (m_cb.should_render_osd != nullptr && !m_cb.should_render_osd())
                {
                    m_cb.render_osd(nullptr, nullptr, nullptr, 0, 0, false, false, false);
                    return;
                }

                const bool hdr10 = m_hdr10.load(std::memory_order_acquire);
                ID3D11RenderTargetView *ui_rtv = nullptr;
                bool use_sep_ui = false;
                if (m_ffx_fg_mode && m_cb.enable_separate_ui &&
                    g_fg_runtime_enabled.load(std::memory_order_acquire))
                {
                    std::size_t ui_slot = 0xFFFFFFFFu;
                    bool has_ui = false;
                    if (explicit_fg != nullptr)
                    {
                        has_ui = (explicit_fg->ui != nullptr &&
                                  explicit_fg->hudless_slot < k_hudless_ring);
                        ui_slot = explicit_fg->hudless_slot;
                    }
                    else
                    {
                        std::lock_guard<std::mutex> fg_lock(m_fg_stage_mutex);
                        has_ui = (m_staged_fg.ui != nullptr &&
                                  m_staged_fg.hudless_slot < k_hudless_ring);
                        ui_slot = m_staged_fg.hudless_slot;
                    }
                    if (has_ui && ui_slot < k_hudless_ring && m_ui_rtv[ui_slot])
                    {
                        ui_rtv = m_ui_rtv[ui_slot].Get();
                        use_sep_ui = true;
                    }
                }

                if (use_sep_ui)
                {
                    const bool srgb = !hdr10 && is_srgb_format(m_ui_ring_format);
                    m_cb.render_osd(m_d11_ctx.Get(), ui_rtv, nullptr,
                                    m_display_w, m_display_h, hdr10, srgb, true);
                }
                else if (m_bb_d11)
                {
                    const bool srgb = !hdr10 && is_srgb_format(m_game_desc1.Format);
                    m_cb.render_osd(m_d11_ctx.Get(), nullptr, m_bb_d11.Get(),
                                    m_display_w, m_display_h, hdr10, srgb, false);
                }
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

            // 2026-12-24（Perf #21）：SDR 独立 UI 模式按需懒建 4 槽共享 HUD-less 环；
            // 正常 SDR sdr_ui_redirect 下不分配 m_hudless_*（省 4×33 MB = 132 MB VRAM），仅 HDR10 或回退 bb_copy 时调用。
            // 2026-12-24（Perf #29）：将 4 槽共享 HUD-less 环由 UAV 改为 2-RTV 版本：
            // 使用 BIND_RENDER_TARGET | BIND_SHADER_RESOURCE（去掉 BIND_UNORDERED_ACCESS 与 UAV），
            // 恢复 AMD RDNA 硬件 DCC 并在游戏合成 Draw(3) 内单遍输出翻转纯 3D + 独立 UI。
            // 调用方必须持有 m_mutex（在 create_shared_backbuffer_locked / capture_hudless_after_draw 内）。
            bool ensure_hudless_ring_locked(UINT width, UINT height, DXGI_FORMAT real_fmt)
            {
                if (m_hudless_d11[0] && m_hudless_d12[0] && m_hudless_rtv[0])
                {
                    if (!m_hudless_yflip_ps)
                    {
                        ComPtr<ID3DBlob> blob, err;
                        if (SUCCEEDED(D3DCompile(k_hudless_yflip_ps_hlsl,
                                                 std::strlen(k_hudless_yflip_ps_hlsl),
                                                 "hudless_yflip_ps", nullptr, nullptr, "main", "ps_5_0",
                                                 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err)) &&
                            blob)
                        {
                            (void)m_d11_dev->CreatePixelShader(
                                blob->GetBufferPointer(), blob->GetBufferSize(),
                                nullptr, &m_hudless_yflip_ps);
                        }
                        if (!m_hudless_yflip_ps)
                            return false;
                    }
                    if (!m_mrt_opaque_bs)
                    {
                        D3D11_BLEND_DESC bd {};
                        bd.AlphaToCoverageEnable = FALSE;
                        bd.IndependentBlendEnable = FALSE;
                        bd.RenderTarget[0].BlendEnable = FALSE;
                        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
                        bd.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;
                        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
                        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
                        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
                        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
                        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
                        if (FAILED(m_d11_dev->CreateBlendState(&bd, &m_mrt_opaque_bs)) || !m_mrt_opaque_bs)
                            return false;
                    }
                    return true;
                }
                if (!m_d11_dev || !m_d12_dev || width == 0 || height == 0)
                    return false;
                for (std::size_t i = 0; i < k_hudless_ring; ++i)
                {
                    m_hudless_rtv[i].Reset();
                    m_hudless_d12[i].Reset();
                    m_hudless_d11[i].Reset();
                }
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
                    hd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                    hd.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
                    if (FAILED(m_d11_dev->CreateTexture2D(&hd, nullptr, &m_hudless_d11[i])) ||
                        !m_hudless_d11[i])
                    {
                        hudless_ok = false;
                        break;
                    }
                    D3D11_RENDER_TARGET_VIEW_DESC rtv_desc {};
                    rtv_desc.Format = real_fmt;
                    rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                    if (FAILED(m_d11_dev->CreateRenderTargetView(
                            m_hudless_d11[i].Get(), &rtv_desc, &m_hudless_rtv[i])) ||
                        !m_hudless_rtv[i])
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
                if (!hudless_ok)
                {
                    for (std::size_t i = 0; i < k_hudless_ring; ++i)
                    {
                        m_hudless_rtv[i].Reset();
                        m_hudless_d12[i].Reset();
                        m_hudless_d11[i].Reset();
                    }
                    return false;
                }
                if (!m_hudless_yflip_ps)
                {
                    ComPtr<ID3DBlob> blob, err;
                    if (SUCCEEDED(D3DCompile(k_hudless_yflip_ps_hlsl,
                                             std::strlen(k_hudless_yflip_ps_hlsl),
                                             "hudless_yflip_ps", nullptr, nullptr, "main", "ps_5_0",
                                             D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err)) && blob)
                    {
                        (void)m_d11_dev->CreatePixelShader(
                            blob->GetBufferPointer(), blob->GetBufferSize(),
                            nullptr, &m_hudless_yflip_ps);
                    }
                }
                if (!m_mrt_opaque_bs)
                {
                    D3D11_BLEND_DESC bd {};
                    bd.AlphaToCoverageEnable = FALSE;
                    bd.IndependentBlendEnable = FALSE;
                    bd.RenderTarget[0].BlendEnable = FALSE;
                    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
                    bd.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;
                    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
                    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
                    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
                    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
                    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
                    (void)m_d11_dev->CreateBlendState(&bd, &m_mrt_opaque_bs);
                }
                if (!m_hudless_yflip_ps || !m_mrt_opaque_bs)
                {
                    for (std::size_t i = 0; i < k_hudless_ring; ++i)
                    {
                        m_hudless_rtv[i].Reset();
                        m_hudless_d12[i].Reset();
                        m_hudless_d11[i].Reset();
                    }
                    return false;
                }
                return true;
            }

            // 2026-12-24（Perf #21）：按需创建 4 槽 SDR RTV 共享 UI 环（sdr_ui_redirect）。
            // 失败时清零并返回 false，调用方 fail-open 回退 HUD-less 环。
            bool ensure_sdr_ui_ring_locked(UINT width, UINT height, DXGI_FORMAT game_fmt)
            {
                if (!m_d11_dev || !m_d12_dev || width == 0 || height == 0)
                    return false;
                for (std::size_t i = 0; i < k_hudless_ring; ++i)
                {
                    m_ui_rtv[i].Reset();
                    m_ui_d12[i].Reset();
                    m_ui_d11[i].Reset();
                }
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
                if (!sdr_ok)
                {
                    for (std::size_t i = 0; i < k_hudless_ring; ++i)
                    {
                        m_ui_rtv[i].Reset();
                        m_ui_d12[i].Reset();
                        m_ui_d11[i].Reset();
                    }
                    return false;
                }
                m_sdr_ui_ring_ready = true;
                m_ui_ring_format = game_fmt;
                refresh_fg_sep_ui_ready_locked();
                return true;
            }

            // 2026-12-24（Perf #29）：按需创建 4 槽 HDR10 RTV 共享 UI 环（srv1_ui_mrt）。
            // 去掉 BIND_UNORDERED_ACCESS / UAV，使用 BIND_RENDER_TARGET | BIND_SHADER_RESOURCE 恢复硬件 DCC。
            bool ensure_hdr_ui_ring_locked(UINT width, UINT height)
            {
                if (!m_d11_dev || !m_d12_dev || width == 0 || height == 0)
                    return false;
                for (std::size_t i = 0; i < k_hudless_ring; ++i)
                {
                    m_ui_rtv[i].Reset();
                    m_ui_d12[i].Reset();
                    m_ui_d11[i].Reset();
                }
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
                    ud.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                    ud.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
                    if (FAILED(m_d11_dev->CreateTexture2D(&ud, nullptr, &m_ui_d11[i])) ||
                        !m_ui_d11[i])
                    {
                        ui_ok = false;
                        break;
                    }
                    D3D11_RENDER_TARGET_VIEW_DESC rtv_desc {};
                    rtv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                    if (FAILED(m_d11_dev->CreateRenderTargetView(
                            m_ui_d11[i].Get(), &rtv_desc, &m_ui_rtv[i])) ||
                        !m_ui_rtv[i])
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
                if (ui_ok && !m_hudless_ui_mrt_ps)
                {
                    ComPtr<ID3DBlob> blob, err;
                    if (SUCCEEDED(D3DCompile(k_hudless_ui_mrt_ps_hlsl,
                                             std::strlen(k_hudless_ui_mrt_ps_hlsl),
                                             "hudless_ui_mrt_ps", nullptr, nullptr, "main", "ps_5_0",
                                             D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err)) &&
                        blob)
                    {
                        (void)m_d11_dev->CreatePixelShader(
                            blob->GetBufferPointer(), blob->GetBufferSize(),
                            nullptr, &m_hudless_ui_mrt_ps);
                    }
                    if (!m_hudless_ui_mrt_ps)
                        ui_ok = false;
                }
                if (ui_ok && !m_ui_cb)
                {
                    D3D11_BUFFER_DESC cbd {};
                    cbd.ByteWidth = 16;
                    cbd.Usage = D3D11_USAGE_DEFAULT;
                    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                    const float cb_init[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                    D3D11_SUBRESOURCE_DATA init_data { cb_init, 0, 0 };
                    if (FAILED(m_d11_dev->CreateBuffer(&cbd, &init_data, &m_ui_cb)) || !m_ui_cb)
                        ui_ok = false;
                    m_ui_cb_hdr10 = -1;
                    m_ui_cb_srgb = -1;
                    m_ui_cb_flags = -1;
                }
                if (!ui_ok)
                {
                    for (std::size_t i = 0; i < k_hudless_ring; ++i)
                    {
                        m_ui_rtv[i].Reset();
                        m_ui_d12[i].Reset();
                        m_ui_d11[i].Reset();
                    }
                    return false;
                }
                m_ui_ring_ready = true;
                m_ui_ring_format = DXGI_FORMAT_R8G8B8A8_UNORM;
                refresh_fg_sep_ui_ready_locked();
                return true;
            }

            // 2026-12-24（Perf #29）：HDR10 单遍 MRT Pixel Shader 替代原合成 Draw + 4K UAV Compute Shader。
            // 利用游戏合成 Draw(3) 时原生已绑定的 PS t0(UI)/t1(3D)/b0/b13，仅补绑 b12 与 m_mrt_opaque_bs：
            // 单次 Draw 同时写 m_hudless_rtv[slot]（垂直翻转纯 3D）与 m_ui_rtv[slot]（Fix #11 PQ 独立 UI），
            // 完全省去对 m_bb_d11 的 4K 主合成 Draw 与 k_hudless_ui_yflip_hlsl 4K 双 UAV CS。
            // 若当前重放需保留 m_bb_d11（如 ReShade overlay 保持期），直接返回 false 走原生 Draw + capture_hudless_after_draw。
            // 每条返回路径均显式释放获取到的 COM 指针。
            bool try_hdr10_mrt_replace_draw(
                ID3D11DeviceContext *context, bool indexed,
                OrigDrawCallbackFn orig_draw_fn, void *draw_user)
            {
                if (context == nullptr || orig_draw_fn == nullptr || !m_bb_d11 ||
                    !m_hudless_armed.load(std::memory_order_acquire) ||
                    !m_hdr10.load(std::memory_order_acquire) ||
                    !m_fg_active.load(std::memory_order_acquire) ||
                    m_hdr_overlay_hold_frames.load(std::memory_order_acquire) > 0u)
                    return false;
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                if (m_ffx_fg_mode)
                {
                    // 2026-12-25（Fix #13，防冻纵深守卫）：仅当 Present 侧必然消费 m_hudless_d12/m_ui_d12 时
                    // 才允许替代写入 m_bb_d11，避免 FG 上下文未就绪时绕过后缓冲写导致画面冻结。
                    if (m_fg_ctx == nullptr || m_fg_ctx_failed || m_fg_sc_ctx == nullptr ||
                        m_fg_api.configure == nullptr || m_fg_api.dispatch == nullptr)
                        return false;
                }
#endif
                const OrigOmSetRenderTargetsFn orig_rt = g_orig_om_set_rt.load(std::memory_order_acquire);
                const OrigOmSetBlendStateFn orig_bs = g_orig_om_set_blend.load(std::memory_order_acquire);
                if (orig_rt == nullptr || orig_bs == nullptr)
                    return false;

                if (!m_hudless_d11[0] || !m_hudless_rtv[0] || !m_hudless_yflip_ps || !m_mrt_opaque_bs)
                    (void)ensure_hudless_ring_locked(m_display_w, m_display_h, m_real_format);
                if (!m_hudless_d11[0] || !m_hudless_rtv[0] || !m_hudless_yflip_ps || !m_mrt_opaque_bs)
                    return false;
                if (m_cb.enable_separate_ui && !m_ui_ring_ready)
                    (void)ensure_hdr_ui_ring_locked(m_display_w, m_display_h);

                ID3D11ShaderResourceView *ps_srvs[2] = { nullptr, nullptr };
                context->PSGetShaderResources(0, 2, ps_srvs);
                ID3D11ShaderResourceView *srv0 = ps_srvs[0];
                ID3D11ShaderResourceView *srv1 = ps_srvs[1];

                bool match_srv1 = false;
                DXGI_FORMAT logged_srv1_fmt = DXGI_FORMAT_UNKNOWN;
                if (srv1 != nullptr)
                {
                    // 2026-12-25（Perf #32）：2 槽乒乓 SRV 指针缓存（不持强引用，仅比对当前帧实得指针身份），
                    // 命中时跳过每帧 GetResource/QueryInterface/GetDesc/Release 5 次 COM 虚调。
                    bool cache_hit = false;
                    for (const HdrSrv1CacheEntry &e : m_hdr_srv1_cache)
                    {
                        if (e.srv != nullptr && e.srv == srv1)
                        {
                            match_srv1 = e.match;
                            logged_srv1_fmt = e.fmt;
                            cache_hit = true;
                            break;
                        }
                    }
                    if (!cache_hit)
                    {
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
                                logged_srv1_fmt = td.Format;
                                t2->Release();
                            }
                            sr1->Release();
                        }
                        HdrSrv1CacheEntry &e =
                            m_hdr_srv1_cache[m_hdr_srv1_cache_cursor++ & 1u];
                        e.srv = srv1;
                        e.match = match_srv1;
                        e.fmt = logged_srv1_fmt;
                    }
                }
                if (!match_srv1)
                {
                    if (srv0 != nullptr)
                        srv0->Release();
                    if (srv1 != nullptr)
                        srv1->Release();
                    return false;
                }

                bool match_srv0 = false;
                bool srv0_is_srgb = false;
                DXGI_FORMAT logged_ui_fmt = DXGI_FORMAT_UNKNOWN;
                if (srv0 != nullptr && m_cb.enable_separate_ui &&
                    m_ui_ring_ready && m_hudless_ui_mrt_ps && m_ui_cb)
                {
                    // 2026-12-25（Perf #32）：2 槽乒乓 UI SRV 指针缓存，命中跳过每帧 7 次 COM 虚调。
                    bool cache_hit = false;
                    for (const HdrSrv0CacheEntry &e : m_hdr_srv0_cache)
                    {
                        if (e.srv != nullptr && e.srv == srv0)
                        {
                            match_srv0 = e.match;
                            srv0_is_srgb = e.is_srgb;
                            logged_ui_fmt = e.fmt;
                            cache_hit = true;
                            break;
                        }
                    }
                    if (!cache_hit)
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
                        HdrSrv0CacheEntry &e =
                            m_hdr_srv0_cache[m_hdr_srv0_cache_cursor++ & 1u];
                        e.srv = srv0;
                        e.match = match_srv0;
                        e.is_srgb = srv0_is_srgb;
                        e.fmt = logged_ui_fmt;
                    }
                }

                const std::size_t slot = static_cast<std::size_t>(m_hudless_cursor++ % k_hudless_ring);
                const UINT64 slot_v2 = m_hudless_slot_v2[slot].load(std::memory_order_acquire);
                if (slot_v2 != 0 && m_fence12_d12 && m_fence11_d12 && m_d11_ctx4 &&
                    m_fence12_d12->GetCompletedValue() < slot_v2)
                {
                    (void)m_d11_ctx4->Wait(m_fence11_d12.Get(), slot_v2);
                }

                if (match_srv1 && match_srv0 && m_hudless_rtv[slot] &&
                    m_ui_rtv[slot] && m_ui_d12[slot])
                {
                    // 2026-12-24（Perf #29 + Fix #11）：b0/b13 不重新绑定（原生 PS 槽位已绑定），
                    // 仅探活 Buffer 尺寸以设置 UiParams 标志位，随后立即释放。
                    // 2026-12-25（Perf #32）：cb0/cb13 指针缓存，命中跳过每帧 GetDesc。
                    ID3D11Buffer *ps_cb0 = nullptr;
                    ID3D11Buffer *ps_cb13 = nullptr;
                    context->PSGetConstantBuffers(0, 1, &ps_cb0);
                    context->PSGetConstantBuffers(13, 1, &ps_cb13);
                    bool has_cb0 = false;
                    if (ps_cb0 != nullptr)
                    {
                        if (m_hdr_cached_cb0 != nullptr && ps_cb0 == m_hdr_cached_cb0)
                        {
                            has_cb0 = m_hdr_cached_cb0_ok;
                        }
                        else
                        {
                            D3D11_BUFFER_DESC bd0 {};
                            ps_cb0->GetDesc(&bd0);
                            has_cb0 = (bd0.ByteWidth >= 48u);
                            m_hdr_cached_cb0 = ps_cb0;
                            m_hdr_cached_cb0_ok = has_cb0;
                        }
                        ps_cb0->Release();
                    }
                    bool has_cb13 = false;
                    if (ps_cb13 != nullptr)
                    {
                        if (m_hdr_cached_cb13 != nullptr && ps_cb13 == m_hdr_cached_cb13)
                        {
                            has_cb13 = m_hdr_cached_cb13_ok;
                        }
                        else
                        {
                            D3D11_BUFFER_DESC bd13 {};
                            ps_cb13->GetDesc(&bd13);
                            has_cb13 = (bd13.ByteWidth >= 112u);
                            m_hdr_cached_cb13 = ps_cb13;
                            m_hdr_cached_cb13_ok = has_cb13;
                        }
                        ps_cb13->Release();
                    }

                    const int hdr10_i = 1;
                    const int srgb_i = srv0_is_srgb ? 1 : 0;
                    const int cb_flags_i = (has_cb0 ? 1 : 0) | (has_cb13 ? 2 : 0);
                    if (hdr10_i != m_ui_cb_hdr10 || srgb_i != m_ui_cb_srgb ||
                        cb_flags_i != m_ui_cb_flags)
                    {
                        const float cb_data[4] = {
                            1.0f,
                            srgb_i ? 1.0f : 0.0f,
                            has_cb0 ? 1.0f : 0.0f,
                            has_cb13 ? 1.0f : 0.0f
                        };
                        context->UpdateSubresource(m_ui_cb.Get(), 0, nullptr, cb_data, 0, 0);
                        m_ui_cb_hdr10 = hdr10_i;
                        m_ui_cb_srgb = srgb_i;
                        m_ui_cb_flags = cb_flags_i;
                    }

                    ID3D11PixelShader *old_ps = nullptr;
                    context->PSGetShader(&old_ps, nullptr, nullptr);
                    ID3D11Buffer *old_cb12 = nullptr;
                    context->PSGetConstantBuffers(12u, 1u, &old_cb12);
                    ID3D11RenderTargetView *old_rtvs[2] = { nullptr, nullptr };
                    ID3D11DepthStencilView *old_dsv = nullptr;
                    context->OMGetRenderTargets(2u, old_rtvs, &old_dsv);
                    ID3D11BlendState *old_bs = nullptr;
                    FLOAT old_bf[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
                    UINT old_mask = 0xFFFFFFFFu;
                    context->OMGetBlendState(&old_bs, old_bf, &old_mask);

                    // 2026-12-25（Perf #32）：回退 Perf #31，恢复 Fix #12 单遍 2-RTV MRT（省去 ClearRenderTargetView + 第二遍全屏光栅 + RTV 切换）。
                    ID3D11RenderTargetView *mrt_rtvs[2] = {
                        m_hudless_rtv[slot].Get(), m_ui_rtv[slot].Get()
                    };
                    orig_rt(context, 2u, mrt_rtvs, nullptr);
                    const FLOAT opaque_bf[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
                    orig_bs(context, m_mrt_opaque_bs.Get(), opaque_bf, 0xFFFFFFFFu);
                    context->PSSetShader(m_hudless_ui_mrt_ps.Get(), nullptr, 0);
                    ID3D11Buffer *ui_cb_ptr = m_ui_cb.Get();
                    context->PSSetConstantBuffers(12u, 1u, &ui_cb_ptr);

                    orig_draw_fn(context, draw_user);

                    context->PSSetConstantBuffers(12u, 1u, &old_cb12);
                    context->PSSetShader(old_ps, nullptr, 0);
                    orig_bs(context, old_bs, old_bf, old_mask);
                    const UINT old_rt_count =
                        (old_rtvs[0] != nullptr) ? ((old_rtvs[1] != nullptr) ? 2u : 1u) : 0u;
                    orig_rt(context, old_rt_count,
                            (old_rt_count != 0u) ? old_rtvs : nullptr, old_dsv);
                    if (old_cb12 != nullptr)
                        old_cb12->Release();
                    if (old_ps != nullptr)
                        old_ps->Release();
                    if (old_bs != nullptr)
                        old_bs->Release();
                    if (old_rtvs[0] != nullptr)
                        old_rtvs[0]->Release();
                    if (old_rtvs[1] != nullptr)
                        old_rtvs[1]->Release();
                    if (old_dsv != nullptr)
                        old_dsv->Release();
                    if (srv0 != nullptr)
                        srv0->Release();
                    if (srv1 != nullptr)
                        srv1->Release();

                    // 2026-12-25（FFX 帧生成独立 UI 通道名牌）：把本帧暂存名牌用 DstOver 垫入独立 UI RT（2D UI 下方）。
                    {
                        const std::uint32_t np_tok =
                            m_staged_nameplate_token.exchange(0, std::memory_order_acq_rel);
                        if (np_tok != 0)
                        {
                            if (m_cb.composite_nameplate_to_ui != nullptr && m_ui_rtv[slot])
                                m_cb.composite_nameplate_to_ui(context, m_ui_rtv[slot].Get(),
                                                              m_display_w, m_display_h,
                                                              false, true, true, np_tok);
                            else if (m_cb.discard_nameplate_token != nullptr)
                                m_cb.discard_nameplate_token(np_tok);
                        }
                    }

                    {
                        std::lock_guard<std::mutex> fg_lock(m_fg_stage_mutex);
                        m_staged_fg.hudless = m_hudless_d12[slot];
                        m_staged_fg.hudless_format = m_real_format;
                        m_staged_fg.ui = m_ui_d12[slot];
                        m_staged_fg.ui_format = m_ui_ring_format;
                        // 2026-12-25（Fix #12）：k_hudless_ui_mrt_ps_hlsl 输出预乘 Alpha（c_pq + a_pq），
                        // 配合 FFX_FRAMEGENERATION_UI_COMPOSITION_FLAG_USE_PREMUL_ALPHA 消除半透明 UI 二次乘 Alpha 发黑，
                        // 并保留 ui.a == 1 && rgb > 0 的纯加法光晕。
                        m_staged_fg.ui_premul_alpha = true;
                        m_staged_fg.ui_scene_in_hudless = true;
                        m_staged_fg.hudless_slot = static_cast<std::uint32_t>(slot);
                        m_staged_fg.display_width = m_display_w;
                        m_staged_fg.display_height = m_display_h;
                    }
                    m_hudless_armed.store(false, std::memory_order_release);
                    m_hdr_post_capture_bb_dirty.store(false, std::memory_order_relaxed);
                    m_hdr_post_capture_watch.store(true, std::memory_order_release);
                    m_hudless_miss_frames = 0;
                    if (m_cb.log && m_hudless_cap_logs < 3)
                    {
                        ++m_hudless_cap_logs;
                        m_cb.log(std::string("d3d12_proxy_hudless captured n=") +
                                 std::to_string(m_hudless_cap_logs) +
                                 " api=" + (indexed ? "ix" : "dr") +
                                 " mode=srv1_ui_mrt" +
                                 " slot=" + std::to_string(slot) +
                                 " size=" + std::to_string(m_display_w) + "x" +
                                 std::to_string(m_display_h) +
                                 " fmt=" + std::to_string(static_cast<unsigned>(m_real_format)) +
                                 " ui_fmt=" + std::to_string(static_cast<unsigned>(logged_ui_fmt)) +
                                 " srv1_fmt=" + std::to_string(static_cast<unsigned>(logged_srv1_fmt)) +
                                 " cb0=" + std::to_string(has_cb0 ? 1 : 0) +
                                 " cb13=" + std::to_string(has_cb13 ? 1 : 0));
                    }
                    return true;
                }

                if (match_srv1 && m_hudless_yflip_ps && m_hudless_rtv[slot])
                {
                    orig_draw_fn(context, draw_user);

                    ID3D11PixelShader *old_ps = nullptr;
                    context->PSGetShader(&old_ps, nullptr, nullptr);
                    ID3D11RenderTargetView *old_rtv0 = nullptr;
                    ID3D11DepthStencilView *old_dsv = nullptr;
                    context->OMGetRenderTargets(1u, &old_rtv0, &old_dsv);
                    ID3D11BlendState *old_bs = nullptr;
                    FLOAT old_bf[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
                    UINT old_mask = 0xFFFFFFFFu;
                    context->OMGetBlendState(&old_bs, old_bf, &old_mask);

                    ID3D11RenderTargetView *rtv = m_hudless_rtv[slot].Get();
                    orig_rt(context, 1u, &rtv, nullptr);
                    const FLOAT opaque_bf[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
                    orig_bs(context, m_mrt_opaque_bs.Get(), opaque_bf, 0xFFFFFFFFu);
                    context->PSSetShader(m_hudless_yflip_ps.Get(), nullptr, 0);

                    orig_draw_fn(context, draw_user);

                    orig_rt(context, 1u, &old_rtv0, old_dsv);
                    orig_bs(context, old_bs, old_bf, old_mask);
                    context->PSSetShader(old_ps, nullptr, 0);
                    if (old_bs != nullptr)
                        old_bs->Release();
                    if (old_dsv != nullptr)
                        old_dsv->Release();
                    if (old_rtv0 != nullptr)
                        old_rtv0->Release();
                    if (old_ps != nullptr)
                        old_ps->Release();
                    if (srv0 != nullptr)
                        srv0->Release();
                    if (srv1 != nullptr)
                        srv1->Release();

                    // 2026-12-25（FFX 帧生成独立 UI 通道名牌）：本路径将纯 3D 写至 m_hudless_rtv（无独立 UI RT），
                    // 兜底把暂存名牌直接以 SrcOver 叠入 m_hudless_rtv，避免名牌丢失或槽位泄漏。
                    {
                        const std::uint32_t np_tok =
                            m_staged_nameplate_token.exchange(0, std::memory_order_acq_rel);
                        if (np_tok != 0)
                        {
                            if (m_cb.composite_nameplate_to_ui != nullptr && m_hudless_rtv[slot])
                                m_cb.composite_nameplate_to_ui(context, m_hudless_rtv[slot].Get(),
                                                              m_display_w, m_display_h,
                                                              false, true, false, np_tok);
                            else if (m_cb.discard_nameplate_token != nullptr)
                                m_cb.discard_nameplate_token(np_tok);
                        }
                    }

                    {
                        std::lock_guard<std::mutex> fg_lock(m_fg_stage_mutex);
                        m_staged_fg.hudless = m_hudless_d12[slot];
                        m_staged_fg.hudless_format = m_real_format;
                        m_staged_fg.ui.Reset();
                        m_staged_fg.ui_format = DXGI_FORMAT_UNKNOWN;
                        m_staged_fg.ui_premul_alpha = false;
                        m_staged_fg.ui_scene_in_hudless = false;
                        m_staged_fg.hudless_slot = static_cast<std::uint32_t>(slot);
                        m_staged_fg.display_width = m_display_w;
                        m_staged_fg.display_height = m_display_h;
                    }
                    m_hudless_armed.store(false, std::memory_order_release);
                    m_hdr_post_capture_watch.store(false, std::memory_order_relaxed);
                    m_hudless_miss_frames = 0;
                    if (m_cb.log && m_hudless_cap_logs < 3)
                    {
                        ++m_hudless_cap_logs;
                        m_cb.log(std::string("d3d12_proxy_hudless captured n=") +
                                 std::to_string(m_hudless_cap_logs) +
                                 " api=" + (indexed ? "ix" : "dr") +
                                 " mode=srv1_yflip_ps" +
                                 " slot=" + std::to_string(slot) +
                                 " size=" + std::to_string(m_display_w) + "x" +
                                 std::to_string(m_display_h) +
                                 " fmt=" + std::to_string(static_cast<unsigned>(m_real_format)) +
                                 " srv1_fmt=" + std::to_string(static_cast<unsigned>(logged_srv1_fmt)));
                    }
                    return true;
                }

                if (srv0 != nullptr)
                    srv0->Release();
                if (srv1 != nullptr)
                    srv1->Release();
                return false;
            }

            // 2026-12-23（独立 UI 合成）：在后缓冲合成 draw 刚完成、UI draw 开始前抓取纯 3D / 独立 UI。
            // 2026-12-24（Perf #29）：HDR10 单遍 MRT 路径已前移至 try_hdr10_mrt_replace_draw；
            // 此处保留 ReShade overlay 保持期跳过逻辑、SDR sdr_ui_redirect 与 bb_copy 回退。
            void capture_hudless_after_draw(ID3D11DeviceContext *context, bool indexed)
            {
                if (context == nullptr || !m_bb_d11 || !m_hudless_armed.load(std::memory_order_acquire))
                    return;
                if (m_hdr10.load(std::memory_order_acquire) &&
                    m_hdr_overlay_hold_frames.load(std::memory_order_acquire) > 0u)
                {
                    {
                        std::lock_guard<std::mutex> fg_lock(m_fg_stage_mutex);
                        m_staged_fg.hudless.Reset();
                        m_staged_fg.hudless_format = DXGI_FORMAT_UNKNOWN;
                        m_staged_fg.ui.Reset();
                        m_staged_fg.ui_format = DXGI_FORMAT_UNKNOWN;
                        m_staged_fg.ui_premul_alpha = false;
                        m_staged_fg.ui_scene_in_hudless = false;
                        m_staged_fg.hudless_slot = 0xFFFFFFFFu;
                    }
                    m_hudless_armed.store(false, std::memory_order_release);
                    m_hdr_post_capture_bb_dirty.store(false, std::memory_order_relaxed);
                    m_hdr_post_capture_watch.store(true, std::memory_order_release);
                    return;
                }
                const std::size_t slot = static_cast<std::size_t>(m_hudless_cursor++ % k_hudless_ring);
                // 2026-12-24（Perf #9）：按 4 槽环各自守护对应的 D3D12 v2 围栏；
                // 仅当 4 帧前使用同一槽的 D3D12 拷贝尚未完成时才插入 GPU Wait，避免每帧卡死上一帧 v2。
                const UINT64 slot_v2 = m_hudless_slot_v2[slot].load(std::memory_order_acquire);
                if (slot_v2 != 0 && m_fence12_d12 && m_fence11_d12 && m_d11_ctx4 &&
                    m_fence12_d12->GetCompletedValue() < slot_v2)
                {
                    (void)m_d11_ctx4->Wait(m_fence11_d12.Get(), slot_v2);
                }

                const bool hdr10 = m_hdr10.load(std::memory_order_acquire);
                bool used_sdr_redirect = false;
                if (!hdr10 && m_cb.enable_separate_ui && m_sdr_ui_ring_ready &&
                    m_ui_rtv[slot] && m_ui_d12[slot] && m_fg_active.load(std::memory_order_acquire))
                {
                    const OrigOmSetRenderTargetsFn orig_rt = g_orig_om_set_rt.load(std::memory_order_acquire);
                    const OrigOmSetBlendStateFn orig_bs = g_orig_om_set_blend.load(std::memory_order_acquire);
                    if (orig_rt != nullptr && orig_bs != nullptr)
                    {
                        const FLOAT clear_zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                        context->ClearRenderTargetView(m_ui_rtv[slot].Get(), clear_zero);

                        // 2026-12-25（FFX 帧生成独立 UI 通道名牌）：清零后、2D UI 重定向前把暂存名牌叠入独立 UI RT；
                        // 此时 m_sdr_ui_redirect_active 尚未置位，不触发 SDR 影子混合钩子。
                        {
                            const std::uint32_t np_tok =
                                m_staged_nameplate_token.exchange(0, std::memory_order_acq_rel);
                            if (np_tok != 0)
                            {
                                if (m_cb.composite_nameplate_to_ui != nullptr)
                                {
                                    const bool ui_is_srgb =
                                        (m_ui_ring_format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                                         m_ui_ring_format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
                                    m_cb.composite_nameplate_to_ui(context, m_ui_rtv[slot].Get(),
                                                                  m_display_w, m_display_h,
                                                                  ui_is_srgb, true, false, np_tok);
                                }
                                else if (m_cb.discard_nameplate_token != nullptr)
                                {
                                    m_cb.discard_nameplate_token(np_tok);
                                }
                            }
                        }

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

                if (!used_sdr_redirect)
                {
                    if (!m_hudless_d11[slot] || !m_hudless_d12[slot])
                        (void)ensure_hudless_ring_locked(m_display_w, m_display_h, m_real_format);
                    if (!m_hudless_d11[slot] || !m_hudless_d12[slot])
                    {
                        m_hudless_armed.store(false, std::memory_order_release);
                        return;
                    }
                    context->CopyResource(m_hudless_d11[slot].Get(), m_bb_d11.Get());
                }

                {
                    std::lock_guard<std::mutex> fg_lock(m_fg_stage_mutex);
                    if (used_sdr_redirect)
                    {
                        m_staged_fg.hudless.Reset();
                        m_staged_fg.hudless_format = DXGI_FORMAT_UNKNOWN;
                        m_staged_fg.ui = m_ui_d12[slot];
                        m_staged_fg.ui_format = m_ui_ring_format;
                        m_staged_fg.ui_premul_alpha = true;
                        m_staged_fg.ui_scene_in_hudless = false;
                    }
                    else
                    {
                        m_staged_fg.hudless = m_hudless_d12[slot];
                        m_staged_fg.hudless_format = m_real_format;
                        m_staged_fg.ui.Reset();
                        m_staged_fg.ui_format = DXGI_FORMAT_UNKNOWN;
                        m_staged_fg.ui_premul_alpha = false;
                        m_staged_fg.ui_scene_in_hudless = false;
                    }
                    m_staged_fg.hudless_slot = static_cast<std::uint32_t>(slot);
                    m_staged_fg.display_width = m_display_w;
                    m_staged_fg.display_height = m_display_h;
                }
                m_hudless_armed.store(false, std::memory_order_release);
                m_hdr_post_capture_watch.store(false, std::memory_order_relaxed);
                m_hudless_miss_frames = 0;
                if (m_cb.log && m_hudless_cap_logs < 3)
                {
                    ++m_hudless_cap_logs;
                    const char *mode_str = used_sdr_redirect ? "sdr_ui_redirect" : "bb_copy";
                    m_cb.log(std::string("d3d12_proxy_hudless captured n=") +
                             std::to_string(m_hudless_cap_logs) +
                             " api=" + (indexed ? "ix" : "dr") +
                             " mode=" + mode_str +
                             " slot=" + std::to_string(slot) +
                             " size=" + std::to_string(m_display_w) + "x" +
                             std::to_string(m_display_h) +
                             " fmt=" + std::to_string(static_cast<unsigned>(m_real_format)));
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
                m_ffx_fg_mode = false;
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                // 2026-12-27（修复 FFX FG 版本保存后重启回退 4.0.2）：启动期继承 INI 中的目标版本。
                m_fg_target_version = callbacks.fg_target_version;
#endif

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

                bool used_d12_bypass = false;
                // 2026-12-28（原生 XeFG 后端）：是否绕过 ReShade D3D12 由调用方 callbacks.bypass_reshade_d3d12 统一决定
                // （原生 XeFG 绕过 ReShade D3D12，避免 RenoDX 对 D3D12 Compute PSO 报错刷屏，改由外层 D3D11 包装 ReShade）。
                const bool want_d12_bypass = callbacks.bypass_reshade_d3d12;
                if (FAILED(create_d3d12_device_maybe_bypass_reshade(
                        adapter.Get(), want_d12_bypass, &m_d12_dev, used_d12_bypass)) ||
                    !m_d12_dev)
                    return E_FAIL;
                if (want_d12_bypass && m_cb.log)
                {
                    m_cb.log(std::string("d3d12_proxy_d12dev source=") +
                             (used_d12_bypass ? "device_factory_bypass_reshade" : "standard_fallback"));
                }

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
                // 2026-12-27（FrameLatency 所有权守卫）：建链期快照仅写一次，绝不被 ResizeBuffers 覆写。
                m_game_req_flags = req_desc->Flags;
                m_game_requested_waitable = has_waitable_flag(req_desc->Flags);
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
                    // 2026-12-20（Phase 2A）：若启用 FfxFrameGen 且运行时就绪，优先创建官方 FFX FG SwapChain；
                    // 任何失败均 fail-open 回落到 Phase 1 普通 D3D12 Flip SwapChain。
                    // 与 Streamline 互斥：Streamline 模式走上方 m_streamline_mode 分支，不进入本块。
                    if (!m_streamline_mode && m_cb.enable_frame_gen && load_fg_runtime_locked())
                    {
                        if (m_cb.fg_direct_dispatch)
                        {
                            // 2026-12-25（方案 2，NO_SWAPCHAIN_CONTEXT_NOTIFY 直派发帧生成）：
                            // 不创建 FFX FG SwapChain，交由下方原生 DXGI Flip SwapChain 建链，
                            // 运行期在异步 Present 线程直接派发 PrepareV2 + Dispatch 并按半帧节拍呈现。
                            m_fg_sc_ctx = nullptr;
                            m_fg_sc_active = false;
                            m_fg_direct_dispatch = true;
                            m_fg_ctx_failed = false;
                            m_fg_active.store(true, std::memory_order_release);
                            if (m_cb.log)
                                m_cb.log("d3d12_proxy_fg direct_dispatch_ready=1");
                        }
                        else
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
                            // is_frame_gen_active() 立即为 true 并注册 FfxBackend 导出回调。
                            m_fg_active.store(true, std::memory_order_release);
                            hr = S_OK;
                            if (m_cb.log)
                                m_cb.log("d3d12_proxy_fg swapchain_ready=1");
                            // 2026-12-24（Perf #24，低方差对照）：保留 hybrid spin + fence event wait 避免两条
                            // THREAD_PRIORITY_HIGHEST 100% CPU 自旋等待，同时把 margin/varianceFactor 改回
                            // AMD 官方低方差默认值（0.1f / 0.1f），验证无边框全屏实时帧时间方差是否收窄。
                            if (m_fg_api.configure != nullptr)
                            {
                                FfxApiSwapchainFramePacingTuning pacing {};
                                pacing.safetyMarginInMs = 0.1f;
                                pacing.varianceFactor = 0.1f;
                                pacing.allowHybridSpin = true;
                                pacing.hybridSpinTime = 2u;
                                pacing.allowWaitForSingleObjectOnFence = true;
                                ffxConfigureDescFrameGenerationSwapChainKeyValueDX12 kv {};
                                kv.header.type =
                                    FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_KEYVALUE_DX12;
                                kv.key = FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING;
                                kv.u64 = 0;
                                kv.ptr = &pacing;
                                const ffxReturnCode_t pacing_rc =
                                    m_fg_api.configure(&m_fg_sc_ctx, &kv.header);
                                if (m_cb.log)
                                {
                                    m_cb.log("d3d12_proxy_fg pacing_tuning rc=" +
                                             std::to_string(static_cast<int>(pacing_rc)) +
                                             " margin=0.1 var=0.1 hybrid=1 spin=2 wfso=1");
                                }
                            }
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

                // 2026-12-31（D3D11 帧边界 Present）：Phase 1 锁外为 mode=sync 与 mode=streamline
                // （排除 ffx_fg）创建 1x1 离屏 D3D11 占位交换链；
                // 守卫必须声明在 std::lock_guard<std::mutex> 之前，确保 Phase 2 任意提前返回时
                // 按逆序先解锁 m_mutex 再在锁外 DestroyWindow。
                ComPtr<IDXGISwapChain1> local_boundary_sc;
                HWND local_boundary_hwnd = nullptr;
                DWORD local_boundary_tid = 0;
                struct BoundaryScGuard
                {
                    ComPtr<IDXGISwapChain1> *sc;
                    HWND *hwnd;
                    DWORD *tid;
                    ~BoundaryScGuard()
                    {
                        if (sc != nullptr)
                            sc->Reset();
                        if (hwnd != nullptr && *hwnd != nullptr &&
                            tid != nullptr && GetCurrentThreadId() == *tid)
                        {
                            (void)DestroyWindow(*hwnd);
                            *hwnd = nullptr;
                            *tid = 0;
                        }
                    }
                } boundary_guard { std::addressof(local_boundary_sc), &local_boundary_hwnd, &local_boundary_tid };
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                const bool want_d11_boundary_sc = !m_fg_sc_active && !m_fg_direct_dispatch;
#else
                const bool want_d11_boundary_sc = true;
#endif
                if (want_d11_boundary_sc)
                {
                    create_d11_frame_boundary_swapchain_unlocked(
                        local_boundary_sc, local_boundary_hwnd, local_boundary_tid);
                }

                // 2026-12-20（Stage B，SDS §3.2）：Phase 2 持 m_mutex 建共享围栏/事件/命令环
                // （均在原生 m_d12_dev 上）与共享 BackBuffer（GetBuffer/GetCurrentBackBufferIndex 均在 m_real_sc 上）。
                std::lock_guard<std::mutex> lock(m_mutex);

                // 2026-12-20：初始化全屏状态，供窗口化 tearing 判据使用。
                // 2026-12-27（DLSS-G Phase 0）：仅在真实 GetFullscreenState 成功时记录 m_last_resized_fullscreen，
                // 供后续 ResizeBuffers 幂等跳过校验；SetFullscreenState 不得更新它。
                m_fullscreen.store(fullscreen_desc != nullptr && fullscreen_desc->Windowed == FALSE,
                                   std::memory_order_release);
                {
                    BOOL real_fs = FALSE;
                    if (SUCCEEDED(m_real_sc->GetFullscreenState(&real_fs, nullptr)))
                    {
                        m_fullscreen.store(real_fs != FALSE, std::memory_order_release);
                        m_last_resized_fullscreen = (real_fs != FALSE);
                        m_has_last_resized_fullscreen = true;
                    }
                }

                // 双独立共享围栏（D3D11.4 ↔ D3D12）：
                // 2026-12-20：D3D11 线程与 D3D12 呈现路径各自信号专用围栏，避免单围栏单调递增竞态。
                if (!create_shared_fence_pair_locked(m_fence12_d11, m_fence11_d11) ||
                    !create_shared_fence_pair_locked(m_fence12_d12, m_fence11_d12))
                    return E_FAIL;

                m_idle_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (m_idle_event == nullptr)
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
                // 2026-12-27（稳定性硬化）：create_shared_backbuffer_locked 返回 bool，
                // 旧写法 FAILED(false) 恒为 FALSE 会静默吞掉初始化共享后缓冲失败。
                if (!create_shared_backbuffer_locked(req_desc->Format,
                                                     d12_desc.Width,
                                                     d12_desc.Height))
                    return E_FAIL;
                m_display_w = d12_desc.Width;
                m_display_h = d12_desc.Height;
                m_real_format = d12_desc.Format;
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                // 2026-12-20（Phase 2A 延迟建上下文）：启动期会连续经过 SetColorSpace1 与首次 ResizeBuffers，
                // 延迟到首次真实 Present 时按最终分辨率与 HDR10 状态创建一次，避免重复三次建/毁（每次 ~130 ms）。
#endif

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                // 2026-12-23（同步 Present）：仅保留 CPU QPC 频率供 1/256 采样剖析；GPU Timestamp 随异步路径移除。
                {
                    LARGE_INTEGER freq {};
                    if (SUCCEEDED(QueryPerformanceFrequency(&freq)) && freq.QuadPart > 0)
                        m_prof_qpc_freq = static_cast<UINT64>(freq.QuadPart);
                }
#endif

                // 2026-12-23（同步 Present）：非 Streamline 路径统一走主线程同步 Present，
                // m_ffx_fg_mode 仅标识 FFX FG 交换链模式，与 FfxBackend 同步超分保证输入/输出同帧对齐。
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                m_ffx_fg_mode = (!m_streamline_mode && (m_fg_sc_active || m_fg_direct_dispatch));
                refresh_fg_sep_ui_ready_locked();
                // 2026-12-24（Perf #7，对齐 7645280/2e7c0b9）：FFX FG 模式恢复默认异步 Present 线程；
                // Perf #6 主线程 CPU 等 v1 实测仅约 280 FPS（已证伪），异步路径已移除 Flush() 与 Present 后 v_post。
                if (m_ffx_fg_mode)
                {
                    m_v1_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                    if (k_enable_ffx_fg_async_present_thread && m_v1_event != nullptr)
                    {
                        m_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                        if (m_stop_event != nullptr)
                        {
                            m_worker_stop.store(false, std::memory_order_release);
                            m_worker_busy = false;
                            m_last_present_hr.store(S_OK, std::memory_order_release);
                            m_worker_thread = CreateThread(nullptr, 0, &SwapChainProxy::worker_thread_proc,
                                                           this, 0, nullptr);
                            if (m_worker_thread != nullptr)
                            {
                                (void)SetThreadPriority(m_worker_thread, THREAD_PRIORITY_HIGHEST);
                                m_async_present_active = true;
                            }
                            else
                            {
                                CloseHandle(m_stop_event);
                                m_stop_event = nullptr;
                            }
                        }
                    }
                    // 2026-12-24（Perf #7）：未启用异步线程（回退 present_sync）时不再保留 m_v1_event/m_stop_event。
                    if (!m_async_present_active)
                    {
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
                    }
                }
#else
                // 2026-12-24（对齐 upstream d4ff823）：无 FFX FG 头文件构型下 m_fg_sc_active 未声明，固定为 false。
                m_ffx_fg_mode = false;
#endif
                if (m_cb.log)
                {
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                    const bool fg_direct_dispatch = m_fg_direct_dispatch;
#else
                    // 2026-12-26（对齐 upstream 205eddc）：无 FFX FG 头文件构型下 m_fg_direct_dispatch 未声明，固定为 false。
                    const bool fg_direct_dispatch = false;
#endif
                    m_cb.log("d3d12_proxy_swapchain created size=" +
                             std::to_string(d12_desc.Width) + "x" +
                             std::to_string(d12_desc.Height) +
                             " format=" + std::to_string(static_cast<unsigned>(req_desc->Format)) +
                             " real_format=" +
                             std::to_string(static_cast<unsigned>(d12_desc.Format)) +
                             " buffers=" + std::to_string(d12_desc.BufferCount) +
                             " mode=" + (m_streamline_mode ? "streamline" :
                                         (m_ffx_fg_mode
                                              ? (fg_direct_dispatch
                                                     ? "ffx_fg_direct"
                                                     : (m_async_present_active ? "ffx_fg_async" : "ffx_fg"))
                                              : "sync")) +
                             " tearing=" + std::to_string(allow_tearing ? 1 : 0) +
                             " fs=" + std::to_string(m_fullscreen.load(std::memory_order_acquire) ? 1 : 0) +
                             " req_se=" + std::to_string(static_cast<unsigned>(req_desc->SwapEffect)) +
                             " req_flags=" + std::to_string(req_desc->Flags));
                }
                // 2026-12-23（同步 Present 修复 1 帧错位）：非 Streamline 且非 FFX FG 路径仍在主线程同步 Present；
                // 2026-12-24（Perf #7）：FFX FG 默认启用异步 Present 线程（对齐 7645280），仅开关为 false 时回退 present_sync。
                m_streamline_ready = m_streamline_mode;
                // 2026-12-25（Feat #1）：AMD Anti-Lag 2 DX12 初始化（非 Streamline 且启用时）。
                // m_real_sc 与 m_fg_sc_active 此时均已确定，成功后通过 SetPrivateData 将上下文绑定给 FFX 交换链，
                // FFX presenterThread 会在真实帧/插帧呈现前自动调用 SetFrameGenFrameType。
                if (!m_streamline_mode && m_cb.enable_antilag2 && m_d12_dev && m_real_sc)
                {
                    const char *al2_diag = "skipped";
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                    const bool al2_bind_fg = m_fg_sc_active;
#else
                    const bool al2_bind_fg = false;
#endif
                    const bool al2_ok = amd_antilag2::dx12_init(
                        m_al2_dx12, m_d12_dev.Get(), m_real_sc.Get(),
                        al2_bind_fg, m_cb.antilag2_max_fps, &al2_diag);
                    if (m_cb.log)
                    {
                        m_cb.log(std::string("d3d12_proxy_antilag2 active=") + (al2_ok ? "1" : "0") +
                                 " api=dx12 " + (al2_diag != nullptr ? al2_diag : "unknown") +
                                 " max_fps=" + std::to_string(m_cb.antilag2_max_fps));
                    }
                }
                m_d11_frame_boundary_sc = std::move(local_boundary_sc);
                m_d11_frame_boundary_hwnd = local_boundary_hwnd;
                m_d11_frame_boundary_hwnd_tid = local_boundary_tid;
                local_boundary_hwnd = nullptr;
                local_boundary_tid = 0;
                m_init_ok = true;
                {
                    std::lock_guard<std::mutex> lc(g_active_proxy_lifecycle_mutex);
                    g_active_proxy.store(this, std::memory_order_release);
                }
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
                    // 2026-12-27（安全审查修复）：必须在 slShutdown() 之前、持重入守卫退出独占全屏，
                    // 避免在 slShutdown 之后调用代理交换链或触发同线程递归锁 0xC000041D。
                    exit_fullscreen_if_needed_locked();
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
                    m_fg_presenting_gen.store(false, std::memory_order_release);
                    refresh_fg_sep_ui_ready_locked();
                    destroy_fg_context_locked();
                    destroy_fg_swapchain_context_locked();
#else
                    m_fg_presenting_gen.store(false, std::memory_order_release);
#endif
                    if (!g_exiting.load(std::memory_order_acquire))
                        discard_staged_nameplate_token();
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
                if (m_capturing_reshade_sc.load(std::memory_order_acquire) &&
                    data_size == sizeof(void *) && data != nullptr)
                {
                    void *cand = nullptr;
                    std::memcpy(&cand, data, sizeof(cand));
                    if (cand != nullptr && cand != static_cast<void *>(this) &&
                        is_reshade_com_object(cand))
                    {
                        m_captured_reshade_sc = static_cast<IDXGISwapChain1 *>(cand);
                    }
                }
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
                // 同线程重入：外层 ResizeTarget/SetFullscreenState 正持有 m_mutex 且正在真实 DXGI
                // 调用中派发窗口消息。这里不能再碰 m_mutex，只转发真实状态变更；外层的
                // on_state_post 负责恢复 Streamline/帧生成状态。
                if (g_state_call_lock_owner == static_cast<const void *>(this))
                {
                    if (!m_real_sc)
                        return E_FAIL;
                    if (m_cb.log)
                        m_cb.log("d3d12_proxy_reentrant_set_fullscreen_state");
                    const HRESULT reentrant_hr = m_real_sc->SetFullscreenState(fullscreen, target);
                    if (SUCCEEDED(reentrant_hr))
                        m_fullscreen.store(fullscreen != FALSE, std::memory_order_release);
                    return reentrant_hr;
                }

                const bool sl = m_streamline_mode;
                if (sl && m_cb.streamline.on_suspend_pre != nullptr)
                    m_cb.streamline.on_suspend_pre(m_cb.streamline.user, this, "set_fullscreen_state");
                HRESULT hr = E_FAIL;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_torn_down.load(std::memory_order_acquire) ||
                        g_exiting.load(std::memory_order_acquire))
                    {
                        hr = E_FAIL;
                    }
                    else if (m_real_sc)
                    {
                        drain_present_thread_locked();
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                        wait_fg_presents_locked();
#endif
                        if (m_streamline_mode)
                            (void)wait_idle_locked();
                        StateCallLockOwnerScope state_call_owner(this);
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
                // 2026-12-27（DLSS-G Phase 0）：先拦截已销毁态与同线程重入态，避免重复加锁 m_mutex 触发 0xC000041D。
                if (m_torn_down.load(std::memory_order_acquire))
                    return E_FAIL;

                const bool is_reentrant = (g_state_call_lock_owner == static_cast<const void *>(this));
                if (is_reentrant && m_in_resize_buffers)
                    return S_OK;

                // 2026-12-27（DLSS-G Phase 0）：幂等 ResizeBuffers 快速跳过（在 on_suspend_pre 之前）。
                // 仅当实时全屏态、客户端解析后尺寸、真实/游戏格式、缓冲数与标志完全一致且后缓冲存活时跳过。
                bool skipped = false;
                UINT skip_w = 0u;
                UINT skip_h = 0u;
                if (!is_reentrant)
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_torn_down.load(std::memory_order_acquire))
                        return E_FAIL;
                    if (m_real_sc && m_bb_d11 && m_bb_d12 && !m_real_bbs.empty())
                    {
                        UINT eff_w = width;
                        UINT eff_h = height;
                        bool size_ok = true;
                        if (eff_w == 0u || eff_h == 0u)
                        {
                            RECT rc {};
                            if (m_hwnd == nullptr || IsIconic(m_hwnd) ||
                                !GetClientRect(m_hwnd, &rc) ||
                                rc.right <= rc.left || rc.bottom <= rc.top)
                            {
                                size_ok = false;
                            }
                            else
                            {
                                if (eff_w == 0u)
                                    eff_w = static_cast<UINT>(rc.right - rc.left);
                                if (eff_h == 0u)
                                    eff_h = static_cast<UINT>(rc.bottom - rc.top);
                            }
                        }
                        DXGI_SWAP_CHAIN_DESC1 real1 {};
                        BOOL cur_fs = FALSE;
                        if (size_ok && SUCCEEDED(m_real_sc->GetDesc1(&real1)) &&
                            m_real_bbs.size() == real1.BufferCount)
                        {
                            const bool fs_ok =
                                SUCCEEDED(m_real_sc->GetFullscreenState(&cur_fs, nullptr));
                            const DXGI_FORMAT game_fmt = (new_format == DXGI_FORMAT_UNKNOWN)
                                ? m_game_desc1.Format
                                : new_format;
                            const DXGI_FORMAT real_fmt = sanitize_swapchain_format(game_fmt);
                            const UINT req_bc =
                                (buffer_count == 0u) ? m_game_desc1.BufferCount : buffer_count;
                            const UINT real_count =
                                std::clamp(std::max<UINT>(req_bc, 3u), 3u, 16u);
                            UINT real_flags = swap_chain_flags;
                            if (m_allow_tearing)
                                real_flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

                            ResizeSkipQuery q {};
                            q.has_live_buffers = true;
                            q.fs_query_ok = fs_ok;
                            q.has_last_resized_fullscreen = m_has_last_resized_fullscreen;
                            q.current_fullscreen = (cur_fs != FALSE);
                            q.last_resized_fullscreen = m_last_resized_fullscreen;
                            q.game_requested_waitable = m_game_requested_waitable;
                            q.eff_width = eff_w;
                            q.eff_height = eff_h;
                            q.real_width = real1.Width;
                            q.real_height = real1.Height;
                            q.req_real_count = real_count;
                            q.cur_real_count = real1.BufferCount;
                            q.req_real_fmt = real_fmt;
                            q.cur_real_fmt = real1.Format;
                            q.req_game_fmt = game_fmt;
                            q.cur_game_fmt = m_game_desc1.Format;
                            q.req_game_flags = swap_chain_flags;
                            q.cur_game_flags = m_game_desc1.Flags;
                            q.req_real_flags = real_flags;
                            q.cur_real_flags = real1.Flags;
                            if (m_real_format == real1.Format && can_skip_idempotent_resize(q))
                            {
                                skipped = true;
                                skip_w = real1.Width;
                                skip_h = real1.Height;
                            }
                        }
                    }
                }
                if (skipped)
                {
                    if (m_cb.log)
                    {
                        static std::atomic<std::uint32_t> s_skip_logs { 0u };
                        const std::uint32_t n =
                            s_skip_logs.fetch_add(1u, std::memory_order_relaxed) + 1u;
                        if (n <= 8u || (n % 120u) == 0u)
                        {
                            m_cb.log("d3d12_proxy_resize skipped=1 size=" +
                                     std::to_string(skip_w) + "x" + std::to_string(skip_h) +
                                     " count=" + std::to_string(n));
                        }
                    }
                    return S_OK;
                }

                const bool sl = m_streamline_mode;
                if (!is_reentrant && sl && m_cb.streamline.on_suspend_pre != nullptr)
                    m_cb.streamline.on_suspend_pre(m_cb.streamline.user, this, "resize_buffers");
                HRESULT hr = E_FAIL;
                std::uint32_t post_w = 0;
                std::uint32_t post_h = 0;
                std::uint32_t post_fmt = 0;
                bool notify_hdr_off = false;
                {
                    std::unique_lock<std::mutex> lock(m_mutex, std::defer_lock);
                    if (!is_reentrant)
                        lock.lock();
                    struct ResizeScope
                    {
                        bool *flag;
                        bool prev;
                        explicit ResizeScope(bool *f) noexcept : flag(f), prev(*f) { *flag = true; }
                        ~ResizeScope() noexcept { *flag = prev; }
                    } resize_scope(&m_in_resize_buffers);
                    if (m_torn_down.load(std::memory_order_acquire))
                        return E_FAIL;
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
                        const DXGI_FORMAT prev_game_fmt = m_game_desc1.Format;
                        const UINT prev_w = m_game_desc1.Width;
                        const UINT prev_h = m_game_desc1.Height;
                        const DXGI_FORMAT game_fmt = (new_format == DXGI_FORMAT_UNKNOWN)
                            ? m_game_desc1.Format
                            : new_format;
                        const DXGI_FORMAT real_fmt = sanitize_swapchain_format(game_fmt);
                        const UINT req_bc = (buffer_count == 0) ? m_game_desc1.BufferCount : buffer_count;
                        const UINT real_count = std::clamp(std::max<UINT>(req_bc, 3u), 3u, 16u);
                        UINT real_flags = swap_chain_flags;
                        if (m_allow_tearing)
                            real_flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                        // 2026-12-24（Fix #10A）：先排空 FFX 在途呈现并销毁 FG 上下文，再释放旧后缓冲/UI 环，
                        // 避免 FFX 内部呈现线程仍引用 m_ui_d12/m_real_bbs 时提前释放触发 amdxc64 0xC0000409。
                        destroy_fg_context_locked();
#endif
                        release_backbuffers_locked();
                        DXGI_SWAP_CHAIN_DESC1 real1 {};
                        HRESULT real_desc_hr = E_FAIL;
                        BOOL post_fs = FALSE;
                        HRESULT post_fs_hr = E_FAIL;
                        HRESULT cs_hr = S_OK;
                        bool cs_attempted = false;
                        DXGI_COLOR_SPACE_TYPE saved_cs = m_game_color_space;
                        {
                            // 2026-12-27（DLSS-G Phase 0 复审）：收窄重入守卫仅包裹可派发窗口消息的 DXGI 调用。
                            StateCallLockOwnerScope reentrancy_guard(this);
                            hr = m_real_sc->ResizeBuffers(
                                real_count, width, height, real_fmt, real_flags);
                            if (SUCCEEDED(hr))
                            {
                                real_desc_hr = m_real_sc->GetDesc1(&real1);
                                if (SUCCEEDED(real_desc_hr))
                                {
                                    post_fs_hr = m_real_sc->GetFullscreenState(&post_fs, nullptr);
                                    if (should_reapply_color_space_after_resize(
                                            m_has_game_color_space, m_game_color_space, real1.Format))
                                    {
                                        cs_attempted = true;
                                        saved_cs = m_game_color_space;
                                        cs_hr = m_real_sc->SetColorSpace1(m_game_color_space);
                                    }
                                }
                            }
                        }
                        if (SUCCEEDED(hr))
                        {
                            if (FAILED(real_desc_hr))
                            {
                                m_has_last_resized_fullscreen = false;
                                hr = E_FAIL;
                            }
                            else
                            {
                                if (SUCCEEDED(post_fs_hr))
                                {
                                    m_fullscreen.store(post_fs != FALSE, std::memory_order_release);
                                    m_last_resized_fullscreen = (post_fs != FALSE);
                                    m_has_last_resized_fullscreen = true;
                                }
                                else
                                {
                                    m_has_last_resized_fullscreen = false;
                                }

                                // 2026-12-27（DLSS-G Phase 0）：Resize 后自动重施已保存的色彩空间，
                                // 防止 DXGI 静默复位 HDR10；重施失败（含非 PQ）或降级为不支持 PQ 的格式时清理脏态。
                                if (cs_attempted && FAILED(cs_hr))
                                {
                                    if (m_cb.log)
                                    {
                                        m_cb.log("d3d12_proxy_resize reapply_colorspace_failed cs=" +
                                                 std::to_string(static_cast<int>(saved_cs)) +
                                                 " hr=" + std::to_string(static_cast<long>(cs_hr)));
                                    }
                                    m_has_game_color_space = false;
                                    m_last_logged_color_space = -1;
                                    if (is_hdr10_pq_color_space(saved_cs) &&
                                        m_hdr10.exchange(false, std::memory_order_acq_rel))
                                    {
                                        notify_hdr_off = true;
                                    }
                                }
                                else if (!cs_attempted &&
                                         ((m_has_game_color_space &&
                                           is_hdr10_pq_color_space(m_game_color_space) &&
                                           !is_hdr10_capable_format(real1.Format)) ||
                                          (!is_hdr10_capable_format(real1.Format) &&
                                           m_hdr10.load(std::memory_order_acquire))))
                                {
                                    m_has_game_color_space = false;
                                    m_last_logged_color_space = -1;
                                    if (m_hdr10.exchange(false, std::memory_order_acq_rel))
                                        notify_hdr_off = true;
                                }

                                // 字段先行与 real1 同步；若后续共享后缓冲创建失败，Streamline 经 on_state_post(false) 进入粘滞暂停。
                                m_game_desc1.Width = real1.Width;
                                m_game_desc1.Height = real1.Height;
                                m_game_desc1.Format = game_format_from_real(real1.Format, game_fmt);
                                m_game_desc1.BufferCount = real1.BufferCount;
                                m_game_desc1.Flags = swap_chain_flags;
                                m_display_w = real1.Width;
                                m_display_h = real1.Height;
                                m_real_format = real1.Format;
                                if (!create_shared_backbuffer_locked(
                                        m_game_desc1.Format, real1.Width, real1.Height))
                                {
                                    hr = E_FAIL;
                                }
                                else
                                {
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                                    // 2026-12-20（Phase 2A 延迟建上下文）：Resize 后不立即重建，交由下次真实 Present 触发一次创建；
                                    // 保持 m_fg_active 与交换链存活状态一致，避免丢弃重建前首帧已导出的 m_staged_fg。
                                    m_fg_ctx_failed = false;
                                    m_fg_active.store(m_fg_sc_active || m_fg_direct_dispatch, std::memory_order_release);
                                    refresh_fg_sep_ui_ready_locked();
#endif
                                    if (m_cb.on_size)
                                        m_cb.on_size(real1.Width, real1.Height);
                                    post_w = real1.Width;
                                    post_h = real1.Height;
                                    post_fmt = static_cast<std::uint32_t>(real1.Format);
                                    hr = S_OK;
                                }
                            }
                        }
                        else if (hr != DXGI_ERROR_DEVICE_REMOVED &&
                                 hr != DXGI_ERROR_DEVICE_RESET &&
                                 hr != DXGI_ERROR_DEVICE_HUNG)
                        {
                            // 2026-12-27（DLSS-G Phase 0）：非设备丢失类 Resize 失败时尽力恢复共享后缓冲，
                            // 防止 m_bb_d11 保持为空导致后续帧持续失败。
                            m_has_last_resized_fullscreen = false;
                            DXGI_SWAP_CHAIN_DESC1 cur1 {};
                            HRESULT cur_desc_hr = E_FAIL;
                            {
                                StateCallLockOwnerScope reentrancy_guard(this);
                                cur_desc_hr = m_real_sc->GetDesc1(&cur1);
                            }
                            bool recovered = false;
                            if (SUCCEEDED(cur_desc_hr))
                            {
                                const DXGI_FORMAT restore_hint =
                                    (sanitize_swapchain_format(prev_game_fmt) == cur1.Format)
                                        ? prev_game_fmt
                                        : DXGI_FORMAT_UNKNOWN;
                                const DXGI_FORMAT restore_game_fmt =
                                    game_format_from_real(cur1.Format, restore_hint);
                                if (create_shared_backbuffer_locked(
                                        restore_game_fmt, cur1.Width, cur1.Height))
                                {
                                    recovered = true;
                                    m_game_desc1.Width = cur1.Width;
                                    m_game_desc1.Height = cur1.Height;
                                    m_game_desc1.Format = restore_game_fmt;
                                    m_game_desc1.BufferCount = cur1.BufferCount;
                                    m_display_w = cur1.Width;
                                    m_display_h = cur1.Height;
                                    m_real_format = cur1.Format;
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                                    m_fg_ctx_failed = false;
                                    m_fg_active.store(m_fg_sc_active || m_fg_direct_dispatch,
                                                      std::memory_order_release);
                                    refresh_fg_sep_ui_ready_locked();
#endif
                                    if ((cur1.Width != prev_w || cur1.Height != prev_h) &&
                                        m_cb.on_size)
                                    {
                                        m_cb.on_size(cur1.Width, cur1.Height);
                                    }
                                }
                            }
                            if (m_cb.log)
                            {
                                m_cb.log("d3d12_proxy_resize recover_bb ok=" +
                                         std::to_string(recovered ? 1 : 0) +
                                         " orig_hr=" + std::to_string(static_cast<long>(hr)));
                            }
                        }
                        if (m_cb.log)
                        {
                            m_cb.log("d3d12_proxy_resize req=" +
                                     std::to_string(width) + "x" + std::to_string(height) +
                                     " out=" + std::to_string(post_w) + "x" + std::to_string(post_h) +
                                     " fmt=" + std::to_string(static_cast<unsigned>(real_fmt)) +
                                     " flags=" + std::to_string(real_flags) +
                                     " hr=" + std::to_string(static_cast<long>(hr)));
                        }
                    }
                }
                if (!is_reentrant && notify_hdr_off && m_cb.on_hdr)
                    m_cb.on_hdr(false);
                if (!is_reentrant && sl && m_cb.streamline.on_state_post != nullptr)
                    m_cb.streamline.on_state_post(m_cb.streamline.user, this, SUCCEEDED(hr),
                                                  post_w, post_h, post_fmt);
                // 2026-12-23（NgxReflex 默认挂载）：非 Streamline 代理交换链重建后通知 Reflex 重绑设备。
                if (!is_reentrant && !sl && m_cb.on_sync_resize != nullptr)
                    m_cb.on_sync_resize(this);
                return hr;
            }

            HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC *new_target) override
            {
                if (g_state_call_lock_owner == static_cast<const void *>(this))
                {
                    if (!m_real_sc)
                        return E_FAIL;
                    if (m_cb.log)
                        m_cb.log("d3d12_proxy_reentrant_resize_target");
                    return m_real_sc->ResizeTarget(new_target);
                }

                const bool sl = m_streamline_mode;
                if (sl && m_cb.streamline.on_suspend_pre != nullptr)
                    m_cb.streamline.on_suspend_pre(m_cb.streamline.user, this, "resize_target");
                HRESULT hr = E_FAIL;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_torn_down.load(std::memory_order_acquire) ||
                        g_exiting.load(std::memory_order_acquire))
                    {
                        hr = E_FAIL;
                    }
                    else if (m_real_sc)
                    {
                        drain_present_thread_locked();
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                        wait_fg_presents_locked();
#endif
                        if (m_streamline_mode)
                            (void)wait_idle_locked();
                        StateCallLockOwnerScope state_call_owner(this);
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
                ComPtr<IDXGISwapChain4> sc;
                DXGI_SWAP_CHAIN_DESC1 game_desc_snap {};
                // 2026-12-27（同线程重入保护）：外层 ResizeTarget/SetFullscreenState 已持有本代理
                // m_mutex 并在真实 DXGI 调用中派发窗口消息；此时重入不可二次加锁，直接快照。
                if (g_state_call_lock_owner == static_cast<const void *>(this))
                {
                    if (!m_torn_down.load(std::memory_order_acquire))
                        sc = m_real_sc;
                    game_desc_snap = m_game_desc1;
                }
                else
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (!m_torn_down.load(std::memory_order_acquire))
                        sc = m_real_sc;
                    game_desc_snap = m_game_desc1;
                }
                // 2026-12-27（FrameLatency 所有权守卫）：锁外调用 DXGI，并屏蔽游戏建链未请求的 0x40 位。
                if (!sc || FAILED(sc->GetDesc1(desc)))
                    return E_FAIL;
                desc->Format = game_desc_snap.Format;
                desc->BufferCount = game_desc_snap.BufferCount;
                desc->Flags = sanitize_exposed_swapchain_flags(desc->Flags, m_game_requested_waitable);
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
                // 2026-12-27（FrameLatency 所有权守卫）：游戏未请求 WAITABLE_OBJECT(0x40) 时拒绝透传，
                // 防止外部调用覆写 Streamline / FG 底层 pacer 内部队列深度；先无锁快判，省去无谓锁与 ComPtr 引用计数开销。
                if (!m_game_requested_waitable)
                {
                    log_frame_latency_blocked_once(m_fl_set_logged, "set", max_latency);
                    return DXGI_ERROR_INVALID_CALL;
                }
                ComPtr<IDXGISwapChain4> sc;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (!m_torn_down.load(std::memory_order_acquire))
                        sc = m_real_sc;
                }
                switch (decide_frame_latency_action(m_game_requested_waitable, sc != nullptr))
                {
                    case FrameLatencyAction::DenyInvalidCall:
                        log_frame_latency_blocked_once(m_fl_set_logged, "set", max_latency);
                        return DXGI_ERROR_INVALID_CALL;
                    case FrameLatencyAction::MissingChain:
                        return E_FAIL;
                    case FrameLatencyAction::ForwardReal:
                        return sc->SetMaximumFrameLatency(max_latency);
                }
                return E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *max_latency) override
            {
                // 2026-12-27（FrameLatency 所有权守卫）：未请求 0x40 时绝不解引用 max_latency 或触碰真实交换链。
                if (!m_game_requested_waitable)
                {
                    log_frame_latency_blocked_once(m_fl_get_logged, "get", 0u);
                    return DXGI_ERROR_INVALID_CALL;
                }
                ComPtr<IDXGISwapChain4> sc;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (!m_torn_down.load(std::memory_order_acquire))
                        sc = m_real_sc;
                }
                switch (decide_frame_latency_action(m_game_requested_waitable, sc != nullptr))
                {
                    case FrameLatencyAction::DenyInvalidCall:
                        log_frame_latency_blocked_once(m_fl_get_logged, "get", 0u);
                        return DXGI_ERROR_INVALID_CALL;
                    case FrameLatencyAction::MissingChain:
                        return E_FAIL;
                    case FrameLatencyAction::ForwardReal:
                        return sc->GetMaximumFrameLatency(max_latency);
                }
                return E_FAIL;
            }
            HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override
            {
                // 2026-12-27（FrameLatency 所有权守卫）：未请求 0x40 时返回 nullptr，不向调用方泄漏等待句柄。
                if (!m_game_requested_waitable)
                {
                    log_frame_latency_blocked_once(m_fl_waitable_logged, "waitable", 0u);
                    return nullptr;
                }
                ComPtr<IDXGISwapChain4> sc;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (!m_torn_down.load(std::memory_order_acquire))
                        sc = m_real_sc;
                }
                switch (decide_frame_latency_action(m_game_requested_waitable, sc != nullptr))
                {
                    case FrameLatencyAction::DenyInvalidCall:
                        log_frame_latency_blocked_once(m_fl_waitable_logged, "waitable", 0u);
                        return nullptr;
                    case FrameLatencyAction::MissingChain:
                        return nullptr;
                    case FrameLatencyAction::ForwardReal:
                        return sc->GetFrameLatencyWaitableObject();
                }
                return nullptr;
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
                if (g_state_call_lock_owner == static_cast<const void *>(this))
                {
                    if (!m_real_sc)
                        return E_FAIL;
                    const HRESULT reentrant_hr = m_real_sc->SetColorSpace1(color_space);
                    if (SUCCEEDED(reentrant_hr))
                    {
                        m_has_game_color_space = true;
                        m_game_color_space = color_space;
                        m_hdr10.store(is_hdr10_pq_color_space(color_space), std::memory_order_release);
                    }
                    return reentrant_hr;
                }
                const bool sl = m_streamline_mode;
                if (sl && m_cb.streamline.on_suspend_pre != nullptr)
                    m_cb.streamline.on_suspend_pre(m_cb.streamline.user, this, "set_color_space1");
                HRESULT hr = E_FAIL;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_torn_down.load(std::memory_order_acquire) ||
                        g_exiting.load(std::memory_order_acquire))
                    {
                        hr = E_FAIL;
                    }
                    else if (m_real_sc)
                    {
                        drain_present_thread_locked();
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                        wait_fg_presents_locked();
#endif
                        if (m_streamline_mode)
                            (void)wait_idle_locked();
                        {
                            StateCallLockOwnerScope state_call_owner(this);
                            hr = m_real_sc->SetColorSpace1(color_space);
                        }
                        if (SUCCEEDED(hr))
                        {
                            // 2026-12-27（DLSS-G Phase 0）：缓存游戏最后一次成功设置的色彩空间，供 ResizeBuffers 后自动重施。
                            m_has_game_color_space = true;
                            m_game_color_space = color_space;
                            const bool hdr10 = is_hdr10_pq_color_space(color_space);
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
                            if (m_fg_sc_active || m_fg_direct_dispatch)
                            {
                                // 2026-12-24（Perf #5）：HDR 切换可能销毁/重建 FG 上下文，先排空异步 Present 队列。
                                drain_present_thread_locked();
                                wait_fg_presents_locked();
                                if (m_fg_ctx != nullptr && m_fg_ctx_hdr10 != hdr10)
                                    destroy_fg_context_locked();
                                m_fg_ctx_failed = false;
                                m_fg_active.store(true, std::memory_order_release);
                                refresh_fg_sep_ui_ready_locked();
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
                if (g_state_call_lock_owner == static_cast<const void *>(this))
                    return m_real_sc ? m_real_sc->SetHDRMetaData(type, size, metadata) : E_FAIL;
                const bool sl = m_streamline_mode;
                if (sl && m_cb.streamline.on_suspend_pre != nullptr)
                    m_cb.streamline.on_suspend_pre(m_cb.streamline.user, this, "set_hdr_metadata");
                HRESULT hr = E_FAIL;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_torn_down.load(std::memory_order_acquire) ||
                        g_exiting.load(std::memory_order_acquire))
                    {
                        hr = E_FAIL;
                    }
                    else if (m_real_sc)
                    {
                        drain_present_thread_locked();
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                        wait_fg_presents_locked();
#endif
                        if (m_streamline_mode)
                            (void)wait_idle_locked();
                        StateCallLockOwnerScope state_call_owner(this);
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
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_torn_down.load(std::memory_order_acquire) ||
                    !m_streamline_mode || !m_fence12_d12)
                    return false;
                const UINT64 val = m_fence12_d12->GetCompletedValue();
                if (is_device_removed_fence_value(val))
                    return false;
                out = val;
                return true;
            }

            void detach_for_process_exit() noexcept
            {
                detach_com_on_process_exit();
            }

            void begin_reshade_sc_capture() noexcept
            {
                m_captured_reshade_sc = nullptr;
                m_capturing_reshade_sc.store(true, std::memory_order_release);
            }

            IDXGISwapChain1 *end_reshade_sc_capture() noexcept
            {
                m_capturing_reshade_sc.store(false, std::memory_order_release);
                IDXGISwapChain1 *out = m_captured_reshade_sc;
                m_captured_reshade_sc = nullptr;
                return out;
            }

            // 2026-12-24（Perf #25）：从真实交换链父工厂读取 IDXGIFactory2::CreateSwapChainForHwnd（槽 15），
            // 仅当地址确在 dxgi.dll 内时返回，避免误 Detour 第三方包装层。
            OrigCreateSwapChainForHwndFn query_raw_dxgi_create_sc_for_hwnd() const noexcept
            {
                if (!m_real_sc)
                    return nullptr;
                ComPtr<IDXGIFactory2> raw_factory;
                if (FAILED(m_real_sc->GetParent(IID_PPV_ARGS(&raw_factory))) || !raw_factory)
                    return nullptr;
                void **vtbl = *reinterpret_cast<void ***>(raw_factory.Get());
                if (vtbl == nullptr || vtbl[15] == nullptr)
                    return nullptr;
                void *const fn_ptr = vtbl[15];
                HMODULE dxgi_mod = GetModuleHandleW(L"dxgi.dll");
                HMODULE fn_mod = nullptr;
                if (dxgi_mod == nullptr ||
                    !GetModuleHandleExW(
                        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                        reinterpret_cast<LPCWSTR>(fn_ptr), &fn_mod) ||
                    fn_mod != dxgi_mod)
                {
                    return nullptr;
                }
                return reinterpret_cast<OrigCreateSwapChainForHwndFn>(fn_ptr);
            }

            bool is_hdr_post_capture_watching() const noexcept
            {
                return m_hdr_post_capture_watch.load(std::memory_order_relaxed);
            }

            // 2026-12-25（FFX 帧生成独立 UI 通道名牌）：刷新无锁就绪快标志（所有相关状态变化点调用）。
            void refresh_fg_sep_ui_ready_locked() noexcept
            {
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                const bool hdr10 = m_hdr10.load(std::memory_order_acquire);
                const bool ready =
                    m_ffx_fg_mode &&
                    m_cb.enable_separate_ui &&
                    m_cb.composite_nameplate_to_ui != nullptr &&
                    m_fg_active.load(std::memory_order_acquire) &&
                    !m_fg_ctx_failed &&
                    m_fg_ctx != nullptr &&
                    (hdr10 ? m_ui_ring_ready : m_sdr_ui_ring_ready);
                m_fg_sep_ui_ready_fast.store(ready, std::memory_order_release);
#else
                m_fg_sep_ui_ready_fast.store(false, std::memory_order_release);
#endif
            }

            // 2026-12-25（FFX 帧生成独立 UI 通道名牌）：无锁查询独立 UI 通道是否就绪。
            bool is_fg_separate_ui_ready() const noexcept
            {
                return !m_torn_down.load(std::memory_order_acquire) &&
                       m_fg_sep_ui_ready_fast.load(std::memory_order_acquire) &&
                       (!m_hdr10.load(std::memory_order_acquire) ||
                        m_hdr_overlay_hold_frames.load(std::memory_order_acquire) == 0u);
            }

            bool is_ffx_fg_ready() const noexcept
            {
                return !m_torn_down.load(std::memory_order_acquire) && m_ffx_fg_mode;
            }

            bool switch_fg_version_live(const char *version_name) noexcept
            {
                if (version_name == nullptr || version_name[0] == '\0')
                    return false;
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                if (m_torn_down.load(std::memory_order_acquire) || !m_ffx_fg_mode)
                    return false;
                try
                {
                    // 2026-12-26（修复按 Insert / 点应用重入 m_mutex 触发 ucrtbase 0xC0000409）：
                    // render_osd 在 present_locked 持 m_mutex 期间回调，此处绝不可再锁 m_mutex；
                    // 仅用独立叶锁 m_fg_ver_mutex 登记待切版本，交由下帧 present_locked 安全排空重建。
                    std::lock_guard<std::mutex> vlock(m_fg_ver_mutex);
                    if (m_fg_active_version == version_name && !m_fg_version_switch_pending.load(std::memory_order_relaxed))
                        return true;
                    m_fg_pending_version = version_name;
                    m_fg_version_switch_pending.store(true, std::memory_order_release);
                    return true;
                }
                catch (...)
                {
                    return false;
                }
#else
                return false;
#endif
            }

            std::string active_fg_version_copy() noexcept
            {
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                try
                {
                    std::lock_guard<std::mutex> vlock(m_fg_ver_mutex);
                    return m_fg_active_version;
                }
                catch (...)
                {
                    return {};
                }
#else
                return {};
#endif
            }

            bool is_streamline_ready() const noexcept
            {
                return !m_torn_down.load(std::memory_order_acquire) &&
                       m_streamline_mode && m_streamline_ready;
            }

            std::uint32_t fg_presented_mult() const noexcept
            {
                if (!m_fg_active.load(std::memory_order_acquire) ||
                    !m_fg_presenting_gen.load(std::memory_order_acquire))
                    return 1u;
                // 2026-12-25（OptiScaler FG 接管真实活性检测）：
                // OptiScaler 接管 FGInput=FSRFG 且未勾选 Active 时，ffxConfigure 仍返回 OK，
                // 但不会触发 fg_dispatch_callback（frame_id 连续不推进）；
                // 仅当最近 4 帧内实际触发过成功回调且 numGeneratedFrames > 0 时才按 1+numGeneratedFrames 计倍。
                const UINT64 cur_fid = m_fg_submitted_frame_id.load(std::memory_order_acquire);
                const UINT64 cb_fid = m_fg_last_ok_cb_frame_id.load(std::memory_order_acquire);
                const std::uint32_t num_gen = m_fg_last_ok_cb_num_gen.load(std::memory_order_acquire);
                if (cb_fid == 0u || num_gen == 0u || cur_fid < cb_fid || (cur_fid - cb_fid) > 4u)
                    return 1u;
                return 1u + std::min<std::uint32_t>(num_gen, 7u);
            }

            bool is_fg_presenting_gen() const noexcept
            {
                return fg_presented_mult() > 1u;
            }

            // 2026-12-25（FFX 帧生成独立 UI 通道名牌）：暂存名牌 token，覆盖旧 token 时自动丢弃。
            void stage_fg_nameplate_token(std::uint32_t tok) noexcept
            {
                const std::uint32_t old =
                    m_staged_nameplate_token.exchange(tok, std::memory_order_acq_rel);
                if (old != 0 && m_cb.discard_nameplate_token != nullptr)
                    m_cb.discard_nameplate_token(old);
            }

            // 2026-12-25（FFX 帧生成独立 UI 通道名牌）：离开独立 UI 绘制点时兜底丢弃未消费的暂存 token。
            void discard_staged_nameplate_token() noexcept
            {
                const std::uint32_t old =
                    m_staged_nameplate_token.exchange(0, std::memory_order_acq_rel);
                if (old != 0 && m_cb.discard_nameplate_token != nullptr)
                    m_cb.discard_nameplate_token(old);
            }

            void on_real_d11_om_set_render_targets(
                UINT count, ID3D11RenderTargetView *const *rtvs) noexcept
            {
                if (!m_hdr_post_capture_watch.load(std::memory_order_acquire))
                    return;
                if (count == 0 || rtvs == nullptr || rtvs[0] == nullptr || !m_bb_d11)
                    return;
                // 跳过游戏自身 RTV（例如 ReShade state_block 还原游戏状态时重新绑定 m_cached_bb_rtv）；
                // 仅当 ReShade 绑定自有 RTV 绘制 Home 菜单或 .fx 特效到 m_bb_d11 时触发回退。
                if (rtvs[0] == m_cached_bb_rtv)
                    return;
                ID3D11Resource *res = nullptr;
                rtvs[0]->GetResource(&res);
                const bool is_bb = (res == m_bb_d11.Get());
                if (res != nullptr)
                    res->Release();
                if (is_bb)
                {
                    m_hdr_post_capture_bb_dirty.store(true, std::memory_order_release);
                    m_hdr_post_capture_watch.store(false, std::memory_order_relaxed);
                }
            }

        private:
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
            // 2026-12-20（Phase 2A）：优先借用进程内已加载的 FG DLL（兼容 OptiScaler Hook），
            // 否则按桥目录/AMD/OptiScaler/系统路径 LoadLibraryW。
            bool load_fg_runtime_locked()
            {
                if (m_fg_api.module != nullptr && m_fg_api.create != nullptr)
                    return true;
                // 2026-12-25（参考 dlssg-to-fsr3）：加载 FG 运行时前挂接 AMD 驱动 FSR4 FG 升级代理，
                // 使 amd_fidelityfx_loader_dx12.dll 在非白名单游戏中也能启用驱动内置 FSR4 FG 模型。
                amd_ffx_driver_upgrade::initialize(m_d12_dev.Get(), m_cb.log);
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
                // 2026-12-25（OSD FFX FG SDK 来源选择）：显式路径优先，其次当前启用的 OptiScaler 目录与 payload/AMD。
                if (!m_cb.fg_dll_path.empty())
                    candidates.emplace_back(m_cb.fg_dll_path);
                if (HMODULE opti_mod = GetModuleHandleW(L"OptiScaler.dll"))
                {
                    wchar_t opti_buf[MAX_PATH] {};
                    const DWORD olen = GetModuleFileNameW(opti_mod, opti_buf, MAX_PATH);
                    if (olen > 0 && olen < MAX_PATH)
                    {
                        const std::filesystem::path opti_dir = std::filesystem::path(opti_buf).parent_path();
                        candidates.push_back(opti_dir / L"OptiScaler" / L"amd_fidelityfx_framegeneration_dx12.dll");
                        candidates.push_back(opti_dir / L"amd_fidelityfx_framegeneration_dx12.dll");
                    }
                }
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
                if ((!m_fg_sc_active && !m_fg_direct_dispatch) || !m_d12_dev || !m_fg_api.create || !m_fg_api.configure ||
                    width == 0 || height == 0)
                    return false;
                destroy_fg_context_locked();

                // 枚举并记录可用的 FG 版本（如 4.0.2 / 3.1.6），若指定了 m_fg_target_version 则匹配其 versionId。
                bool has_override_ver = false;
                std::uint64_t override_ver_id = 0;
                std::string matched_ver_name;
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
                        if (m_fg_api.query(nullptr, &q.header) == FFX_API_RETURN_OK)
                        {
                            std::string list;
                            for (std::uint64_t i = 0; i < count; ++i)
                            {
                                const char *nm = (names[static_cast<std::size_t>(i)] != nullptr)
                                    ? names[static_cast<std::size_t>(i)]
                                    : "";
                                if (i > 0)
                                    list += ",";
                                list += (nm[0] != '\0') ? nm : "?";
                                if (i == 0 && nm[0] != '\0' && matched_ver_name.empty())
                                    matched_ver_name = nm;
                                if (!m_fg_target_version.empty() && nm[0] != '\0' &&
                                    m_fg_target_version == nm)
                                {
                                    has_override_ver = true;
                                    override_ver_id = ids[static_cast<std::size_t>(i)];
                                    matched_ver_name = nm;
                                }
                            }
                            if (m_cb.log)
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

                ffxOverrideVersion fg_override {};
                fg_override.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
                fg_override.header.pNext = &fg_ver.header;
                fg_override.versionId = override_ver_id;

                ffxCreateContextDescFrameGeneration fg_desc {};
                fg_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
                fg_desc.header.pNext = has_override_ver ? &fg_override.header : &fg_ver.header;
                fg_desc.displaySize = { width, height };
                fg_desc.maxRenderSize = { width, height };
                fg_desc.backBufferFormat = ffxApiGetSurfaceFormatDX12(real_fmt);
                // 2026-12-23（Phase 2B 恢复）：HUDLess 纹理格式与交换链 backBufferFormat 完全一致，
                // 无需额外 B8G8R8A8->R8G8B8A8 格式重映射。
                m_fg_hudless_expected_fmt = real_fmt;
                // 2026-12-24（Perf #4，对齐 7645280）：官方交换链路径开启异步计算支持；
                // 2026-12-25（方案 2）：直派发模式直接记录在 m_present_queue 命令列表上，关闭异步计算标志。
                fg_desc.flags = (m_fg_direct_dispatch ? 0u : FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT) |
                                FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED |
                                (hdr10 ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0u);

                bool seh_fault = false;
                const ffxReturnCode_t rc = seh_ffx_create_context(
                    m_fg_api.create, &m_fg_ctx, &fg_desc.header, &seh_fault);
                if (rc != FFX_API_RETURN_OK || m_fg_ctx == nullptr)
                {
                    m_fg_ctx = nullptr;
                    m_fg_presenting_gen.store(false, std::memory_order_release);
                    m_fg_active.store(false, std::memory_order_release);
                    refresh_fg_sep_ui_ready_locked();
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
                m_fg_presenting_gen.store(false, std::memory_order_release);
                m_fg_submitted_frame_id.store(0u, std::memory_order_release);
                m_fg_last_ok_cb_frame_id.store(0u, std::memory_order_release);
                m_fg_last_ok_cb_num_gen.store(0u, std::memory_order_release);
                m_fg_last_dispatched_frame_id.store(0, std::memory_order_release);
                {
                    std::lock_guard<std::mutex> vlock(m_fg_ver_mutex);
                    m_fg_active_version = matched_ver_name;
                }
                m_fg_active.store(true, std::memory_order_release);
                refresh_fg_sep_ui_ready_locked();
                if (m_cb.log)
                {
                    m_cb.log("d3d12_proxy_fg context_ready=1 size=" +
                             std::to_string(width) + "x" + std::to_string(height) +
                             " fmt=" + std::to_string(static_cast<unsigned>(real_fmt)) +
                             " hdr10=" + std::to_string(hdr10 ? 1 : 0) +
                             " async=" + std::to_string(m_fg_direct_dispatch ? 0 : 1) +
                             " direct=" + std::to_string(m_fg_direct_dispatch ? 1 : 0) +
                             " ver=" + (matched_ver_name.empty() ? "?" : matched_ver_name));
                }
                return true;
            }

            // 2026-12-24（Fix #10A，窗口化↔无边框切换崩溃修复）：排空 FFX 内部呈现与插帧线程的全部在途帧，
            // 避免 ResizeBuffers / 模式切换 / 销毁期间提前释放 m_ui_d12 或后缓冲触发 amdxc64 0xC0000409。
            void wait_fg_presents_locked()
            {
                if (!m_fg_sc_active || m_fg_sc_ctx == nullptr || m_fg_api.dispatch == nullptr)
                    return;
                ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait_desc {};
                wait_desc.header.type =
                    FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
                (void)m_fg_api.dispatch(&m_fg_sc_ctx, &wait_desc.header);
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
                wait_fg_presents_locked();
                if (m_fg_ctx == nullptr)
                {
                    unregister_fg_ui_locked();
                    m_fg_configured_enabled = false;
                    m_fg_presenting_gen.store(false, std::memory_order_release);
                    m_fg_last_dispatched_frame_id.store(0, std::memory_order_release);
                    return;
                }
                // 2026-12-24（Fix #10A）：按 AMD SDK 关停顺序，先等在途呈现排空，再 Configure(enabled=false)
                // 停用插帧，再注销 UI 资源并再次排空 FFX 呈现与 m_present_queue GPU，最后销毁 FG 上下文。
                if (m_fg_configured_enabled && m_fg_api.configure != nullptr && (m_real_sc || m_fg_direct_dispatch))
                {
                    ffxConfigureDescFrameGeneration cfg {};
                    cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
                    cfg.swapChain = m_fg_direct_dispatch ? nullptr : m_real_sc.Get();
                    cfg.presentCallback = nullptr;
                    cfg.frameGenerationCallback = nullptr;
                    cfg.frameGenerationCallbackUserContext = nullptr;
                    cfg.frameGenerationEnabled = false;
                    cfg.flags = m_fg_direct_dispatch
                        ? FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY
                        : 0u;
                    cfg.HUDLessColor = FfxApiResource {};
                    cfg.frameID = ++m_fg_frame_id;
                    (void)m_fg_api.configure(&m_fg_ctx, &cfg.header);
                }
                m_fg_interp_out.Reset();
                m_fg_interp_out_w = 0;
                m_fg_interp_out_h = 0;
                m_fg_interp_out_fmt = DXGI_FORMAT_UNKNOWN;
                m_direct_pacing_prev_qpc = 0;
                unregister_fg_ui_locked();
                wait_fg_presents_locked();
                (void)flush_present_queue_gpu_idle_locked();
                m_fg_configured_enabled = false;
                m_fg_presenting_gen.store(false, std::memory_order_release);
                m_fg_submitted_frame_id.store(0u, std::memory_order_release);
                m_fg_last_ok_cb_frame_id.store(0u, std::memory_order_release);
                m_fg_last_ok_cb_num_gen.store(0u, std::memory_order_release);
                m_fg_last_dispatched_frame_id.store(0, std::memory_order_release);
                if (m_fg_api.destroy != nullptr)
                    (void)m_fg_api.destroy(&m_fg_ctx, nullptr);
                m_fg_ctx = nullptr;
                refresh_fg_sep_ui_ready_locked();
            }

            void destroy_fg_swapchain_context_locked()
            {
                if (m_fg_sc_ctx != nullptr && m_fg_api.destroy != nullptr)
                    (void)m_fg_api.destroy(&m_fg_sc_ctx, nullptr);
                m_fg_sc_ctx = nullptr;
                m_fg_sc_active = false;
                refresh_fg_sep_ui_ready_locked();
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
                params->minMaxLuminance[0] = 0.0001f;
                params->minMaxLuminance[1] = hdr10 ? 1000.0f : 1.0f;
                params->reset = self->m_last_fg_reset.load(std::memory_order_acquire);
                const ffxReturnCode_t rc = self->m_fg_api.dispatch(&self->m_fg_ctx, &params->header);
                if (rc != FFX_API_RETURN_OK)
                {
                    self->m_fg_presenting_gen.store(false, std::memory_order_release);
                    self->m_fg_last_ok_cb_num_gen.store(0u, std::memory_order_release);
                }
                else
                {
                    self->m_fg_last_ok_cb_num_gen.store(
                        static_cast<std::uint32_t>(params->numGeneratedFrames),
                        std::memory_order_release);
                    if (params->numGeneratedFrames > 0)
                        self->m_fg_last_ok_cb_frame_id.store(params->frameID, std::memory_order_release);
                }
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

            // 2026-12-24（Perf #5）：FFX FG 异步呈现线程主循环。串行化全部 D3D12 Present 工作，
            // 不接触 m_mutex，避免主线程渲染被 Present/Dxgkrnl 阻塞。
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

                    execute_ffx_fg_present_job(job);

                    // 锁外 notify；若队列已有下一帧则直接接续执行，避免多余睡眠唤醒往返。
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
                        execute_ffx_fg_present_job(job);
                    }
                    if (m_worker_stop.load(std::memory_order_acquire))
                        return;
                }
            }

            // 2026-12-24（Perf #5）：排空已入队的异步 Present 任务，供 Resize/状态变更/等待空闲/销毁使用。
            // 调用方必须已持 m_mutex（与 Present 入队路径串行化）。
            void drain_present_thread_locked()
            {
                if (!m_async_present_active)
                    return;
                std::unique_lock<std::mutex> qlock(m_queue_mutex);
                m_space_cv.wait(qlock, [this]() {
                    return (m_present_jobs.empty() && !m_worker_busy) ||
                           m_worker_stop.load(std::memory_order_acquire) ||
                           g_exiting.load(std::memory_order_acquire);
                });
            }

            // 2026-12-24（Perf #5）：先置停机标志唤醒线程并回收句柄，再清理未执行任务，
            // 避免进程退出期 g_exiting 已置位时 worker 直接返回导致 drain 永久死锁。
            // 调用方必须已持 m_mutex。
            void stop_present_thread_locked()
            {
                if (!m_async_present_active && m_worker_thread == nullptr)
                {
                    std::lock_guard<std::mutex> qlock(m_queue_mutex);
                    m_present_jobs.clear();
                    return;
                }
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
                    if (WaitForSingleObject(h, 2000) == WAIT_TIMEOUT)
                    {
                        // 2026-12-27（稳定性硬化）：仅在停机等待超时时由 CPU 侧推进围栏至解卡哨兵，
                        // 同步钳制本地围栏计数器防止后续 wait_idle_locked() 发出更低值的非单调 Signal。
                        if (m_fence12_d11 &&
                            is_fence_wait_needed(m_fence12_d11->GetCompletedValue(),
                                                 k_shutdown_fence_sentinel))
                        {
                            if (SUCCEEDED(m_fence12_d11->Signal(k_shutdown_fence_sentinel)) &&
                                m_d11_fence_val < k_shutdown_fence_sentinel)
                            {
                                m_d11_fence_val = k_shutdown_fence_sentinel;
                            }
                        }
                        if (m_fence12_d12 &&
                            is_fence_wait_needed(m_fence12_d12->GetCompletedValue(),
                                                 k_shutdown_fence_sentinel))
                        {
                            if (SUCCEEDED(m_fence12_d12->Signal(k_shutdown_fence_sentinel)) &&
                                m_d12_fence_val < k_shutdown_fence_sentinel)
                            {
                                m_d12_fence_val = k_shutdown_fence_sentinel;
                            }
                        }
                        if (m_stop_event != nullptr)
                            SetEvent(m_stop_event);
                        if (m_cb.log)
                            m_cb.log("d3d12_proxy stop_present_thread timeout_sentinel_signaled=1");
                        (void)WaitForSingleObject(h, 500);
                    }
                    CloseHandle(h);
                }
                m_async_present_active = false;
                {
                    std::lock_guard<std::mutex> qlock(m_queue_mutex);
                    m_present_jobs.clear();
                }
            }

            // 2026-12-24（Fix #10A）：Present 前的 job.v2 不覆盖 Present() 期间在 m_present_queue 提交的 GPU 工作；
            // 在排空异步呈现线程与 FFX 在途呈现后追加一次新围栏 Signal 并等待，确保 m_present_queue GPU 完全空闲。
            bool flush_present_queue_gpu_idle_locked()
            {
                if (!m_present_queue || !m_fence12_d12)
                    return true;
                // 2026-12-27（稳定性硬化）：设备已移除或停机哨兵已生效时立即返回 false，
                // 避免无效/非单调低值 Signal 与 2s 空等。
                const UINT64 pre_done = m_fence12_d12->GetCompletedValue();
                if (is_device_removed_fence_value(pre_done) || pre_done >= k_shutdown_fence_sentinel)
                    return false;
                const UINT64 flush_v2 = ++m_d12_fence_val;
                if (FAILED(m_present_queue->Signal(m_fence12_d12.Get(), flush_v2)))
                    return false;
                const UINT64 post_done = m_fence12_d12->GetCompletedValue();
                if (is_device_removed_fence_value(post_done))
                    return false;
                if (is_fence_wait_needed(post_done, flush_v2))
                {
                    if (m_idle_event == nullptr ||
                        FAILED(m_fence12_d12->SetEventOnCompletion(flush_v2, m_idle_event)) ||
                        WaitForSingleObject(m_idle_event, 2000) != WAIT_OBJECT_0)
                        return false;
                }
                return true;
            }

            bool wait_idle_locked()
            {
                drain_present_thread_locked();
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                wait_fg_presents_locked();
#endif
                m_pending_bb_wait_v2.store(0, std::memory_order_release);
                for (std::atomic<UINT64> &sv : m_hudless_slot_v2)
                    sv.store(0, std::memory_order_release);
                if (m_d11_ctx)
                    m_d11_ctx->Flush();
                if (!m_present_queue || !m_fence12_d11 || !m_fence12_d12)
                    return true;
                const UINT64 d11_done = m_fence12_d11->GetCompletedValue();
                if (is_device_removed_fence_value(d11_done) || d11_done >= k_shutdown_fence_sentinel)
                    return false;
                if (is_fence_wait_needed(d11_done, m_d11_fence_val))
                {
                    if (m_idle_event == nullptr ||
                        FAILED(m_fence12_d11->SetEventOnCompletion(m_d11_fence_val, m_idle_event)) ||
                        WaitForSingleObject(m_idle_event, 2000) != WAIT_OBJECT_0)
                        return false;
                }
                return flush_present_queue_gpu_idle_locked();
            }

            void release_backbuffers_locked()
            {
                discard_staged_nameplate_token();
                end_sdr_ui_redirect_locked(m_d11_ctx.Get());
                {
                    std::lock_guard<std::mutex> fg_lock(m_fg_stage_mutex);
                    m_staged_fg = {};
                }
                m_pending_bb_wait_v2.store(0, std::memory_order_release);
                m_midframe_seen_this_frame.store(false, std::memory_order_release);
                m_hudless_enabled.store(false, std::memory_order_release);
                m_hudless_armed.store(false, std::memory_order_release);
                m_hdr_post_capture_watch.store(false, std::memory_order_release);
                m_hdr_post_capture_bb_dirty.store(false, std::memory_order_release);
                m_hdr_overlay_fallback_logged.store(false, std::memory_order_relaxed);
                m_hdr_overlay_hold_frames.store(0u, std::memory_order_release);
                m_bb_rtv_bound.store(false, std::memory_order_release);
                m_cached_bb_rtv = nullptr;
                clear_hdr_mrt_caches();
                m_non_bb_rtv_cache.fill(nullptr);
                m_non_bb_rtv_cursor = 0;
                m_non_bb_cache_clear_req.store(false, std::memory_order_release);
                m_hudless_cursor = 0;
                for (std::atomic<UINT64> &sv : m_hudless_slot_v2)
                    sv.store(0, std::memory_order_release);
                m_ui_ring_ready = false;
                m_sdr_ui_ring_ready = false;
                m_ui_ring_format = DXGI_FORMAT_UNKNOWN;
                m_sdr_ui_orig_bs.Reset();
                m_sdr_ui_orig_need_shadow = false;
                m_sdr_ui_shadow_bound = false;
                m_sdr_ui_bb_bound = false;
                for (std::size_t i = 0; i < k_hudless_ring; ++i)
                {
                    m_hudless_rtv[i].Reset();
                    m_hudless_d12[i].Reset();
                    m_hudless_d11[i].Reset();
                    m_ui_rtv[i].Reset();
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
                m_fg_interp_out.Reset();
                m_fg_interp_out_w = 0;
                m_fg_interp_out_h = 0;
                m_fg_interp_out_fmt = DXGI_FORMAT_UNKNOWN;
                m_direct_pacing_prev_qpc = 0;
#endif
                m_real_bbs.clear();
                m_bb_d12.Reset();
                ID3D11Texture2D *bb_raw = m_bb_d11.Get();
                if (bb_raw != nullptr &&
                    g_active_bb_d11.load(std::memory_order_relaxed) == bb_raw)
                    g_active_bb_d11.store(nullptr, std::memory_order_release);
                if (m_cb.on_osd_resize != nullptr)
                    m_cb.on_osd_resize();
                m_bb_d11.Reset();
                refresh_fg_sep_ui_ready_locked();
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
                // 2026-12-24（Perf #21）：SDR 独立 UI 模式按需懒建 HUD-less 环（不分配 132 MB m_hudless_*），
                // 仅 HDR10 / 非独立 UI / SDR UI 环失败时才分配 m_hudless_*。
                if ((m_fg_sc_active || m_fg_direct_dispatch) && m_cb.enable_hudless)
                {
                    const DXGI_FORMAT real_fmt = sanitize_swapchain_format(game_fmt);
                    const bool sdr_rgba8_bb =
                        (game_fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                         game_fmt == DXGI_FORMAT_R8G8B8A8_UNORM);
                    const bool allow_sep_ui = m_cb.enable_separate_ui && !m_fg_direct_dispatch;
                    const bool prefer_sdr_ui_only = allow_sep_ui && sdr_rgba8_bb;
                    bool ready = false;
                    if (prefer_sdr_ui_only)
                    {
                        ready = ensure_sdr_ui_ring_locked(width, height, game_fmt);
                        if (!ready)
                            ready = ensure_hudless_ring_locked(width, height, real_fmt);
                    }
                    else
                    {
                        ready = ensure_hudless_ring_locked(width, height, real_fmt);
                        if (ready && allow_sep_ui && !sdr_rgba8_bb)
                            (void)ensure_hdr_ui_ring_locked(width, height);
                    }
                    if (ready)
                    {
                        m_hudless_cursor = 0;
                        m_hudless_miss_frames = 0;
                        m_hudless_miss_logged = false;
                        m_hudless_diag_bb_seen = 0;
                        m_hudless_diag_vp_reject = 0;
                        m_hudless_diag_blend_reject = 0;
                        m_hudless_cap_logs = 0;
                        m_non_bb_cache_clear_req.store(true, std::memory_order_release);
                        m_hudless_enabled.store(true, std::memory_order_release);
                        if (m_cb.log)
                        {
                            m_cb.log("d3d12_proxy_hudless ready=1 slots=" +
                                     std::to_string(k_hudless_ring) +
                                     " ui_sep_hdr=" + std::to_string(m_ui_ring_ready ? 1 : 0) +
                                     " ui_sep_sdr=" + std::to_string(m_sdr_ui_ring_ready ? 1 : 0) +
                                     " hudless_alloc=" + std::to_string(m_hudless_d11[0] ? 1 : 0) +
                                     " size=" + std::to_string(width) + "x" +
                                     std::to_string(height) +
                                     " fmt=" +
                                     std::to_string(static_cast<unsigned>(real_fmt)));
                        }
                    }
                    else
                    {
                        for (std::size_t i = 0; i < k_hudless_ring; ++i)
                        {
                            m_hudless_rtv[i].Reset();
                            m_hudless_d12[i].Reset();
                            m_hudless_d11[i].Reset();
                            m_ui_rtv[i].Reset();
                            m_ui_d12[i].Reset();
                            m_ui_d11[i].Reset();
                        }
                        m_ui_ring_ready = false;
                        m_sdr_ui_ring_ready = false;
                        m_hudless_enabled.store(false, std::memory_order_release);
                        refresh_fg_sep_ui_ready_locked();
                    }
                }
#endif

                refresh_fg_sep_ui_ready_locked();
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

            // 2026-12-25（方案 2，NO_SWAPCHAIN_CONTEXT_NOTIFY 直派发帧生成）：
            // 为直接派发 ffxDispatch(FRAMEGENERATION) 分配带 ALLOW_UNORDERED_ACCESS 的插帧输出纹理。
            bool ensure_fg_interp_output_locked(UINT width, UINT height, DXGI_FORMAT fmt)
            {
                if (!m_d12_dev || width == 0 || height == 0 || fmt == DXGI_FORMAT_UNKNOWN)
                    return false;
                if (m_fg_interp_out && m_fg_interp_out_w == width &&
                    m_fg_interp_out_h == height && m_fg_interp_out_fmt == fmt)
                    return true;
                m_fg_interp_out.Reset();
                m_fg_interp_out_w = 0;
                m_fg_interp_out_h = 0;
                m_fg_interp_out_fmt = DXGI_FORMAT_UNKNOWN;

                D3D12_HEAP_PROPERTIES hp {};
                hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC rd {};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                rd.Width = width;
                rd.Height = height;
                rd.DepthOrArraySize = 1;
                rd.MipLevels = 1;
                rd.Format = fmt;
                rd.SampleDesc.Count = 1;
                rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                if (FAILED(m_d12_dev->CreateCommittedResource(
                        &hp, D3D12_HEAP_FLAG_NONE, &rd,
                        D3D12_RESOURCE_STATE_COMMON, nullptr,
                        IID_PPV_ARGS(&m_fg_interp_out))) ||
                    !m_fg_interp_out)
                {
                    m_fg_interp_out.Reset();
                    return false;
                }
                m_fg_interp_out_w = width;
                m_fg_interp_out_h = height;
                m_fg_interp_out_fmt = fmt;
                return true;
            }

            bool ensure_direct_real_cmd_locked(CmdSlot &slot)
            {
                if (slot.direct_real_allocator && slot.direct_real_list)
                    return true;
                if (!m_d12_dev)
                    return false;
                if (FAILED(m_d12_dev->CreateCommandAllocator(
                        D3D12_COMMAND_LIST_TYPE_DIRECT,
                        IID_PPV_ARGS(&slot.direct_real_allocator))) ||
                    !slot.direct_real_allocator)
                {
                    slot.direct_real_allocator.Reset();
                    return false;
                }
                if (FAILED(m_d12_dev->CreateCommandList(
                        0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                        slot.direct_real_allocator.Get(), nullptr,
                        IID_PPV_ARGS(&slot.direct_real_list))) ||
                    !slot.direct_real_list)
                {
                    slot.direct_real_list.Reset();
                    slot.direct_real_allocator.Reset();
                    return false;
                }
                (void)slot.direct_real_list->Close();
                return true;
            }

            bool ensure_direct_local_real_locked(CmdSlot &slot, UINT width, UINT height, DXGI_FORMAT fmt)
            {
                if (!m_d12_dev || width == 0 || height == 0 || fmt == DXGI_FORMAT_UNKNOWN)
                    return false;
                if (slot.direct_local_real && slot.direct_local_real_w == width &&
                    slot.direct_local_real_h == height && slot.direct_local_real_fmt == fmt)
                    return true;
                slot.direct_local_real.Reset();
                slot.direct_local_real_w = 0;
                slot.direct_local_real_h = 0;
                slot.direct_local_real_fmt = DXGI_FORMAT_UNKNOWN;

                D3D12_HEAP_PROPERTIES hp {};
                hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC rd {};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                rd.Width = width;
                rd.Height = height;
                rd.DepthOrArraySize = 1;
                rd.MipLevels = 1;
                rd.Format = fmt;
                rd.SampleDesc.Count = 1;
                rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                rd.Flags = D3D12_RESOURCE_FLAG_NONE;
                if (FAILED(m_d12_dev->CreateCommittedResource(
                        &hp, D3D12_HEAP_FLAG_NONE, &rd,
                        D3D12_RESOURCE_STATE_COMMON, nullptr,
                        IID_PPV_ARGS(&slot.direct_local_real))) ||
                    !slot.direct_local_real)
                {
                    slot.direct_local_real.Reset();
                    return false;
                }
                slot.direct_local_real_w = width;
                slot.direct_local_real_h = height;
                slot.direct_local_real_fmt = fmt;
                return true;
            }

            bool ensure_direct_slot_fence_locked()
            {
                if (m_direct_slot_fence)
                    return true;
                if (!m_d12_dev)
                    return false;
                if (FAILED(m_d12_dev->CreateFence(
                        0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_direct_slot_fence))) ||
                    !m_direct_slot_fence)
                {
                    m_direct_slot_fence.Reset();
                    return false;
                }
                m_direct_slot_fence_val = 0;
                return true;
            }

            // 2026-12-25（方案 2 半帧节拍）：在插帧 Present 与真实帧 Present 之间等待半帧间隔，
            // 仅运行在独立异步 Present 线程，不阻塞游戏 D3D11 渲染线程。
            void direct_pacing_wait_half_frame() noexcept
            {
                if (m_direct_pacing_qpc_freq == 0)
                {
                    LARGE_INTEGER f {};
                    if (QueryPerformanceFrequency(&f) && f.QuadPart > 0)
                        m_direct_pacing_qpc_freq = static_cast<UINT64>(f.QuadPart);
                    else
                        return;
                }
                LARGE_INTEGER now_li {};
                QueryPerformanceCounter(&now_li);
                const UINT64 now_qpc = static_cast<UINT64>(now_li.QuadPart);
                // 2026-12-26（直派发半帧节拍口径修正）：以相邻两帧插帧呈现间隔 T_gen(N)-T_gen(N-1)
                // 计算真实整帧周期（此前误用 T_gen(N)-T_real(N-1) 仅测到半帧导致节拍塌缩）。
                if (m_direct_pacing_prev_qpc != 0 && now_qpc > m_direct_pacing_prev_qpc)
                {
                    const double dt_ms =
                        static_cast<double>(now_qpc - m_direct_pacing_prev_qpc) * 1000.0 /
                        static_cast<double>(m_direct_pacing_qpc_freq);
                    if (dt_ms >= 1.5 && dt_ms <= 60.0)
                        m_direct_pacing_avg_ms = m_direct_pacing_avg_ms * 0.85 + dt_ms * 0.15;
                }
                m_direct_pacing_prev_qpc = now_qpc;

                // 背压保护：若异步呈现队列已有新帧排队，压缩等待防止反压游戏渲染线程。
                std::size_t pending_jobs = 0;
                {
                    std::lock_guard<std::mutex> qlock(m_queue_mutex);
                    pending_jobs = m_present_jobs.size();
                }
                if (pending_jobs >= 2)
                    return;

                const double scale = (pending_jobs == 1) ? 0.35 : 0.50;
                const double half_ms = std::clamp(m_direct_pacing_avg_ms * scale - 0.20, 0.0, 20.0);
                if (half_ms <= 0.1)
                    return;
                const UINT64 target_qpc = now_qpc + static_cast<UINT64>(
                    half_ms * static_cast<double>(m_direct_pacing_qpc_freq) / 1000.0);
                for (;;)
                {
                    if (m_worker_stop.load(std::memory_order_acquire) ||
                        g_exiting.load(std::memory_order_acquire))
                        break;
                    QueryPerformanceCounter(&now_li);
                    const UINT64 cur = static_cast<UINT64>(now_li.QuadPart);
                    if (cur >= target_qpc)
                        break;
                    const double rem_ms =
                        static_cast<double>(target_qpc - cur) * 1000.0 /
                        static_cast<double>(m_direct_pacing_qpc_freq);
                    if (rem_ms > 3.5)
                        Sleep(1);
                    else
                        YieldProcessor();
                }
            }

            void execute_ffx_fg_direct_dispatch_locked(
                const PresentJob &job,
                bool queue_ready,
                bool slot_ok,
                CmdSlot *active_slot,
                bool &signaled_v2)
            {
                const RetainedFgFrame &fg = job.fg;
                const bool run_fg = m_ffx_fg_mode &&
                    g_fg_runtime_enabled.load(std::memory_order_acquire) &&
                    m_fg_ctx != nullptr &&
                    m_fg_api.configure != nullptr && m_fg_api.dispatch != nullptr &&
                    fg.valid && fg.depth && fg.motion_vectors &&
                    fg.render_width > 0 && fg.render_height > 0 &&
                    fg.render_width <= m_display_w && fg.render_height <= m_display_h;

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
                // 插帧呈现不走 VSync（sync=0），避免一帧两次 VSync 锁定在半刷新率。
                UINT gen_eff_flags = eff_flags;
                if (m_allow_tearing && !fullscreen &&
                    (gen_eff_flags & (DXGI_PRESENT_TEST | DXGI_PRESENT_RESTART)) == 0)
                    gen_eff_flags |= DXGI_PRESENT_ALLOW_TEARING;

                auto do_present = [&](UINT sync, UINT pflags, bool allow_params) -> HRESULT
                {
                    DXGI_PRESENT_PARAMETERS local_params {};
                    const DXGI_PRESENT_PARAMETERS *use_params = nullptr;
                    RECT local_scroll_rect {};
                    POINT local_scroll_offset {};
                    if (allow_params && job.use_present1 && job.has_params)
                    {
                        local_params.DirtyRectsCount = static_cast<UINT>(job.dirty_rects.size());
                        local_params.pDirtyRects = job.dirty_rects.empty()
                            ? nullptr
                            : const_cast<RECT *>(job.dirty_rects.data());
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
                    HRESULT hr = (allow_params && job.use_present1 && job.has_params)
                        ? m_real_sc->Present1(sync, pflags, use_params)
                        : (job.use_present1
                            ? m_real_sc->Present1(sync, pflags, nullptr)
                            : m_real_sc->Present(sync, pflags));
                    if (hr == DXGI_ERROR_INVALID_CALL && (pflags & DXGI_PRESENT_ALLOW_TEARING) != 0 &&
                        (auto_added_tearing || !allow_params))
                    {
                        BOOL real_fs = FALSE;
                        if (SUCCEEDED(m_real_sc->GetFullscreenState(&real_fs, nullptr)))
                            m_fullscreen.store(real_fs != FALSE, std::memory_order_release);
                        pflags &= ~DXGI_PRESENT_ALLOW_TEARING;
                        hr = (allow_params && job.use_present1 && job.has_params)
                            ? m_real_sc->Present1(sync, pflags, use_params)
                            : (job.use_present1
                                ? m_real_sc->Present1(sync, pflags, nullptr)
                                : m_real_sc->Present(sync, pflags));
                    }
                    return hr;
                };

                bool presented_gen = false;
                HRESULT final_hr = S_OK;

                if (queue_ready && slot_ok && active_slot != nullptr)
                {
                    CmdSlot &slot = *active_slot;
                    // 若该槽上一轮直派发第二段命令尚未完成，先等待其独立围栏，保证 direct_real_allocator / direct_local_real 安全复用。
                    if (m_direct_slot_fence && slot.direct_slot_fence_val != 0)
                    {
                        UINT64 ddone = m_direct_slot_fence->GetCompletedValue();
                        if (is_device_removed_fence_value(ddone))
                        {
                            slot_ok = false;
                        }
                        else if (is_fence_wait_needed(ddone, slot.direct_slot_fence_val))
                        {
                            const ULONGLONG deadline = GetTickCount64() + 1000;
                            while (is_fence_wait_needed(ddone, slot.direct_slot_fence_val))
                            {
                                if (GetTickCount64() >= deadline)
                                    break;
                                if (slot.event != nullptr &&
                                    SUCCEEDED(m_direct_slot_fence->SetEventOnCompletion(
                                        slot.direct_slot_fence_val, slot.event)))
                                {
                                    (void)WaitForSingleObject(slot.event, 1000);
                                }
                                else
                                {
                                    YieldProcessor();
                                }
                                ddone = m_direct_slot_fence->GetCompletedValue();
                                if (is_device_removed_fence_value(ddone))
                                {
                                    slot_ok = false;
                                    break;
                                }
                            }
                        }
                    }
                    if (run_fg && fg.upscale_fence && fg.upscale_fence_value != 0 &&
                        fg.upscale_fence->GetCompletedValue() < fg.upscale_fence_value)
                    {
                        (void)m_present_queue->Wait(fg.upscale_fence.Get(), fg.upscale_fence_value);
                    }
                    if (run_fg && fg.mv_dequant_active && !m_fg_dequant_logged && m_cb.log)
                    {
                        m_fg_dequant_logged = true;
                        m_cb.log(std::string("d3d12_proxy_fg_dequant active=1 src=") +
                                 (fg.camera_src ? fg.camera_src : "none"));
                    }

                    const bool direct_ready = run_fg &&
                        ensure_fg_interp_output_locked(m_display_w, m_display_h, m_real_format) &&
                        ensure_direct_real_cmd_locked(slot) &&
                        ensure_direct_local_real_locked(slot, m_display_w, m_display_h, m_real_format) &&
                        ensure_direct_slot_fence_locked();

                    if (direct_ready)
                    {
                        slot.retained_fg_depth = fg.depth;
                        slot.retained_fg_mv = fg.motion_vectors;
                        slot.retained_fg_hudless = fg.hudless;
                        slot.retained_fg_ui.Reset();

                        const bool attach_hudless = m_cb.enable_hudless &&
                            fg.hudless && fg.display_width == m_display_w &&
                            fg.display_height == m_display_h &&
                            fg.hudless_format == m_fg_hudless_expected_fmt;
                        const bool use_local_hudless = attach_hudless &&
                            ensure_fg_local_hudless_slot(slot, fg.hudless.Get());

                        const UINT64 fg_frame_id = ++m_fg_frame_id;
                        m_fg_submitted_frame_id.store(fg_frame_id, std::memory_order_release);
                        m_last_fg_reset.store(fg.reset, std::memory_order_release);

                        ffxConfigureDescFrameGeneration fg_cfg {};
                        fg_cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
                        fg_cfg.swapChain = nullptr;
                        fg_cfg.presentCallback = nullptr;
                        fg_cfg.frameGenerationCallback = nullptr;
                        fg_cfg.frameGenerationCallbackUserContext = nullptr;
                        fg_cfg.frameGenerationEnabled = true;
                        fg_cfg.allowAsyncWorkloads = false;
                        if (attach_hudless)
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
                        fg_cfg.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
                        fg_cfg.onlyPresentGenerated = false;
                        fg_cfg.generationRect = {
                            0, 0,
                            static_cast<std::int32_t>(m_display_w),
                            static_cast<std::int32_t>(m_display_h)
                        };
                        fg_cfg.frameID = fg_frame_id;
                        const ffxReturnCode_t cfg_rc =
                            m_fg_api.configure(&m_fg_ctx, &fg_cfg.header);
                        m_fg_configured_enabled = (cfg_rc == FFX_API_RETURN_OK);

                        if (cfg_rc == FFX_API_RETURN_OK &&
                            SUCCEEDED(slot.allocator->Reset()) &&
                            SUCCEEDED(slot.list->Reset(slot.allocator.Get(), nullptr)))
                        {
                            ID3D12GraphicsCommandList *cmd = slot.list.Get();
                            D3D12_RESOURCE_BARRIER pre[6] {};
                            UINT pre_n = 4;
                            pre[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            pre[0].Transition.pResource = m_bb_d12.Get();
                            pre[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                            pre[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                            pre[0].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                            pre[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            pre[1].Transition.pResource = fg.depth.Get();
                            pre[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                            pre[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                            pre[1].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                            pre[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            pre[2].Transition.pResource = fg.motion_vectors.Get();
                            pre[2].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                            pre[2].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                            pre[2].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                            pre[3].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            pre[3].Transition.pResource = m_fg_interp_out.Get();
                            pre[3].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                            pre[3].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                            pre[3].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                            if (attach_hudless && use_local_hudless)
                            {
                                pre[4].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                pre[4].Transition.pResource = fg.hudless.Get();
                                pre[4].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                pre[4].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                                pre[4].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                                pre[5].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                pre[5].Transition.pResource = slot.fg_local_hudless.Get();
                                pre[5].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                pre[5].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                                pre[5].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                                pre_n = 6;
                            }
                            cmd->ResourceBarrier(pre_n, pre);
                            if (attach_hudless && use_local_hudless)
                            {
                                cmd->CopyResource(slot.fg_local_hudless.Get(), fg.hudless.Get());
                                D3D12_RESOURCE_BARRIER hud_back[2] {};
                                hud_back[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                hud_back[0].Transition.pResource = fg.hudless.Get();
                                hud_back[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                hud_back[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                                hud_back[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                                hud_back[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                hud_back[1].Transition.pResource = slot.fg_local_hudless.Get();
                                hud_back[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                hud_back[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                                hud_back[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                                cmd->ResourceBarrier(2, hud_back);
                            }

                            ffxDispatchDescFrameGenerationPrepareV2 prep {};
                            prep.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
                            prep.frameID = fg_frame_id;
                            prep.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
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
                            prep.depth.description.format = ffxApiGetSurfaceFormatDX12(fg.depth_format);
                            prep.motionVectors = ffxApiGetResourceDX12(
                                fg.motion_vectors.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
                            prep.motionVectors.description.format = ffxApiGetSurfaceFormatDX12(fg.mv_format);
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
                            const ffxReturnCode_t prep_rc = m_fg_api.dispatch(&m_fg_ctx, &prep.header);

                            ffxReturnCode_t disp_rc = FFX_API_RETURN_ERROR;
                            if (prep_rc == FFX_API_RETURN_OK)
                            {
                                const bool hdr10 = m_hdr10.load(std::memory_order_acquire);
                                ffxDispatchDescFrameGeneration disp {};
                                disp.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
                                disp.commandList = cmd;
                                disp.presentColor = ffxApiGetResourceDX12(
                                    m_bb_d12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
                                disp.presentColor.description.format =
                                    ffxApiGetSurfaceFormatDX12(m_real_format);
                                disp.outputs[0] = ffxApiGetResourceDX12(
                                    m_fg_interp_out.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
                                disp.outputs[0].description.format =
                                    ffxApiGetSurfaceFormatDX12(m_real_format);
                                disp.numGeneratedFrames = 1u;
                                disp.reset = fg.reset;
                                disp.backbufferTransferFunction = hdr10
                                    ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ
                                    : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
                                disp.minMaxLuminance[0] = 0.0001f;
                                disp.minMaxLuminance[1] = hdr10 ? 1000.0f : 1.0f;
                                disp.generationRect = {
                                    0, 0,
                                    static_cast<std::int32_t>(m_display_w),
                                    static_cast<std::int32_t>(m_display_h)
                                };
                                disp.frameID = fg_frame_id;
                                disp_rc = m_fg_api.dispatch(&m_fg_ctx, &disp.header);
                            }

                            if (prep_rc == FFX_API_RETURN_OK && disp_rc == FFX_API_RETURN_OK)
                            {
                                const UINT gen_idx =
                                    m_real_sc->GetCurrentBackBufferIndex() % m_real_bbs.size();
                                ID3D12Resource *real_bb_gen = m_real_bbs[gen_idx].Get();
                                // 2026-12-25（直派发性能修复）：在同一命令列表内将 m_bb_d12 拷贝到 slot.direct_local_real
                                // 并立刻 Signal(job.v2)，解除游戏 D3D11 线程等待半帧节拍（~2.7ms）的阻塞。
                                D3D12_RESOURCE_BARRIER copy_pre[4] {};
                                copy_pre[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                copy_pre[0].Transition.pResource = m_fg_interp_out.Get();
                                copy_pre[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                copy_pre[0].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                                copy_pre[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                                copy_pre[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                copy_pre[1].Transition.pResource = real_bb_gen;
                                copy_pre[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                copy_pre[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                                copy_pre[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                                copy_pre[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                copy_pre[2].Transition.pResource = m_bb_d12.Get();
                                copy_pre[2].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                copy_pre[2].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                                copy_pre[2].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                                copy_pre[3].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                copy_pre[3].Transition.pResource = slot.direct_local_real.Get();
                                copy_pre[3].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                copy_pre[3].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                                copy_pre[3].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                                cmd->ResourceBarrier(4, copy_pre);
                                cmd->CopyResource(real_bb_gen, m_fg_interp_out.Get());
                                cmd->CopyResource(slot.direct_local_real.Get(), m_bb_d12.Get());

                                D3D12_RESOURCE_BARRIER post[6] {};
                                post[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                post[0].Transition.pResource = m_fg_interp_out.Get();
                                post[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                post[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                                post[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                                post[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                post[1].Transition.pResource = real_bb_gen;
                                post[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                post[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                                post[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                                post[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                post[2].Transition.pResource = m_bb_d12.Get();
                                post[2].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                post[2].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                                post[2].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                                post[3].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                post[3].Transition.pResource = fg.depth.Get();
                                post[3].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                post[3].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                                post[3].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                                post[4].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                post[4].Transition.pResource = fg.motion_vectors.Get();
                                post[4].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                post[4].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                                post[4].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                                post[5].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                post[5].Transition.pResource = slot.direct_local_real.Get();
                                post[5].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                post[5].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                                post[5].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                                cmd->ResourceBarrier(6, post);
                                if (SUCCEEDED(slot.list->Close()))
                                {
                                    ID3D12CommandList *lists[] = { cmd };
                                    m_present_queue->ExecuteCommandLists(1, lists);
                                    if (SUCCEEDED(m_present_queue->Signal(m_fence12_d12.Get(), job.v2)))
                                    {
                                        slot.fence_value = job.v2;
                                        signaled_v2 = true;
                                    }
                                    const HRESULT gen_hr = do_present(0, gen_eff_flags, false);
                                    if (SUCCEEDED(gen_hr))
                                    {
                                        presented_gen = true;
                                        m_fg_presenting_gen.store(true, std::memory_order_release);
                                        m_fg_last_ok_cb_frame_id.store(fg_frame_id, std::memory_order_release);
                                        m_fg_last_ok_cb_num_gen.store(1u, std::memory_order_release);
                                        if (!m_fg_upscale_end_logged && m_cb.log)
                                        {
                                            m_fg_upscale_end_logged = true;
                                            m_cb.log("d3d12_proxy_fg direct_dispatch active=1 hudless=" +
                                                     std::to_string(attach_hudless ? 1 : 0) +
                                                     " size=" + std::to_string(m_display_w) + "x" +
                                                     std::to_string(m_display_h) +
                                                     " fmt=" + std::to_string(static_cast<unsigned>(m_real_format)));
                                        }
                                        // 半帧节拍等待后从 slot.direct_local_real 呈现真实帧（不再阻塞游戏 D3D11 线程的 v2）。
                                        direct_pacing_wait_half_frame();
                                        if (SUCCEEDED(slot.direct_real_allocator->Reset()) &&
                                            SUCCEEDED(slot.direct_real_list->Reset(
                                                slot.direct_real_allocator.Get(), nullptr)))
                                        {
                                            ID3D12GraphicsCommandList *rcmd = slot.direct_real_list.Get();
                                            const UINT real_idx =
                                                m_real_sc->GetCurrentBackBufferIndex() % m_real_bbs.size();
                                            ID3D12Resource *real_bb = m_real_bbs[real_idx].Get();
                                            D3D12_RESOURCE_BARRIER rb_pre {};
                                            rb_pre.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                            rb_pre.Transition.pResource = real_bb;
                                            rb_pre.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                            rb_pre.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                                            rb_pre.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                                            rcmd->ResourceBarrier(1, &rb_pre);
                                            rcmd->CopyResource(real_bb, slot.direct_local_real.Get());
                                            D3D12_RESOURCE_BARRIER rb_post[2] {};
                                            rb_post[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                            rb_post[0].Transition.pResource = slot.direct_local_real.Get();
                                            rb_post[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                            rb_post[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                                            rb_post[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                                            rb_post[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                            rb_post[1].Transition.pResource = real_bb;
                                            rb_post[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                            rb_post[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                                            rb_post[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                                            rcmd->ResourceBarrier(2, rb_post);
                                            if (SUCCEEDED(slot.direct_real_list->Close()))
                                            {
                                                ID3D12CommandList *rlists[] = { rcmd };
                                                m_present_queue->ExecuteCommandLists(1, rlists);
                                                const UINT64 sfv = ++m_direct_slot_fence_val;
                                                if (SUCCEEDED(m_present_queue->Signal(m_direct_slot_fence.Get(), sfv)))
                                                    slot.direct_slot_fence_val = sfv;
                                            }
                                        }
                                        amd_antilag2::dx12_mark_end_of_frame(m_al2_dx12);
                                        final_hr = do_present(job.sync_interval, eff_flags, true);
                                    }
                                    else
                                    {
                                        // 插帧 Present 失败：将 slot.direct_local_real 恢复回 COMMON 状态。
                                        if (SUCCEEDED(slot.direct_real_allocator->Reset()) &&
                                            SUCCEEDED(slot.direct_real_list->Reset(
                                                slot.direct_real_allocator.Get(), nullptr)))
                                        {
                                            D3D12_RESOURCE_BARRIER fix_b {};
                                            fix_b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                            fix_b.Transition.pResource = slot.direct_local_real.Get();
                                            fix_b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                            fix_b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                                            fix_b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                                            slot.direct_real_list->ResourceBarrier(1, &fix_b);
                                            if (SUCCEEDED(slot.direct_real_list->Close()))
                                            {
                                                ID3D12CommandList *flists[] = { slot.direct_real_list.Get() };
                                                m_present_queue->ExecuteCommandLists(1, flists);
                                                const UINT64 sfv = ++m_direct_slot_fence_val;
                                                if (SUCCEEDED(m_present_queue->Signal(m_direct_slot_fence.Get(), sfv)))
                                                    slot.direct_slot_fence_val = sfv;
                                            }
                                        }
                                    }
                                }
                            }
                            else
                            {
                                // 插帧失败回退：将已转换资源恢复到 COMMON，并直通拷贝真实帧避免黑屏/状态错位。
                                if (m_cb.log && m_fg_direct_err_logs < 3)
                                {
                                    ++m_fg_direct_err_logs;
                                    m_cb.log("d3d12_proxy_fg direct_dispatch_failed prep_rc=" +
                                             std::to_string(static_cast<int>(prep_rc)) +
                                             " disp_rc=" + std::to_string(static_cast<int>(disp_rc)));
                                }
                                const UINT idx = m_real_sc->GetCurrentBackBufferIndex() % m_real_bbs.size();
                                ID3D12Resource *real_bb = m_real_bbs[idx].Get();
                                D3D12_RESOURCE_BARRIER fb[5] {};
                                fb[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                fb[0].Transition.pResource = m_fg_interp_out.Get();
                                fb[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                fb[0].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                                fb[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                                fb[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                fb[1].Transition.pResource = fg.depth.Get();
                                fb[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                fb[1].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                                fb[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                                fb[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                fb[2].Transition.pResource = fg.motion_vectors.Get();
                                fb[2].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                fb[2].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                                fb[2].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                                fb[3].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                fb[3].Transition.pResource = m_bb_d12.Get();
                                fb[3].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                fb[3].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                                fb[3].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                                fb[4].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                fb[4].Transition.pResource = real_bb;
                                fb[4].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                fb[4].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                                fb[4].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                                cmd->ResourceBarrier(5, fb);
                                cmd->CopyResource(real_bb, m_bb_d12.Get());
                                D3D12_RESOURCE_BARRIER fb2[2] {};
                                fb2[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                fb2[0].Transition.pResource = m_bb_d12.Get();
                                fb2[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                fb2[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                                fb2[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                                fb2[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                fb2[1].Transition.pResource = real_bb;
                                fb2[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                fb2[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                                fb2[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                                cmd->ResourceBarrier(2, fb2);
                                if (SUCCEEDED(slot.list->Close()))
                                {
                                    ID3D12CommandList *lists[] = { cmd };
                                    m_present_queue->ExecuteCommandLists(1, lists);
                                    if (SUCCEEDED(m_present_queue->Signal(m_fence12_d12.Get(), job.v2)))
                                    {
                                        slot.fence_value = job.v2;
                                        signaled_v2 = true;
                                    }
                                }
                                m_fg_presenting_gen.store(false, std::memory_order_release);
                                m_fg_last_ok_cb_num_gen.store(0u, std::memory_order_release);
                                m_direct_pacing_prev_qpc = 0;
                                amd_antilag2::dx12_mark_end_of_frame(m_al2_dx12);
                                final_hr = do_present(job.sync_interval, eff_flags, true);
                                presented_gen = true; // 已完成兜底呈现
                            }
                        }
                    }

                    if (!presented_gen)
                    {
                        // 零残留直通：FG 关闭或不可用时仅执行单次 CopyResource + 单次原生 DXGI Present。
                        slot.retained_fg_depth.Reset();
                        slot.retained_fg_mv.Reset();
                        slot.retained_fg_hudless.Reset();
                        slot.retained_fg_ui.Reset();
                        m_fg_presenting_gen.store(false, std::memory_order_release);
                        m_fg_last_ok_cb_num_gen.store(0u, std::memory_order_release);
                        m_direct_pacing_prev_qpc = 0;
                        if (SUCCEEDED(slot.allocator->Reset()) &&
                            SUCCEEDED(slot.list->Reset(slot.allocator.Get(), nullptr)))
                        {
                            ID3D12GraphicsCommandList *cmd = slot.list.Get();
                            const UINT idx = m_real_sc->GetCurrentBackBufferIndex() % m_real_bbs.size();
                            ID3D12Resource *real_bb = m_real_bbs[idx].Get();
                            D3D12_RESOURCE_BARRIER b[2] {};
                            b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            b[0].Transition.pResource = m_bb_d12.Get();
                            b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                            b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                            b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                            b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            b[1].Transition.pResource = real_bb;
                            b[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                            b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                            b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                            cmd->ResourceBarrier(2, b);
                            cmd->CopyResource(real_bb, m_bb_d12.Get());
                            b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                            b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                            b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                            b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                            cmd->ResourceBarrier(2, b);
                            if (SUCCEEDED(slot.list->Close()))
                            {
                                ID3D12CommandList *lists[] = { cmd };
                                m_present_queue->ExecuteCommandLists(1, lists);
                                if (SUCCEEDED(m_present_queue->Signal(m_fence12_d12.Get(), job.v2)))
                                {
                                    slot.fence_value = job.v2;
                                    signaled_v2 = true;
                                }
                            }
                        }
                        if (!signaled_v2 && m_fence12_d12)
                        {
                            (void)m_fence12_d12->Signal(job.v2);
                            signaled_v2 = true;
                        }
                        amd_antilag2::dx12_mark_end_of_frame(m_al2_dx12);
                        final_hr = do_present(job.sync_interval, eff_flags, true);
                    }
                }
                else
                {
                    if (!signaled_v2 && m_fence12_d12)
                    {
                        (void)m_fence12_d12->Signal(job.v2);
                        signaled_v2 = true;
                    }
                    final_hr = do_present(job.sync_interval, eff_flags, true);
                }

                if (m_cb.log && m_present_log_count < 3)
                {
                    ++m_present_log_count;
                    m_cb.log("d3d12_proxy_present n=" + std::to_string(m_present_log_count) +
                             " sync=" + std::to_string(job.sync_interval) +
                             " in_flags=" + std::to_string(job.flags) +
                             " eff_flags=" + std::to_string(eff_flags) +
                             " fs=" + std::to_string(fullscreen ? 1 : 0) +
                             " mode=ffx_fg_direct" +
                             " hr=" + std::to_string(static_cast<long>(final_hr)));
                }
                if (FAILED(final_hr))
                    m_last_present_hr.store(final_hr, std::memory_order_release);
            }
#endif

            // 2026-12-24（Perf #5，对齐 2e7c0b9）：FFX FG 异步工作线程体。
            // 该函数只由 worker_thread_loop 串行调用，绝不获取 m_mutex；其他主线程状态变更均先
            // drain_present_thread_locked() 排空队列后才动 m_slots/m_real_sc/m_fg_*。
            void execute_ffx_fg_present_job(const PresentJob &job)
            {
                // 2026-12-24（Perf #7，对齐 7645280）：RAII 守卫保证任何提前返回路径下 v2 都会在 Present 前被
                // m_present_queue（队列优先，失败兜底直接 m_fence12_d12）Signal；Present() 返回后不再触碰 m_present_queue。
                bool signaled_v2 = false;
                struct V2SignalGuard
                {
                    SwapChainProxy *self;
                    const PresentJob *job_ptr;
                    bool *flag;
                    ~V2SignalGuard()
                    {
                        if (*flag || self->m_fence12_d12 == nullptr ||
                            g_exiting.load(std::memory_order_acquire))
                            return;
                        *flag = true;
                        if (FAILED(self->m_present_queue ?
                                self->m_present_queue->Signal(self->m_fence12_d12.Get(), job_ptr->v2)
                                : E_FAIL))
                        {
                            (void)self->m_fence12_d12->Signal(job_ptr->v2);
                        }
                    }
                } v2_guard { this, &job, &signaled_v2 };

                if (g_exiting.load(std::memory_order_acquire) ||
                    m_worker_stop.load(std::memory_order_acquire))
                    return;
                if (!m_real_sc || !m_present_queue || !m_fence12_d11 || !m_fence12_d12 ||
                    !m_bb_d12 || m_real_bbs.empty())
                    return;

                // 2026-12-24（Perf #5，对齐 2e7c0b9）：先在工作线程 CPU 等待 D3D11 v1 完成，
                // 再向 m_present_queue 提交 CopyResource + PrepareV2 + Present，
                // 避免 m_present_queue 带未就绪跨设备围栏进 Present 导致 Dxgkrnl 3-10 ms 抖动尖峰。
                const UINT64 v1_done_initial = m_fence12_d11->GetCompletedValue();
                if (is_device_removed_fence_value(v1_done_initial))
                    return;
                bool v1_ready_on_cpu = !is_fence_wait_needed(v1_done_initial, job.v1);
                if (!v1_ready_on_cpu && m_v1_event != nullptr && m_stop_event != nullptr)
                {
                    if (SUCCEEDED(m_fence12_d11->SetEventOnCompletion(job.v1, m_v1_event)))
                    {
                        HANDLE waits[2] = { m_v1_event, m_stop_event };
                        const DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 1000);
                        if (wr == WAIT_OBJECT_0 + 1 || m_worker_stop.load(std::memory_order_acquire))
                            return;
                        const UINT64 v1_done_after = m_fence12_d11->GetCompletedValue();
                        if (is_device_removed_fence_value(v1_done_after))
                            return;
                        v1_ready_on_cpu = !is_fence_wait_needed(v1_done_after, job.v1);
                    }
                }
                const bool queue_ready = v1_ready_on_cpu ||
                    SUCCEEDED(m_present_queue->Wait(m_fence12_d11.Get(), job.v1));

                CmdSlot *active_slot = nullptr;
                bool slot_ok = false;
                if (queue_ready)
                {
                    active_slot = &m_slots[m_cursor++ % m_slots.size()];
                    if (active_slot->allocator && active_slot->list)
                    {
                        slot_ok = true;
                        UINT64 slot_done = m_fence12_d12->GetCompletedValue();
                        // 2026-12-27（稳定性硬化）：与 present_sync 对齐，设备移除/停机时 fail-closed，
                        // 防止被解卡哨兵唤醒后继续对未完成槽位 Reset/提交命令。
                        if (m_worker_stop.load(std::memory_order_acquire) ||
                            g_exiting.load(std::memory_order_acquire))
                        {
                            if (slot_done >= k_shutdown_fence_sentinel)
                                signaled_v2 = true;
                            return;
                        }
                        if (is_device_removed_fence_value(slot_done))
                        {
                            slot_ok = false;
                        }
                        else if (is_fence_wait_needed(slot_done, active_slot->fence_value))
                        {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                            m_prof_wait_slot_hits.fetch_add(1, std::memory_order_relaxed);
#endif
                            const ULONGLONG deadline = GetTickCount64() + 1000;
                            while (is_fence_wait_needed(slot_done, active_slot->fence_value))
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
                                slot_done = m_fence12_d12->GetCompletedValue();
                                if (m_worker_stop.load(std::memory_order_acquire) ||
                                    g_exiting.load(std::memory_order_acquire))
                                {
                                    if (slot_done >= k_shutdown_fence_sentinel)
                                        signaled_v2 = true;
                                    return;
                                }
                                if (is_device_removed_fence_value(slot_done))
                                {
                                    slot_ok = false;
                                    break;
                                }
                            }
                        }
                    }
                }

#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                if (m_fg_direct_dispatch)
                {
                    execute_ffx_fg_direct_dispatch_locked(
                        job, queue_ready, slot_ok, active_slot, signaled_v2);
                    return;
                }
                const RetainedFgFrame &fg = job.fg;
                const bool run_fg = m_ffx_fg_mode &&
                    g_fg_runtime_enabled.load(std::memory_order_acquire) &&
                    m_fg_ctx != nullptr &&
                    m_fg_api.configure != nullptr && m_fg_api.dispatch != nullptr &&
                    fg.valid && fg.depth && fg.motion_vectors &&
                    fg.render_width > 0 && fg.render_height > 0 &&
                    fg.render_width <= m_display_w && fg.render_height <= m_display_h;
#else
                const bool run_fg = false;
#endif

                bool attach_hudless = false;
                bool use_local_hudless = false;
                bool use_separate_ui = false;
                bool use_local_ui = false;
                bool fg_cfg_attempted = false;
                bool fg_submit_ok = false;
                ID3D12Resource *bb_copy_src = m_bb_d12.Get();
                UINT64 fg_frame_id = 0;

                if (queue_ready && slot_ok && active_slot != nullptr)
                {
                    CmdSlot &slot = *active_slot;
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                    if (m_ffx_fg_mode)
                    {
                        if (run_fg && fg.upscale_fence && fg.upscale_fence_value != 0 &&
                            fg.upscale_fence->GetCompletedValue() < fg.upscale_fence_value)
                        {
                            (void)m_present_queue->Wait(fg.upscale_fence.Get(), fg.upscale_fence_value);
                        }
                        // 2026-12-23（MLFI 4.0.2 静态世界 MV 去量化）：一次性可观测日志。
                        if (run_fg && fg.mv_dequant_active && !m_fg_dequant_logged && m_cb.log)
                        {
                            m_fg_dequant_logged = true;
                            m_cb.log(std::string("d3d12_proxy_fg_dequant active=1 src=") +
                                     (fg.camera_src ? fg.camera_src : "none"));
                        }
                        // 保持本帧 FG 资源存活直到本命令槽 4 帧后被复用且 v2 完成。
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
                            m_fg_submitted_frame_id.store(fg_frame_id, std::memory_order_release);
                            m_last_fg_reset.store(fg.reset, std::memory_order_release);
                            use_separate_ui = run_fg && m_cb.enable_separate_ui &&
                                fg.ui != nullptr && m_fg_sc_ctx != nullptr &&
                                (!fg.ui_scene_in_hudless || fg.hudless != nullptr);
                            if (use_separate_ui)
                            {
                                DXGI_FORMAT ui_dxgi_fmt = (fg.ui_format != DXGI_FORMAT_UNKNOWN)
                                    ? fg.ui_format : DXGI_FORMAT_R8G8B8A8_UNORM;
                                use_local_ui = k_enable_fg_local_ui_copy &&
                                    ensure_fg_local_ui_slot(slot, m_display_w, m_display_h, ui_dxgi_fmt);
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
                            fg_cfg.allowAsyncWorkloads = true;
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
                            const ffxReturnCode_t cfg_rc =
                                m_fg_api.configure(&m_fg_ctx, &fg_cfg.header);
                            m_fg_configured_enabled = run_fg;
                            fg_submit_ok = (run_fg && cfg_rc == FFX_API_RETURN_OK);
                            fg_cfg_attempted = true;
                            if (use_separate_ui)
                            {
                                DXGI_FORMAT ui_dxgi_fmt = (fg.ui_format != DXGI_FORMAT_UNKNOWN)
                                    ? fg.ui_format : DXGI_FORMAT_R8G8B8A8_UNORM;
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
                                         " ui_sep=" + std::to_string(use_separate_ui ? 1 : 0) +
                                         " source=" +
                                         (use_separate_ui ? "separate_ui" : "phase2b") +
                                         " size=" +
                                         std::to_string(m_display_w) + "x" +
                                         std::to_string(m_display_h) +
                                         " fmt=" +
                                         std::to_string(static_cast<unsigned>(m_real_format)));
                            }
                        }
                    }

                    // 2026-12-25（Fix #13，防冻兜底）：若本帧合成 Draw 已被 MRT 替代未写入 m_bb_d11（ui_scene_in_hudless=true）
                    // 而 Present 侧因并发状态切换未走 use_separate_ui，退而拷贝 fg.hudless 避免呈现冻结旧帧。
                    // 2026-12-25：移入 DX11FSRBRIDGE_HAS_FFX_FRAMEGEN 宏内，修复无宏构型引用 fg 的编译错误。
                    if (!use_separate_ui && fg.ui_scene_in_hudless && fg.hudless != nullptr)
                        bb_copy_src = fg.hudless.Get();
#endif

                    if (SUCCEEDED(slot.allocator->Reset()) &&
                        SUCCEEDED(slot.list->Reset(slot.allocator.Get(), nullptr)))
                    {
                        ID3D12GraphicsCommandList *cmd = slot.list.Get();
                        const UINT idx =
                            m_real_sc->GetCurrentBackBufferIndex() % m_real_bbs.size();
                        ID3D12Resource *real_bb = m_real_bbs[idx].Get();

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
                            if (prep_rc != FFX_API_RETURN_OK)
                            {
                                fg_submit_ok = false;
                                if (m_cb.log && m_fg_prep_err_logs < 3)
                                {
                                    ++m_fg_prep_err_logs;
                                    m_cb.log("d3d12_proxy_fg prepare_failed rc=" +
                                             std::to_string(static_cast<int>(prep_rc)));
                                }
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
                            ID3D12CommandList *lists[] = { cmd };
                            m_present_queue->ExecuteCommandLists(1, lists);
                            if (SUCCEEDED(m_present_queue->Signal(m_fence12_d12.Get(), job.v2)))
                            {
                                slot.fence_value = job.v2;
                                signaled_v2 = true;
                            }
                        }
                    }
                }
                if (!signaled_v2 && m_fence12_d12)
                {
                    (void)m_fence12_d12->Signal(job.v2);
                    signaled_v2 = true;
                }
                if (!fg_cfg_attempted || !signaled_v2)
                    m_fg_presenting_gen.store(false, std::memory_order_release);
                else
                    m_fg_presenting_gen.store(fg_submit_ok, std::memory_order_release);

                // 2026-12-25（Feat #1）：游戏主渲染命令列表已提交，在 FFX 交换链 Present（MLFI 插帧）前
                // 标记 EndOfFrameRendering（ApiDataV2 signalEndOfFrameIdx=1）。
                amd_antilag2::dx12_mark_end_of_frame(m_al2_dx12);

                // 沿用现行 tearing 标志与重试逻辑。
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
                    local_params.pDirtyRects = job.dirty_rects.empty()
                        ? nullptr
                        : const_cast<RECT *>(job.dirty_rects.data());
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
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                    // 2026-12-23（FFX FG 重塑）：tearing 重试前先注销独立 UI 并禁用 FG，
                    // 避免同 frameID 二次回调。
                    unregister_fg_ui_locked();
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
                        m_fg_presenting_gen.store(false, std::memory_order_release);
                    }
#endif
                    hr = (job.use_present1 && job.has_params)
                        ? m_real_sc->Present1(job.sync_interval, eff_flags, use_params)
                        : (job.use_present1
                            ? m_real_sc->Present1(job.sync_interval, eff_flags, nullptr)
                            : m_real_sc->Present(job.sync_interval, eff_flags));
                }

                if (m_cb.log && m_present_log_count < 3)
                {
                    ++m_present_log_count;
                    m_cb.log("d3d12_proxy_present n=" +
                             std::to_string(m_present_log_count) +
                             " sync=" + std::to_string(job.sync_interval) +
                             " in_flags=" + std::to_string(job.flags) +
                             " eff_flags=" + std::to_string(eff_flags) +
                             " fs=" + std::to_string(
                                 m_fullscreen.load(std::memory_order_acquire) ? 1 : 0) +
                             " mode=ffx_fg_async" +
                             " hr=" + std::to_string(static_cast<long>(hr)));
                }
                if (FAILED(hr))
                    m_last_present_hr.store(hr, std::memory_order_release);
            }


#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
            // 2026-12-21（P0）：sync 与 streamline 是两条独立 Present 路径，切换时窗口计数与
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

                // 2026-12-31（N 卡 DLSS-G 后台/失焦挂起）：仅在活跃代理的 Streamline 非 TEST Present 上检测
                // 窗口失焦/最小化并通知 DLSS-G 门控；长 Present 间隔（>=1s，如后台停止 Present 后回前台）
                // 用一次 true→false 重置清除旧帧生成状态。前台正常节奏（<1s）只读窗口状态，不回调不写日志。
                if (m_streamline_mode && g_active_proxy.load(std::memory_order_acquire) == this)
                {
                    if (!m_torn_down.load(std::memory_order_acquire) &&
                        !g_exiting.load(std::memory_order_acquire))
                    {
                        const ULONGLONG now = GetTickCount64();
                        const bool bg = m_hwnd != nullptr &&
                                        (IsIconic(m_hwnd) != FALSE || GetForegroundWindow() != m_hwnd);
                        const int bg_i = bg ? 1 : 0;
                        const int prev = m_streamline_bg.exchange(bg_i, std::memory_order_acq_rel);
                        if (prev != bg_i)
                        {
                            if (m_cb.streamline.on_background != nullptr)
                                m_cb.streamline.on_background(m_cb.streamline.user, this, bg);
                            if (m_cb.log != nullptr)
                                m_cb.log(std::string("d3d12_proxy streamline_bg active=") +
                                         (bg ? "1" : "0"));
                        }
                        const ULONGLONG last =
                            m_last_streamline_present_ms.load(std::memory_order_acquire);
                        if (!bg && last != 0 && now > last && (now - last) >= 1000)
                        {
                            if (m_cb.streamline.on_gap_reset != nullptr)
                            {
                                m_cb.streamline.on_gap_reset(m_cb.streamline.user, this);
                            }
                            else if (m_cb.streamline.on_background != nullptr)
                            {
                                m_cb.streamline.on_background(m_cb.streamline.user, this, true);
                                m_cb.streamline.on_background(m_cb.streamline.user, this, false);
                            }
                            if (m_cb.log != nullptr)
                                m_cb.log("d3d12_proxy streamline_gap_reset gap_ms=" +
                                         std::to_string(now - last));
                        }
                        m_last_streamline_present_ms.store(now, std::memory_order_release);
                    }
                }
                if (m_streamline_mode && m_cb.streamline.on_present_pre != nullptr)
                    m_cb.streamline.on_present_pre(m_cb.streamline.user, this);
                // 2026-12-23（NgxReflex 默认挂载）：非 Streamline 路径在锁外预先激活/发送 Reflex 帧起始标记。
                if (!m_streamline_mode && m_cb.on_sync_present_pre != nullptr && m_d12_dev)
                    m_cb.on_sync_present_pre(this, m_d12_dev.Get());
                // 2026-12-23（FFX FG 重塑）：取本帧 FfxBackend 在 UpscaleEnd 同命令列表内捕获的
                // 翻转 Depth/MV 与翻转超分输出（HUDLess）。
                RetainedFgFrame fg {};
                bool hdr_reshade_bb_dirty = false;
                bool hdr_overlay_was_holding = false;
                if (m_ffx_fg_mode)
                {
                    m_hdr_post_capture_watch.store(false, std::memory_order_release);
                    hdr_reshade_bb_dirty =
                        m_hdr_post_capture_bb_dirty.exchange(false, std::memory_order_acq_rel);
                    hdr_overlay_was_holding =
                        m_hdr_overlay_hold_frames.load(std::memory_order_relaxed) > 0u;
                    if (hdr_reshade_bb_dirty)
                        m_hdr_overlay_hold_frames.store(8u, std::memory_order_release);
                    else if (hdr_overlay_was_holding)
                        m_hdr_overlay_hold_frames.fetch_sub(1u, std::memory_order_release);
                    std::lock_guard<std::mutex> fg_lock(m_fg_stage_mutex);
                    fg = std::move(m_staged_fg);
                    m_staged_fg = {};
                    discard_staged_nameplate_token();
                    if (hdr_reshade_bb_dirty && fg.ui_scene_in_hudless)
                    {
                        fg.ui_scene_in_hudless = false;
                        fg.ui.Reset();
                        if (!m_hdr_overlay_fallback_logged.exchange(true, std::memory_order_relaxed) &&
                            m_cb.log)
                        {
                            m_cb.log("d3d12_proxy_hudless reshade_overlay_detected=1 fallback=bb_copy");
                        }
                    }
                }

                HRESULT hr = S_OK;
                std::uint64_t v_post = 0;
                // 2026-12-23（NgxReflex 默认挂载）：局部 guard 位于 m_mutex 块外层，
                // 保证非 Streamline 路径任何返回（含提前失败）都先释放 m_mutex 再在锁外闭合 Reflex 帧。
                struct SyncPostGuard
                {
                    SwapChainProxy *self;
                    HRESULT *hr_value;
                    ~SyncPostGuard()
                    {
                        if (!self->m_streamline_mode && self->m_cb.on_sync_present_post != nullptr)
                            self->m_cb.on_sync_present_post(
                                self, static_cast<std::int32_t>(*hr_value));
                        // 2026-12-25（Feat #1）：主线程已释放 m_mutex 且 Present 已返回，
                        // 插入 AMD Anti-Lag 2 低延迟同步延时（稳态仅传 nullptr）。
                        if (!self->m_streamline_mode && SUCCEEDED(*hr_value))
                            amd_antilag2::dx12_update(
                                self->m_al2_dx12, true, self->m_cb.antilag2_max_fps);
                    }
                } sync_post_guard { this, &hr };
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    note_present_prof_mode(m_streamline_mode ? 2 : 1);
#endif
                    if (m_torn_down.load(std::memory_order_acquire) ||
                        g_exiting.load(std::memory_order_acquire))
                    {
                        hr = S_OK;
                    }
                    else if (!m_real_sc || !m_present_queue || !m_fence12_d11 || !m_fence11_d11 ||
                        !m_fence12_d12 || !m_fence11_d12 || !m_d11_ctx || !m_d11_ctx4 ||
                        !m_bb_d11 || !m_bb_d12 || m_real_bbs.empty())
                    {
                        hr = E_FAIL;
                    }
                    else
                    {
                        // 2026-12-23（FFX FG 重塑）：首次真实 Present 时按最终尺寸/HDR 状态懒建 FG 上下文。
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                        if (m_ffx_fg_mode && (m_fg_sc_active || m_fg_direct_dispatch) &&
                            m_fg_ctx == nullptr && !m_fg_ctx_failed)
                        {
                            if (!create_fg_context_locked(m_display_w, m_display_h, m_real_format,
                                                          m_hdr10.load(std::memory_order_acquire)))
                            {
                                m_fg_ctx_failed = true;
                                refresh_fg_sep_ui_ready_locked();
                            }
                        }
                        const bool run_fg = m_ffx_fg_mode &&
                            g_fg_runtime_enabled.load(std::memory_order_acquire) &&
                            m_fg_ctx != nullptr &&
                            m_fg_api.configure != nullptr && m_fg_api.dispatch != nullptr &&
                            fg.valid && fg.depth && fg.motion_vectors &&
                            fg.render_width > 0 && fg.render_height > 0 &&
                            fg.render_width <= m_display_w && fg.render_height <= m_display_h;
#else
                        const bool run_fg = false;
#endif
                        // 2026-12-20（复审 MAJOR-1）：同步 Present 直接返回真实 hr，失败不跨帧重复上报。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                        if (prof_sample)
                        {
                            prof_t_sig11_start = prof_qpc();
                            prof_has_sig11 = true;
                        }
#endif
                        // 2026-12-24（Perf #4）：兜底消费残留的延迟 v2（3D 帧切入纯 UI 帧跳过 ffx::dispatch 时），
                        // 在 Signal(v1)/Flush 前保证上一帧共享后缓冲拷贝已完成。
                        const UINT64 leftover_v2 = m_pending_bb_wait_v2.exchange(0, std::memory_order_acq_rel);
                        if (leftover_v2 != 0 &&
                            is_fence_wait_needed(m_fence12_d12->GetCompletedValue(), leftover_v2))
                        {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                            m_prof_entry_fallback_wait_hits.fetch_add(1, std::memory_order_relaxed);
#endif
                            const HRESULT wait_hr = m_d11_ctx4->Wait(m_fence11_d12.Get(), leftover_v2);
                            if (FAILED(wait_hr))
                            {
                                (void)wait_idle_locked();
                                static std::atomic<std::uint32_t> s_wait_leftover_fail { 0u };
                                const std::uint32_t n =
                                    s_wait_leftover_fail.fetch_add(1u, std::memory_order_relaxed) + 1u;
                                if (m_cb.log != nullptr && (n <= 4u || (n % 256u) == 0u))
                                {
                                    m_cb.log("d3d12_proxy wait_leftover_failed n=" + std::to_string(n) +
                                             " hr=" + std::to_string(static_cast<long>(wait_hr)));
                                }
                            }
                        }
                        // 2026-12-23（SDR 独立 UI 重定向）：Signal(v1)/Flush 前收尾离屏 UI RT 并恢复 BlendState，
                        // 确保 D3D11 对 m_ui_d11[slot] 的写入在 v1 围栏前全部落盘。
                        end_sdr_ui_redirect_locked(m_d11_ctx.Get());
                        render_osd_before_signal_v1_locked(&fg);
                        const UINT64 v1 = ++m_d11_fence_val;
                        if (FAILED(m_d11_ctx4->Signal(m_fence11_d11.Get(), v1)))
                        {
                            m_fg_presenting_gen.store(false, std::memory_order_release);
                            hr = E_FAIL;
                        }
                        else
                        {
                            // 2026-12-31（D3D11 帧边界 Present）：mode=sync 与 mode=streamline 下调用占位 Present 钩点
                            // （受 DX11FSRBRIDGE_D11_BOUNDARY_CREATE_ONLY 控制，默认 1 时只建链、跳过全部占位 Present()），
                            // 且保持随后的 Flush() 确保 Signal(v1) 必落盘。
                            present_d11_frame_boundary_locked();
                            m_d11_ctx->Flush();
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                            if (prof_sample)
                                prof_t_sig11_end = prof_qpc();
#endif
                            if (FAILED(m_present_queue->Wait(m_fence12_d11.Get(), v1)))
                            {
                                m_fg_presenting_gen.store(false, std::memory_order_release);
                                hr = E_FAIL;
                            }
                            else
                            {
                                const UINT64 v2 = ++m_d12_fence_val;
                                CmdSlot &slot = m_slots[m_cursor++ % m_slots.size()];
                                bool copy_ok = false;
                                bool fg_cfg_attempted = false;
                                bool fg_submit_ok = false;
                                if (slot.allocator && slot.list)
                                {
                                    bool slot_ok = true;
                                    UINT64 slot_done = m_fence12_d12->GetCompletedValue();
                                    if (is_device_removed_fence_value(slot_done))
                                    {
                                        // 2026-12-27（稳定性硬化）：设备已移除时 fail-closed，避免向失效设备 Reset/提交命令列表。
                                        slot_ok = false;
                                    }
                                    else if (is_fence_wait_needed(slot_done, slot.fence_value))
                                    {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                                        m_prof_wait_slot_hits.fetch_add(1, std::memory_order_relaxed);
#endif
                                        const ULONGLONG deadline = GetTickCount64() + 1000;
                                        while (is_fence_wait_needed(slot_done, slot.fence_value))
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
                                            slot_done = m_fence12_d12->GetCompletedValue();
                                            if (is_device_removed_fence_value(slot_done))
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
                                                !fg.hudless && !fg.ui &&
                                                !hdr_reshade_bb_dirty && !hdr_overlay_was_holding)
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
                                                m_fg_submitted_frame_id.store(fg_frame_id, std::memory_order_release);
                                                m_last_fg_reset.store(fg.reset, std::memory_order_release);
                                                use_separate_ui = run_fg && m_cb.enable_separate_ui &&
                                                    fg.ui != nullptr && m_fg_sc_ctx != nullptr &&
                                                    (!fg.ui_scene_in_hudless || fg.hudless != nullptr);
                                                if (use_separate_ui)
                                                {
                                                    DXGI_FORMAT ui_dxgi_fmt = (fg.ui_format != DXGI_FORMAT_UNKNOWN)
                                                        ? fg.ui_format : DXGI_FORMAT_R8G8B8A8_UNORM;
                                                    use_local_ui = k_enable_fg_local_ui_copy &&
                                                        ensure_fg_local_ui_slot(slot, m_display_w, m_display_h, ui_dxgi_fmt);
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
                                                // 2026-12-24（Perf #4，对齐 7645280）：恢复 FG 异步计算队列副通道，
                                                // 使 MLFI 4.0.2 计算可与 D3D11 下一帧渲染重叠。
                                                fg_cfg.allowAsyncWorkloads = true;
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
                                                const ffxReturnCode_t cfg_rc =
                                                    m_fg_api.configure(&m_fg_ctx, &fg_cfg.header);
                                                m_fg_configured_enabled = run_fg;
                                                fg_submit_ok = (run_fg && cfg_rc == FFX_API_RETURN_OK);
                                                fg_cfg_attempted = true;
                                                if (use_separate_ui)
                                                {
                                                    DXGI_FORMAT ui_dxgi_fmt = (fg.ui_format != DXGI_FORMAT_UNKNOWN)
                                                        ? fg.ui_format : DXGI_FORMAT_R8G8B8A8_UNORM;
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
                                        // 2026-12-25（Fix #13，防冻兜底）：与 execute_ffx_fg_present_job 同源，避免非独立 UI 路径误读未更新的 m_bb_d12。
                                        if (m_ffx_fg_mode && !use_separate_ui && fg.ui_scene_in_hudless && fg.hudless != nullptr)
                                            bb_copy_src = fg.hudless.Get();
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
                                            if (prep_rc != FFX_API_RETURN_OK)
                                            {
                                                fg_submit_ok = false;
                                                if (m_cb.log && m_fg_prep_err_logs < 3)
                                                {
                                                    ++m_fg_prep_err_logs;
                                                    m_cb.log("d3d12_proxy_fg prepare_failed rc=" +
                                                             std::to_string(static_cast<int>(prep_rc)));
                                                }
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
                                {
                                    bool queued_v2 = false;
                                    if (m_present_queue && m_fence12_d12 &&
                                        !is_device_removed_fence_value(m_fence12_d12->GetCompletedValue()))
                                    {
                                        queued_v2 = SUCCEEDED(
                                            m_present_queue->Signal(m_fence12_d12.Get(), v2));
                                    }
                                    if (!queued_v2 && m_fence12_d12)
                                        (void)m_fence12_d12->Signal(v2);
                                }
                                if (!fg_cfg_attempted || !copy_ok)
                                    m_fg_presenting_gen.store(false, std::memory_order_release);
                                else
                                    m_fg_presenting_gen.store(fg_submit_ok, std::memory_order_release);

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                                if (prof_sample)
                                {
                                    prof_t_exec12_end = prof_qpc();
                                    prof_has_exec12 = true;
                                }
#endif

                                // 2026-12-27（DLSS-G Phase 0）：Streamline DLSS-G 激活且报告不支持 VSync 时，
                                // 将 sync_interval 钳制为 0（联动下方 ALLOW_TEARING 计算与 retry 分支）。
                                const bool force_no_vsync =
                                    m_streamline_mode &&
                                    m_cb.streamline.should_disable_vsync != nullptr &&
                                    m_cb.streamline.should_disable_vsync(
                                        m_cb.streamline.user, this);
                                const UINT eff_sync_interval =
                                    resolve_present_sync_interval(sync_interval, force_no_vsync);
                                if (eff_sync_interval != sync_interval &&
                                    !m_vsync_clamp_logged.exchange(true, std::memory_order_relaxed) &&
                                    m_cb.log)
                                {
                                    m_cb.log("d3d12_proxy_present vsync_clamped req=" +
                                             std::to_string(sync_interval) +
                                             " eff=0 reason=dlssg_vsync_unsupported");
                                }

                                // 沿用现行 tearing 标志与重试逻辑（:936-995）。
                                UINT eff_flags = flags;
                                bool auto_added_tearing = false;
                                const bool fullscreen =
                                    m_fullscreen.load(std::memory_order_acquire);
                                if (m_allow_tearing && eff_sync_interval == 0 && !fullscreen &&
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
                                // 2026-12-25（Feat #1）：同步 Present 路径在 Present 前先发 EndOfFrameRendering。
                                amd_antilag2::dx12_mark_end_of_frame(m_al2_dx12);
                                hr = use_present1
                                    ? m_real_sc->Present1(eff_sync_interval, eff_flags, params)
                                    : m_real_sc->Present(eff_sync_interval, eff_flags);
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
                                        m_fg_presenting_gen.store(false, std::memory_order_release);
                                    }
#endif
                                    hr = use_present1
                                        ? m_real_sc->Present1(eff_sync_interval, eff_flags, params)
                                        : m_real_sc->Present(eff_sync_interval, eff_flags);
                                }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                                if (prof_sample)
                                {
                                    prof_t_present_end = prof_qpc();
                                    prof_has_present = true;
                                }
#endif

                                // 2026-12-27（DLSS-G 审计 Batch C）：对齐 sl_dlss_g.h 非呈现队列输入修改契约。
                                // 在 v_post Signal 前按需对 Streamline inputsProcessingCompletionFence 插 GPU Wait，
                                // 通过既有 v_post（Q3->Q0）围栏把输入读取完成依赖自然传递给 D3D11（零 CPU 停顿）。
                                if (m_streamline_mode && SUCCEEDED(hr) &&
                                    m_cb.streamline.query_inputs_completion_fence != nullptr)
                                {
                                    void *raw_inputs_fence = nullptr;
                                    std::uint64_t inputs_fence_val = 0u;
                                    if (m_cb.streamline.query_inputs_completion_fence(
                                            m_cb.streamline.user, this, raw_inputs_fence,
                                            inputs_fence_val) &&
                                        raw_inputs_fence != nullptr && inputs_fence_val != 0u)
                                    {
                                        ComPtr<ID3D12Fence> inputs_fence;
                                        if (SUCCEEDED(se_qi_d3d12_fence(
                                                raw_inputs_fence, &inputs_fence)) &&
                                            inputs_fence)
                                        {
                                            const UINT64 comp = inputs_fence->GetCompletedValue();
                                            if (is_fence_wait_needed(comp, inputs_fence_val))
                                            {
                                                const HRESULT w_hr = m_present_queue->Wait(
                                                    inputs_fence.Get(), inputs_fence_val);
                                                static std::atomic<bool> s_inputs_wait_logged { false };
                                                if (!s_inputs_wait_logged.exchange(
                                                        true, std::memory_order_relaxed) &&
                                                    m_cb.log)
                                                {
                                                    m_cb.log(
                                                        "d3d12_proxy dlssg_inputs_fence_wait val=" +
                                                        std::to_string(inputs_fence_val) +
                                                        " comp=" + std::to_string(comp) +
                                                        " hr=" + std::to_string(
                                                            static_cast<long>(w_hr)));
                                                }
                                                if (FAILED(w_hr) && m_cb.log)
                                                {
                                                    static std::atomic<std::uint32_t>
                                                        s_inputs_wait_fail { 0u };
                                                    const std::uint32_t n =
                                                        s_inputs_wait_fail.fetch_add(
                                                            1u, std::memory_order_relaxed) +
                                                        1u;
                                                    if (n <= 4u || (n % 256u) == 0u)
                                                    {
                                                        m_cb.log(
                                                            "d3d12_proxy dlssg_inputs_fence_wait_failed n=" +
                                                            std::to_string(n) + " hr=" +
                                                            std::to_string(
                                                                static_cast<long>(w_hr)));
                                                    }
                                                }
                                            }
                                        }
                                        // inputs_fence 在本作用域末尾立即 Release，不跨帧持有 Streamline 内部围栏引用。
                                    }
                                }

                                // Present 返回后（仍持锁，均为非阻塞提交）：先无条件消费本帧 saw_midframe，
                                // 避免单次 3D 帧标志粘滞到纯 UI 帧，再由纯逻辑策略决定延迟等待或立即等待。
                                const bool saw_midframe =
                                    m_midframe_seen_this_frame.exchange(false, std::memory_order_acq_rel);
                                const UINT64 next_v_post = ++m_d12_fence_val;
                                const bool v_post_signaled =
                                    SUCCEEDED(m_present_queue->Signal(m_fence12_d12.Get(), next_v_post));
                                if (v_post_signaled)
                                {
                                    slot.fence_value = next_v_post;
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
                                const UINT64 completed_d12 = m_fence12_d12->GetCompletedValue();
                                const SyncPostWaitDecision wait_dec = decide_sync_post_wait(
                                    m_ffx_fg_mode && run_fg,
                                    m_streamline_mode,
                                    saw_midframe,
                                    v_post_signaled,
                                    v2,
                                    next_v_post,
                                    completed_d12);
                                switch (wait_dec.action)
                                {
                                    case SyncPostWaitAction::None:
                                        m_pending_bb_wait_v2.store(0, std::memory_order_release);
                                        if (v_post_signaled)
                                            v_post = next_v_post;
                                        break;
                                    case SyncPostWaitAction::DeferToMidframe:
                                        // 2026-12-31（延迟同步 Present 跨 API 围栏等待）：
                                        // 仅 mode=sync 与 ffx_fg 将 v2 等待延后至下一帧 ffx::dispatch() 后；
                                        // mode=streamline 已在 Present 内立即等待 next_v_post，不进入此分支。
                                        m_pending_bb_wait_v2.store(
                                            wait_dec.target_fence, std::memory_order_release);
                                        if (v_post_signaled)
                                            v_post = next_v_post;
                                        break;
                                    case SyncPostWaitAction::WaitImmediate:
                                        m_pending_bb_wait_v2.store(0, std::memory_order_release);
                                        if (SUCCEEDED(m_d11_ctx4->Wait(
                                                m_fence11_d12.Get(), wait_dec.target_fence)))
                                        {
                                            if (v_post_signaled)
                                                v_post = next_v_post;
                                        }
                                        else
                                        {
                                            if (wait_idle_locked() && v_post_signaled)
                                                v_post = next_v_post;
                                            static std::atomic<std::uint32_t> s_wait_vpost_fail { 0 };
                                            const std::uint32_t n =
                                                s_wait_vpost_fail.fetch_add(
                                                    1, std::memory_order_relaxed) + 1;
                                            if (m_cb.log && (n <= 4u || (n % 256u) == 0u))
                                                m_cb.log("d3d12_proxy wait_vpost_failed n=" +
                                                         std::to_string(n));
                                        }
                                        break;
                                    case SyncPostWaitAction::WaitIdleFallback:
                                        m_pending_bb_wait_v2.store(0, std::memory_order_release);
                                        (void)wait_idle_locked();
                                        break;
                                }
                                if (m_cb.log && m_present_log_count < 3)
                                {
                                    ++m_present_log_count;
                                    m_cb.log("d3d12_proxy_present n=" +
                                             std::to_string(m_present_log_count) +
                                             " sync=" + std::to_string(eff_sync_interval) +
                                             " in_flags=" + std::to_string(flags) +
                                             " eff_flags=" + std::to_string(eff_flags) +
                                             " fs=" + std::to_string(
                                                 m_fullscreen.load(std::memory_order_acquire) ? 1 : 0) +
                                             " mode=" + (m_streamline_mode ? "streamline" :
                                                         (m_ffx_fg_mode ? "ffx_fg" : "sync")) +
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
                                (m_streamline_mode ? "streamline" :
                                 (m_ffx_fg_mode ? "ffx_fg" : "sync")) +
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
                return hr;
            }

            // 2026-12-24（Perf #7，对齐 7645280）：FFX FG 专用异步 Present 主线程路径。
            // 主线程仅做 end_sdr_ui_redirect + Signal(v1) + 入队（不再立即 Flush）；等待 v1 与 D3D12 拷贝/PrepareV2/Present
            // 全部交给工作线程，消除已结束帧的 Dxgkrnl Present 3-10 ms 抖动尖峰。
            // 2026-12-27（DLSS-G Phase 0）：异步呈现队列背压等待移出 m_mutex（仅持 m_queue_mutex）。
            // 谓词同时覆盖 g_exiting / m_torn_down，防止退出期 worker 直接返回导致永久阻塞。
            // 注：DXGI Present 按规范为单线程调用；即便极端情况下多线程并发等待，4 槽命令环与 HUDLess 环亦可兜底。
            enum class QueueSlotWaitResult : std::uint8_t
            {
                Ready = 0,
                Stopped = 1,
                ExitingOrTornDown = 2,
            };

            QueueSlotWaitResult wait_for_present_queue_slot_unlocked()
            {
                std::unique_lock<std::mutex> qlock(m_queue_mutex);
                m_space_cv.wait(qlock, [this]() {
                    const std::size_t pending = m_present_jobs.size() + (m_worker_busy ? 1u : 0u);
                    return m_worker_stop.load(std::memory_order_acquire) ||
                           m_torn_down.load(std::memory_order_acquire) ||
                           g_exiting.load(std::memory_order_acquire) ||
                           pending < k_max_pending_presents;
                });
                if (m_torn_down.load(std::memory_order_acquire) ||
                    g_exiting.load(std::memory_order_acquire))
                    return QueueSlotWaitResult::ExitingOrTornDown;
                if (m_worker_stop.load(std::memory_order_acquire))
                    return QueueSlotWaitResult::Stopped;
                return QueueSlotWaitResult::Ready;
            }

            HRESULT present_ffx_fg_async(
                UINT sync_interval, UINT flags,
                const DXGI_PRESENT_PARAMETERS *params, bool use_present1)
            {
                if (m_torn_down.load(std::memory_order_acquire) ||
                    g_exiting.load(std::memory_order_acquire))
                    return S_OK;
                if ((flags & DXGI_PRESENT_TEST) != 0)
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (!m_real_sc)
                        return E_FAIL;
                    drain_present_thread_locked();
                    return use_present1
                        ? m_real_sc->Present1(0, DXGI_PRESENT_TEST, params)
                        : m_real_sc->Present(0, DXGI_PRESENT_TEST);
                }

                // 2026-12-27（DLSS-G Phase 0）：背压等待置于 on_sync_present_pre 与 SyncPostGuard 之前，
                // 避免退出/销毁返回 S_OK 时误触发未配对 Reflex post 回调与 Anti-Lag 2 更新，也不污染 Present 计时。
                const QueueSlotWaitResult slot_wait = wait_for_present_queue_slot_unlocked();
                if (slot_wait == QueueSlotWaitResult::ExitingOrTornDown)
                    return S_OK;
                if (slot_wait == QueueSlotWaitResult::Stopped)
                {
                    m_fg_presenting_gen.store(false, std::memory_order_release);
                    return E_FAIL;
                }

                // 2026-12-23（NgxReflex 默认挂载）：非 Streamline 路径在锁外预先激活/发送 Reflex 帧起始标记。
                if (!m_streamline_mode && m_cb.on_sync_present_pre != nullptr && m_d12_dev)
                    m_cb.on_sync_present_pre(this, m_d12_dev.Get());

                HRESULT hr = S_OK;
            struct SyncPostGuard
            {
                SwapChainProxy *self;
                HRESULT *hr_value;
                ~SyncPostGuard()
                {
                    if (!self->m_streamline_mode && self->m_cb.on_sync_present_post != nullptr)
                        self->m_cb.on_sync_present_post(
                            self, static_cast<std::int32_t>(*hr_value));
                    // 2026-12-25（Feat #1）：主线程已释放 m_mutex 且 Present 已返回，
                    // 插入 AMD Anti-Lag 2 低延迟同步延时（稳态仅传 nullptr）。
                    if (!self->m_streamline_mode && SUCCEEDED(*hr_value) &&
                        !self->m_torn_down.load(std::memory_order_acquire) &&
                        !g_exiting.load(std::memory_order_acquire))
                    {
                        amd_antilag2::dx12_update(
                            self->m_al2_dx12, true, self->m_cb.antilag2_max_fps);
                    }
                }
            } sync_post_guard { this, &hr };

                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_torn_down.load(std::memory_order_acquire) ||
                    g_exiting.load(std::memory_order_acquire))
                {
                    hr = S_OK;
                    return hr;
                }
                if (m_worker_stop.load(std::memory_order_acquire) || !m_async_present_active)
                {
                    m_fg_presenting_gen.store(false, std::memory_order_release);
                    hr = E_FAIL;
                    return hr;
                }
                if (!m_real_sc || !m_present_queue || !m_fence12_d11 || !m_fence11_d11 ||
                    !m_fence12_d12 || !m_fence11_d12 || !m_d11_ctx || !m_d11_ctx4 ||
                    !m_bb_d11 || !m_bb_d12 || m_real_bbs.empty())
                {
                    hr = E_FAIL;
                    return hr;
                }

                // 2026-12-20（复审 MAJOR-1）：异步 Present 失败通过 m_last_present_hr 回传本帧，不跨帧重复上报。
                const HRESULT prev_hr = m_last_present_hr.exchange(S_OK, std::memory_order_acq_rel);
                if (FAILED(prev_hr))
                {
                    hr = prev_hr;
                    return hr;
                }

#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                if (m_ffx_fg_mode && m_fg_version_switch_pending.exchange(false, std::memory_order_acq_rel))
                {
                    {
                        std::lock_guard<std::mutex> vlock(m_fg_ver_mutex);
                        m_fg_target_version = m_fg_pending_version;
                    }
                    drain_present_thread_locked();
                    destroy_fg_context_locked();
                    m_fg_ctx_failed = false;
                    m_fg_active.store(m_fg_sc_active || m_fg_direct_dispatch, std::memory_order_release);
                    if (m_cb.log)
                        m_cb.log("d3d12_proxy_fg live_version_switch target=" + m_fg_target_version);
                }
                // 2026-12-23（FFX FG 重塑）：首次真实 Present 时按最终尺寸/HDR 状态懒建 FG 上下文。
                if (m_ffx_fg_mode && (m_fg_sc_active || m_fg_direct_dispatch) &&
                    m_fg_ctx == nullptr && !m_fg_ctx_failed)
                {
                    drain_present_thread_locked();
                    if (!create_fg_context_locked(m_display_w, m_display_h, m_real_format,
                                                  m_hdr10.load(std::memory_order_acquire)))
                    {
                        m_fg_ctx_failed = true;
                        refresh_fg_sep_ui_ready_locked();
                    }
                }
#endif

                // 2026-12-24（Perf #4）：兜底消费残留的延迟 v2（3D 帧切入纯 UI 帧跳过 ffx::dispatch 时），
                // 在 Signal(v1) 前保证上一帧共享后缓冲拷贝已完成。
                const UINT64 leftover_v2 = m_pending_bb_wait_v2.exchange(0, std::memory_order_acq_rel);
                if (leftover_v2 != 0 && m_fence12_d12->GetCompletedValue() < leftover_v2)
                {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    m_prof_entry_fallback_wait_hits.fetch_add(1, std::memory_order_relaxed);
#endif
                    if (FAILED(m_d11_ctx4->Wait(m_fence11_d12.Get(), leftover_v2)))
                    {
                        hr = E_FAIL;
                        return hr;
                    }
                }

                // 2026-12-23（SDR 独立 UI 重定向）：Signal(v1) 前收尾离屏 UI RT 并恢复 BlendState，
                // 确保 D3D11 对 m_ui_d11[slot] 的写入在 v1 围栏前全部落盘。
                end_sdr_ui_redirect_locked(m_d11_ctx.Get());
                render_osd_before_signal_v1_locked(nullptr);

                // 2026-12-24（Perf #7）：背压等待已于加锁前在 wait_for_present_queue_slot_unlocked() 完成，
                // 此处仅保留停止态快检，避免持 m_mutex 阻塞等待 m_space_cv。
                if (m_worker_stop.load(std::memory_order_acquire))
                {
                    m_fg_presenting_gen.store(false, std::memory_order_release);
                    hr = E_FAIL;
                    return hr;
                }

                const UINT64 v1 = ++m_d11_fence_val;
                const UINT64 v2 = ++m_d12_fence_val;
                if (FAILED(m_d11_ctx4->Signal(m_fence11_d11.Get(), v1)))
                {
                    m_fg_presenting_gen.store(false, std::memory_order_release);
                    hr = E_FAIL;
                    return hr;
                }
                // 2026-12-24（Perf #7）：对齐 7645280，主线程不在 Signal(v1) 后立刻 Flush，
                // 避免阻塞主线程 D3D11 下一帧提交。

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

                if (m_ffx_fg_mode)
                {
                    m_hdr_post_capture_watch.store(false, std::memory_order_release);
                    const bool hdr_reshade_bb_dirty =
                        m_hdr_post_capture_bb_dirty.exchange(false, std::memory_order_acq_rel);
                    const bool hdr_overlay_was_holding =
                        m_hdr_overlay_hold_frames.load(std::memory_order_relaxed) > 0u;
                    if (hdr_reshade_bb_dirty)
                        m_hdr_overlay_hold_frames.store(8u, std::memory_order_release);
                    else if (hdr_overlay_was_holding)
                        m_hdr_overlay_hold_frames.fetch_sub(1u, std::memory_order_release);
                    std::lock_guard<std::mutex> fg_lock(m_fg_stage_mutex);
                    job.fg = std::move(m_staged_fg);
                    m_staged_fg = {};
                    discard_staged_nameplate_token();
                    m_hudless_armed.store(false, std::memory_order_release);
                    if (hdr_reshade_bb_dirty && job.fg.ui_scene_in_hudless)
                    {
                        job.fg.ui_scene_in_hudless = false;
                        job.fg.ui.Reset();
                        if (!m_hdr_overlay_fallback_logged.exchange(true, std::memory_order_relaxed) &&
                            m_cb.log)
                        {
                            m_cb.log("d3d12_proxy_hudless reshade_overlay_detected=1 fallback=bb_copy");
                        }
                    }
                    // 2026-12-23（Phase 2B 恢复）：若本帧既未捕获到独立 UI 也未捕获到 HUDLess 则计数诊断。
                    if (m_hudless_enabled.load(std::memory_order_acquire) &&
                        job.fg.valid && !job.fg.hudless && !job.fg.ui &&
                        !hdr_reshade_bb_dirty && !hdr_overlay_was_holding)
                    {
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
                }

                const std::uint32_t job_hudless_slot = job.fg.hudless_slot;
                if (job_hudless_slot < k_hudless_ring)
                    m_hudless_slot_v2[job_hudless_slot].store(v2, std::memory_order_release);
                {
                    std::lock_guard<std::mutex> qlock(m_queue_mutex);
                    if (m_worker_stop.load(std::memory_order_acquire))
                    {
                        m_fg_presenting_gen.store(false, std::memory_order_release);
                        hr = E_FAIL;
                        return hr;
                    }
                    m_present_jobs.push_back(std::move(job));
                }
                m_worker_cv.notify_one();

                // 2026-12-25（Perf #30，回退 Perf #9 遗留 job_uses_ring_bb 跳过）：
                // Perf #9（HDR10 295→275，+0.50 ms）、Perf #10（SDR -14 FPS）与 Perf #18（-17 FPS）均证实
                // 跳过 m_pending_bb_wait_v2 会绕开 Perf #17（ffx::dispatch() 后等待上一帧 v2）的 1 帧并发节拍，
                // 使 D3D11 提前 2 帧撞上 m_space_cv(k_max_pending_presents=2) 背压并吞掉 Perf #29 MRT 的收益。
                // 统一所有 saw_midframe 路径走 Perf #17 节拍（仍保留 m_hudless_slot_v2[slot] 按槽安全守护）。
                const bool saw_midframe =
                    m_midframe_seen_this_frame.exchange(false, std::memory_order_acq_rel);
                if (saw_midframe)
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
                        {
                            hr = E_FAIL;
                            return hr;
                        }
                    }
                }
                return hr;
            }

            HRESULT present_locked(
                UINT sync_interval, UINT flags,
                const DXGI_PRESENT_PARAMETERS *params, bool use_present1)
            {
                // 2026-12-24（Perf #5）：仅 FFX FG 模式启用异步呈现线程，其余模式保持主线程同步 Present。
                if (m_ffx_fg_mode && m_async_present_active)
                    return present_ffx_fg_async(sync_interval, flags, params, use_present1);
                return present_sync(sync_interval, flags, params, use_present1);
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
                // CAS g_active_proxy=nullptr → 锁外 on_suspend_pre("destroy") → 持锁等 GPU 空闲 →
                // 锁外 on_destroy → 释放全部资源。
                // 2026-12-31（N 卡 DLSS-G 后台/失焦挂起）：Streamline 回调同样按 was_active 守卫，
                // 旧代理延迟析构不得拆掉新活跃代理的 DLSS-G 状态（后台门控依赖活跃代理归属）。
                if (was_active && m_streamline_mode && m_streamline_ready &&
                    m_cb.streamline.on_suspend_pre != nullptr)
                {
                    m_cb.streamline.on_suspend_pre(m_cb.streamline.user, this, "destroy");
                }
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    stop_present_thread_locked();
                    (void)wait_idle_locked();
                    exit_fullscreen_if_needed_locked();
                }
                if (was_active && m_streamline_mode && m_streamline_ready &&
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
                HWND pending_boundary_hwnd = nullptr;
                DWORD pending_boundary_tid = 0;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    {
                        std::lock_guard<std::mutex> fg_lock(m_fg_stage_mutex);
                        m_staged_fg = {};
                    }
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                    // 2026-12-20（AMD SDK 关停顺序）：先永久清零 m_fg_active → 再禁并销毁 FG 上下文 → 再销毁 FG 交换链上下文 → 最后释放交换链 COM 引用。
                    m_fg_active.store(false, std::memory_order_release);
                    m_fg_presenting_gen.store(false, std::memory_order_release);
                    refresh_fg_sep_ui_ready_locked();
                    destroy_fg_context_locked();
                    destroy_fg_swapchain_context_locked();
#else
                    m_fg_presenting_gen.store(false, std::memory_order_release);
#endif
                    if (!g_exiting.load(std::memory_order_acquire))
                        discard_staged_nameplate_token();
                    destroy_release_all(&pending_boundary_hwnd, &pending_boundary_tid);
                }
                // 2026-12-31（D3D11 帧边界 Present）：在释放 m_mutex 后销毁占位 HWND，
                // 防止 DestroyWindow 派发同步窗口消息触发 m_mutex 重入。
                if (pending_boundary_hwnd != nullptr)
                {
                    if (GetCurrentThreadId() == pending_boundary_tid)
                        (void)DestroyWindow(pending_boundary_hwnd);
                    else if (m_cb.log != nullptr)
                        m_cb.log("d3d12_proxy_d11_boundary_sc destroy_hwnd_skipped cross_thread=1");
                }
            }

            // 2026-12-31（浮窗实验第 1 步）：编译期切换 1x1 占位交换链 Present 策略（1=只建链不 Present，0=逐帧 Present）。
#ifndef DX11FSRBRIDGE_D11_BOUNDARY_CREATE_ONLY
#define DX11FSRBRIDGE_D11_BOUNDARY_CREATE_ONLY 1
#endif

            // 2026-12-31（D3D11 帧边界 Present）：在 init() Phase 1 锁外创建 1x1 离屏 D3D11 占位交换链，
            // 为 nvwgf2umx.dll 动态 VB/IB 重命名池提供缺失的 D3D11 Present() 帧边界。
            // 本函数禁止访问 m_mutex；经 System32 dxgi.dll 取 CreateDXGIFactory2 以绕开本桥克隆钩子。
            void create_d11_frame_boundary_swapchain_unlocked(
                ComPtr<IDXGISwapChain1> &out_sc,
                HWND &out_hwnd,
                DWORD &out_tid) const
            {
                if (!m_d11_dev)
                    return;

                HMODULE dxgi_mod = nullptr;
                wchar_t sys_dir[MAX_PATH] {};
                const UINT sys_len = GetSystemDirectoryW(sys_dir, MAX_PATH);
                if (sys_len > 0 && sys_len < MAX_PATH)
                {
                    std::wstring sys_dxgi_path(sys_dir, sys_len);
                    if (!sys_dxgi_path.empty() && sys_dxgi_path.back() != L'\\')
                        sys_dxgi_path.push_back(L'\\');
                    sys_dxgi_path += L"dxgi.dll";
                    dxgi_mod = GetModuleHandleW(sys_dxgi_path.c_str());
                }
                if (dxgi_mod == nullptr)
                    dxgi_mod = GetModuleHandleW(L"dxgi.dll");

                using CreateDXGIFactory2Fn = HRESULT (WINAPI *)(UINT, REFIID, void **);
                const auto create_f2 = (dxgi_mod != nullptr)
                    ? reinterpret_cast<CreateDXGIFactory2Fn>(
                          GetProcAddress(dxgi_mod, "CreateDXGIFactory2"))
                    : nullptr;
                if (create_f2 == nullptr)
                {
                    if (m_cb.log)
                        m_cb.log("d3d12_proxy_d11_boundary_sc ok=0 hr=0 stage=get_proc");
                    return;
                }

                ComPtr<IDXGIFactory2> fresh_factory;
                const HRESULT fhr = create_f2(0, IID_PPV_ARGS(&fresh_factory));
                if (FAILED(fhr) || !fresh_factory)
                {
                    if (m_cb.log)
                    {
                        m_cb.log("d3d12_proxy_d11_boundary_sc ok=0 stage=factory hr=" +
                                 std::to_string(static_cast<long>(FAILED(fhr) ? fhr : E_FAIL)));
                    }
                    return;
                }

                // 永不调用 ShowWindow，避免抢焦点、入任务栏或影响主窗口全屏/DWM 合成。
                HWND hw = CreateWindowExW(
                    WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"", WS_POPUP,
                    0, 0, 1, 1, nullptr, nullptr, nullptr, nullptr);
                if (hw == nullptr)
                {
                    if (m_cb.log)
                    {
                        m_cb.log("d3d12_proxy_d11_boundary_sc ok=0 stage=hwnd err=" +
                                 std::to_string(GetLastError()));
                    }
                    return;
                }

                DXGI_SWAP_CHAIN_DESC1 bd {};
                bd.Width = 1;
                bd.Height = 1;
                bd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                bd.Stereo = FALSE;
                bd.SampleDesc = { 1, 0 };
                bd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                bd.BufferCount = 1;
                bd.Scaling = DXGI_SCALING_STRETCH;
                bd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
                bd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
                bd.Flags = 0;

                ComPtr<IDXGISwapChain1> sc;
                const HRESULT schr = fresh_factory->CreateSwapChainForHwnd(
                    m_d11_dev.Get(), hw, &bd, nullptr, nullptr, &sc);
                if (FAILED(schr) || !sc)
                {
                    (void)DestroyWindow(hw);
                    if (m_cb.log)
                    {
                        m_cb.log("d3d12_proxy_d11_boundary_sc ok=0 hr=" +
                                 std::to_string(static_cast<long>(FAILED(schr) ? schr : E_FAIL)));
                    }
                    return;
                }

                (void)fresh_factory->MakeWindowAssociation(
                    hw, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_PRINT_SCREEN);
                out_sc = std::move(sc);
                out_hwnd = hw;
                out_tid = GetCurrentThreadId();
                if (m_cb.log)
                {
                    const bool reshade_wrap = is_reshade_com_object(out_sc.Get());
#if DX11FSRBRIDGE_D11_BOUNDARY_CREATE_ONLY
                    m_cb.log(std::string("d3d12_proxy_d11_boundary_sc ok=1 mode=discard_1x1 policy=create_only streamline=") +
                             (m_streamline_mode ? "1" : "0") +
                             " reshade_wrap=" + (reshade_wrap ? "1" : "0"));
#else
                    m_cb.log(std::string("d3d12_proxy_d11_boundary_sc ok=1 mode=discard_1x1 policy=every_frame streamline=") +
                             (m_streamline_mode ? "1" : "0") +
                             " reshade_wrap=" + (reshade_wrap ? "1" : "0"));
#endif
                }
            }

            // 2026-12-31（D3D11 帧边界 Present）：mode=sync 与 mode=streamline 下的非阻塞 1x1 占位 Present 钩点；
            // 受 DX11FSRBRIDGE_D11_BOUNDARY_CREATE_ONLY 控制（默认 1 时只建链、直接返回并跳过全部占位 Present()）。
            void present_d11_frame_boundary_locked()
            {
#if DX11FSRBRIDGE_D11_BOUNDARY_CREATE_ONLY
                return;
#else
                if (m_ffx_fg_mode || !m_d11_frame_boundary_sc)
                    return;
                const HRESULT phr = m_d11_frame_boundary_sc->Present(0, DXGI_PRESENT_DO_NOT_WAIT);
                if (SUCCEEDED(phr) || phr == DXGI_ERROR_WAS_STILL_DRAWING)
                {
                    if (!m_d11_frame_boundary_first_present_logged && m_cb.log)
                    {
                        m_d11_frame_boundary_first_present_logged = true;
                        m_cb.log("d3d12_proxy_d11_boundary_sc first_present hr=" +
                                 std::to_string(static_cast<long>(phr)));
                    }
                    if (phr == DXGI_STATUS_OCCLUDED &&
                        !m_d11_frame_boundary_occluded_logged && m_cb.log)
                    {
                        m_d11_frame_boundary_occluded_logged = true;
                        m_cb.log("d3d12_proxy_d11_boundary_sc occluded=1 hr=" +
                                 std::to_string(static_cast<long>(phr)));
                    }
                    return;
                }
                // 失败（含 DEVICE_REMOVED / DEVICE_RESET / DEVICE_HUNG）立即停用并保留 hwnd 供 destroy() 锁外销毁。
                m_d11_frame_boundary_sc.Reset();
                if (!m_d11_frame_boundary_disabled_logged && m_cb.log)
                {
                    m_d11_frame_boundary_disabled_logged = true;
                    m_cb.log("d3d12_proxy_d11_boundary_sc disabled hr=" +
                             std::to_string(static_cast<long>(phr)));
                }
#endif
            }

            void exit_fullscreen_if_needed_locked()
            {
                if (!m_real_sc)
                    return;
                const bool hwnd_valid = (m_hwnd == nullptr || IsWindow(m_hwnd) != FALSE);
                bool need_exit = m_fullscreen.exchange(false, std::memory_order_acq_rel);
                StateCallLockOwnerScope state_call_owner(this);
                if (!need_exit && hwnd_valid)
                {
                    BOOL cur_fs = FALSE;
                    if (SUCCEEDED(m_real_sc->GetFullscreenState(&cur_fs, nullptr)) && cur_fs != FALSE)
                        need_exit = true;
                }
                if (need_exit && hwnd_valid)
                    (void)m_real_sc->SetFullscreenState(FALSE, nullptr);
            }

            void destroy_release_all(HWND *out_boundary_hwnd = nullptr, DWORD *out_boundary_tid = nullptr)
            {
                // 2026-12-27（稳定性硬化）：若 wait_idle_locked() 未排空且围栏仍落后，
                // 释放资源前由 CPU 侧推进 m_fence12_d12 解开可能残留的 D3D11 GPU Wait。
                if (m_fence12_d12 &&
                    is_fence_wait_needed(m_fence12_d12->GetCompletedValue(), m_d12_fence_val))
                {
                    const UINT64 target = (std::min)(
                        UINT64_MAX - 1u, (std::max)(m_d12_fence_val, k_shutdown_fence_sentinel));
                    (void)m_fence12_d12->Signal(target);
                }
                // 2026-12-21（子资源先于设备释放）：先释放依赖 m_d12_dev 的子对象（命令槽、
                // 围栏），再释放 m_real_sc / m_present_queue / m_proxy_factory /
                // m_d12_dev_proxy / m_d12_dev，避免 D3D12 设备先归零导致子对象析构访问失效设备。
                release_backbuffers_locked();
                {
                    std::lock_guard<std::mutex> qlock(m_queue_mutex);
                    m_present_jobs.clear();
                }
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
                    slot.direct_real_list.Reset();
                    slot.direct_real_allocator.Reset();
                    slot.direct_local_real.Reset();
                    slot.direct_slot_fence_val = 0;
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
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                m_direct_slot_fence.Reset();
                m_direct_slot_fence_val = 0;
#endif
                for (std::atomic<UINT64> &sv : m_hudless_slot_v2)
                    sv.store(0, std::memory_order_release);
                m_hudless_yflip_ps.Reset();
                m_hudless_ui_mrt_ps.Reset();
                m_mrt_opaque_bs.Reset();
                m_ui_cb.Reset();
                clear_hdr_mrt_caches();
                m_sdr_ui_shadow_cache.clear();
                m_d11_fence_val = 0;
                m_d12_fence_val = 0;
                // 2026-12-25（Feat #1）：释放 AMD Anti-Lag 2 前先清 FFX 交换链私有数据（m_real_sc 仍存活）。
                amd_antilag2::dx12_deinit(m_al2_dx12, m_real_sc.Get());
                if (m_real_sc)
                {
                    // 2026-12-27（安全审查修复）：Streamline 模式下退出全屏已前移至 slShutdown() 之前；
                    // 非 Streamline 模式仍在此持重入守卫兜底退出独占全屏。
                    if (!m_streamline_mode)
                        exit_fullscreen_if_needed_locked();
                    m_real_sc.Reset();
                }
                m_present_queue.Reset();
                m_proxy_factory.Reset();
                m_d12_dev_proxy.Reset();
                m_d12_dev.Reset();
                // 2026-12-31（D3D11 帧边界 Present）：在释放 m_d11_ctx4 / m_d11_dev 之前释放占位交换链；
                // hwnd/tid 经出参交给 destroy() 在释放 m_mutex 后销毁。shutdown_before_process_exit_member()
                // 在 g_exiting 为 true 时直接无参调用本函数（刻意跳过 DestroyWindow，由 OS 进程回收）。
                m_d11_frame_boundary_sc.Reset();
                if (out_boundary_hwnd != nullptr)
                    *out_boundary_hwnd = m_d11_frame_boundary_hwnd;
                if (out_boundary_tid != nullptr)
                    *out_boundary_tid = m_d11_frame_boundary_hwnd_tid;
                m_d11_frame_boundary_hwnd = nullptr;
                m_d11_frame_boundary_hwnd_tid = 0;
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
                // 2026-12-24（Perf #5，loader-lock 安全）：仅置停机标志，不 join / 不 CloseHandle / 不取锁。
                m_worker_stop.store(true, std::memory_order_release);
                m_fg_presenting_gen.store(false, std::memory_order_release);
                m_hdr_overlay_hold_frames.store(0u, std::memory_order_release);
                m_fg_sep_ui_ready_fast.store(false, std::memory_order_release);
                m_staged_nameplate_token.store(0, std::memory_order_release);
                clear_hdr_mrt_caches();
                m_async_present_active = false;
                // 2026-12-25（Feat #1）：loader-lock 安全，仅清 AMD Anti-Lag 2 指针/标志（零 COM Release）。
                amd_antilag2::dx12_detach_on_exit(m_al2_dx12);
                m_worker_thread = nullptr;
                m_v1_event = nullptr;
                m_stop_event = nullptr;
                for (PresentJob &job : m_present_jobs)
                {
                    (void)job.fg.depth.Detach();
                    (void)job.fg.motion_vectors.Detach();
                    (void)job.fg.hudless.Detach();
                    (void)job.fg.ui.Detach();
                    (void)job.fg.upscale_fence.Detach();
                }
                m_present_jobs.clear();
                (void)m_d11_dev.Detach();
                (void)m_d11_dev5.Detach();
                (void)m_d11_ctx.Detach();
                (void)m_d11_ctx4.Detach();
                // 2026-12-31（D3D11 帧边界 Present）：loader-lock 安全，仅 Detach 并清零（零 Release、零 DestroyWindow）。
                (void)m_d11_frame_boundary_sc.Detach();
                m_d11_frame_boundary_hwnd = nullptr;
                m_d11_frame_boundary_hwnd_tid = 0;
                (void)m_d12_dev.Detach();
                (void)m_d12_dev_proxy.Detach();
                (void)m_present_queue.Detach();
                (void)m_proxy_factory.Detach();
                (void)m_real_sc.Detach();
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
                (void)m_fg_interp_out.Detach();
                (void)m_direct_slot_fence.Detach();
#endif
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
                    (void)m_hudless_rtv[i].Detach();
                    (void)m_hudless_d12[i].Detach();
                    (void)m_hudless_d11[i].Detach();
                    (void)m_ui_rtv[i].Detach();
                    (void)m_ui_d12[i].Detach();
                    (void)m_ui_d11[i].Detach();
                }
                (void)m_hudless_yflip_ps.Detach();
                (void)m_hudless_ui_mrt_ps.Detach();
                (void)m_mrt_opaque_bs.Detach();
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
                    (void)slot.direct_real_list.Detach();
                    (void)slot.direct_real_allocator.Detach();
                    (void)slot.direct_local_real.Detach();
                    slot.direct_slot_fence_val = 0;
#endif
                    slot.event = nullptr;
                    slot.fence_value = 0;
                }
                m_idle_event = nullptr;
            }

            // 2026-12-27（FrameLatency 所有权守卫）：单次限频日志（无锁调用）。
            // mode= 口径：streamline / ffx_fg / proxy（对应 init() 非 FG 同步路径）。
            // 加 try/catch 保护 noexcept 边界，避免 std::string 分配或日志回调异常触发 std::terminate()。
            void log_frame_latency_blocked_once(std::atomic<bool> &flag, const char *api, UINT val) noexcept
            {
                if (!m_cb.log || g_exiting.load(std::memory_order_acquire))
                    return;
                if (flag.exchange(true, std::memory_order_relaxed))
                    return;
                try
                {
                    m_cb.log(
                        std::string("d3d12_proxy frame_latency_blocked api=") + api +
                        " val=" + std::to_string(val) +
                        " mode=" + (m_streamline_mode ? "streamline" : (m_ffx_fg_mode ? "ffx_fg" : "proxy")) +
                        " req_flags=" + std::to_string(m_game_req_flags));
                }
                catch (...)
                {
                }
            }

            std::atomic<ULONG> m_ref { 1 };
            std::atomic<bool> m_torn_down { false };
            // 2026-12-27（FrameLatency 所有权守卫）：建链期不可变标志与三路独立单次日志开关。
            bool m_game_requested_waitable = false;
            UINT m_game_req_flags = 0;
            std::atomic<bool> m_fl_set_logged { false };
            std::atomic<bool> m_fl_get_logged { false };
            std::atomic<bool> m_fl_waitable_logged { false };
            std::mutex m_mutex;
            ComPtr<ID3D11Device> m_d11_dev;
            ComPtr<ID3D11Device5> m_d11_dev5;
            ComPtr<ID3D11DeviceContext> m_d11_ctx;
            ComPtr<ID3D11DeviceContext4> m_d11_ctx4;
            // 2026-12-31（D3D11 帧边界 Present：1x1 离屏占位交换链）：
            // 在 mode=sync 与 mode=streamline（!m_ffx_fg_mode）创建；是否每帧 Present() 受
            // DX11FSRBRIDGE_D11_BOUNDARY_CREATE_ONLY 控制（默认 1 时只建链、跳过全部占位 Present()）。
            ComPtr<IDXGISwapChain1> m_d11_frame_boundary_sc;
            HWND m_d11_frame_boundary_hwnd = nullptr;
            DWORD m_d11_frame_boundary_hwnd_tid = 0;
            bool m_d11_frame_boundary_first_present_logged = false;
            bool m_d11_frame_boundary_occluded_logged = false;
            bool m_d11_frame_boundary_disabled_logged = false;
            ComPtr<ID3D12Device> m_d12_dev;
            ComPtr<ID3D12Device> m_d12_dev_proxy;
            ComPtr<ID3D12CommandQueue> m_present_queue;
            ComPtr<IDXGIFactory2> m_proxy_factory;
            ComPtr<IDXGISwapChain4> m_real_sc;
            std::vector<ComPtr<ID3D12Resource>> m_real_bbs;
            ComPtr<ID3D11Texture2D> m_bb_d11;
            ComPtr<ID3D12Resource> m_bb_d12;
            // 2026-12-25（Feat #1）：AMD Anti-Lag 2 DX12 运行时状态（非 Streamline 且启用时初始化）。
            amd_antilag2::Dx12State m_al2_dx12 {};
            bool m_streamline_mode = false;
            bool m_ffx_fg_mode = false;
            bool m_streamline_ready = false;
            bool m_init_ok = false;
            bool m_on_destroy_called = false;
            bool m_in_resize_buffers = false;
            std::uint32_t m_present_log_count = 0;
            int m_last_logged_color_space = -1;
            ComPtr<ID3D12Fence> m_fence12_d11;
            ComPtr<ID3D11Fence> m_fence11_d11;
            UINT64 m_d11_fence_val = 0;
            ComPtr<ID3D12Fence> m_fence12_d12;
            ComPtr<ID3D11Fence> m_fence11_d12;
            UINT64 m_d12_fence_val = 0;
            // 2026-12-24（Perf #4）：延迟至下一帧 on_midframe_before_backbuffer_write() 等待的 D3D11 v2 围栏值。
            std::atomic<UINT64> m_pending_bb_wait_v2 { 0 };
            // 2026-12-24（Perf #5，对齐 7645280/2e7c0b9）：FFX FG 专用异步 Present 线程与队列状态。
            bool m_async_present_active = false;
            HANDLE m_v1_event = nullptr;
            HANDLE m_stop_event = nullptr;
            HANDLE m_worker_thread = nullptr;
            std::mutex m_queue_mutex;
            std::condition_variable m_worker_cv;
            std::condition_variable m_space_cv;
            std::deque<PresentJob> m_present_jobs;
            bool m_worker_busy = false;
            std::atomic<bool> m_worker_stop { false };
            std::atomic<HRESULT> m_last_present_hr { S_OK };
            std::atomic<bool> m_midframe_seen_this_frame { false };
            // 2026-12-24（Perf #7，对齐 7645280）：恢复 2 个在途任务上限，并移除 Perf #5 在 Signal(v1) 后额外 Flush()
            // 与 Present() 后追加 m_present_queue->Signal(v_post)；Perf #5B 降至 1 与 Perf #6 主线程 CPU 等 v1 均已证伪。
            static constexpr std::size_t k_max_pending_presents = 2;
            // 2026-12-24（Perf #7）：恢复 FFX FG 异步 Present 工作线程为默认路径，对齐 7645280（~360 FPS，无 200 ms 卡顿）。
            static constexpr bool k_enable_ffx_fg_async_present_thread = true;
            // 2026-12-24（Perf #14，零拷贝 UI）：直接将 4 槽共享 m_ui_d12[slot] 注册给 FFX 合成，
            // 省去 4x33 MB 显存与每帧 4K CopyResource（66 MB/帧 + 4 条屏障）；若驱动直采异常可切回 true。
            static constexpr bool k_enable_fg_local_ui_copy = false;
            HANDLE m_idle_event = nullptr;
            std::array<CmdSlot, 4> m_slots {};
            std::uint32_t m_cursor = 0;
            DXGI_SWAP_CHAIN_DESC1 m_game_desc1 {};
            HWND m_hwnd = nullptr;
            // 2026-12-31（N 卡 DLSS-G 后台/失焦挂起）：-1=未判定，0=前台，1=后台；仅活跃代理的
            // present_sync 读写，只在状态变化时回调上层并写代理日志，前台稳态不产生日志。
            std::atomic<int> m_streamline_bg { -1 };
            // 2026-12-31：上一次 Streamline 非 TEST Present 的 GetTickCount64()，用于检测长间隔重置。
            std::atomic<ULONGLONG> m_last_streamline_present_ms { 0 };
            bool m_allow_tearing = false;
            std::atomic<bool> m_fullscreen { false };
            bool m_has_last_resized_fullscreen = false;
            bool m_last_resized_fullscreen = false;
            bool m_has_game_color_space = false;
            DXGI_COLOR_SPACE_TYPE m_game_color_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
            std::atomic<bool> m_vsync_clamp_logged { false };
            std::atomic<bool> m_hdr10 { false };
            std::atomic<bool> m_fg_active { false };
            // 2026-12-25（OSD/FPS 浮窗 FG 呈现帧率检测）：置于 HAS_FFX_FRAMEGEN 宏外，
            // 与 m_fg_active 同步反映本帧 ffxConfigure 是否真正激活插帧呈现。
            std::atomic<bool> m_fg_presenting_gen { false };
            std::atomic<UINT64> m_fg_submitted_frame_id { 0 };
            std::atomic<UINT64> m_fg_last_ok_cb_frame_id { 0 };
            std::atomic<std::uint32_t> m_fg_last_ok_cb_num_gen { 0 };
            UINT m_display_w = 0;
            UINT m_display_h = 0;
            DXGI_FORMAT m_real_format = DXGI_FORMAT_UNKNOWN;
            RetainedFgFrame m_staged_fg {};
            std::mutex m_fg_stage_mutex;
            static constexpr std::size_t k_hudless_ring = 4;
            std::array<ComPtr<ID3D11Texture2D>, k_hudless_ring> m_hudless_d11 {};
            std::array<ComPtr<ID3D11RenderTargetView>, k_hudless_ring> m_hudless_rtv {};
            std::array<ComPtr<ID3D12Resource>, k_hudless_ring> m_hudless_d12 {};
            ComPtr<ID3D11PixelShader> m_hudless_yflip_ps;
            ComPtr<ID3D11BlendState> m_mrt_opaque_bs;
            // 2026-12-25（Perf #32）：HDR10 抓帧路径轻量 COM 指针缓存（不持强引用，仅比对当前帧实得指针身份）。
            struct HdrSrv1CacheEntry
            {
                ID3D11ShaderResourceView *srv = nullptr;
                bool match = false;
                DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
            };
            struct HdrSrv0CacheEntry
            {
                ID3D11ShaderResourceView *srv = nullptr;
                bool match = false;
                bool is_srgb = false;
                DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
            };
            std::array<HdrSrv1CacheEntry, 2> m_hdr_srv1_cache {};
            std::uint32_t m_hdr_srv1_cache_cursor = 0;
            std::array<HdrSrv0CacheEntry, 2> m_hdr_srv0_cache {};
            std::uint32_t m_hdr_srv0_cache_cursor = 0;
            ID3D11Buffer *m_hdr_cached_cb0 = nullptr;
            bool m_hdr_cached_cb0_ok = false;
            ID3D11Buffer *m_hdr_cached_cb13 = nullptr;
            bool m_hdr_cached_cb13_ok = false;
            ID3D11BlendState *m_hudless_cached_opaque_bs = nullptr;

            void clear_hdr_mrt_caches() noexcept
            {
                for (HdrSrv1CacheEntry &e : m_hdr_srv1_cache)
                    e = {};
                m_hdr_srv1_cache_cursor = 0;
                for (HdrSrv0CacheEntry &e : m_hdr_srv0_cache)
                    e = {};
                m_hdr_srv0_cache_cursor = 0;
                m_hdr_cached_cb0 = nullptr;
                m_hdr_cached_cb0_ok = false;
                m_hdr_cached_cb13 = nullptr;
                m_hdr_cached_cb13_ok = false;
                m_hudless_cached_opaque_bs = nullptr;
            }

            std::uint32_t m_hudless_cursor = 0;
            // 2026-12-24（Perf #9）：4 槽 HUDLess/UI 环逐槽 D3D12 v2 围栏值。
            std::array<std::atomic<UINT64>, k_hudless_ring> m_hudless_slot_v2 {};
            std::atomic<bool> m_hudless_enabled { false };
            std::atomic<bool> m_hudless_armed { false };
            std::atomic<bool> m_hdr_post_capture_watch { false };
            std::atomic<bool> m_hdr_post_capture_bb_dirty { false };
            std::atomic<bool> m_hdr_overlay_fallback_logged { false };
            // 2026-12-24（Perf #29）：ReShade overlay 保持期（检测到 overlay 绘制后保持 8 帧走 bb_copy，防菜单闪烁）。
            std::atomic<std::uint32_t> m_hdr_overlay_hold_frames { 0 };
            std::atomic<bool> m_capturing_reshade_sc { false };
            IDXGISwapChain1 *m_captured_reshade_sc = nullptr;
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
            std::array<ComPtr<ID3D12Resource>, k_hudless_ring> m_ui_d12 {};
            ComPtr<ID3D11PixelShader> m_hudless_ui_mrt_ps;
            ComPtr<ID3D11Buffer> m_ui_cb;
            int m_ui_cb_hdr10 = -1;
            int m_ui_cb_srgb = -1;
            int m_ui_cb_flags = -1;
            bool m_ui_ring_ready = false;
            bool m_sdr_ui_ring_ready = false;
            // 2026-12-25（FFX 帧生成独立 UI 通道名牌）：无锁就绪快标志 + 暂存名牌 token（0=无）。
            std::atomic<bool> m_fg_sep_ui_ready_fast { false };
            std::atomic<std::uint32_t> m_staged_nameplate_token { 0 };
            DXGI_FORMAT m_ui_ring_format = DXGI_FORMAT_UNKNOWN;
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
            bool m_fg_direct_dispatch = false;
            ComPtr<ID3D12Resource> m_fg_interp_out;
            UINT m_fg_interp_out_w = 0;
            UINT m_fg_interp_out_h = 0;
            DXGI_FORMAT m_fg_interp_out_fmt = DXGI_FORMAT_UNKNOWN;
            ComPtr<ID3D12Fence> m_direct_slot_fence;
            UINT64 m_direct_slot_fence_val = 0;
            UINT64 m_direct_pacing_prev_qpc = 0;
            UINT64 m_direct_pacing_qpc_freq = 0;
            double m_direct_pacing_avg_ms = 8.33;
            std::uint32_t m_fg_direct_err_logs = 0;
            std::mutex m_fg_ver_mutex;
            std::string m_fg_target_version;
            std::string m_fg_pending_version;
            std::string m_fg_active_version;
            std::atomic<bool> m_fg_version_switch_pending { false };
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
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
            // 2026-12-23（同步 Present）：Diag 1/256 帧采样剖析（Release 构型不展开，零开销）。
            std::atomic<UINT64> m_prof_present_count { 0 };
            UINT64 m_prof_qpc_freq = 0;
            UINT64 m_prof_prev_qpc = 0;
            std::atomic<std::uint32_t> m_prof_wait_v2_hits { 0 };
            std::atomic<std::uint32_t> m_prof_wait_slot_hits { 0 };
            std::atomic<std::uint32_t> m_prof_entry_fallback_wait_hits { 0 };
            std::atomic<std::uint32_t> m_prof_wait_fail_hits { 0 };
            std::uint32_t m_prof_mode = 0; // 0=未采样 1=sync 2=streamline（m_mutex 保护）
#endif
        };
    }

    void notify_midframe_before_upscale_dispatch()
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        if (proxy != nullptr)
            proxy->on_midframe_before_upscale_dispatch();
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
        if (proxy == nullptr)
            return false;
        if (proxy->is_ffx_fg_ready() && !g_fg_runtime_enabled.load(std::memory_order_acquire))
            return false;
        return proxy->is_fg_active();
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

    bool try_hdr10_mrt_replace_draw(
        ID3D11DeviceContext *context, bool indexed,
        OrigDrawCallbackFn orig_draw_fn, void *draw_user)
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        if (proxy == nullptr)
            return false;
        return proxy->try_hdr10_mrt_replace_draw(context, indexed, orig_draw_fn, draw_user);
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

    bool is_hdr_post_capture_watching() noexcept
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_relaxed);
        return proxy != nullptr && proxy->is_hdr_post_capture_watching();
    }

    void on_real_d11_om_set_render_targets(
        UINT count, ID3D11RenderTargetView *const *rtvs) noexcept
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        if (proxy != nullptr)
            proxy->on_real_d11_om_set_render_targets(count, rtvs);
    }

    void begin_reshade_swapchain_capture(IDXGISwapChain1 *proxy_sc) noexcept
    {
        SwapChainProxy *active = g_active_proxy.load(std::memory_order_acquire);
        if (proxy_sc != nullptr && active != nullptr &&
            static_cast<IDXGISwapChain1 *>(active) == proxy_sc)
        {
            active->begin_reshade_sc_capture();
        }
    }

    IDXGISwapChain1 *end_reshade_swapchain_capture(IDXGISwapChain1 *proxy_sc) noexcept
    {
        SwapChainProxy *active = g_active_proxy.load(std::memory_order_acquire);
        if (proxy_sc != nullptr && active != nullptr &&
            static_cast<IDXGISwapChain1 *>(active) == proxy_sc)
        {
            return active->end_reshade_sc_capture();
        }
        return nullptr;
    }

    // 2026-12-25（FFX 帧生成独立 UI 通道名牌）：无锁查询 FFX 帧生成独立 UI 通道是否就绪。
    bool is_fg_separate_ui_ready() noexcept
    {
        if (!g_fg_runtime_enabled.load(std::memory_order_acquire))
            return false;
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        return proxy != nullptr && proxy->is_fg_separate_ui_ready();
    }

    void set_frame_gen_runtime_enabled(bool enabled) noexcept
    {
        g_fg_runtime_enabled.store(enabled, std::memory_order_release);
    }

    bool is_frame_gen_runtime_enabled() noexcept
    {
        return g_fg_runtime_enabled.load(std::memory_order_acquire);
    }

    bool is_ffx_fg_swapchain_ready() noexcept
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        return proxy != nullptr && proxy->is_ffx_fg_ready();
    }

    bool switch_fg_version(const char *version_name) noexcept
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        return proxy != nullptr && proxy->switch_fg_version_live(version_name);
    }

    std::string active_fg_version() noexcept
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        return proxy != nullptr ? proxy->active_fg_version_copy() : std::string();
    }

    bool is_streamline_swapchain_ready() noexcept
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        return proxy != nullptr && proxy->is_streamline_ready();
    }

    std::uint32_t fg_presented_multiplier() noexcept
    {
#if defined(DX11FSRBRIDGE_HAS_FFX_FRAMEGEN)
        if (!g_fg_runtime_enabled.load(std::memory_order_acquire))
            return 1u;
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        return proxy != nullptr ? proxy->fg_presented_mult() : 1u;
#else
        return 1u;
#endif
    }

    // 2026-12-25（FFX 帧生成独立 UI 通道名牌）：暂存名牌 token 供下一帧 HDR10 MRT / SDR 离屏 UI 消费。
    void stage_fg_nameplate_token(std::uint32_t token) noexcept
    {
        SwapChainProxy *proxy = g_active_proxy.load(std::memory_order_acquire);
        if (proxy != nullptr)
            proxy->stage_fg_nameplate_token(token);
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
        out.raw_dxgi_create_sc_for_hwnd =
            callbacks.bypass_reshade_d3d12
                ? proxy->query_raw_dxgi_create_sc_for_hwnd()
                : nullptr;
        return S_OK;
    }
}
