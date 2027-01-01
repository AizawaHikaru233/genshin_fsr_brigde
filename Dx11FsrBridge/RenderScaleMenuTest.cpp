// RenderScaleMenuTest.cpp — RenderScaleMenuLogic.h 纯逻辑单测（2027-01-01，Issue #52）。
// 仅 include RenderScaleMenuLogic.h 与标准 C++ 头，零 Win32 / D3D / Detours 依赖。

#include "RenderScaleMenuLogic.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <limits>
#include <vector>

using namespace render_scale_menu_logic;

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

std::int32_t text_len(const wchar_t *text)
{
    return static_cast<std::int32_t>(std::wcslen(text));
}

// 1. Issue #52 精确复现：9 个克隆倒计时对象 1.2→1.1→1.0→0.9→0.8→0.7→0.6→0.5。
// 主路径与兜底路径下全程不得产生 selection_changed；命中 0.7 后 0.6 与 15s 内重放的
// 1.1..0.8 必须全部被 timer_taint 抑制（replace_label=false, suppressed_as_timer=true）。
void test_issue52_clone_countdown_repro()
{
    struct CloneTick
    {
        const wchar_t *text;
        std::uint64_t step_ms;
    };
    const CloneTick ticks[] = {
        { L"1.2", 0 },
        { L"1.1", 100 },
        { L"1.0", 100 },
        { L"0.9", 100 },
        { L"0.8", 100 },
        { L"0.7", 100 },
        { L"0.6", 195 },
        { L"0.5", 100 },
    };

    for (int mode = 0; mode < 2; ++mode)
    {
        const bool apply_active = (mode == 0);
        SelectionState st {};
        std::uint64_t now = 1000;
        bool tainted_at_07 = false;
        std::uint64_t taint_time = 0;
        constexpr std::uintptr_t kBaseObject = 0x100000;

        for (const CloneTick &tick : ticks)
        {
            now += tick.step_ms;
            const std::int32_t len = text_len(tick.text);
            const std::int32_t idx = native_label_to_index(tick.text, len);
            const bool is_07 = (std::wcscmp(tick.text, L"0.7") == 0);
            for (std::uintptr_t i = 0; i < 9; ++i)
            {
                const std::uintptr_t obj = kBaseObject + i * 0x100;
                if (idx < 0)
                {
                    CHECK(is_short_decimal_timer_text(tick.text, len));
                    st.note_non_scale_text(obj, now, true);
                }
                else
                {
                    const TextObservationResult r = st.observe_scale_label(obj, idx, now, apply_active);
                    CHECK(!r.selection_changed);
                    CHECK_EQ(r.new_index, -1);
                    if (tainted_at_07)
                    {
                        CHECK(!r.replace_label);
                        CHECK(r.suppressed_as_timer);
                    }
                    else
                    {
                        CHECK(r.replace_label);
                        CHECK(!r.suppressed_as_timer);
                    }
                }
            }
            if (is_07)
            {
                tainted_at_07 = true;
                taint_time = now;
            }
        }
        CHECK(tainted_at_07);
        // 命中 0.7 / 0.5 时 note_non_scale_text 已把全部 9 个对象移出 tracked 并打 taint。
        CHECK_EQ(st.tracked_count(), static_cast<std::size_t>(0));
        CHECK_EQ(st.taint_count(), static_cast<std::size_t>(9));

        // 15s 内再次重放 1.1..0.8：全部被 taint 抑制。
        const std::int32_t replay[] = { 4, 3, 2, 1 };
        for (std::uintptr_t i = 0; i < 9; ++i)
        {
            const std::uintptr_t obj = kBaseObject + i * 0x100;
            for (const std::int32_t idx : replay)
            {
                const TextObservationResult r =
                    st.observe_scale_label(obj, idx, taint_time + 1000, apply_active);
                CHECK(!r.replace_label);
                CHECK(r.suppressed_as_timer);
                CHECK(!r.selection_changed);
                CHECK_EQ(r.new_index, -1);
            }
        }
    }
}

// 2. >1.5s 起始倒计时（1.8→1.7→1.6→1.5→…→0.6）：进入原生档位前已命中短小数并被 taint，
// 全部原生档位 tick 均被抑制；15s 后 taint 过期恢复。
void test_long_countdown_suppressed_and_expiry()
{
    const wchar_t *sequence[] = {
        L"1.8", L"1.7", L"1.6", L"1.5", L"1.4", L"1.3",
        L"1.2", L"1.1", L"1.0", L"0.9", L"0.8", L"0.7", L"0.6",
    };
    for (int mode = 0; mode < 2; ++mode)
    {
        const bool apply_active = (mode == 0);
        SelectionState st {};
        constexpr std::uintptr_t kObj = 0x200000;
        std::uint64_t now = 1000;
        std::uint64_t last_taint_time = 0;

        for (const wchar_t *text : sequence)
        {
            const std::int32_t len = text_len(text);
            const std::int32_t idx = native_label_to_index(text, len);
            if (idx < 0)
            {
                CHECK(is_short_decimal_timer_text(text, len));
                st.note_non_scale_text(kObj, now, true);
                last_taint_time = now;
                // 刷新 taint 时间戳：0.7 出现时再次 note_non_scale_text 应续期。
            }
            else
            {
                const TextObservationResult r = st.observe_scale_label(kObj, idx, now, apply_active);
                CHECK(!r.replace_label);
                CHECK(r.suppressed_as_timer);
                CHECK(!r.selection_changed);
                CHECK_EQ(r.new_index, -1);
            }
            now += 100;
        }
        CHECK_EQ(st.tracked_count(), static_cast<std::size_t>(0));
        CHECK_EQ(st.taint_count(), static_cast<std::size_t>(1));

        // 边界：距最后 taint 14999ms 仍被抑制，15000ms 整过期恢复标签替换。
        CHECK(st.is_timer_tainted(kObj, last_taint_time + k_timer_taint_ttl_ms - 1));
        CHECK(!st.is_timer_tainted(kObj, last_taint_time + k_timer_taint_ttl_ms));
        const TextObservationResult still_tainted =
            st.observe_scale_label(kObj, 5, last_taint_time + k_timer_taint_ttl_ms - 1, apply_active);
        CHECK(still_tainted.suppressed_as_timer);
        CHECK(!still_tainted.replace_label);
        const TextObservationResult recovered =
            st.observe_scale_label(kObj, 5, last_taint_time + k_timer_taint_ttl_ms, apply_active);
        CHECK(!recovered.suppressed_as_timer);
        CHECK(recovered.replace_label);
        CHECK(!recovered.selection_changed);
    }
}

