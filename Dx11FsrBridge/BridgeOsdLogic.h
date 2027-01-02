#pragma once

// BridgeOsdLogic.h — 内置 OSD 叠加层的纯逻辑层（零 Win32 / D3D / ImGui 依赖）。
//
// 2026-12-25（v2 重构）：
//   · 面板居中/避让定位与自动 DPI 缩放计算；
//   · 120 帧环形 FPS / 帧时间 / 1% Low 统计与曲线数据；
//   · 保留 UTF-8 中文注释与 CRLF/LF 的 INI 增量更新器；
//   · 精简的 Live（实时生效）与 Config（重启生效）配置模型及差异化 INI 生成。

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace bridge_osd_logic
{

struct Rect
{
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;

    constexpr bool contains(float px, float py) const noexcept
    {
        return px >= x && px <= (x + w) && py >= y && py <= (y + h);
    }
};

// 按显示高度计算自动缩放（1080p=1.0, 1440p=1.33, 2160p=2.0，限制在 [0.75, 2.0]）。
inline float compute_auto_scale(std::uint32_t display_w, std::uint32_t display_h) noexcept
{
    (void)display_w;
    if (display_h == 0)
        return 1.0f;
    const float raw = static_cast<float>(display_h) / 1080.0f;
    return std::clamp(raw, 0.75f, 2.0f);
}

// 计算 OSD 主面板初始位置与尺寸：
//   未注入 OptiScaler：屏幕中央；
//   已注入 OptiScaler：屏幕右侧避让（距右边缘 24*scale，垂直居中）。
inline Rect compute_initial_panel_rect(std::uint32_t display_w,
                                       std::uint32_t display_h,
                                       float scale,
                                       bool optiscaler_present,
                                       float logical_w = 460.0f,
                                       float logical_h = 560.0f) noexcept
{
    const float dw = static_cast<float>(std::max<std::uint32_t>(320u, display_w));
    const float dh = static_cast<float>(std::max<std::uint32_t>(240u, display_h));
    const float s = std::clamp(scale, 0.5f, 2.5f);
    const float margin = 16.0f * s;
    const float w = std::min(logical_w * s, std::max(260.0f, dw - 2.0f * margin));
    const float h = std::min(logical_h * s, std::max(220.0f, dh - 2.0f * margin));

    float x = (dw - w) * 0.5f;
    if (optiscaler_present)
    {
        const float dock_margin = 24.0f * s;
        x = std::max(margin, dw - w - dock_margin);
    }
    const float y = std::max(margin, (dh - h) * 0.5f);
    return Rect { x, y, w, h };
}

// ---- 常驻 FPS 小浮窗角位 ----

enum class FpsCorner : int
{
    TopLeft = 1,
    TopRight = 2,
    BottomLeft = 3,
    BottomRight = 4,
};

// 解析 FbOsdFpsCorner（0=auto, 1=左上, 2=右上, 3=左下, 4=右下）。
// auto 时：未注入 OptiScaler → 左上；已注入 OptiScaler → 右上（避开 OptiScaler 左侧菜单）。
inline FpsCorner resolve_fps_corner(int cfg_corner, bool optiscaler_present) noexcept
{
    if (cfg_corner >= 1 && cfg_corner <= 4)
        return static_cast<FpsCorner>(cfg_corner);
    return optiscaler_present ? FpsCorner::TopRight : FpsCorner::TopLeft;
}

constexpr std::uint64_t k_closed_hotkey_poll_interval_ms = 30u;

// 2026-12-28（OSD 关闭态热键轮询节流）：按时间间隔而非固定帧数门控轮询，
// 避免 60 FPS/限帧下 16 帧 ≈ 267 ms 漏掉短按；时钟回绕、首次调用或间隔为 0 时放行。
inline constexpr bool should_poll_closed_hotkey(
    std::uint64_t now_ms,
    std::uint64_t last_poll_ms,
    std::uint64_t interval_ms = k_closed_hotkey_poll_interval_ms) noexcept
{
    if (interval_ms == 0u || last_poll_ms == 0u || now_ms < last_poll_ms)
        return true;
    return (now_ms - last_poll_ms) >= interval_ms;
}

// ---- 120 帧环形 FPS / 帧时间 / 1% Low 统计 ----

class FpsTracker
{
public:
    static constexpr std::size_t kGraphPoints = 120;
    static constexpr std::uint32_t kMaxPresentedMult = 6u;

    FpsTracker() noexcept
    {
        m_mults.fill(1u);
    }

    void reset() noexcept
    {
        m_samples.fill(0.0f);
        m_mults.fill(1u);
        m_write = 0;
        m_count = 0;
        m_latest_ms = 0.0;
        m_latest_mult = 1u;
    }

    void record_ms(double dt_ms, std::uint32_t presented_frames = 1u) noexcept
    {
        if (!(dt_ms > 0.05 && dt_ms < 2000.0))
            return;
        const std::uint32_t mult =
            std::clamp<std::uint32_t>(presented_frames, 1u, kMaxPresentedMult);
        m_latest_ms = dt_ms;
        m_latest_mult = mult;
        m_samples[m_write] = static_cast<float>(dt_ms);
        m_mults[m_write] = static_cast<std::uint8_t>(mult);
        m_write = (m_write + 1) % kGraphPoints;
        if (m_count < kGraphPoints)
            ++m_count;
    }

    std::size_t sample_count() const noexcept { return m_count; }
    std::uint32_t last_presented_mult() const noexcept { return m_latest_mult; }
    // 保持返回原始渲染帧间隔（供 io.DeltaTime 等逻辑使用）。
    double frame_ms_latest() const noexcept { return m_latest_ms; }
    // FG 生效后的等效单帧耗时（ms）。
    double frame_ms_effective_latest() const noexcept
    {
        return m_latest_ms > 0.0
                   ? (m_latest_ms / static_cast<double>(std::max<std::uint32_t>(1u, m_latest_mult)))
                   : 0.0;
    }

    double frame_ms_avg() const noexcept
    {
        if (m_count == 0)
            return 0.0;
        double sum = 0.0;
        for (std::size_t i = 0; i < m_count; ++i)
            sum += static_cast<double>(m_samples[i]);
        return sum / static_cast<double>(m_count);
    }

    // 窗口内平均等效呈现帧时间（含 FG 倍率）。
    double frame_ms_effective_avg() const noexcept
    {
        if (m_count == 0)
            return 0.0;
        double sum_ms = 0.0;
        double sum_mult = 0.0;
        for (std::size_t i = 0; i < m_count; ++i)
        {
            sum_ms += static_cast<double>(m_samples[i]);
            sum_mult += static_cast<double>(std::max<std::uint8_t>(1u, m_mults[i]));
        }
        return sum_mult > 0.0 ? (sum_ms / sum_mult) : 0.0;
    }

    // 近 8 帧平滑瞬时呈现 FPS（含 FG 倍率）。
    double fps_instant() const noexcept
    {
        if (m_count == 0)
            return 0.0;
        const std::size_t n = std::min<std::size_t>(m_count, 8);
        double sum_ms = 0.0;
        double sum_mult = 0.0;
        for (std::size_t i = 0; i < n; ++i)
        {
            const std::size_t idx = (m_write + kGraphPoints - 1 - i) % kGraphPoints;
            sum_ms += static_cast<double>(m_samples[idx]);
            sum_mult += static_cast<double>(std::max<std::uint8_t>(1u, m_mults[idx]));
        }
        return sum_ms > 0.0 ? (sum_mult * 1000.0 / sum_ms) : 0.0;
    }

    // 近 8 帧平滑瞬时原始渲染 FPS（不含 FG 倍率）。
    double fps_base_instant() const noexcept
    {
        if (m_count == 0)
            return 0.0;
        const std::size_t n = std::min<std::size_t>(m_count, 8);
        double sum_ms = 0.0;
        for (std::size_t i = 0; i < n; ++i)
        {
            const std::size_t idx = (m_write + kGraphPoints - 1 - i) % kGraphPoints;
            sum_ms += static_cast<double>(m_samples[idx]);
        }
        return sum_ms > 0.0 ? (static_cast<double>(n) * 1000.0 / sum_ms) : 0.0;
    }

    double fps_avg() const noexcept
    {
        if (m_count == 0)
            return 0.0;
        double sum_ms = 0.0;
        double sum_mult = 0.0;
        for (std::size_t i = 0; i < m_count; ++i)
        {
            sum_ms += static_cast<double>(m_samples[i]);
            sum_mult += static_cast<double>(std::max<std::uint8_t>(1u, m_mults[i]));
        }
        return sum_ms > 0.0 ? (sum_mult * 1000.0 / sum_ms) : 0.0;
    }

    // 窗口内 99% 分位（最慢 1% 等效呈现帧）换算的 1% Low FPS。
    double fps_1pct_low() const noexcept
    {
        if (m_count == 0)
            return 0.0;
        std::array<float, kGraphPoints> sorted {};
        for (std::size_t i = 0; i < m_count; ++i)
        {
            sorted[i] = m_samples[i] / static_cast<float>(std::max<std::uint8_t>(1u, m_mults[i]));
        }
        std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(m_count));
        const std::size_t idx = std::min(m_count - 1, (m_count * 99) / 100);
        const double p99_ms = static_cast<double>(sorted[idx]);
        return p99_ms > 0.0 ? (1000.0 / p99_ms) : 0.0;
    }

    // 按时间从旧到新输出 kGraphPoints 个等效单帧耗时（ms），未填满前部补 0。
    void graph_ms(float out[kGraphPoints]) const noexcept
    {
        for (std::size_t i = 0; i < kGraphPoints; ++i)
            out[i] = 0.0f;
        if (m_count == 0)
            return;
        const std::size_t pad = kGraphPoints - m_count;
        const std::size_t start = (m_count == kGraphPoints) ? m_write : 0;
        for (std::size_t i = 0; i < m_count; ++i)
        {
            const std::size_t idx = (start + i) % kGraphPoints;
            out[pad + i] = m_samples[idx] /
                           static_cast<float>(std::max<std::uint8_t>(1u, m_mults[idx]));
        }
    }

private:
    std::array<float, kGraphPoints> m_samples {};
    std::array<std::uint8_t, kGraphPoints> m_mults {};
    std::size_t m_write = 0;
    std::size_t m_count = 0;
    double m_latest_ms = 0.0;
    std::uint32_t m_latest_mult = 1u;
};

