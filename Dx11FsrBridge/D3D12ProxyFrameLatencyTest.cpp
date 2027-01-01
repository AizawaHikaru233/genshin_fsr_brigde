// D3D12ProxyFrameLatencyTest.cpp —— D3D12SwapChainProxy FrameLatency 所有权守卫纯逻辑与 mock 转发单测。
//
// 为什么要有它：未请求 WAITABLE_OBJECT(0x40) 的交换链若透传 FrameLatency 调用，会悄无声息
// 覆写 Streamline / FG 底层 pacer 内部队列深度（如 1 -> 6），且仅靠实机难以构造全部边界组合。
// 本 target 零 GPU / 零 D3D .lib / 零 Detours 依赖，在任意构型（含 Release）默认编译运行。

#include "D3D12SwapChainProxy.h"

#include <cstdint>
#include <cstdio>

using d3d12_proxy::FrameLatencyAction;
using d3d12_proxy::ResizeSkipQuery;
using d3d12_proxy::SyncPostWaitAction;
using d3d12_proxy::SyncPostWaitDecision;
using d3d12_proxy::can_skip_idempotent_resize;
using d3d12_proxy::decide_frame_latency_action;
using d3d12_proxy::decide_sync_post_wait;
using d3d12_proxy::has_waitable_flag;
using d3d12_proxy::is_device_removed_fence_value;
using d3d12_proxy::is_fence_wait_needed;
using d3d12_proxy::is_hdr10_capable_format;
using d3d12_proxy::is_hdr10_pq_color_space;
using d3d12_proxy::kFrameLatencyWaitableFlag;
using d3d12_proxy::k_shutdown_fence_sentinel;
using d3d12_proxy::resolve_present_sync_interval;
using d3d12_proxy::sanitize_exposed_swapchain_flags;
using d3d12_proxy::should_reapply_color_space_after_resize;

// 2026-12-27（FrameLatency 所有权守卫）：编译期锚定纯逻辑常量与 DXGI SDK 枚举一致。
static_assert(
    kFrameLatencyWaitableFlag ==
        static_cast<std::uint32_t>(DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT),
    "waitable flag mismatch");

namespace
{
int g_checks = 0;
int g_failures = 0;

void check(bool cond, const char *what, int line)
{
    ++g_checks;
    if (!cond)
    {
        ++g_failures;
        std::printf("FAIL [line %d] %s\n", line, what);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)
#define CHECK_EQ(a, b) check((a) == (b), #a " == " #b, __LINE__)

struct MockSwapChain
{
    int set_calls = 0;
    int get_calls = 0;
    int waitable_calls = 0;
    UINT last_set_latency = 0;
    UINT stored_latency = 3;
    HANDLE waitable_handle = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(0x12345678u));

    HRESULT SetMaximumFrameLatency(UINT max_latency)
    {
        ++set_calls;
        last_set_latency = max_latency;
        stored_latency = max_latency;
        return S_OK;
    }

    HRESULT GetMaximumFrameLatency(UINT *max_latency)
    {
        ++get_calls;
        if (max_latency == nullptr)
            return E_POINTER;
        *max_latency = stored_latency;
        return S_OK;
    }

    HANDLE GetFrameLatencyWaitableObject()
    {
        ++waitable_calls;
        return waitable_handle;
    }
};

HRESULT dispatch_set_max_latency(MockSwapChain *sc, bool game_requested_waitable, UINT max_latency)
{
    switch (decide_frame_latency_action(game_requested_waitable, sc != nullptr))
    {
        case FrameLatencyAction::DenyInvalidCall:
            return DXGI_ERROR_INVALID_CALL;
        case FrameLatencyAction::MissingChain:
            return E_FAIL;
        case FrameLatencyAction::ForwardReal:
            return sc->SetMaximumFrameLatency(max_latency);
    }
    return E_FAIL;
}

HRESULT dispatch_get_max_latency(MockSwapChain *sc, bool game_requested_waitable, UINT *max_latency)
{
    switch (decide_frame_latency_action(game_requested_waitable, sc != nullptr))
    {
        case FrameLatencyAction::DenyInvalidCall:
            return DXGI_ERROR_INVALID_CALL;
        case FrameLatencyAction::MissingChain:
            return E_FAIL;
        case FrameLatencyAction::ForwardReal:
            return sc->GetMaximumFrameLatency(max_latency);
    }
    return E_FAIL;
}

HANDLE dispatch_get_waitable_object(MockSwapChain *sc, bool game_requested_waitable)
{
    switch (decide_frame_latency_action(game_requested_waitable, sc != nullptr))
    {
        case FrameLatencyAction::DenyInvalidCall:
            return nullptr;
        case FrameLatencyAction::MissingChain:
            return nullptr;
        case FrameLatencyAction::ForwardReal:
            return sc->GetFrameLatencyWaitableObject();
    }
    return nullptr;
}
} // namespace

