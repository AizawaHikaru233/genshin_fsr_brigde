// FfxQueueGuardTest.cpp —— FfxQueueGuard.h 纯逻辑单测（2026-12-31，Issue #47）。
//
// 零 D3D / Win32 / COM / FFX / 全局依赖，在任意构型默认编译并纳入 ctest。

#include "FfxQueueGuard.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

using namespace ffx::queue_guard;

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
#define CHECK_STREQ(a, b) check(std::strcmp((a), (b)) == 0, #a " == " #b, __LINE__)

void test_names_and_constants()
{
    CHECK_EQ(kVendorIdIntel, 0x8086u);
    CHECK_EQ(kDefaultRecoveryBackoffMs, 1000ull);
    CHECK_EQ(kDefaultMaxDeviceRemovedTrips, 4u);
    CHECK_EQ(kHealthyDispatchesToClearRemovals, 32u);

    CHECK_STREQ(queue_choice_name(QueueChoice::Direct), "direct");
    CHECK_STREQ(queue_choice_name(QueueChoice::Compute), "compute");
    CHECK_STREQ(queue_choice_name(static_cast<QueueChoice>(99)), "direct");

    CHECK_STREQ(queue_reason_name(QueueChoiceReason::RequestedCompute), "requested_compute");
    CHECK_STREQ(queue_reason_name(QueueChoiceReason::ConfigDisabled), "config_disabled");
    CHECK_STREQ(queue_reason_name(QueueChoiceReason::SyncMode), "sync_mode");
    CHECK_STREQ(queue_reason_name(QueueChoiceReason::DemotedAfterDeviceRemoved), "demoted_device_removed");
    CHECK_STREQ(queue_reason_name(QueueChoiceReason::IntelOptiScalerQuirk), "intel_optiscaler_quirk");
    CHECK_STREQ(queue_reason_name(static_cast<QueueChoiceReason>(99)), "unknown");
}

void test_saturating_add()
{
    CHECK_EQ(saturating_add_u64(0u, 0u), 0u);
    CHECK_EQ(saturating_add_u64(123u, 456u), 579u);
    CHECK_EQ(saturating_add_u64(UINT64_MAX, 0u), UINT64_MAX);
    CHECK_EQ(saturating_add_u64(0u, UINT64_MAX), UINT64_MAX);
    CHECK_EQ(saturating_add_u64(UINT64_MAX, 1u), UINT64_MAX);
    CHECK_EQ(saturating_add_u64(1u, UINT64_MAX), UINT64_MAX);
    CHECK_EQ(saturating_add_u64(UINT64_MAX - 10u, 10u), UINT64_MAX);
    CHECK_EQ(saturating_add_u64(UINT64_MAX - 10u, 11u), UINT64_MAX);
    CHECK_EQ(saturating_add_u64(UINT64_MAX, UINT64_MAX), UINT64_MAX);
}