// ---- 保留 UTF-8 注释的 INI 文本更新器 ----

struct IniEdit
{
    std::string section;
    std::string key;
    std::string value;
};

inline bool ascii_ieq(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z')
            ca = static_cast<unsigned char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z')
            cb = static_cast<unsigned char>(cb - 'A' + 'a');
        if (ca != cb)
            return false;
    }
    return true;
}

inline std::string_view trim_ascii(std::string_view s) noexcept
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
        s.remove_suffix(1);
    return s;
}

inline bool parse_section_header(std::string_view line, std::string_view &out_name) noexcept
{
    const std::string_view t = trim_ascii(line);
    if (t.size() < 2 || t.front() != '[' || t.back() != ']')
        return false;
    out_name = trim_ascii(t.substr(1, t.size() - 2));
    return !out_name.empty();
}

inline bool parse_key_line(std::string_view line, std::string_view &out_key,
                           std::string_view &out_val) noexcept
{
    const std::string_view t = trim_ascii(line);
    if (t.empty() || t.front() == ';' || t.front() == '#' || t.front() == '[')
        return false;
    const std::size_t eq = t.find('=');
    if (eq == std::string_view::npos || eq == 0)
        return false;
    out_key = trim_ascii(t.substr(0, eq));
    out_val = trim_ascii(t.substr(eq + 1));
    return !out_key.empty();
}