static void test_has_waitable_flag()
{
    CHECK(!has_waitable_flag(0u));
    CHECK(!has_waitable_flag(0x2u));
    CHECK(!has_waitable_flag(0x802u));
    CHECK(has_waitable_flag(0x40u));
    CHECK(has_waitable_flag(0x42u));
    CHECK(has_waitable_flag(0x842u));
    CHECK(has_waitable_flag(0xFFFFFFFFu));
}

static void test_decide_frame_latency_action()
{
    CHECK_EQ(decide_frame_latency_action(false, false), FrameLatencyAction::DenyInvalidCall);
    CHECK_EQ(decide_frame_latency_action(false, true), FrameLatencyAction::DenyInvalidCall);
    CHECK_EQ(decide_frame_latency_action(true, false), FrameLatencyAction::MissingChain);
    CHECK_EQ(decide_frame_latency_action(true, true), FrameLatencyAction::ForwardReal);
}

static void test_sanitize_exposed_swapchain_flags()
{
    const std::uint32_t tearing = static_cast<std::uint32_t>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
    const std::uint32_t mode_switch = static_cast<std::uint32_t>(DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH);
    const std::uint32_t combined = tearing | mode_switch | kFrameLatencyWaitableFlag;

    // 非 waitable：屏蔽 0x40，同时保留 ALLOW_TEARING 与 ALLOW_MODE_SWITCH
    CHECK_EQ(sanitize_exposed_swapchain_flags(combined, false), tearing | mode_switch);
    CHECK_EQ(sanitize_exposed_swapchain_flags(kFrameLatencyWaitableFlag, false), 0u);
    CHECK_EQ(sanitize_exposed_swapchain_flags(tearing | mode_switch, false), tearing | mode_switch);

    // waitable：保留 0x40 与其他所有标志位
    CHECK_EQ(sanitize_exposed_swapchain_flags(combined, true), combined);
    CHECK_EQ(sanitize_exposed_swapchain_flags(kFrameLatencyWaitableFlag, true), kFrameLatencyWaitableFlag);
    CHECK_EQ(sanitize_exposed_swapchain_flags(0u, true), 0u);
}

static void test_mock_forwarding()
{
    // DenyInvalidCall（真实交换链存在）：底层调用计数恒为 0，且 max_latency == nullptr 不崩溃
    {
        MockSwapChain mock {};
        CHECK_EQ(dispatch_set_max_latency(&mock, false, 6u), DXGI_ERROR_INVALID_CALL);
        CHECK_EQ(dispatch_get_max_latency(&mock, false, nullptr), DXGI_ERROR_INVALID_CALL);
        UINT out_val = 0xAAu;
        CHECK_EQ(dispatch_get_max_latency(&mock, false, &out_val), DXGI_ERROR_INVALID_CALL);
        CHECK_EQ(out_val, 0xAAu);
        CHECK_EQ(dispatch_get_waitable_object(&mock, false), static_cast<HANDLE>(nullptr));
        CHECK_EQ(mock.set_calls, 0);
        CHECK_EQ(mock.get_calls, 0);
        CHECK_EQ(mock.waitable_calls, 0);
    }

    // DenyInvalidCall（真实交换链为空）：依然返回 DXGI_ERROR_INVALID_CALL / nullptr
    {
        CHECK_EQ(dispatch_set_max_latency(nullptr, false, 2u), DXGI_ERROR_INVALID_CALL);
        CHECK_EQ(dispatch_get_max_latency(nullptr, false, nullptr), DXGI_ERROR_INVALID_CALL);
        CHECK_EQ(dispatch_get_waitable_object(nullptr, false), static_cast<HANDLE>(nullptr));
    }

    // MissingChain（建链请求了 0x40 但真实交换链已销毁/缺失）
    {
        UINT out_val = 0x55u;
        CHECK_EQ(dispatch_set_max_latency(nullptr, true, 2u), E_FAIL);
        CHECK_EQ(dispatch_get_max_latency(nullptr, true, &out_val), E_FAIL);
        CHECK_EQ(out_val, 0x55u);
        CHECK_EQ(dispatch_get_waitable_object(nullptr, true), static_cast<HANDLE>(nullptr));
    }

    // ForwardReal（建链请求了 0x40 且真实交换链存在）：三个方法均正确转发一次
    {
        MockSwapChain mock {};
        CHECK_EQ(dispatch_set_max_latency(&mock, true, 4u), S_OK);
        CHECK_EQ(mock.set_calls, 1);
        CHECK_EQ(mock.last_set_latency, 4u);

        UINT out_val = 0u;
        CHECK_EQ(dispatch_get_max_latency(&mock, true, &out_val), S_OK);
        CHECK_EQ(mock.get_calls, 1);
        CHECK_EQ(out_val, 4u);

        CHECK_EQ(dispatch_get_waitable_object(&mock, true), mock.waitable_handle);
        CHECK_EQ(mock.waitable_calls, 1);
    }
}