// 3. native_scale_to_index：全 9 档精确命中、±容差边界、非法值。
void test_native_scale_to_index()
{
    CHECK_EQ(k_native_scales.size(), static_cast<std::size_t>(9));
    for (std::size_t i = 0; i < k_native_scales.size(); ++i)
    {
        const std::int32_t expected = static_cast<std::int32_t>(i);
        CHECK_EQ(native_scale_to_index(k_native_scales[i]), expected);
        const float inside_hi = k_native_scales[i] + 0.00005f;
        const float inside_lo = k_native_scales[i] - 0.00005f;
        CHECK(std::fabs(inside_hi - k_native_scales[i]) <= k_native_scale_tolerance);
        CHECK(std::fabs(inside_lo - k_native_scales[i]) <= k_native_scale_tolerance);
        CHECK_EQ(native_scale_to_index(inside_hi), expected);
        CHECK_EQ(native_scale_to_index(inside_lo), expected);
        // 容差外侧（0.0002 > 0.0001 且远小于相邻档位间距 0.1）必须拒绝。
        CHECK_EQ(native_scale_to_index(k_native_scales[i] + 0.0002f), -1);
        CHECK_EQ(native_scale_to_index(k_native_scales[i] - 0.0002f), -1);
    }

    CHECK_EQ(native_scale_to_index(0.0f), -1);
    CHECK_EQ(native_scale_to_index(0.5f), -1);
    CHECK_EQ(native_scale_to_index(0.7f), -1);
    CHECK_EQ(native_scale_to_index(0.75f), -1);
    CHECK_EQ(native_scale_to_index(2.0f), -1);
    CHECK_EQ(native_scale_to_index(-0.6f), -1);
    CHECK_EQ(native_scale_to_index(std::numeric_limits<float>::quiet_NaN()), -1);
    CHECK_EQ(native_scale_to_index(std::numeric_limits<float>::infinity()), -1);
    CHECK_EQ(native_scale_to_index(-std::numeric_limits<float>::infinity()), -1);
}

// 4. native_label_to_index 与 is_short_decimal_timer_text 精确边界。
void test_label_lookup_and_short_decimal_timer()
{
    for (std::size_t i = 0; i < k_native_labels.size(); ++i)
    {
        const std::int32_t len = text_len(k_native_labels[i]);
        CHECK_EQ(len, 3);
        CHECK_EQ(native_label_to_index(k_native_labels[i], len), static_cast<std::int32_t>(i));
    }
    CHECK_EQ(native_label_to_index(L"0.7", 3), -1);
    CHECK_EQ(native_label_to_index(L"1.6", 3), -1);
    CHECK_EQ(native_label_to_index(L"0.6", 2), -1);
    CHECK_EQ(native_label_to_index(L"0.60", 4), -1);
    CHECK_EQ(native_label_to_index(L"FSR 2", 5), -1);
    CHECK_EQ(native_label_to_index(L"", 0), -1);
    CHECK_EQ(native_label_to_index(nullptr, 0), -1);

    const wchar_t *timer_true[] = {
        L"0.0", L"0.5", L"0.7", L"1.6", L"1.8", L"12.3", L"99.9"
    };
    for (const wchar_t *text : timer_true)
    {
        const std::int32_t len = text_len(text);
        CHECK(is_short_decimal_timer_text(text, len));
    }

    for (const wchar_t *label : k_native_labels)
        CHECK(!is_short_decimal_timer_text(label, text_len(label)));

    const wchar_t *timer_false[] = {
        L"-0.5", L"1.25", L"", L"FSR 2", L"Low", L"60", L"1920x1080",
        L" 0.5", L"0. 5", L"0.50", L"1.2.", L"0.6"
    };
    for (const wchar_t *text : timer_false)
    {
        const std::int32_t len = text_len(text);
        CHECK(!is_short_decimal_timer_text(text, len));
    }
    CHECK(!is_short_decimal_timer_text(nullptr, 3));
    CHECK(!is_short_decimal_timer_text(L"0.5", 0));
}