// 在 src_utf8 上按段就地替换或段尾插入 edits，完整保留原换行风格与全部注释。
inline std::string update_ini_text(std::string_view src_utf8, const std::vector<IniEdit> &edits)
{
    if (edits.empty())
        return std::string(src_utf8);

    const bool use_crlf = (src_utf8.find("\r\n") != std::string_view::npos);
    const std::string nl = use_crlf ? "\r\n" : "\n";

    std::vector<std::string> lines;
    {
        std::size_t pos = 0;
        while (pos <= src_utf8.size())
        {
            const std::size_t end = src_utf8.find('\n', pos);
            std::size_t len = (end == std::string_view::npos) ? (src_utf8.size() - pos) : (end - pos);
            if (len > 0 && src_utf8[pos + len - 1] == '\r')
                --len;
            lines.emplace_back(src_utf8.substr(pos, len));
            if (end == std::string_view::npos)
                break;
            pos = end + 1;
        }
    }
    bool trailing_nl = false;
    if (!lines.empty() && lines.back().empty())
    {
        lines.pop_back();
        trailing_nl = true;
    }
    if (!src_utf8.empty() && src_utf8.back() == '\n')
        trailing_nl = true;

    auto find_section = [&](std::string_view sec_name, std::size_t &start_out,
                            std::size_t &end_out) -> bool
    {
        std::size_t header_idx = lines.size();
        for (std::size_t i = 0; i < lines.size(); ++i)
        {
            std::string_view name {};
            if (parse_section_header(lines[i], name) && ascii_ieq(name, sec_name))
            {
                header_idx = i;
                break;
            }
        }
        if (header_idx == lines.size())
            return false;
        start_out = header_idx + 1;
        end_out = lines.size();
        for (std::size_t i = start_out; i < lines.size(); ++i)
        {
            std::string_view name {};
            if (parse_section_header(lines[i], name))
            {
                end_out = i;
                break;
            }
        }
        return true;
    };

    for (const IniEdit &e : edits)
    {
        if (e.section.empty() || e.key.empty())
            continue;
        const std::string new_line = e.key + "=" + e.value;
        std::size_t sec_start = 0;
        std::size_t sec_end = 0;
        if (!find_section(e.section, sec_start, sec_end))
        {
            if (!lines.empty() && !lines.back().empty())
                lines.emplace_back();
            lines.push_back("[" + e.section + "]");
            lines.push_back(new_line);
            continue;
        }
        std::size_t found = lines.size();
        for (std::size_t i = sec_start; i < sec_end; ++i)
        {
            std::string_view k {};
            std::string_view v {};
            if (parse_key_line(lines[i], k, v) && ascii_ieq(k, e.key))
            {
                found = i;
                break;
            }
        }
        if (found < lines.size())
        {
            lines[found] = new_line;
        }
        else
        {
            std::size_t insert_at = sec_end;
            while (insert_at > sec_start && trim_ascii(lines[insert_at - 1]).empty())
                --insert_at;
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insert_at), new_line);
        }
    }

    std::size_t total = 0;
    for (const std::string &l : lines)
        total += l.size() + nl.size();
    std::string out;
    out.reserve(total + nl.size());
    for (std::size_t i = 0; i < lines.size(); ++i)
    {
        if (i > 0)
            out += nl;
        out += lines[i];
    }
    if (trailing_nl || lines.empty())
        out += nl;
    return out;
}

// ---- 配置与运行状态模型（v2：精简且严格区分 Live / Startup）----

enum class Language : std::uint8_t
{
    Zh = 0,
    En = 1,
};

// 2026-12-25（OSD 统一版本枚举与去重）：
// 合并各目录/驱动枚举出的模型版本选项，按“文件内容相同”和“版本号相同”双重去重；
// 悬停选项时展示 short_src（短路径/来源名）。
struct ModelVersionOption
{
    std::string version;    // 例如 "4.1.2" / "3.1.5" / "310.2.1.0"
    std::string dll_path;   // 完整 UTF-8 路径（用于切换与保存 INI）
    std::string short_src;  // 短来源展示，如 "OptiScaler/amd_fidelityfx_upscaler_dx12.dll"、"AMD Driver (Loader)"
    std::uint64_t file_sig = 0; // 文件大小+内容指纹，0 表示跳过文件级去重
};

// 对候选版本选项按“版本号完全相同”与“文件内容完全一致（非 0 指纹且同版本/同文件）”去重，保持先到先得顺序。
inline std::vector<ModelVersionOption> dedup_model_options(
    const std::vector<ModelVersionOption> &raw)
{
    std::vector<ModelVersionOption> out;
    out.reserve(raw.size());
    for (const ModelVersionOption &item : raw)
    {
        if (item.version.empty())
            continue;
        bool dup = false;
        for (const ModelVersionOption &ex : out)
        {
            if (ex.version == item.version)
            {
                dup = true;
                break;
            }
            if (item.file_sig != 0u && ex.file_sig == item.file_sig &&
                ex.dll_path != item.dll_path)
            {
                // 不同目录的完全一致文件，仅保留首次出现的那一份
                dup = true;
                break;
            }
        }
        if (!dup)
            out.push_back(item);
    }
    return out;
}

struct EditableConfig
{
    // --- 核心与实时项（点击「应用」热生效；部分跨代理项需保存重启）---
    bool fb_upscale = true;
    int fb_upscale_backend = 0; // 0=auto, 1=native(FFX), 2=ngx(DLSS) — 支持热切换
    std::string ffx_version_name; // 空=自动，否则精确版本如 "4.1.2" / "3.1.5"
    std::string ffx_dll_path;     // 空=默认，否则对应版本所在的超分 SDK 路径（UTF-8）
    std::string ffx_fg_dll_path;  // 空=默认，否则对应版本所在的帧生成 SDK 路径（UTF-8）
    std::string ffx_fg_version_name; // 空=自动最高，否则精确版本如 "4.0.2" / "3.1.6"（同 DLL 内热切换）
    std::string ngx_feature_dir;  // 空=自动，否则选中 DLSS 版本所在目录（写入 NgxFeatureDirs）
    int ngx_render_preset = 0;  // 0=Default, 11=K(Transformer v1), 13=M/12=L(Transformer v2); INI 仍兼容 5..15 — NGX 热切换
    bool fb_frame_gen = false;
    int fb_frame_gen_backend = 0; // 0=auto, 1=native, 2=ngx, 3=xefg
    int ngx_dlssg_mode = 0; // 0=2x, 1=3x, 2=4x, 3=5x, 4=6x, 5=dynamic
    int ngx_dlssg_dynamic_target_fps = 0; // 0=自动；30..1000 仅 mode==5 时有效（经 OSD 保存不丢失）
    int ngx_dlssg_render_preset = 0; // 0=Default, 1=A, 2=B, 3=C（重启生效，经 NVAPI DRS 覆盖）
    // 2026-12-28（原生 XeFG 后端）：原生 XeFG 专属配置项
    int xefg_mode = 0; // 0=2x, 1=3x, 2=4x, 3=5x, 4=6x, 5=dynamic（XeFG 运行时热切换）
    int xefg_dynamic_target_fps = 0; // 0=自动显示器刷新率；30..1000 仅 xefg_mode==5 时有效
    int xefg_backend = 0; // 0=auto, 1=wmma, 2=dp4a, 3=cuda, 4=stock（重启生效）
    int xefg_model = 0; // 0=default(18), 1=18, 2=17（重启生效；build-37 已移除 16/15）
    bool xefg_clean_ui = false;
    bool xefg_sharp = true;
    bool xefg_async_compute = true;
    bool xefg_soft_low_latency = true; // 独立热开关：AMD 等无原生低延迟 XeFG 路径下启用纯软件低延迟（方案 2）
    bool fb_nameplate_split = true;
    bool fb_nameplate_hires = true;
    bool ffx_non_linear = false;
    bool fb_use_reactive_mask = false;
    float fb_motion_scale = 1.0f;
    int ffx_antilag2_max_fps = 0;
    bool fb_osd_show_fps = false;
    int fb_osd_fps_corner = 0; // 0=auto, 1=TL, 2=TR, 3=BL, 4=BR
    bool fb_osd_fps_compact = false; // false=详细多行展开, true=紧凑单行纯文本
    bool fb_osd_fps_locked = false;  // false=可自由拖动, true=锁定且鼠标穿透
    float fb_osd_fps_alpha = 0.45f;  // 0.00..1.00 性能指示栏背景不透明度
    int fb_osd_update_ms = 500;      // 100..2000 数值刷新间隔（ms）
    int log_level = 2; // 0=off, 1=error, 2=info, 3=debug, 4=trace