static ResizeSkipQuery make_matching_resize_query()
{
    ResizeSkipQuery q {};
    q.has_live_buffers = true;
    q.fs_query_ok = true;
    q.has_last_resized_fullscreen = true;
    q.current_fullscreen = false;
    q.last_resized_fullscreen = false;
    q.game_requested_waitable = false;
    q.eff_width = 1920u;
    q.eff_height = 1080u;
    q.real_width = 1920u;
    q.real_height = 1080u;
    q.req_real_count = 3u;
    q.cur_real_count = 3u;
    q.req_real_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    q.cur_real_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    q.req_game_fmt = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    q.cur_game_fmt = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    q.req_game_flags = 0u;
    q.cur_game_flags = 0u;
    q.req_real_flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    q.cur_real_flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    return q;
}

static void test_can_skip_idempotent_resize()
{
    // 完全匹配 -> 跳过
    CHECK(can_skip_idempotent_resize(make_matching_resize_query()));

    // 后缓冲缺失 / 全屏查询失败 / 尚未记录上次 resize 全屏态 -> 绝不跳过
    {
        auto q = make_matching_resize_query();
        q.has_live_buffers = false;
        CHECK(!can_skip_idempotent_resize(q));
    }
    {
        auto q = make_matching_resize_query();
        q.fs_query_ok = false;
        CHECK(!can_skip_idempotent_resize(q));
    }
    {
        auto q = make_matching_resize_query();
        q.has_last_resized_fullscreen = false;
        CHECK(!can_skip_idempotent_resize(q));
    }

    // 全屏状态跳变 -> 绝不跳过
    {
        auto q = make_matching_resize_query();
        q.current_fullscreen = true;
        q.last_resized_fullscreen = false;
        CHECK(!can_skip_idempotent_resize(q));
    }

    // 尺寸 / 0x0 / 缓冲数 / 真实格式 / 游戏格式(_SRGB) / 游戏标志变化 -> 绝不跳过
    {
        auto q = make_matching_resize_query();
        q.eff_width = 0u;
        CHECK(!can_skip_idempotent_resize(q));
    }
    {
        auto q = make_matching_resize_query();
        q.eff_height = 0u;
        CHECK(!can_skip_idempotent_resize(q));
    }
    {
        auto q = make_matching_resize_query();
        q.eff_width = 2560u;
        CHECK(!can_skip_idempotent_resize(q));
    }
    {
        auto q = make_matching_resize_query();
        q.eff_height = 1440u;
        CHECK(!can_skip_idempotent_resize(q));
    }
    {
        auto q = make_matching_resize_query();
        q.req_real_count = 4u;
        CHECK(!can_skip_idempotent_resize(q));
    }
    {
        auto q = make_matching_resize_query();
        q.req_real_fmt = DXGI_FORMAT_R10G10B10A2_UNORM;
        CHECK(!can_skip_idempotent_resize(q));
    }
    {
        auto q = make_matching_resize_query();
        q.req_game_fmt = DXGI_FORMAT_R8G8B8A8_UNORM; // real_fmt 相同但 game_fmt 从 _SRGB 变 UNORM
        CHECK(!can_skip_idempotent_resize(q));
    }
    {
        auto q = make_matching_resize_query();
        q.req_game_flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        CHECK(!can_skip_idempotent_resize(q));
    }
    {
        auto q = make_matching_resize_query();
        q.req_real_flags = 0u; // 非 0x40 真实标志不一致（如 ALLOW_TEARING）-> 绝不跳过
        CHECK(!can_skip_idempotent_resize(q));
    }

    // Streamline 注入 0x40：游戏未请求 0x40 时忽略 0x40 差异；游戏请求 0x40 时严格比对
    {
        auto q = make_matching_resize_query();
        q.cur_real_flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        CHECK(can_skip_idempotent_resize(q));
        q.game_requested_waitable = true;
        CHECK(!can_skip_idempotent_resize(q));
        q.req_real_flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        CHECK(can_skip_idempotent_resize(q));
    }
}