// 5. apply_native_scale_selection 与正常 9 档切换 / 兜底武装窗口。
void test_apply_native_scale_selection_and_fallback_arming()
{
    {
        const NativeScaleSelectionResult r = apply_native_scale_selection(5, 0.6f, true);
        CHECK(r.changed);
        CHECK_EQ(r.new_index, 0);
        CHECK(r.should_write_cache);
    }
    {
        const NativeScaleSelectionResult r = apply_native_scale_selection(3, 1.0f, true);
        CHECK(!r.changed);
        CHECK_EQ(r.new_index, 3);
        CHECK(!r.should_write_cache);
    }
    {
        const NativeScaleSelectionResult r = apply_native_scale_selection(3, 1.0f + 0.00005f, true);
        CHECK(!r.changed);
        CHECK_EQ(r.new_index, 3);
        CHECK(!r.should_write_cache);
    }
    {
        const NativeScaleSelectionResult r = apply_native_scale_selection(-1, 1.2f, true);
        CHECK(r.changed);
        CHECK_EQ(r.new_index, 5);
        CHECK(r.should_write_cache);
    }
    {
        // 未映射档位（0.75/0.7/NaN/Inf）必须原样透传，不改档、不写盘。
        const float unmapped[] = {
            0.75f, 0.7f, 0.5f,
            std::numeric_limits<float>::quiet_NaN(),
            std::numeric_limits<float>::infinity()
        };
        for (const float scale : unmapped)
        {
            const NativeScaleSelectionResult r = apply_native_scale_selection(5, scale, true);
            CHECK(!r.changed);
            CHECK_EQ(r.new_index, 5);
            CHECK(!r.should_write_cache);
        }
    }
    {
        // layer 为空时一律透传。
        const NativeScaleSelectionResult r = apply_native_scale_selection(5, 0.6f, false);
        CHECK(!r.changed);
        CHECK_EQ(r.new_index, 5);
        CHECK(!r.should_write_cache);
        const NativeScaleSelectionResult r2 = apply_native_scale_selection(3, 1.0f, false);
        CHECK(!r2.changed);
        CHECK_EQ(r2.new_index, 3);
        CHECK(!r2.should_write_cache);
    }

    // 兜底模式：9 个不同对象枚举 "0.6".."1.5" 不触发 selection_changed，但武装 15s 窗口。
    SelectionState st {};
    constexpr std::uintptr_t kBaseObj = 0x300000;
    const std::uint64_t t_enum = 1000;
    for (std::uintptr_t i = 0; i < 9; ++i)
    {
        const std::int32_t idx = static_cast<std::int32_t>(i);
        const TextObservationResult r =
            st.observe_scale_label(kBaseObj + i * 0x100, idx, t_enum, false);
        CHECK(r.replace_label);
        CHECK(!r.selection_changed);
        CHECK_EQ(r.new_index, -1);
        CHECK(!r.suppressed_as_timer);
    }
    CHECK_EQ(st.tracked_count(), static_cast<std::size_t>(9));

    // 标题对象（对象 5 此时持 "1.2" = 下标 5）在武装窗口内切换：1.2->0.6（0）->1.2（5）。
    const std::uintptr_t title_obj = kBaseObj + 5 * 0x100;
    {
        const TextObservationResult r0 = st.observe_scale_label(title_obj, 0, 1200, false);
        CHECK(r0.selection_changed);
        CHECK_EQ(r0.new_index, 0);
        CHECK(r0.replace_label);
    }
    {
        const TextObservationResult r5 = st.observe_scale_label(title_obj, 5, 1400, false);
        CHECK(r5.selection_changed);
        CHECK_EQ(r5.new_index, 5);
        CHECK(r5.replace_label);
    }
    // 1400 时其他 8 个对象 last_seen=1000（仍在 2000ms 枚举窗口内）会把武装窗口刷新至
    // 1400+15000=16400。到 16400 恰好仍在窗口内（<=），16401 过期后孤立跳变必须被拒。
    {
        const TextObservationResult boundary = st.observe_scale_label(title_obj, 0, 16400, false);
        CHECK(boundary.selection_changed);
        CHECK_EQ(boundary.new_index, 0);
    }
    {
        const TextObservationResult expired = st.observe_scale_label(title_obj, 5, 16401, false);
        CHECK(!expired.selection_changed);
        CHECK_EQ(expired.new_index, -1);
        CHECK(expired.replace_label);
    }

    // 未武装时的孤立跳变必须被拒（单对象连续变化不触发）。
    {
        SelectionState isolated {};
        constexpr std::uintptr_t kObj = 0x350000;
        const TextObservationResult a = isolated.observe_scale_label(kObj, 5, 100, false);
        CHECK(!a.selection_changed);
        const TextObservationResult b = isolated.observe_scale_label(kObj, 0, 200, false);
        CHECK(!b.selection_changed);
        CHECK_EQ(b.new_index, -1);
        const TextObservationResult c = isolated.observe_scale_label(kObj, 5, 300, false);
        CHECK(!c.selection_changed);
        CHECK_EQ(c.new_index, -1);
    }

    // 主路径（apply_hook_active == true）：不跟踪、不武装、任何文本变化恒不触发选档。
    {
        SelectionState main_state {};
        for (std::uintptr_t i = 0; i < 9; ++i)
        {
            const TextObservationResult r = main_state.observe_scale_label(
                kBaseObj + i * 0x100, static_cast<std::int32_t>(i), 1000, true);
            CHECK(r.replace_label);
            CHECK(!r.selection_changed);
            CHECK_EQ(r.new_index, -1);
        }
        CHECK_EQ(main_state.tracked_count(), static_cast<std::size_t>(0));
        const TextObservationResult change =
            main_state.observe_scale_label(kBaseObj, 8, 1100, true);
        CHECK(!change.selection_changed);
        CHECK_EQ(change.new_index, -1);
        CHECK(change.replace_label);
    }

    // 枚举窗口 2000ms 过期：分散超过 2000ms 的 5 个标签不足以武装菜单。
    {
        SelectionState slow_enum {};
        const std::uint64_t times[] = { 0, 600, 1200, 1800, 2400 };
        for (std::uintptr_t i = 0; i < 5; ++i)
        {
            (void)slow_enum.observe_scale_label(
                0x360000 + i * 0x10, static_cast<std::int32_t>(i), times[i], false);
        }
        // 2400 时仅 600/1200/1800/2400 四个活跃去重标签 < 5，未武装。
        const TextObservationResult r =
            slow_enum.observe_scale_label(0x360040, 8, 2400, false);
        CHECK(!r.selection_changed);

        // 恰好 2000ms 间隔（0, 500, 1000, 1500, 2000）在 2000 时 5 个均活跃（<=2000）应武装。
        SelectionState edge_enum {};
        const std::uint64_t edge_times[] = { 0, 500, 1000, 1500, 2000 };
        for (std::uintptr_t i = 0; i < 5; ++i)
        {
            (void)edge_enum.observe_scale_label(
                0x370000 + i * 0x10, static_cast<std::int32_t>(i), edge_times[i], false);
        }
        const TextObservationResult r_tracked =
            edge_enum.observe_scale_label(0x370000, 8, 2100, false);
        CHECK(r_tracked.selection_changed);
        CHECK_EQ(r_tracked.new_index, 8);
    }
}

