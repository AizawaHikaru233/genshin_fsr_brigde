#pragma once

// NgxReflex.h —— NVIDIA Reflex 低延迟 Phase 1 的纯逻辑层（零 D3D / Win32 / NVAPI 依赖）。
//
// 2026-12-20（Phase 1）：把配置解析、OptiScaler/Streamline 冲突判据、NVAPI ABI 结构、
// 帧标记状态机与失败锁存状态机全部放在这个只依赖标准 C++ 头的头文件里，供：
//   1) 生产运行期（NgxReflex.cpp）直接委托调用，避免「测试一份、生产另一份」漂移；
//   2) NgxReflexTest.cpp 在无 GPU / 无 Windows / 无 NVAPI 下穷举验证。
//
// 证据口径（2026-12-20 实机 nvapi64.dll 32.0.16.2147 探测）：
//   - NV_SET_SLEEP_MODE_PARAMS_V1 44 B（version=0x1002C）
//   - NV_GET_SLEEP_STATUS_PARAMS_V1 136 B（version=0x10088；132 B 实测返回 -9）
//   - NV_LATENCY_MARKER_PARAMS_V1 88 B（version=0x10058；80 B 实测返回 -9）
//   - NV_LATENCY_RESULT_PARAMS_V1 15400 B（version=0x13C28；15396/15404 B 实测返回 -9，2026-12-25 E1）
//   - LatencyMarker 发 0..5，并新增 PCL 握手用 PC_LATENCY_PING=8（6=INPUT_SAMPLE 已废弃）。
//
// 为什么不 include <Windows.h>/<d3d11.h>：本头被 Dx11FsrBridge.cpp 无条件包含（含 NGX OFF
// 构型），且测试 target 不链接 D3D/Win32；运行期接口用不透明 `void *swapchain` 与
// `std::int32_t present_hr`（负值等价 FAILED()，不引入 Windows 头）。

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cwchar>
#include <type_traits>

namespace ngx_reflex
{

// ---- 配置模式（FbLowLatency=off/on/boost，兼容数字 0/1/2）----
enum class Mode : std::uint8_t
{
    Off = 0,
    On = 1,
    Boost = 2,
};

// 2026-12-25（Reflex Boost 热切）：仅允许 On ↔ Boost 运行期热切换，Off 涉及钩子安装需重启。
inline constexpr bool can_hot_switch_boost(Mode cur, Mode target) noexcept
{
    return (cur == Mode::On || cur == Mode::Boost) &&
           (target == Mode::On || target == Mode::Boost);
}

struct ModeParseResult
{
    Mode mode = Mode::Off;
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
// 截断态（count >= buf_cap）只读 [0, buf_cap-1)，避免越界。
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

// 解析 NgxReflex：
//   - 缺键由调用方用默认值 L"off" 传入 → 合法 Off；
//   - 显式空串 / 全空白 / 非法 token / 超长截断（count >= buf_cap - 1）→ invalid=true + Off；
//   - 接受（trim + ASCII 大小写无关）：off/0、on/1、boost/2。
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
        span_equals_ascii_ci(buf, first, last, L"1"))
    {
        result.mode = Mode::On;
        return result;
    }
    if (span_equals_ascii_ci(buf, first, last, L"boost") ||
        span_equals_ascii_ci(buf, first, last, L"2"))
    {
        result.mode = Mode::Boost;
        return result;
    }
    result.mode = Mode::Off;
    result.invalid = true;
    return result;
}

// ---- OptiScaler / Streamline 冲突探测（纯解析）----
// [FrameGen] Enabled：1/true/on/yes（trim + ASCII 大小写无关）才视为启用；
// 其余（含空/0/false/auto）一律 false，避免误判冲突而白白退让。
inline bool parse_optiscaler_fg_enabled(const wchar_t *buf, std::size_t count, std::size_t buf_cap) noexcept
{
    std::size_t first = 0;
    std::size_t last = 0;
    if (!trimmed_span(buf, count, buf_cap, first, last))
        return false;
    return span_equals_ascii_ci(buf, first, last, L"1") ||
           span_equals_ascii_ci(buf, first, last, L"true") ||
           span_equals_ascii_ci(buf, first, last, L"on") ||
           span_equals_ascii_ci(buf, first, last, L"yes");
}

