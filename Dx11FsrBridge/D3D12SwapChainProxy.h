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
    // 2026-12-27（FrameLatency 所有权守卫）：纯逻辑策略层，零运行期依赖。
    // 当游戏建链未请求 WAITABLE_OBJECT(0x40) 时，阻止外部调用覆写 Streamline / FG 底层 pacer 队列深度。
    inline constexpr std::uint32_t kFrameLatencyWaitableFlag = 0x40u;

    enum class FrameLatencyAction : std::uint8_t
    {
        DenyInvalidCall = 0,
        ForwardReal = 1,
        MissingChain = 2,
    };

    inline constexpr bool has_waitable_flag(std::uint32_t swapchain_flags) noexcept
    {
        return (swapchain_flags & kFrameLatencyWaitableFlag) != 0u;
    }

    inline constexpr FrameLatencyAction decide_frame_latency_action(
        bool game_requested_waitable,
        bool has_real_swapchain) noexcept
    {
        if (!game_requested_waitable)
            return FrameLatencyAction::DenyInvalidCall;
        return has_real_swapchain ? FrameLatencyAction::ForwardReal : FrameLatencyAction::MissingChain;
    }

    inline constexpr std::uint32_t sanitize_exposed_swapchain_flags(
        std::uint32_t real_flags,
        bool game_requested_waitable) noexcept
    {
        return game_requested_waitable ? real_flags : (real_flags & ~kFrameLatencyWaitableFlag);
    }

    // 2026-12-27（DLSS-G Phase 0）：ResizeBuffers 幂等跳过、HDR10 色彩空间重施与 VSync 降级纯逻辑。
    struct ResizeSkipQuery
    {
        bool has_live_buffers = false;
        bool fs_query_ok = false;
        bool has_last_resized_fullscreen = false;
        bool current_fullscreen = false;
        bool last_resized_fullscreen = false;
        bool game_requested_waitable = false;
        UINT eff_width = 0;
        UINT eff_height = 0;
        UINT real_width = 0;
        UINT real_height = 0;
        UINT req_real_count = 0;
        UINT cur_real_count = 0;
        DXGI_FORMAT req_real_fmt = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT cur_real_fmt = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT req_game_fmt = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT cur_game_fmt = DXGI_FORMAT_UNKNOWN;
        UINT req_game_flags = 0;
        UINT cur_game_flags = 0;
        UINT req_real_flags = 0;
        UINT cur_real_flags = 0;
    };

    inline constexpr bool can_skip_idempotent_resize(const ResizeSkipQuery &q) noexcept
    {
        if (!q.has_live_buffers || !q.fs_query_ok || !q.has_last_resized_fullscreen)
            return false;
        if (q.current_fullscreen != q.last_resized_fullscreen)
            return false;
        if (q.eff_width == 0u || q.eff_height == 0u)
            return false;
        if (q.eff_width != q.real_width || q.eff_height != q.real_height)
            return false;
        if (q.req_real_count != q.cur_real_count)
            return false;
        if (q.req_real_fmt != q.cur_real_fmt || q.req_game_fmt != q.cur_game_fmt)
            return false;
        if (q.req_game_flags != q.cur_game_flags)
            return false;
        return sanitize_exposed_swapchain_flags(q.req_real_flags, q.game_requested_waitable) ==
               sanitize_exposed_swapchain_flags(q.cur_real_flags, q.game_requested_waitable);
    }

    inline constexpr bool is_hdr10_pq_color_space(DXGI_COLOR_SPACE_TYPE cs) noexcept
    {
        return cs == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
               cs == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020;
    }

    inline constexpr bool is_hdr10_capable_format(DXGI_FORMAT fmt) noexcept
    {
        return fmt == DXGI_FORMAT_R10G10B10A2_UNORM ||
               fmt == DXGI_FORMAT_R16G16B16A16_FLOAT;
    }

    inline constexpr bool should_reapply_color_space_after_resize(
        bool has_saved_cs,
        DXGI_COLOR_SPACE_TYPE saved_cs,
        DXGI_FORMAT new_real_fmt) noexcept
    {
        if (!has_saved_cs)
            return false;
        if (is_hdr10_pq_color_space(saved_cs) && !is_hdr10_capable_format(new_real_fmt))
            return false;
        return true;
    }

    inline constexpr UINT resolve_present_sync_interval(
        UINT requested_sync_interval,
        bool force_disable_vsync) noexcept
    {
        return force_disable_vsync ? 0u : requested_sync_interval;
    }

    // 2026-12-27（稳定性硬化）：统一设备移除围栏哨兵（UINT64_MAX）与停机解卡哨兵判定。
    // D3D12 规定设备移除时 GetCompletedValue() 返回 UINT64_MAX；停机解卡使用 UINT64_MAX >> 1，
    // 避免与设备移除哨兵混淆的同时覆盖全部正常单调围栏值。
    inline constexpr std::uint64_t k_shutdown_fence_sentinel = (UINT64_MAX >> 1);

    inline constexpr bool is_device_removed_fence_value(std::uint64_t completed) noexcept
    {
        return completed == UINT64_MAX;
    }

    inline constexpr bool is_fence_wait_needed(
        std::uint64_t completed,
        std::uint64_t target) noexcept
    {
        return target != 0u && !is_device_removed_fence_value(completed) && completed < target;
    }

    // 2026-12-31（延迟同步 Present 跨 API 围栏等待）：纯逻辑策略层，区分不同呈现模式的跨 API 围栏等待时机：
    // mode=streamline 保持立即 Wait(next_v_post)；mode=sync 与 ffx_fg 将 3D 帧的 v2 等待延后至下一帧超分后。
    enum class SyncPostWaitAction : std::uint8_t
    {
        None = 0,
        DeferToMidframe = 1,
        WaitImmediate = 2,
        WaitIdleFallback = 3,
    };

    struct SyncPostWaitDecision
    {
        SyncPostWaitAction action = SyncPostWaitAction::None;
        std::uint64_t target_fence = 0u;
    };

    // mode=streamline 在 Signal(next_v_post) 成功且尚未完成 next_v_post 时一律返回 WaitImmediate(next_v_post)；
    // mode=sync 在 3D 帧内返回 DeferToMidframe(v2)，ffx_fg 在 v2 未完成时返回 DeferToMidframe(v2)；
    // Signal 失败统一走 WaitIdleFallback，围栏已完成或设备移除（UINT64_MAX）返回 None。
    inline constexpr SyncPostWaitDecision decide_sync_post_wait(
        bool ffx_fg_run,
        bool streamline_mode,
        bool saw_midframe,
        bool v_post_signaled,
        std::uint64_t v2,
        std::uint64_t next_v_post,
        std::uint64_t completed_d12) noexcept
    {
        // Signal(next_v_post) 失败时统一 fail-closed 走 WaitIdleFallback（含 ffx_fg_run）。
        if (!v_post_signaled)
            return { SyncPostWaitAction::WaitIdleFallback, 0u };
        if (ffx_fg_run)
        {
            return is_fence_wait_needed(completed_d12, v2)
                ? SyncPostWaitDecision { SyncPostWaitAction::DeferToMidframe, v2 }
                : SyncPostWaitDecision { SyncPostWaitAction::None, 0u };
        }
        const std::uint64_t target = streamline_mode ? next_v_post : v2;
        if (!is_fence_wait_needed(completed_d12, target))
            return { SyncPostWaitAction::None, 0u };
        if (!streamline_mode && saw_midframe)
            return { SyncPostWaitAction::DeferToMidframe, target };
        return { SyncPostWaitAction::WaitImmediate, target };
    }

    using LogFn = void (*)(const std::string &line);
    using HdrStateFn = void (*)(bool hdr10);
    using OutputSizeFn = void (*)(std::uint32_t width, std::uint32_t height);
    // 2026-12-20：代理交换链销毁通知（不区分是否 Streamline 模式）。
    // 用于在代理销毁时清空上层注入的共享外部 D3D12 设备绑定，避免悬空设备指针。
    using ProxyDestroyFn = void (*)();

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
        // 2026-12-23（FFX FG 重塑）：由 FfxBackend 在 UpscaleEnd 同一 D3D12 命令列表内捕获的
        // 翻转超分输出（HUDLess，pre-overlay）与原生深度/运动参数。
        ID3D12Resource *hudless = nullptr;
        DXGI_FORMAT depth_format = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT mv_format = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT hudless_format = DXGI_FORMAT_UNKNOWN;
        ID3D12Fence *upscale_fence = nullptr;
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
        // 2026-12-23（MLFI 4.0.2 静态世界 MV 去量化）：逐帧回传去量化是否激活与相机来源静态字面量。
        bool mv_dequant_active = false;
        const char *camera_src = "none";
    };

    // 2026-12-20（Stage B，NGX DLSS-G Phase 1）：可选 Streamline 升级建链回调。
    // 仅 Streamline 模式调用（create_swapchain != nullptr）；返回代理设备/队列/工厂、
    // 真实交换链（IDXGISwapChain1 单份拥有引用）与 HRESULT。失败由回调自行回滚并置 out_hr。
    using StreamlineCreateSwapchainFn = bool (*)(
        void *user,
        IDXGIFactory2 *native_factory,
        ID3D12Device *native_d12,
        const DXGI_SWAP_CHAIN_DESC1 *d12_desc,
        HWND hwnd,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fs_desc,
        IDXGIOutput *restrict_out,
        ID3D12Device **out_proxy_d12,
        ID3D12CommandQueue **out_proxy_queue,
        IDXGIFactory2 **out_proxy_factory,
        IDXGISwapChain1 **out_real_sc,
        HRESULT *out_hr);

    // 2026-12-20（Stage B）：默认全空 ⇒ 既有 FbD3D12SwapChain=1 路径零变化。
    struct StreamlineHooks
    {
        void *user = nullptr;
        StreamlineCreateSwapchainFn create_swapchain = nullptr;
        void (*on_present_pre)(void *user, void *proxy) = nullptr;
        void (*on_present_post)(void *user, void *proxy, std::int32_t present_hr,
                                std::uint64_t v_post) = nullptr;
        void (*on_suspend_pre)(void *user, void *proxy, const char *reason) = nullptr;
        void (*on_state_post)(void *user, void *proxy, bool ok, std::uint32_t w,
                              std::uint32_t h, std::uint32_t fmt) = nullptr;
        void (*on_destroy)(void *user, void *proxy) = nullptr;
        // 2026-12-31（N 卡 DLSS-G 后台/失焦挂起）：Present 路径用它通知前台/后台切换，
        // 让 DLSS-G 在窗口最小化或失焦时停止提交（Streamline 指南要求窗口操作前置 eOff）。
        void (*on_background)(void *user, void *proxy, bool background) = nullptr;
        // 2027-01-02（H4-1 §49）：前台长 Present 间隔（>=1s）专用重置回调；
        // 未注册时代理回退至旧 on_background(true/false) 双连发。
        void (*on_gap_reset)(void *user, void *proxy) = nullptr;
        bool (*get_d12_completed_value)(void *user, std::uint64_t &out) = nullptr;
        // 2026-12-27（DLSS-G Phase 0）：当 DLSS-G 当帧激活且报告不支持 VSync 时返回 true，
        // 驱动 Present 侧将 sync_interval 钳制为 0（联动 ALLOW_TEARING）。
        bool (*should_disable_vsync)(void *user, void *proxy) = nullptr;
        // 2026-12-27（DLSS-G 审计 Batch C）：Present 后、v_post Signal 前查询 Streamline
        // DLSSGState::inputsProcessingCompletionFence 及围栏值，供呈现队列按需插入 GPU Wait。
        bool (*query_inputs_completion_fence)(void *user, void *proxy,
                                              void *&out_fence,
                                              std::uint64_t &out_value) = nullptr;
    };

    struct CreateCallbacks
    {
        LogFn log = nullptr;
        HdrStateFn on_hdr = nullptr;
        OutputSizeFn on_size = nullptr;
        ProxyDestroyFn on_destroy = nullptr;
        bool enable_frame_gen = false;
        bool enable_hudless = false;
        // 2026-12-25（Feat #1）：AMD Anti-Lag 2（DX12 + FFX 4.0.2 帧生成原生协同）。
        bool enable_antilag2 = false;
        std::uint32_t antilag2_max_fps = 0u;
        // 2026-12-23（独立 UI 合成）：启用 RegisterUiResourceDX12（SDR 离屏 UI 重定向 / HDR10 Phase 2C）。
        // OptiScaler FGInput=FSRFG 或建环失败时自动回退 Phase 2B HUDLessColor。
        bool enable_separate_ui = false;
        // 2026-12-25（FFX 帧生成独立 UI 通道名牌）：把世界空间名牌 OverlayRT 叠入独立 UI RTV 的回调
        // 与丢弃回调；仅在 enable_separate_ui 且 FFX 帧生成独立 UI 就绪时由 FfxBackend 延后调用。
        using NameplateUiCompositeFn = void (*)(
            ID3D11DeviceContext *ctx,
            ID3D11RenderTargetView *ui_rtv,
            std::uint32_t ui_w, std::uint32_t ui_h,
            bool target_is_srgb, bool y_flip, bool dst_over,
            std::uint32_t token);
        using NameplateDiscardFn = void (*)(std::uint32_t token);
        NameplateUiCompositeFn composite_nameplate_to_ui = nullptr;
        NameplateDiscardFn discard_nameplate_token = nullptr;
        // 2026-12-25（Feat OSD v2）：Present 前 v1 Signal 前由代理调用，将内置 OSD 合入独立 UI 通道或后缓冲。
        using OsdRenderFn = void (*)(ID3D11DeviceContext *ctx,
                                     ID3D11RenderTargetView *explicit_rtv,
                                     ID3D11Texture2D *target_tex,
                                     std::uint32_t width,
                                     std::uint32_t height,
                                     bool is_hdr10,
                                     bool target_is_srgb,
                                     bool premul_out) noexcept;
        OsdRenderFn render_osd = nullptr;
        bool (*should_render_osd)() noexcept = nullptr;
        void (*on_osd_resize)() noexcept = nullptr;
        // 2026-12-24（Perf #25）+ 2026-12-28（原生 XeFG）：检测到 ReShade 时（非外部 Streamline 路径，
        // 含 FFX FG 与原生内置 XeFG）改用 ID3D12DeviceFactory 绕过 ReShade D3D12 包装，消除 D3D12 队列
        // 锁争用与 RootSignature/PSO 改写开销，并由外层 D3D11 包装 ReShade/RenoDX。
        bool bypass_reshade_d3d12 = false;
        std::wstring fg_dll_dir;
        // 2026-12-25（OSD FFX FG SDK 来源选择）：显式指定的 FG DLL 路径（非空时优先加载）。
        std::wstring fg_dll_path;
        // 2026-12-27（修复 FFX FG 版本保存后重启回退 4.0.2）：启动时请求的 FFX FG 版本（空=自动选最高）。
        std::string fg_target_version;
        // 2026-12-25（方案 2，NO_SWAPCHAIN_CONTEXT_NOTIFY 直派发帧生成）：
        // true 时绕过 FFX FG SwapChain，直接在普通 DXGI 交换链上以 NO_SWAPCHAIN_CONTEXT_NOTIFY 派发插帧并做半帧节拍呈现；
        // 关闭 FG 时零残留直通。默认 false（保持官方 FFX FG SwapChain 链路）。
        bool fg_direct_dispatch = false;
        StreamlineHooks streamline {};
        // 2026-12-23（NgxReflex 默认挂载）：非 Streamline 路径的锁外 Reflex 回调；
        // 默认全空 ⇒ 未启用 Reflex 时与既有路径零差异。
        void (*on_sync_present_pre)(void *proxy, ID3D12Device *d12_device) = nullptr;
        void (*on_sync_present_post)(void *proxy, std::int32_t present_hr) = nullptr;
        void (*on_sync_resize)(void *proxy) = nullptr;
    };

    struct CreateResult
    {
        IDXGISwapChain1 *proxy_swapchain = nullptr;
        ID3D12Device *d12_device = nullptr;
        // 2026-12-24（Perf #25）：经校验位于 dxgi.dll 内的原始 IDXGIFactory2::CreateSwapChainForHwnd，
        // 供外层短暂 Detour 让 ReShade 以 D3D11 方式包装 proxy_swapchain（未启用或校验失败为 nullptr）。
        OrigCreateSwapChainForHwndFn raw_dxgi_create_sc_for_hwnd = nullptr;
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

    // 2026-12-31（延迟同步 Present 跨 API 围栏等待）：Streamline 模式下的防御性排空入口。
    // mode=streamline 已在 Present 内立即提交 WaitImmediate(next_v_post)，此处仅防御性消费并清零
    // 可能残留的延迟围栏值；非 Streamline 模式立即早退（mode=sync / ffx_fg 的 v2 由后缓冲写入前入口排空）。
    void notify_midframe_before_upscale_dispatch();

    // 2026-12-20（1-Copy 延迟等待）：每帧 3D 超分派发后、最终合成/UI 写入后缓冲前调用，
    // 若上一帧的 D3D12 CopyResource 尚未完成则在此插入 D3D11 Wait(v2)（通常早已完成，零停顿）。
    // 未启用代理时仅一次空指针原子读，零开销。
    void notify_midframe_before_backbuffer_write();

    // 2026-12-20（DLSS-G Preset B UIAlpha）：返回当前代理共享后缓冲的 D3D11 纹理原始指针
    // （仅作合成 Draw(3) 识别标识，调用方不得释放；未启用代理或尚未创建时返回 nullptr）。
    ID3D11Texture2D *get_backbuffer_d11_raw() noexcept;

    // 2026-12-20（Phase 2A）：查询原生 FFX FG 交换链/上下文是否成功启用。
    bool is_frame_gen_active();

    // 2026-12-20（Phase 2A）：由 FfxBackend 在超分派发成功后导出共享 Depth/MV 与相机参数供本帧 FG 使用。
    void submit_midframe_fg_data(const FgFrameData &data);

    // 2026-12-20（Stage B）：Streamline 同步呈现模式下读取 D3D12 完成围栏值。
    // 非 Streamline 模式或围栏不可用时返回 false（不得伪造 UINT64_MAX）。
    bool get_d12_completed_value(std::uint64_t &out) noexcept;

    // 2026-12-20（Stage B）：进程退出期无锁剥离全部 ComPtr（loader-lock 安全，
    // 零 COM Release / 零 join / 零 Streamline 回调）。
    void detach_on_process_exit() noexcept;

    // 2026-12-21（退出期前置清理）：在宿主 ExitProcess 进入 LdrShutdownProcess 之前调用。
    // 顺序：on_suspend_pre("process_exit") → 停线程+等 GPU 空闲 → 上层 on_destroy（释放
    // ngx_dlssg / ngx12 / ffx12 侧资源）→ 可选 before_d3d12_release 回调（调 slShutdown()，
    // 遵循 Streamline 契约在 D3D12 设备/交换链仍存活时关停插件）→ 释放代理 D3D12/DXGI 资源
    //（不 delete 代理对象）。
    void shutdown_before_process_exit(void (*before_d3d12_release)() = nullptr) noexcept;

    // 2026-12-23（Phase 2B 后处理完成/UI 前 HUDLess 抓帧恢复）：查询 4K HUD-less 共享抓帧是否已就绪；
    // 未启用时仅一次 relaxed 原子读。
    bool is_hudless_enabled();

    // 2026-12-23（Phase 2B）：跟踪当前 RTV[0] 是否绑定代理后缓冲 m_bb_d11（16 槽指针缓存，命中零 COM）。
    void on_om_set_render_targets(UINT count, ID3D11RenderTargetView *const *rtvs);

    // 2026-12-23（Phase 2B）：热路径快判——仅在“超分已派发待抓帧 && 后缓冲已绑定”时返回 true。
    bool should_capture_hudless_now();

    // 2026-12-23（Phase 2B）：复核当前 3 顶点 draw 是否以不透明全屏视口写入 m_bb_d11。
    bool verify_hudless_draw_target(ID3D11DeviceContext *context);

    // 2026-12-23（Phase 2B）：在后缓冲合成 draw 刚完成、UI draw 开始前抓取纯 3D 帧（
    // HDR10 走 PS SRV[1] 翻转，SDR 走 bb_copy）到 4 槽共享环。
    void capture_hudless_after_draw(ID3D11DeviceContext *context, bool indexed);

    // 2026-12-24（Perf #29）：HDR10 单遍 MRT Pixel Shader 替代原合成 Draw + 4K UAV Compute Shader。
    // 返回 true 表示本 Draw 已在内部替换执行并完成 m_staged_fg 暂存。
    using OrigDrawCallbackFn = void (*)(ID3D11DeviceContext *, void *);
    bool try_hdr10_mrt_replace_draw(
        ID3D11DeviceContext *context, bool indexed,
        OrigDrawCallbackFn orig_draw_fn, void *draw_user);

    // 2026-12-23（SDR 独立 UI 重定向）：零重入原始 D3D11 OM 虚函数签名与入口。
    using OrigOmSetRenderTargetsFn = void (STDMETHODCALLTYPE *)(
        ID3D11DeviceContext *, UINT, ID3D11RenderTargetView *const *, ID3D11DepthStencilView *);
    using OrigOmSetRenderTargetsAndUavsFn = void (STDMETHODCALLTYPE *)(
        ID3D11DeviceContext *, UINT, ID3D11RenderTargetView *const *, ID3D11DepthStencilView *,
        UINT, UINT, ID3D11UnorderedAccessView *const *, const UINT *);
    using OrigOmSetBlendStateFn = void (STDMETHODCALLTYPE *)(
        ID3D11DeviceContext *, ID3D11BlendState *, const FLOAT[4], UINT);

    void set_d3d11_orig_fns(
        OrigOmSetRenderTargetsFn orig_om_set_rt,
        OrigOmSetRenderTargetsAndUavsFn orig_om_set_rt_uavs,
        OrigOmSetBlendStateFn orig_om_set_blend) noexcept;
    bool is_sdr_ui_redirect_active() noexcept;
    void on_sdr_om_set_render_targets(
        ID3D11DeviceContext *context, UINT count,
        ID3D11RenderTargetView *const *rtvs, ID3D11DepthStencilView *dsv) noexcept;
    void on_sdr_om_set_render_targets_and_uavs(
        ID3D11DeviceContext *context, UINT rt_count,
        ID3D11RenderTargetView *const *rtvs, ID3D11DepthStencilView *dsv,
        UINT uav_start, UINT uav_count,
        ID3D11UnorderedAccessView *const *uavs, const UINT *uav_init_counts) noexcept;
    void on_sdr_om_set_blend_state(
        ID3D11DeviceContext *context, ID3D11BlendState *blend_state,
        const FLOAT blend_factor[4], UINT sample_mask) noexcept;

    // 2026-12-24（Perf #25）：HDR10 抓帧后至 Present 前监听原生 D3D11 OMSetRenderTargets，
    // 检测 ReShade Home 菜单或 .fx 特效向代理后缓冲绘制，仅在该帧回退 bb_copy 保持菜单可见。
    bool is_hdr_post_capture_watching() noexcept;
    void on_real_d11_om_set_render_targets(
        UINT count, ID3D11RenderTargetView *const *rtvs) noexcept;

    // 2026-12-24（Perf #25B）：在 ReShade D3D11 包装窗口内通过标准 SetPrivateData 捕获内层 ReShade 交换链指针，
    // 供外层在检测到第三方重复包装时剥离多余外层，避免双交换链并发冲突。
    void begin_reshade_swapchain_capture(IDXGISwapChain1 *proxy_sc) noexcept;
    IDXGISwapChain1 *end_reshade_swapchain_capture(IDXGISwapChain1 *proxy_sc) noexcept;

    // 2026-12-25（FFX 帧生成独立 UI 通道名牌）：
    //   is_fg_separate_ui_ready —— 无锁查询 FFX 帧生成独立 UI 通道是否就绪（HDR10 MRT / SDR 离屏 UI）；
    //   stage_fg_nameplate_token —— 暂存名牌 token 给下一帧独立 UI 绘制点消费（覆盖旧 token 时自动丢弃）。
    bool is_fg_separate_ui_ready() noexcept;
    void stage_fg_nameplate_token(std::uint32_t token) noexcept;

    // 2026-12-25（OSD 帧生成热启停与状态查询）：
    //   set_frame_gen_runtime_enabled —— FFX FG 交换链已就绪时运行期动态启停插帧（经 ffxConfigure）；
    //   is_ffx_fg_swapchain_ready     —— 当前代理是否已建 FFX FG 交换链（可热启停）；
    //   is_streamline_swapchain_ready —— 当前代理是否已建 Streamline DLSS-G 交换链（可热启停）。
    void set_frame_gen_runtime_enabled(bool enabled) noexcept;
    bool is_frame_gen_runtime_enabled() noexcept;
    bool is_ffx_fg_swapchain_ready() noexcept;
    // 2026-12-26（FFX FG 版本热切换）：在已加载的 FG 运行时内按精确版本名（如 "4.0.2" / "3.1.6"）
    // 通过 ffxOverrideVersion 重建 FG 上下文（免重启），并查询当前激活的 FG 版本名。
    bool switch_fg_version(const char *version_name) noexcept;
    std::string active_fg_version() noexcept;
    bool is_streamline_swapchain_ready() noexcept;
    // 2026-12-25（OSD/FPS 浮窗 FG 呈现帧率检测）：无锁返回 FFX FG 实际呈现倍率（2u 或 1u）。
    std::uint32_t fg_presented_multiplier() noexcept;
}