    // --- 其余启动项（需保存并重启生效）---
    bool ffx_frame_gen_hudless = true;
    bool ffx_fg_direct_dispatch = false; // 0=官方 FFX 交换链, 1=NO_SWAPCHAIN_CONTEXT_NOTIFY 直派发+半帧节拍
    int fb_low_latency = 1; // 0=off, 1=on, 2=boost
    int fb_low_latency_backend = 0; // 0=auto, 1=native, 2=ngx
    bool fb_pq_chain = true;
    bool fb_transparent_jitter = true;
    bool fb_outline_width_auto = false;
    float fb_outline_width_scale = 1.0f;
    bool fb_outline_z_offset_auto = true;
    float fb_outline_z_offset_scale = 1.0f;
};

inline constexpr int effective_ngx_dlssg_dynamic_fps(int mode_idx, int dyn_fps) noexcept
{
    return (mode_idx == 5 && dyn_fps >= 30 && dyn_fps <= 1000) ? dyn_fps : 0;
}

inline std::string format_ngx_dlssg_mode(int mode_idx, int dynamic_target_fps)
{
    static const char *kNgxDlssg[6] = { "2x", "3x", "4x", "5x", "6x", "dynamic" };
    const int eff_fps = effective_ngx_dlssg_dynamic_fps(mode_idx, dynamic_target_fps);
    if (eff_fps != 0)
        return "dynamic:" + std::to_string(eff_fps);
    return kNgxDlssg[std::clamp(mode_idx, 0, 5)];
}

inline int xefg_model_str_to_idx(const std::string &s) noexcept
{
    if (s == "18") return 1;
    if (s == "17") return 2;
    return 0;
}

inline const char *xefg_model_idx_to_str(int idx) noexcept
{
    switch (idx)
    {
    case 1: return "18";
    case 2: return "17";
    default: return "";
    }
}

// 2026-12-27：判定 OptiScaler 是否实际接管 FG/DLSS-G 倍率；
// 仅当 OptiScaler 配置了非 auto/nofg/none 的 FG 输入/输出，或显式覆写插帧数/DMFG 时返回 true。
inline bool optiscaler_manages_dlssg_mode(const std::string &fg_input_lower,
                                           const std::string &fg_output_lower,
                                           const std::string &override_interp_lower,
                                           const std::string &override_dmfg_lower) noexcept
{
    auto is_fg_active = [](const std::string &v) noexcept -> bool
    {
        return !v.empty() && v != "auto" && v != "nofg" && v != "none";
    };
    if (is_fg_active(fg_input_lower) || is_fg_active(fg_output_lower))
        return true;

    if (override_interp_lower == "true" || override_interp_lower == "on" ||
        override_interp_lower == "yes")
        return true;

    // 2026-12-27：OverrideInterpolationCount 真实覆盖值为正整数（如 1..5）；
    // 严格全 ASCII 数字并饱和防溢出，避免超长串无符号回绕或抛异常。
    if (!override_interp_lower.empty())
    {
        bool all_digits = true;
        std::uint64_t parsed = 0;
        for (char ch : override_interp_lower)
        {
            if (ch < '0' || ch > '9')
            {
                all_digits = false;
                break;
            }
            const std::uint64_t d = static_cast<std::uint64_t>(ch - '0');
            if (parsed < 1000000ull)
                parsed = parsed * 10u + d;
            else
                parsed = 1000000ull;
        }
        if (all_digits && parsed >= 1u)
            return true;
    }

    if (override_dmfg_lower == "true" || override_dmfg_lower == "1" ||
        override_dmfg_lower == "on" || override_dmfg_lower == "yes")
        return true;

    return false;
}

inline bool float_near(float a, float b) noexcept
{
    return std::fabs(a - b) < 0.005f;
}

// 2026-12-25（Reflex Boost 热切）：仅当已武装 Reflex 且前后均为 On(1)/Boost(2) 时无需重启。
inline constexpr bool low_latency_change_needs_restart(int saved_ll, int cur_ll,
                                                       bool reflex_hot_ok) noexcept
{
    if (saved_ll == cur_ll)
        return false;
    if (reflex_hot_ok &&
        (saved_ll == 1 || saved_ll == 2) &&
        (cur_ll == 1 || cur_ll == 2))
        return false;
    return true;
}