// 2026-12-21：OptiScaler v0.9+ 的 [FrameGen] Enabled 显式为 auto/false/0/off/no 时，
// 启动期 FG 处于关闭状态，不应被 ini 中残留的 FGOutput（如 Nukems）误判为冲突而退让。
// 缺键或空串（旧版 OptiScaler.ini 无 Enabled 键）以及非法/截断值一律返回 false（保守继续检查 FGOutput）。
inline bool parse_optiscaler_fg_enabled_inactive(
    const wchar_t *buf, std::size_t count, std::size_t buf_cap) noexcept
{
    if (buf == nullptr || buf_cap < 2 || count == 0 || count >= buf_cap - 1)
        return false;
    std::size_t first = 0;
    std::size_t last = 0;
    if (!trimmed_span(buf, count, buf_cap, first, last))
        return false;
    return span_equals_ascii_ci(buf, first, last, L"auto") ||
           span_equals_ascii_ci(buf, first, last, L"false") ||
           span_equals_ascii_ci(buf, first, last, L"0") ||
           span_equals_ascii_ci(buf, first, last, L"off") ||
           span_equals_ascii_ci(buf, first, last, L"no");
}

// [FrameGen] FGOutput：缺键/空串/空白/auto/nofg（大小写无关）视为无 FrameGen 冲突；
// 其余任何非空值（dlssg/dlssgWithNvngx/fsrfg/xefg/...）视为启用并退让。
inline bool parse_optiscaler_fg_output_active(
    const wchar_t *buf, std::size_t count, std::size_t buf_cap) noexcept
{
    std::size_t first = 0;
    std::size_t last = 0;
    if (!trimmed_span(buf, count, buf_cap, first, last))
        return false;
    if (span_equals_ascii_ci(buf, first, last, L"auto") ||
        span_equals_ascii_ci(buf, first, last, L"nofg"))
        return false;
    return true;
}

// [Framerate] FramerateLimit：仅接受无符号十进制正数（可带小数），值 > 0 才冲突；
// 0/0.0/负数/off/auto/非数字一律 false。
inline bool parse_optiscaler_framerate_limit(
    const wchar_t *buf, std::size_t count, std::size_t buf_cap) noexcept
{
    std::size_t first = 0;
    std::size_t last = 0;
    if (!trimmed_span(buf, count, buf_cap, first, last))
        return false;
    std::size_t i = first;
    if (buf[i] == L'-')
        return false;
    if (buf[i] == L'+')
        ++i;
    bool has_digit = false;
    bool has_dot = false;
    bool positive = false;
    for (; i < last; ++i)
    {
        const wchar_t c = buf[i];
        if (c >= L'0' && c <= L'9')
        {
            has_digit = true;
            if (c != L'0')
                positive = true;
        }
        else if (c == L'.' && !has_dot)
        {
            has_dot = true;
        }
        else
        {
            return false;
        }
    }
    return has_digit && positive;
}

struct ConflictProbe
{
    bool streamline_present = false;
    bool optiscaler_fg_enabled = false;
    bool optiscaler_fg_output_active = false;
    bool optiscaler_framerate_limit = false;
};

enum class ConflictReason : std::uint8_t
{
    None = 0,
    Streamline = 1,
    OptiscalerFg = 2,
    OptiscalerFgOutput = 3,
    OptiscalerFramerateLimit = 4,
    NgxDlssg = 5, // 2026-12-20（Stage B）：DLSS-G 激活后主动退让（由 set_yielded 触发）
};

struct ConflictDecision
{
    bool yield = false;
    ConflictReason reason = ConflictReason::None;
};

