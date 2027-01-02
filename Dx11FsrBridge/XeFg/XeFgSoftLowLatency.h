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

inline constexpr std::uint32_t resolve_effective_soft_cap_fps(
    std::uint32_t cfg_max_fps,
    std::uint32_t reflex_limit_us) noexcept
{
    if (reflex_limit_us > 0u)
    {
        const std::uint32_t cap = 1000000u / reflex_limit_us;
        if (cap > 0u)
            return cap;
    }
    return cfg_max_fps;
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

    static constexpr std::uint32_t kMinCapOutputFps = 10u;
    static constexpr std::uint32_t kMaxCapOutputFps = 1000u;
    static constexpr double kMinPeriodUs = 1500.0;
    static constexpr double kMaxPeriodUs = 100000.0;
    static constexpr double kMinMarginUs = 800.0;
    static constexpr double kMaxBaseMarginUs = 2000.0;
    static constexpr double kMaxJitterPadUs = 2000.0;
    static constexpr double kMaxJitSleepUs = 50000.0;
    static constexpr double kMaxCapSourcePeriodUs = 600000.0; // 覆盖 6x @ 10 FPS (600ms) 及 4x/6x @ 30 FPS (133/200ms)
    static constexpr double kMaxSleepSliceUs = 50000.0;       // 单次定时器等待切片上限（50ms），保证退出/排空及时响应
    static constexpr double kMaxCapSleepUs = kMaxCapSourcePeriodUs;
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
        const std::uint32_t eff_fps = std::clamp(max_output_fps, kMinCapOutputFps, kMaxCapOutputFps);
        const double raw_us =
            (1000000.0 * static_cast<double>(mult)) / static_cast<double>(eff_fps);
        return std::clamp(raw_us, 1000.0, kMaxCapSourcePeriodUs);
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
                cap_sleep = std::clamp(m_cap_next_wake_us - now_us, 0.0, kMaxCapSourcePeriodUs);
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

// 动态倍率（XeFgMode=dynamic:<target>）与帧首软件限帧联动控制器（零 OS 依赖，供主实现与离线回归单测共用）：
//   1. 限帧生效时将动态目标钳制在 min(raw_target_fps, active_cap_fps) 以内；
//   2. 维护独立的无主动限帧负载估计 m_ema_load_us：仅在非限帧主导（!cap_dominant）时更新，
//      避免把限帧睡眠误算进渲染耗时引发倍率正反馈飙升；
//   3. 限帧主导且已触顶达标时禁止继续升倍；当持续观测到降一档仍有充足滞回余量（>=8%）时
//      试降一档（配合 20 帧确认、4 帧未达标快速回退与指数退避冷却），既能在重载恢复轻载后
//      自动回到低倍率高基帧，又避免并行 GPU 管线下倍率来回乒乓。
class DynamicMfgController
{
public:
    static constexpr std::uint32_t kWindowSize = 8u;
    static constexpr std::uint32_t kStableThreshold = 20u;
    static constexpr std::uint32_t kBaseProbeThreshold = 60u;
    static constexpr std::uint32_t kMinBackoffThreshold = 180u;
    static constexpr std::uint32_t kMaxBackoffThreshold = 600u;
    static constexpr std::uint32_t kProbeVerifyThreshold = 20u;
    static constexpr std::uint32_t kProbeFailThreshold = 4u;

    struct ResolveResult
    {
        std::uint32_t num_generated = 1u;
        std::uint32_t prev_num_generated = 1u;
        bool switched = false;
        double base_fps = 60.0;
        double effective_target_fps = 120.0;
    };

    void reset() noexcept
    {
        m_current_n = 1u;
        m_pending_n = 1u;
        m_stable_frames = 0u;
        m_ema_load_us = 8333.0;
        m_history_count = 0u;
        m_history_cursor = 0u;
        for (double &v : m_history)
            v = 0.0;
        m_last_cap_active_us = 0.0;
        m_has_cap_sample = false;
        m_probe_active = false;
        m_probe_from_n = 1u;
        m_probe_cap_fps = 0u;
        m_probe_verify_frames = 0u;
        m_probe_fail_frames = 0u;
        m_probe_headroom_frames = 0u;
        m_probe_wait_frames = kBaseProbeThreshold;
    }

    void on_interval_outlier() noexcept
    {
        m_has_cap_sample = false;
        m_probe_headroom_frames = 0u;
    }

    void on_present_interval(
        double dt_us,
        double active_sleep_us,
        bool cap_dominant,
        double max_valid_dt_us = 50000.0) noexcept
    {
        const double hi_bound = std::clamp(max_valid_dt_us, 50000.0, 650000.0);
        if (!std::isfinite(dt_us) || dt_us < 1500.0 || dt_us > hi_bound)
        {
            on_interval_outlier();
            return;
        }

        // 限帧主导时 Present 间隔由限帧目标周期决定而非真实渲染负载：
        // 冻结 m_ema_load_us 防污染，同时记录扣除主动睡眠后的活跃耗时用于余量试降判定。
        if (cap_dominant)
        {
            const double slept =
                (std::isfinite(active_sleep_us) && active_sleep_us > 0.0) ? active_sleep_us : 0.0;
            m_last_cap_active_us = std::max(0.0, dt_us - slept);
            m_has_cap_sample = true;
            return;
        }

        m_has_cap_sample = false;
        m_probe_headroom_frames = 0u;

        m_history[m_history_cursor] = dt_us;
        m_history_cursor = (m_history_cursor + 1u) % kWindowSize;
        if (m_history_count < kWindowSize)
            ++m_history_count;

        if (m_history_count >= 4u)
        {
            double sum = 0.0, lo = m_history[0], hi = m_history[0];
            for (std::uint32_t k = 0; k < m_history_count; ++k)
            {
                const double v = m_history[k];
                sum += v;
                if (v < lo) lo = v;
                if (v > hi) hi = v;
            }
            const double trimmed = (sum - lo - hi) / static_cast<double>(m_history_count - 2u);
            m_ema_load_us = m_ema_load_us * 0.50 + trimmed * 0.50;
        }
        else
        {
            m_ema_load_us = dt_us;
        }
    }

    ResolveResult resolve(
        double raw_target_fps,
        std::uint32_t active_cap_fps,
        bool cap_dominant,
        std::uint32_t max_generated) noexcept
    {
        ResolveResult out {};
        const std::uint32_t max_gen = std::clamp(max_generated, 1u, 5u);
        double eff_target = (std::isfinite(raw_target_fps) && raw_target_fps > 1.0)
                                ? raw_target_fps
                                : 120.0;
        std::uint32_t eff_cap_u = 0u;
        if (active_cap_fps > 0u)
        {
            eff_cap_u = std::clamp(
                active_cap_fps,
                SoftLowLatencyController::kMinCapOutputFps,
                SoftLowLatencyController::kMaxCapOutputFps);
            eff_target = std::min(eff_target, static_cast<double>(eff_cap_u));
        }

        out.prev_num_generated = m_current_n;

        // 1) 试降验证窗口：若降一档后仍稳居 cap_dominant，满 20 帧确认成功并收紧负载上界；
        //    若降一档后跌破上限（!cap_dominant 达 4 帧），立即快速退回原倍率并指数退避冷却。
        if (m_probe_active)
        {
            if (eff_cap_u == 0u || eff_cap_u != m_probe_cap_fps)
            {
                // 用户取消或调整限帧上限：干净退出试降态，转回常规负载决策（不误触发退避）。
                m_probe_active = false;
                m_probe_cap_fps = 0u;
                m_probe_verify_frames = 0u;
                m_probe_fail_frames = 0u;
                m_probe_headroom_frames = 0u;
                m_probe_wait_frames = kBaseProbeThreshold;
            }
            else if (!cap_dominant)
            {
                m_probe_verify_frames = 0u;
                if (++m_probe_fail_frames >= kProbeFailThreshold)
                {
                    m_current_n = std::clamp(m_probe_from_n, 1u, max_gen);
                    m_probe_active = false;
                    m_probe_cap_fps = 0u;
                    m_probe_fail_frames = 0u;
                    m_probe_headroom_frames = 0u;
                    m_stable_frames = 0u;
                    const std::uint32_t doubled =
                        (m_probe_wait_frames <= kMaxBackoffThreshold / 2u)
                            ? (m_probe_wait_frames * 2u)
                            : kMaxBackoffThreshold;
                    m_probe_wait_frames = std::clamp(doubled, kMinBackoffThreshold, kMaxBackoffThreshold);
                    out.switched = (m_current_n != out.prev_num_generated);
                    out.num_generated = m_current_n;
                    out.base_fps = (m_ema_load_us > 1000.0) ? (1000000.0 / m_ema_load_us) : 60.0;
                    out.effective_target_fps = eff_target;
                    return out;
                }
                m_current_n = std::clamp(m_current_n, 1u, max_gen);
                out.switched = (m_current_n != out.prev_num_generated);
                out.num_generated = m_current_n;
                out.base_fps = (m_ema_load_us > 1000.0) ? (1000000.0 / m_ema_load_us) : 60.0;
                out.effective_target_fps = eff_target;
                return out;
            }
            else
            {
                m_probe_fail_frames = 0u;
                if (++m_probe_verify_frames >= kProbeVerifyThreshold)
                {
                    m_probe_active = false;
                    m_probe_cap_fps = 0u;
                    m_probe_verify_frames = 0u;
                    m_probe_headroom_frames = 0u;
                    m_probe_wait_frames = kBaseProbeThreshold;
                    // 已证实当前倍率下可稳定达标：将冻结负载上界收紧至当前源帧周期。
                    const double cur_cap_period =
                        SoftLowLatencyController::compute_cap_source_period_us(eff_cap_u, m_current_n + 1u);
                    if (cur_cap_period > 1000.0 && m_ema_load_us > cur_cap_period)
                    {
                        m_ema_load_us = cur_cap_period;
                        m_history_count = 0u;
                        m_history_cursor = 0u;
                    }
                }
                m_current_n = std::clamp(m_current_n, 1u, max_gen);
                out.switched = (m_current_n != out.prev_num_generated);
                out.num_generated = m_current_n;
                out.base_fps = (m_ema_load_us > 1000.0) ? (1000000.0 / m_ema_load_us) : 60.0;
                out.effective_target_fps = eff_target;
                return out;
            }
        }

        const double base_fps = (m_ema_load_us > 1000.0) ? (1000000.0 / m_ema_load_us) : 60.0;
        const double ratio = std::clamp(
            eff_target / base_fps,
            2.0,
            static_cast<double>(max_gen + 1u));
        const int desired_mult = std::clamp(
            static_cast<int>(std::lround(ratio)),
            2,
            static_cast<int>(max_gen + 1u));
        std::uint32_t desired_n = static_cast<std::uint32_t>(desired_mult - 1);

        // 限帧主导且已触顶达标（eff_target <= eff_cap 恒成立）时，严禁继续升倍压低基帧率。
        if (cap_dominant && eff_cap_u > 0u)
            desired_n = std::min(desired_n, m_current_n);

        if (desired_n != m_current_n)
        {
            m_probe_headroom_frames = 0u;
            if (desired_n == m_pending_n)
            {
                if (++m_stable_frames >= kStableThreshold)
                {
                    if (desired_n > m_current_n)
                        m_probe_wait_frames = kBaseProbeThreshold;
                    m_current_n = desired_n;
                    m_stable_frames = 0u;
                    out.switched = true;
                }
            }
            else
            {
                m_pending_n = desired_n;
                m_stable_frames = 1u;
            }
        }
        else
        {
            m_stable_frames = 0u;
            // 2) 限帧主导下持续有充足余量时试降一档（从重载回到轻载的自动恢复路径）：
            //    要求扣除主动睡眠后的活跃耗时 <= 降一档目标周期 * 0.92（8% 滞回余量），并持续满冷却帧数。
            if (cap_dominant && eff_cap_u > 0u && m_current_n > 1u && m_has_cap_sample)
            {
                const double lower_cap_period =
                    SoftLowLatencyController::compute_cap_source_period_us(eff_cap_u, m_current_n);
                if (lower_cap_period > 1000.0 && m_last_cap_active_us <= lower_cap_period * 0.92)
                {
                    if (++m_probe_headroom_frames >= m_probe_wait_frames)
                    {
                        m_probe_from_n = m_current_n;
                        --m_current_n;
                        m_probe_active = true;
                        m_probe_cap_fps = eff_cap_u;
                        m_probe_verify_frames = 0u;
                        m_probe_fail_frames = 0u;
                        m_probe_headroom_frames = 0u;
                        out.switched = true;
                    }
                }
                else
                {
                    m_probe_headroom_frames = 0u;
                }
            }
            else
            {
                m_probe_headroom_frames = 0u;
            }
        }

        out.num_generated = m_current_n;
        out.base_fps = base_fps;
        out.effective_target_fps = eff_target;
        return out;
    }

    std::uint32_t current_num_generated() const noexcept { return m_current_n; }
    double ema_load_us() const noexcept { return m_ema_load_us; }
    bool is_probing_down() const noexcept { return m_probe_active; }
    std::uint32_t probe_wait_frames() const noexcept { return m_probe_wait_frames; }

private:
    std::uint32_t m_current_n = 1u;
    std::uint32_t m_pending_n = 1u;
    std::uint32_t m_stable_frames = 0u;
    double m_ema_load_us = 8333.0;
    double m_history[kWindowSize] {};
    std::uint32_t m_history_count = 0u;
    std::uint32_t m_history_cursor = 0u;
    double m_last_cap_active_us = 0.0;
    bool m_has_cap_sample = false;
    bool m_probe_active = false;
    std::uint32_t m_probe_from_n = 1u;
    std::uint32_t m_probe_cap_fps = 0u;
    std::uint32_t m_probe_verify_frames = 0u;
    std::uint32_t m_probe_fail_frames = 0u;
    std::uint32_t m_probe_headroom_frames = 0u;
    std::uint32_t m_probe_wait_frames = kBaseProbeThreshold;
};

} // namespace xefg_native
