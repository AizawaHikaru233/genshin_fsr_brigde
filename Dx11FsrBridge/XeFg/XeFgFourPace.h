#pragma once
#include <algorithm>
#include <cmath>

namespace xefg_native
{
// 2026-12-30（固定 3×/4× 长短帧）：仅在呈现线程上为完整的 G0..G(N-1)/R 包维护跨组目标时刻。
// 旧逻辑按 0.98 压短组内拍距并在包首重新锚定，容易将抖动集中在 R 到下一个 G0。
// 相邻包共享一次时间预算；不排入额外源帧，不移动资源归还点。单位均为微秒。
struct FourPace
{
    struct Plan
    {
        double first = 0.0;
        double step = 0.0;
    };

    double previous_ready = 0.0;
    double previous_end = 0.0;
    double expected_last = 0.0;
    double period = 0.0;
    double history[8] {};
    unsigned count = 0, cursor = 0;
    unsigned last_total = 0u;
    bool measured = false;
    bool missed_interval = false;

    static double limit_step(double step) noexcept
    {
        return std::clamp(step, 350.0, 20000.0);
    }

    void reset() noexcept
    {
        *this = {};
    }

    Plan begin(double ready, double last, double fallback, bool waited, unsigned total_frames = 4u) noexcept
    {
        const unsigned total = std::max(total_frames, 2u);
        const double dt = ready - previous_ready;
        if (last != previous_end || total != last_total || !(dt >= 1500.0 && dt <= 100000.0))
            reset();
        last_total = total;

        // 若首图已在出队前完成，ready 受上一包的睡眠影响，不能拿来估算 GPU 周期。
        // 对真实的连续低帧率保留 >50ms 的样本；单个尖峰用截尾均值剔除。
        const bool reliable = previous_ready > 0.0 && measured && waited;
        if (reliable)
        {
            history[cursor] = dt;
            cursor = (cursor + 1u) % 8u;
            if (count < 8u)
                ++count;
            double sum = 0.0, lo = dt, hi = dt;
            for (unsigned i = 0; i < count; ++i)
            {
                sum += history[i];
                lo = std::min(lo, history[i]);
                hi = std::max(hi, history[i]);
            }
            const double sample = count >= 3u ? (sum - lo - hi) / (count - 2u) : sum / count;
            period = count == 1u ? sample : period * 0.50 + sample * 0.50;
        }
        // 交替早到与等待时也可能长期没有连续样本。连续两次缺测后缓慢跟随源帧估计。
        fallback = std::isfinite(fallback) ? std::clamp(fallback, 1500.0, 80000.0) : 16666.0;
        if (period <= 0.0)
            period = fallback;
        else if (!reliable && missed_interval)
            period += 0.25 * (std::clamp(fallback, period * 0.80, period * 1.05) - period);
        missed_interval = !reliable;
        previous_ready = ready;
        measured = waited;

        const double inv_total = 1.0 / static_cast<double>(total);
        const double gen_count = static_cast<double>(total - 1u);
        const double step = limit_step(period * inv_total);
        const double reserve = std::min(2200.0, step * 0.22);
        if (!waited)
        {
            // 首图早到时最多等一拍。刚切回固定倍率仍需与上一组末帧错开。
            const double anchor = expected_last > 0.0 ? expected_last : last;
            return {std::clamp(anchor + step, ready, ready + step), step};
        }
        if (expected_last <= 0.0)
            return {ready, step};

        const double nominal = ready + reserve;
        const double gap = (nominal + gen_count * step - expected_last) * inv_total;
        const double spacing = limit_step(std::clamp(gap, step * 0.90, step * 1.10));
        const double target = expected_last + spacing;
        const double first = std::clamp(target, ready, ready + 2.0 * reserve);
        if (first == target)
            return {first, spacing};
        // 错过目标或来得过早时及时重新对齐，避免连发追赶或无界等待。
        const double correction = std::clamp((nominal - first) / gen_count, -step * 0.06, step * 0.06);
        return {first, limit_step(step + correction)};
    }

    void finish(double target, double actual, double step) noexcept
    {
        previous_end = actual;
        expected_last = std::clamp(target, actual - 0.20 * step, actual + 0.10 * step);
    }
};
} // namespace xefg_native