// 2026-12-23（NgxReflex 默认挂载）：仅在 Streamline 存在时退让（由 Streamline 接管 Reflex）。
// OptiScaler 的 FG / FGOutput / FramerateLimit 不再触发退让：OptiScaler / fakenvapi 需要截获
// 游戏侧 NVAPI Reflex 调用（标记与休眠）来驱动 FSR-FG / XeLL / Anti-Lag 2 节奏与超分识别。
inline ConflictDecision decide_conflict(const ConflictProbe &probe) noexcept
{
    if (probe.streamline_present)
        return {true, ConflictReason::Streamline};
    return {false, ConflictReason::None};
}

inline const char *conflict_reason_token(ConflictReason reason) noexcept
{
    switch (reason)
    {
        case ConflictReason::Streamline:
            return "streamline";
        case ConflictReason::OptiscalerFg:
            return "optiscaler_fg";
        case ConflictReason::OptiscalerFgOutput:
            return "optiscaler_fg_output";
        case ConflictReason::OptiscalerFramerateLimit:
            return "optiscaler_framerate_limit";
        case ConflictReason::NgxDlssg:
            return "ngx_dlssg";
        default:
            return "none";
    }
}

// ---- NVIDIA Reflex 延迟标记（发 0..5，并新增 PCL 握手用 PC_LATENCY_PING=8；6=INPUT_SAMPLE 已废弃，7=TRIGGER_FLASH）----
enum class LatencyMarker : std::uint32_t
{
    SimulationStart = 0,
    SimulationEnd = 1,
    RenderSubmitStart = 2,
    RenderSubmitEnd = 3,
    PresentStart = 4,
    PresentEnd = 5,
    // 2027-01-01（PCL Stats 接入）：6=INPUT_SAMPLE 已废弃、7=TRIGGER_FLASH，8=PC_LATENCY_PING。
    PcLatencyPing = 8,
};

// 2027-01-01（PCL Stats 接入）：与 sl.pcl.dll 对齐的 Ping 窗口消息范围校验（0xC000..0xFFFF）
// 与随机间隔（100 + r % 200 ms，实测 0x18003ACF1..0x18003ACF9）。
inline constexpr bool is_valid_pcl_ping_message(std::uint32_t msg) noexcept
{
    return msg >= 0xC000u && msg <= 0xFFFFu;
}

inline constexpr std::uint32_t compute_pcl_ping_interval_ms(std::uint32_t random_value) noexcept
{
    return 100u + (random_value % 200u);
}

// ---- NVAPI ABI POD 结构（2026-12-20 实测尺寸与版本常量）----
// NV_SET_SLEEP_MODE_PARAMS_V1（44 B，0x1002C）
struct SleepModeParams
{
    std::uint32_t version;
    std::uint8_t bLowLatencyMode;
    std::uint8_t bLowLatencyBoost;
    std::uint32_t minimumIntervalUs;
    std::uint8_t bUseMarkersToOptimize;
    std::uint8_t rsvd[31];
};

// NV_GET_SLEEP_STATUS_PARAMS_V1（136 B，0x10088；实测 132 B 返回 -9）
struct SleepStatusParams
{
    std::uint32_t version;
    std::uint8_t bLowLatencyMode;
    std::uint8_t bFsVrr;
    std::uint8_t bCplVsyncOn;
    std::uint8_t rsvd[129];
};

// NV_LATENCY_MARKER_PARAMS_V1（88 B，0x10058；实测 80 B 返回 -9）
// 注意：version 后与 rsvd 后有 4 B 隐式填充（x64 下 uint64_t 8 字节对齐），
// static_assert 钉住 sizeof/offsetof，防止换编译器/字段顺序变化静默坏 ABI。
struct LatencyMarkerParams
{
    std::uint32_t version;
    std::uint64_t frameID;
    std::uint32_t markerType;
    std::uint8_t rsvd[64];
};

