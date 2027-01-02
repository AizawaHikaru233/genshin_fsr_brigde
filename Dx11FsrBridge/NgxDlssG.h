#pragma once

// NgxDlssG.h —— NVIDIA NGX DLSS-G（帧生成）Phase 1 的纯逻辑层与运行期接口。
//
// 2026-12-20（Stage B）：
//   1) 纯逻辑层全部 inline，仅依赖标准 C++ 头（零 D3D / Win32 / Streamline 依赖），供
//      生产运行期（NgxDlssG.cpp）与单测（NgxDlssGTest.cpp）共用，避免两份逻辑漂移；
//   2) NGX OFF / DLSSG OFF 等 4 构型均可 include 本头；
//   3) 运行期 API 仅在 DX11FSRBRIDGE_ENABLE_NGX && DX11FSRBRIDGE_ENABLE_DLSSG 下声明，
//      与其他模块通过回调解耦，不引用其他模块的符号。
//
// 证据口径（2026-12-20 实测；2026-12-23 按官方规范放开 MFG）：
//   - Streamline v2.14.16 拒绝 numFramesToGenerate=0（eErrorInvalidParameter 25）；
//     eOff / eDynamic 恒传 1，eOn 可传 1..numFramesToGenerateMax（对应 2x..6x），
//     动态 MFG 由 mode=eDynamic + dynamicTargetFrameRate 控制；
//   - 8 对真实 DXGI 同族格式经探针 Debug Layer 0 error / diff_bytes=0 验证。

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <string>

#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
#include <d3d11.h>
#include <wrl/client.h>
#include "XeFg/XeFgConfig.h"
#endif

namespace ngx_dlssg
{

// ---- 配置模式（NgxDlssgMode=2x/3x..6x/dynamic[/FPS]，兼容数字 0/1/2x/on）----
enum class Mode : std::uint8_t
{
    Off = 0,
    On = 1,
    Dynamic = 2,
};

struct ModeParseResult
{
    Mode mode = Mode::Off;
    std::uint32_t num_frames_to_generate = 1;
    std::uint32_t dynamic_target_fps = 0;
    bool invalid = false;
};

// 仅匹配 6 个纯 ASCII 空白字符，避免 std::iswspace 受 C locale 影响或放行全角空白。
inline constexpr bool is_ascii_space(wchar_t ch) noexcept
{
    return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n' || ch == L'\v' || ch == L'\f';
}

// ASCII 大小写无关比较（[first, last) 与以 NUL 结尾的纯 ASCII 字面量）。
inline bool span_equals_ascii_ci(const wchar_t *buf, std::size_t first, std::size_t last,
                                 const wchar_t *literal) noexcept
{
    std::size_t i = first;
    std::size_t j = 0;
    while (i < last && literal[j] != L'\0')
    {
        wchar_t c = buf[i];
        if (c >= L'A' && c <= L'Z')
            c = static_cast<wchar_t>(c - L'A' + L'a');
        if (c != literal[j])
            return false;
        ++i;
        ++j;
    }
    return i == last && literal[j] == L'\0';
}

// 去掉两侧 ASCII 空白后的区间；空指针/空区间返回 false。
// 截断态（count >= buf_cap）只读 [0, buf_cap-1)，避免越界（对齐 NgxReflex::trimmed_span）。
inline bool trimmed_span(const wchar_t *buf, std::size_t count, std::size_t buf_cap,
                         std::size_t &first, std::size_t &last) noexcept
{
    if (buf == nullptr || buf_cap == 0)
        return false;
    std::size_t len = count;
    if (len >= buf_cap)
        len = buf_cap - 1;
    first = 0;
    last = len;
    while (first < last && is_ascii_space(buf[first]))
        ++first;
    while (last > first && is_ascii_space(buf[last - 1]))
        --last;
    return first < last;
}

// 解析 NgxDlssg：
//   - 缺键由调用方用默认值 L"off" 传入 → 合法 Off；
//   - 显式空串 / 全空白 / 非法 token / 超长截断（count >= buf_cap - 1）/ 缺 NUL → invalid=true + Off；
//   - 接受（trim + ASCII 大小写无关）：off/0、on/1/2x、3x/4x/5x/6x、dynamic、dynamic:<FPS>(30..1000)。
inline ModeParseResult parse_mode(const wchar_t *buf, std::size_t count, std::size_t buf_cap) noexcept
{
    ModeParseResult result {};
    if (buf == nullptr || buf_cap < 3 || count == 0 || count >= buf_cap - 1)
    {
        result.invalid = true;
        return result;
    }
    if (buf[count] != L'\0')
    {
        result.invalid = true;
        return result;
    }
    std::size_t first = 0;
    std::size_t last = 0;
    if (!trimmed_span(buf, count, buf_cap, first, last))
    {
        result.invalid = true;
        return result;
    }
    if (span_equals_ascii_ci(buf, first, last, L"off") ||
        span_equals_ascii_ci(buf, first, last, L"0"))
    {
        result.mode = Mode::Off;
        return result;
    }
    if (span_equals_ascii_ci(buf, first, last, L"on") ||
        span_equals_ascii_ci(buf, first, last, L"1") ||
        span_equals_ascii_ci(buf, first, last, L"2x"))
    {
        result.mode = Mode::On;
        result.num_frames_to_generate = 1;
        return result;
    }
    if (span_equals_ascii_ci(buf, first, last, L"3x"))
    {
        result.mode = Mode::On;
        result.num_frames_to_generate = 2;
        return result;
    }
    if (span_equals_ascii_ci(buf, first, last, L"4x"))
    {
        result.mode = Mode::On;
        result.num_frames_to_generate = 3;
        return result;
    }
    if (span_equals_ascii_ci(buf, first, last, L"5x"))
    {
        result.mode = Mode::On;
        result.num_frames_to_generate = 4;
        return result;
    }
    if (span_equals_ascii_ci(buf, first, last, L"6x"))
    {
        result.mode = Mode::On;
        result.num_frames_to_generate = 5;
        return result;
    }
    if (span_equals_ascii_ci(buf, first, last, L"dynamic"))
    {
        result.mode = Mode::Dynamic;
        result.num_frames_to_generate = 1;
        result.dynamic_target_fps = 0;
        return result;
    }
    // dynamic:<FPS>：冒号后必须是纯 ASCII 数字、禁止前导零，且范围在 [30, 1000]。
    std::size_t colon = first;
    while (colon < last && buf[colon] != L':')
        ++colon;
    if (colon < last && span_equals_ascii_ci(buf, first, colon, L"dynamic") && colon + 1 < last)
    {
        const std::size_t dig_first = colon + 1;
        if (buf[dig_first] != L'0' || (last - dig_first) == 1)
        {
            std::uint32_t val = 0;
            bool ok = true;
            for (std::size_t i = dig_first; i < last; ++i)
            {
                const wchar_t c = buf[i];
                if (c < L'0' || c > L'9')
                {
                    ok = false;
                    break;
                }
                val = val * 10u + static_cast<std::uint32_t>(c - L'0');
                if (val > 1000u)
                {
                    ok = false;
                    break;
                }
            }
            if (ok && val >= 30u && val <= 1000u)
            {
                result.mode = Mode::Dynamic;
                result.num_frames_to_generate = 1;
                result.dynamic_target_fps = val;
                return result;
            }
        }
    }
    result.mode = Mode::Off;
    result.num_frames_to_generate = 1;
    result.dynamic_target_fps = 0;
    result.invalid = true;
    return result;
}

// ---- 2026-12-27（DLSS-G 帧生成渲染预设）：纯逻辑解析与 NVAPI DRS 覆写 ----
// 实机 nvngx_dlssg.dll 310.9.16.0 反汇编证据：
//   - DLSSGDRSKeys::ReadValuesFromDRSImpl 一次性经 NvAPI_DRS_GetSetting(0x73BF8338)
//     读取 DRS 键 0x10E41DF1（NVDRS_SETTING_V1，sizeof=0x3020，version=0x00013020，
//     settingLocation=+0x100C，u32CurrentValue=+0x201C）；
//   - EndpointConfiguration::ApplyRenderPreset 支持 0=跟随驱动 / 1=A(关 UI 重组) /
//     2=B(开 UI 重组) / 3=C(FG Lite 高性能轻量模式)。
inline constexpr std::uint32_t kNvApiIdDrsGetSetting = 0x73BF8338u;
inline constexpr std::uint32_t kDrsIdDlssFgRenderPreset = 0x10E41DF1u;
inline constexpr std::uint32_t kNvDrsSettingV1Version = 0x00013020u;
inline constexpr int kDlssgRenderPresetMin = 0;
inline constexpr int kDlssgRenderPresetMax = 3;

struct RenderPresetParseResult
{
    int preset = 0;
    bool invalid = false;
};

inline constexpr int sanitize_render_preset(int v) noexcept
{
    return (v >= kDlssgRenderPresetMin && v <= kDlssgRenderPresetMax) ? v : 0;
}

inline constexpr const char *render_preset_label(int preset) noexcept
{
    switch (preset)
    {
    case 1: return "A";
    case 2: return "B";
    case 3: return "C";
    default: return "default";
    }
}

inline RenderPresetParseResult parse_render_preset(const wchar_t *buf, std::size_t count,
                                                   std::size_t buf_cap) noexcept
{
    RenderPresetParseResult result {};
    if (buf == nullptr || (buf_cap > 0 && count >= buf_cap - 1))
    {
        result.invalid = true;
        return result;
    }
    std::size_t begin = 0;
    std::size_t end = count;
    while (begin < end && (buf[begin] == L' ' || buf[begin] == L'\t'))
        ++begin;
    while (end > begin && (buf[end - 1] == L' ' || buf[end - 1] == L'\t'))
        --end;
    const std::size_t len = end - begin;
    if (len == 0)
    {
        result.invalid = true;
        return result;
    }

    auto ieq = [&](const char *lit) noexcept -> bool
    {
        std::size_t i = 0;
        while (lit[i] != '\0')
        {
            if (i >= len)
                return false;
            wchar_t ch = buf[begin + i];
            if (ch >= L'A' && ch <= L'Z')
                ch = static_cast<wchar_t>(ch - L'A' + L'a');
            if (ch != static_cast<wchar_t>(static_cast<unsigned char>(lit[i])))
                return false;
            ++i;
        }
        return i == len;
    };

    if (ieq("0") || ieq("default") || ieq("off"))
        return { 0, false };
    if (ieq("1") || ieq("a") || ieq("preset_a") || ieq("preseta"))
        return { 1, false };
    if (ieq("2") || ieq("b") || ieq("preset_b") || ieq("presetb"))
        return { 2, false };
    if (ieq("3") || ieq("c") || ieq("preset_c") || ieq("presetc"))
        return { 3, false };

    result.invalid = true;
    return result;
}

struct NvDrsSettingV1
{
    std::uint32_t version = 0u;
    std::uint16_t setting_name[2048] {};
    std::uint32_t setting_id = 0u;
    std::uint32_t setting_type = 0u;
    std::uint32_t setting_location = 0u;
    std::uint32_t is_current_predefined = 0u;
    std::uint32_t is_predefined_valid = 0u;
    std::uint8_t predefined_raw[0x1004] {};
    std::uint32_t u32_current_value = 0u;
    std::uint8_t current_tail[0x1000] {};
};

static_assert(sizeof(NvDrsSettingV1) == 0x3020u, "NVDRS_SETTING_V1 size mismatch");
static_assert(offsetof(NvDrsSettingV1, setting_location) == 0x100Cu,
              "NVDRS_SETTING_V1::settingLocation offset mismatch");
static_assert(offsetof(NvDrsSettingV1, u32_current_value) == 0x201Cu,
              "NVDRS_SETTING_V1::u32CurrentValue offset mismatch");

inline bool apply_drs_dlssg_preset_override(std::uint32_t setting_id,
                                            NvDrsSettingV1 *setting,
                                            int desired_preset) noexcept
{
    if (setting_id != kDrsIdDlssFgRenderPreset || setting == nullptr)
        return false;
    if (setting->version != kNvDrsSettingV1Version)
        return false;
    if (desired_preset < 1 || desired_preset > kDlssgRenderPresetMax)
        return false;
    setting->setting_id = kDrsIdDlssFgRenderPreset;
    setting->setting_type = 0u;     // NVDRS_DWORD_TYPE
    setting->setting_location = 0u; // NVDRS_CURRENT_PROFILE_LOCATION
    setting->is_current_predefined = 0u;
    setting->u32_current_value = static_cast<std::uint32_t>(desired_preset);
    return true;
}

// ---- 2026-12-23（官方 MFG 3x..6x 与 Dynamic MFG）：纯逻辑解析 ----
struct MfgConfig
{
    Mode mode = Mode::Off;
    std::uint32_t num_frames_to_generate = 1;
    std::uint32_t dynamic_target_fps = 0;
};

struct MfgCapabilities
{
    bool probed = false;
    std::uint32_t max_frames_to_generate = 1;
    bool dynamic_mfg_supported = false;
    bool fallback_2x_latched = false;
};

enum class MfgResolveOutcome : std::uint8_t
{
    Exact = 0,
    ClampedToMax = 1,
    FallbackDynamic = 2,
    PendingProbe2x = 3,
    FallbackLatched2x = 4,
};

struct EffectiveMfgOptions
{
    Mode mode = Mode::Off;
    std::uint32_t num_frames_to_generate = 1;
    std::uint32_t dynamic_target_fps = 0;
    MfgResolveOutcome outcome = MfgResolveOutcome::Exact;
};

// 仅当请求动态 MFG 或固定倍率 >2x 时才需要一次 slDLSSGGetState 能力探测；
// 默认 on/2x 不探测，保持零额外开销与现网行为完全等价。
inline bool mfg_needs_capability_probe(const MfgConfig &cfg) noexcept
{
    return cfg.mode == Mode::Dynamic ||
           (cfg.mode == Mode::On && cfg.num_frames_to_generate >= 2u &&
            cfg.num_frames_to_generate <= 5u);
}

// 按官方规范（ProgrammingGuideDLSS_G §6.2/§6.3）依据 slDLSSGGetState 能力把配置解析为
// 当前硬件实际可下发的有效选项：不支持时自动钳制到 max_gen 或回退 2x。
inline EffectiveMfgOptions resolve_effective_mfg(const MfgConfig &cfg,
                                                const MfgCapabilities &caps) noexcept
{
    EffectiveMfgOptions out {};
    if (cfg.mode == Mode::Off)
    {
        out.mode = Mode::Off;
        out.num_frames_to_generate = 1u;
        out.dynamic_target_fps = 0u;
        out.outcome = MfgResolveOutcome::Exact;
        return out;
    }
    if (caps.fallback_2x_latched)
    {
        out.mode = Mode::On;
        out.num_frames_to_generate = 1u;
        out.dynamic_target_fps = 0u;
        out.outcome = MfgResolveOutcome::FallbackLatched2x;
        return out;
    }
    if (cfg.mode == Mode::On)
    {
        std::uint32_t req = cfg.num_frames_to_generate;
        if (req < 1u || req > 5u)
            req = 1u;
        if (req == 1u)
        {
            out.mode = Mode::On;
            out.num_frames_to_generate = 1u;
            out.dynamic_target_fps = 0u;
            out.outcome = MfgResolveOutcome::Exact;
            return out;
        }
        if (!caps.probed)
        {
            out.mode = Mode::On;
            out.num_frames_to_generate = 1u;
            out.dynamic_target_fps = 0u;
            out.outcome = MfgResolveOutcome::PendingProbe2x;
            return out;
        }
        const std::uint32_t max_gen =
            caps.max_frames_to_generate >= 1u ? caps.max_frames_to_generate : 1u;
        out.mode = Mode::On;
        out.dynamic_target_fps = 0u;
        if (req <= max_gen)
        {
            out.num_frames_to_generate = req;
            out.outcome = MfgResolveOutcome::Exact;
        }
        else
        {
            out.num_frames_to_generate = max_gen;
            out.outcome = MfgResolveOutcome::ClampedToMax;
        }
        return out;
    }
    // 非法 Mode 枚举（强转/未初始化）保守归入 Off，避免把未知值下发给 Streamline。
    if (cfg.mode != Mode::Dynamic)
    {
        out.mode = Mode::Off;
        out.num_frames_to_generate = 1u;
        out.dynamic_target_fps = 0u;
        out.outcome = MfgResolveOutcome::Exact;
        return out;
    }
    if (!caps.probed)
    {
        out.mode = Mode::On;
        out.num_frames_to_generate = 1u;
        out.dynamic_target_fps = 0u;
        out.outcome = MfgResolveOutcome::PendingProbe2x;
        return out;
    }
    if (caps.dynamic_mfg_supported)
    {
        std::uint32_t fps = cfg.dynamic_target_fps;
        if (fps != 0u && (fps < 30u || fps > 1000u))
            fps = 0u;
        out.mode = Mode::Dynamic;
        out.num_frames_to_generate = 1u;
        out.dynamic_target_fps = fps;
        out.outcome = MfgResolveOutcome::Exact;
        return out;
    }
    out.mode = Mode::On;
    out.num_frames_to_generate = 1u;
    out.dynamic_target_fps = 0u;
    out.outcome = MfgResolveOutcome::FallbackDynamic;
    return out;
}

// 解析 OptiScaler.ini [FrameGen] FGInput：显式设为 dlssg 或 nukems（trim + ASCII 大小写无关）时返回 true。
// 2026-12-20（E2 实测）+ 2026-12-21：FGInput=dlssg|nukems 表示 OptiScaler 以桥的 Streamline v2
// DLSS-G 作为输入（StreamlineSpoofing 接管转换），用于放行非 NVIDIA 显卡透传。
// 2026-12-23：decide_precheck() 已移除对 OptiScaler.ini FG/输出/限帧的退让分支，本函数仅保留
// 作非 NVIDIA 透传判定与历史单测兼容，不再触发预检退让。
inline bool parse_optiscaler_fg_input_dlssg(const wchar_t *buf, std::size_t count,
                                            std::size_t buf_cap) noexcept
{
    if (buf == nullptr || buf_cap < 2 || count == 0 || count >= buf_cap - 1)
        return false;
    if (buf[count] != L'\0')
        return false;
    std::size_t first = 0;
    std::size_t last = 0;
    if (!trimmed_span(buf, count, buf_cap, first, last))
        return false;
    return span_equals_ascii_ci(buf, first, last, L"dlssg") ||
           span_equals_ascii_ci(buf, first, last, L"nukems");
}

// ---- 预检决策（纯函数，按下述固定优先级）----
struct PrecheckInput
{
    bool enabled = false;
    bool backend_is_ngx = false;
    bool vendor_nvidia = false;
    bool external_streamline = false;
    bool optiscaler_fg_enabled = false;
    bool optiscaler_fg_output_active = false;
    bool optiscaler_framerate_limit = false;
    bool optiscaler_fg_input_dlssg = false;
    bool runtime_files_present = false;
    bool runtime_version_match = false;
};

enum class PrecheckReason : std::uint8_t
{
    Allow = 0,
    ModeOff = 1,
    NotNgxBackend = 2,
    NonNvidiaVendor = 3,
    ExternalStreamline = 4,
    OptiscalerFg = 5,
    OptiscalerFgOutput = 6,
    OptiscalerFramerateLimit = 7,
    RuntimeMissing = 8,
    RuntimeVersionMismatch = 9,
};

struct PrecheckDecision
{
    bool allow = false;
    PrecheckReason reason = PrecheckReason::ModeOff;
};

// 优先级：
// 优先级：
// ModeOff > NotNgxBackend > (optiscaler_fg_input_dlssg == false 时) NonNvidiaVendor >
// ExternalStreamline > RuntimeMissing > RuntimeVersionMismatch > Allow
// 2026-12-20（E2 实测）+ 2026-12-21：OptiScaler 加载且 FGInput=dlssg|nukems 时，
// OptiScaler 主动以桥发出的 Streamline DLSS-G 作为输入（StreamlineSpoofing 接管），
// 故放行非 NVIDIA 显卡；仍受 ExternalStreamline 与运行时 DLL 校验约束。
// 2026-12-23：不再读取 OptiScaler.ini 的 OptiscalerFg/FgOutput/FramerateLimit 字段退让
// （避免 FGInput=auto/nofg 时残留 FGOutput=DLSSG 导致预检持续退让、停掉桥的 DLSS-G 后
// OptiScaler 菜单无法识别而无法切回的死锁）；用户若改用 OptiScaler 自有 OptiFG 或手动启用
// FGOutput=DLSSG（双 Streamline 嵌套），自行将 NgxDlssg 设为 off。
inline PrecheckDecision decide_precheck(const PrecheckInput &in) noexcept
{
    if (!in.enabled)
        return {false, PrecheckReason::ModeOff};
    if (!in.backend_is_ngx)
        return {false, PrecheckReason::NotNgxBackend};
    if (!in.vendor_nvidia && !in.optiscaler_fg_input_dlssg)
        return {false, PrecheckReason::NonNvidiaVendor};
    if (in.external_streamline)
        return {false, PrecheckReason::ExternalStreamline};
    if (!in.runtime_files_present)
        return {false, PrecheckReason::RuntimeMissing};
    if (!in.runtime_version_match)
        return {false, PrecheckReason::RuntimeVersionMismatch};
    return {true, PrecheckReason::Allow};
}

inline const char *precheck_reason_token(PrecheckReason reason) noexcept
{
    switch (reason)
    {
        case PrecheckReason::Allow:
            return "allow";
        case PrecheckReason::ModeOff:
            return "off";
        case PrecheckReason::NotNgxBackend:
            return "not_ngx";
        case PrecheckReason::NonNvidiaVendor:
            return "non_nvidia";
        case PrecheckReason::ExternalStreamline:
            return "external_streamline";
        case PrecheckReason::OptiscalerFg:
            return "optiscaler_fg";
        case PrecheckReason::OptiscalerFgOutput:
            return "optiscaler_fg_output";
        case PrecheckReason::OptiscalerFramerateLimit:
            return "optiscaler_framerate_limit";
        case PrecheckReason::RuntimeMissing:
            return "runtime_missing";
        case PrecheckReason::RuntimeVersionMismatch:
            return "runtime_version_mismatch";
        default:
            return "off";
    }
}

// ---- HUDLess 同族格式映射（Stage A 探针 ⑤：8 对真实 DXGI 格式，Debug Layer 0 error）----
// 23(R10G10B10A2_TYPELESS)->24(R10G10B10A2_UNORM), 24->24,
// 27(R8G8B8A8_TYPELESS)->28(R8G8B8A8_UNORM), 28->28, 29(R8G8B8A8_UNORM_SRGB)->28,
// 90(B8G8R8A8_TYPELESS)->87(B8G8R8A8_UNORM), 87->87, 91(B8G8R8A8_UNORM_SRGB)->87；
// 其余返回 0（跳过 HUDLess tag）。注意家族写法以 DXGI_FORMAT 枚举值为准（不引用不存在的 sRGB 名字）。
inline std::uint32_t hudless_typed_format(std::uint32_t fmt) noexcept
{
    switch (fmt)
    {
        case 23u:
            return 24u;
        case 24u:
            return 24u;
        case 27u:
            return 28u;
        case 28u:
            return 28u;
        case 29u:
            return 28u;
        case 90u:
            return 87u;
        case 87u:
            return 87u;
        case 91u:
            return 87u;
        default:
            return 0u;
    }
}

// ---- UI 源纹理 SRV 同族格式映射（2026-12-20：DLSS-G Preset B UIAlpha）----
// 原神 2D UI 离屏 RT 为 3840x2160 R8G8B8A8_TYPELESS(27)，合成前以同族 typed SRV 读取。
// 27/28/29 -> 28(R8G8B8A8_UNORM), 90/87/91 -> 87(B8G8R8A8_UNORM), 9/10 -> 10(R16G16B16A16_FLOAT)；
// 其余（含 R10G10B10A2 23/24 与 R8_UNORM 61）返回 0，拒绝为 UIAlpha 源。
inline std::uint32_t ui_src_srv_format(std::uint32_t fmt) noexcept
{
    switch (fmt)
    {
        case 27u:
            return 28u;
        case 28u:
            return 28u;
        case 29u:
            return 28u;
        case 90u:
            return 87u;
        case 87u:
            return 87u;
        case 91u:
            return 87u;
        case 9u:
            return 10u;
        case 10u:
            return 10u;
        default:
            return 0u;
    }
}

// ---- Constants 纯逻辑构造 ----
struct ConstantsInput
{
    float jitter_x = 0.0f;
    float jitter_y = 0.0f;
    float motion_scale_x = 1.0f;
    float motion_scale_y = 1.0f;
    float render_w = 1.0f;
    float render_h = 1.0f;
    float display_w = 1.0f;
    float display_h = 1.0f;
    float near_z = 0.1f;
    float far_z = 1000.0f;
    float fov_v = 1.0472f;
    bool reset = false;
    bool motion_vectors_jittered = false;
    bool motion_vectors_dilated = false;
};

struct ConstantsData
{
    float m[16] {}; // 行主序单位阵（保留供 clipToLensClip 等向后兼容）
    float camera_view_to_clip[16] {};
    float clip_to_camera_view[16] {};
    float clip_to_prev_clip[16] {};
    float prev_clip_to_clip[16] {};
    float camera_pos[3] {};
    float camera_up[3] {};
    float camera_right[3] {};
    float camera_fwd[3] {};
    bool has_real_camera = false;
    bool has_prev_reprojection = false;
    float jitter[2] {};
    float mvec_scale[2] {};
    float aspect = 1.0f;
    float near_z = 0.1f;
    float far_z = 1000.0f;
    float fov_v = 1.0472f;
    bool reset = false;
    bool motion_vectors_jittered = false;
    bool motion_vectors_dilated = false;
    bool camera_motion_included = true;
    bool depth_inverted = true; // 原神 reverse-z
    bool valid = false;
};

// 2026-12-22（DLSS-G 真实相机矩阵）：纯逻辑相机位姿与重投影矩阵构造（零 D3D/Win32/SL 依赖）。
struct CameraPoseInput
{
    bool valid = false;
    bool orthographic = false;
    std::uint64_t camera_id = 0;
    float w2c[16] {};
    float fov_v_rad = 0.0f;
    float aspect = 0.0f;
    float near_z = 0.0f;
    float far_z = 0.0f;
};

struct CameraBasis
{
    bool valid = false;
    std::uint64_t camera_id = 0;
    double pos[3] {};
    double right[3] {};
    double up[3] {};
    double fwd[3] {};
    double fov_v_rad = 0.0;
    double aspect = 1.0;
    double near_z = 0.1;
    double far_z = 1000.0;
};

struct CameraMatricesResult
{
    bool valid = false;
    bool has_prev_reprojection = false;
    float view_to_clip[16] {};
    float clip_to_view[16] {};
    float clip_to_prev_clip[16] {};
    float prev_clip_to_clip[16] {};
    float pos[3] {};
    float up[3] {};
    float right[3] {};
    float fwd[3] {};
    float near_z = 0.1f;
    float far_z = 1000.0f;
    float fov_v_rad = 1.0472f;
    float aspect = 1.0f;
};

struct CameraHistoryTracker
{
    bool has_prev = false;
    CameraBasis prev {};

