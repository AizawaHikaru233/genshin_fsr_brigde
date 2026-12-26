// D3D12ProxyFrameLatencyTest.cpp —— D3D12SwapChainProxy FrameLatency 所有权守卫纯逻辑与 mock 转发单测。
//
// 为什么要有它：未请求 WAITABLE_OBJECT(0x40) 的交换链若透传 FrameLatency 调用，会悄无声息
// 覆写 Streamline / FG 底层 pacer 内部队列深度（如 1 -> 6），且仅靠实机难以构造全部边界组合。
// 本 target 零 GPU / 零 D3D .lib / 零 Detours 依赖，在任意构型（含 Release）默认编译运行。

#include "D3D12SwapChainProxy.h"

#include <cstdint>
#include <cstdio>

using d3d12_proxy::FrameLatencyAction;
using d3d12_proxy::decide_frame_latency_action;
using d3d12_proxy::has_waitable_flag;
using d3d12_proxy::kFrameLatencyWaitableFlag;
using d3d12_proxy::sanitize_exposed_swapchain_flags;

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

int main()
{
    test_has_waitable_flag();
    test_decide_frame_latency_action();
    test_sanitize_exposed_swapchain_flags();
    test_mock_forwarding();
    std::printf("D3D12ProxyFrameLatencyTest: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