inline constexpr std::uint32_t kSleepModeParamsVersion = sizeof(SleepModeParams) | (1u << 16);
inline constexpr std::uint32_t kSleepStatusParamsVersion = sizeof(SleepStatusParams) | (1u << 16);
inline constexpr std::uint32_t kLatencyMarkerParamsVersion = sizeof(LatencyMarkerParams) | (1u << 16);

static_assert(std::is_standard_layout_v<SleepModeParams>, "SleepModeParams must be standard layout");
static_assert(std::is_trivially_copyable_v<SleepModeParams>, "SleepModeParams must be trivially copyable");
static_assert(sizeof(SleepModeParams) == 44, "NV_SET_SLEEP_MODE_PARAMS_V1 must be 44 bytes");
static_assert(offsetof(SleepModeParams, minimumIntervalUs) == 8,
              "minimumIntervalUs must be at offset 8");
static_assert(offsetof(SleepModeParams, bUseMarkersToOptimize) == 12,
              "bUseMarkersToOptimize must be at offset 12");
static_assert(kSleepModeParamsVersion == 0x0001002Cu, "SleepModeParams version must be 0x1002C");

static_assert(std::is_standard_layout_v<SleepStatusParams>, "SleepStatusParams must be standard layout");
static_assert(std::is_trivially_copyable_v<SleepStatusParams>, "SleepStatusParams must be trivially copyable");
static_assert(sizeof(SleepStatusParams) == 136, "NV_GET_SLEEP_STATUS_PARAMS_V1 must be 136 bytes");
static_assert(offsetof(SleepStatusParams, bLowLatencyMode) == 4,
              "bLowLatencyMode must be at offset 4");
static_assert(offsetof(SleepStatusParams, bFsVrr) == 5, "bFsVrr must be at offset 5");
static_assert(offsetof(SleepStatusParams, bCplVsyncOn) == 6, "bCplVsyncOn must be at offset 6");
static_assert(kSleepStatusParamsVersion == 0x00010088u, "SleepStatusParams version must be 0x10088");

static_assert(std::is_standard_layout_v<LatencyMarkerParams>, "LatencyMarkerParams must be standard layout");
static_assert(std::is_trivially_copyable_v<LatencyMarkerParams>, "LatencyMarkerParams must be trivially copyable");
static_assert(sizeof(LatencyMarkerParams) == 88, "NV_LATENCY_MARKER_PARAMS_V1 must be 88 bytes");
static_assert(offsetof(LatencyMarkerParams, frameID) == 8, "frameID must be at offset 8");
static_assert(offsetof(LatencyMarkerParams, markerType) == 16, "markerType must be at offset 16");
static_assert(kLatencyMarkerParamsVersion == 0x00010058u, "LatencyMarkerParams version must be 0x10058");

// 2026-12-25（NGX Reflex Phase 2，E1 实机 nvapi64.dll 32.0.16.2147 ABI 探测）：
// NV_LATENCY_RESULT_PARAMS_V1 = 15400 B（0x00013C28）；15396/15404 B 均返回 -9，且成功时驱动会清零输出 version。
inline constexpr std::size_t kLatencyFrameReportCount = 64;

struct LatencyFrameReport
{
    std::uint64_t frameID;
    std::uint64_t inputSampleTime;
    std::uint64_t simStartTime;
    std::uint64_t simEndTime;
    std::uint64_t renderSubmitStartTime;
    std::uint64_t renderSubmitEndTime;
    std::uint64_t presentStartTime;
    std::uint64_t presentEndTime;
    std::uint64_t driverStartTime;
    std::uint64_t driverEndTime;
    std::uint64_t osRenderQueueStartTime;
    std::uint64_t osRenderQueueEndTime;
    std::uint64_t gpuRenderStartTime;
    std::uint64_t gpuRenderEndTime;
    std::uint32_t gpuActiveRenderTimeUs;
    std::uint32_t gpuFrameTimeUs;
    std::uint8_t rsvd[120];
};