// 6. 对象池安全：256 上限、满时先清过期再淘汰最旧、30s TTL 地址复用、taint 15s 过期。
void test_object_pool_bounds_ttl_and_taint_pool()
{
    // 6a. 超过 256 个对象不溢出，满且无过期时淘汰 last_seen_ms 最旧的槽位。
    {
        SelectionState st {};
        for (std::uintptr_t i = 0; i < k_max_tracked_objects; ++i)
        {
            const std::uintptr_t obj = 0x400000 + i * 0x10;
            const std::int32_t idx = static_cast<std::int32_t>(i % 9);
            (void)st.observe_scale_label(obj, idx, 1000 + i, false);
        }
        CHECK_EQ(st.tracked_count(), k_max_tracked_objects);
        // 此时前 9 个不同标签在 1004ms 时已武装菜单窗口（1004+15000=16004）。
        const std::uintptr_t extra_obj = 0x400000 + k_max_tracked_objects * 0x10;
        (void)st.observe_scale_label(extra_obj, 3, 2000, false);
        CHECK_EQ(st.tracked_count(), k_max_tracked_objects);

        // 次旧对象（0x400010，last_seen=1001）仍在表内：武装窗口内变档应触发选档。
        const TextObservationResult kept =
            st.observe_scale_label(0x400010, 0, 2001, false);
        CHECK(kept.selection_changed);
        CHECK_EQ(kept.new_index, 0);
        // 最旧对象（0x400000，last_seen=1000）已被淘汰：同地址按新对象插入，不触发选档。
        const TextObservationResult evicted =
            st.observe_scale_label(0x400000, 0, 2002, false);
        CHECK(!evicted.selection_changed);
        CHECK_EQ(evicted.new_index, -1);
        CHECK_EQ(st.tracked_count(), k_max_tracked_objects);
    }

    // 6b. 满时先清过期槽位再插入，不必淘汰仍有效的最旧项（实际全部过期，仅剩新项）。
    {
        SelectionState st {};
        for (std::uintptr_t i = 0; i < k_max_tracked_objects; ++i)
            (void)st.observe_scale_label(0x410000 + i * 0x10, static_cast<std::int32_t>(i % 9), 1000, false);
        CHECK_EQ(st.tracked_count(), k_max_tracked_objects);
        const std::uint64_t later = 1000 + k_object_ttl_ms + 1;
        (void)st.observe_scale_label(0x420000, 3, later, false);
        CHECK_EQ(st.tracked_count(), static_cast<std::size_t>(1));
        // 旧对象地址在过期清理后重新观测，只算新插入，不误触发。
        const TextObservationResult reuse =
            st.observe_scale_label(0x410000, 5, later + 1, false);
        CHECK(!reuse.selection_changed);
        CHECK_EQ(reuse.new_index, -1);
        CHECK_EQ(st.tracked_count(), static_cast<std::size_t>(2));
    }

    // 6c. 30s TTL：过期后同地址复用即使菜单重新武装也不误触发；未过期对象正常触发。
    {
        SelectionState st {};
        const std::uintptr_t victim = 0x4300FF;
        // t=1000 枚举 5 个不同标签武装菜单，并跟踪 victim（idx 5）。
        for (std::uintptr_t i = 0; i < 5; ++i)
            (void)st.observe_scale_label(0x430000 + i * 0x10, static_cast<std::int32_t>(i), 1000, false);
        (void)st.observe_scale_label(victim, 5, 1000, false);

        // 跨过 30s TTL 后，于 t=32000 重新枚举另 5 个新对象武装窗口（至 47000）。
        const std::uint64_t t_later = 1000 + k_object_ttl_ms + 1000;
        for (std::uintptr_t i = 0; i < 5; ++i)
        {
            const TextObservationResult r = st.observe_scale_label(
                0x431000 + i * 0x10, static_cast<std::int32_t>(i), t_later, false);
            CHECK(!r.selection_changed);
        }
        // victim 已过期 (>30s)：按不存在处理，即便菜单已武装也不触发选档。
        const TextObservationResult reused =
            st.observe_scale_label(victim, 0, t_later + 100, false);
        CHECK(!reused.selection_changed);
        CHECK_EQ(reused.new_index, -1);
        CHECK(reused.replace_label);
        // 未过期的菜单对象在武装窗口内变档仍触发（对照）。
        const TextObservationResult fresh_change =
            st.observe_scale_label(0x431000, 8, t_later + 101, false);
        CHECK(fresh_change.selection_changed);
        CHECK_EQ(fresh_change.new_index, 8);
    }

    // 6d. 短小数对象移除 tracked 并打 taint；非短小数非档位文本只移除 tracked 不 taint。
    {
        SelectionState st {};
        constexpr std::uintptr_t kObj = 0x440000;
        (void)st.observe_scale_label(kObj, 3, 1000, false);
        CHECK_EQ(st.tracked_count(), static_cast<std::size_t>(1));
        st.note_non_scale_text(kObj, 1100, false);
        CHECK_EQ(st.tracked_count(), static_cast<std::size_t>(0));
        CHECK_EQ(st.taint_count(), static_cast<std::size_t>(0));
        CHECK(!st.is_timer_tainted(kObj, 1100));
        const TextObservationResult after_plain =
            st.observe_scale_label(kObj, 4, 1200, false);
        CHECK(!after_plain.selection_changed);
        CHECK(after_plain.replace_label);

        st.note_non_scale_text(kObj, 1300, true);
        CHECK_EQ(st.tracked_count(), static_cast<std::size_t>(0));
        CHECK_EQ(st.taint_count(), static_cast<std::size_t>(1));
        CHECK(st.is_timer_tainted(kObj, 1300));
        const TextObservationResult suppressed =
            st.observe_scale_label(kObj, 3, 1400, false);
        CHECK(suppressed.suppressed_as_timer);
        CHECK(!suppressed.replace_label);
        CHECK(!suppressed.selection_changed);
    }

    // 6e. timer_taint 池满：先清过期再淘汰最旧；15s 过期边界。
    {
        SelectionState st {};
        for (std::uintptr_t i = 0; i < k_max_tracked_objects; ++i)
            st.note_non_scale_text(0x450000 + i * 0x10, 1000, true);
        CHECK_EQ(st.taint_count(), k_max_tracked_objects);
        const std::uintptr_t oldest = 0x450000;
        const std::uintptr_t second = 0x450010;
        CHECK(st.is_timer_tainted(oldest, 1000 + k_timer_taint_ttl_ms - 1));
        CHECK(!st.is_timer_tainted(oldest, 1000 + k_timer_taint_ttl_ms));
        // 未过期时新增第 257 个 taint：淘汰最旧槽位（oldest），总数保持 256。
        const std::uintptr_t extra = 0x450000 + k_max_tracked_objects * 0x10;
        st.note_non_scale_text(extra, 2000, true);
        CHECK_EQ(st.taint_count(), k_max_tracked_objects);
        CHECK(!st.is_timer_tainted(oldest, 2000));
        CHECK(st.is_timer_tainted(second, 2000));
        CHECK(st.is_timer_tainted(extra, 2000));
        // 全部过期后新增：先清过期，池缩到只剩新项。
        const std::uint64_t after_ttl = 2000 + k_timer_taint_ttl_ms;
        const std::uintptr_t newest = 0x460000;
        st.note_non_scale_text(newest, after_ttl, true);
        CHECK_EQ(st.taint_count(), static_cast<std::size_t>(1));
        CHECK(st.is_timer_tainted(newest, after_ttl));
        CHECK(!st.is_timer_tainted(second, after_ttl));
        // 刷新已有 taint：记录/刷新 (object, now_ms) 续期 15s。
        st.note_non_scale_text(newest, after_ttl + 10000, true);
        CHECK(st.is_timer_tainted(newest, after_ttl + 10000 + k_timer_taint_ttl_ms - 1));
        CHECK(!st.is_timer_tainted(newest, after_ttl + 10000 + k_timer_taint_ttl_ms));
    }
}