void test_queue_policy_priority()
{
    // 优先级 1：!compute_requested 压倒一切。
    {
        QueuePolicyInput in {};
        in.compute_requested = false;
        in.async_upscale = false;
        in.compute_demoted = true;
        in.adapter_vendor_id = kVendorIdIntel;
        in.optiscaler_or_xess_loaded = true;
        const QueuePolicyDecision d = decide_queue_policy(in);
        CHECK_EQ(d.choice, QueueChoice::Direct);
        CHECK_EQ(d.reason, QueueChoiceReason::ConfigDisabled);
    }

    // 优先级 2：!async_upscale 压倒 demoted 与 Intel+OptiScaler。
    {
        QueuePolicyInput in {};
        in.compute_requested = true;
        in.async_upscale = false;
        in.compute_demoted = true;
        in.adapter_vendor_id = kVendorIdIntel;
        in.optiscaler_or_xess_loaded = true;
        const QueuePolicyDecision d = decide_queue_policy(in);
        CHECK_EQ(d.choice, QueueChoice::Direct);
        CHECK_EQ(d.reason, QueueChoiceReason::SyncMode);
    }

    // 优先级 3：compute_demoted 压倒 Intel+OptiScaler。
    {
        QueuePolicyInput in {};
        in.compute_requested = true;
        in.async_upscale = true;
        in.compute_demoted = true;
        in.adapter_vendor_id = kVendorIdIntel;
        in.optiscaler_or_xess_loaded = true;
        const QueuePolicyDecision d = decide_queue_policy(in);
        CHECK_EQ(d.choice, QueueChoice::Direct);
        CHECK_EQ(d.reason, QueueChoiceReason::DemotedAfterDeviceRemoved);
    }

    // 优先级 4：Intel + OptiScaler/libxess 规避。
    {
        QueuePolicyInput in {};
        in.compute_requested = true;
        in.async_upscale = true;
        in.compute_demoted = false;
        in.adapter_vendor_id = kVendorIdIntel;
        in.optiscaler_or_xess_loaded = true;
        const QueuePolicyDecision d = decide_queue_policy(in);
        CHECK_EQ(d.choice, QueueChoice::Direct);
        CHECK_EQ(d.reason, QueueChoiceReason::IntelOptiScalerQuirk);
    }

    // 负例：Intel 无 OptiScaler/libxess（纯 Bridge 原生 FSR）允许 COMPUTE。
    {
        QueuePolicyInput in {};
        in.compute_requested = true;
        in.async_upscale = true;
        in.compute_demoted = false;
        in.adapter_vendor_id = kVendorIdIntel;
        in.optiscaler_or_xess_loaded = false;
        const QueuePolicyDecision d = decide_queue_policy(in);
        CHECK_EQ(d.choice, QueueChoice::Compute);
        CHECK_EQ(d.reason, QueueChoiceReason::RequestedCompute);
    }

    // 负例：非 Intel（AMD / NVIDIA / 0 / 0x8087）即使有 OptiScaler/libxess 也允许 COMPUTE。
    const std::uint32_t non_intel[] = { 0x0u, 0x1002u, 0x10DEu, 0x8087u };
    for (std::uint32_t vid : non_intel)
    {
        QueuePolicyInput in {};
        in.compute_requested = true;
        in.async_upscale = true;
        in.compute_demoted = false;
        in.adapter_vendor_id = vid;
        in.optiscaler_or_xess_loaded = true;
        const QueuePolicyDecision d = decide_queue_policy(in);
        CHECK_EQ(d.choice, QueueChoice::Compute);
        CHECK_EQ(d.reason, QueueChoiceReason::RequestedCompute);
    }
}