struct LatencyResultParams
{
    std::uint32_t version;
    LatencyFrameReport frameReport[kLatencyFrameReportCount];
    std::uint8_t rsvd[32];
};

inline constexpr std::uint32_t kLatencyResultParamsVersion = sizeof(LatencyResultParams) | (1u << 16);

static_assert(std::is_standard_layout_v<LatencyFrameReport>, "LatencyFrameReport must be standard layout");
static_assert(std::is_trivially_copyable_v<LatencyFrameReport>, "LatencyFrameReport must be trivially copyable");
static_assert(sizeof(LatencyFrameReport) == 240, "LatencyFrameReport must be 240 bytes");
static_assert(offsetof(LatencyFrameReport, frameID) == 0x00, "frameID must be at offset 0x00");
static_assert(offsetof(LatencyFrameReport, inputSampleTime) == 0x08, "inputSampleTime must be at offset 0x08");
static_assert(offsetof(LatencyFrameReport, simStartTime) == 0x10, "simStartTime must be at offset 0x10");
static_assert(offsetof(LatencyFrameReport, simEndTime) == 0x18, "simEndTime must be at offset 0x18");
static_assert(offsetof(LatencyFrameReport, renderSubmitStartTime) == 0x20,
              "renderSubmitStartTime must be at offset 0x20");
static_assert(offsetof(LatencyFrameReport, renderSubmitEndTime) == 0x28,
              "renderSubmitEndTime must be at offset 0x28");
static_assert(offsetof(LatencyFrameReport, presentStartTime) == 0x30, "presentStartTime must be at offset 0x30");
static_assert(offsetof(LatencyFrameReport, presentEndTime) == 0x38, "presentEndTime must be at offset 0x38");
static_assert(offsetof(LatencyFrameReport, driverStartTime) == 0x40, "driverStartTime must be at offset 0x40");
static_assert(offsetof(LatencyFrameReport, driverEndTime) == 0x48, "driverEndTime must be at offset 0x48");
static_assert(offsetof(LatencyFrameReport, osRenderQueueStartTime) == 0x50,
              "osRenderQueueStartTime must be at offset 0x50");
static_assert(offsetof(LatencyFrameReport, osRenderQueueEndTime) == 0x58,
              "osRenderQueueEndTime must be at offset 0x58");
static_assert(offsetof(LatencyFrameReport, gpuRenderStartTime) == 0x60,
              "gpuRenderStartTime must be at offset 0x60");
static_assert(offsetof(LatencyFrameReport, gpuRenderEndTime) == 0x68,
              "gpuRenderEndTime must be at offset 0x68");
static_assert(offsetof(LatencyFrameReport, gpuActiveRenderTimeUs) == 0x70,
              "gpuActiveRenderTimeUs must be at offset 0x70");
static_assert(offsetof(LatencyFrameReport, gpuFrameTimeUs) == 0x74,
              "gpuFrameTimeUs must be at offset 0x74");
static_assert(offsetof(LatencyFrameReport, rsvd) == 0x78, "rsvd must be at offset 0x78");

static_assert(std::is_standard_layout_v<LatencyResultParams>, "LatencyResultParams must be standard layout");
static_assert(std::is_trivially_copyable_v<LatencyResultParams>, "LatencyResultParams must be trivially copyable");
static_assert(sizeof(LatencyResultParams) == 15400, "NV_LATENCY_RESULT_PARAMS_V1 must be 15400 bytes");
static_assert(offsetof(LatencyResultParams, version) == 0, "version must be at offset 0");
static_assert(offsetof(LatencyResultParams, frameReport) == 8, "frameReport must be at offset 8");
static_assert(offsetof(LatencyResultParams, rsvd) == 15368, "rsvd must be at offset 15368");
static_assert(kLatencyResultParamsVersion == 0x00013C28u, "LatencyResultParams version must be 0x13C28");