inline bool has_restart_changes(const EditableConfig &saved, const EditableConfig &cur,
                                bool upscale_hot_ok = true,
                                bool fg_hot_ok = false,
                                bool fg_is_streamline = false,
                                bool reflex_hot_ok = false,
                                bool fg_is_xefg = false) noexcept
{
    const bool upscale_needs_restart = (!upscale_hot_ok) && (saved.fb_upscale != cur.fb_upscale);
    const bool fg_toggle_needs_restart = (!fg_hot_ok) && (saved.fb_frame_gen != cur.fb_frame_gen);
    const bool dlssg_needs_restart =
        (!fg_is_streamline || fg_is_xefg) &&
        (saved.ngx_dlssg_mode != cur.ngx_dlssg_mode ||
         effective_ngx_dlssg_dynamic_fps(saved.ngx_dlssg_mode, saved.ngx_dlssg_dynamic_target_fps) !=
             effective_ngx_dlssg_dynamic_fps(cur.ngx_dlssg_mode, cur.ngx_dlssg_dynamic_target_fps));
    const bool xefg_mode_needs_restart =
        (!fg_is_xefg) &&
        (saved.xefg_mode != cur.xefg_mode ||
         effective_ngx_dlssg_dynamic_fps(saved.xefg_mode, saved.xefg_dynamic_target_fps) !=
             effective_ngx_dlssg_dynamic_fps(cur.xefg_mode, cur.xefg_dynamic_target_fps));
    return upscale_needs_restart ||
           fg_toggle_needs_restart ||
           dlssg_needs_restart ||
           xefg_mode_needs_restart ||
           saved.xefg_backend != cur.xefg_backend ||
           saved.xefg_model != cur.xefg_model ||
           saved.xefg_clean_ui != cur.xefg_clean_ui ||
           saved.xefg_sharp != cur.xefg_sharp ||
           saved.xefg_async_compute != cur.xefg_async_compute ||
           saved.ngx_dlssg_render_preset != cur.ngx_dlssg_render_preset ||
           saved.fb_frame_gen_backend != cur.fb_frame_gen_backend ||
           saved.ffx_fg_dll_path != cur.ffx_fg_dll_path ||
           saved.ngx_feature_dir != cur.ngx_feature_dir ||
           saved.ffx_frame_gen_hudless != cur.ffx_frame_gen_hudless ||
           saved.ffx_fg_direct_dispatch != cur.ffx_fg_direct_dispatch ||
           low_latency_change_needs_restart(saved.fb_low_latency, cur.fb_low_latency, reflex_hot_ok) ||
           saved.fb_low_latency_backend != cur.fb_low_latency_backend ||
           saved.fb_pq_chain != cur.fb_pq_chain ||
           saved.fb_transparent_jitter != cur.fb_transparent_jitter ||
           saved.fb_outline_width_auto != cur.fb_outline_width_auto ||
           (!cur.fb_outline_width_auto && !float_near(saved.fb_outline_width_scale, cur.fb_outline_width_scale)) ||
           saved.fb_outline_z_offset_auto != cur.fb_outline_z_offset_auto ||
           (!cur.fb_outline_z_offset_auto && !float_near(saved.fb_outline_z_offset_scale, cur.fb_outline_z_offset_scale));
}

inline bool has_any_changes(const EditableConfig &saved, const EditableConfig &cur) noexcept
{
    return saved.fb_upscale != cur.fb_upscale ||
           saved.fb_upscale_backend != cur.fb_upscale_backend ||
           saved.ffx_version_name != cur.ffx_version_name ||
           saved.ffx_dll_path != cur.ffx_dll_path ||
           saved.ffx_fg_dll_path != cur.ffx_fg_dll_path ||
           saved.ffx_fg_version_name != cur.ffx_fg_version_name ||
           saved.ngx_feature_dir != cur.ngx_feature_dir ||
           saved.ngx_render_preset != cur.ngx_render_preset ||
           saved.fb_frame_gen != cur.fb_frame_gen ||
           saved.fb_frame_gen_backend != cur.fb_frame_gen_backend ||
           saved.ngx_dlssg_mode != cur.ngx_dlssg_mode ||
           saved.ngx_dlssg_render_preset != cur.ngx_dlssg_render_preset ||
           effective_ngx_dlssg_dynamic_fps(saved.ngx_dlssg_mode, saved.ngx_dlssg_dynamic_target_fps) !=
               effective_ngx_dlssg_dynamic_fps(cur.ngx_dlssg_mode, cur.ngx_dlssg_dynamic_target_fps) ||
           saved.xefg_mode != cur.xefg_mode ||
           effective_ngx_dlssg_dynamic_fps(saved.xefg_mode, saved.xefg_dynamic_target_fps) !=
               effective_ngx_dlssg_dynamic_fps(cur.xefg_mode, cur.xefg_dynamic_target_fps) ||
           saved.xefg_backend != cur.xefg_backend ||
           saved.xefg_model != cur.xefg_model ||
           saved.xefg_clean_ui != cur.xefg_clean_ui ||
           saved.xefg_sharp != cur.xefg_sharp ||
           saved.xefg_async_compute != cur.xefg_async_compute ||
           saved.xefg_soft_low_latency != cur.xefg_soft_low_latency ||
           saved.ffx_frame_gen_hudless != cur.ffx_frame_gen_hudless ||
           saved.ffx_fg_direct_dispatch != cur.ffx_fg_direct_dispatch ||
           saved.fb_low_latency != cur.fb_low_latency ||
           saved.fb_low_latency_backend != cur.fb_low_latency_backend ||
           saved.fb_pq_chain != cur.fb_pq_chain ||
           saved.fb_transparent_jitter != cur.fb_transparent_jitter ||
           saved.fb_outline_width_auto != cur.fb_outline_width_auto ||
           (!cur.fb_outline_width_auto && !float_near(saved.fb_outline_width_scale, cur.fb_outline_width_scale)) ||
           saved.fb_outline_z_offset_auto != cur.fb_outline_z_offset_auto ||
           (!cur.fb_outline_z_offset_auto && !float_near(saved.fb_outline_z_offset_scale, cur.fb_outline_z_offset_scale)) ||
           saved.fb_nameplate_split != cur.fb_nameplate_split ||
           saved.fb_nameplate_hires != cur.fb_nameplate_hires ||
           saved.ffx_non_linear != cur.ffx_non_linear ||
           saved.fb_use_reactive_mask != cur.fb_use_reactive_mask ||
           !float_near(saved.fb_motion_scale, cur.fb_motion_scale) ||
           saved.ffx_antilag2_max_fps != cur.ffx_antilag2_max_fps ||
           saved.fb_osd_show_fps != cur.fb_osd_show_fps ||
           saved.fb_osd_fps_corner != cur.fb_osd_fps_corner ||
           saved.fb_osd_fps_compact != cur.fb_osd_fps_compact ||
           saved.fb_osd_fps_locked != cur.fb_osd_fps_locked ||
           !float_near(saved.fb_osd_fps_alpha, cur.fb_osd_fps_alpha) ||
           saved.fb_osd_update_ms != cur.fb_osd_update_ms ||
           saved.log_level != cur.log_level;
}

// 2026-12-25（OSD 超分/FG 退让不自恢复）：超分后端与 FG 交换链不匹配导致退让时，
// 自动取消勾选界面上的 FbFrameGen，切回原超分后需用户手动重新开启。
inline constexpr bool should_auto_disable_fg_on_yield(bool fg_enabled,
                                                      bool fg_paused_by_backend) noexcept
{
    return fg_enabled && fg_paused_by_backend;
}