// 7. match_apply_render_scale_body 全量正反例。
struct SyntheticApply
{
    std::size_t cmp_off = 0x4E;
    std::size_t movss_off = 0x63;
    std::size_t xorps_off = 0x6B;
    std::size_t scale_offset = 0x88;
    std::size_t fn_size = 0x180;
    int cmp_form = 0;   // 0: 81 /7, 1: 41 81 /7, 2: 3D
    int jge_form = 0;   // 0: 0F 8D, 1: 90x6, 2: 7D, 3: 90x2, 4: 非法 74
    bool include_xorps = true;
    bool include_movss = true;
    bool include_call = true;
    bool custom_movss = false;
    std::vector<std::uint8_t> movss_bytes;
    std::vector<std::uint8_t> xorps_bytes {
        0x0F, 0x57, 0xC0, 0x0F, 0x11, 0x44, 0x24, 0x20
    };
};

void put_bytes(std::vector<std::uint8_t> &buf, std::size_t offset,
               const std::uint8_t *src, std::size_t len)
{
    if (offset + len <= buf.size())
        std::memcpy(buf.data() + offset, src, len);
}

std::vector<std::uint8_t> build_synthetic_apply(const SyntheticApply &opt,
                                                std::uint32_t fn_rva = 0xEC54130,
                                                std::uint32_t update_rva = 0xEC53A20)
{
    std::vector<std::uint8_t> buf(opt.fn_size, 0xCC);
    // 真实 0xEC54130 / GetNativeRenderScale 序言 13 字节：
    // push rsi; push rdi; push rbp; push rbx; sub rsp,0x48; movaps [rsp+0x30],xmm6
    const std::uint8_t prologue[13] = {
        0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x48, 0x0F, 0x29, 0x74, 0x24, 0x30
    };
    if (buf.size() >= sizeof(prologue))
        put_bytes(buf, 0, prologue, sizeof(prologue));

    std::uint8_t cmp_buf[8] {};
    std::size_t cmp_len = 0;
    if (opt.cmp_form == 0)
    {
        const std::uint8_t b[6] = { 0x81, 0xFD, 0x01, 0x40, 0x38, 0x00 };
        std::memcpy(cmp_buf, b, sizeof(b));
        cmp_len = sizeof(b);
    }
    else if (opt.cmp_form == 1)
    {
        const std::uint8_t b[7] = { 0x41, 0x81, 0xF8, 0x01, 0x40, 0x38, 0x00 };
        std::memcpy(cmp_buf, b, sizeof(b));
        cmp_len = sizeof(b);
    }
    else
    {
        const std::uint8_t b[5] = { 0x3D, 0x01, 0x40, 0x38, 0x00 };
        std::memcpy(cmp_buf, b, sizeof(b));
        cmp_len = sizeof(b);
    }
    put_bytes(buf, opt.cmp_off, cmp_buf, cmp_len);

    std::uint8_t jge_buf[6] {};
    std::size_t jge_len = 0;
    if (opt.jge_form == 0)
    {
        const std::uint8_t b[6] = { 0x0F, 0x8D, 0x10, 0x00, 0x00, 0x00 };
        std::memcpy(jge_buf, b, sizeof(b));
        jge_len = sizeof(b);
    }
    else if (opt.jge_form == 1)
    {
        const std::uint8_t b[6] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
        std::memcpy(jge_buf, b, sizeof(b));
        jge_len = sizeof(b);
    }
    else if (opt.jge_form == 2)
    {
        const std::uint8_t b[2] = { 0x7D, 0x10 };
        std::memcpy(jge_buf, b, sizeof(b));
        jge_len = sizeof(b);
    }
    else if (opt.jge_form == 3)
    {
        const std::uint8_t b[2] = { 0x90, 0x90 };
        std::memcpy(jge_buf, b, sizeof(b));
        jge_len = sizeof(b);
    }
    else
    {
        // 非法 74（je rel8）
        const std::uint8_t b[2] = { 0x74, 0x10 };
        std::memcpy(jge_buf, b, sizeof(b));
        jge_len = sizeof(b);
    }
    put_bytes(buf, opt.cmp_off + cmp_len, jge_buf, jge_len);

    if (opt.include_movss)
    {
        if (opt.custom_movss)
        {
            put_bytes(buf, opt.movss_off, opt.movss_bytes.data(), opt.movss_bytes.size());
        }
        else
        {
            std::uint8_t movss[8] = { 0xF3, 0x0F, 0x11, 0xB6, 0, 0, 0, 0 };
            const auto disp = static_cast<std::uint32_t>(opt.scale_offset);
            std::memcpy(movss + 4, &disp, 4);
            put_bytes(buf, opt.movss_off, movss, sizeof(movss));
        }
    }
    if (opt.include_xorps)
        put_bytes(buf, opt.xorps_off, opt.xorps_bytes.data(), opt.xorps_bytes.size());

    if (opt.include_call && opt.fn_size >= 0xA3)
    {
        const std::size_t call_off = 0x9E;
        const std::int64_t rel = static_cast<std::int64_t>(update_rva) -
                                 (static_cast<std::int64_t>(fn_rva) +
                                  static_cast<std::int64_t>(call_off) + 5);
        const auto rel32 = static_cast<std::int32_t>(rel);
        std::uint8_t call[5] = { 0xE8, 0, 0, 0, 0 };
        std::memcpy(call + 1, &rel32, 4);
        put_bytes(buf, call_off, call, sizeof(call));
    }
    return buf;
}