// 诊断侧 GetLatency 汇总结果（纯函数，无 GPU / Win32 依赖）。
struct LatencySummary
{
    std::size_t valid_count = 0;
    std::size_t pcl_count = 0;
    std::uint64_t latest_frame_id = 0;
    std::uint64_t sim_us = 0;
    std::uint64_t submit_us = 0;
    std::uint64_t present_us = 0;
    std::uint64_t drv_us = 0;
    std::uint64_t osq_us = 0;
    std::uint64_t gpu_us = 0;
    std::uint32_t gpu_active_us = 0;
    std::uint32_t gpu_frame_us = 0;
    std::uint64_t pcl_us = 0;
};

// 安全时间差：起点为 0 或出现非单调 end < start 时归零，防止无符号下溢污染日志。
inline constexpr std::uint64_t safe_timestamp_diff_us(std::uint64_t end, std::uint64_t start) noexcept
{
    return (start != 0 && end >= start) ? (end - start) : 0u;
}

inline LatencySummary summarize_latency_report(const LatencyResultParams &params) noexcept
{
    LatencySummary out {};
    const LatencyFrameReport *latest = nullptr;
    for (std::size_t i = 0; i < kLatencyFrameReportCount; ++i)
    {
        const LatencyFrameReport &r = params.frameReport[i];
        if (r.frameID == 0)
            continue;
        ++out.valid_count;
        if (r.simStartTime != 0 && r.gpuRenderEndTime >= r.simStartTime)
            ++out.pcl_count;
        if (latest == nullptr || r.frameID >= latest->frameID)
            latest = &r;
    }
    if (latest == nullptr)
        return out;
    out.latest_frame_id = latest->frameID;
    out.sim_us = safe_timestamp_diff_us(latest->simEndTime, latest->simStartTime);
    out.submit_us = safe_timestamp_diff_us(latest->renderSubmitEndTime, latest->renderSubmitStartTime);
    out.present_us = safe_timestamp_diff_us(latest->presentEndTime, latest->presentStartTime);
    out.drv_us = safe_timestamp_diff_us(latest->driverEndTime, latest->driverStartTime);
    out.osq_us = safe_timestamp_diff_us(latest->osRenderQueueEndTime, latest->osRenderQueueStartTime);
    out.gpu_us = safe_timestamp_diff_us(latest->gpuRenderEndTime, latest->gpuRenderStartTime);
    out.gpu_active_us = latest->gpuActiveRenderTimeUs;
    out.gpu_frame_us = latest->gpuFrameTimeUs;
    out.pcl_us = safe_timestamp_diff_us(latest->gpuRenderEndTime, latest->simStartTime);
    return out;
}

// ---- 帧标记状态机（运行时与单测共用同一份实现）----
// 2026-12-25（NGX Reflex Phase 2）：升级为 Render 线程精准边界：
// Sleep 成功后立即发 SIMULATION_START(0)，本帧首个 D3D11 RT/DSV/UAV 绑定处发 1,2；
// 若 Sleep 失败或未开帧，由首个绑定补发 0,1,2，或由 Present 前补齐 0..4 / 1..4。
struct FrameState
{
    std::uint64_t frame_id = 0;
    bool in_frame = false;
    bool sim_started = false;
    bool render_submit_started = false;
    bool present_pre_done = false;
};

struct FrameActions
{
    std::uint64_t frame_id = 0;
    LatencyMarker markers[5] {};
    std::size_t marker_count = 0;
    bool should_sleep = false;
    bool reset_binding = false;
};

// Sleep 成功后立即开帧发 SIMULATION_START(0)；若已在帧内则 no-op。
inline FrameActions frame_sim_start_after_sleep(FrameState &state) noexcept
{
    FrameActions out {};
    out.frame_id = state.frame_id;
    if (state.in_frame)
        return out;
    ++state.frame_id;
    state.in_frame = true;
    state.sim_started = true;
    state.render_submit_started = false;
    state.present_pre_done = false;
    out.frame_id = state.frame_id;
    out.markers[0] = LatencyMarker::SimulationStart;
    out.marker_count = 1;
    return out;
}