void test_device_removed_demotion_and_circuit()
{
    // D3D12 COMPUTE 移除：首次置粘滞降级，后续重复移除不再置 demoted_compute_now。
    {
        DeviceRecoveryState st {};
        const RemovalEventResult r1 = on_device_removed(st, QueueChoice::Compute, true, 5000u);
        CHECK(st.compute_demoted);
        CHECK(r1.demoted_compute_now);
        CHECK(!r1.tripped_circuit_now);
        CHECK(!st.circuit_broken);
        CHECK_EQ(r1.consecutive_removals, 1u);
        CHECK_EQ(st.consecutive_removals, 1u);
        CHECK_EQ(r1.next_retry_ms, 6000u);
        CHECK_EQ(st.next_retry_ms, 6000u);

        const RemovalEventResult r2 = on_device_removed(st, QueueChoice::Compute, true, 7000u);
        CHECK(st.compute_demoted);
        CHECK(!r2.demoted_compute_now);
        CHECK(!r2.tripped_circuit_now);
        CHECK_EQ(r2.consecutive_removals, 2u);
        CHECK_EQ(r2.next_retry_ms, 8000u);

        const RemovalEventResult r3 = on_device_removed(st, QueueChoice::Direct, true, 9000u);
        CHECK(st.compute_demoted);
        CHECK(!r3.demoted_compute_now);
        CHECK(!r3.tripped_circuit_now);
        CHECK_EQ(r3.consecutive_removals, 3u);
        CHECK_EQ(r3.next_retry_ms, 10000u);

        const RemovalEventResult r4 = on_device_removed(st, QueueChoice::Direct, true, 11000u);
        CHECK(st.circuit_broken);
        CHECK(r4.tripped_circuit_now);
        CHECK_EQ(r4.consecutive_removals, 4u);
        CHECK_EQ(r4.next_retry_ms, 0u);
        CHECK_EQ(st.next_retry_ms, 0u);

        // 第 5 次移除保持熔断，tripped_circuit_now 不重复置 true，next_retry_ms 保持 0。
        const RemovalEventResult r5 = on_device_removed(st, QueueChoice::Direct, true, 12000u);
        CHECK(st.circuit_broken);
        CHECK(!r5.tripped_circuit_now);
        CHECK_EQ(r5.consecutive_removals, 5u);
        CHECK_EQ(r5.next_retry_ms, 0u);
    }

    // D3D12 DIRECT 移除：不置 compute_demoted，但推进移除计数与退避。
    {
        DeviceRecoveryState st {};
        const RemovalEventResult r = on_device_removed(st, QueueChoice::Direct, true, 100u);
        CHECK(!st.compute_demoted);
        CHECK(!r.demoted_compute_now);
        CHECK_EQ(r.consecutive_removals, 1u);
        CHECK_EQ(r.next_retry_ms, 1100u);
    }

    // D3D11 + COMPUTE 移除：不置 compute_demoted，但推进移除计数与熔断。
    {
        DeviceRecoveryState st {};
        st.max_removals = 2u;
        const RemovalEventResult r1 = on_device_removed(st, QueueChoice::Compute, false, 100u);
        CHECK(!st.compute_demoted);
        CHECK(!r1.demoted_compute_now);
        CHECK(!r1.tripped_circuit_now);
        CHECK_EQ(r1.consecutive_removals, 1u);
        CHECK_EQ(r1.next_retry_ms, 1100u);

        const RemovalEventResult r2 = on_device_removed(st, QueueChoice::Compute, false, 2000u);
        CHECK(!st.compute_demoted);
        CHECK(!r2.demoted_compute_now);
        CHECK(r2.tripped_circuit_now);
        CHECK(st.circuit_broken);
        CHECK_EQ(r2.consecutive_removals, 2u);
        CHECK_EQ(r2.next_retry_ms, 0u);
    }

    // max_removals == 1 且首次为 D3D12 COMPUTE：同时置 demoted_compute_now 与 tripped_circuit_now。
    {
        DeviceRecoveryState st {};
        st.max_removals = 1u;
        const RemovalEventResult r = on_device_removed(st, QueueChoice::Compute, true, 50u);
        CHECK(st.compute_demoted);
        CHECK(r.demoted_compute_now);
        CHECK(st.circuit_broken);
        CHECK(r.tripped_circuit_now);
        CHECK_EQ(r.consecutive_removals, 1u);
        CHECK_EQ(r.next_retry_ms, 0u);
    }

    // max_removals == 0 表示禁用熔断，永不置 circuit_broken，只做退避等待。
    {
        DeviceRecoveryState st {};
        st.max_removals = 0u;
        st.backoff_ms = 250u;
        for (std::uint32_t i = 1; i <= 10u; ++i)
        {
            const std::uint64_t now = static_cast<std::uint64_t>(i) * 500u;
            const RemovalEventResult r = on_device_removed(st, QueueChoice::Direct, true, now);
            CHECK(!st.circuit_broken);
            CHECK(!r.tripped_circuit_now);
            CHECK_EQ(r.consecutive_removals, i);
            CHECK_EQ(r.next_retry_ms, now + 250u);
        }
    }

    // 异常手工状态：circuit_broken==true 且 max_removals==0 时不写回非零 next_retry_ms。
    {
        DeviceRecoveryState st {};
        st.max_removals = 0u;
        st.circuit_broken = true;
        st.next_retry_ms = 0u;
        const RemovalEventResult r = on_device_removed(st, QueueChoice::Direct, true, 1000u);
        CHECK(st.circuit_broken);
        CHECK(!r.tripped_circuit_now);
        CHECK_EQ(r.next_retry_ms, 0u);
        CHECK_EQ(st.next_retry_ms, 0u);
    }

    // 饱和边界：UINT32_MAX 与 UINT64_MAX 均不回绕。
    {
        DeviceRecoveryState st {};
        st.max_removals = 0u;
        st.backoff_ms = 5000u;
        st.consecutive_removals = UINT32_MAX - 1u;

        const RemovalEventResult r1 = on_device_removed(st, QueueChoice::Direct, true, UINT64_MAX - 10u);
        CHECK_EQ(r1.consecutive_removals, UINT32_MAX);
        CHECK_EQ(r1.next_retry_ms, UINT64_MAX);

        const RemovalEventResult r2 = on_device_removed(st, QueueChoice::Direct, true, UINT64_MAX);
        CHECK_EQ(r2.consecutive_removals, UINT32_MAX);
        CHECK_EQ(r2.next_retry_ms, UINT64_MAX);
    }
}

void test_on_init_failed()
{
    // 非熔断态：覆盖设置退避时间且不递增 consecutive_removals。
    {
        DeviceRecoveryState st {};
        st.consecutive_removals = 1u;
        st.next_retry_ms = 5000u;
        on_init_failed(st, 2000u);
        CHECK_EQ(st.consecutive_removals, 1u);
        CHECK(!st.circuit_broken);
        CHECK_EQ(st.next_retry_ms, 3000u); // 覆写语义

        on_init_failed(st, 4500u);
        CHECK_EQ(st.consecutive_removals, 1u);
        CHECK_EQ(st.next_retry_ms, 5500u);

        on_init_failed(st, UINT64_MAX - 100u);
        CHECK_EQ(st.next_retry_ms, UINT64_MAX);
    }

    // 熔断态：保持熔断且不改 next_retry_ms / consecutive_removals。
    {
        DeviceRecoveryState st {};
        st.circuit_broken = true;
        st.consecutive_removals = 4u;
        st.next_retry_ms = 0u;
        on_init_failed(st, 9999u);
        CHECK(st.circuit_broken);
        CHECK_EQ(st.consecutive_removals, 4u);
        CHECK_EQ(st.next_retry_ms, 0u);
    }
}

