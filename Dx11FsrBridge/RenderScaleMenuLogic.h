#pragma once
// RenderScaleMenuLogic.h — 渲染精度菜单纯逻辑与字节码语义匹配器（2027-01-01，Issue #52）。
//
// 为什么拆成独立纯头文件：
//   1. RenderScaleMenu.cpp 与 RenderScaleMenuTest.cpp 共用同一份选档、倒计时隔离与字节码
//      匹配实现，避免测试另写一份逻辑而与生产代码漂移；
//   2. 零 Win32 / D3D / Detours / 全局状态依赖，测试可在无游戏、无钩子环境下直接编译运行。

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace render_scale_menu_logic
{
inline constexpr std::size_t k_native_scale_count = 9;

inline constexpr std::array<float, 9> k_native_scales {
    0.6f, 0.8f, 0.9f, 1.0f, 1.1f, 1.2f, 1.3f, 1.4f, 1.5f
};

inline constexpr std::array<const wchar_t *, 9> k_native_labels {
    L"0.6", L"0.8", L"0.9", L"1.0", L"1.1", L"1.2", L"1.3", L"1.4", L"1.5"
};

// 与既有 seed_selection_from_native_scale 保持同一浮点比较口径，避免两处漂移。
inline constexpr float k_native_scale_tolerance = 0.0001f;

// 2027-01-01（Issue #52）：原生倍率 -> 9 档下标；非有限值或未命中返回 -1。
inline std::int32_t native_scale_to_index(float scale) noexcept
{
    if (!std::isfinite(scale))
        return -1;
    for (std::size_t i = 0; i < k_native_scales.size(); ++i)
    {
        if (std::fabs(scale - k_native_scales[i]) <= k_native_scale_tolerance)
            return static_cast<std::int32_t>(i);
    }
    return -1;
}

// 2027-01-01（Issue #52）：原生标签文本（"0.6".."1.5"）-> 9 档下标。
inline std::int32_t native_label_to_index(const wchar_t *text, std::int32_t length) noexcept
{
    if (text == nullptr || length <= 0)
        return -1;
    // 全部原生标签长度为 3 且第 2 字符为 '.'，绝大多数 UI 文本一次比较即可排除。
    if (length != 3 || text[1] != L'.')
        return -1;
    for (std::size_t index = 0; index < k_native_labels.size(); ++index)
    {
        const wchar_t *label = k_native_labels[index];
        if (label[0] == text[0] && label[1] == text[1] &&
            label[2] == text[2] && label[3] == L'\0')
            return static_cast<std::int32_t>(index);
    }
    return -1;
}

// 2027-01-01（Issue #52）：短小数倒计时文本识别（精确匹配 d.d 或 dd.d）。
// 证据：Issue #52 完整日志中 9 个克隆倒计时 Text 对象同步出现 0.7 / 0.5 等非 9 档短小数，
// 命中后对其施加 15s timer_taint，阻断被替换为桥标签并参与选档。
inline bool is_short_decimal_timer_text(const wchar_t *text, std::int32_t length) noexcept
{
    if (text == nullptr || length <= 0)
        return false;
    if (length == 3)
    {
        const bool digit0 = (text[0] >= L'0' && text[0] <= L'9');
        const bool digit2 = (text[2] >= L'0' && text[2] <= L'9');
        if (text[1] != L'.' || !digit0 || !digit2)
            return false;
        // 9 档原生标签（0.6..1.5）不视作倒计时短小数。
        return native_label_to_index(text, length) < 0;
    }
    if (length == 4)
    {
        const bool digit0 = (text[0] >= L'0' && text[0] <= L'9');
        const bool digit1 = (text[1] >= L'0' && text[1] <= L'9');
        const bool digit3 = (text[3] >= L'0' && text[3] <= L'9');
        return text[2] == L'.' && digit0 && digit1 && digit3;
    }
    return false;
}

// 2027-01-01（Issue #52）：ApplyRenderScale 钩子的选档判定纯函数。
struct NativeScaleSelectionResult
{
    bool changed = false;
    std::int32_t new_index = -1;
    bool should_write_cache = false;
};

// 未映射到 9 档或缺少 layer 对象时原样透传，绝不覆盖当前档位或写盘。
inline NativeScaleSelectionResult apply_native_scale_selection(std::int32_t current_index,
                                                               float native_scale,
                                                               bool has_layer) noexcept
{
    NativeScaleSelectionResult result {};
    result.new_index = current_index;
    if (!has_layer)
        return result;
    const std::int32_t index = native_scale_to_index(native_scale);
    if (index < 0)
        return result;
    result.new_index = index;
    result.changed = (current_index != index);
    result.should_write_cache = result.changed;
    return result;
}

inline constexpr std::size_t k_max_tracked_objects = 256;
inline constexpr std::uint64_t k_timer_taint_ttl_ms = 15000;
inline constexpr std::uint64_t k_object_ttl_ms = 30000;
inline constexpr std::uint64_t k_enum_window_ms = 2000;
inline constexpr std::uint64_t k_menu_arm_window_ms = 15000;
inline constexpr std::uint32_t k_min_enum_distinct_labels = 5;

struct TextObservationResult
{
    bool replace_label = false;
    bool selection_changed = false;
    std::int32_t new_index = -1;
    bool suppressed_as_timer = false;
};

// 2027-01-01（Issue #52）：有界、零堆分配的对象标签追踪与倒计时隔离状态机。
// 为什么用固定 256 槽数组而非 unordered_map：旧实现 g_last_label_by_object 无上限且无过期，
// 既可能无限增长，也会在对象地址被复用时误触发选档；固定数组 + 30s TTL 封顶内存与误判窗口。
//
// 诚实记录已知兜底残余（仅 apply_hook_active == false，即 ApplyRenderScale 未唯一命中时）：
//   1. 下拉菜单枚举 >=5 个不同原生标签会武装 15s 菜单窗口，窗口内任意已跟踪对象（含交错倒计时）
//      发生 prev_index != index 仍可能触发 selection_changed（主路径 apply_hook_active == true
//      100% 切断文本选档）；
//   2. 生产热路径为保持零锁，仅在短小数文本（is_short_decimal_timer_text）时调用
//      note_non_scale_text(..., true)；普通非 9 档文本不调用，因此 30s TTL 内对象文本变为
//      普通非 9 档文本时旧 tracked 项仍会保留，直到 TTL 过期或后续短小数观察将其移除。
class SelectionState
{
public:
    // 2027-01-01（Issue #52）：非 9 档文本观察。
    // 函数能力：只要被调用，就会把该对象从 tracked 移除；若 is_decimal_timer == true，
    // 还会记录/刷新 15s timer_taint，后续 9 档标签命中一律抑制。
    // 调用策略（诚实记录）：生产热路径 hooked_get_text 为保持零锁，只在
    // is_short_decimal_timer_text 为真时调用 note_non_scale_text(..., true)；普通非 9 档
    // 文本不调用，旧 tracked 项保留至 30s TTL 过期或后续短小数观察（已知兜底残余）。
    void note_non_scale_text(std::uintptr_t object, std::uint64_t now_ms, bool is_decimal_timer) noexcept
    {
        for (std::size_t i = 0; i < tracked_count_; ++i)
        {
            if (tracked_[i].object == object)
            {
                tracked_[i] = tracked_[--tracked_count_];
                break;
            }
        }
        if (!is_decimal_timer)
            return;

        for (std::size_t i = 0; i < taint_count_; ++i)
        {
            if (taints_[i].object == object)
            {
                taints_[i].last_seen_ms = now_ms;
                return;
            }
        }
        if (taint_count_ < k_max_tracked_objects)
        {
            taints_[taint_count_++] = { object, now_ms };
            return;
        }

        // 满时先清过期槽位，仍满再淘汰最旧（last_seen_ms 最小）槽位。
        std::size_t write = 0;
        for (std::size_t i = 0; i < taint_count_; ++i)
        {
            const bool tainted = (now_ms >= taints_[i].last_seen_ms) &&
                                 ((now_ms - taints_[i].last_seen_ms) < k_timer_taint_ttl_ms);
            if (tainted)
            {
                if (write != i)
                    taints_[write] = taints_[i];
                ++write;
            }
        }
        taint_count_ = write;
        if (taint_count_ < k_max_tracked_objects)
        {
            taints_[taint_count_++] = { object, now_ms };
            return;
        }
        std::size_t oldest = 0;
        for (std::size_t i = 1; i < taint_count_; ++i)
        {
            if (taints_[i].last_seen_ms < taints_[oldest].last_seen_ms)
                oldest = i;
        }
        taints_[oldest] = { object, now_ms };
    }

    bool is_timer_tainted(std::uintptr_t object, std::uint64_t now_ms) const noexcept
    {
        for (std::size_t i = 0; i < taint_count_; ++i)
        {
            if (taints_[i].object != object)
                continue;
            const std::uint64_t ts = taints_[i].last_seen_ms;
            // 防无符号下溢：时钟早于记录时间视作未命中。
            return now_ms >= ts && (now_ms - ts) < k_timer_taint_ttl_ms;
        }
        return false;
    }

    // 2027-01-01（Issue #52）：9 档原生标签文本观察。
    // - 无效 index 返回全 false；
    // - 被 timer taint 时返回 suppressed_as_timer = true 且不替换、不选档；
    // - 主路径（apply_hook_active == true）只允许替换标签，100% 不产生 selection_changed；
    // - 兜底路径仅在活跃对象同时持有 >=5 个不同原生标签（菜单枚举）武装 15s 窗口后，
    //   对已跟踪未过期对象的 prev_index != index 变化返回 selection_changed = true。
    TextObservationResult observe_scale_label(std::uintptr_t object, std::int32_t index,
                                              std::uint64_t now_ms,
                                              bool apply_hook_active) noexcept
    {
        TextObservationResult result {};
        if (index < 0 || index >= static_cast<std::int32_t>(k_native_scales.size()))
            return result;

        if (is_timer_tainted(object, now_ms))
        {
            result.replace_label = false;
            result.selection_changed = false;
            result.new_index = -1;
            result.suppressed_as_timer = true;
            return result;
        }

        if (apply_hook_active)
        {
            result.replace_label = true;
            result.selection_changed = false;
            result.new_index = -1;
            result.suppressed_as_timer = false;
            return result;
        }

        bool had_unexpired_previous = false;
        std::int32_t previous_index = -1;

        std::size_t existing_slot = tracked_count_;
        for (std::size_t i = 0; i < tracked_count_; ++i)
        {
            if (tracked_[i].object == object)
            {
                existing_slot = i;
                break;
            }
        }

        if (existing_slot < tracked_count_)
        {
            const TrackedLabel &entry = tracked_[existing_slot];
            const bool expired = (now_ms >= entry.last_seen_ms) &&
                                 ((now_ms - entry.last_seen_ms) > k_object_ttl_ms);
            if (!expired)
            {
                had_unexpired_previous = true;
                previous_index = entry.index;
            }
            // 过期项按不存在处理：同地址复用只刷新为新观察，不触发选档。
            tracked_[existing_slot].index = index;
            tracked_[existing_slot].last_seen_ms = now_ms;
        }
        else if (tracked_count_ < k_max_tracked_objects)
        {
            tracked_[tracked_count_++] = { object, index, now_ms };
        }
        else
        {
            // 满时先清过期槽位，仍满再淘汰 last_seen_ms 最旧项。
            std::size_t write = 0;
            for (std::size_t i = 0; i < tracked_count_; ++i)
            {
                const bool expired = (now_ms >= tracked_[i].last_seen_ms) &&
                                     ((now_ms - tracked_[i].last_seen_ms) > k_object_ttl_ms);
                if (!expired)
                {
                    if (write != i)
                        tracked_[write] = tracked_[i];
                    ++write;
                }
            }
            tracked_count_ = write;
            if (tracked_count_ < k_max_tracked_objects)
            {
                tracked_[tracked_count_++] = { object, index, now_ms };
            }
            else
            {
                std::size_t oldest = 0;
                for (std::size_t i = 1; i < tracked_count_; ++i)
                {
                    if (tracked_[i].last_seen_ms < tracked_[oldest].last_seen_ms)
                        oldest = i;
                }
                tracked_[oldest] = { object, index, now_ms };
            }
        }

        std::uint32_t active_mask = 0;
        for (std::size_t i = 0; i < tracked_count_; ++i)
        {
            const TrackedLabel &entry = tracked_[i];
            if (entry.index < 0 || entry.index >= static_cast<std::int32_t>(k_native_scales.size()))
                continue;
            if (now_ms >= entry.last_seen_ms && (now_ms - entry.last_seen_ms) <= k_enum_window_ms)
                active_mask |= (1u << static_cast<std::uint32_t>(entry.index));
        }
        if (popcount_mask(active_mask) >= k_min_enum_distinct_labels)
        {
            if (now_ms > UINT64_MAX - k_menu_arm_window_ms)
                menu_armed_until_ms_ = UINT64_MAX;
            else
                menu_armed_until_ms_ = now_ms + k_menu_arm_window_ms;
        }

        result.replace_label = true;
        result.suppressed_as_timer = false;
        if (had_unexpired_previous && previous_index != index &&
            menu_armed_until_ms_ != 0 && now_ms <= menu_armed_until_ms_)
        {
            result.selection_changed = true;
            result.new_index = index;
        }
        else
        {
            result.selection_changed = false;
            result.new_index = -1;
        }
        return result;
    }

    std::size_t tracked_count() const noexcept { return tracked_count_; }
    std::size_t taint_count() const noexcept { return taint_count_; }

private:
    struct TrackedLabel
    {
        std::uintptr_t object = 0;
        std::int32_t index = -1;
        std::uint64_t last_seen_ms = 0;
    };

    struct TimerTaint
    {
        std::uintptr_t object = 0;
        std::uint64_t last_seen_ms = 0;
    };

    static std::uint32_t popcount_mask(std::uint32_t mask) noexcept
    {
        std::uint32_t count = 0;
        while (mask != 0)
        {
            mask &= (mask - 1u);
            ++count;
        }
        return count;
    }

    std::array<TrackedLabel, k_max_tracked_objects> tracked_ {};
    std::size_t tracked_count_ = 0;
    std::array<TimerTaint, k_max_tracked_objects> taints_ {};
    std::size_t taint_count_ = 0;
    std::uint64_t menu_armed_until_ms_ = 0;
};

// 2027-01-01（Issue #52）：通用解码 `movss [reg + disp32], xmm`（F3 [REX 40..4F] 0F 11 ModRM disp）。
// 仅接受 mod ∈ {1,2}、rm != 4（拒绝 SIB）与 !(rex_b == 0 && rm == 5)（沿用既有 decode_movss_mem
// 的保守口径，排除 RIP 相对寻址与无 REX.B 的 rm==5）。
inline bool decode_movss_store_to_offset(const std::uint8_t *code, std::size_t fn_size,
                                         std::size_t pos, std::size_t expected_offset) noexcept
{
    if (code == nullptr || pos >= fn_size || code[pos] != 0xF3)
        return false;
    std::size_t k = pos + 1;
    if (k >= fn_size)
        return false;
    bool has_rex = false;
    std::uint8_t rex = 0;
    if ((code[k] & 0xF0u) == 0x40u)
    {
        has_rex = true;
        rex = code[k];
        ++k;
        if (k >= fn_size)
            return false;
    }
    if (fn_size - k < 3)
        return false;
    if (code[k] != 0x0F || code[k + 1] != 0x11)
        return false;
    const std::uint8_t modrm = code[k + 2];
    const std::uint8_t mod = static_cast<std::uint8_t>((modrm >> 6) & 3u);
    const std::uint8_t rm = static_cast<std::uint8_t>(modrm & 7u);
    const std::uint8_t rex_b = has_rex ? static_cast<std::uint8_t>(rex & 0x01u) : 0u;
    if ((mod != 1u && mod != 2u) || rm == 4u)
        return false;
    if (rex_b == 0u && rm == 5u)
        return false;

    std::int32_t disp = 0;
    if (mod == 1u)
    {
        if (fn_size - k < 4)
            return false;
        disp = static_cast<std::int8_t>(code[k + 3]);
    }
    else
    {
        if (fn_size - k < 7)
            return false;
        std::memcpy(&disp, code + k + 3, sizeof(disp));
    }
    return disp == static_cast<std::int32_t>(expected_offset);
}

// 2027-01-01（Issue #52）：ApplyRenderScale 函数体语义匹配器（用于运行时定位与 v3 缓存复检）。
// 证据（YuanShen.exe 7.3.0 0xEC54130）：+0x4E 为 `cmp ebp, 0x00384001`（81 FD 01 40 38 00）紧接
// `jge`（未补丁 0F 8D，RenderScaleCapUnlock=1 时为 6B NOP；亦兼容 7D / 2B NOP），+0x6B 为
// `xorps xmm0,xmm0; movups`（0F 57 C0 0F 11），+0x63 为 `movss [rsi+0x88], xmm6`。
// 入口严格校验 prologue_len ∈ [12,24]、scale_offset 对齐在 [0x20,0x400] 且 < fn_size，杜绝
// prologue_len == 0 导致全函数命中。
inline bool match_apply_render_scale_body(const std::uint8_t *code, std::size_t fn_size,
                                          std::size_t scale_offset,
                                          std::size_t prologue_len) noexcept
{
    if (code == nullptr || fn_size < 32)
        return false;
    if (scale_offset < 0x20 || scale_offset > 0x400 || (scale_offset % 4) != 0)
        return false;
    if (prologue_len < 12 || prologue_len > 24 || prologue_len >= fn_size)
        return false;

    bool has_movss = false;
    for (std::size_t pos = prologue_len; pos < fn_size; ++pos)
    {
        if (decode_movss_store_to_offset(code, fn_size, pos, scale_offset))
        {
            has_movss = true;
            break;
        }
    }
    if (!has_movss)
        return false;

    constexpr std::uint8_t kTargetImm[4] = { 0x01, 0x40, 0x38, 0x00 };
    const std::size_t cmp_limit = (std::min)(fn_size, static_cast<std::size_t>(0x100));
    for (std::size_t i = prologue_len; i < cmp_limit; ++i)
    {
        std::size_t cmp_len = 0;
        std::size_t imm_off = 0;
        if (code[i] == 0x81 && fn_size - i >= 6 && code[i + 1] >= 0xF8)
        {
            // 81 /7 imm32（如 81 FD 01 40 38 00 = cmp ebp, 0x00384001）
            cmp_len = 6;
            imm_off = i + 2;
        }
        else if (code[i] == 0x41 && fn_size - i >= 7 && code[i + 1] == 0x81 && code[i + 2] >= 0xF8)
        {
            // 41 81 /7 imm32（扩展寄存器版 cmp r8d..r15d, imm32）
            cmp_len = 7;
            imm_off = i + 3;
        }
        else if (code[i] == 0x3D && fn_size - i >= 5)
        {
            // 3D imm32（cmp eax, imm32）
            cmp_len = 5;
            imm_off = i + 1;
        }
        else
        {
            continue;
        }
        if (std::memcmp(code + imm_off, kTargetImm, sizeof(kTargetImm)) != 0)
            continue;

        const std::size_t jge_off = i + cmp_len;
        if (jge_off >= fn_size)
            continue;
        std::size_t after_jge = 0;
        if (code[jge_off] == 0x0F)
        {
            if (fn_size - jge_off >= 6 && code[jge_off + 1] == 0x8D)
                after_jge = jge_off + 6;
            else
                continue;
        }
        else if (code[jge_off] == 0x7D)
        {
            if (fn_size - jge_off >= 2)
                after_jge = jge_off + 2;
            else
                continue;
        }
        else if (code[jge_off] == 0x90)
        {
            if (fn_size - jge_off >= 6 &&
                code[jge_off + 1] == 0x90 && code[jge_off + 2] == 0x90 &&
                code[jge_off + 3] == 0x90 && code[jge_off + 4] == 0x90 &&
                code[jge_off + 5] == 0x90)
            {
                after_jge = jge_off + 6;
            }
            else if (fn_size - jge_off >= 2 && code[jge_off + 1] == 0x90)
            {
                after_jge = jge_off + 2;
            }
            else
            {
                continue;
            }
        }
        else
        {
            continue;
        }

        // xorps xmm0, xmm0; movups（0F 57 C0 0F 11）必须落在 jge/NOP 之后 64 字节内。
        const std::size_t xor_end = (std::min)(fn_size, after_jge + 64);
        for (std::size_t p = after_jge; p + 5 <= xor_end; ++p)
        {
            if (code[p] == 0x0F && code[p + 1] == 0x57 && code[p + 2] == 0xC0 &&
                code[p + 3] == 0x0F && code[p + 4] == 0x11)
                return true;
        }
    }
    return false;
}

// 2027-01-01（Issue #52）：扫描函数体内直接 E8 rel32 调用是否指向 target_rva。
// 用于确认 ApplyRenderScale 确实调用 UpdateInnerTarget（而非仅靠特征码误命中）。
inline bool has_direct_call_to_rva(const std::uint8_t *code, std::size_t fn_size,
                                   std::uint32_t fn_rva, std::uint32_t target_rva) noexcept
{
    if (code == nullptr || fn_size < 5)
        return false;
    const std::int64_t expected_target = static_cast<std::int64_t>(target_rva);
    for (std::size_t i = 0; i + 5 <= fn_size; ++i)
    {
        if (code[i] != 0xE8)
            continue;
        std::int32_t rel = 0;
        std::memcpy(&rel, code + i + 1, sizeof(rel));
        const std::int64_t target = static_cast<std::int64_t>(fn_rva) +
                                    static_cast<std::int64_t>(i) + 5 +
                                    static_cast<std::int64_t>(rel);
        if (target == expected_target)
            return true;
    }
    return false;
}
} // namespace render_scale_menu_logic