// 渲染提交起点（首 RT/DSV/UAV 绑定，或跳过 OMSetRenderTargets* 时的 upscale 兜底）：
// 已开帧且 sim_started 则发 1,2；未开帧则发 0,1,2；同帧重复或在 present_pre 之后 no-op。
inline FrameActions frame_render_submit_start(FrameState &state) noexcept
{
    FrameActions out {};
    if (!state.in_frame)
    {
        ++state.frame_id;
        state.in_frame = true;
        state.sim_started = false;
        state.render_submit_started = false;
        state.present_pre_done = false;
    }
    out.frame_id = state.frame_id;
    if (state.present_pre_done || state.render_submit_started)
        return out;
    state.render_submit_started = true;
    if (state.sim_started)
    {
        out.markers[0] = LatencyMarker::SimulationEnd;
        out.markers[1] = LatencyMarker::RenderSubmitStart;
        out.marker_count = 2;
    }
    else
    {
        state.sim_started = true;
        out.markers[0] = LatencyMarker::SimulationStart;
        out.markers[1] = LatencyMarker::SimulationEnd;
        out.markers[2] = LatencyMarker::RenderSubmitStart;
        out.marker_count = 3;
    }
    return out;
}

// 超分提交兜底：委托 frame_render_submit_start，避免与首 RT 绑定双份状态逻辑漂移。
inline FrameActions frame_upscale_submit(FrameState &state) noexcept
{
    return frame_render_submit_start(state);
}

// Present 前：已有 render_submit_started 发 3,4；仅 sim_started 发 1,2,3,4；未开帧补发 0,1,2,3,4。
inline FrameActions frame_present_pre(FrameState &state) noexcept
{
    FrameActions out {};
    if (!state.in_frame)
    {
        ++state.frame_id;
        state.in_frame = true;
        state.sim_started = false;
        state.render_submit_started = false;
        state.present_pre_done = false;
    }
    out.frame_id = state.frame_id;
    if (state.present_pre_done)
        return out;
    state.present_pre_done = true;
    if (state.render_submit_started)
    {
        out.markers[0] = LatencyMarker::RenderSubmitEnd;
        out.markers[1] = LatencyMarker::PresentStart;
        out.marker_count = 2;
    }
    else if (state.sim_started)
    {
        state.render_submit_started = true;
        out.markers[0] = LatencyMarker::SimulationEnd;
        out.markers[1] = LatencyMarker::RenderSubmitStart;
        out.markers[2] = LatencyMarker::RenderSubmitEnd;
        out.markers[3] = LatencyMarker::PresentStart;
        out.marker_count = 4;
    }
    else
    {
        state.sim_started = true;
        state.render_submit_started = true;
        out.markers[0] = LatencyMarker::SimulationStart;
        out.markers[1] = LatencyMarker::SimulationEnd;
        out.markers[2] = LatencyMarker::RenderSubmitStart;
        out.markers[3] = LatencyMarker::RenderSubmitEnd;
        out.markers[4] = LatencyMarker::PresentStart;
        out.marker_count = 5;
    }
    return out;
}

// Present 后：仅当本帧已经过 present_pre 时发 5 并关闭帧；present_ok（present_hr >= 0）才应 Sleep。
inline FrameActions frame_present_post(FrameState &state, std::int32_t present_hr) noexcept
{
    FrameActions out {};
    out.frame_id = state.frame_id;
    if (!state.in_frame || !state.present_pre_done)
        return out;
    out.markers[0] = LatencyMarker::PresentEnd;
    out.marker_count = 1;
    out.should_sleep = present_hr >= 0;
    state.in_frame = false;
    state.sim_started = false;
    state.render_submit_started = false;
    state.present_pre_done = false;
    return out;
}