struct RuntimeSnapshot
{
    std::string gpu_name;
    std::uint32_t gpu_vendor_id = 0u;
    std::string bridge_version;
    std::string backend_label;
    std::string version_label;
    std::string ffx_matched_version; // 实际匹配的 FFX 精确版本名（如 "4.1.2-rdna4"），用于模型下拉框当前项对齐
    std::string ffx_fg_active_version; // 实际激活的 FFX FG 版本名（如 "4.0.2" / "3.1.6"）
    std::string fg_label;
    std::string low_latency_label;
    std::uint32_t render_w = 0;
    std::uint32_t render_h = 0;
    std::uint32_t display_w = 0;
    std::uint32_t display_h = 0;
    float upscale_ms_latest = 0.0f;
    float upscale_ms_avg = 0.0f;
    bool backend_is_native = true;
    bool ngx_compiled = false;
    bool dlssg_compiled = false;
    bool hdr10 = false;
    bool pq_active = false;
    bool fg_active = false;
    bool fg_paused_by_backend = false;
    bool fg_startup_failed = false; // 启动期请求了帧生成但当前显卡不支持或后端初始化失败（未生效）
    bool separate_ui_active = false;
    bool upscale_hot_toggleable = true;
    bool fg_hot_toggleable = false;
    bool fg_is_streamline = false;
    int dlssg_max_gen = 0; // slDLSSGGetState 探测到的 max_frames_to_generate；0=未探测（UI 退化为原版 6 项）
    bool dlssg_dynamic_supported = false; // slDLSSGGetState 探测到支持 Dynamic MFG
    bool fg_is_xefg = false;
    std::string xefg_mode_label;
    bool reflex_boost_hot_toggleable = false;
    bool optiscaler_present = false;
    bool optiscaler_fg_takeover = false;
    bool reshade_present = false;
    std::vector<ModelVersionOption> ffx_sr_options;
    std::vector<ModelVersionOption> ffx_fg_options;
    std::vector<ModelVersionOption> ngx_sr_options;
    std::vector<ModelVersionOption> ngx_fg_options;
};

// 2027-01-02（XeFG 方案 4 帧首软件低延迟限帧）：
// 非 NVIDIA 显卡（AMD / Intel / 未探测厂商）且原生 XeFG 实际运行时返回 true，OSD 将限帧滑块切换为「软件限帧 (XeFG)」；
// 与 xefg_soft_low_latency_visible() 口径保持一致；NVIDIA（0x10DE，走原生 Reflex）或回落 FFX FG 时返回 false。
inline constexpr bool xefg_uses_soft_max_fps(
    bool fg_is_xefg, std::uint32_t gpu_vendor_id) noexcept
{
    return fg_is_xefg && gpu_vendor_id != 0x10DEu;
}

// 2027-01-02（XeFG 软件低延迟热开关显隐）：
// NVIDIA（0x10DE）在 XeFG 下默认使用原生 Reflex，隐藏该软件低延迟按钮以免误解；
// AMD / Intel / 未探测厂商时显示。
inline constexpr bool xefg_soft_low_latency_visible(std::uint32_t gpu_vendor_id) noexcept
{
    return gpu_vendor_id != 0x10DEu;
}

// FbFrameGenBackend 取值（与 Dx11FsrBridge.cpp 的 BackendPref 枚举一致；该枚举不对外暴露，故此处本地定义）。
inline constexpr int k_frame_gen_backend_auto = 0;
inline constexpr int k_frame_gen_backend_native = 1;
inline constexpr int k_frame_gen_backend_ngx = 2;
inline constexpr int k_frame_gen_backend_xefg = 3;

// 2026-12-28（OSD 子选项按后端解耦）：帧生成后端判定改为纯函数，供 OSD 显示与单测共用。
// 原版用「超分为 NGX」推断帧生成后端，超分切到 DLSS 后 FFX FG 子选项会一并消失；
// fb_frame_gen_backend 语义 0=auto / 1=native / 2=ngx 不变，auto 时跟随实际超分后端。
inline constexpr bool frame_gen_backend_is_dlssg(int fb_frame_gen_backend,
                                                 bool backend_is_native) noexcept
{
    if (fb_frame_gen_backend == k_frame_gen_backend_ngx)
        return true;
    if (fb_frame_gen_backend == k_frame_gen_backend_auto)
        return !backend_is_native;
    return false;
}

inline constexpr bool frame_gen_backend_is_native(int fb_frame_gen_backend,
                                                  bool backend_is_native) noexcept
{
    if (fb_frame_gen_backend == k_frame_gen_backend_native)
        return true;
    if (fb_frame_gen_backend == k_frame_gen_backend_auto)
        return backend_is_native;
    return false;
}

// 2026-12-28（E2 回归修复）：原版 `fg_backend_dlssg || fg_is_streamline` 在用户显式选择 FFX FG
// （fb_frame_gen_backend==1）且未重启时，运行态 fg_is_streamline 仍为 true（Streamline 交换链未重建），
// 导致 DLSS-G 倍率块与 FFX FG 子选项同时显示。fg_is_streamline 兜底只应服务于 auto（0）：
// 即超分热切回落 FFX、帧生成后端仍跟随 auto 时，倍率项保持可调（原版 2026-12-27 注释的场景）。
inline constexpr bool dlssg_mode_combo_visible(bool fg_backend_dlssg,
                                               int fb_frame_gen_backend,
                                               bool fg_is_streamline) noexcept
{
    return fg_backend_dlssg || (fb_frame_gen_backend == k_frame_gen_backend_auto && fg_is_streamline);
}

// DLSS-G 固定倍率档位数（2x/3x/4x/5x/6x），与 NgxDlssgMode 的 0..4 一一对应；
// 单一来源是为了档位增减时下方 clamp 不至于静默腐烂。
inline constexpr int k_dlssg_fixed_mode_count = 5;
// NgxDlssgMode 的「动态」取值（0=2x,1=3x,2=4x,3=5x,4=6x,5=dynamic），与 EditableConfig::ngx_dlssg_mode 注释一致。
inline constexpr int k_dlssg_dynamic_mode_value = 5;
// 下拉框最大项数：全部固定档位 + 动态。
inline constexpr int k_dlssg_mode_combo_max_count = k_dlssg_fixed_mode_count + 1;

// DLSS-G 倍率下拉框的「显示索引 → 配置值」映射。
//
// 2026-12-28（按真实能力展示倍率）：只列出运行期探测到的档位，避免用户选到硬件不支持的倍率后被
// resolve_effective_mfg 静默钳制。未探测（max_gen<=0）时保持原版 6 项，不改变现网行为。
//
// 为什么用并行的 vals[] 而不是直接把显示索引写回配置：当 max_gen<5 且支持动态时，列表是
// 「2x..(max_gen+1)x + 动态」，动态项的显示索引（如 max_gen=3 时为 3）不等于其配置值 5；
// 若把索引直接写回 NgxDlssgMode，「动态」会被存成 5x。所以显示索引必须经 vals[] 转译。
struct DlssgModeCombo
{
    int count = 0;                                      // 有效项数
    std::array<int, k_dlssg_mode_combo_max_count> vals {}; // 显示索引 → 配置值（NgxDlssgMode）
};