    void clear() noexcept
    {
        has_prev = false;
        prev = CameraBasis {};
    }

    bool commit_if_epoch(const CameraBasis &cur, std::uint64_t captured_epoch,
                         std::uint64_t current_epoch) noexcept
    {
        if (captured_epoch != current_epoch)
            return false;
        if (!cur.valid || cur.camera_id == 0u)
        {
            clear();
            return false;
        }
        prev = cur;
        has_prev = true;
        return true;
    }

    // 2027-01-02（CO-H4-3-CAMID-RESET-01）：同尺寸切镜时供 TemporalResetTracker 触发单帧 reset；
    // 任一侧无效或 camera_id 为 0 时返回 false，避免正交/钩子未就绪/解码失败误触连续 reset。
    bool switched_from_prev(const CameraBasis &cur) const noexcept
    {
        return has_prev && prev.valid && prev.camera_id != 0u &&
               cur.valid && cur.camera_id != 0u &&
               prev.camera_id != cur.camera_id;
    }
};

inline void set_identity_4x4(float m[16]) noexcept
{
    for (int i = 0; i < 16; ++i)
        m[i] = 0.0f;
    m[0] = 1.0f;
    m[5] = 1.0f;
    m[10] = 1.0f;
    m[15] = 1.0f;
}

inline void set_identity_4x4_d(double m[16]) noexcept
{
    for (int i = 0; i < 16; ++i)
        m[i] = 0.0;
    m[0] = 1.0;
    m[5] = 1.0;
    m[10] = 1.0;
    m[15] = 1.0;
}

inline void mul_4x4_d(const double a[16], const double b[16], double out[16]) noexcept
{
    for (int r = 0; r < 4; ++r)
    {
        for (int c = 0; c < 4; ++c)
        {
            double s = 0.0;
            for (int k = 0; k < 4; ++k)
                s += a[r * 4 + k] * b[k * 4 + c];
            out[r * 4 + c] = s;
        }
    }
}

inline double dot3_d(const double a[3], const double b[3]) noexcept
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

inline void cross3_d(const double a[3], const double b[3], double out[3]) noexcept
{
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}

inline bool normalize3_d(double v[3]) noexcept
{
    const double n2 = dot3_d(v, v);
    if (!std::isfinite(n2) || n2 <= 1e-12)
        return false;
    const double inv = 1.0 / std::sqrt(n2);
    v[0] *= inv;
    v[1] *= inv;
    v[2] *= inv;
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

inline bool decode_unity_camera_basis(const CameraPoseInput &in, CameraBasis &out) noexcept
{
    out = CameraBasis {};
    if (!in.valid || in.orthographic || in.camera_id == 0u)
        return false;
    for (int i = 0; i < 16; ++i)
    {
        if (!std::isfinite(in.w2c[i]))
            return false;
    }
    if (!std::isfinite(in.fov_v_rad) || !std::isfinite(in.aspect) ||
        !std::isfinite(in.near_z) || !std::isfinite(in.far_z))
        return false;

    const double near_z = static_cast<double>(in.near_z);
    const double far_z = static_cast<double>(in.far_z);
    const double fov_v = static_cast<double>(in.fov_v_rad);
    const double aspect = static_cast<double>(in.aspect);
    if (!(near_z > 1e-4 && far_z > near_z + 1e-3 &&
          fov_v > 0.01 && fov_v < 3.13 &&
          aspect > 0.01 && aspect < 100.0))
        return false;

    // OpenGL 列主序 w2c：row0=(m0,m4,m8), row1=(m1,m5,m9), row2=(m2,m6,m10), t=(m12,m13,m14)。
    const double row0[3] = { in.w2c[0], in.w2c[4], in.w2c[8] };
    const double row1[3] = { in.w2c[1], in.w2c[5], in.w2c[9] };
    const double row2[3] = { in.w2c[2], in.w2c[6], in.w2c[10] };
    const double t[3] = { in.w2c[12], in.w2c[13], in.w2c[14] };

    double max_ortho_err = 0.0;
    const double *rows[3] = { row0, row1, row2 };
    for (int i = 0; i < 3; ++i)
    {
        for (int j = 0; j < 3; ++j)
        {
            double s = 0.0;
            for (int k = 0; k < 3; ++k)
                s += rows[k][i] * rows[k][j];
            const double target = (i == j) ? 1.0 : 0.0;
            const double err = std::fabs(s - target);
            if (err > max_ortho_err)
                max_ortho_err = err;
        }
    }
    if (!std::isfinite(max_ortho_err) || max_ortho_err > 1e-2)
        return false;

    double right[3] = { row0[0], row0[1], row0[2] };
    double up[3] = { row1[0], row1[1], row1[2] };
    double fwd[3] = { -row2[0], -row2[1], -row2[2] };
    double fwd_cross_right[3] {};
    cross3_d(fwd, right, fwd_cross_right);
    if (dot3_d(fwd_cross_right, up) <= 0.5)
        return false;

    double pos[3] = {
        -(t[0] * row0[0] + t[1] * row1[0] + t[2] * row2[0]),
        -(t[0] * row0[1] + t[1] * row1[1] + t[2] * row2[1]),
        -(t[0] * row0[2] + t[1] * row1[2] + t[2] * row2[2]),
    };

    // Gram-Schmidt 轻度正交归一化，满足 Streamline ASCD 正交基要求。
    if (!normalize3_d(right))
        return false;
    const double d_fr = dot3_d(fwd, right);
    fwd[0] -= d_fr * right[0];
    fwd[1] -= d_fr * right[1];
    fwd[2] -= d_fr * right[2];
    if (!normalize3_d(fwd))
        return false;
    cross3_d(fwd, right, up);
    if (!normalize3_d(up))
        return false;

    for (int i = 0; i < 3; ++i)
    {
        if (!std::isfinite(pos[i]) || !std::isfinite(right[i]) ||
            !std::isfinite(up[i]) || !std::isfinite(fwd[i]))
            return false;
        out.pos[i] = pos[i];
        out.right[i] = right[i];
        out.up[i] = up[i];
        out.fwd[i] = fwd[i];
    }
    out.camera_id = in.camera_id;
    out.fov_v_rad = fov_v;
    out.aspect = aspect;
    out.near_z = near_z;
    out.far_z = far_z;
    out.valid = true;
    return true;
}

inline bool build_reverse_z_proj_and_inv(double fov_v_rad, double aspect,
                                         double near_z, double far_z,
                                         double out_p[16], double out_inv[16]) noexcept
{
    const double tan_half = std::tan(fov_v_rad * 0.5);
    if (!std::isfinite(tan_half) || tan_half <= 1e-6)
        return false;
    const double fy = 1.0 / tan_half;
    const double fx = fy / aspect;
    const double q = far_z - near_z;
    const double fn = far_z * near_z;
    if (!std::isfinite(fx) || !std::isfinite(fy) || !std::isfinite(q) || !std::isfinite(fn) ||
        fx <= 1e-9 || fy <= 1e-9 || q <= 1e-9 || fn <= 1e-9)
        return false;

    for (int i = 0; i < 16; ++i)
    {
        out_p[i] = 0.0;
        out_inv[i] = 0.0;
    }
    // 行主序行向量 LH Reverse-Z（near -> 1, far -> 0）。
    out_p[0] = fx;
    out_p[5] = fy;
    out_p[10] = -near_z / q;
    out_p[11] = 1.0;
    out_p[14] = fn / q;

    out_inv[0] = 1.0 / fx;
    out_inv[5] = 1.0 / fy;
    out_inv[11] = q / fn;
    out_inv[14] = 1.0;
    out_inv[15] = 1.0 / far_z;

    for (int i = 0; i < 16; ++i)
    {
        if (!std::isfinite(out_p[i]) || !std::isfinite(out_inv[i]))
            return false;
    }
    return true;
}

inline CameraMatricesResult compute_camera_matrices(const CameraBasis &cur,
                                                    const CameraBasis *prev,
                                                    bool reset) noexcept
{
    CameraMatricesResult res {};
    set_identity_4x4(res.view_to_clip);
    set_identity_4x4(res.clip_to_view);
    set_identity_4x4(res.clip_to_prev_clip);
    set_identity_4x4(res.prev_clip_to_clip);
    res.up[1] = 1.0f;
    res.right[0] = 1.0f;
    res.fwd[2] = 1.0f;
    if (!cur.valid)
        return res;

    double p_cur[16] {};
    double p_cur_inv[16] {};
    if (!build_reverse_z_proj_and_inv(cur.fov_v_rad, cur.aspect, cur.near_z, cur.far_z,
                                      p_cur, p_cur_inv))
        return res;

    double c2p[16] {};
    double p2c[16] {};
    set_identity_4x4_d(c2p);
    set_identity_4x4_d(p2c);
    bool has_prev_reproj = false;

    if (!reset && prev != nullptr && prev->valid && prev->camera_id == cur.camera_id)
    {
        double p_prev[16] {};
        double p_prev_inv[16] {};
        if (build_reverse_z_proj_and_inv(prev->fov_v_rad, prev->aspect, prev->near_z, prev->far_z,
                                         p_prev, p_prev_inv))
        {
            const double *cur_axes[3] = { cur.right, cur.up, cur.fwd };
            const double *prev_axes[3] = { prev->right, prev->up, prev->fwd };
            const double delta[3] = {
                cur.pos[0] - prev->pos[0],
                cur.pos[1] - prev->pos[1],
                cur.pos[2] - prev->pos[2],
            };
            const double neg_delta[3] = { -delta[0], -delta[1], -delta[2] };

            double v_c2p[16] {};
            double v_p2c[16] {};
            set_identity_4x4_d(v_c2p);
            set_identity_4x4_d(v_p2c);
            for (int r = 0; r < 3; ++r)
            {
                for (int c = 0; c < 3; ++c)
                {
                    const double d = dot3_d(cur_axes[r], prev_axes[c]);
                    v_c2p[r * 4 + c] = d;
                    v_p2c[c * 4 + r] = d;
                }
                v_c2p[3 * 4 + r] = dot3_d(delta, prev_axes[r]);
                v_p2c[3 * 4 + r] = dot3_d(neg_delta, cur_axes[r]);
            }

            double tmp1[16] {};
            double tmp2[16] {};
            mul_4x4_d(p_cur_inv, v_c2p, tmp1);
            mul_4x4_d(tmp1, p_prev, c2p);
            mul_4x4_d(p_prev_inv, v_p2c, tmp2);
            mul_4x4_d(tmp2, p_cur, p2c);

            bool all_ok = true;
            for (int i = 0; i < 16; ++i)
            {
                const float fc = static_cast<float>(c2p[i]);
                const float fp = static_cast<float>(p2c[i]);
                if (!std::isfinite(c2p[i]) || !std::isfinite(p2c[i]) ||
                    !std::isfinite(fc) || !std::isfinite(fp))
                {
                    all_ok = false;
                    break;
                }
            }
            if (all_ok)
                has_prev_reproj = true;
            else
            {
                set_identity_4x4_d(c2p);
                set_identity_4x4_d(p2c);
            }
        }
    }

    for (int i = 0; i < 16; ++i)
    {
        const float vp = static_cast<float>(p_cur[i]);
        const float vi = static_cast<float>(p_cur_inv[i]);
        if (!std::isfinite(vp) || !std::isfinite(vi))
            return res;
        res.view_to_clip[i] = vp;
        res.clip_to_view[i] = vi;
        res.clip_to_prev_clip[i] = static_cast<float>(c2p[i]);
        res.prev_clip_to_clip[i] = static_cast<float>(p2c[i]);
    }
    for (int i = 0; i < 3; ++i)
    {
        res.pos[i] = static_cast<float>(cur.pos[i]);
        res.up[i] = static_cast<float>(cur.up[i]);
        res.right[i] = static_cast<float>(cur.right[i]);
        res.fwd[i] = static_cast<float>(cur.fwd[i]);
        if (!std::isfinite(res.pos[i]) || !std::isfinite(res.up[i]) ||
            !std::isfinite(res.right[i]) || !std::isfinite(res.fwd[i]))
            return res;
    }
    res.near_z = static_cast<float>(cur.near_z);
    res.far_z = static_cast<float>(cur.far_z);
    res.fov_v_rad = static_cast<float>(cur.fov_v_rad);
    res.aspect = static_cast<float>(cur.aspect);
    if (!std::isfinite(res.near_z) || !std::isfinite(res.far_z) ||
        !std::isfinite(res.fov_v_rad) || !std::isfinite(res.aspect))
        return res;
    res.has_prev_reprojection = has_prev_reproj;
    res.valid = true;
    return res;
}

inline void apply_camera_matrices(ConstantsData &cd, const CameraMatricesResult &cm) noexcept
{
    if (!cm.valid)
        return;
    for (int i = 0; i < 16; ++i)
    {
        cd.camera_view_to_clip[i] = cm.view_to_clip[i];
        cd.clip_to_camera_view[i] = cm.clip_to_view[i];
        cd.clip_to_prev_clip[i] = cm.clip_to_prev_clip[i];
        cd.prev_clip_to_clip[i] = cm.prev_clip_to_clip[i];
    }
    for (int i = 0; i < 3; ++i)
    {
        cd.camera_pos[i] = cm.pos[i];
        cd.camera_up[i] = cm.up[i];
        cd.camera_right[i] = cm.right[i];
        cd.camera_fwd[i] = cm.fwd[i];
    }
    cd.near_z = cm.near_z;
    cd.far_z = cm.far_z;
    cd.fov_v = cm.fov_v_rad;
    cd.aspect = cm.aspect;
    cd.has_real_camera = true;
    cd.has_prev_reprojection = cm.has_prev_reprojection;
}

inline constexpr float kDefaultNearZ = 0.1f;
inline constexpr float kDefaultFarZ = 1000.0f;
inline constexpr float kDefaultFovV = 1.0472f;

// 2026-12-26（DLSS-G 专属深度+运动矢量同步膨胀）：
//   Off (0/off) = 关；
//   Auto (auto, 默认) = 按 render_h / 360 四舍五入并钳制 [1, 16]（720p->2 / 1080p->3 / 1440p->4 / 4K->6）；
//   Manual (1..16) = 手动像素半径；
// 启用时内部固定同步膨胀 Depth + MV，并向 Streamline 上报 motionVectorsDilated=eTrue。
inline constexpr std::uint32_t kMaxDilateMvRadius = 16u;

enum class DilateMvMode : std::uint8_t
{
    Off = 0,
    Auto = 1,
    Manual = 2,
};

struct DilateMvParseResult
{
    DilateMvMode mode = DilateMvMode::Auto;
    std::uint32_t manual_radius = 0u;
    bool invalid = false;
};

struct DilateMvConfig
{
    DilateMvMode mode = DilateMvMode::Auto;
    std::uint32_t manual_radius = 0u;
};

inline DilateMvParseResult parse_dilate_mv(const wchar_t *buf, std::size_t count,
                                           std::size_t buf_cap) noexcept
{
    DilateMvParseResult res {};
    if (buf == nullptr || buf_cap < 2u || count == 0u || count >= buf_cap - 1u ||
        buf[count] != L'\0')
    {
        res.invalid = true;
        return res;
    }
    std::size_t first = 0u;
    std::size_t last = 0u;
    if (!trimmed_span(buf, count, buf_cap, first, last))
    {
        res.invalid = true;
        return res;
    }
    if (span_equals_ascii_ci(buf, first, last, L"auto"))
    {
        res.mode = DilateMvMode::Auto;
        res.manual_radius = 0u;
        return res;
    }
    if (span_equals_ascii_ci(buf, first, last, L"off") ||
        span_equals_ascii_ci(buf, first, last, L"0"))
    {
        res.mode = DilateMvMode::Off;
        res.manual_radius = 0u;
        return res;
    }
    std::uint32_t val = 0u;
    for (std::size_t i = first; i < last; ++i)
    {
        const wchar_t ch = buf[i];
        if (ch < L'0' || ch > L'9')
        {
            res.invalid = true;
            return res;
        }
        const std::uint32_t digit = static_cast<std::uint32_t>(ch - L'0');
        if (val > (kMaxDilateMvRadius - digit) / 10u)
        {
            res.invalid = true;
            return res;
        }
        val = val * 10u + digit;
    }
    if (val == 0u)
    {
        res.mode = DilateMvMode::Off;
        res.manual_radius = 0u;
    }
    else
    {
        res.mode = DilateMvMode::Manual;
        res.manual_radius = val;
    }
    return res;
}

inline std::uint32_t resolve_dilate_mv_radius(const DilateMvConfig &cfg,
                                              std::uint32_t render_h) noexcept
{
    if (cfg.mode == DilateMvMode::Off)
        return 0u;
    if (cfg.mode == DilateMvMode::Manual)
    {
        return (cfg.manual_radius >= 1u && cfg.manual_radius <= kMaxDilateMvRadius)
                   ? cfg.manual_radius
                   : 0u;
    }
    if (render_h == 0u)
        return 0u;
    constexpr std::uint32_t kMaxUnclampedH = kMaxDilateMvRadius * 360u;
    if (render_h >= kMaxUnclampedH)
        return kMaxDilateMvRadius;
    const std::uint32_t rounded = (render_h + 180u) / 360u;
    return rounded < 1u ? 1u : (rounded > kMaxDilateMvRadius ? kMaxDilateMvRadius : rounded);
}

// 2026-12-29（§43 3a）：角色边缘自适应膨胀纯逻辑层（与 NgxDlssGDilateHlsl.h 逐位一致）。
// 为什么不复用 mv_precision::resolved_r10_or_r16_srv_format：该函数会把未知格式兜底成 24，
// 本路径必须对不支持的原始 MV 格式严格返回 0 以回退旧两遍，避免误创建 SRV 触发设备级熔断。
inline constexpr float kDilate3aDefaultMinRelJump = 0.02f;
inline constexpr float kDilate3aDefaultSlopeMargin = 2.0f;

inline std::uint32_t dilate_raw_motion_srv_format(std::uint32_t tex_fmt) noexcept
{
    switch (tex_fmt)
    {
    case 23u: // DXGI_FORMAT_R10G10B10A2_TYPELESS
    case 24u: // DXGI_FORMAT_R10G10B10A2_UNORM
        return 24u;
    case 11u: // DXGI_FORMAT_R16G16B16A16_UNORM
        return 11u;
    default:
        return 0u;
    }
}

inline bool is_dilate_raw_motion_format(std::uint32_t tex_fmt) noexcept
{
    return dilate_raw_motion_srv_format(tex_fmt) != 0u;
}

inline bool is_finite_f32_bits(float v) noexcept
{
    std::uint32_t bits = 0u;
    std::memcpy(&bits, &v, sizeof(bits));
    return (bits & 0x7F800000u) != 0x7F800000u;
}

struct DilateBoundary3aStats
{
    std::uint64_t fg_pixels = 0;
    std::uint64_t fg_boundary_pixels = 0;
    std::uint64_t bg_modified_pixels = 0;
    std::uint64_t bg_preserved_pixels = 0;
    std::uint64_t fg_preserved_pixels = 0;
};

inline DilateBoundary3aStats dilate_mv_boundary_3a_cpu(
    const float *in_depth,
    const float *in_mv_x,
    const float *in_mv_y,
    const float *in_raw_b,
    std::uint32_t w,
    std::uint32_t h,
    std::uint32_t radius,
    float *out_depth,
    float *out_mv_x,
    float *out_mv_y,
    float min_rel_jump = kDilate3aDefaultMinRelJump,
    float slope_margin = kDilate3aDefaultSlopeMargin) noexcept
{
    DilateBoundary3aStats stats {};
    if (in_depth == nullptr || in_mv_x == nullptr || in_mv_y == nullptr ||
        in_raw_b == nullptr || out_depth == nullptr || out_mv_x == nullptr ||
        out_mv_y == nullptr || w == 0u || h == 0u)
        return stats;

    const int iw = static_cast<int>(w);
    const int ih = static_cast<int>(h);
    const int r = (radius == 0u)
                      ? 0
                      : static_cast<int>(radius > kMaxDilateMvRadius ? kMaxDilateMvRadius : radius);

    auto is_fg = [in_raw_b, w, h](int x, int y) noexcept -> bool
    {
        return in_raw_b[static_cast<std::size_t>(h - 1u - static_cast<std::uint32_t>(y)) * w +
                        static_cast<std::uint32_t>(x)] > 0.5f;
    };

    auto is_fg_boundary = [&](int x, int y) noexcept -> bool
    {
        for (int ny = -1; ny <= 1; ++ny)
        {
            const int nby = y + ny;
            if (nby < 0 || nby >= ih)
                continue;
            for (int nx = -1; nx <= 1; ++nx)
            {
                if (nx == 0 && ny == 0)
                    continue;
                const int nbx = x + nx;
                if (nbx < 0 || nbx >= iw)
                    continue;
                if (!is_fg(nbx, nby))
                    return true;
            }
        }
        return false;
    };

    for (int py = 0; py < ih; ++py)
    {
        for (int px = 0; px < iw; ++px)
        {
            const std::size_t idx =
                static_cast<std::size_t>(py) * w + static_cast<std::uint32_t>(px);
            const float d_p = in_depth[idx];

            if (is_fg(px, py))
            {
                ++stats.fg_pixels;
                if (is_fg_boundary(px, py))
                    ++stats.fg_boundary_pixels;
                out_depth[idx] = d_p;
                out_mv_x[idx] = in_mv_x[idx];
                out_mv_y[idx] = in_mv_y[idx];
                ++stats.fg_preserved_pixels;
                continue;
            }

            if (r == 0)
            {
                out_depth[idx] = d_p;
                out_mv_x[idx] = in_mv_x[idx];
                out_mv_y[idx] = in_mv_y[idx];
                ++stats.bg_preserved_pixels;
                continue;
            }

            const bool p_valid = is_finite_f32_bits(d_p);
            float bg_step_p = 0.0f;
            if (p_valid)
            {
                constexpr int kDx[4] = { -1, 1, 0, 0 };
                constexpr int kDy[4] = { 0, 0, -1, 1 };
                for (int oi = 0; oi < 4; ++oi)
                {
                    const int nbx = px + kDx[oi];
                    const int nby = py + kDy[oi];
                    if (nbx < 0 || nbx >= iw || nby < 0 || nby >= ih)
                        continue;
                    if (is_fg(nbx, nby))
                        continue;
                    const std::size_t nb_idx =
                        static_cast<std::size_t>(nby) * w + static_cast<std::uint32_t>(nbx);
                    const float d_nb = in_depth[nb_idx];
                    if (!is_finite_f32_bits(d_nb))
                        continue;
                    const float step = std::fabs(d_nb - d_p);
                    if (step > bg_step_p)
                        bg_step_p = step;
                }
            }

            bool found = false;
            float best_d = 0.0f;
            int best_qx = px;
            int best_qy = py;

            for (int dy = -r; dy <= r; ++dy)
            {
                const int qy = py + dy;
                if (qy < 0 || qy >= ih)
                    continue;
                for (int dx = -r; dx <= r; ++dx)
                {
                    if (dx == 0 && dy == 0)
                        continue;
                    const int qx = px + dx;
                    if (qx < 0 || qx >= iw)
                        continue;
                    if (!is_fg(qx, qy))
                        continue;
                    const std::size_t q_idx =
                        static_cast<std::size_t>(qy) * w + static_cast<std::uint32_t>(qx);
                    const float d_q = in_depth[q_idx];
                    if (!is_finite_f32_bits(d_q) || d_q <= 0.0f)
                        continue;
                    if (p_valid)
                    {
                        const float jump = d_q - d_p;
                        const float dist = std::sqrt(static_cast<float>(dx * dx + dy * dy));
                        const float max_dq = d_q > 1e-6f ? d_q : 1e-6f;
                        const float rel_thresh = max_dq * min_rel_jump;
                        const float slope_thresh = bg_step_p * dist * slope_margin;
                        const float thresh = rel_thresh > slope_thresh ? rel_thresh : slope_thresh;
                        if (!(jump > thresh))
                            continue;
                    }
                    if (!is_fg_boundary(qx, qy))
                        continue;
                    if (!found || d_q > best_d)
                    {
                        found = true;
                        best_d = d_q;
                        best_qx = qx;
                        best_qy = qy;
                    }
                }
            }

            if (found)
            {
                const std::size_t best_idx =
                    static_cast<std::size_t>(best_qy) * w + static_cast<std::uint32_t>(best_qx);
                out_depth[idx] = best_d;
                out_mv_x[idx] = in_mv_x[best_idx];
                out_mv_y[idx] = in_mv_y[best_idx];
                ++stats.bg_modified_pixels;
            }
            else
            {
                out_depth[idx] = d_p;
                out_mv_x[idx] = in_mv_x[idx];
                out_mv_y[idx] = in_mv_y[idx];
                ++stats.bg_preserved_pixels;
            }
        }
    }
    return stats;
}

// 2026-12-29（§43 3b）：显示像素平方距离的精确整数权重（零浮点误差，防 uint32 溢出）。
// 为什么不引入 <numeric>：保持本纯逻辑头文件最小标准库依赖，使用内联欧几里得 GCD 约分。
struct DilateDisplayDistWeights
{
    std::uint32_t wx2 = 1u;
    std::uint32_t wy2 = 1u;
};

inline constexpr std::uint32_t kDilateMaxDistWeightSq = 4194304u; // 2048^2

inline DilateDisplayDistWeights compute_dilate_display_dist_weights(
    std::uint32_t render_w, std::uint32_t render_h,
    std::uint32_t display_w, std::uint32_t display_h) noexcept
{
    if (render_w == 0u || render_h == 0u || display_w == 0u || display_h == 0u)
        return { 1u, 1u };
    const std::uint64_t num_x =
        static_cast<std::uint64_t>(display_w) * static_cast<std::uint64_t>(render_h);
    const std::uint64_t num_y =
        static_cast<std::uint64_t>(display_h) * static_cast<std::uint64_t>(render_w);
    if (num_x == num_y)
        return { 1u, 1u };

    std::uint64_t a = num_x;
    std::uint64_t b = num_y;
    while (b != 0u)
    {
        const std::uint64_t t = a % b;
        a = b;
        b = t;
    }
    std::uint64_t ux = num_x / a;
    std::uint64_t uy = num_y / a;

    constexpr std::uint64_t kMaxAxis = 2048u;
    const std::uint64_t max_u = ux > uy ? ux : uy;
    if (max_u > kMaxAxis)
    {
        const double scale = static_cast<double>(kMaxAxis) / static_cast<double>(max_u);
        long long sx = std::llround(static_cast<double>(ux) * scale);
        long long sy = std::llround(static_cast<double>(uy) * scale);
        if (sx < 1)
            sx = 1;
        else if (sx > static_cast<long long>(kMaxAxis))
            sx = static_cast<long long>(kMaxAxis);
        if (sy < 1)
            sy = 1;
        else if (sy > static_cast<long long>(kMaxAxis))
            sy = static_cast<long long>(kMaxAxis);
        ux = static_cast<std::uint64_t>(sx);
        uy = static_cast<std::uint64_t>(sy);
    }
    return { static_cast<std::uint32_t>(ux * ux), static_cast<std::uint32_t>(uy * uy) };
}

// 2026-12-29（§43 3b）：对称整数取整，供 CPU/HLSL 多层遮挡中间采样点共用同一公式。
// 1) 半整数向远离零取整满足奇对称，但在精确半整数点不满足端点互换对称；
// 2) 8 连通步进射线在极端情况下可能穿过 1px 斜向薄墙缝隙。
inline constexpr int dilate_sym_round_div(int k, int d, int steps) noexcept
{
    if (steps <= 0)
        return 0;
    const int abs_d = d >= 0 ? d : -d;
    const int mag = (2 * k * abs_d + steps) / (2 * steps);
    return d >= 0 ? mag : -mag;
}

// 2026-12-29（§43 3b-rev2）：静态强深度断层轮廓默认相对跳变阈值（15%）。
// 为什么定 0.15f：覆盖静态拱形栏杆/梁柱/屋檐对远景与天空，同时过滤光滑地面、砖缝与细小凹凸。
// 注：传入 0.0f 不禁用分支 B，而是将静态相对跳变阈值设为 0%；仅非有限或负值回退 0.15f。
inline constexpr float kDilate3bDefaultStaticRelJump = 0.15f;

// 2026-12-29（§43 3b）：最近显示像素距离前景边界点 + 多层遮挡阻断参考实现。
// 2026-12-29（§43 3b-rev2）：扩展为双来源轮廓边界（动态前景 B>0.5 ∪ 静态强深度断层）与
// 抗断崖单侧背景梯度 bg_step_p，与 kDilateMvNearest3bHlsl 保持严格一致。
// 候选排序为「显示平方距离最小 → 等距反向 Z 最大 → 行优先先到者胜出」。
inline DilateBoundary3aStats dilate_mv_nearest_3b_cpu(
    const float *in_depth,
    const float *in_mv_x,
    const float *in_mv_y,
    const float *in_raw_b,
    std::uint32_t w,
    std::uint32_t h,
    std::uint32_t radius,
    float *out_depth,
    float *out_mv_x,
    float *out_mv_y,
    float min_rel_jump = kDilate3aDefaultMinRelJump,
    float slope_margin = kDilate3aDefaultSlopeMargin,
    std::uint32_t dist_wx2 = 1u,
    std::uint32_t dist_wy2 = 1u,
    float static_rel_jump = kDilate3bDefaultStaticRelJump) noexcept
{
    DilateBoundary3aStats stats {};
    if (in_depth == nullptr || in_mv_x == nullptr || in_mv_y == nullptr ||
        in_raw_b == nullptr || out_depth == nullptr || out_mv_x == nullptr ||
        out_mv_y == nullptr || w == 0u || h == 0u)
        return stats;

    const int iw = static_cast<int>(w);
    const int ih = static_cast<int>(h);
    const int r = (radius == 0u)
                      ? 0
                      : static_cast<int>(radius > kMaxDilateMvRadius ? kMaxDilateMvRadius : radius);
    const std::uint32_t wx2 =
        (dist_wx2 == 0u)
            ? 1u
            : (dist_wx2 > kDilateMaxDistWeightSq ? kDilateMaxDistWeightSq : dist_wx2);
    const std::uint32_t wy2 =
        (dist_wy2 == 0u)
            ? 1u
            : (dist_wy2 > kDilateMaxDistWeightSq ? kDilateMaxDistWeightSq : dist_wy2);
    // 传入 0.0f 不禁用分支 B，而是将静态相对跳变阈值设为 0%；仅非有限或负值回退 0.15f。
    const float eff_static_rel_jump =
        (is_finite_f32_bits(static_rel_jump) && static_rel_jump >= 0.0f)
            ? static_rel_jump
            : kDilate3bDefaultStaticRelJump;

    auto is_fg = [in_raw_b, w, h](int x, int y) noexcept -> bool
    {
        return in_raw_b[static_cast<std::size_t>(h - 1u - static_cast<std::uint32_t>(y)) * w +
                        static_cast<std::uint32_t>(x)] > 0.5f;
    };

    auto is_fg_boundary = [&](int x, int y) noexcept -> bool
    {
        for (int ny = -1; ny <= 1; ++ny)
        {
            const int nby = y + ny;
            if (nby < 0 || nby >= ih)
                continue;
            for (int nx = -1; nx <= 1; ++nx)
            {
                if (nx == 0 && ny == 0)
                    continue;
                const int nbx = x + nx;
                if (nbx < 0 || nbx >= iw)
                    continue;
                if (!is_fg(nbx, nby))
                    return true;
            }
        }
        return false;
    };

    auto is_static_boundary = [&](int x, int y, float d_q) noexcept -> bool
    {
        const float max_dq = d_q > 1e-6f ? d_q : 1e-6f;
        const float static_thresh_q = max_dq * eff_static_rel_jump;
        for (int ny = -1; ny <= 1; ++ny)
        {
            const int nby = y + ny;
            if (nby < 0 || nby >= ih)
                continue;
            for (int nx = -1; nx <= 1; ++nx)
            {
                if (nx == 0 && ny == 0)
                    continue;
                const int nbx = x + nx;
                if (nbx < 0 || nbx >= iw)
                    continue;
                const float d_nb = in_depth[static_cast<std::size_t>(nby) * w +
                                            static_cast<std::uint32_t>(nbx)];
                if (is_finite_f32_bits(d_nb) && (d_q - d_nb) > static_thresh_q)
                    return true;
            }
        }
        return false;
    };

    auto eval_bg_axis = [&](int px, int py, float d_p, int ox, int oy) noexcept -> float
    {
        bool valid_a = false;
        float step_a = 0.0f;
        const int ax = px - ox;
        const int ay = py - oy;
        if (ax >= 0 && ax < iw && ay >= 0 && ay < ih && !is_fg(ax, ay))
        {
            const float d_nb =
                in_depth[static_cast<std::size_t>(ay) * w + static_cast<std::uint32_t>(ax)];
            if (is_finite_f32_bits(d_nb))
            {
                const float max_dnb = d_nb > 1e-6f ? d_nb : 1e-6f;
                if (!((d_nb - d_p) > max_dnb * eff_static_rel_jump))
                {
                    valid_a = true;
                    step_a = std::fabs(d_nb - d_p);
                }
            }
        }

        bool valid_b = false;
        float step_b = 0.0f;
        const int bx = px + ox;
        const int by = py + oy;
        if (bx >= 0 && bx < iw && by >= 0 && by < ih && !is_fg(bx, by))
        {
            const float d_nb =
                in_depth[static_cast<std::size_t>(by) * w + static_cast<std::uint32_t>(bx)];
            if (is_finite_f32_bits(d_nb))
            {
                const float max_dnb = d_nb > 1e-6f ? d_nb : 1e-6f;
                if (!((d_nb - d_p) > max_dnb * eff_static_rel_jump))
                {
                    valid_b = true;
                    step_b = std::fabs(d_nb - d_p);
                }
            }
        }

        if (valid_a && valid_b)
            return step_a < step_b ? step_a : step_b;
        if (valid_a)
            return step_a;
        if (valid_b)
            return step_b;
        return 0.0f;
    };

    for (int py = 0; py < ih; ++py)
    {
        for (int px = 0; px < iw; ++px)
        {
            const std::size_t idx =
                static_cast<std::size_t>(py) * w + static_cast<std::uint32_t>(px);
            const float d_p = in_depth[idx];

            if (is_fg(px, py))
            {
                ++stats.fg_pixels;
                if (is_fg_boundary(px, py))
                    ++stats.fg_boundary_pixels;
                out_depth[idx] = d_p;
                out_mv_x[idx] = in_mv_x[idx];
                out_mv_y[idx] = in_mv_y[idx];
                ++stats.fg_preserved_pixels;
                continue;
            }

            if (r == 0)
            {
                out_depth[idx] = d_p;
                out_mv_x[idx] = in_mv_x[idx];
                out_mv_y[idx] = in_mv_y[idx];
                ++stats.bg_preserved_pixels;
                continue;
            }

            const bool p_valid = is_finite_f32_bits(d_p);
            float bg_step_p = 0.0f;
            if (p_valid)
            {
                const float step_x = eval_bg_axis(px, py, d_p, 1, 0);
                const float step_y = eval_bg_axis(px, py, d_p, 0, 1);
                bg_step_p = step_x > step_y ? step_x : step_y;
            }

            bool found = false;
            std::uint32_t best_dist2 = 0u;
            float best_d = 0.0f;
            int best_qx = px;
            int best_qy = py;

            for (int dy = -r; dy <= r; ++dy)
            {
                const int qy = py + dy;
                if (qy < 0 || qy >= ih)
                    continue;
                for (int dx = -r; dx <= r; ++dx)
                {
                    if (dx == 0 && dy == 0)
                        continue;
                    const int qx = px + dx;
                    if (qx < 0 || qx >= iw)
                        continue;
                    const std::uint32_t cand_dist2 =
                        static_cast<std::uint32_t>(dx * dx) * wx2 +
                        static_cast<std::uint32_t>(dy * dy) * wy2;
                    if (found && cand_dist2 > best_dist2)
                        continue;
                    const std::size_t q_idx =
                        static_cast<std::size_t>(qy) * w + static_cast<std::uint32_t>(qx);
                    const float d_q = in_depth[q_idx];
                    if (!is_finite_f32_bits(d_q) || d_q <= 0.0f)
                        continue;
                    if (found && cand_dist2 == best_dist2 && !(d_q > best_d))
                        continue;

                    const bool q_is_fg = is_fg(qx, qy);
                    const float cand_rel_jump = q_is_fg ? min_rel_jump : eff_static_rel_jump;
                    if (p_valid)
                    {
                        const float jump = d_q - d_p;
                        const float dist = std::sqrt(static_cast<float>(dx * dx + dy * dy));
                        const float max_dq = d_q > 1e-6f ? d_q : 1e-6f;
                        const float rel_thresh = max_dq * cand_rel_jump;
                        const float slope_thresh = bg_step_p * dist * slope_margin;
                        const float thresh = rel_thresh > slope_thresh ? rel_thresh : slope_thresh;
                        if (!(jump > thresh))
                            continue;
                    }
                    const bool is_boundary =
                        q_is_fg ? is_fg_boundary(qx, qy) : is_static_boundary(qx, qy, d_q);
                    if (!is_boundary)
                        continue;

                    bool occluded = false;
                    const int adx = dx >= 0 ? dx : -dx;
                    const int ady = dy >= 0 ? dy : -dy;
                    const int steps = adx > ady ? adx : ady;
                    if (steps > 1)
                    {
                        for (int k = 1; k < steps; ++k)
                        {
                            const int ox = dilate_sym_round_div(k, dx, steps);
                            const int oy = dilate_sym_round_div(k, dy, steps);
                            const std::size_t m_idx =
                                static_cast<std::size_t>(py + oy) * w +
                                static_cast<std::uint32_t>(px + ox);
                            const float d_m = in_depth[m_idx];
                            if (is_finite_f32_bits(d_m))
                            {
                                const float max_dm = d_m > 1e-6f ? d_m : 1e-6f;
                                if ((d_m - d_q) > max_dm * min_rel_jump)
                                {
                                    occluded = true;
                                    break;
                                }
                            }
                        }
                    }
                    if (occluded)
                        continue;

                    found = true;
                    best_dist2 = cand_dist2;
                    best_d = d_q;
                    best_qx = qx;
                    best_qy = qy;
                }
            }

            if (found)
            {
                const std::size_t best_idx =
                    static_cast<std::size_t>(best_qy) * w + static_cast<std::uint32_t>(best_qx);
                out_depth[idx] = best_d;
                out_mv_x[idx] = in_mv_x[best_idx];
                out_mv_y[idx] = in_mv_y[best_idx];
                ++stats.bg_modified_pixels;
            }
            else
            {
                out_depth[idx] = d_p;
                out_mv_x[idx] = in_mv_x[idx];
                out_mv_y[idx] = in_mv_y[idx];
                ++stats.bg_preserved_pixels;
            }
        }
    }
    return stats;
}

// 2026-12-29（§43 3c）：相对显示像素速度各向同性自适应宽度默认值。
// 为什么选 2.0f 与 0.5f：对齐交接书 §4 表（v<2 零膨胀、v=4->2px、v=8->4px、4K v>=12->6px 满半径）。
// 注：vel_deadzone_px == 0.0f 表示关闭死区（v == 0.0f 仍经 max(1, ceil(0)) 保留最小 1 显示像素）。
inline constexpr float kDilate3cDefaultVelDeadzonePx = 2.0f;
inline constexpr float kDilate3cDefaultVelHalfScale = 0.5f;

// 2027-01-02（CO-VEL3C-V4-FG-CODEPTH）：同层高速前景挽救常量。
// 为什么用乘法 0.25f 与平方 400.0f：HLSL cs_5_0 fdiv 仅保证 2-ULP 精度，
// 0.25f（2^-2）零舍入误差，且直接比较 v_sq 避免 sqrt 边界 ULP 漂移。
inline constexpr int kDilate3cCoDepthRadius = 2;
inline constexpr float kDilate3cCoDepthMaxRelDiff = 0.25f;
inline constexpr float kDilate3cCoDepthMinVelPx = 20.0f;
inline constexpr float kDilate3cCoDepthMinVelSq = 400.0f;
static_assert(kDilate3cCoDepthMinVelSq == kDilate3cCoDepthMinVelPx * kDilate3cCoDepthMinVelPx,
              "kDilate3cCoDepthMinVelSq must equal kDilate3cCoDepthMinVelPx * kDilate3cCoDepthMinVelPx");

// 2027-01-01（DLSS-G 3c 固定半径特化）：
// 为什么 r=1..8 独立 8 槽缓存：RTX 4070 SUPER 离线基准实测三档分辨率（4K/1440p/1080p）
// 26 项净收益、逐位 0 diff；r>8 保持原 kDilateMvVel3cHlsl 直采分支，不进入特化表。
inline constexpr std::uint32_t kDilate3cSpecMaxRadius = 8u;

inline std::uint32_t dilate_3c_spec_slot_index(std::uint32_t radius) noexcept
{
    return (radius >= 1u && radius <= kDilate3cSpecMaxRadius) ? (radius - 1u)
                                                              : kDilate3cSpecMaxRadius;
}

inline std::uint32_t dilate_3c_spec_span(std::uint32_t radius) noexcept
{
    return (radius >= 1u && radius <= kDilate3cSpecMaxRadius) ? (10u + 2u * radius) : 0u;
}

// 2026-12-29（§43 3c）：将显示像素保护宽度换算为单轴输入像素半径。
// 入参口径：调用方通常传入 <=0 或 >=1 的整数显示像素宽度（max(1, ceil(eff_half_scale * v))）；
// 若传入 (0, 1) 或小数宽度，按最小 1 显示像素 / std::ceil 向上取整兜底。
// 为什么在 max_r<=16 && render_dim<=65535 && display_dim<=65535 时走整数快路径：
// 消除 1440p->4K 等非 2 的幂比例上的 +1 ULP 浮点 ceil 误抬升，且上界远低于 uint32 上限。
inline std::uint32_t compute_dilate_3c_axis_radius(float width_disp_f,
                                                   std::uint32_t max_r,
                                                   std::uint32_t render_dim,
                                                   std::uint32_t display_dim) noexcept
{
    if (max_r == 0u)
        return 0u;
    if (render_dim == 0u || display_dim == 0u || !is_finite_f32_bits(width_disp_f))
        return max_r;
    if (width_disp_f <= 0.0f)
        return 0u;
    if (!(width_disp_f < 4294967296.0f))
        return max_r;

    if (max_r <= 16u && render_dim <= 65535u && display_dim <= 65535u)
    {
        const std::uint32_t max_disp_needed =
            (max_r * display_dim + render_dim - 1u) / render_dim;
        if (!(width_disp_f < static_cast<float>(max_disp_needed)))
            return max_r;
        const std::uint32_t w_px =
            (width_disp_f < 1.0f) ? 1u : static_cast<std::uint32_t>(std::ceil(width_disp_f));
        const std::uint32_t r_axis =
            (w_px * render_dim + display_dim - 1u) / display_dim;
        if (r_axis < 1u)
            return 1u;
        return r_axis > max_r ? max_r : r_axis;
    }

    const float max_disp_needed_f = std::ceil(
        static_cast<float>(max_r) * static_cast<float>(display_dim) /
        static_cast<float>(render_dim));
    if (!is_finite_f32_bits(max_disp_needed_f) || !(width_disp_f < max_disp_needed_f))
        return max_r;
    const float w_px_f = (width_disp_f < 1.0f) ? 1.0f : std::ceil(width_disp_f);
    const float r_axis_f = std::ceil(
        w_px_f * static_cast<float>(render_dim) / static_cast<float>(display_dim));
    if (!is_finite_f32_bits(r_axis_f) || r_axis_f <= 1.0f)
        return 1u;
    if (!(r_axis_f < 4294967296.0f) || !(r_axis_f < static_cast<float>(max_r)))
        return max_r;
    const std::uint32_t r_axis = static_cast<std::uint32_t>(r_axis_f);
    if (r_axis < 1u)
        return 1u;
    return r_axis > max_r ? max_r : r_axis;
}

// 2026-12-29（§43 3c）：固定 3b-rev2 全部候选来源、断层/斜率判定、选点与多层遮挡阻断，
// 仅在选定 best_q 后按相对显示像素速度大小各向同性门控采用宽度 (rx, ry)。
// 2027-01-02（CO-VEL3C-V4-FG-CODEPTH）：升级为双槽前景优先选点（best_fg / best_st）
// 与同层高速前景挽救（严格 d_q > d_p、|dx|,|dy|<=2、rel<=0.25、v_sq>=400），
// 消除漏修描边/毒饵早停导致的 1px 断续泄漏，并与 HLSL 三端逐位对齐。
// 为什么缺元数据/非有限值一律 fail-open 保留满半径：避免异常 mvec_scale 或 NaN MV 撤掉轮廓保护。
inline DilateBoundary3aStats dilate_mv_vel_3c_cpu(
    const float *in_depth,
    const float *in_mv_x,
    const float *in_mv_y,
    const float *in_raw_b,
    std::uint32_t w,
    std::uint32_t h,
    std::uint32_t radius,
    float *out_depth,
    float *out_mv_x,
    float *out_mv_y,
    float min_rel_jump = kDilate3aDefaultMinRelJump,
    float slope_margin = kDilate3aDefaultSlopeMargin,
    std::uint32_t dist_wx2 = 1u,
    std::uint32_t dist_wy2 = 1u,
    float static_rel_jump = kDilate3bDefaultStaticRelJump,
    float mv_to_disp_x = 0.0f,
    float mv_to_disp_y = 0.0f,
    std::uint32_t display_w = 0u,
    std::uint32_t display_h = 0u,
    float vel_deadzone_px = kDilate3cDefaultVelDeadzonePx,
    float vel_half_scale = kDilate3cDefaultVelHalfScale) noexcept
{
    DilateBoundary3aStats stats {};
    if (in_depth == nullptr || in_mv_x == nullptr || in_mv_y == nullptr ||
        in_raw_b == nullptr || out_depth == nullptr || out_mv_x == nullptr ||
        out_mv_y == nullptr || w == 0u || h == 0u)
        return stats;

    const int iw = static_cast<int>(w);
    const int ih = static_cast<int>(h);
    const int r = (radius == 0u)
                      ? 0
                      : static_cast<int>(radius > kMaxDilateMvRadius ? kMaxDilateMvRadius : radius);
    const std::uint32_t wx2 =
        (dist_wx2 == 0u)
            ? 1u
            : (dist_wx2 > kDilateMaxDistWeightSq ? kDilateMaxDistWeightSq : dist_wx2);
    const std::uint32_t wy2 =
        (dist_wy2 == 0u)
            ? 1u
            : (dist_wy2 > kDilateMaxDistWeightSq ? kDilateMaxDistWeightSq : dist_wy2);
    const float eff_static_rel_jump =
        (is_finite_f32_bits(static_rel_jump) && static_rel_jump >= 0.0f)
            ? static_rel_jump
            : kDilate3bDefaultStaticRelJump;
    // vel_deadzone_px == 0.0f 表示关闭死区（v == 0 仍保留最小 1 显示像素）；仅非有限或负值回退 2.0f。
    const float eff_deadzone =
        (is_finite_f32_bits(vel_deadzone_px) && vel_deadzone_px >= 0.0f)
            ? vel_deadzone_px
            : kDilate3cDefaultVelDeadzonePx;
    const float eff_half_scale =
        (is_finite_f32_bits(vel_half_scale) && vel_half_scale > 0.0f)
            ? vel_half_scale
            : kDilate3cDefaultVelHalfScale;

    auto is_fg = [in_raw_b, w, h](int x, int y) noexcept -> bool
    {
        return in_raw_b[static_cast<std::size_t>(h - 1u - static_cast<std::uint32_t>(y)) * w +
                        static_cast<std::uint32_t>(x)] > 0.5f;
    };

    auto is_fg_boundary = [&](int x, int y) noexcept -> bool
    {
        for (int ny = -1; ny <= 1; ++ny)
        {
            const int nby = y + ny;
            if (nby < 0 || nby >= ih)
                continue;
            for (int nx = -1; nx <= 1; ++nx)
            {
                if (nx == 0 && ny == 0)
                    continue;
                const int nbx = x + nx;
                if (nbx < 0 || nbx >= iw)
                    continue;
                if (!is_fg(nbx, nby))
                    return true;
            }
        }
        return false;
    };

    auto is_static_boundary = [&](int x, int y, float d_q) noexcept -> bool
    {
        const float max_dq = d_q > 1e-6f ? d_q : 1e-6f;
        const float static_thresh_q = max_dq * eff_static_rel_jump;
        for (int ny = -1; ny <= 1; ++ny)
        {
            const int nby = y + ny;
            if (nby < 0 || nby >= ih)
                continue;
            for (int nx = -1; nx <= 1; ++nx)
            {
                if (nx == 0 && ny == 0)
                    continue;
                const int nbx = x + nx;
                if (nbx < 0 || nbx >= iw)
                    continue;
                const float d_nb = in_depth[static_cast<std::size_t>(nby) * w +
                                            static_cast<std::uint32_t>(nbx)];
                if (is_finite_f32_bits(d_nb) && (d_q - d_nb) > static_thresh_q)
                    return true;
            }
        }
        return false;
    };

    auto eval_bg_axis = [&](int px, int py, float d_p, int ox, int oy) noexcept -> float
    {
        bool valid_a = false;
        float step_a = 0.0f;
        const int ax = px - ox;
        const int ay = py - oy;
        if (ax >= 0 && ax < iw && ay >= 0 && ay < ih && !is_fg(ax, ay))
        {
            const float d_nb =
                in_depth[static_cast<std::size_t>(ay) * w + static_cast<std::uint32_t>(ax)];
            if (is_finite_f32_bits(d_nb))
            {
                const float max_dnb = d_nb > 1e-6f ? d_nb : 1e-6f;
                if (!((d_nb - d_p) > max_dnb * eff_static_rel_jump))
                {
                    valid_a = true;
                    step_a = std::fabs(d_nb - d_p);
                }
            }
        }

        bool valid_b = false;
        float step_b = 0.0f;
        const int bx = px + ox;
        const int by = py + oy;
        if (bx >= 0 && bx < iw && by >= 0 && by < ih && !is_fg(bx, by))
        {
            const float d_nb =
                in_depth[static_cast<std::size_t>(by) * w + static_cast<std::uint32_t>(bx)];
            if (is_finite_f32_bits(d_nb))
            {
                const float max_dnb = d_nb > 1e-6f ? d_nb : 1e-6f;
                if (!((d_nb - d_p) > max_dnb * eff_static_rel_jump))
                {
                    valid_b = true;
                    step_b = std::fabs(d_nb - d_p);
                }
            }
        }

        if (valid_a && valid_b)
            return step_a < step_b ? step_a : step_b;
        if (valid_a)
            return step_a;
        if (valid_b)
            return step_b;
        return 0.0f;
    };

    const bool scale_valid =
        is_finite_f32_bits(mv_to_disp_x) && is_finite_f32_bits(mv_to_disp_y) &&
        std::fabs(mv_to_disp_x) > 0.0f && std::fabs(mv_to_disp_y) > 0.0f;

    auto eval_dilate_3c_adopt = [&](int px, int py, int qx, int qy,
                                    float mv_px, float mv_py,
                                    float mv_qx, float mv_qy) noexcept -> bool
    {
        bool mv_valid = false;
        float v_sq = 0.0f;
        if (scale_valid)
        {
            const float dvx = (mv_qx - mv_px) * mv_to_disp_x;
            const float dvy = (mv_qy - mv_py) * mv_to_disp_y;
            v_sq = dvx * dvx + dvy * dvy;
            mv_valid = is_finite_f32_bits(mv_px) && is_finite_f32_bits(mv_py) &&
                       is_finite_f32_bits(mv_qx) && is_finite_f32_bits(mv_qy) &&
                       is_finite_f32_bits(dvx) && is_finite_f32_bits(dvy) &&
                       is_finite_f32_bits(v_sq);
        }

        if (!mv_valid)
            return true;

        const float v = std::sqrt(v_sq);
        if (v < eff_deadzone)
            return false;

        const float scaled_ceil = std::ceil(eff_half_scale * v);
        const float width_disp_f = scaled_ceil > 1.0f ? scaled_ceil : 1.0f;
        const std::uint32_t max_r = static_cast<std::uint32_t>(r);
        const std::uint32_t rx =
            compute_dilate_3c_axis_radius(width_disp_f, max_r, w, display_w);
        const std::uint32_t ry =
            compute_dilate_3c_axis_radius(width_disp_f, max_r, h, display_h);
        const std::uint32_t adx_q = static_cast<std::uint32_t>(
            qx >= px ? (qx - px) : (px - qx));
        const std::uint32_t ady_q = static_cast<std::uint32_t>(
            qy >= py ? (qy - py) : (py - qy));
        return (adx_q <= rx && ady_q <= ry);
    };

    for (int py = 0; py < ih; ++py)
    {
        for (int px = 0; px < iw; ++px)
        {
            const std::size_t idx =
                static_cast<std::size_t>(py) * w + static_cast<std::uint32_t>(px);
            const float d_p = in_depth[idx];

            if (is_fg(px, py))
            {
                ++stats.fg_pixels;
                if (is_fg_boundary(px, py))
                    ++stats.fg_boundary_pixels;
                out_depth[idx] = d_p;
                out_mv_x[idx] = in_mv_x[idx];
                out_mv_y[idx] = in_mv_y[idx];
                ++stats.fg_preserved_pixels;
                continue;
            }

            if (r == 0)
            {
                out_depth[idx] = d_p;
                out_mv_x[idx] = in_mv_x[idx];
                out_mv_y[idx] = in_mv_y[idx];
                ++stats.bg_preserved_pixels;
                continue;
            }

            const bool p_valid = is_finite_f32_bits(d_p);
            float bg_step_p = 0.0f;
            if (p_valid)
            {
                const float step_x = eval_bg_axis(px, py, d_p, 1, 0);
                const float step_y = eval_bg_axis(px, py, d_p, 0, 1);
                bg_step_p = step_x > step_y ? step_x : step_y;
            }

            bool found_fg = false;
            std::uint32_t best_fg_dist2 = 0u;
            float best_fg_d = 0.0f;
            int best_fg_qx = px;
            int best_fg_qy = py;

            bool found_st = false;
            std::uint32_t best_st_dist2 = 0u;
            float best_st_d = 0.0f;
            int best_st_qx = px;
            int best_st_qy = py;

            bool mv_p_loaded = false;
            float mv_px = 0.0f;
            float mv_py = 0.0f;

            for (int dy = -r; dy <= r; ++dy)
            {
                const int qy = py + dy;
                if (qy < 0 || qy >= ih)
                    continue;
                for (int dx = -r; dx <= r; ++dx)
                {
                    if (dx == 0 && dy == 0)
                        continue;
                    const int qx = px + dx;
                    if (qx < 0 || qx >= iw)
                        continue;
                    const std::uint32_t cand_dist2 =
                        static_cast<std::uint32_t>(dx * dx) * wx2 +
                        static_cast<std::uint32_t>(dy * dy) * wy2;
                    // 预读剪枝仅允许双槽均已命中时使用较远槽距离，避免误跳过有效静态候选。
                    const std::uint32_t max_best_dist2 =
                        best_fg_dist2 > best_st_dist2 ? best_fg_dist2 : best_st_dist2;
                    if (found_fg && found_st && cand_dist2 > max_best_dist2)
                        continue;
                    const std::size_t q_idx =
                        static_cast<std::size_t>(qy) * w + static_cast<std::uint32_t>(qx);
                    const float d_q = in_depth[q_idx];
                    if (!is_finite_f32_bits(d_q) || d_q <= 0.0f)
                        continue;

                    const bool q_is_fg = is_fg(qx, qy);
                    if (q_is_fg)
                    {
                        if (found_fg &&
                            (cand_dist2 > best_fg_dist2 ||
                             (cand_dist2 == best_fg_dist2 && !(d_q > best_fg_d))))
                            continue;
                    }
                    else
                    {
                        if (found_st &&
                            (cand_dist2 > best_st_dist2 ||
                             (cand_dist2 == best_st_dist2 && !(d_q > best_st_d))))
                            continue;
                    }

                    const float cand_rel_jump = q_is_fg ? min_rel_jump : eff_static_rel_jump;
                    bool jump_ok = true;
                    if (p_valid)
                    {
                        const float jump = d_q - d_p;
                        const float dist = std::sqrt(static_cast<float>(dx * dx + dy * dy));
                        const float max_dq = d_q > 1e-6f ? d_q : 1e-6f;
                        const float rel_thresh = max_dq * cand_rel_jump;
                        const float slope_thresh = bg_step_p * dist * slope_margin;
                        const float thresh = rel_thresh > slope_thresh ? rel_thresh : slope_thresh;
                        jump_ok = (jump > thresh);
                    }
                    if (!jump_ok)
                    {
                        const int adx_cd = dx >= 0 ? dx : -dx;
                        const int ady_cd = dy >= 0 ? dy : -dy;
                        const float max_dq_cd = d_q > 1e-6f ? d_q : 1e-6f;
                        bool codepth_ok = false;
                        // 2027-01-02（CO-VEL3C-V4-FG-CODEPTH）：严格 d_q > d_p 防远景覆盖近景静态像素；
                        // 乘法 0.25f 零舍入且对齐 HLSL cs_5_0（禁 fdiv）。
                        if (q_is_fg && p_valid && d_p > 0.0f && d_q > d_p &&
                            adx_cd <= kDilate3cCoDepthRadius &&
                            ady_cd <= kDilate3cCoDepthRadius &&
                            (d_q - d_p) <= max_dq_cd * kDilate3cCoDepthMaxRelDiff &&
                            scale_valid)
                        {
                            if (!mv_p_loaded)
                            {
                                mv_px = in_mv_x[idx];
                                mv_py = in_mv_y[idx];
                                mv_p_loaded = true;
                            }
                            const float mv_qx = in_mv_x[q_idx];
                            const float mv_qy = in_mv_y[q_idx];
                            const float dvx = (mv_qx - mv_px) * mv_to_disp_x;
                            const float dvy = (mv_qy - mv_py) * mv_to_disp_y;
                            const float v_sq = dvx * dvx + dvy * dvy;
                            const bool mv_ok = is_finite_f32_bits(mv_px) &&
                                               is_finite_f32_bits(mv_py) &&
                                               is_finite_f32_bits(mv_qx) &&
                                               is_finite_f32_bits(mv_qy) &&
                                               is_finite_f32_bits(dvx) &&
                                               is_finite_f32_bits(dvy) &&
                                               is_finite_f32_bits(v_sq);
                            codepth_ok = mv_ok && (v_sq >= kDilate3cCoDepthMinVelSq);
                        }
                        if (!codepth_ok)
                            continue;
                    }
                    const bool is_boundary =
                        q_is_fg ? is_fg_boundary(qx, qy) : is_static_boundary(qx, qy, d_q);
                    if (!is_boundary)
                        continue;

                    bool occluded = false;
                    const int adx = dx >= 0 ? dx : -dx;
                    const int ady = dy >= 0 ? dy : -dy;
                    const int steps = adx > ady ? adx : ady;
                    if (steps > 1)
                    {
                        for (int k = 1; k < steps; ++k)
                        {
                            const int ox = dilate_sym_round_div(k, dx, steps);
                            const int oy = dilate_sym_round_div(k, dy, steps);
                            const std::size_t m_idx =
                                static_cast<std::size_t>(py + oy) * w +
                                static_cast<std::uint32_t>(px + ox);
                            const float d_m = in_depth[m_idx];
                            if (is_finite_f32_bits(d_m))
                            {
                                const float max_dm = d_m > 1e-6f ? d_m : 1e-6f;
                                if ((d_m - d_q) > max_dm * min_rel_jump)
                                {
                                    occluded = true;
                                    break;
                                }
                            }
                        }
                    }
                    if (occluded)
                        continue;

                    if (q_is_fg)
                    {
                        found_fg = true;
                        best_fg_dist2 = cand_dist2;
                        best_fg_d = d_q;
                        best_fg_qx = qx;
                        best_fg_qy = qy;
                    }
                    else
                    {
                        found_st = true;
                        best_st_dist2 = cand_dist2;
                        best_st_d = d_q;
                        best_st_qx = qx;
                        best_st_qy = qy;
                    }
                }
            }

            if (found_fg || found_st)
            {
                if (!mv_p_loaded)
                {
                    mv_px = in_mv_x[idx];
                    mv_py = in_mv_y[idx];
                    mv_p_loaded = true;
                }
                bool adopted = false;
                if (found_fg)
                {
                    const std::size_t best_idx =
                        static_cast<std::size_t>(best_fg_qy) * w +
                        static_cast<std::uint32_t>(best_fg_qx);
                    const float mv_qx = in_mv_x[best_idx];
                    const float mv_qy = in_mv_y[best_idx];
                    if (eval_dilate_3c_adopt(px, py, best_fg_qx, best_fg_qy,
                                             mv_px, mv_py, mv_qx, mv_qy))
                    {
                        out_depth[idx] = best_fg_d;
                        out_mv_x[idx] = mv_qx;
                        out_mv_y[idx] = mv_qy;
                        ++stats.bg_modified_pixels;
                        adopted = true;
                    }
                }
                if (!adopted && found_st)
                {
                    const std::size_t best_idx =
                        static_cast<std::size_t>(best_st_qy) * w +
                        static_cast<std::uint32_t>(best_st_qx);
                    const float mv_qx = in_mv_x[best_idx];
                    const float mv_qy = in_mv_y[best_idx];
                    if (eval_dilate_3c_adopt(px, py, best_st_qx, best_st_qy,
                                             mv_px, mv_py, mv_qx, mv_qy))
                    {
                        out_depth[idx] = best_st_d;
                        out_mv_x[idx] = mv_qx;
                        out_mv_y[idx] = mv_qy;
                        ++stats.bg_modified_pixels;
                        adopted = true;
                    }
                }
                if (!adopted)
                {
                    out_depth[idx] = d_p;
                    out_mv_x[idx] = mv_px;
                    out_mv_y[idx] = mv_py;
                    ++stats.bg_preserved_pixels;
                }
            }
            else
            {
                out_depth[idx] = d_p;
                out_mv_x[idx] = in_mv_x[idx];
                out_mv_y[idx] = in_mv_y[idx];
                ++stats.bg_preserved_pixels;
            }
        }
    }
    return stats;
}

// 2026-12-29（§43 3a）：模拟旧全屏方形两遍最大反向 Z 膨胀，返回改写的非前景背景像素数。
// 零动态分配，供纯逻辑单测与离线汇总报告与 3a 做同场景对照。
inline std::uint64_t dilate_mv_legacy_cpu(const float *in_depth,
                                          const float *in_raw_b,
                                          std::uint32_t w,
                                          std::uint32_t h,
                                          std::uint32_t radius) noexcept
{
    if (in_depth == nullptr || in_raw_b == nullptr || w == 0u || h == 0u || radius == 0u)
        return 0u;
    const int iw = static_cast<int>(w);
    const int ih = static_cast<int>(h);
    const int r = static_cast<int>(radius > kMaxDilateMvRadius ? kMaxDilateMvRadius : radius);
    std::uint64_t bg_modified = 0u;

    for (int py = 0; py < ih; ++py)
    {
        for (int px = 0; px < iw; ++px)
        {
            const bool fg = in_raw_b[static_cast<std::size_t>(h - 1u -
                                                              static_cast<std::uint32_t>(py)) *
                                         w +
                                     static_cast<std::uint32_t>(px)] > 0.5f;
            if (fg)
                continue;

            const std::size_t idx =
                static_cast<std::size_t>(py) * w + static_cast<std::uint32_t>(px);
            const float d_p = in_depth[idx];
            const bool p_valid = is_finite_f32_bits(d_p);
            bool modified = false;

            const int y0 = py - r > 0 ? py - r : 0;
            const int y1 = py + r < ih - 1 ? py + r : ih - 1;
            const int x0 = px - r > 0 ? px - r : 0;
            const int x1 = px + r < iw - 1 ? px + r : iw - 1;

            for (int qy = y0; qy <= y1 && !modified; ++qy)
            {
                for (int qx = x0; qx <= x1; ++qx)
                {
                    if (qx == px && qy == py)
                        continue;
                    const std::size_t q_idx =
                        static_cast<std::size_t>(qy) * w + static_cast<std::uint32_t>(qx);
                    const float d_q = in_depth[q_idx];
                    if (!is_finite_f32_bits(d_q))
                        continue;
                    if (!p_valid || d_q > d_p)
                    {
                        modified = true;
                        break;
                    }
                }
            }
            if (modified)
                ++bg_modified;
        }
    }
    return bg_modified;
}

inline float sanitize_finite(float v, float fallback = 0.0f) noexcept
{
    return std::isfinite(v) ? v : fallback;
}

inline ConstantsData build_constants(const ConstantsInput &in) noexcept
{
    ConstantsData out {};
    set_identity_4x4(out.m);
    set_identity_4x4(out.camera_view_to_clip);
    set_identity_4x4(out.clip_to_camera_view);
    set_identity_4x4(out.clip_to_prev_clip);
    set_identity_4x4(out.prev_clip_to_clip);
    out.camera_pos[0] = 0.0f; out.camera_pos[1] = 0.0f; out.camera_pos[2] = 0.0f;
    out.camera_up[0] = 0.0f; out.camera_up[1] = 1.0f; out.camera_up[2] = 0.0f;
    out.camera_right[0] = 1.0f; out.camera_right[1] = 0.0f; out.camera_right[2] = 0.0f;
    out.camera_fwd[0] = 0.0f; out.camera_fwd[1] = 0.0f; out.camera_fwd[2] = 1.0f;
    out.has_real_camera = false;
    out.has_prev_reprojection = false;

    out.jitter[0] = sanitize_finite(in.jitter_x, 0.0f);
    out.jitter[1] = sanitize_finite(in.jitter_y, 0.0f);

    const float render_w = sanitize_finite(in.render_w, 0.0f);
    const float render_h = sanitize_finite(in.render_h, 0.0f);
    const bool render_ok = render_w > 0.0f && render_h > 0.0f;

    const float motion_scale_x = sanitize_finite(in.motion_scale_x, 0.0f);
    const float motion_scale_y = sanitize_finite(in.motion_scale_y, 0.0f);
    if (render_ok)
    {
        out.mvec_scale[0] = sanitize_finite(motion_scale_x / render_w, 0.0f);
        out.mvec_scale[1] = sanitize_finite(motion_scale_y / render_h, 0.0f);
    }
    else
    {
        out.mvec_scale[0] = 0.0f;
        out.mvec_scale[1] = 0.0f;
    }

    const float display_w = sanitize_finite(in.display_w, 0.0f);
    const float display_h = sanitize_finite(in.display_h, 0.0f);
    float aspect = 0.0f;
    if (display_w > 0.0f && display_h > 0.0f)
        aspect = sanitize_finite(display_w / display_h, 0.0f);
    if (!(aspect > 0.0f) && render_w > 0.0f && render_h > 0.0f)
        aspect = sanitize_finite(render_w / render_h, 0.0f);
    if (!(aspect > 0.0f))
        aspect = 1.0f;
    out.aspect = aspect;

    // 仅当输入非有限或 <=0 时回退默认；正常透传调用方值（如 fov_v = 0.7853981634f * FovScale）。
    out.near_z = (std::isfinite(in.near_z) && in.near_z > 0.0f) ? in.near_z : kDefaultNearZ;
    out.far_z = (std::isfinite(in.far_z) && in.far_z > 0.0f) ? in.far_z : kDefaultFarZ;
    out.fov_v = (std::isfinite(in.fov_v) && in.fov_v > 0.0f) ? in.fov_v : kDefaultFovV;

    out.reset = in.reset;
    out.motion_vectors_jittered = in.motion_vectors_jittered;
    out.motion_vectors_dilated = in.motion_vectors_dilated;
    out.camera_motion_included = true;
    out.depth_inverted = true;
    out.valid = render_ok;
    return out;
}

// ---- 单一帧/锁存状态机（NgxDlssG.cpp 与 NgxDlssGTest.cpp 共用）----
inline constexpr std::uint32_t kSleepFailureThreshold = 3;

struct SubmitActions
{
    bool accepted = false;
    bool duplicate = false;
    bool fatal = false;
    bool acquire_token = false;
    bool send_constants = false;
    bool set_tags = false;
    Mode options_mode = Mode::Off;
    std::uint32_t num_frames_to_generate = 0;
    std::uint8_t pcl_markers[3] {};
    std::size_t pcl_count = 0;
};

struct RenderSubmitActions
{
    bool emit = false;
    std::uint8_t pcl_markers[3] {};
    std::size_t pcl_count = 0;
};

struct PresentPreActions
{
    bool is_non_3d = false;
    bool acquire_token = false;
    bool send_constants = false;
    bool reset = false;
    bool clear_tags = false;
    bool forced_off = false;
    Mode options_mode = Mode::Off;
    std::uint32_t num_frames_to_generate = 0;
    std::uint8_t pcl_markers[5] {};
    std::size_t pcl_count = 0;
};

struct PresentPostActions
{
    bool emit_present_end = false;
    bool should_sleep = false;
    bool query_state = false;
};

struct SuspendActions
{
    bool send_options_off = false;
    std::uint32_t num_frames_to_generate = 0;
    bool clear_tags = false;
    bool send_reset_constants = false;
};

// 2027-01-02（H4-1 §49）：长间隔重置（streamline_gap_reset）的纯逻辑决策输出。
struct GapResetActions
{
    bool active = false;
    bool clear_tags = false;
    bool send_options_off = false;
    bool send_reset_constants = false;
    bool keep_active_token = false;
    bool mark_discontinuity = false;
};

struct FrameStateMachine
{
    bool in_frame = false;
    bool token_acquired = false;
    bool present_pre_done = false;
    bool tags_set = false;
    bool is_3d_frame = false;
    bool constants_sent = false;
    bool forced_off_this_frame = false;
    bool primed = false;
    bool sim_start_emitted = false;
    bool render_submit_started = false;
    bool suspended = false;
    bool disabled = false;
    std::uint32_t sleep_fail_streak = 0;

    inline void clear_frame_flags() noexcept
    {
        in_frame = false;
        token_acquired = false;
        present_pre_done = false;
        tags_set = false;
        is_3d_frame = false;
        constants_sent = false;
        forced_off_this_frame = false;
    }

    // 2027-01-02（H4-1 §49）：constants_sent 表示“已占用/已发起本 token 的 slSetConstants”。
    // 任意同一 token 最多只允许发起 1 次（无论并发打断或 Streamline 返回非 eOk）。
    inline bool try_begin_constants_send() noexcept
    {
        if (!in_frame || !token_acquired || disabled || suspended ||
            forced_off_this_frame || constants_sent)
            return false;
        constants_sent = true;
        return true;
    }

    inline void clear_primed_flags() noexcept
    {
        primed = false;
        sim_start_emitted = false;
        render_submit_started = false;
    }

    // 2026-12-27（精准 Render 线程 PCL/Reflex 边界）：记录下一帧 token 已在 on_present_post 预热。
    inline bool on_next_frame_primed(bool sleep_ok) noexcept
    {
        if (disabled || suspended || in_frame || primed)
            return false;
        primed = true;
        sim_start_emitted = sleep_ok;
        render_submit_started = false;
        return true;
    }

    // 2026-12-27：在下一帧首个 D3D11 RT/DSV/UAV 绑定处补发 SimulationEnd(1)+RenderSubmitStart(2)
    //（若此前 Sleep/SimulationStart 未成功，则一并补发 SimulationStart(0)）。
    inline RenderSubmitActions on_render_submit_start() noexcept
    {
        RenderSubmitActions out {};
        if (disabled || suspended || !primed || in_frame || render_submit_started)
            return out;
        render_submit_started = true;
        out.emit = true;
        if (sim_start_emitted)
        {
            out.pcl_markers[0] = 1;
            out.pcl_markers[1] = 2;
            out.pcl_count = 2;
        }
        else
        {
            out.pcl_markers[0] = 0;
            out.pcl_markers[1] = 1;
            out.pcl_markers[2] = 2;
            out.pcl_count = 3;
            sim_start_emitted = true;
        }
        return out;
    }

    inline SubmitActions on_upscale_submit(bool pool_ready, bool pool_share_failed) noexcept
    {
        SubmitActions out {};
        if (pool_share_failed)
        {
            disabled = true;
            clear_frame_flags();
            clear_primed_flags();
            out.fatal = true;
            return out;
        }
        if (disabled || suspended || !pool_ready)
            return out;
        if (in_frame || present_pre_done)
        {
            out.duplicate = true;
            return out;
        }
        in_frame = true;
        token_acquired = true;
        is_3d_frame = true;
        tags_set = true;
        out.accepted = true;
        out.send_constants = true;
        out.set_tags = true;
        out.options_mode = Mode::On;
        out.num_frames_to_generate = 1;
        if (!primed)
        {
            out.acquire_token = true;
            out.pcl_markers[0] = 0;
            out.pcl_markers[1] = 1;
            out.pcl_markers[2] = 2;
            out.pcl_count = 3;
            return out;
        }
        primed = false;
        out.acquire_token = false;
        if (render_submit_started)
        {
            out.pcl_count = 0;
        }
        else if (sim_start_emitted)
        {
            out.pcl_markers[0] = 1;
            out.pcl_markers[1] = 2;
            out.pcl_count = 2;
            render_submit_started = true;
        }
        else
        {
            out.pcl_markers[0] = 0;
            out.pcl_markers[1] = 1;
            out.pcl_markers[2] = 2;
            out.pcl_count = 3;
            sim_start_emitted = true;
            render_submit_started = true;
        }
        return out;
    }

    inline void on_token_acquire_failed() noexcept
    {
        clear_frame_flags();
        clear_primed_flags();
    }

    inline PresentPreActions on_present_pre() noexcept
    {
        PresentPreActions out {};
        if (disabled || suspended || present_pre_done)
            return out;
        if (in_frame && token_acquired && is_3d_frame)
        {
            present_pre_done = true;
            out.forced_off = forced_off_this_frame;
            out.pcl_markers[0] = 3;
            out.pcl_markers[1] = 4;
            out.pcl_count = 2;
            return out;
        }
        const bool clear = tags_set;
        const bool was_primed = primed;
        const bool had_sim_start = sim_start_emitted;
        const bool had_render_submit = render_submit_started;
        in_frame = true;
        token_acquired = true;
        present_pre_done = true;
        is_3d_frame = false;
        tags_set = false;
        out.is_non_3d = true;
        out.send_constants = true;
        out.reset = true;
        out.clear_tags = clear;
        out.options_mode = Mode::Off;
        out.num_frames_to_generate = 1;
        if (!was_primed)
        {
            out.acquire_token = true;
            out.pcl_markers[0] = 0;
            out.pcl_markers[1] = 1;
            out.pcl_markers[2] = 2;
            out.pcl_markers[3] = 3;
            out.pcl_markers[4] = 4;
            out.pcl_count = 5;
        }
        else
        {
            out.acquire_token = false;
            primed = false;
            if (had_render_submit)
            {
                out.pcl_markers[0] = 3;
                out.pcl_markers[1] = 4;
                out.pcl_count = 2;
            }
            else if (had_sim_start)
            {
                out.pcl_markers[0] = 1;
                out.pcl_markers[1] = 2;
                out.pcl_markers[2] = 3;
                out.pcl_markers[3] = 4;
                out.pcl_count = 4;
            }
            else
            {
                out.pcl_markers[0] = 0;
                out.pcl_markers[1] = 1;
                out.pcl_markers[2] = 2;
                out.pcl_markers[3] = 3;
                out.pcl_markers[4] = 4;
                out.pcl_count = 5;
            }
            sim_start_emitted = true;
            render_submit_started = true;
        }
        return out;
    }

    inline PresentPostActions on_present_post(std::int32_t present_hr) noexcept
    {
        PresentPostActions out {};
        if (disabled || suspended || !in_frame || !present_pre_done)
            return out;
        out.emit_present_end = true;
        out.should_sleep = present_hr >= 0;
        out.query_state = true;
        clear_frame_flags();
        clear_primed_flags();
        return out;
    }

    inline SuspendActions on_suspend_pre() noexcept
    {
        SuspendActions out {};
        suspended = true;
        const bool clear = tags_set;
        // 仅在当前 token 尚未发起过 slSetConstants 时才补发 reset 常量，杜绝同 token 冲突。
        const bool send_rst = in_frame && token_acquired && !constants_sent;
        clear_frame_flags();
        clear_primed_flags();
        out.send_options_off = true;
        out.num_frames_to_generate = 1;
        out.clear_tags = clear;
        out.send_reset_constants = send_rst;
        return out;
    }

    // 2027-01-02（H4-1 §49）：长间隔重置时若本帧已有活跃 3D token 且尚未进入 on_present_pre，
    // 保留该 token 并强制降级本帧为 eOff（绝不二次发常量或孤立 ft1），交由 on_present_pre
    // 与 on_present_post 正常闭合；否则按无活跃 3D 帧清理状态并标记时序中断。
    inline GapResetActions on_gap_reset_pre() noexcept
    {
        GapResetActions out {};
        if (disabled || suspended)
            return out;
        if (in_frame && token_acquired && is_3d_frame && !present_pre_done)
        {
            const bool prev_tags = tags_set;
            const bool send_rst = !constants_sent;
            constants_sent = true;
            forced_off_this_frame = true;
            tags_set = false;
            return { true, prev_tags, true, send_rst, true, true };
        }
        const bool prev_tags = tags_set;
        const bool send_rst = in_frame && token_acquired && !constants_sent;
        clear_frame_flags();
        clear_primed_flags();
        return { true, prev_tags, true, send_rst, false, true };
    }

    inline void on_state_post(bool ok) noexcept
    {
        if (ok)
            suspended = false;
        else
            suspended = true; // 失败粘滞保持 suspend，防止在状态不完整时继续提交
    }

    inline bool on_sleep_result(bool ok) noexcept
    {
        if (ok)
        {
            sleep_fail_streak = 0;
            return false;
        }
        ++sleep_fail_streak;
        if (sleep_fail_streak >= kSleepFailureThreshold)
        {
            disabled = true;
            return true;
        }
        return false;
    }

    inline bool on_fatal_error() noexcept
    {
        disabled = true;
        clear_frame_flags();
        clear_primed_flags();
        return true;
    }
};

// ---- P5（2026-12-21）：slDLSSGSetOptions 脏检查的值语义键 ----
// 覆盖 build_dlssg_options 的全部可变字段 + valid + viewport_id；
// enableUserInterfaceRecomposition 由 mode / hudless_fmt / uialpha_fmt 唯一派生，不单列。
struct DlssgOptionsKey
{
    bool valid = false;
    std::uint32_t viewport_id = 0;
    std::uint32_t mode = 0;
    std::uint32_t num_frames_to_generate = 1;
    std::uint32_t dynamic_target_fps = 0;
    std::uint32_t num_back_buffers = 0;
    std::uint32_t render_w = 0;
    std::uint32_t render_h = 0;
    std::uint32_t color_w = 0;
    std::uint32_t color_h = 0;
    std::uint32_t color_format = 0;
    std::uint32_t hudless_fmt = 0;
    std::uint32_t uialpha_fmt = 0;
    std::uint32_t queue_parallelism_mode = 0u;

    bool operator==(const DlssgOptionsKey &o) const noexcept
    {
        return valid == o.valid && viewport_id == o.viewport_id && mode == o.mode &&
               num_frames_to_generate == o.num_frames_to_generate &&
               dynamic_target_fps == o.dynamic_target_fps &&
               num_back_buffers == o.num_back_buffers && render_w == o.render_w &&
               render_h == o.render_h && color_w == o.color_w && color_h == o.color_h &&
               color_format == o.color_format && hudless_fmt == o.hudless_fmt &&
               uialpha_fmt == o.uialpha_fmt &&
               queue_parallelism_mode == o.queue_parallelism_mode;
    }
    bool operator!=(const DlssgOptionsKey &o) const noexcept
    {
        return !(*this == o);
    }
};


// 2026-12-21（P5）：UIAlpha Preset A 回退锁存（指纹）与 epoch 提交判据（纯逻辑，单测覆盖）。
// 2026-12-27：queue_parallelism_mode 当前固定为 0u（eBlockPresentingClientQueue），暂不纳入指纹字段。
struct UiAlphaFallbackLatch
{
    bool active = false;
    std::uint32_t mode = 0;
    std::uint32_t num_frames_to_generate = 1;
    std::uint32_t dynamic_target_fps = 0;
    std::uint32_t render_w = 0;
    std::uint32_t render_h = 0;
    std::uint32_t color_w = 0;
    std::uint32_t color_h = 0;
    std::uint32_t sc_format = 0;
    std::uint32_t hudless_fmt = 0;
    std::uint32_t uialpha_fmt = 0;
};

inline bool uialpha_latch_matches(const UiAlphaFallbackLatch &latch,
                                  const DlssgOptionsKey &key) noexcept
{
    return latch.active && latch.mode == key.mode &&
           latch.num_frames_to_generate == key.num_frames_to_generate &&
           latch.dynamic_target_fps == key.dynamic_target_fps &&
           latch.render_w == key.render_w && latch.render_h == key.render_h &&
           latch.color_w == key.color_w && latch.color_h == key.color_h &&
           latch.sc_format == key.color_format && latch.hudless_fmt == key.hudless_fmt &&
           latch.uialpha_fmt == key.uialpha_fmt;
}

// fallback_epoch 并发防回写：锁外调用返回后仅当在锁内捕获的 epoch 仍等于当前 epoch 才提交。
inline bool dlssg_opts_epoch_still_valid(std::uint64_t captured_epoch,
                                         std::uint64_t current_epoch) noexcept
{
    return captured_epoch == current_epoch;
}

// ---- P4（2026-12-21）：on_present_post slDLSSGGetState 采样门控（纯逻辑，单测覆盖）----
struct StateSampleKey
{
    bool was_3d = false;
    std::uint32_t render_w = 0;
    std::uint32_t render_h = 0;
    std::uint32_t display_w = 0;
    std::uint32_t display_h = 0;
    std::uint32_t hudless_fmt = 0;
    std::uint32_t effective_uialpha_fmt = 0;
    std::uint32_t effective_mode = 0;
    std::uint32_t num_frames_to_generate = 1;
    std::uint32_t dynamic_target_fps = 0;

    bool operator==(const StateSampleKey &o) const noexcept
    {
        return was_3d == o.was_3d && render_w == o.render_w && render_h == o.render_h &&
               display_w == o.display_w && display_h == o.display_h &&
               hudless_fmt == o.hudless_fmt &&
               effective_uialpha_fmt == o.effective_uialpha_fmt &&
               effective_mode == o.effective_mode &&
               num_frames_to_generate == o.num_frames_to_generate &&
               dynamic_target_fps == o.dynamic_target_fps;
    }
    bool operator!=(const StateSampleKey &o) const noexcept
    {
        return !(*this == o);
    }
};

struct StateSampleGate
{
    std::uint64_t tick = 0;
    StateSampleKey prev_key {};
    bool last_failed = false;
    bool err_logged = false;
    bool has_prev_key = false;

    void reset() noexcept
    {
        tick = 0;
        prev_key = StateSampleKey {};
        last_failed = false;
        err_logged = false;
        has_prev_key = false;
    }

    // 每个 query_state 帧推进一次 tick；返回 true 表示本帧应真正调用 slDLSSGGetState。
    // 2026-12-27：增加可选 poll_interval（0u 安全回退 180u），供 eDynamic 加密查询但不改日志周期。
    bool begin(const StateSampleKey &cur_key, std::uint32_t poll_interval = 180u) noexcept
    {
        ++tick;
        const std::uint32_t interval = (poll_interval == 0u) ? 180u : poll_interval;
        const bool need_query =
            (!has_prev_key || tick <= 4u || (tick % interval) == 0u ||
             (cur_key != prev_key) || (last_failed && (tick % 30u) == 0u));
        if (need_query)
        {
            prev_key = cur_key;
            has_prev_key = true;
        }
        return need_query;
    }

    bool is_periodic() const noexcept
    {
        return tick <= 4u || (tick % 180u) == 0u;
    }

    // 返回 true 表示「上一次失败、这一次成功」，调用方应立即补记一条状态日志。
    bool on_result(bool ok) noexcept
    {
        if (ok)
        {
            const bool recovered = last_failed;
            last_failed = false;
            err_logged = false;
            return recovered;
        }
        last_failed = true;
        return false;
    }
};

// 2026-12-21（SDR 交换链清后缓冲 Alpha + 影子 BlendState 捕获 2D UIAlpha）：
// 纯逻辑层（零 D3D/Win32 依赖，NgxDlssGTest 直接覆盖）。
// 枚举值严格对照 Windows SDK 10.0.26100.0\um\d3d11.h:1785-1795（D3D11_BLEND / D3D11_BLEND_OP_ADD）：
// 注意 DEST_ALPHA=7、INV_DEST_ALPHA=8、SRC_ALPHA_SAT=11（9/10 是 DEST_COLOR/INV_DEST_COLOR）。
inline constexpr std::uint32_t kBlendZero = 1u;
inline constexpr std::uint32_t kBlendOne = 2u;
inline constexpr std::uint32_t kBlendSrcAlpha = 5u;
inline constexpr std::uint32_t kBlendInvSrcAlpha = 6u;
inline constexpr std::uint32_t kBlendDestAlpha = 7u;
inline constexpr std::uint32_t kBlendInvDestAlpha = 8u;
inline constexpr std::uint32_t kBlendSrcAlphaSat = 11u;
inline constexpr std::uint32_t kBlendOpAdd = 1u;

// SDR 8-bit 交换链格式判据（27=R8G8B8A8_TYPELESS, 28=UNORM, 29=UNORM_SRGB,
// 90=B8G8R8A8_TYPELESS, 87=UNORM, 91=UNORM_SRGB）；HDR10(24)/23/10/9/0/61 返回 false。
inline constexpr bool is_sdr_bb_uialpha_format(std::uint32_t fmt) noexcept
{
    return fmt == 27u || fmt == 28u || fmt == 29u ||
           fmt == 87u || fmt == 90u || fmt == 91u;
}

// SDR 后缓冲 SRV 格式映射（按纹理实际 GetDesc().Format 查表）：
//   27(TYPELESS)->28, 28->28, 29->29, 90(TYPELESS)->87, 87->87, 91->91，其余返回 0。
// 为什么 29 必须映射到 29（区别于 hudless_typed_format(29)=28 / ui_src_srv_format(29)=28）：
//   D3D11 规定 typed 纹理建 SRV 必须使用完全同格式，m_bb_d11 实际为 R8G8B8A8_UNORM_SRGB(29)，
//   传 28 会返回 E_INVALIDARG；sRGB 仅作用于 RGB，.a 恒为线性 UNORM。
inline constexpr std::uint32_t sdr_bb_srv_format(std::uint32_t tex_fmt) noexcept
{
    switch (tex_fmt)
    {
        case 27u:
            return 28u;
        case 28u:
            return 28u;
        case 29u:
            return 29u;
        case 90u:
            return 87u;
        case 87u:
            return 87u;
        case 91u:
            return 91u;
        default:
            return 0u;
    }
}

struct SdrBlendDesc
{
    bool blend_enable = false;
    bool independent_blend = false;
    bool alpha_to_coverage = false;
    std::uint32_t src_blend = 0;
    std::uint32_t dest_blend = 0;
    std::uint32_t blend_op = 0;
    std::uint32_t src_blend_alpha = 0;
    std::uint32_t dest_blend_alpha = 0;
    std::uint32_t blend_op_alpha = 0;
    std::uint32_t write_mask = 0;
};

// 决定是否把游戏的 2D UI BlendState 替换为影子状态（仅改 Alpha 混合因子，RGB 逐字段不变）：
//   1) 未开混合 / 独立混合 / alpha_to_coverage / write_mask==0 → false（不改写）；
//   2) RGB 混合因子含 DEST_ALPHA(7)/INV_DEST_ALPHA(8)/SRC_ALPHA_SAT(11) → false（RGB 安全硬守卫）；
//   3) 已是干净累加（sba=ONE, dba∈{INV_SRC_ALPHA,ONE}, opa=ADD, mask含0x8）→ false；
//   4) 其余：仅设 sba=ONE, dba=INV_SRC_ALPHA, opa=ADD, write_mask|=0x8，返回 true。
inline bool decide_sdr_ui_shadow_blend(const SdrBlendDesc &in, SdrBlendDesc &out) noexcept
{
    if (!in.blend_enable || in.independent_blend || in.alpha_to_coverage || in.write_mask == 0u)
        return false;
    if (in.src_blend == kBlendDestAlpha || in.src_blend == kBlendInvDestAlpha ||
        in.src_blend == kBlendSrcAlphaSat ||
        in.dest_blend == kBlendDestAlpha || in.dest_blend == kBlendInvDestAlpha ||
        in.dest_blend == kBlendSrcAlphaSat)
        return false;
    if (in.src_blend_alpha == kBlendOne &&
        (in.dest_blend_alpha == kBlendInvSrcAlpha || in.dest_blend_alpha == kBlendOne) &&
        in.blend_op_alpha == kBlendOpAdd && (in.write_mask & 0x8u) != 0u)
        return false;
    out = in;
    out.src_blend_alpha = kBlendOne;
    out.dest_blend_alpha = kBlendInvSrcAlpha;
    out.blend_op_alpha = kBlendOpAdd;
    out.write_mask |= 0x8u;
    return true;
}

// 2026-12-22（官方状态跃迁单帧 reset）：触发 sl::Constants::reset 的纯逻辑键。
// 覆盖超分渲染/显示分辨率及交换链尺寸/格式，全字段均为 uint32 POD，零 D3D/Win32 依赖。
struct TemporalResetKey
{
    std::uint32_t render_w = 0;
    std::uint32_t render_h = 0;
    std::uint32_t display_w = 0;
    std::uint32_t display_h = 0;
    std::uint32_t sc_w = 0;
    std::uint32_t sc_h = 0;
    std::uint32_t sc_fmt = 0;

    bool operator==(const TemporalResetKey &o) const noexcept
    {
        return render_w == o.render_w && render_h == o.render_h &&
               display_w == o.display_w && display_h == o.display_h &&
               sc_w == o.sc_w && sc_h == o.sc_h && sc_fmt == o.sc_fmt;
    }

    bool operator!=(const TemporalResetKey &o) const noexcept
    {
        return !(*this == o);
    }
};

enum class TemporalResetReason : std::uint8_t
{
    None = 0,
    Game,
    FirstFrame,
    Discontinuity,
    DimsOrFmt,
    UirSwitch,
    CameraSwitch,
};

struct TemporalResetDecision
{
    bool reset = false;
    TemporalResetReason reason = TemporalResetReason::None;
    std::uint64_t epoch = 0;
};

inline const char *temporal_reset_reason_name(TemporalResetReason r) noexcept
{
    switch (r)
    {
        case TemporalResetReason::None:
            return "none";
        case TemporalResetReason::Game:
            return "game";
        case TemporalResetReason::FirstFrame:
            return "first";
        case TemporalResetReason::Discontinuity:
            return "discontinuity";
        case TemporalResetReason::DimsOrFmt:
            return "dims_or_fmt";
        case TemporalResetReason::UirSwitch:
            return "uir_switch";
        case TemporalResetReason::CameraSwitch:
            return "camera_switch";
        default:
            return "none";
    }
}

// 2026-12-22（官方状态跃迁单帧 reset）：单调 epoch 保护的状态机。
// epoch 仅在 reset_all() 与 mark_discontinuity() 递增，不受选项缓存失效或 UIAlpha 回退影响，
// 防止并发 submit/present_pre 在中断后提交旧状态而吞掉中断或回写过期 UIR 状态。
struct TemporalResetTracker
{
    std::uint64_t epoch = 0;
    bool has_prev = false;
    bool pending_discontinuity = false;
    bool pending_uir_switch = false;
    bool has_prev_uir = false;
    bool prev_uir = false;
    TemporalResetKey prev_key {};

    void reset_all() noexcept
    {
        ++epoch;
        has_prev = false;
        pending_discontinuity = false;
        pending_uir_switch = false;
        has_prev_uir = false;
        prev_uir = false;
        prev_key = TemporalResetKey {};
    }

    void mark_discontinuity() noexcept
    {
        ++epoch;
        pending_discontinuity = true;
        // 清空 UIR 历史，避免中断恢复首帧同时叠加语义重复的 uir_switch。
        pending_uir_switch = false;
        has_prev_uir = false;
        prev_uir = false;
    }

    std::uint64_t current_epoch() const noexcept
    {
        return epoch;
    }

    TemporalResetDecision evaluate(const TemporalResetKey &cur, bool game_reset,
                                   bool camera_switched = false) const noexcept
    {
        if (game_reset)
            return {true, TemporalResetReason::Game, epoch};
        if (!has_prev)
            return {true, TemporalResetReason::FirstFrame, epoch};
        if (pending_discontinuity)
            return {true, TemporalResetReason::Discontinuity, epoch};
        if (cur != prev_key)
            return {true, TemporalResetReason::DimsOrFmt, epoch};
        if (pending_uir_switch)
            return {true, TemporalResetReason::UirSwitch, epoch};
        if (camera_switched)
            return {true, TemporalResetReason::CameraSwitch, epoch};
        return {false, TemporalResetReason::None, epoch};
    }

    // 仅在 slSetConstants 返回 eOk 后调用；epoch 失配时不提交，避免吞掉并发中断/重置。
    bool commit_submitted_if_epoch(const TemporalResetKey &cur,
                                   std::uint64_t captured_epoch) noexcept
    {
        if (captured_epoch != epoch)
            return false;
        has_prev = true;
        prev_key = cur;
        pending_discontinuity = false;
        pending_uir_switch = false;
        return true;
    }

    // 仅在 on_present_pre 3D 分支 slDLSSGSetOptions（或 Preset A 回退）返回 eOk 后调用；
    // 初始化/中断后的首个 3D 帧只建基线，不误触 uir_switch。
    bool note_3d_uir_if_epoch(bool uir_on, std::uint64_t captured_epoch) noexcept
    {
        if (captured_epoch != epoch)
            return false;
        if (has_prev_uir && prev_uir != uir_on)
            pending_uir_switch = true;
        has_prev_uir = true;
        prev_uir = uir_on;
        return true;
    }
};

// 2026-12-22（DLSS-G 静态世界 FP32 运动矢量去量化）：
// 原神运动矢量为 R10G10B10A2 平方编码，4K 转动镜头时静态世界会出现等距的量化阶梯断层。
// 本函数用无量化 R32_FLOAT 深度经 clip_to_prev_clip 重投影得到解析相机运动矢量 cam_mv，
// 仅在 game_mv 与 cam_mv 的差值落在 10-bit 量化误差带内时替换为 cam_mv，否则保留 game_mv。
// 返回：去量化后的 UV 空间运动矢量（顶左原点）+ 是否发生替换（仅单测断言用）。
struct MvDequantOut
{
    float x = 0.0f;
    float y = 0.0f;
    bool replaced = false; // = (x != game_mv_x || y != game_mv_y)
};

// 2026-12-22（DLSS-G 静态世界 FP32 运动矢量去量化）：
// 与 NgxDlssG.cpp 的 kDequantMvHlsl 逐项同式（系数 / 顺序 / 逐分量运算一致）；
// 内部中间量用 double 计算，返回值转 float；所有 fail-open 路径均原样返回 game_mv。
inline MvDequantOut dequantize_static_mv_pixel(float pixel_x, float pixel_y, float z_ndc,
                                               float game_mv_x, float game_mv_y,
                                               const float clip_to_prev_clip[16],
                                               float render_w, float render_h) noexcept
{
    const MvDequantOut fail_open { game_mv_x, game_mv_y, false };
    const double w = static_cast<double>(render_w);
    const double h = static_cast<double>(render_h);
    if (!(w > 0.0) || !(h > 0.0))
        return fail_open;
    if (!std::isfinite(z_ndc) || !std::isfinite(game_mv_x) || !std::isfinite(game_mv_y))
        return fail_open;

    const double px = static_cast<double>(pixel_x);
    const double py = static_cast<double>(pixel_y);
    const double z = static_cast<double>(z_ndc);
    const double uv_x = (px + 0.5) / w;
    const double uv_y = (py + 0.5) / h;
    // 顶左原点像素坐标 → NDC（y 向上）。
    const double cur_ndc_x = uv_x * 2.0 - 1.0;
    const double cur_ndc_y = 1.0 - uv_y * 2.0;

    // clip_to_prev_clip 按 4 行 float4 行向量索引（行 r = [r*4 .. r*4+3]）：
    // prev_clip = cur_ndc.x * row0 + cur_ndc.y * row1 + z_ndc * row2 + row3。
    const double r0x = static_cast<double>(clip_to_prev_clip[0]);
    const double r0y = static_cast<double>(clip_to_prev_clip[1]);
    const double r0w = static_cast<double>(clip_to_prev_clip[3]);
    const double r1x = static_cast<double>(clip_to_prev_clip[4]);
    const double r1y = static_cast<double>(clip_to_prev_clip[5]);
    const double r1w = static_cast<double>(clip_to_prev_clip[7]);
    const double r2x = static_cast<double>(clip_to_prev_clip[8]);
    const double r2y = static_cast<double>(clip_to_prev_clip[9]);
    const double r2w = static_cast<double>(clip_to_prev_clip[11]);
    const double r3x = static_cast<double>(clip_to_prev_clip[12]);
    const double r3y = static_cast<double>(clip_to_prev_clip[13]);
    const double r3w = static_cast<double>(clip_to_prev_clip[15]);
    const double prev_clip_x = cur_ndc_x * r0x + cur_ndc_y * r1x + z * r2x + r3x;
    const double prev_clip_y = cur_ndc_x * r0y + cur_ndc_y * r1y + z * r2y + r3y;
    const double prev_clip_w = cur_ndc_x * r0w + cur_ndc_y * r1w + z * r2w + r3w;
    // prev_clip.w 必须严格大于 1e-5 且有限：+Inf 满足 > 1e-5，必须显式排除。
    if (!(prev_clip_w > 1e-5) || std::isnan(prev_clip_w) || std::isinf(prev_clip_w))
        return fail_open;
    if (!std::isfinite(prev_clip_x) || !std::isfinite(prev_clip_y))
        return fail_open;

    const double prev_ndc_x = prev_clip_x / prev_clip_w;
    const double prev_ndc_y = prev_clip_y / prev_clip_w;
    const double prev_uv_x = prev_ndc_x * 0.5 + 0.5;
    const double prev_uv_y = 0.5 - prev_ndc_y * 0.5;
    const double cam_mv_x = prev_uv_x - uv_x;
    const double cam_mv_y = prev_uv_y - uv_y;
    if (!std::isfinite(cam_mv_x) || !std::isfinite(cam_mv_y))
        return fail_open;
    // CS 侧全程 float 运算：若中间量在 float 范围内已溢出为 Inf/NaN（如 prev_clip.x / prev_clip.w 极大），
    // HLSL 会判 cam_mv 非有限并保留原值；此处对 double 结果做同样的 float 可表示性判定以保持同口径。
    if (!std::isfinite(static_cast<float>(cam_mv_x)) ||
        !std::isfinite(static_cast<float>(cam_mv_y)))
        return fail_open;

    const double gmv_x = static_cast<double>(game_mv_x);
    const double gmv_y = static_cast<double>(game_mv_y);
    // d_est = 0.5 * sqrt(max(|cam_mv|, |game_mv|))；
    // q1 = 8 * max(d_est, 1/1023) / 1023 为一个 10-bit LSB 对应的 |mv| 跳变。
    const double min_d = 1.0 / 1023.0;
    const double d_est_x =
        0.5 * std::sqrt(std::fmax(std::fabs(cam_mv_x), std::fabs(gmv_x)));
    const double d_est_y =
        0.5 * std::sqrt(std::fmax(std::fabs(cam_mv_y), std::fabs(gmv_y)));
    const double q1_x = 8.0 * std::fmax(d_est_x, min_d) / 1023.0;
    const double q1_y = 8.0 * std::fmax(d_est_y, min_d) / 1023.0;
    const double err_x = std::fabs(gmv_x - cam_mv_x);
    const double err_y = std::fabs(gmv_y - cam_mv_y);
    // 2026-12-24（收紧静态世界去量化钳位带）：与 kDequantMvHlsl 及 FfxBackend.cpp:671-675 同式；
    // 实测 11.51°/0.61° 镜头扫视下 100.00%/99.99% 静态像素落于 1.0*q1+0.25/w 内（实现取 0.35/w 留余量），
    // 旧 3.0*q1..5.0*q1 会误将动态伴随物体钳死到 cam_mv；收紧后可保留动态 MV 同时稳定静态世界。
    const double lo_x = 1.0 * q1_x + 0.35 / w;
    const double lo_y = 1.0 * q1_y + 0.35 / h;
    const double hi_x = 1.75 * q1_x + 0.75 / w;
    const double hi_y = 1.75 * q1_y + 0.75 / h;
    double t_x = (err_x - lo_x) / std::fmax(hi_x - lo_x, 1e-7);
    double t_y = (err_y - lo_y) / std::fmax(hi_y - lo_y, 1e-7);
    if (t_x < 0.0)
        t_x = 0.0;
    else if (t_x > 1.0)
        t_x = 1.0;
    if (t_y < 0.0)
        t_y = 0.0;
    else if (t_y > 1.0)
        t_y = 1.0;
    const double t = std::fmax(t_x, t_y);
    const double blend = t * t * (3.0 - 2.0 * t);
    const double out_x = cam_mv_x + (gmv_x - cam_mv_x) * blend;
    const double out_y = cam_mv_y + (gmv_y - cam_mv_y) * blend;
    MvDequantOut out;
    out.x = static_cast<float>(out_x);
    out.y = static_cast<float>(out_y);
    out.replaced = (out.x != game_mv_x || out.y != game_mv_y);
    return out;
}

// 2026-12-25（DLSS SR 静态世界 FP32 运动矢量去量化）：
// 判断 clip_to_prev_clip 是否在容差 eps 内为单位矩阵。
// 任何非有限元素或空指针均返回 false；1e-6 阈值保证即使 8K 下相机位移 < 0.035 px，
// 静止镜头可直接跳过 GPU 派发，零额外开销。
inline bool is_identity_reprojection(const float clip_to_prev_clip[16],
                                     float eps = 1e-6f) noexcept
{
    if (clip_to_prev_clip == nullptr)
        return false;
    for (int i = 0; i < 16; ++i)
    {
        const float v = clip_to_prev_clip[i];
        if (!std::isfinite(v))
            return false;
        const float expected = ((i % 5) == 0) ? 1.0f : 0.0f;
        if (std::fabs(v - expected) > eps)
            return false;
    }
    return true;
}

// 2026-12-25（DLSS SR 静态世界 FP32 运动矢量去量化）：
// 底向上像素坐标 (pixel_x, pixel_y_bottom) 的 CPU oracle，精确复现 g_dequant_upscale_mv_hlsl。
// 内部直接实现基于 10-bit 真实量化步长 q1_cam_px 的门控 cam_gate 与 w_cam，避免与无门控的
// dequantize_static_mv_pixel 混用。
// 2026-12-28（Issue #38）：新增 motion_raw_b 角色/动态掩码排除（!(b <= 0.5f) 跳过，含 NaN），
// 并将 cam_gate 改为仅由 cam_mv 派生的 q1_cam_px ∈ [0.45, 0.90] px。
inline MvDequantOut dequantize_static_upscale_mv_pixel(float pixel_x, float pixel_y_bottom,
                                                       float z_ndc, float raw_mv_x, float raw_mv_y,
                                                       const float clip_to_prev_clip[16],
                                                       float render_w, float render_h,
                                                       float motion_raw_b = 0.0f) noexcept
{
    const MvDequantOut fail_open { raw_mv_x, raw_mv_y, false };
    if (!(motion_raw_b <= 0.5f))
        return fail_open;
    const double w = static_cast<double>(render_w);
    const double h = static_cast<double>(render_h);
    if (!(w > 0.0) || !(h > 0.0) || clip_to_prev_clip == nullptr)
        return fail_open;
    if (!std::isfinite(z_ndc) || !std::isfinite(raw_mv_x) || !std::isfinite(raw_mv_y))
        return fail_open;

    const double px = static_cast<double>(pixel_x);
    const double y_top = (h - 1.0) - static_cast<double>(pixel_y_bottom);
    const double z = static_cast<double>(z_ndc);
    const double uv_x = (px + 0.5) / w;
    const double uv_y = (y_top + 0.5) / h;
    // 顶左原点 UV → NDC（y 向上）。
    const double cur_ndc_x = uv_x * 2.0 - 1.0;
    const double cur_ndc_y = 1.0 - uv_y * 2.0;

    // clip_to_prev_clip 按 4 行 float4 行向量索引：
    // prev_clip = cur_ndc.x * row0 + cur_ndc.y * row1 + z_ndc * row2 + row3。
    const double r0x = static_cast<double>(clip_to_prev_clip[0]);
    const double r0y = static_cast<double>(clip_to_prev_clip[1]);
    const double r0w = static_cast<double>(clip_to_prev_clip[3]);
    const double r1x = static_cast<double>(clip_to_prev_clip[4]);
    const double r1y = static_cast<double>(clip_to_prev_clip[5]);
    const double r1w = static_cast<double>(clip_to_prev_clip[7]);
    const double r2x = static_cast<double>(clip_to_prev_clip[8]);
    const double r2y = static_cast<double>(clip_to_prev_clip[9]);
    const double r2w = static_cast<double>(clip_to_prev_clip[11]);
    const double r3x = static_cast<double>(clip_to_prev_clip[12]);
    const double r3y = static_cast<double>(clip_to_prev_clip[13]);
    const double r3w = static_cast<double>(clip_to_prev_clip[15]);
    const double prev_clip_x = cur_ndc_x * r0x + cur_ndc_y * r1x + z * r2x + r3x;
    const double prev_clip_y = cur_ndc_x * r0y + cur_ndc_y * r1y + z * r2y + r3y;
    const double prev_clip_w = cur_ndc_x * r0w + cur_ndc_y * r1w + z * r2w + r3w;
    // prev_clip.w 必须严格大于 1e-5 且有限：+Inf 满足 > 1e-5，必须显式排除。
    if (!(prev_clip_w > 1e-5) || std::isnan(prev_clip_w) || std::isinf(prev_clip_w))
        return fail_open;
    if (!std::isfinite(prev_clip_x) || !std::isfinite(prev_clip_y))
        return fail_open;

    const double prev_ndc_x = prev_clip_x / prev_clip_w;
    const double prev_ndc_y = prev_clip_y / prev_clip_w;
    const double prev_uv_x = prev_ndc_x * 0.5 + 0.5;
    const double prev_uv_y = 0.5 - prev_ndc_y * 0.5;
    const double cam_mv_x = prev_uv_x - uv_x;
    const double cam_mv_y = prev_uv_y - uv_y;
    if (!std::isfinite(cam_mv_x) || !std::isfinite(cam_mv_y))
        return fail_open;
    if (!std::isfinite(static_cast<float>(cam_mv_x)) ||
        !std::isfinite(static_cast<float>(cam_mv_y)))
        return fail_open;

    // 2026-12-28（Issue #38）：仅由 cam_mv 派生的 10-bit 平方编码 1 LSB 像素步长门控，
    // 严禁混入 abs(game_mv)，防止低速镜头或静止镜头下的高速动态物体误触发。
    const double d_cam_x = 0.5 * std::sqrt(std::fabs(cam_mv_x));
    const double d_cam_y = 0.5 * std::sqrt(std::fabs(cam_mv_y));
    const double min_d = 1.0 / 1023.0;
    const double q1_cam_x = 8.0 * std::fmax(d_cam_x, min_d) / 1023.0;
    const double q1_cam_y = 8.0 * std::fmax(d_cam_y, min_d) / 1023.0;
    const double q1_cam_px_max = std::fmax(q1_cam_x * w, q1_cam_y * h);
    double s = (q1_cam_px_max - 0.45) / (0.90 - 0.45);
    if (s < 0.0)
        s = 0.0;
    else if (s > 1.0)
        s = 1.0;
    const double cam_gate = s * s * (3.0 - 2.0 * s);
    if (!(cam_gate > 0.0))
        return fail_open;

    // SR 共享缓冲为顶向下/Y 翻转约定：计算前翻到顶左坐标系，写回前再翻回。
    const double game_mv_x = static_cast<double>(raw_mv_x);
    const double game_mv_y = -static_cast<double>(raw_mv_y);
    const double d_est_x =
        0.5 * std::sqrt(std::fmax(std::fabs(cam_mv_x), std::fabs(game_mv_x)));
    const double d_est_y =
        0.5 * std::sqrt(std::fmax(std::fabs(cam_mv_y), std::fabs(game_mv_y)));
    const double q1_x = 8.0 * std::fmax(d_est_x, min_d) / 1023.0;
    const double q1_y = 8.0 * std::fmax(d_est_y, min_d) / 1023.0;
    const double err_x = std::fabs(game_mv_x - cam_mv_x);
    const double err_y = std::fabs(game_mv_y - cam_mv_y);
    const double lo_x = 1.0 * q1_x + 0.35 / w;
    const double lo_y = 1.0 * q1_y + 0.35 / h;
    const double hi_x = 1.75 * q1_x + 0.75 / w;
    const double hi_y = 1.75 * q1_y + 0.75 / h;
    double t_x = (err_x - lo_x) / std::fmax(hi_x - lo_x, 1e-7);
    double t_y = (err_y - lo_y) / std::fmax(hi_y - lo_y, 1e-7);
    if (t_x < 0.0)
        t_x = 0.0;
    else if (t_x > 1.0)
        t_x = 1.0;
    if (t_y < 0.0)
        t_y = 0.0;
    else if (t_y > 1.0)
        t_y = 1.0;
    const double tb = std::fmax(t_x, t_y);
    const double blend = tb * tb * (3.0 - 2.0 * tb);
    const double w_cam = (1.0 - blend) * cam_gate;
    if (!(w_cam > 0.0))
        return fail_open;

    const double out_top_x = game_mv_x + (cam_mv_x - game_mv_x) * w_cam;
    const double out_top_y = game_mv_y + (cam_mv_y - game_mv_y) * w_cam;
    MvDequantOut out;
    out.x = static_cast<float>(out_top_x);
    out.y = static_cast<float>(-out_top_y);
    out.replaced = (out.x != raw_mv_x || out.y != raw_mv_y);
    return out;
}

// 2026-12-25（DLSS SR 静态世界 FP32 运动矢量去量化）：
// 超分侧跨帧相机追踪器，隔离于 DLSS-G 历史之外；任何无效/切换/分辨率变更/显式复位
// 都清除历史并阻断当帧重投影，避免用陈旧位姿去量化当前帧。
struct UpscaleCameraTracker
{
    CameraBasis prev_cam {};
    bool has_prev = false;
    std::uint64_t last_instance_key = 0;
    std::uint32_t last_rw = 0;
    std::uint32_t last_rh = 0;

    void reset() noexcept
    {
        prev_cam = CameraBasis {};
        has_prev = false;
        last_instance_key = 0;
        last_rw = 0;
        last_rh = 0;
    }

    bool step(const CameraPoseInput &pose_in, std::uint32_t rw, std::uint32_t rh,
              std::uint64_t instance_key, bool frame_reset,
              float out_clip_to_prev[16]) noexcept
    {
        if (!pose_in.valid || pose_in.orthographic || pose_in.camera_id == 0u ||
            rw == 0u || rh == 0u)
        {
            has_prev = false;
            return false;
        }
        CameraPoseInput cam_in = pose_in;
        cam_in.aspect = static_cast<float>(rw) / static_cast<float>(rh);
        CameraBasis cur {};
        if (!decode_unity_camera_basis(cam_in, cur))
        {
            has_prev = false;
            return false;
        }
        const bool effective_reset = frame_reset || !has_prev ||
                                     (prev_cam.camera_id != cur.camera_id) ||
                                     (last_instance_key != instance_key) ||
                                     (last_rw != rw) || (last_rh != rh);
        const CameraMatricesResult cm =
            compute_camera_matrices(cur, has_prev ? &prev_cam : nullptr, effective_reset);
        if (!cm.valid)
        {
            has_prev = false;
            return false;
        }
        prev_cam = cur;
        has_prev = true;
        last_instance_key = instance_key;
        last_rw = rw;
        last_rh = rh;
        if (cm.has_prev_reprojection && !effective_reset &&
            !is_identity_reprojection(cm.clip_to_prev_clip))
        {
            if (out_clip_to_prev != nullptr)
            {
                for (int i = 0; i < 16; ++i)
                    out_clip_to_prev[i] = cm.clip_to_prev_clip[i];
            }
            return true;
        }
        return false;
    }
};

// 2026-12-23（DLSS-G 无深度半透明布料/丝带前景深度补全）：
// 原神半透明丝带/内层裙摆像素满足 reactiveB>0.5 且 (stencil & 4)==0（无深度写入），
// 其深度缓冲残留远景背景，与前景运动矢量冲突导致 DLSS-G 解遮挡产生黑灰糊块与双影。
// 本组纯逻辑函数计算 1/4 分辨率 Jump-Flooding 参数并给出逐像素回写判据（零 D3D/Win32/SL 依赖）。
struct ClothDepthRepairParams
{
    std::uint32_t quarter_w = 0;
    std::uint32_t quarter_h = 0;
    std::uint32_t max_radius_cells = 0;
    std::uint32_t max_radius_cells_sq = 0;
    std::uint32_t jfa_steps[6] {};
    std::uint32_t jfa_step_count = 0;
    bool valid = false;
};

inline ClothDepthRepairParams compute_cloth_depth_repair_params(std::uint32_t render_w,
                                                                std::uint32_t render_h) noexcept
{
    ClothDepthRepairParams out {};
    if (render_w == 0u || render_h == 0u ||
        render_w > 65535u * 4u || render_h > 65535u * 4u)
        return out;
    out.quarter_w = (render_w + 3u) / 4u;
    out.quarter_h = (render_h + 3u) / 4u;
    const std::uint32_t scaled_px =
        static_cast<std::uint32_t>(std::lround(static_cast<double>(render_h) * 0.08));
    const std::uint32_t max_radius_px = scaled_px > 96u ? scaled_px : 96u;
    std::uint32_t cells = (max_radius_px + 3u) / 4u;
    if (cells > 63u)
        cells = 63u;
    if (cells == 0u)
        cells = 1u;
    out.max_radius_cells = cells;
    out.max_radius_cells_sq = cells * cells;
    std::uint32_t p = 32u;
    while (p > cells)
        p >>= 1u;
    if (p == 0u)
        p = 1u;
    while (p >= 1u && out.jfa_step_count < 6u)
    {
        out.jfa_steps[out.jfa_step_count++] = p;
        if (p == 1u)
            break;
        p >>= 1u;
    }
    out.valid = out.jfa_step_count > 0u;
    return out;
}

// 2026-12-25（DLSS SR 共享深度 1/4 JFA 前景布料深度补全）：
// 格式门控与 DLSS-G 跳过判据纯函数化，供 NgxBackend / Ngx12Backend / NgxDlssG / 单测共用，
// 避免多处手写 DXGI_FORMAT 编号漂移。motion 排除 9u（R16G16B16A16_TYPELESS），
// 否则 resolved_r10_or_r16_srv_format 返回 24u 会导致 CreateShaderResourceView 报 E_INVALIDARG。
inline bool is_cloth_supported_depth_format(std::uint32_t dxgi_fmt) noexcept
{
    return dxgi_fmt == 19u || dxgi_fmt == 20u || dxgi_fmt == 21u || dxgi_fmt == 22u;
}

inline bool is_cloth_supported_motion_format(std::uint32_t dxgi_fmt) noexcept
{
    return dxgi_fmt == 23u || dxgi_fmt == 24u || dxgi_fmt == 11u;
}

// SR 侧已完成共享深度补全时：若本帧尚未写 flip_targets->depth_uav（!flip_written），
// DLSS-G 后续直接翻转已修补的 depth_d11 即可跳过重复 JFA；若已写入（flip_written），
// 仅当双 UAV Apply 确实同步回写了 top-down 目标（wrote_flip）才允许跳过。
inline bool should_skip_dlssg_cloth_repair(bool sr_repaired, bool flip_written,
                                           bool wrote_flip) noexcept
{
    return sr_repaired && (!flip_written || wrote_flip);
}

inline bool repair_cloth_depth_decide_pixel(float cur_depth, bool reactive_high,
                                            bool stencil_opaque, bool seed_valid,
                                            std::uint32_t dist_cells_sq,
                                            std::uint32_t max_radius_cells_sq,
                                            float seed_depth, float &out_depth) noexcept
{
    out_depth = cur_depth;
    if (!reactive_high || stencil_opaque || !seed_valid)
        return false;
    if (dist_cells_sq > max_radius_cells_sq)
        return false;
    if (!std::isfinite(seed_depth) || !(seed_depth > 0.0f))
        return false;
    if (std::isfinite(cur_depth) && !(seed_depth > cur_depth))
        return false;
    out_depth = seed_depth;
    return true;
}

// 2026-12-25（DLSS-G 融合 cloth_apply + dequant_mv，[32,8,1] 4px/thread 合并访存）：
// 线程组 x 方向覆盖 32*4 = 128 列、y 方向覆盖 8 行；与独立 kClothDepthApplyHlsl 及
// 融合 kClothApplyDequantMvHlsl 共用同一派发组数计算与 80 字节常量缓冲布局（零 D3D/Win32/SL 依赖）。
struct ClothApplyDispatchGroups
{
    std::uint32_t gx = 0;
    std::uint32_t gy = 0;
    bool valid = false;
};

inline ClothApplyDispatchGroups compute_cloth_apply_dispatch_groups(std::uint32_t w,
                                                                    std::uint32_t h) noexcept
{
    ClothApplyDispatchGroups out {};
    if (w == 0u || h == 0u || w > 65535u * 4u || h > 65535u * 4u)
        return out;
    out.gx = (w + 127u) / 128u;
    out.gy = (h + 7u) / 8u;
    out.valid = true;
    return out;
}

// 2026-12-25（DLSS-G 布料深度 Seed/JFA 拆分与合并访存）：
// Seed Pass 为 [numthreads(32, 4, 1)] 每 4 线程协作 1 个 4×4 块，每组覆盖 8×4 个 1/4 分辨率格。
inline ClothApplyDispatchGroups compute_cloth_seed_dispatch_groups(std::uint32_t qw,
                                                                   std::uint32_t qh) noexcept
{
    ClothApplyDispatchGroups out {};
    if (qw == 0u || qh == 0u || qw > 65535u || qh > 65535u)
        return out;
    out.gx = (qw + 7u) / 8u;
    out.gy = (qh + 3u) / 4u;
    out.valid = true;
    return out;
}

// JFA Pass 为 [numthreads(32, 4, 1)] 每线程沿 x 隔 32 列处理 2 格，每组覆盖 64×4 个 1/4 分辨率格。
inline ClothApplyDispatchGroups compute_cloth_jfa_dispatch_groups(std::uint32_t qw,
                                                                  std::uint32_t qh) noexcept
{
    ClothApplyDispatchGroups out {};
    if (qw == 0u || qh == 0u || qw > 65535u || qh > 65535u)
        return out;
    out.gx = (qw + 63u) / 64u;
    out.gy = (qh + 3u) / 4u;
    out.valid = true;
    return out;
}

struct alignas(16) ClothApplyDequantCb
{
    float clip_to_prev_clip[16] {};
    std::uint32_t max_radius_sq = 0;
    std::uint32_t pad0 = 0;
    std::uint32_t pad1 = 0;
    std::uint32_t pad2 = 0;
};
static_assert(sizeof(ClothApplyDequantCb) == 80u, "ClothApplyDequantCb must be 80 bytes");

inline ClothApplyDequantCb pack_cloth_apply_dequant_cb(const float clip_to_prev_clip[16],
                                                       std::uint32_t max_radius_sq) noexcept
{
    ClothApplyDequantCb cb {};
    if (clip_to_prev_clip != nullptr)
    {
        for (int i = 0; i < 16; ++i)
            cb.clip_to_prev_clip[i] = clip_to_prev_clip[i];
    }
    cb.max_radius_sq = max_radius_sq;
    cb.pad0 = 0u;
    cb.pad1 = 0u;
    cb.pad2 = 0u;
    return cb;
}

// 2026-12-24（重叠期 passthrough 输出备选）：多实例重叠期非接管实例的 passthrough 输出纹理
// 只需作为同一 Present 帧内的可接受备选，不跨帧持久；固定 4 槽避免无界增长/堆分配，
// 定义在 NGX+DLSSG 开关之外，供全构型纯逻辑单测直接覆盖。
struct UiExpectedOutputs
{
    static constexpr std::size_t kMaxAlts = 4;
    const void *primary = nullptr;
    const void *alts[kMaxAlts] {};
    std::size_t alt_count = 0;

    void set_primary(const void *ptr) noexcept { primary = ptr; }
    void add_alt(const void *ptr) noexcept
    {
        if (ptr == nullptr || ptr == primary || matches(ptr) || alt_count >= kMaxAlts)
            return;
        alts[alt_count++] = ptr;
    }
    // 2027-01-02（同帧双路 SR）：原生直通可先登记备选，any() 不能证明已有有效的首路提交。
    void add_duplicate_output(const void *ptr, std::uint32_t display_w, std::uint32_t display_h,
                              std::uint32_t expected_w, std::uint32_t expected_h,
                              bool accepted, bool armed) noexcept
    {
        if (!accepted || !armed || primary == nullptr || expected_w == 0u || expected_h == 0u ||
            display_w != expected_w || display_h != expected_h)
            return;
        add_alt(ptr);
    }
    bool matches(const void *ptr) const noexcept
    {
        if (ptr == nullptr)
            return false;
        if (ptr == primary)
            return true;
        for (std::size_t i = 0; i < alt_count; ++i)
        {
            if (alts[i] == ptr)
                return true;
        }
        return false;
    }
    bool any() const noexcept { return primary != nullptr || alt_count != 0u; }
    void clear_primary() noexcept { primary = nullptr; }
    void clear_alts() noexcept
    {
        for (std::size_t i = 0; i < kMaxAlts; ++i)
            alts[i] = nullptr;
        alt_count = 0u;
    }
    void clear_all() noexcept
    {
        clear_primary();
        clear_alts();
    }
};

// 2026-12-25（OSD 超分后端与 DLSS-G 热切换协同）：
// 统一提交门控纯谓词，供运行期各入口与单测共用。
inline constexpr bool dlssg_should_submit_frame(bool active, bool disabled, bool exiting,
                                                bool user_fg_enabled,
                                                bool upscaler_paused) noexcept
{
    return active && !disabled && !exiting && user_fg_enabled && !upscaler_paused;
}

// 2026-12-25（OSD/FPS 浮窗 FG 呈现帧率检测）：
// 将 Streamline 回报的 numFramesActuallyPresented 钳制到 [1, 6]，避免 0 或异常大值污染 FPS 统计。
inline constexpr std::uint32_t clamp_presented_frames(std::uint32_t raw) noexcept
{
    return raw < 1u ? 1u : (raw > 6u ? 6u : raw);
}

// 2026-12-27（MFG 倍率切换追踪）：返回模式对应的目标呈现倍率。
// Off->1u，Dynamic->2u（只需确认已进入 FG），On->gen+1（越界回落 2u），非法枚举保守返回 1u。
inline constexpr std::uint32_t expected_presented_for_mode(
    Mode mode, std::uint32_t num_frames_to_generate) noexcept
{
    if (mode == Mode::Off)
        return 1u;
    if (mode == Mode::Dynamic)
        return 2u;
    if (mode == Mode::On)
    {
        return (num_frames_to_generate >= 1u && num_frames_to_generate <= 5u)
                   ? (num_frames_to_generate + 1u)
                   : 2u;
    }
    return 1u;
}

// 2026-12-27（DLSS-G 审计 Batch B）：计算旧共享资源的安全淘汰围栏值。
// g_last_v_post 可能为 0（首帧/交换链重建后/v_post 失败）或已被 GPU 提前完成；
// 饱和加 1 确保至少等待下一帧 Present 围栏完成后才释放。
inline constexpr std::uint64_t compute_retire_fence_val(std::uint64_t last_v_post) noexcept
{
    constexpr std::uint64_t kMaxU64 = ~static_cast<std::uint64_t>(0u);
    return (last_v_post == kMaxU64) ? kMaxU64 : (last_v_post + 1u);
}

// 2026-12-27（DLSS-G 审计 Batch C）：slDLSSGGetState 的 numFramesActuallyPresented
// 定义为「自上次 slDLSSGGetState 以来呈现的帧数」。当 Present 后立即查询输入完成围栏时，
// 若同帧 on_present_post 再次调用 slDLSSGGetState 读到 0，优先回退到本次查询记录的帧数。
inline constexpr std::uint32_t resolve_presented_frames_after_inputs_query(
    std::uint32_t post_presented,
    std::uint32_t inputs_query_presented) noexcept
{
    return post_presented > 0u ? post_presented : inputs_query_presented;
}

// 2026-12-27（DLSS-G 审计 Batch C）：判定是否需要对 DLSSGState::inputsProcessingCompletionFence
// 在呈现队列插入 GPU Wait（设备移除哨兵 UINT64_MAX、非激活帧、0 值或已完成均跳过）。
inline constexpr bool should_wait_dlssg_inputs_fence(
    bool fg_active,
    std::uint64_t fence_val,
    std::uint64_t completed_val) noexcept
{
    constexpr std::uint64_t kMaxU64 = ~static_cast<std::uint64_t>(0u);
    return fg_active && fence_val != 0u && completed_val != kMaxU64 &&
           completed_val < fence_val;
}

// 2026-12-27（DLSS-G PCL Ping 握手）：Windows RegisterWindowMessageW 合法消息号范围 [0xC000, 0xFFFF]。
inline constexpr bool is_valid_pcl_ping_message(std::uint32_t msg) noexcept
{
    return msg >= 0xC000u && msg <= 0xFFFFu;
}

// 2026-12-26（SDR RTV 16 槽指针缓存，对齐 D3D12SwapChainProxy）：
// 纯逻辑、零 <array>/Win32/D3D 依赖，供运行期（NgxDlssG.cpp）与单测（NgxDlssGTest.cpp）共用。
// 命中时跳过 on_sdr_om_set_render_targets() 中每帧的 ID3D11RenderTargetView::GetResource 调用。
struct SdrRtvBbCache
{
    static constexpr std::size_t kBbSlots = 2u;
    static constexpr std::size_t kNonBbSlots = 16u;

    enum class Lookup : std::uint8_t
    {
        Miss = 0,
        HitBb = 1,
        HitNonBb = 2,
    };

    const void *bb_tex = nullptr;
    const void *bb_rtvs[kBbSlots] {};
    std::uint32_t bb_cursor = 0u;
    const void *non_bb_rtvs[kNonBbSlots] {};
    std::uint32_t non_bb_cursor = 0u;

    void clear() noexcept
    {
        bb_tex = nullptr;
        for (std::size_t i = 0; i < kBbSlots; ++i)
            bb_rtvs[i] = nullptr;
        bb_cursor = 0u;
        for (std::size_t i = 0; i < kNonBbSlots; ++i)
            non_bb_rtvs[i] = nullptr;
        non_bb_cursor = 0u;
    }

    Lookup lookup(const void *cur_bb_tex, const void *rtv0) noexcept
    {
        // 解绑 RTV（nullptr）不能清空整表，否则 UI 阶段穿插 Clear/Unbind 会让跨帧缓存失效。
        if (rtv0 == nullptr)
            return Lookup::Miss;
        if (cur_bb_tex == nullptr || cur_bb_tex != bb_tex)
        {
            clear();
            if (cur_bb_tex != nullptr)
                bb_tex = cur_bb_tex;
            return Lookup::Miss;
        }
        for (std::size_t i = 0; i < kBbSlots; ++i)
        {
            if (bb_rtvs[i] == rtv0)
                return Lookup::HitBb;
        }
        for (std::size_t i = 0; i < kNonBbSlots; ++i)
        {
            if (non_bb_rtvs[i] == rtv0)
                return Lookup::HitNonBb;
        }
        return Lookup::Miss;
    }

    void record(const void *cur_bb_tex, const void *rtv0, bool is_bb) noexcept
    {
        if (cur_bb_tex == nullptr || rtv0 == nullptr)
            return;
        if (cur_bb_tex != bb_tex)
        {
            clear();
            bb_tex = cur_bb_tex;
        }
        if (is_bb)
        {
            for (std::size_t i = 0; i < kNonBbSlots; ++i)
            {
                if (non_bb_rtvs[i] == rtv0)
                    non_bb_rtvs[i] = nullptr;
            }
            for (std::size_t i = 0; i < kBbSlots; ++i)
            {
                if (bb_rtvs[i] == rtv0)
                    return;
            }
            bb_rtvs[bb_cursor] = rtv0;
            bb_cursor = (bb_cursor + 1u) % static_cast<std::uint32_t>(kBbSlots);
        }
        else
        {
            for (std::size_t i = 0; i < kBbSlots; ++i)
            {
                if (bb_rtvs[i] == rtv0)
                    bb_rtvs[i] = nullptr;
            }
            for (std::size_t i = 0; i < kNonBbSlots; ++i)
            {
                if (non_bb_rtvs[i] == rtv0)
                    return;
            }
            non_bb_rtvs[non_bb_cursor] = rtv0;
            non_bb_cursor = (non_bb_cursor + 1u) % static_cast<std::uint32_t>(kNonBbSlots);
        }
    }
};

// 2026-12-30（XeFG 双缓冲共享输入 Ping-Pong）：
// 仅 XeFG 原生模式启用 [2] 槽 Ping-Pong 共享输入，避免下一帧 D3D11 CS 覆写上一帧 XeFG
// 尚未读完的 Depth/MV/HUDLess；上游原生 DLSS-G 严格固定槽 0，永不分配槽 1。
inline constexpr std::uint32_t kInputBankCount = 2u;

inline constexpr std::uint32_t select_input_bank(bool xefg_mode, std::uint32_t raw_idx) noexcept
{
    return xefg_mode ? (raw_idx & 1u) : 0u;
}

inline constexpr std::uint32_t next_input_bank_after_present(
    bool xefg_mode, bool was_3d_submitted, std::int32_t present_hr,
    std::uint32_t cur_idx) noexcept
{
    if (!xefg_mode)
        return 0u;
    return (was_3d_submitted && present_hr >= 0) ? ((cur_idx ^ 1u) & 1u) : (cur_idx & 1u);
}

struct InputBankFlipper
{
    std::uint32_t active_bank = 0u;
    bool hudless_ready_this_frame = false;

    void reset() noexcept
    {
        active_bank = 0u;
        hudless_ready_this_frame = false;
    }

    std::uint32_t current(bool xefg_mode) const noexcept
    {
        return select_input_bank(xefg_mode, active_bank);
    }

    void on_frame_begin() noexcept
    {
        hudless_ready_this_frame = false;
    }

    void on_hudless_written() noexcept
    {
        hudless_ready_this_frame = true;
    }

    // 2027-01-02（CO-H4-2-HUDLESS-FRESH-01）：原生 DLSS-G 与 XeFG 统一要求本帧真实写入 HUDLess，
    // 杜绝导出/缓存写入失败或并发早退时消费上一帧残留；保持单行体便于等行数对抗变异。
    static constexpr bool can_use_hudless_for_frame(
        bool xefg_mode, bool cache_valid, bool ready_this_frame) noexcept
    {
        (void)xefg_mode;
        return cache_valid && ready_this_frame;
    }

    bool can_use_hudless(bool xefg_mode, bool cache_valid) const noexcept
    {
        return can_use_hudless_for_frame(xefg_mode, cache_valid, hudless_ready_this_frame);
    }

    std::uint32_t on_present_post(bool xefg_mode, bool was_3d_submitted,
                                  std::int32_t present_hr = 0) noexcept
    {
        active_bank = next_input_bank_after_present(
            xefg_mode, was_3d_submitted, present_hr, active_bank);
        hudless_ready_this_frame = false;
        return active_bank;
    }
};

// 2027-01-02（CO-TRANS-OUTLINE-MV-01）：半透明布料/飘带反面描边 MV 源头修复纯逻辑层。
// 放在 NGX/DLSSG 宏外，供运行期与独立离线测试共用同一份规格与 CPU 参考实现。
inline constexpr int kTransOutlineMvRepairRadius = 2;
inline constexpr float kTransOutlineMvRepairMinRelDiff = -0.05f;
inline constexpr float kTransOutlineMvRepairMaxRelDiff = 0.25f;

inline constexpr bool should_run_trans_outline_mv_repair(
    bool repair_enabled,
    bool xefg_mode,
    bool live_dsv_depth_active,
    bool has_frozen_depth,
    bool frozen_differs_from_live,
    bool frame_accepted,
    bool flip_ok) noexcept
{
    return repair_enabled && !xefg_mode && live_dsv_depth_active &&
           has_frozen_depth && frozen_differs_from_live &&
           frame_accepted && flip_ok;
}

struct TransOutlineMvRepairStats
{
    std::uint32_t candidate_pixels = 0u;
    std::uint32_t repaired_pixels = 0u;
    std::uint32_t skipped_pixels = 0u;
};

// CPU 参考实现：in_live_depth/in_mv_*/out_mv_* 为顶向下翻转坐标系，
// in_raw_b/in_frozen_depth 为原始底向上坐标系（按 raw_y = h - 1 - y 采样），逐位对齐 HLSL。
inline TransOutlineMvRepairStats repair_trans_outline_mv_cpu(
    const float *in_live_depth,
    const float *in_mv_x,
    const float *in_mv_y,
    const float *in_raw_b,
    const float *in_frozen_depth,
    std::uint32_t w,
    std::uint32_t h,
    float *out_mv_x,
    float *out_mv_y) noexcept
{
    TransOutlineMvRepairStats stats {};
    if (in_live_depth == nullptr || in_mv_x == nullptr || in_mv_y == nullptr ||
        in_raw_b == nullptr || in_frozen_depth == nullptr ||
        out_mv_x == nullptr || out_mv_y == nullptr || w == 0u || h == 0u)
        return stats;

    const int iw = static_cast<int>(w);
    const int ih = static_cast<int>(h);
    const int r = kTransOutlineMvRepairRadius;

    for (std::uint32_t uy = 0u; uy < h; ++uy)
    {
        const int py = static_cast<int>(uy);
        const std::size_t row = static_cast<std::size_t>(uy) * w;
        const std::size_t raw_row = static_cast<std::size_t>(h - 1u - uy) * w;
        for (std::uint32_t ux = 0u; ux < w; ++ux)
        {
            const int px = static_cast<int>(ux);
            const std::size_t idx = row + ux;
            const std::size_t raw_idx = raw_row + ux;

            const float mv_px = in_mv_x[idx];
            const float mv_py = in_mv_y[idx];
            const float d_p = in_live_depth[idx];
            const float fz_p = in_frozen_depth[raw_idx];
            const bool fg_p = in_raw_b[raw_idx] > 0.5f;

            if (fg_p || !is_finite_f32_bits(d_p) || !is_finite_f32_bits(fz_p) ||
                !(d_p > 0.0f) || !(fz_p >= 0.0f) || !(d_p > fz_p))
            {
                out_mv_x[idx] = mv_px;
                out_mv_y[idx] = mv_py;
                ++stats.skipped_pixels;
                continue;
            }

            ++stats.candidate_pixels;
            bool found = false;
            std::uint32_t best_dist2 = 0u;
            float best_d = 0.0f;
            int best_qx = px;
            int best_qy = py;

            for (int dy = -r; dy <= r; ++dy)
            {
                const int qy = py + dy;
                if (qy < 0 || qy >= ih)
                    continue;
                const std::size_t q_row = static_cast<std::size_t>(qy) * w;
                const std::size_t q_raw_row =
                    static_cast<std::size_t>(h - 1u - static_cast<std::uint32_t>(qy)) * w;
                for (int dx = -r; dx <= r; ++dx)
                {
                    if (dx == 0 && dy == 0)
                        continue;
                    const int qx = px + dx;
                    if (qx < 0 || qx >= iw)
                        continue;
                    const std::size_t q_idx = q_row + static_cast<std::size_t>(qx);
                    const std::size_t q_raw_idx = q_raw_row + static_cast<std::size_t>(qx);
                    if (!(in_raw_b[q_raw_idx] > 0.5f))
                        continue;

                    const float d_q = in_live_depth[q_idx];
                    const float fz_q = in_frozen_depth[q_raw_idx];
                    if (!is_finite_f32_bits(d_q) || !is_finite_f32_bits(fz_q) ||
                        !(d_q > 0.0f) || !(fz_q >= 0.0f) || !(d_q > fz_q))
                        continue;

                    const float denom = d_q > 1e-6f ? d_q : 1e-6f;
                    const float rel = (d_q - d_p) / denom;
                    if (!(rel >= kTransOutlineMvRepairMinRelDiff &&
                          rel <= kTransOutlineMvRepairMaxRelDiff))
                        continue;

                    const std::uint32_t cand_dist2 =
                        static_cast<std::uint32_t>(dx * dx + dy * dy);
                    if (!found ||
                        cand_dist2 < best_dist2 ||
                        (cand_dist2 == best_dist2 &&
                         (d_q > best_d ||
                          (d_q == best_d &&
                           (qy < best_qy || (qy == best_qy && qx < best_qx))))))
                    {
                        found = true;
                        best_dist2 = cand_dist2;
                        best_d = d_q;
                        best_qx = qx;
                        best_qy = qy;
                    }
                }
            }

            if (found)
            {
                const std::size_t best_idx =
                    static_cast<std::size_t>(best_qy) * w + static_cast<std::size_t>(best_qx);
                out_mv_x[idx] = in_mv_x[best_idx];
                out_mv_y[idx] = in_mv_y[best_idx];
                ++stats.repaired_pixels;
            }
            else
            {
                out_mv_x[idx] = mv_px;
                out_mv_y[idx] = mv_py;
                ++stats.skipped_pixels;
            }
        }
    }

    return stats;
}

#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)

using Microsoft::WRL::ComPtr;

// 2026-12-21（P3）：Depth/MV 预处理 CS 融合 Y 轴翻转的预取目标（调用方在 Ngx12 g_mutex 之前填充）。
// 析构遇 g_exiting 只 Detach()（loader-lock 纪律）；非退出期正常 Release。
struct DlssgFlipTargets
{
    bool valid = false;
    ID3D11Device *dev = nullptr;
    std::uint64_t epoch = 0;
    std::uint32_t w = 0;
    std::uint32_t h = 0;
    ComPtr<ID3D11UnorderedAccessView> depth_uav;
    ComPtr<ID3D11UnorderedAccessView> mv_uav;
    ~DlssgFlipTargets() noexcept;
};

// 2026-12-21（P2-2B）：HDR/PQ 与下采样 CS 双 UAV 融合的 HUDLess 预取目标。
struct DlssgHudlessTarget
{
    bool valid = false;
    ID3D11Device *dev = nullptr;
    std::uint64_t epoch = 0;
    std::uint32_t w = 0;
    std::uint32_t h = 0;
    std::uint32_t fmt = 0;
    ComPtr<ID3D11UnorderedAccessView> hudless_uav;
    ~DlssgHudlessTarget() noexcept;
};

bool prepare_flip_depth_mv_uavs(DlssgFlipTargets &out) noexcept;
bool prepare_hudless_uav(DlssgHudlessTarget &out) noexcept;
void note_dispatch_fusion(bool did_flip, bool hudless_written,
                          bool did_cloth_repair = false) noexcept;
bool is_active() noexcept;
bool is_runtime_active() noexcept;
bool is_upscaler_paused() noexcept;
std::uint32_t last_presented_frames() noexcept;
std::uint32_t pcl_ping_message() noexcept;
void on_pcl_ping_message() noexcept;
void set_upscaler_paused(bool paused) noexcept;
// 2026-12-31（N 卡 DLSS-G 后台/失焦挂起）：代理在窗口失焦/最小化时挂起 DLSS-G 提交，回前台恢复。
// XeFG 模式下直接早退（行为不变）；挂起只清 token/primed/选项缓存并下发 eOff，仅门控提交，
// 不改 FrameStateMachine::suspended（避免清掉窗口操作失败留下的粘滞暂停态）。
void set_background_suspended(bool background) noexcept;
// 2027-01-02（H4-1 §49）：长间隔重置独立入口（取代代理侧 on_background(true/false) 双连发），
// 防止同帧活跃 3D token 上重复提交 slSetConstants 并避免孤立 token。
void on_gap_reset_pre() noexcept;
// 2026-12-25（Reflex Boost 热切）：记录目标 Boost 模式并置脏，由建链或下一帧 Present 前安全下发。
void set_reflex_boost(bool boost) noexcept;
bool is_reflex_boost() noexcept;
// 2026-12-28（OSD 按真实能力展示 DLSS-G 倍率）：返回 slDLSSGGetState 探测到的 MFG 能力拷贝。
// g_mfg_caps 为文件局部且受 g_control_mutex 保护，这里在锁内拷贝后返回，调用方不得持该锁调用。
MfgCapabilities mfg_capabilities() noexcept;

// ---- 运行期回调解耦（不依赖其他模块符号）----
using PoolExportFn = bool (*)(void *user, void *snapshot_out);
using GetCompletedFenceFn = bool (*)(void *user, std::uint64_t &out);

void set_pool_exporter(PoolExportFn fn, void *user) noexcept;
void set_completed_fence_getter(GetCompletedFenceFn fn, void *user) noexcept;
void set_on_activated_callback(void (*fn)()) noexcept;
void set_conflict_probe(PrecheckInput (*fn)()) noexcept;
void set_log_callback(void (*fn)(int level, const char *msg)) noexcept;
void set_mfg_config(const MfgConfig &cfg) noexcept;
// 2026-12-27（DLSS-G 帧生成渲染预设）：启动期在 slInit 前设定（0=默认不挂钩，1=A，2=B，3=C）。
void set_render_preset(int preset) noexcept;
int render_preset() noexcept;
// 2026-12-26（DLSS-G 专属深度+运动矢量同步膨胀）：配置 NgxDlssgDilateMv（Off/Auto/Manual）。
void set_dilate_mv_config(const DilateMvConfig &cfg) noexcept;
DilateMvConfig dilate_mv_config() noexcept;
// 2027-01-02（CO-TRANS-OUTLINE-MV-01）：配置半透明布料描边 MV 源头修复开关（仅原生 DLSS-G）。
void set_trans_outline_mv_repair(bool enable) noexcept;
bool trans_outline_mv_repair_enabled() noexcept;
// 2026-12-20：追加 Streamline 插件搜索目录（由 load_config 注入 NgxFeatureDirs）。
void add_extra_plugin_dir(const wchar_t *dir);

// 2026-12-28（原生内置 XeFG 进程内提供者）
void set_xefg_mode(bool enabled) noexcept;
bool is_xefg_mode() noexcept;
void set_xefg_config(const xefg_native::Config &cfg) noexcept;
void set_xefg_antilag2_max_fps(std::uint32_t max_fps) noexcept;
void set_xefg_soft_low_latency(bool enabled) noexcept;
std::string xefg_active_mode_label();
int xefg_active_low_latency_kind() noexcept;
bool xefg_is_reflex_boost_active() noexcept;
void reset_xefg_on_fallback() noexcept;

bool evaluate_precheck() noexcept;
bool precheck_allow() noexcept;

bool init_streamline_swapchain(void *native_factory, void *native_d12, const void *d12_desc,
                               void *hwnd, const void *fs_desc, void *restrict_out,
                               void **out_proxy_d12, void **out_proxy_queue,
                               void **out_proxy_factory, void **out_real_sc,
                               std::int32_t *out_hr) noexcept;

void on_swapchain_created(void *d3d11_device, void *d3d12_native_dev, void *proxy_swapchain) noexcept;
void on_render_submit_start() noexcept;
void on_upscale_submit(const void *input, void *context) noexcept;
void on_post_dispatch_pre_overlay(void *context, void *output_target) noexcept;
bool is_ui_capture_armed() noexcept;
// 2026-12-24（重叠期 passthrough 输出备选）：记录非接管实例同帧输出纹理，供 UIAlpha 捕获判据接受。
void note_passthrough_output(const void *output_tex) noexcept;
void on_draw3_candidate(void *context, void *backbuffer_tex) noexcept;

// 2026-12-21（SDR 交换链清后缓冲 Alpha + 影子 BlendState 捕获 2D UIAlpha）：
// 由 Dx11FsrBridge.cpp 在 install_context_hooks 捕获原虚表函数后、clone_and_patch_vtable 前注入，
// 保证内部调用不重入挂钩。
using OrigDrawFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT);
using OrigOmSetBlendStateFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, ID3D11BlendState *,
                                                        const FLOAT *, UINT);
using OrigOmSetRenderTargetsFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT,
                                                           ID3D11RenderTargetView *const *,
                                                           ID3D11DepthStencilView *);

void set_d3d11_orig_fns(OrigDrawFn orig_draw, OrigOmSetBlendStateFn orig_om_set_blend,
                        OrigOmSetRenderTargetsFn orig_om_set_rt) noexcept;
bool is_sdr_ui_blit_armed() noexcept;
bool on_sdr_blit_pre(void *context, void *backbuffer_tex) noexcept;
void on_sdr_blit_post(void *context, void *backbuffer_tex) noexcept;
bool is_sdr_ui_phase_active() noexcept;
void on_sdr_om_set_blend_state(void *context, void *blend_state, const float *blend_factor,
                               std::uint32_t sample_mask) noexcept;
void on_sdr_om_set_render_targets(void *context, std::uint32_t count, void *const *rtvs,
                                  void *backbuffer_tex, bool rt_unchanged_sentinel) noexcept;
void on_sdr_ui_extract_pre_present(void *backbuffer_tex) noexcept;

void on_present_pre(void *proxy_swapchain) noexcept;
void on_present_post(void *proxy_swapchain, std::int32_t present_hr, std::uint64_t v_post) noexcept;
bool should_disable_vsync_for_present() noexcept;
bool query_inputs_completion_fence(void *&out_fence, std::uint64_t &out_value) noexcept;
void on_suspend_pre(const char *reason) noexcept;
void on_state_post(bool ok, std::uint32_t w, std::uint32_t h, std::uint32_t fmt) noexcept;
void on_destroy() noexcept;
void shutdown() noexcept;
void detach_on_process_exit() noexcept;
bool is_streamline_loaded() noexcept;
void shutdown_streamline_before_exit() noexcept;

#endif // DX11FSRBRIDGE_ENABLE_NGX && DX11FSRBRIDGE_ENABLE_DLSSG

} // namespace ngx_dlssg