void test_match_apply_render_scale_body()
{
    // 7a. 正例：四种 jge/NOP 形态 + 三种 cmp 编码（真实 0xEC54130 构造）。
    for (int jge_form = 0; jge_form < 4; ++jge_form)
    {
        SyntheticApply opt {};
        opt.jge_form = jge_form;
        const std::vector<std::uint8_t> buf = build_synthetic_apply(opt);
        CHECK(match_apply_render_scale_body(buf.data(), buf.size(), 0x88, 13));
        CHECK(match_apply_render_scale_body(buf.data(), buf.size(), 0x88, 12));
        CHECK(match_apply_render_scale_body(buf.data(), buf.size(), 0x88, 24));
        CHECK(has_direct_call_to_rva(buf.data(), buf.size(), 0xEC54130, 0xEC53A20));
    }
    for (int cmp_form = 0; cmp_form < 3; ++cmp_form)
    {
        SyntheticApply opt {};
        opt.cmp_form = cmp_form;
        // cmp_form 1 长 7 字节，jge 紧随其后仍不与 movss(0x63) 重叠。
        const std::vector<std::uint8_t> buf = build_synthetic_apply(opt);
        CHECK(match_apply_render_scale_body(buf.data(), buf.size(), 0x88, 13));
    }

    // 7b. 正例：不同 base/XMM 寄存器编码（mod=2 + REX.R/XMM15；mod=2 + REX.B/r13；
    // mod=1 + disp8=0x40）。
    {
        SyntheticApply opt {};
        opt.movss_off = 0x60;
        opt.xorps_off = 0x6B;
        opt.custom_movss = true;
        // F3 44 0F 11 BE 88 00 00 00: movss [rsi+0x88], xmm15
        opt.movss_bytes = { 0xF3, 0x44, 0x0F, 0x11, 0xBE, 0x88, 0x00, 0x00, 0x00 };
        const std::vector<std::uint8_t> buf = build_synthetic_apply(opt);
        CHECK(match_apply_render_scale_body(buf.data(), buf.size(), 0x88, 13));
    }
    {
        SyntheticApply opt {};
        opt.movss_off = 0x60;
        opt.xorps_off = 0x6B;
        opt.custom_movss = true;
        // F3 45 0F 11 BD 88 00 00 00: movss [r13+0x88], xmm15（REX.B=1 豁免 rm==5）
        opt.movss_bytes = { 0xF3, 0x45, 0x0F, 0x11, 0xBD, 0x88, 0x00, 0x00, 0x00 };
        const std::vector<std::uint8_t> buf = build_synthetic_apply(opt);
        CHECK(match_apply_render_scale_body(buf.data(), buf.size(), 0x88, 13));
    }
    {
        SyntheticApply opt {};
        opt.scale_offset = 0x40;
        opt.movss_off = 0x60;
        opt.xorps_off = 0x6B;
        opt.custom_movss = true;
        // F3 41 0F 11 40 40: movss [r8+0x40], xmm0（mod=1 disp8）
        opt.movss_bytes = { 0xF3, 0x41, 0x0F, 0x11, 0x40, 0x40 };
        const std::vector<std::uint8_t> buf = build_synthetic_apply(opt);
        CHECK(match_apply_render_scale_body(buf.data(), buf.size(), 0x40, 13));
        CHECK(!match_apply_render_scale_body(buf.data(), buf.size(), 0x88, 13));
    }

    // 7c. cmp_off 半开区间边界：0xFF 在窗口内接受，0x100 必须拒绝。
    {
        SyntheticApply opt {};
        opt.fn_size = 0x200;
        opt.cmp_off = 0xFF;
        opt.xorps_off = 0x120;
        const std::vector<std::uint8_t> buf = build_synthetic_apply(opt);
        CHECK(match_apply_render_scale_body(buf.data(), buf.size(), 0x88, 13));

        opt.cmp_off = 0x100;
        const std::vector<std::uint8_t> buf_edge = build_synthetic_apply(opt);
        CHECK(!match_apply_render_scale_body(buf_edge.data(), buf_edge.size(), 0x88, 13));
    }

    // 7d. 反例：prologue_len 越界、cmp_off 落在 prologue 之前、非法 74、错偏移、缺 xorps/movss。
    {
        SyntheticApply opt {};
        const std::vector<std::uint8_t> buf = build_synthetic_apply(opt);
        CHECK(!match_apply_render_scale_body(nullptr, buf.size(), 0x88, 13));
        CHECK(!match_apply_render_scale_body(buf.data(), 31, 0x88, 13));
        CHECK(!match_apply_render_scale_body(buf.data(), buf.size(), 0x88, 0));
        CHECK(!match_apply_render_scale_body(buf.data(), buf.size(), 0x88, 11));
        CHECK(!match_apply_render_scale_body(buf.data(), buf.size(), 0x88, 25));
        CHECK(!match_apply_render_scale_body(buf.data(), buf.size(), 0x1C, 13));
        CHECK(!match_apply_render_scale_body(buf.data(), buf.size(), 0x404, 13));
        CHECK(!match_apply_render_scale_body(buf.data(), buf.size(), 0x8A, 13));
        CHECK(!match_apply_render_scale_body(buf.data(), buf.size(), 0x84, 13));
        CHECK(!match_apply_render_scale_body(buf.data(), buf.size(), 0x8C, 13));
        // 范围合法但无特征的缓冲区（fn_size >= 32、prologue_len ∈ [12,24]）必须拒绝。
        std::vector<std::uint8_t> zeros(48, 0x90);
        CHECK(!match_apply_render_scale_body(zeros.data(), zeros.size(), 0x88, 24));
    }
    {
        // cmp_off < prologue_len：cmp 放在 0x10，prologue_len=20 时必须拒绝，=13 时接受。
        SyntheticApply opt {};
        opt.cmp_off = 0x10;
        opt.movss_off = 0x48;
        opt.xorps_off = 0x30;
        const std::vector<std::uint8_t> buf = build_synthetic_apply(opt);
        CHECK(match_apply_render_scale_body(buf.data(), buf.size(), 0x88, 13));
        CHECK(!match_apply_render_scale_body(buf.data(), buf.size(), 0x88, 20));
    }
    {
        SyntheticApply opt {};
        opt.jge_form = 4; // 非法 74
        const std::vector<std::uint8_t> buf = build_synthetic_apply(opt);
        CHECK(!match_apply_render_scale_body(buf.data(), buf.size(), 0x88, 13));
    }
    {
        SyntheticApply opt {};
        opt.include_xorps = false;
        const std::vector<std::uint8_t> buf = build_synthetic_apply(opt);
        CHECK(!match_apply_render_scale_body(buf.data(), buf.size(), 0x88, 13));
    }
    {
        SyntheticApply opt {};
        // 错寄存器 / 缺 movups：0F 57 C1 0F 11
        opt.xorps_bytes = { 0x0F, 0x57, 0xC1, 0x0F, 0x11, 0x44, 0x24, 0x20 };
        const std::vector<std::uint8_t> buf = build_synthetic_apply(opt);
        CHECK(!match_apply_render_scale_body(buf.data(), buf.size(), 0x88, 13));
        opt.xorps_bytes = { 0x0F, 0x57, 0xC0, 0x0F, 0x10, 0x44, 0x24, 0x20 };
        const std::vector<std::uint8_t> buf2 = build_synthetic_apply(opt);
        CHECK(!match_apply_render_scale_body(buf2.data(), buf2.size(), 0x88, 13));
    }
    {
        SyntheticApply opt {};
        opt.include_movss = false;
        const std::vector<std::uint8_t> buf = build_synthetic_apply(opt);
        CHECK(!match_apply_render_scale_body(buf.data(), buf.size(), 0x88, 13));
    }
    {
        // 错误 cmp 立即数（末字节 0x00 -> 0x01）。
        SyntheticApply opt {};
        std::vector<std::uint8_t> buf = build_synthetic_apply(opt);
        buf[opt.cmp_off + 5] = 0x01;
        CHECK(!match_apply_render_scale_body(buf.data(), buf.size(), 0x88, 13));
    }
    {
        // 非法 movss 寻址：rm==4(SIB) / rex_b==0 && rm==5(RIP 相对) / mod==0 / mod==3。
        const std::vector<std::uint8_t> sib_form = {
            0xF3, 0x0F, 0x11, 0xA4, 0x24, 0x88, 0x00, 0x00, 0x00
        };
        SyntheticApply opt {};
        opt.movss_off = 0x60;
        opt.custom_movss = true;
        opt.movss_bytes = sib_form;
        const std::vector<std::uint8_t> buf_sib = build_synthetic_apply(opt);
        CHECK(!match_apply_render_scale_body(buf_sib.data(), buf_sib.size(), 0x88, 13));

        const std::vector<std::uint8_t> rm5_form = {
            0xF3, 0x0F, 0x11, 0xAD, 0x88, 0x00, 0x00, 0x00
        };
        opt.movss_bytes = rm5_form;
        const std::vector<std::uint8_t> buf_rm5 = build_synthetic_apply(opt);
        CHECK(!match_apply_render_scale_body(buf_rm5.data(), buf_rm5.size(), 0x88, 13));

        opt.movss_bytes = { 0xF3, 0x0F, 0x11, 0x06 };
        const std::vector<std::uint8_t> buf_mod0 = build_synthetic_apply(opt);
        CHECK(!match_apply_render_scale_body(buf_mod0.data(), buf_mod0.size(), 0x88, 13));

        opt.movss_bytes = { 0xF3, 0x0F, 0x11, 0xF0 };
        const std::vector<std::uint8_t> buf_mod3 = build_synthetic_apply(opt);
        CHECK(!match_apply_render_scale_body(buf_mod3.data(), buf_mod3.size(), 0x88, 13));
    }
    {
        // xorps/movups 落在 jge 后 64 字节窗口之外：0x5A+64=0x9A，起点 0x96 的 5 字节超界。
        SyntheticApply opt {};
        opt.xorps_off = 0x96;
        const std::vector<std::uint8_t> out_of_window = build_synthetic_apply(opt);
        CHECK(!match_apply_render_scale_body(out_of_window.data(), out_of_window.size(), 0x88, 13));
        opt.xorps_off = 0x95; // 末字节 0x99 < 0x9A，恰好落在窗口边界内
        const std::vector<std::uint8_t> at_window_edge = build_synthetic_apply(opt);
        CHECK(match_apply_render_scale_body(at_window_edge.data(), at_window_edge.size(), 0x88, 13));
    }
    {
        // 截断 movss：F3 位于缓冲区末尾不足 4 字节位移，不得越界且返回 false。
        SyntheticApply opt {};
        opt.include_movss = false;
        std::vector<std::uint8_t> buf = build_synthetic_apply(opt);
        const std::size_t tail = buf.size() - 6;
        const std::uint8_t partial_movss[6] = { 0xF3, 0x0F, 0x11, 0xB6, 0x88, 0x00 };
        std::memcpy(buf.data() + tail, partial_movss, sizeof(partial_movss));
        CHECK(!match_apply_render_scale_body(buf.data(), buf.size(), 0x88, 13));
    }
    // 7e. 审核 MINOR-3：jge 指令尾部截断（fn_size 恰好截止在 jge 指令内）必须返回 false；
    // movss 提前放在 0x20 以隔离 jge 判定，避免因缺 movss 而掩盖截断路径。
    {
        SyntheticApply opt {};
        opt.movss_off = 0x20;
        opt.jge_form = 0; // 0F 8D rel32（6B），位于 cmp(0x4E..0x53) 之后 0x54..0x59
        opt.xorps_off = 0x5A;
        const std::vector<std::uint8_t> full = build_synthetic_apply(opt);
        CHECK(match_apply_render_scale_body(full.data(), 0x5F, 0x88, 13)); // 0x5A + 5B xorps 恰好完整
        CHECK(!match_apply_render_scale_body(full.data(), 0x59, 0x88, 13)); // jge 缺最后 1 字节

        opt.jge_form = 2; // 7D rel8（2B），位于 0x54..0x55
        opt.xorps_off = 0x56;
        const std::vector<std::uint8_t> full_short = build_synthetic_apply(opt);
        CHECK(match_apply_render_scale_body(full_short.data(), 0x5B, 0x88, 13)); // 0x56 + 5B xorps 恰好完整
        CHECK(!match_apply_render_scale_body(full_short.data(), 0x55, 0x88, 13)); // 7D 缺 rel8 字节
    }
}

