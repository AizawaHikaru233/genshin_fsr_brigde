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
    std::string model;                // 空=默认(18)，或 18/17/16/15
    bool clean_ui = false;
    bool sharp = true;                // 默认 1（与 dlssg-to-xefg 内置 Sharp blend 默认行为一致）；0 显式关闭
    std::string tweaks;               // 空=默认，或 0/1
    bool async_compute = true;        // 独立异步计算队列（AMD/Intel=HIGH，NVIDIA=NORMAL，失败自动静默回退 DIRECT）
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
    else if (span_equals_ascii_ci(b, e, "16")) parsed = "16";
    else if (span_equals_ascii_ci(b, e, "15")) parsed = "15";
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
             (dl.empty() && ((device_id >= 0x1E00u && device_id <= 0x1F7Fu) || device_id >= 0x2200u)));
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
        const bool is_rdna3 = (device_id >= 0x7440u && device_id <= 0x749Fu) ||
                              device_id == 0x15BFu || device_id == 0x15C8u ||
                              device_id == 0x150Eu || device_id == 0x1586u ||
                              device_id == 0x1900u || device_id == 0x1114u ||
                              (!is_known_legacy_amd_id &&
                               contains_any_ascii(dl, { "rx 7", "7900 xt", "7900 gre", "7800 xt", "7700 xt",
                                                        "7600 xt", "rx 7600m", "7700s", "780m", "760m", "740m",
                                                        "890m", "880m", "860m", "840m", "820m",
                                                        "8060s", "8050s", "rdna 3", "rdna3" }));
        // RDNA2 (RX 6000 / Navi 2x / Rembrandt / Raphael / Granite Ridge / VanGogh / Sephiroth / Mendocino)；
        // 避免裸 "6950".."6400" 误匹配老款 HD 6000，并将 "rx 6" 收窄为 4 位前缀以排除 Polaris RX 640/630/620
        const bool is_rdna2 = (device_id >= 0x73A0u && device_id <= 0x73FFu) ||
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

} // namespace xefg_native