static void test_color_space_reapply_after_resize()
{
    CHECK(is_hdr10_pq_color_space(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020));
    CHECK(is_hdr10_pq_color_space(DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020));
    CHECK(!is_hdr10_pq_color_space(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709));

    CHECK(is_hdr10_capable_format(DXGI_FORMAT_R10G10B10A2_UNORM));
    CHECK(is_hdr10_capable_format(DXGI_FORMAT_R16G16B16A16_FLOAT));
    CHECK(!is_hdr10_capable_format(DXGI_FORMAT_R8G8B8A8_UNORM));

    CHECK(!should_reapply_color_space_after_resize(
        false, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, DXGI_FORMAT_R10G10B10A2_UNORM));
    CHECK(should_reapply_color_space_after_resize(
        true, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, DXGI_FORMAT_R10G10B10A2_UNORM));
    CHECK(should_reapply_color_space_after_resize(
        true, DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020, DXGI_FORMAT_R16G16B16A16_FLOAT));
    CHECK(!should_reapply_color_space_after_resize(
        true, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, DXGI_FORMAT_R8G8B8A8_UNORM));
    CHECK(should_reapply_color_space_after_resize(
        true, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, DXGI_FORMAT_R8G8B8A8_UNORM));
}

static void test_resolve_present_sync_interval()
{
    CHECK_EQ(resolve_present_sync_interval(0u, false), 0u);
    CHECK_EQ(resolve_present_sync_interval(1u, false), 1u);
    CHECK_EQ(resolve_present_sync_interval(2u, false), 2u);
    CHECK_EQ(resolve_present_sync_interval(0u, true), 0u);
    CHECK_EQ(resolve_present_sync_interval(1u, true), 0u);
    CHECK_EQ(resolve_present_sync_interval(2u, true), 0u);
}

static void test_fence_wait_helpers()
{
    CHECK_EQ(k_shutdown_fence_sentinel, (UINT64_MAX >> 1));
    CHECK(k_shutdown_fence_sentinel > 0u);
    CHECK(k_shutdown_fence_sentinel < UINT64_MAX);

    CHECK(!is_device_removed_fence_value(0u));
    CHECK(!is_device_removed_fence_value(k_shutdown_fence_sentinel));
    CHECK(!is_device_removed_fence_value(UINT64_MAX - 1u));
    CHECK(is_device_removed_fence_value(UINT64_MAX));

    CHECK(!is_fence_wait_needed(0u, 0u));
    CHECK(!is_fence_wait_needed(5u, 0u));
    CHECK(is_fence_wait_needed(0u, 1u));
    CHECK(is_fence_wait_needed(4u, 5u));
    CHECK(!is_fence_wait_needed(5u, 5u));
    CHECK(!is_fence_wait_needed(6u, 5u));
    CHECK(is_fence_wait_needed(k_shutdown_fence_sentinel - 1u, k_shutdown_fence_sentinel));
    CHECK(!is_fence_wait_needed(k_shutdown_fence_sentinel, k_shutdown_fence_sentinel));
    CHECK(is_fence_wait_needed(0u, UINT64_MAX));
    CHECK(is_fence_wait_needed(UINT64_MAX - 1u, UINT64_MAX));
    CHECK(!is_fence_wait_needed(UINT64_MAX, 1u));
    CHECK(!is_fence_wait_needed(UINT64_MAX, k_shutdown_fence_sentinel));
    CHECK(!is_fence_wait_needed(UINT64_MAX, UINT64_MAX));
}

