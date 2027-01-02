#pragma once

// XeFgConfig.h —— 原生 XeFG（dlssg-to-xefg）后端的纯逻辑配置与显卡架构分类层。
// 零 Win32 / D3D 依赖，供运行期（XeFgNative / XeFgSwapChain）与单测（XeFgNativeTest）共用。

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>

namespace xefg_native
{

enum class BackendMode : std::uint8_t
{
    Auto = 0,
    WmmaAmd = 1,    // AMD RX 7000 (RDNA3/3.5) / RX 9000 (RDNA4) -> WMMA (AMD)
    Dp4aAmd = 2,    // AMD RX 6000 (RDNA2) -> DP4a (AMD)
    CudaNvidia = 3, // NVIDIA -> Cuda (Nvidia)
    Stock = 4,      // Stock XeFG shaders (DLSSG_TO_XEFG_PORT=0)
};

struct Config
{
    std::wstring dll_dir;             // 空=自动探测（<BridgeDir>/XeFG -> <BridgeDir>/Streamline -> <BridgeDir>）
    BackendMode backend = BackendMode::Auto;
    std::string wmma_layout;          // 空=自动（RDNA3->rdna3, RDNA4->rdna4），或显式 rdna3/rdna4
    std::string model;                // 空=默认(18)，或 18/17（build-37 已移除 16/15）
    bool clean_ui = false;
    bool sharp = true;                // 默认 1（与 dlssg-to-xefg 内置 Sharp blend 默认行为一致）；0 显式关闭
    std::string tweaks;               // 空=默认，或 0/1
    bool async_compute = true;        // 独立异步计算队列（AMD/Intel=HIGH，NVIDIA=NORMAL，失败自动静默回退 DIRECT）
    bool soft_low_latency = true;     // 独立热开关：无原生低延迟时（如 AMD XeFG）启用帧首纯软件低延迟（方案 2）
    bool low_latency_enabled = true;  // 跟随 Bridge FbLowLatency != Off
    bool low_latency_boost = false;   // 跟随 Bridge FbLowLatency == Boost
    int low_latency_backend = 0;      // 0=auto, 1=native(Anti-Lag 2), 2=ngx(Reflex)
    std::uint32_t antilag2_max_fps = 0u;
    std::uint32_t dynamic_target_fps = 0u;
};

struct GpuInfo
{
    std::uint32_t vendor_id = 0u;
    std::uint32_t device_id = 0u;
    std::string description;
    BackendMode selected_mode = BackendMode::Auto;
    std::string mode_label = "Auto";
    std::string detected_arch = "Unknown";
    std::string auto_wmma_layout; // "rdna4" | "rdna3" | ""
};

inline std::string to_lower_ascii(std::string s)
{
    for (char &c : s)
    {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

inline bool contains_any_ascii(const std::string &haystack_lower,
                               std::initializer_list<const char *> needles) noexcept
{
    for (const char *n : needles)
    {
        if (haystack_lower.find(n) != std::string::npos)
            return true;
    }
    return false;
}

inline bool is_ascii_space_w(wchar_t c) noexcept
{
    return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n';
}

inline wchar_t to_lower_ascii_w(wchar_t c) noexcept
{
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
}

inline bool span_equals_ascii_ci(const wchar_t *begin, const wchar_t *end, const char *lit) noexcept
{
    const wchar_t *p = begin;
    while (p < end && *lit != '\0')
    {
        if (to_lower_ascii_w(*p) != static_cast<wchar_t>(static_cast<unsigned char>(*lit)))
            return false;
        ++p;
        ++lit;
    }
    return p == end && *lit == '\0';
}

inline void trim_wide_span(const wchar_t *raw, const wchar_t *&out_begin, const wchar_t *&out_end) noexcept
{
    const wchar_t *b = raw;
    while (*b != L'\0' && is_ascii_space_w(*b))
        ++b;
    const wchar_t *e = b;
    while (*e != L'\0')
        ++e;
    while (e > b && is_ascii_space_w(*(e - 1)))
        --e;
    out_begin = b;
    out_end = e;
}

inline bool parse_backend_mode(const wchar_t *raw, BackendMode &out) noexcept
{
    if (raw == nullptr)
        return false;
    const wchar_t *b = nullptr;
    const wchar_t *e = nullptr;
    trim_wide_span(raw, b, e);
    if (b == e || span_equals_ascii_ci(b, e, "auto"))
    {
        out = BackendMode::Auto;
        return true;
    }
    if (span_equals_ascii_ci(b, e, "wmma"))
    {
        out = BackendMode::WmmaAmd;
        return true;
    }
    if (span_equals_ascii_ci(b, e, "dp4a"))
    {
        out = BackendMode::Dp4aAmd;
        return true;
    }
    if (span_equals_ascii_ci(b, e, "cuda"))
    {
        out = BackendMode::CudaNvidia;
        return true;
    }
    if (span_equals_ascii_ci(b, e, "stock"))
    {
        out = BackendMode::Stock;
        return true;
    }
    return false;
}

inline const char *backend_mode_to_key(BackendMode m) noexcept
{
    switch (m)
    {
    case BackendMode::WmmaAmd:    return "wmma";
    case BackendMode::Dp4aAmd:    return "dp4a";
    case BackendMode::CudaNvidia: return "cuda";
    case BackendMode::Stock:      return "stock";
    case BackendMode::Auto:
    default:                      return "auto";
    }
}

inline bool parse_model_string(const wchar_t *raw, std::string &out)
{
    if (raw == nullptr)
    {
        out.clear();
        return true;
    }
    const wchar_t *b = nullptr;
    const wchar_t *e = nullptr;
    trim_wide_span(raw, b, e);
    // 2026-12-29：先用临时变量校验，非法输入不破坏调用方原 out 值（与 parse_backend_mode 契约一致）。
    std::string parsed;
    if (b == e ||
        span_equals_ascii_ci(b, e, "default") ||
        span_equals_ascii_ci(b, e, "auto") ||
        span_equals_ascii_ci(b, e, "0"))
    {
        out = parsed;
        return true;
    }
    if (span_equals_ascii_ci(b, e, "18")) parsed = "18";
    else if (span_equals_ascii_ci(b, e, "17")) parsed = "17";
    else return false;
    out = parsed;
    return true;
}

inline GpuInfo classify_gpu(std::uint32_t vendor_id, std::uint32_t device_id,
                            const std::string &desc, BackendMode override_mode)
{
    GpuInfo info {};
    info.vendor_id = vendor_id;
    info.device_id = device_id;
    info.description = desc;

    const std::string dl = to_lower_ascii(desc);

    if (vendor_id == 0x10DEu)
    {
        // 仅对含 Tensor Core 的 RTX / 数据中心卡默认启用 CUDA + WMMA；
        // GTX 10/16 与 MX/GT 等无 Tensor Core 显卡回落 Auto，避免注入不兼容的 Tensor Core 路径。
        // 2026-12-29：移除裸子串 "ada"（会误匹配 "Adapter"，如 NVIDIA GRID Virtual Display Adapter），
        // 改为明确架构词 "ada generation" / "ada lovelace"。
        const bool is_non_tensor_nv = contains_any_ascii(dl, { "gtx", " mx", "geforce mx", "gt " });
        const bool is_rtx_tensor_nv =
            !is_non_tensor_nv &&
            (contains_any_ascii(dl, { "rtx", "titan rtx", "quadro rtx", "ada generation", "ada lovelace", "blackwell",
                                      "a100", "h100", "h200", "b100", "b200", "l40", "l4",
                                      "a40", "a10", "a6000", "a5000", "a4000", "a2000" }) ||
             (dl.empty() && (((device_id >= 0x1E00u && device_id <= 0x1F7Fu) &&
                              device_id != 0x1F09u && device_id != 0x1F0Au && device_id != 0x1F0Bu) ||
                             device_id >= 0x2200u)));
        if (is_rtx_tensor_nv)
        {
            info.detected_arch = "NVIDIA RTX";
            info.selected_mode = BackendMode::CudaNvidia;
            info.mode_label = "Cuda (Nvidia)";
        }
        else
        {
            info.detected_arch = "NVIDIA Non-RTX";
            info.selected_mode = BackendMode::Auto;
            info.mode_label = "Auto (Nvidia)";
        }
    }
    else if (vendor_id == 0x1002u)
    {
        // 2026-12-29：已知老架构 PCI ID 段（TeraScale / GCN / Polaris: 0x6xxx、0x9xxx）不走名称子串兜底，
        // 防止老卡（如 HD 7600M / RX 640）被 RDNA2/3/4 名称规则误伤。
        const bool is_known_legacy_amd_id =
            (device_id != 0u) &&
            ((device_id >= 0x6000u && device_id <= 0x6FFFu) ||
             (device_id >= 0x9000u && device_id <= 0x9FFFu));

        // RDNA4 (RX 9000 / Navi 4x): PCI 0x7550..0x759F
        const bool is_rdna4 = (device_id >= 0x7550u && device_id <= 0x759Fu) ||
                              (!is_known_legacy_amd_id &&
                               contains_any_ascii(dl, { "rx 9", "9070", "9060", "9080", "9090", "rdna 4", "rdna4" }));
        // RDNA3 / RDNA3.5 (RX 7000 / Navi 3x / Phoenix / Strix / Krackan)；避免裸 "7900"/"7800"/"7600m" 误匹配老款 HD 7000
        // 2026-12-31（对齐上游 dlssg-to-xefg WaveMatrix/NetworkPort）：0x73F0 为 Navi 33 (RDNA3)，补齐 0x1901/0x1902。
        const bool is_rdna3 = (device_id >= 0x7440u && device_id <= 0x749Fu) ||
                              device_id == 0x73F0u ||
                              device_id == 0x15BFu || device_id == 0x15C8u ||
                              device_id == 0x150Eu || device_id == 0x1586u ||
                              device_id == 0x1900u || device_id == 0x1901u ||
                              device_id == 0x1902u || device_id == 0x1114u ||
                              (!is_known_legacy_amd_id &&
                               contains_any_ascii(dl, { "rx 7", "7900 xt", "7900 gre", "7800 xt", "7700 xt",
                                                        "7600 xt", "rx 7600m", "7700s", "780m", "760m", "740m",
                                                        "890m", "880m", "860m", "840m", "820m",
                                                        "8060s", "8050s", "rdna 3", "rdna3" }));
        // RDNA2 (RX 6000 / Navi 2x / Rembrandt / Raphael / Granite Ridge / VanGogh / Sephiroth / Mendocino)；
        // 避免裸 "6950".."6400" 误匹配老款 HD 6000，并将 "rx 6" 收窄为 4 位前缀以排除 Polaris RX 640/630/620；
        // 0x73A0..0x73EF 与 0x73FF 属于 RDNA2（排除 Navi 33 0x73F0）。
        const bool is_rdna2 = (device_id >= 0x73A0u && device_id <= 0x73EFu) ||
                              device_id == 0x73FFu ||
                              (device_id >= 0x7420u && device_id <= 0x743Fu) ||
                              device_id == 0x1681u || device_id == 0x164Eu ||
                              device_id == 0x13C0u || device_id == 0x163Fu ||
                              device_id == 0x1435u || device_id == 0x1506u ||
                              (!is_known_legacy_amd_id &&
                               contains_any_ascii(dl, { "rx 69", "rx 68", "rx 67", "rx 66", "rx 65",
                                                        "rx 6400", "rx 6300",
                                                        "6950 xt", "6900 xt", "6800 xt",
                                                        "6750 xt", "6700 xt", "6650 xt", "6600 xt",
                                                        "680m", "660m", "610m", "rdna 2", "rdna2" }));

        if (is_rdna4)
        {
            info.detected_arch = "AMD RDNA4 (RX 9000)";
            info.selected_mode = BackendMode::WmmaAmd;
            info.mode_label = "WMMA (AMD)";
            info.auto_wmma_layout = "rdna4";
        }
        else if (is_rdna3)
        {
            info.detected_arch = "AMD RDNA3 (RX 7000)";
            info.selected_mode = BackendMode::WmmaAmd;
            info.mode_label = "WMMA (AMD)";
            info.auto_wmma_layout = "rdna3";
        }
        else if (is_rdna2)
        {
            info.detected_arch = "AMD RDNA2 (RX 6000)";
            info.selected_mode = BackendMode::Dp4aAmd;
            info.mode_label = "DP4a (AMD)";
        }
        else
        {
            info.detected_arch = "AMD Other";
            info.selected_mode = BackendMode::Auto;
            info.mode_label = "Auto (AMD)";
        }
    }
    else if (vendor_id == 0x8086u)
    {
        info.detected_arch = "Intel";
        info.selected_mode = BackendMode::Auto;
        info.mode_label = "Auto (Intel XMX)";
    }

    if (override_mode == BackendMode::WmmaAmd)
    {
        info.selected_mode = BackendMode::WmmaAmd;
        info.mode_label = "WMMA (AMD) [override]";
    }
    else if (override_mode == BackendMode::Dp4aAmd)
    {
        info.selected_mode = BackendMode::Dp4aAmd;
        info.mode_label = "DP4a (AMD) [override]";
    }
    else if (override_mode == BackendMode::CudaNvidia)
    {
        info.selected_mode = BackendMode::CudaNvidia;
        info.mode_label = "Cuda (Nvidia) [override]";
    }
    else if (override_mode == BackendMode::Stock)
    {
        info.selected_mode = BackendMode::Stock;
        info.mode_label = "Stock [override]";
    }

    return info;
}

// 2026-12-30（双缓冲输入零拷贝）：
// 当上游交替提供两套完全互异的 Depth / MVecs / HUDLess 共享纹理（ping-pong bank 0/1）时，
// 可跳过每帧 m_cmd_queue 快照拷贝，并改为向调用方回报上一轮另一套 bank 的 eval 围栏，
// 让下一帧 D3D11 渲染与当前帧 Async Compute 评估真并行且零 WAR/RAW 竞态；
// 任意时刻检测到单缓冲、同帧指针别名、硬件状态不满足或第 3 套未知纹理时，自动触发 flush 并安全退化。
struct InputBankKey
{
    const void *depth = nullptr;
    const void *mvecs = nullptr;
    const void *hudless = nullptr;

    bool valid() const noexcept
    {
        return depth != nullptr && mvecs != nullptr;
    }

    bool has_internal_alias() const noexcept
    {
        if (depth != nullptr && depth == mvecs)
            return true;
        if (hudless != nullptr && (hudless == depth || hudless == mvecs))
            return true;
        return false;
    }

    bool equals(const InputBankKey &other) const noexcept
    {
        return depth == other.depth && mvecs == other.mvecs && hudless == other.hudless;
    }
};

inline bool input_keys_disjoint(const InputBankKey &a, const InputBankKey &b) noexcept
{
    if (!a.valid() || !b.valid() || a.has_internal_alias() || b.has_internal_alias())
        return false;
    const void *pa[3] = { a.depth, a.mvecs, a.hudless };
    const void *pb[3] = { b.depth, b.mvecs, b.hudless };
    for (const void *x : pa)
    {
        if (!x)
            continue;
        for (const void *y : pb)
        {
            if (y && x == y)
                return false;
        }
    }
    return true;
}

struct InputBankDecision
{
    bool allow_zero_copy = false;
    bool need_flush_prev_eval = false;
    std::uint32_t bank_idx = 0u;
    std::uint64_t report_eval_fv = 0u;
};

struct InputBankTracker
{
    InputBankKey bank_keys[2] {};
    std::uint64_t bank_eval_fv[2] {};
    std::uint64_t last_submitted_eval_fv = 0u;
    int last_bank = -1;
    bool has_two_banks = false;
    bool prev_was_zero_copy = false;

    void reset() noexcept
    {
        bank_keys[0] = {};
        bank_keys[1] = {};
        bank_eval_fv[0] = 0u;
        bank_eval_fv[1] = 0u;
        last_submitted_eval_fv = 0u;
        last_bank = -1;
        has_two_banks = false;
        prev_was_zero_copy = false;
    }

    bool has_pending_zero_copy() const noexcept
    {
        return prev_was_zero_copy && last_submitted_eval_fv > 0u;
    }

    InputBankDecision evaluate(const InputBankKey &cur, bool hw_eligible) const noexcept
    {
        InputBankDecision d {};
        if (!hw_eligible || !cur.valid() || cur.has_internal_alias())
        {
            d.allow_zero_copy = false;
            d.need_flush_prev_eval = has_pending_zero_copy();
            return d;
        }

        if (last_bank < 0)
        {
            // 冷启动第 0 帧：允许零拷贝占位 bank 0，commit 仍回报 cur_final_fv，确保下一帧即便为单缓冲也零竞态。
            d.allow_zero_copy = true;
            d.need_flush_prev_eval = false;
            d.bank_idx = 0u;
            d.report_eval_fv = 0u;
            return d;
        }

        const std::uint32_t prev = static_cast<std::uint32_t>(last_bank);
        const std::uint32_t next = prev ^ 1u;
        if (!input_keys_disjoint(cur, bank_keys[prev]))
        {
            // 与上帧存在指针重叠（单缓冲或部分别名）：退化快照拷贝并先等待上帧在飞零拷贝完成。
            d.allow_zero_copy = false;
            d.need_flush_prev_eval = has_pending_zero_copy();
            return d;
        }

        if (has_two_banks &&
            (cur.depth != bank_keys[next].depth || cur.mvecs != bank_keys[next].mvecs))
        {
            // 出现第 3 套未知纹理：先 flush 旧在飞零拷贝，再按冷启动重新配对两套 bank。
            d.allow_zero_copy = true;
            d.need_flush_prev_eval = has_pending_zero_copy();
            d.bank_idx = 0u;
            d.report_eval_fv = 0u;
            return d;
        }

        // 第 1 帧确认 bank 1，或第 2+ 帧匹配 bank next（允许 hudless 动态出现/消失，前提与 prev 全异）。
        d.allow_zero_copy = true;
        d.need_flush_prev_eval = false;
        d.bank_idx = next;
        d.report_eval_fv = bank_eval_fv[prev];
        return d;
    }

    std::uint64_t commit_zero_copy(
        const InputBankDecision &d,
        const InputBankKey &cur,
        std::uint64_t cur_final_fv) noexcept
    {
        if (d.need_flush_prev_eval || (has_two_banks && d.report_eval_fv == 0u && d.bank_idx == 0u))
            reset();

        if (last_bank < 0)
        {
            bank_keys[0] = cur;
            bank_eval_fv[0] = cur_final_fv;
            last_submitted_eval_fv = cur_final_fv;
            last_bank = 0;
            has_two_banks = false;
            prev_was_zero_copy = (cur_final_fv > 0u);
            return cur_final_fv;
        }

        const std::uint32_t b = d.bank_idx & 1u;
        const bool was_probing_second = (!has_two_banks && static_cast<int>(b) != last_bank);
        bank_keys[b] = cur;
        bank_eval_fv[b] = cur_final_fv;
        last_submitted_eval_fv = cur_final_fv;
        prev_was_zero_copy = (cur_final_fv > 0u);
        if (was_probing_second)
            has_two_banks = true;
        last_bank = static_cast<int>(b);

        if (!has_two_banks)
            return cur_final_fv;
        return (d.report_eval_fv > 0u) ? d.report_eval_fv : cur_final_fv;
    }

    void commit_snapshot() noexcept
    {
        reset();
    }
};

// 解析上游 dlssg-to-xefg 同源开关环境变量值，严格对齐上游 Settings::Switch
// （dlssg-to-xefg Settings.cpp: value->front() != '0'）：
// 空指针/空串返回 -1（沿用上游默认），首字符为 '0' 返回 0，其余非空串返回 1；零堆分配。
inline int parse_xefg_env_switch(const char *raw) noexcept
{
    if (!raw || raw[0] == '\0')
        return -1;
    return (raw[0] == '0') ? 0 : 1;
}

// 判断上游 dlssg-to-xefg (FrameGenerator.cpp:1110-1119 & Plugin.cpp:69,99-110) 当前配置是否会消费 DLSSG.HUDLess：
//   - 若外部显式设置 DLSSG_TO_XEFG_UI_INTERPOLATION=0（uiInterpolation=false），上游进入
//     XEFGD_UI_MODE_BACKBUFFER_HUDLESS，必须保留 HUDLess；
//   - 否则 uiInterpolation=true，上游丢弃 hudless，仅在 cleanUi = (clean_ui && sharp) 时
//     以 bare 传给 CaptureCentre（XeFgNative 始终显式设置 CLEAN_UI/SHARP 覆盖 TWEAKS 默认）；
//     其余情况（默认 XeFgCleanUi=0）上游完全忽略 HUDLess，可跳过捕获。
inline bool should_capture_hudless_for_xefg(
    bool clean_ui,
    bool sharp,
    const char *ui_interp_env) noexcept
{
    const int ui_interp = parse_xefg_env_switch(ui_interp_env);
    if (ui_interp == 0)
        return true;
    return clean_ui && sharp;
}

// 2027-01-02（XeFG + AMD Anti-Lag 2 冲突治理）：XeFG 模式下低延迟后端选择策略。
//   - AMD GPU（0x1002）：跳过 DX12 Anti-Lag 2 初始化（DX11 回退路径另按 XeFG 交换链实际接管态动态屏蔽，
//     避免建链失败回退原生 DX11 时永久锁死）。实机验证 AMD Anti-Lag 2 会在 Present 内插队忙等/等待，
//     与 XeFgSwapChain 独立异步呈现线程冲突；且用户需在 Adrenalin 面板关闭 Radeon Anti-Lag。
//   - NVIDIA GPU（0x10DE）：遵循 low_latency_enabled 与 backend（0=auto / 2=ngx）启用原生 Reflex。
//   - 其余显卡：不启用。
enum class LowLatencyAction : std::uint8_t
{
    None = 0,
    InitNvReflex = 1,
    SkipAmdAntiLag = 2,
};

inline constexpr LowLatencyAction select_xefg_low_latency_action(
    bool low_latency_enabled,
    int low_latency_backend,
    std::uint32_t vendor_id) noexcept
{
    if (vendor_id == 0x1002u)
        return LowLatencyAction::SkipAmdAntiLag;
    if (!low_latency_enabled)
        return LowLatencyAction::None;
    const bool want_nv = (low_latency_backend == 2) ||
                         (low_latency_backend == 0 && vendor_id == 0x10DEu);
    if (want_nv && vendor_id == 0x10DEu)
        return LowLatencyAction::InitNvReflex;
    return LowLatencyAction::None;
}

} // namespace xefg_native