// 8. has_direct_call_to_rva 正反例（前跳/后跳 E8）。
void test_has_direct_call_to_rva()
{
    auto write_call = [](std::vector<std::uint8_t> &buf, std::size_t offset,
                         std::uint32_t fn_rva, std::uint32_t target_rva) -> bool
    {
        if (offset + 5 > buf.size())
            return false;
        const std::int64_t rel = static_cast<std::int64_t>(target_rva) -
                                 (static_cast<std::int64_t>(fn_rva) +
                                  static_cast<std::int64_t>(offset) + 5);
        const auto rel32 = static_cast<std::int32_t>(rel);
        buf[offset] = 0xE8;
        std::memcpy(buf.data() + offset + 1, &rel32, 4);
        return true;
    };

    // 前向调用。
    {
        std::vector<std::uint8_t> buf(0x40, 0xCC);
        CHECK(write_call(buf, 0x20, 0x10000, 0x20000));
        CHECK(has_direct_call_to_rva(buf.data(), buf.size(), 0x10000, 0x20000));
        CHECK(!has_direct_call_to_rva(buf.data(), buf.size(), 0x10000, 0x20001));
        CHECK(!has_direct_call_to_rva(buf.data(), buf.size(), 0x10000, 0x1FFFF));
        // 错 fn_rva 不得误命中。
        CHECK(!has_direct_call_to_rva(buf.data(), buf.size(), 0x10010, 0x20000));
        CHECK(!has_direct_call_to_rva(buf.data(), buf.size(), 0x10004, 0x20000));
    }
    // 后向调用（负 rel32）。
    {
        std::vector<std::uint8_t> buf(0x40, 0xCC);
        CHECK(write_call(buf, 0x10, 0x20000, 0x10000));
        CHECK(has_direct_call_to_rva(buf.data(), buf.size(), 0x20000, 0x10000));
        CHECK(!has_direct_call_to_rva(buf.data(), buf.size(), 0x20000, 0x10001));
        CHECK(!has_direct_call_to_rva(buf.data(), buf.size(), 0x20010, 0x10000));
    }
    // 末尾恰好 5 字节位置可命中；不足 5 字节或空指针/短缓冲拒绝。
    {
        std::vector<std::uint8_t> buf(0x40, 0x90);
        CHECK(write_call(buf, buf.size() - 5, 0x30000, 0x40000));
        CHECK(has_direct_call_to_rva(buf.data(), buf.size(), 0x30000, 0x40000));
        CHECK(!has_direct_call_to_rva(buf.data(), buf.size() - 1, 0x30000, 0x40000));

        std::vector<std::uint8_t> no_call(0x40, 0x90);
        CHECK(!has_direct_call_to_rva(no_call.data(), no_call.size(), 0x30000, 0x40000));
        CHECK(!has_direct_call_to_rva(nullptr, 0x40, 0x30000, 0x40000));
        CHECK(!has_direct_call_to_rva(no_call.data(), 4, 0x30000, 0x40000));
    }
}