// 交换链重建/重绑时丢弃未闭合帧，但保留递增 frame_id（避免驱动侧帧号倒退）。
inline FrameActions frame_reset_binding(FrameState &state) noexcept
{
    FrameActions out {};
    out.frame_id = state.frame_id;
    out.reset_binding = true;
    state.in_frame = false;
    state.sim_started = false;
    state.render_submit_started = false;
    state.present_pre_done = false;
    return out;
}

// ---- 失败锁存状态机 ----
inline constexpr std::uint32_t kSleepFailureThreshold = 3;

struct LatchState
{
    std::uint32_t consecutive_sleep_failures = 0;
    bool disabled = false;
};

struct LatchDecision
{
    bool newly_disabled = false;
    bool should_disable_sleep_mode = false;
    std::uint32_t failure_count = 0;
};

inline LatchDecision latch_on_sleep_failure(LatchState &state) noexcept
{
    LatchDecision out {};
    if (state.disabled)
        return out;
    if (state.consecutive_sleep_failures < kSleepFailureThreshold)
        ++state.consecutive_sleep_failures;
    out.failure_count = state.consecutive_sleep_failures;
    if (state.consecutive_sleep_failures >= kSleepFailureThreshold)
    {
        state.disabled = true;
        out.newly_disabled = true;
        out.should_disable_sleep_mode = true;
    }
    return out;
}

inline LatchDecision latch_on_sleep_success(LatchState &state) noexcept
{
    LatchDecision out {};
    if (state.disabled)
        return out;
    state.consecutive_sleep_failures = 0;
    return out;
}

inline LatchDecision latch_disable(LatchState &state) noexcept
{
    LatchDecision out {};
    if (state.disabled)
        return out;
    state.disabled = true;
    out.newly_disabled = true;
    out.should_disable_sleep_mode = true;
    out.failure_count = state.consecutive_sleep_failures;
    return out;
}

// ---- 运行期接口（NgxReflex.cpp，仅 NGX 构型编译；调用点均在 DX11FSRBRIDGE_ENABLE_NGX 内）----
using ConflictProbeFn = ConflictProbe (*)();

void set_mode(Mode mode) noexcept;
bool requested() noexcept;
bool is_armed() noexcept;
bool is_boost_active() noexcept;
bool set_boost_live(bool boost) noexcept;
void set_conflict_probe(ConflictProbeFn probe) noexcept;
// 2026-12-20（Stage B）：DLSS-G（Streamline）激活接管后让 NgxReflex 退让（幂等、可在锁外调用）。
void set_yielded() noexcept;

// 2026-12-23（NgxReflex 默认挂载 + 代理交换链接入）：explicit_device 非空时直接绑定该设备
// （代理交换链路径传入 ID3D12Device*）；为空时从 swapchain 依次探测 D3D11 / D3D12 设备。
void on_present_pre(void *swapchain, void *explicit_device = nullptr) noexcept;
void on_present_post(void *swapchain, std::int32_t present_hr) noexcept;
// 2026-12-25（NGX Reflex Phase 2）：本帧首个 D3D11 RT/DSV/UAV 绑定处触发提交起点；
// on_upscale_submit() 直接委托给它，作为跳过 OMSetRenderTargets* 帧的兜底。
void on_render_submit_start() noexcept;
void on_upscale_submit() noexcept;
void on_resize(void *swapchain) noexcept;

// 进程正常退出 / 动态卸载：仅置原子停用标志并 ComPtr::Detach()，满足 loader-lock 纪律。
void detach_on_process_exit() noexcept;
void shutdown() noexcept;

// 2027-01-01（PCL Stats 接入）：BridgeOsd 观察者注入、WndProc 无锁回调与非 loader-lock 退出收尾。
using PclPingObserverSetterFn = void (*)(std::uint32_t msg, void (*cb)() noexcept) noexcept;
void set_pcl_ping_observer_setter(PclPingObserverSetterFn setter) noexcept;
void on_pcl_ping_message() noexcept;
void pre_exit_shutdown() noexcept;

} // namespace ngx_reflex