// 构造映射：
//   固定档位数 fixed_count：max_gen<=0 视为未探测 → 全部 k_dlssg_fixed_mode_count 档；否则 clamp(max_gen,1,5)
//   依次追加 val=0..fixed_count-1（label 由调用方按 val 生成 "2x".."(fixed_count+1)x"）
//   若未探测或支持动态，再追加 val=k_dlssg_dynamic_mode_value（label 为「动态」/「Dynamic」）
inline constexpr DlssgModeCombo build_dlssg_mode_combo(int dlssg_max_gen,
                                                       bool dlssg_dynamic_supported) noexcept
{
    DlssgModeCombo out {};
    const int fixed_count = (dlssg_max_gen <= 0)
                                ? k_dlssg_fixed_mode_count
                                : std::clamp(dlssg_max_gen, 1, k_dlssg_fixed_mode_count);
    for (int i = 0; i < fixed_count; ++i)
    {
        out.vals[static_cast<std::size_t>(i)] = i;
        ++out.count;
    }
    if (dlssg_max_gen <= 0 || dlssg_dynamic_supported)
    {
        out.vals[static_cast<std::size_t>(out.count)] = k_dlssg_dynamic_mode_value;
        ++out.count;
    }
    return out;
}

// 在映射中查找配置值对应的显示索引；未命中返回 -1（调用方只钳制局部显示下标，严禁改 g_cfg）。
inline constexpr int dlssg_mode_combo_index_of(const DlssgModeCombo &combo, int mode_value) noexcept
{
    for (int i = 0; i < combo.count; ++i)
    {
        if (combo.vals[static_cast<std::size_t>(i)] == mode_value)
            return i;
    }
    return -1;
}