void test_check_reinit_gate()
{
    DeviceRecoveryState st {};
    CHECK_EQ(check_reinit_gate(st, 0u), ReinitGate::Allow);
    CHECK_EQ(check_reinit_gate(st, 1000u), ReinitGate::Allow);

    st.next_retry_ms = 5000u;
    CHECK_EQ(check_reinit_gate(st, 0u), ReinitGate::BackoffWait);
    CHECK_EQ(check_reinit_gate(st, 4999u), ReinitGate::BackoffWait);
    CHECK_EQ(check_reinit_gate(st, 5000u), ReinitGate::Allow);
    CHECK_EQ(check_reinit_gate(st, 5001u), ReinitGate::Allow);
    CHECK_EQ(check_reinit_gate(st, UINT64_MAX), ReinitGate::Allow);

    // backoff_ms == 0：同毫秒即放行。
    st.next_retry_ms = 0u;
    st.backoff_ms = 0u;
    (void)on_device_removed(st, QueueChoice::Direct, true, 7777u);
    CHECK_EQ(st.next_retry_ms, 7777u);
    CHECK_EQ(check_reinit_gate(st, 7777u), ReinitGate::Allow);

    // circuit_broken 优先于任何时间戳。
    st.circuit_broken = true;
    CHECK_EQ(check_reinit_gate(st, 0u), ReinitGate::CircuitBroken);
    CHECK_EQ(check_reinit_gate(st, 7777u), ReinitGate::CircuitBroken);
    CHECK_EQ(check_reinit_gate(st, UINT64_MAX), ReinitGate::CircuitBroken);
}

void test_healthy_dispatches_and_reset()
{
    // 31 次保持移除计数、退避与 compute_demoted；32 次清零计数与退避，但保持 compute_demoted。
    {
        DeviceRecoveryState st {};
        (void)on_device_removed(st, QueueChoice::Compute, true, 1000u);
        CHECK(st.compute_demoted);
        CHECK_EQ(st.consecutive_removals, 1u);
        CHECK_EQ(st.next_retry_ms, 2000u);

        on_healthy_dispatches(st, 0u);
        on_healthy_dispatches(st, 31u);
        CHECK_EQ(st.consecutive_removals, 1u);
        CHECK_EQ(st.next_retry_ms, 2000u);
        CHECK(st.compute_demoted);

        on_healthy_dispatches(st, 32u);
        CHECK_EQ(st.consecutive_removals, 0u);
        CHECK_EQ(st.next_retry_ms, 0u);
        CHECK(st.compute_demoted);
        CHECK(!st.circuit_broken);

        // 熔断态即使误调 on_healthy_dispatches(32) 也不解除熔断。
        st.circuit_broken = true;
        st.consecutive_removals = 4u;
        on_healthy_dispatches(st, 64u);
        CHECK(st.circuit_broken);
    }

    // reset_recovery_state 保留配置值，按参数决定是否清除 compute_demoted。
    {
        DeviceRecoveryState st {};
        st.backoff_ms = 2500u;
        st.max_removals = 7u;
        st.compute_demoted = true;
        st.circuit_broken = true;
        st.consecutive_removals = 7u;
        st.next_retry_ms = 9999u;

        reset_recovery_state(st, false);
        CHECK(!st.circuit_broken);
        CHECK_EQ(st.consecutive_removals, 0u);
        CHECK_EQ(st.next_retry_ms, 0u);
        CHECK(st.compute_demoted);
        CHECK_EQ(st.backoff_ms, 2500u);
        CHECK_EQ(st.max_removals, 7u);

        st.circuit_broken = true;
        st.consecutive_removals = 3u;
        st.next_retry_ms = 1234u;
        reset_recovery_state(st, true);
        CHECK(!st.circuit_broken);
        CHECK_EQ(st.consecutive_removals, 0u);
        CHECK_EQ(st.next_retry_ms, 0u);
        CHECK(!st.compute_demoted);
        CHECK_EQ(st.backoff_ms, 2500u);
        CHECK_EQ(st.max_removals, 7u);
    }
}

