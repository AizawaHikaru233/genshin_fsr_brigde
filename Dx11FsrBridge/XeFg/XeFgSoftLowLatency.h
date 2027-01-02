#pragma once

// XeFgSoftLowLatency.h —— 纯软件帧首低延迟（方案 2：背压预算转移 JIT）与软件低延迟限帧（方案 4）。
// 零 Win32 / D3D12 / OS 依赖、零异常，可在主工程与单元测试中直接复用。
//
// 架构要点：
//   1. 绝不干预后台 PresentThreadMain 的 IDXGISwapChain::Present，所有等待均发生在主线程帧首
//      （impl_reflex_sleep，输入采样之前），彻底规避 AMD 驱动级 Anti-Lag Present 自旋波浪。
//   2. 方案 2 守恒不变式：GPU-bound 稳态下 S_k + W_k = T_base - T_cpu。控制器将 PresentImpl
//      末尾多余背压 W_k 慢进转移至帧首睡眠 S_k，保留抖动自适应安全垫 W_target；遇欠压或空泡快退，
//      CPU-bound / 外部锁帧下 W_k -> 0 时自动归零退让。
//   3. 方案 4 帧首软件限帧：按最终输出帧率上限 max_output_fps 换算源帧周期 T_cap = 1e6 * mult / fps，
//      相位锁步进防漂移，与方案 2 取 max(target_jit, target_cap) 无缝协同。

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace xefg_native
{

enum class SoftLlMode : std::uint8_t
{
    Off = 0,
    JitOnly = 1,
    CapOnly = 2,
    JitAndCap = 3,
};

inline constexpr SoftLlMode decide_soft_ll_mode(
    bool native_ll_active,
    bool cfg_low_latency_enabled,
    bool soft_ll_enabled,
    std::uint32_t max_output_fps) noexcept
{
    if (native_ll_active)
        return SoftLlMode::Off;
    const bool want_jit = cfg_low_latency_enabled && soft_ll_enabled;
    const bool want_cap = (max_output_fps > 0u);
    if (want_jit && want_cap)
        return SoftLlMode::JitAndCap;
    if (want_jit)
        return SoftLlMode::JitOnly;
    if (want_cap)
        return SoftLlMode::CapOnly;
    return SoftLlMode::Off;
}

inline constexpr const char *soft_ll_mode_name(SoftLlMode mode) noexcept
{
    switch (mode)
    {
    case SoftLlMode::JitOnly:   return "jit";
    case SoftLlMode::CapOnly:   return "cap";
    case SoftLlMode::JitAndCap: return "jit+cap";
    default:                    return "off";
    }
}

class SoftLowLatencyController
{
public:
    struct FrameFeedback
    {
        double period_us = 0.0;        // 源帧周期估计（优先 m_gpu_period_us，回退 m_ema_render_us）
        double backpressure_us = 0.0;  // 本帧 PresentImpl 实际阻塞背压（slot_wait + virtual_bb/pkt_wait）
        bool bubble_detected = false;  // 入队前检测到队列与后台呈现线程均空闲（断粮信号）
        bool reset_frame = false;      // 切场景 / 切倍率 / 长暂停
        bool soft_ll_enabled = false;  // 当前是否允许方案 2 闭环学习
    };

    struct SleepPlan
    {
        double target_us = 0.0;        // 目标唤醒时刻（µs）
        double planned_sleep_us = 0.0; // 总计划睡眠时长（µs）
        double jit_sleep_us = 0.0;     // 方案 2 贡献睡眠时长（µs）
        double cap_sleep_us = 0.0;     // 方案 4 限帧贡献睡眠时长（µs）
        bool cap_dominant = false;     // true 表示本次由限帧主导（队列空不得提前打断）
        bool allow_idle_abort = false; // true 表示仅纯 JIT 睡眠，队列排空且 worker 空闲可早醒防掉帧
    };

    static constexpr double kMinPeriodUs = 1500.0;
    static constexpr double kMaxPeriodUs = 100000.0;
    static constexpr double kMinMarginUs = 800.0;
    static constexpr double kMaxBaseMarginUs = 2000.0;
    static constexpr double kMaxJitterPadUs = 2000.0;
    static constexpr double kMaxJitSleepUs = 50000.0;
    static constexpr double kMaxCapSleepUs = 100000.0;
    static constexpr double kMaxClimbStepUs = 500.0;

    static double compute_target_margin_us(double period_us, double jitter_pad_us) noexcept
    {
        if (!std::isfinite(period_us) || period_us < kMinPeriodUs)
            return kMinMarginUs;
        const double base = std::clamp(period_us * 0.08, kMinMarginUs, kMaxBaseMarginUs);
        const double pad = std::isfinite(jitter_pad_us)
                               ? std::clamp(jitter_pad_us, 0.0, kMaxJitterPadUs)
                               : 0.0;
        return std::min(base + pad, period_us * 0.35);
    }

    static double compute_cap_source_period_us(
        std::uint32_t max_output_fps,
        std::uint32_t multiplier) noexcept
    {
        if (max_output_fps == 0u)
            return 0.0;
        const std::uint32_t mult = std::clamp(multiplier, 1u, 6u);
        const std::uint32_t eff_fps = std::clamp(max_output_fps, 10u, 1000u);
        const double raw_us =
            (1000000.0 * static_cast<double>(mult)) / static_cast<double>(eff_fps);
        return std::clamp(raw_us, 1000.0, kMaxCapSleepUs);
    }

    void reset() noexcept
    {
        m_sleep_us = 0.0;
        m_jitter_pad_us = 0.0;
        m_last_margin_us = kMinMarginUs;
        m_last_applied_sleep_us = 0.0;
        m_last_wake_us = 0.0;
        m_cap_next_wake_us = 0.0;
        m_cap_last_period_us = 0.0;
        m_last_cap_dominant = false;
    }

    void reset_jit_only() noexcept
    {
        m_sleep_us = 0.0;
        m_jitter_pad_us = 0.0;
        m_last_margin_us = kMinMarginUs;
    }

    void on_frame_feedback(const FrameFeedback &fb) noexcept
    {
        if (!fb.soft_ll_enabled)
        {
            reset_jit_only();
            return;
        }
        if (fb.reset_frame ||
            !std::isfinite(fb.period_us) ||
            fb.period_us < kMinPeriodUs ||
            fb.period_us > kMaxPeriodUs)
        {
            reset_jit_only();
            return;
        }

        const double pw = (std::isfinite(fb.backpressure_us) && fb.backpressure_us > 0.0)
                              ? fb.backpressure_us
                              : 0.0;
        const double margin = compute_target_margin_us(fb.period_us, m_jitter_pad_us);
        m_last_margin_us = margin;

        if (fb.bubble_detected && !m_last_cap_dominant)
        {
            m_jitter_pad_us = std::min(m_jitter_pad_us + 500.0, kMaxJitterPadUs);
            const double cut = std::max(1000.0, fb.period_us * 0.15);
            m_sleep_us = std::max(0.0, m_sleep_us - cut);
        }
        else
        {
            const double err = pw - margin;
            if (err > 0.0)
            {
                const double climb = std::min(err * 0.25, kMaxClimbStepUs);
                m_sleep_us += climb;
                m_jitter_pad_us = std::max(0.0, m_jitter_pad_us * 0.96 - 10.0);
            }
            else if (err < 0.0)
            {
                // 欠压快退（保护基础帧与 1% Low）；限帧主导时 GPU 非满载，pw=0 属正常，不虚抬 jitter_pad。
                m_sleep_us = std::max(0.0, m_sleep_us + err);
                if (!m_last_cap_dominant && pw < 200.0 && m_last_applied_sleep_us > 200.0)
                {
                    m_jitter_pad_us = std::min(m_jitter_pad_us + 250.0, kMaxJitterPadUs);
                }
            }
        }

        const double updated_margin = compute_target_margin_us(fb.period_us, m_jitter_pad_us);
        m_last_margin_us = updated_margin;
        const double max_sleep = std::clamp(fb.period_us - updated_margin, 0.0, kMaxJitSleepUs);
        m_sleep_us = std::clamp(m_sleep_us, 0.0, max_sleep);
    }

    SleepPlan plan_sleep(
        double now_us,
        bool soft_ll_active,
        std::uint32_t max_output_fps,
        std::uint32_t multiplier) noexcept
    {
        SleepPlan plan {};
        plan.target_us = now_us;
        if (!std::isfinite(now_us) || now_us <= 0.0)
        {
            m_last_cap_dominant = false;
            return plan;
        }

        double jit_sleep = 0.0;
        if (soft_ll_active)
        {
            jit_sleep = std::clamp(m_sleep_us, 0.0, kMaxJitSleepUs);
        }
        else
        {
            reset_jit_only();
        }

        double cap_sleep = 0.0;
        const double cap_period = compute_cap_source_period_us(max_output_fps, multiplier);
        if (cap_period > 0.0)
        {
            const bool period_changed = std::fabs(cap_period - m_cap_last_period_us) > 5.0;
            const bool out_of_phase =
                (m_cap_next_wake_us <= 0.0) ||
                (now_us > m_cap_next_wake_us + cap_period * 1.5) ||
                (m_cap_next_wake_us > now_us + cap_period * 1.5);
            if (period_changed || out_of_phase)
            {
                if (m_last_wake_us > 0.0 &&
                    now_us >= m_last_wake_us &&
                    (now_us - m_last_wake_us) <= cap_period * 1.5)
                {
                    m_cap_next_wake_us = m_last_wake_us + cap_period;
                }
                else
                {
                    // 首次锚定或帧耗时已超过 1.5x 限帧周期（重载跌破上限）：本帧不额外补睡，仅以当前时刻重建相位。
                    m_cap_next_wake_us = now_us;
                }
            }
            else
            {
                m_cap_next_wake_us += cap_period;
            }
            m_cap_last_period_us = cap_period;
            if (m_cap_next_wake_us > now_us)
                cap_sleep = std::clamp(m_cap_next_wake_us - now_us, 0.0, kMaxCapSleepUs);
        }
        else
        {
            m_cap_next_wake_us = 0.0;
            m_cap_last_period_us = 0.0;
        }

        plan.jit_sleep_us = jit_sleep;
        plan.cap_sleep_us = cap_sleep;
        plan.planned_sleep_us = std::max(jit_sleep, cap_sleep);
        plan.cap_dominant = (cap_sleep > 0.0) && (cap_sleep > jit_sleep + 50.0);
        plan.allow_idle_abort = !plan.cap_dominant && (jit_sleep > 0.0);
        plan.target_us = now_us + plan.planned_sleep_us;

        m_last_cap_dominant = plan.cap_dominant;
        return plan;
    }

    void on_sleep_complete(double actual_slept_us, double wake_now_us, bool interrupted) noexcept
    {
        m_last_applied_sleep_us =
            (std::isfinite(actual_slept_us) && actual_slept_us > 0.0) ? actual_slept_us : 0.0;
        if (std::isfinite(wake_now_us) && wake_now_us > 0.0)
            m_last_wake_us = wake_now_us;

        if (interrupted && !m_last_cap_dominant)
        {
            m_sleep_us = std::min(m_sleep_us, m_last_applied_sleep_us);
            m_jitter_pad_us = std::min(m_jitter_pad_us + 250.0, kMaxJitterPadUs);
        }
    }

    double current_sleep_us() const noexcept { return m_sleep_us; }
    double current_margin_us() const noexcept { return m_last_margin_us; }
    double current_jitter_pad_us() const noexcept { return m_jitter_pad_us; }
    double last_applied_sleep_us() const noexcept { return m_last_applied_sleep_us; }
    double last_wake_us() const noexcept { return m_last_wake_us; }
    bool last_cap_dominant() const noexcept { return m_last_cap_dominant; }

private:
    double m_sleep_us = 0.0;
    double m_jitter_pad_us = 0.0;
    double m_last_margin_us = kMinMarginUs;
    double m_last_applied_sleep_us = 0.0;
    double m_last_wake_us = 0.0;
    double m_cap_next_wake_us = 0.0;
    double m_cap_last_period_us = 0.0;
    bool m_last_cap_dominant = false;
};

} // namespace xefg_native