// 生成 INI 编辑列表：
//   当 baseline != nullptr 时，仅输出相对 baseline 发生变化的键，绝不误改用户其他手动配置。
inline std::vector<IniEdit> build_ini_edits(const EditableConfig &c,
                                            const EditableConfig *baseline = nullptr)
{
    static const char *kBackendStr[3] = { "auto", "native", "ngx" };
    static const char *kFgBackendStr[4] = { "auto", "native", "ngx", "xefg" };
    static const char *kXeFgBackendStr[5] = { "auto", "wmma", "dp4a", "cuda", "stock" };
    static const char *kLlStr[3] = { "off", "on", "boost" };
    static const char *kLogLv[5] = { "off", "error", "info", "debug", "trace" };

    std::vector<IniEdit> edits;
    auto add = [&](const char *sec, const char *key, const std::string &val)
    {
        edits.push_back(IniEdit { sec, key, val });
    };
    const char *S = "Dx11FsrBridge";

    if (baseline == nullptr || baseline->fb_upscale != c.fb_upscale)
        add(S, "FbUpscale", c.fb_upscale ? "1" : "0");
    if (baseline == nullptr || baseline->fb_upscale_backend != c.fb_upscale_backend)
        add(S, "FbUpscaleBackend", kBackendStr[std::clamp(c.fb_upscale_backend, 0, 2)]);
    if (baseline == nullptr || baseline->ffx_version_name != c.ffx_version_name)
    {
        if (!c.ffx_version_name.empty())
            add(S, "FfxVersion", c.ffx_version_name);
    }
    // 2026-12-27（修复 FFX FG 版本保存后重启回退 4.0.2）：持久化用户选择的 FFX 帧生成版本。
    if (baseline == nullptr || baseline->ffx_fg_version_name != c.ffx_fg_version_name)
    {
        if (!c.ffx_fg_version_name.empty())
            add(S, "FfxFgVersion", c.ffx_fg_version_name);
    }
    if (baseline == nullptr || baseline->ffx_dll_path != c.ffx_dll_path)
        add(S, "FfxDllPath", c.ffx_dll_path);
    if (baseline == nullptr || baseline->ffx_fg_dll_path != c.ffx_fg_dll_path)
        add(S, "FfxFgDllPath", c.ffx_fg_dll_path);
    if (baseline == nullptr || baseline->ngx_feature_dir != c.ngx_feature_dir)
        add(S, "NgxFeatureDirs", c.ngx_feature_dir);
    if (baseline == nullptr || baseline->ngx_render_preset != c.ngx_render_preset)
    {
        const int pv = (c.ngx_render_preset == 0 ||
                        (c.ngx_render_preset >= 5 && c.ngx_render_preset <= 15))
                           ? c.ngx_render_preset
                           : 0;
        add(S, "NgxRenderPreset", std::to_string(pv));
    }
    if (baseline == nullptr || baseline->fb_frame_gen != c.fb_frame_gen)
        add(S, "FbFrameGen", c.fb_frame_gen ? "1" : "0");
    if (baseline == nullptr || baseline->fb_frame_gen_backend != c.fb_frame_gen_backend)
        add(S, "FbFrameGenBackend", kFgBackendStr[std::clamp(c.fb_frame_gen_backend, 0, 3)]);
    if (baseline == nullptr ||
        baseline->ngx_dlssg_mode != c.ngx_dlssg_mode ||
        effective_ngx_dlssg_dynamic_fps(baseline->ngx_dlssg_mode, baseline->ngx_dlssg_dynamic_target_fps) !=
            effective_ngx_dlssg_dynamic_fps(c.ngx_dlssg_mode, c.ngx_dlssg_dynamic_target_fps))
        add(S, "NgxDlssgMode", format_ngx_dlssg_mode(c.ngx_dlssg_mode, c.ngx_dlssg_dynamic_target_fps));
    if (baseline == nullptr || baseline->ngx_dlssg_render_preset != c.ngx_dlssg_render_preset)
        add(S, "NgxDlssgRenderPreset", std::to_string(std::clamp(c.ngx_dlssg_render_preset, 0, 3)));
    if (baseline == nullptr ||
        baseline->xefg_mode != c.xefg_mode ||
        effective_ngx_dlssg_dynamic_fps(baseline->xefg_mode, baseline->xefg_dynamic_target_fps) !=
            effective_ngx_dlssg_dynamic_fps(c.xefg_mode, c.xefg_dynamic_target_fps))
        add(S, "XeFgMode", format_ngx_dlssg_mode(c.xefg_mode, c.xefg_dynamic_target_fps));
    if (baseline == nullptr || baseline->xefg_backend != c.xefg_backend)
        add(S, "XeFgBackend", kXeFgBackendStr[std::clamp(c.xefg_backend, 0, 4)]);
    if (baseline == nullptr || baseline->xefg_model != c.xefg_model)
        add(S, "XeFgModel", xefg_model_idx_to_str(std::clamp(c.xefg_model, 0, 2)));
    if (baseline == nullptr || baseline->xefg_clean_ui != c.xefg_clean_ui)
        add(S, "XeFgCleanUi", c.xefg_clean_ui ? "1" : "0");
    if (baseline == nullptr || baseline->xefg_sharp != c.xefg_sharp)
        add(S, "XeFgSharp", c.xefg_sharp ? "1" : "0");
    if (baseline == nullptr || baseline->xefg_async_compute != c.xefg_async_compute)
        add(S, "XeFgAsyncCompute", c.xefg_async_compute ? "1" : "0");
    if (baseline == nullptr || baseline->xefg_soft_low_latency != c.xefg_soft_low_latency)
        add(S, "XeFgSoftLowLatency", c.xefg_soft_low_latency ? "1" : "0");
    if (baseline == nullptr || baseline->ffx_frame_gen_hudless != c.ffx_frame_gen_hudless)
        add(S, "FfxFrameGenHudless", c.ffx_frame_gen_hudless ? "1" : "0");
    if (baseline == nullptr || baseline->ffx_fg_direct_dispatch != c.ffx_fg_direct_dispatch)
        add(S, "FfxFgDirectDispatch", c.ffx_fg_direct_dispatch ? "1" : "0");
    if (baseline == nullptr || baseline->fb_low_latency != c.fb_low_latency)
        add(S, "FbLowLatency", kLlStr[std::clamp(c.fb_low_latency, 0, 2)]);
    if (baseline == nullptr || baseline->fb_low_latency_backend != c.fb_low_latency_backend)
        add(S, "FbLowLatencyBackend", kBackendStr[std::clamp(c.fb_low_latency_backend, 0, 2)]);
    if (baseline == nullptr || baseline->fb_pq_chain != c.fb_pq_chain)
        add(S, "FbPqChain", c.fb_pq_chain ? "1" : "0");
    if (baseline == nullptr || baseline->fb_transparent_jitter != c.fb_transparent_jitter)
        add(S, "FbTransparentJitter", c.fb_transparent_jitter ? "1" : "0");
    if (baseline == nullptr ||
        baseline->fb_outline_width_auto != c.fb_outline_width_auto ||
        (!c.fb_outline_width_auto && !float_near(baseline->fb_outline_width_scale, c.fb_outline_width_scale)))
    {
        if (c.fb_outline_width_auto)
        {
            add(S, "FbOutlineWidthScale", "auto");
        }
        else
        {
            char obuf[32] {};
            std::snprintf(obuf, sizeof(obuf), "%.2f", std::clamp(c.fb_outline_width_scale, 0.25f, 4.0f));
            add(S, "FbOutlineWidthScale", obuf);
        }
    }
    if (baseline == nullptr ||
        baseline->fb_outline_z_offset_auto != c.fb_outline_z_offset_auto ||
        (!c.fb_outline_z_offset_auto && !float_near(baseline->fb_outline_z_offset_scale, c.fb_outline_z_offset_scale)))
    {
        if (c.fb_outline_z_offset_auto)
        {
            add(S, "FbOutlineZOffsetScale", "auto");
        }
        else
        {
            char zbuf[32] {};
            std::snprintf(zbuf, sizeof(zbuf), "%.2f", std::clamp(c.fb_outline_z_offset_scale, 0.25f, 8.0f));
            add(S, "FbOutlineZOffsetScale", zbuf);
        }
    }

    if (baseline == nullptr || baseline->fb_nameplate_split != c.fb_nameplate_split)
        add(S, "FbNameplateOverlaySplit", c.fb_nameplate_split ? "1" : "0");
    if (baseline == nullptr || baseline->fb_nameplate_hires != c.fb_nameplate_hires)
        add(S, "FbNameplateOverlayHiRes", c.fb_nameplate_hires ? "1" : "0");
    if (baseline == nullptr || baseline->ffx_non_linear != c.ffx_non_linear)
        add(S, "FfxNonLinear", c.ffx_non_linear ? "1" : "0");
    if (baseline == nullptr || baseline->fb_use_reactive_mask != c.fb_use_reactive_mask)
        add(S, "FbUseReactiveMask", c.fb_use_reactive_mask ? "1" : "0");
    if (baseline == nullptr || !float_near(baseline->fb_motion_scale, c.fb_motion_scale))
    {
        char fbuf[32] {};
        std::snprintf(fbuf, sizeof(fbuf), "%.2f", std::clamp(c.fb_motion_scale, 0.0f, 4.0f));
        add(S, "FbMotionScale", fbuf);
    }
    if (baseline == nullptr || baseline->ffx_antilag2_max_fps != c.ffx_antilag2_max_fps)
        add(S, "FfxAntiLag2MaxFps", std::to_string(std::clamp(c.ffx_antilag2_max_fps, 0, 1000)));
    if (baseline == nullptr || baseline->fb_osd_show_fps != c.fb_osd_show_fps)
        add(S, "FbOsdShowFps", c.fb_osd_show_fps ? "1" : "0");
    if (baseline == nullptr || baseline->fb_osd_fps_corner != c.fb_osd_fps_corner)
    {
        const int corner = std::clamp(c.fb_osd_fps_corner, 0, 4);
        add(S, "FbOsdFpsCorner", corner == 0 ? "auto" : std::to_string(corner));
    }
    if (baseline == nullptr || baseline->fb_osd_fps_compact != c.fb_osd_fps_compact)
        add(S, "FbOsdFpsCompact", c.fb_osd_fps_compact ? "1" : "0");
    if (baseline == nullptr || baseline->fb_osd_fps_locked != c.fb_osd_fps_locked)
        add(S, "FbOsdFpsLocked", c.fb_osd_fps_locked ? "1" : "0");
    if (baseline == nullptr || !float_near(baseline->fb_osd_fps_alpha, c.fb_osd_fps_alpha))
    {
        char abuf[32] {};
        std::snprintf(abuf, sizeof(abuf), "%.2f", std::clamp(c.fb_osd_fps_alpha, 0.0f, 1.0f));
        add(S, "FbOsdFpsAlpha", abuf);
    }
    if (baseline == nullptr || baseline->fb_osd_update_ms != c.fb_osd_update_ms)
        add(S, "FbOsdUpdateMs", std::to_string(std::clamp(c.fb_osd_update_ms, 100, 2000)));
    if (baseline == nullptr || baseline->log_level != c.log_level)
        add("Log", "level", kLogLv[std::clamp(c.log_level, 0, 4)]);

    return edits;
}

} // namespace bridge_osd_logic
