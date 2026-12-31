#pragma once

// FfxQueueGuard.h —— FFX12 D3D12 COMPUTE 队列准入、设备移除粘滞降级与重建退避/熔断纯逻辑层。
//
// 2026-12-31（Issue #47）：Intel Arc 140T 在 FfxComputeQueue=1 + OptiScaler XeSS 下触发
// DXGI_ERROR_DEVICE_HUNG / ARL_DX12COMPUTE_PAGEFAULT；旧实现无 Intel+OptiScaler 规避、
// 移除后未粘滞降级 COMPUTE、且 !g_active 惰性重建无退避/熔断，导致 45s 循环挂起 14 轮
// 及 25s 内 1200+ 次 D3D12CreateDevice 风暴。
// 本头文件刻意零 D3D / Win32 / COM / FFX / 全局状态依赖，仅依赖 <cstdint>，便于独立单测。

#include <cstdint>

namespace ffx::queue_guard
{

constexpr std::uint32_t kVendorIdIntel = 0x8086u;
constexpr std::uint64_t kDefaultRecoveryBackoffMs = 1000ull;
constexpr std::uint32_t kDefaultMaxDeviceRemovedTrips = 4u;
constexpr std::uint64_t kHealthyDispatchesToClearRemovals = 32u;

enum class QueueChoice : std::uint8_t
{
    Direct = 0,
    Compute = 1,
};

enum class QueueChoiceReason : std::uint8_t
{
    RequestedCompute = 0,
    ConfigDisabled = 1,
    SyncMode = 2,
    DemotedAfterDeviceRemoved = 3,
    IntelOptiScalerQuirk = 4,
};

struct QueuePolicyInput
{
    bool compute_requested = true;
    bool async_upscale = true;
    bool compute_demoted = false;
    std::uint32_t adapter_vendor_id = 0;
    bool optiscaler_or_xess_loaded = false;
};

struct QueuePolicyDecision
{
    QueueChoice choice = QueueChoice::Direct;
    QueueChoiceReason reason = QueueChoiceReason::ConfigDisabled;
};

enum class ReinitGate : std::uint8_t
{
    Allow = 0,
    BackoffWait = 1,
    CircuitBroken = 2,
};

struct DeviceRecoveryState
{
    bool compute_demoted = false;
    bool circuit_broken = false;
    std::uint32_t consecutive_removals = 0;
    std::uint64_t next_retry_ms = 0;
    std::uint64_t backoff_ms = kDefaultRecoveryBackoffMs;
    std::uint32_t max_removals = kDefaultMaxDeviceRemovedTrips;
};

struct RemovalEventResult
{
    bool demoted_compute_now = false;
    bool tripped_circuit_now = false;
    std::uint32_t consecutive_removals = 0;
    std::uint64_t next_retry_ms = 0;
};

constexpr std::uint64_t saturating_add_u64(std::uint64_t a, std::uint64_t b)
{
    if (b > UINT64_MAX - a)
        return UINT64_MAX;
    return a + b;
}

constexpr const char *queue_choice_name(QueueChoice choice)
{
    switch (choice)
    {
    case QueueChoice::Compute:
        return "compute";
    case QueueChoice::Direct:
    default:
        return "direct";
    }
}

constexpr const char *queue_reason_name(QueueChoiceReason reason)
{
    switch (reason)
    {
    case QueueChoiceReason::RequestedCompute:
        return "requested_compute";
    case QueueChoiceReason::ConfigDisabled:
        return "config_disabled";
    case QueueChoiceReason::SyncMode:
        return "sync_mode";
    case QueueChoiceReason::DemotedAfterDeviceRemoved:
        return "demoted_device_removed";
    case QueueChoiceReason::IntelOptiScalerQuirk:
        return "intel_optiscaler_quirk";
    default:
        return "unknown";
    }
}

constexpr QueuePolicyDecision decide_queue_policy(const QueuePolicyInput &in)
{
    // 优先级顺序：显式关闭 > 同步模式 > 粘滞降级 > Intel+OptiScaler/XeSS 规避 > COMPUTE。
    if (!in.compute_requested)
        return QueuePolicyDecision { QueueChoice::Direct, QueueChoiceReason::ConfigDisabled };
    if (!in.async_upscale)
        return QueuePolicyDecision { QueueChoice::Direct, QueueChoiceReason::SyncMode };
    if (in.compute_demoted)
        return QueuePolicyDecision { QueueChoice::Direct, QueueChoiceReason::DemotedAfterDeviceRemoved };
    if (in.adapter_vendor_id == kVendorIdIntel && in.optiscaler_or_xess_loaded)
        return QueuePolicyDecision { QueueChoice::Direct, QueueChoiceReason::IntelOptiScalerQuirk };
    return QueuePolicyDecision { QueueChoice::Compute, QueueChoiceReason::RequestedCompute };
}

inline RemovalEventResult on_device_removed(DeviceRecoveryState &st,
                                            QueueChoice active_queue,
                                            bool d3d12_removed,
                                            std::uint64_t now_ms)
{
    RemovalEventResult res {};
    // 仅 D3D12 COMPUTE 队列移除触发粘滞降级；D3D11 移除可能来自游戏自身，不应永久拉黑 COMPUTE。
    if (d3d12_removed && active_queue == QueueChoice::Compute && !st.compute_demoted)
    {
        st.compute_demoted = true;
        res.demoted_compute_now = true;
    }
    if (st.consecutive_removals < UINT32_MAX)
        ++st.consecutive_removals;
    if (st.max_removals > 0u && st.consecutive_removals >= st.max_removals)
    {
        if (!st.circuit_broken)
            res.tripped_circuit_now = true;
        st.circuit_broken = true;
        st.next_retry_ms = 0;
    }
    else if (!st.circuit_broken)
    {
        st.next_retry_ms = saturating_add_u64(now_ms, st.backoff_ms);
    }
    res.consecutive_removals = st.consecutive_removals;
    res.next_retry_ms = st.next_retry_ms;
    return res;
}

inline void on_init_failed(DeviceRecoveryState &st, std::uint64_t now_ms)
{
    // 熔断态禁止覆写退避字段；非熔断态不递增 consecutive_removals，避免 TDR 窗口内提前耗尽配额。
    if (st.circuit_broken)
        return;
    st.next_retry_ms = saturating_add_u64(now_ms, st.backoff_ms);
}

inline void on_healthy_dispatches(DeviceRecoveryState &st, std::uint64_t completed_on_current_device)
{
    if (completed_on_current_device < kHealthyDispatchesToClearRemovals)
        return;
    // 清零连续移除计数与退避时间，但保持 compute_demoted 粘滞（且不动 circuit_broken）。
    st.consecutive_removals = 0;
    st.next_retry_ms = 0;
}

constexpr ReinitGate check_reinit_gate(const DeviceRecoveryState &st, std::uint64_t now_ms)
{
    if (st.circuit_broken)
        return ReinitGate::CircuitBroken;
    if (st.next_retry_ms != 0 && now_ms < st.next_retry_ms)
        return ReinitGate::BackoffWait;
    return ReinitGate::Allow;
}

inline void reset_recovery_state(DeviceRecoveryState &st, bool clear_compute_demotion)
{
    // 保留 backoff_ms 与 max_removals 配置值，只复位运行期状态。
    st.circuit_broken = false;
    st.consecutive_removals = 0;
    st.next_retry_ms = 0;
    if (clear_compute_demotion)
        st.compute_demoted = false;
}

} // namespace ffx::queue_guard