// 9. 审核 MINOR-3 增补：无效 index 与时钟回退（now_ms < last_seen_ms / now_ms < ts）安全边界。
void test_invalid_index_and_clock_rollback()
{
    // observe_scale_label 对无效 index（-1 与 9）在两种模式下均返回全 false 且不污染状态。
    {
        SelectionState st {};
        for (int mode = 0; mode < 2; ++mode)
        {
            const bool apply_active = (mode == 0);
            for (const std::int32_t bad_idx : { -1, 9 })
            {
                const TextObservationResult r =
                    st.observe_scale_label(0x480000, bad_idx, 1000, apply_active);
                CHECK(!r.replace_label);
                CHECK(!r.selection_changed);
                CHECK_EQ(r.new_index, -1);
                CHECK(!r.suppressed_as_timer);
            }
        }
        CHECK_EQ(st.tracked_count(), static_cast<std::size_t>(0));
        CHECK_EQ(st.taint_count(), static_cast<std::size_t>(0));
    }

    // 时钟回退（now_ms < ts）：is_timer_tainted 不得无符号下溢误判；observe 不误抑制。
    {
        SelectionState st {};
        constexpr std::uintptr_t kObj = 0x490000;
        st.note_non_scale_text(kObj, 5000, true);
        CHECK(st.is_timer_tainted(kObj, 5000));
        CHECK(!st.is_timer_tainted(kObj, 4999));
        const TextObservationResult r = st.observe_scale_label(kObj, 3, 4999, true);
        CHECK(r.replace_label);
        CHECK(!r.suppressed_as_timer);
        CHECK(!r.selection_changed);
    }

    // 时钟回退（now_ms < last_seen_ms）：已跟踪对象不得被无符号下溢误判过期；
    // 武装窗口内仍可按未过期对象触发兜底选档。
    {
        SelectionState st {};
        for (std::uintptr_t i = 0; i < 5; ++i)
            (void)st.observe_scale_label(0x4A0000 + i * 0x10, static_cast<std::int32_t>(i), 1000, false);
        constexpr std::uintptr_t kObj = 0x4A0FF;
        const TextObservationResult first = st.observe_scale_label(kObj, 3, 5000, false);
        CHECK(!first.selection_changed);
        const TextObservationResult rollback = st.observe_scale_label(kObj, 5, 4000, false);
        CHECK(rollback.selection_changed);
        CHECK_EQ(rollback.new_index, 5);
        CHECK(rollback.replace_label);
    }
}

} // namespace

int main()
{
    test_issue52_clone_countdown_repro();
    test_long_countdown_suppressed_and_expiry();
    test_native_scale_to_index();
    test_label_lookup_and_short_decimal_timer();
    test_apply_native_scale_selection_and_fallback_arming();
    test_object_pool_bounds_ttl_and_taint_pool();
    test_match_apply_render_scale_body();
    test_has_direct_call_to_rva();
    test_invalid_index_and_clock_rollback();
    std::printf("=== %d checks, %d failures ===\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