void test_issue47_end_to_end_scenarios()
{
    // 场景 A：Intel Arc 140T + OptiScaler XeSS（开箱即规避，零 COMPUTE TDR）。
    {
        DeviceRecoveryState st {};
        QueuePolicyInput in {};
        in.compute_requested = true;
        in.async_upscale = true;
        in.compute_demoted = st.compute_demoted;
        in.adapter_vendor_id = kVendorIdIntel;
        in.optiscaler_or_xess_loaded = true;
        const QueuePolicyDecision d = decide_queue_policy(in);
        CHECK_EQ(d.choice, QueueChoice::Direct);
        CHECK_EQ(d.reason, QueueChoiceReason::IntelOptiScalerQuirk);
        CHECK_EQ(st.consecutive_removals, 0u);
    }

    // 场景 B：改名代理未提前暴露 libxess.dll（或任意显卡）触发 COMPUTE TDR -> 粘滞降级 + 退避 + 恢复。
    {
        DeviceRecoveryState st {};
        QueuePolicyInput in {};
        in.compute_requested = true;
        in.async_upscale = true;
        in.adapter_vendor_id = kVendorIdIntel;
        in.optiscaler_or_xess_loaded = false;

        QueuePolicyDecision d1 = decide_queue_policy(in);
        CHECK_EQ(d1.choice, QueueChoice::Compute);

        const RemovalEventResult rem = on_device_removed(st, d1.choice, true, 10000u);
        CHECK(rem.demoted_compute_now);
        CHECK_EQ(check_reinit_gate(st, 10500u), ReinitGate::BackoffWait);
        CHECK_EQ(check_reinit_gate(st, 11000u), ReinitGate::Allow);

        // 重建瞬间驱动未恢复 -> init_failed 刷新退避，不耗尽移除次数。
        on_init_failed(st, 11000u);
        CHECK_EQ(st.consecutive_removals, 1u);
        CHECK_EQ(check_reinit_gate(st, 11999u), ReinitGate::BackoffWait);
        CHECK_EQ(check_reinit_gate(st, 12000u), ReinitGate::Allow);

        in.compute_demoted = st.compute_demoted;
        QueuePolicyDecision d2 = decide_queue_policy(in);
        CHECK_EQ(d2.choice, QueueChoice::Direct);
        CHECK_EQ(d2.reason, QueueChoiceReason::DemotedAfterDeviceRemoved);

        // 健康运行 31 帧后仍记 removals=1；满 32 帧清 removals 但保持 compute_demoted。
        on_healthy_dispatches(st, 31u);
        CHECK_EQ(st.consecutive_removals, 1u);
        on_healthy_dispatches(st, 32u);
        CHECK_EQ(st.consecutive_removals, 0u);
        CHECK(st.compute_demoted);

        in.compute_demoted = st.compute_demoted;
        CHECK_EQ(decide_queue_policy(in).choice, QueueChoice::Direct);

        // 显式 shutdown 后全量复位，可重新请求 COMPUTE。
        reset_recovery_state(st, true);
        in.compute_demoted = st.compute_demoted;
        CHECK_EQ(decide_queue_policy(in).choice, QueueChoice::Compute);
    }

    // 场景 C：连续 4 次移除触发熔断，阻断 D3D12CreateDevice 风暴，shutdown 后恢复。
    {
        DeviceRecoveryState st {};
        std::uint64_t now = 20000u;
        for (std::uint32_t i = 1; i <= 3u; ++i)
        {
            const RemovalEventResult r = on_device_removed(st, i == 1u ? QueueChoice::Compute : QueueChoice::Direct, true, now);
            CHECK(!r.tripped_circuit_now);
            CHECK_EQ(check_reinit_gate(st, now + 999u), ReinitGate::BackoffWait);
            CHECK_EQ(check_reinit_gate(st, now + 1000u), ReinitGate::Allow);
            now += 1000u;
        }
        const RemovalEventResult r4 = on_device_removed(st, QueueChoice::Direct, true, now);
        CHECK(r4.tripped_circuit_now);
        CHECK_EQ(check_reinit_gate(st, now + 3600000u), ReinitGate::CircuitBroken);

        reset_recovery_state(st, true);
        CHECK_EQ(check_reinit_gate(st, now + 3600000u), ReinitGate::Allow);
        CHECK(!st.compute_demoted);
    }
}

} // namespace

int main()
{
    test_names_and_constants();
    test_saturating_add();
    test_queue_policy_priority();
    test_device_removed_demotion_and_circuit();
    test_on_init_failed();
    test_check_reinit_gate();
    test_healthy_dispatches_and_reset();
    test_issue47_end_to_end_scenarios();
    std::printf("=== %d checks, %d failures ===\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