static void test_decide_sync_post_wait()
{
    constexpr std::uint64_t kV2 = 100u;
    constexpr std::uint64_t kVPost = 101u;

    // 1. mode=sync + saw_midframe=true + completed < v2 -> DeferToMidframe, v2
    {
        const SyncPostWaitDecision d =
            decide_sync_post_wait(false, false, true, true, kV2, kVPost, 99u);
        CHECK_EQ(d.action, SyncPostWaitAction::DeferToMidframe);
        CHECK_EQ(d.target_fence, kV2);
    }
    // 2. mode=sync + saw_midframe=true + completed >= v2（即使 < next_v_post）-> None, 0
    {
        const SyncPostWaitDecision d =
            decide_sync_post_wait(false, false, true, true, kV2, kVPost, kV2);
        CHECK_EQ(d.action, SyncPostWaitAction::None);
        CHECK_EQ(d.target_fence, 0u);
    }
    // 3. mode=sync + saw_midframe=false（纯 UI）+ completed < v2 -> WaitImmediate, v2
    {
        const SyncPostWaitDecision d =
            decide_sync_post_wait(false, false, false, true, kV2, kVPost, 99u);
        CHECK_EQ(d.action, SyncPostWaitAction::WaitImmediate);
        CHECK_EQ(d.target_fence, kV2);
    }
    // 4. mode=sync + v_post_signaled=false -> WaitIdleFallback, 0
    {
        const SyncPostWaitDecision d =
            decide_sync_post_wait(false, false, true, false, kV2, kVPost, 99u);
        CHECK_EQ(d.action, SyncPostWaitAction::WaitIdleFallback);
        CHECK_EQ(d.target_fence, 0u);
    }
    // 5. mode=streamline + saw_midframe=true + completed == v2（< next_v_post）-> WaitImmediate, next_v_post
    {
        const SyncPostWaitDecision d =
            decide_sync_post_wait(false, true, true, true, kV2, kVPost, kV2);
        CHECK_EQ(d.action, SyncPostWaitAction::WaitImmediate);
        CHECK_EQ(d.target_fence, kVPost);
    }
    // 5b. mode=streamline + saw_midframe=true + completed < v2（< next_v_post）-> WaitImmediate, next_v_post
    {
        const SyncPostWaitDecision d =
            decide_sync_post_wait(false, true, true, true, kV2, kVPost, 99u);
        CHECK_EQ(d.action, SyncPostWaitAction::WaitImmediate);
        CHECK_EQ(d.target_fence, kVPost);
    }
    // 6. mode=streamline + saw_midframe=true + completed >= next_v_post -> None, 0
    {
        const SyncPostWaitDecision d =
            decide_sync_post_wait(false, true, true, true, kV2, kVPost, kVPost);
        CHECK_EQ(d.action, SyncPostWaitAction::None);
        CHECK_EQ(d.target_fence, 0u);
    }
    // 7. mode=streamline + saw_midframe=false（纯 UI）+ completed < next_v_post -> WaitImmediate, next_v_post
    {
        const SyncPostWaitDecision d =
            decide_sync_post_wait(false, true, false, true, kV2, kVPost, kV2);
        CHECK_EQ(d.action, SyncPostWaitAction::WaitImmediate);
        CHECK_EQ(d.target_fence, kVPost);
    }
    // 7b. mode=streamline + saw_midframe=false + completed >= next_v_post -> None, 0
    {
        const SyncPostWaitDecision d =
            decide_sync_post_wait(false, true, false, true, kV2, kVPost, kVPost);
        CHECK_EQ(d.action, SyncPostWaitAction::None);
        CHECK_EQ(d.target_fence, 0u);
    }
    // 7c. mode=sync + saw_midframe=false + completed >= v2 -> None, 0
    {
        const SyncPostWaitDecision d =
            decide_sync_post_wait(false, false, false, true, kV2, kVPost, kV2);
        CHECK_EQ(d.action, SyncPostWaitAction::None);
        CHECK_EQ(d.target_fence, 0u);
    }
    // 8. mode=streamline + v_post_signaled=false -> WaitIdleFallback, 0
    {
        const SyncPostWaitDecision d =
            decide_sync_post_wait(false, true, true, false, kV2, kVPost, kV2);
        CHECK_EQ(d.action, SyncPostWaitAction::WaitIdleFallback);
        CHECK_EQ(d.target_fence, 0u);
    }
    // 9. ffx_fg_run=true + v_post_signaled=true + completed < v2（即使 saw_midframe=false）-> DeferToMidframe, v2
    {
        const SyncPostWaitDecision d =
            decide_sync_post_wait(true, false, false, true, kV2, kVPost, 99u);
        CHECK_EQ(d.action, SyncPostWaitAction::DeferToMidframe);
        CHECK_EQ(d.target_fence, kV2);
    }
    // 10. ffx_fg_run=true + v_post_signaled=false -> WaitIdleFallback, 0
    {
        const SyncPostWaitDecision d =
            decide_sync_post_wait(true, false, true, false, kV2, kVPost, 99u);
        CHECK_EQ(d.action, SyncPostWaitAction::WaitIdleFallback);
        CHECK_EQ(d.target_fence, 0u);
    }
    // 11. device-removed（completed == UINT64_MAX）在三种模式下均返回 None, 0
    {
        const SyncPostWaitDecision d_sync =
            decide_sync_post_wait(false, false, false, true, kV2, kVPost, UINT64_MAX);
        CHECK_EQ(d_sync.action, SyncPostWaitAction::None);
        CHECK_EQ(d_sync.target_fence, 0u);

        const SyncPostWaitDecision d_sl =
            decide_sync_post_wait(false, true, false, true, kV2, kVPost, UINT64_MAX);
        CHECK_EQ(d_sl.action, SyncPostWaitAction::None);
        CHECK_EQ(d_sl.target_fence, 0u);

        const SyncPostWaitDecision d_fg =
            decide_sync_post_wait(true, false, false, true, kV2, kVPost, UINT64_MAX);
        CHECK_EQ(d_fg.action, SyncPostWaitAction::None);
        CHECK_EQ(d_fg.target_fence, 0u);
    }
    // 12. Streamline 模式对 DLSS-G 与 XeFG 均立即等待：忽略 saw_midframe，
    //     不影响 mode=sync、ffx_fg_run、completed>=next_v_post 与 !v_post_signaled。
    {
        const SyncPostWaitDecision d_streamline =
            decide_sync_post_wait(false, true, true, true, kV2, kVPost, kV2);
        CHECK_EQ(d_streamline.action, SyncPostWaitAction::WaitImmediate);
        CHECK_EQ(d_streamline.target_fence, kVPost);

        const SyncPostWaitDecision d_streamline_done =
            decide_sync_post_wait(false, true, true, true, kV2, kVPost, kVPost);
        CHECK_EQ(d_streamline_done.action, SyncPostWaitAction::None);
        CHECK_EQ(d_streamline_done.target_fence, 0u);

        const SyncPostWaitDecision d_streamline_fail =
            decide_sync_post_wait(false, true, true, false, kV2, kVPost, kV2);
        CHECK_EQ(d_streamline_fail.action, SyncPostWaitAction::WaitIdleFallback);
        CHECK_EQ(d_streamline_fail.target_fence, 0u);

        const SyncPostWaitDecision d_sync_still_defer =
            decide_sync_post_wait(false, false, true, true, kV2, kVPost, 99u);
        CHECK_EQ(d_sync_still_defer.action, SyncPostWaitAction::DeferToMidframe);
        CHECK_EQ(d_sync_still_defer.target_fence, kV2);
    }
}

int main()
{
    test_has_waitable_flag();
    test_decide_frame_latency_action();
    test_sanitize_exposed_swapchain_flags();
    test_mock_forwarding();
    test_can_skip_idempotent_resize();
    test_color_space_reapply_after_resize();
    test_resolve_present_sync_interval();
    test_fence_wait_helpers();
    test_decide_sync_post_wait();
    std::printf("D3D12ProxyFrameLatencyTest: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
