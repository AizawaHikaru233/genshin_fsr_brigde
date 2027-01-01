// NgxReflexTest.cpp —— NgxReflex.h 纯逻辑层的零 D3D / 零 Win32 / 零 NVAPI 单测。
//
// 2026-12-20（Phase 1）：覆盖配置解析（含空/空白/大小写/数字/非法/截断）、NVAPI ABI
// 尺寸/偏移/版本常量、OptiScaler/Streamline 冲突判据、帧标记状态机与失败锁存状态机。
// 断言风格与 NgxDepthSrvFmtTest.cpp 一致（自计数 + 失败行），不引第三方框架。

#include "NgxReflex.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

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

ngx_reflex::ModeParseResult parse_mode_str(const wchar_t *text)
{
    wchar_t buf[64] {};
    std::size_t len = 0;
    if (text != nullptr)
    {
        while (text[len] != L'\0' && len + 1 < sizeof(buf) / sizeof(buf[0]))
        {
            buf[len] = text[len];
            ++len;
        }
    }
    return ngx_reflex::parse_mode(buf, len, sizeof(buf) / sizeof(buf[0]));
}

template <typename Fn>
bool probe_str(Fn fn, const wchar_t *text)
{
    wchar_t buf[64] {};
    std::size_t len = 0;
    if (text != nullptr)
    {
        while (text[len] != L'\0' && len + 1 < sizeof(buf) / sizeof(buf[0]))
        {
            buf[len] = text[len];
            ++len;
        }
    }
    return fn(buf, len, sizeof(buf) / sizeof(buf[0]));
}

void test_parse_mode()
{
    using ngx_reflex::Mode;
    using ngx_reflex::ModeParseResult;

    // null / 空缓冲区 / 最小容量 / 截断。
    {
        const ModeParseResult null_result = ngx_reflex::parse_mode(nullptr, 0, 64);
        CHECK(null_result.invalid);
        CHECK(null_result.mode == Mode::Off);

        wchar_t buf[64] {};
        const ModeParseResult empty_result = ngx_reflex::parse_mode(buf, 0, 64);
        CHECK(empty_result.invalid);
        CHECK(empty_result.mode == Mode::Off);

        const ModeParseResult small_cap = ngx_reflex::parse_mode(buf, 1, 2);
        CHECK(small_cap.invalid);
        CHECK(small_cap.mode == Mode::Off);

        // nSize=2 时单个字符已贴合 nSize-1 ⇒ 无法与截断区分，保守判非法。
        wchar_t tiny[2] = {L'0', L'\0'};
        const ModeParseResult tiny_result =
            ngx_reflex::parse_mode(tiny, 1, sizeof(tiny) / sizeof(tiny[0]));
        CHECK(tiny_result.invalid);
        CHECK(tiny_result.mode == Mode::Off);

        // nSize=3 时 "0\0" 有 1 字节余量 ⇒ 合法。
        wchar_t exact[3] = {L'0', L'\0', L'\0'};
        const ModeParseResult exact_result =
            ngx_reflex::parse_mode(exact, 1, sizeof(exact) / sizeof(exact[0]));
        CHECK(!exact_result.invalid);
        CHECK(exact_result.mode == Mode::Off);

        // 真实截断边界（buf_cap >= 3 且 count == buf_cap - 1）：GetPrivateProfileStringW 写满余量
        // 必须按截断判非法；count == buf_cap - 2 且以 NUL 结尾才合法。
        wchar_t trunc4[4] = {L'o', L'n', L'x', L'\0'};
        const ModeParseResult trunc_result =
            ngx_reflex::parse_mode(trunc4, 3, sizeof(trunc4) / sizeof(trunc4[0]));
        CHECK(trunc_result.invalid);
        CHECK(trunc_result.mode == Mode::Off);
        wchar_t exact4[4] = {L'o', L'n', L'\0', L'\0'};
        const ModeParseResult exact4_result =
            ngx_reflex::parse_mode(exact4, 2, sizeof(exact4) / sizeof(exact4[0]));
        CHECK(!exact4_result.invalid);
        CHECK(exact4_result.mode == Mode::On);
    }

    // 显式空串 / 纯空白 / 未以 NUL 结尾 / 内嵌 NUL。
    {
        CHECK(parse_mode_str(L"").invalid);
        CHECK(parse_mode_str(L"").mode == Mode::Off);
        CHECK(parse_mode_str(L"   ").invalid);
        CHECK(parse_mode_str(L"\t\r\n\v\f ").invalid);

        wchar_t non_nul[8] = {L'o', L'n', L'x', L'x', L'x', L'x', L'x', L'x'};
        const ModeParseResult non_nul_result =
            ngx_reflex::parse_mode(non_nul, 2, sizeof(non_nul) / sizeof(non_nul[0]));
        CHECK(non_nul_result.invalid);
        CHECK(non_nul_result.mode == Mode::Off);

        wchar_t embedded[8] = {L'o', L'n', L'\0', L'x', L'\0', L'\0', L'\0', L'\0'};
        const ModeParseResult embedded_result =
            ngx_reflex::parse_mode(embedded, 4, sizeof(embedded) / sizeof(embedded[0]));
        CHECK(embedded_result.invalid);
        CHECK(embedded_result.mode == Mode::Off);
    }

    // 合法值：trim + 大小写无关 + 数字别名。
    {
        struct ValidCase
        {
            const wchar_t *text;
            Mode want;
        };
        const ValidCase cases[] = {
            {L"off", Mode::Off},
            {L"OFF", Mode::Off},
            {L"Off", Mode::Off},
            {L"  off\t", Mode::Off},
            {L"\toff\n", Mode::Off},
            {L"0", Mode::Off},
            {L" 0 ", Mode::Off},
            {L"on", Mode::On},
            {L"ON", Mode::On},
            {L"On", Mode::On},
            {L" on\r\n", Mode::On},
            {L"1", Mode::On},
            {L"\t1", Mode::On},
            {L"boost", Mode::Boost},
            {L"BOOST", Mode::Boost},
            {L"Boost", Mode::Boost},
            {L" boost\t", Mode::Boost},
            {L"2", Mode::Boost},
            {L" 2 ", Mode::Boost},
        };
        for (const ValidCase &c : cases)
        {
            const ModeParseResult result = parse_mode_str(c.text);
            CHECK(!result.invalid);
            CHECK(result.mode == c.want);
        }
    }

    // 非法值：越界数字 / 符号 / 前导零 / 拼错 / 非 ASCII 空白 / 布尔词。
    {
        const wchar_t *const invalid_cases[] = {
            L"3",
            L"-1",
            L"+1",
            L"01",
            L"00",
            L"10",
            L"true",
            L"false",
            L"auto",
            L"onn",
            L"boos",
            L"boost1",
            L"off0",
            L"o n",
            L"\u3000on",
            L"on\u3000",
            L"启用",
        };
        for (const wchar_t *text : invalid_cases)
        {
            const ModeParseResult result = parse_mode_str(text);
            CHECK(result.invalid);
            CHECK(result.mode == Mode::Off);
        }
    }
}

void test_abi_and_constants()
{
    using namespace ngx_reflex;

    CHECK(sizeof(SleepModeParams) == 44);
    CHECK(sizeof(SleepStatusParams) == 136);
    CHECK(sizeof(LatencyMarkerParams) == 88);

    CHECK(offsetof(SleepModeParams, version) == 0);
    CHECK(offsetof(SleepModeParams, bLowLatencyMode) == 4);
    CHECK(offsetof(SleepModeParams, bLowLatencyBoost) == 5);
    CHECK(offsetof(SleepModeParams, minimumIntervalUs) == 8);
    CHECK(offsetof(SleepModeParams, bUseMarkersToOptimize) == 12);
    CHECK(offsetof(SleepModeParams, rsvd) == 13);

    CHECK(offsetof(SleepStatusParams, version) == 0);
    CHECK(offsetof(SleepStatusParams, bLowLatencyMode) == 4);
    CHECK(offsetof(SleepStatusParams, bFsVrr) == 5);
    CHECK(offsetof(SleepStatusParams, bCplVsyncOn) == 6);
    CHECK(offsetof(SleepStatusParams, rsvd) == 7);

    CHECK(offsetof(LatencyMarkerParams, version) == 0);
    CHECK(offsetof(LatencyMarkerParams, frameID) == 8);
    CHECK(offsetof(LatencyMarkerParams, markerType) == 16);
    CHECK(offsetof(LatencyMarkerParams, rsvd) == 20);

    SleepModeParams sleep {};
    SleepStatusParams status {};
    LatencyMarkerParams marker {};
    CHECK(sizeof(sleep.rsvd) == 31);
    CHECK(sizeof(status.rsvd) == 129);
    CHECK(sizeof(marker.rsvd) == 64);
    CHECK(sleep.version == 0);
    CHECK(status.version == 0);
    CHECK(marker.version == 0);

    CHECK(kSleepModeParamsVersion == 0x0001002Cu);
    CHECK(kSleepStatusParamsVersion == 0x00010088u);
    CHECK(kLatencyMarkerParamsVersion == 0x00010058u);
    CHECK(kSleepModeParamsVersion == (sizeof(SleepModeParams) | (1u << 16)));
    CHECK(kSleepStatusParamsVersion == (sizeof(SleepStatusParams) | (1u << 16)));
    CHECK(kLatencyMarkerParamsVersion == (sizeof(LatencyMarkerParams) | (1u << 16)));

    CHECK(static_cast<std::uint32_t>(LatencyMarker::SimulationStart) == 0u);
    CHECK(static_cast<std::uint32_t>(LatencyMarker::SimulationEnd) == 1u);
    CHECK(static_cast<std::uint32_t>(LatencyMarker::RenderSubmitStart) == 2u);
    CHECK(static_cast<std::uint32_t>(LatencyMarker::RenderSubmitEnd) == 3u);
    CHECK(static_cast<std::uint32_t>(LatencyMarker::PresentStart) == 4u);
    CHECK(static_cast<std::uint32_t>(LatencyMarker::PresentEnd) == 5u);

    // 2026-12-25（NGX Reflex Phase 2，E1 实机 ABI 证据）：LatencyFrameReport 全部 16 字段 + rsvd，
    // 以及 LatencyResultParams 尺寸/版本/frameReport/rsvd。
    CHECK(sizeof(LatencyFrameReport) == 240);
    CHECK(offsetof(LatencyFrameReport, frameID) == 0x00);
    CHECK(offsetof(LatencyFrameReport, inputSampleTime) == 0x08);
    CHECK(offsetof(LatencyFrameReport, simStartTime) == 0x10);
    CHECK(offsetof(LatencyFrameReport, simEndTime) == 0x18);
    CHECK(offsetof(LatencyFrameReport, renderSubmitStartTime) == 0x20);
    CHECK(offsetof(LatencyFrameReport, renderSubmitEndTime) == 0x28);
    CHECK(offsetof(LatencyFrameReport, presentStartTime) == 0x30);
    CHECK(offsetof(LatencyFrameReport, presentEndTime) == 0x38);
    CHECK(offsetof(LatencyFrameReport, driverStartTime) == 0x40);
    CHECK(offsetof(LatencyFrameReport, driverEndTime) == 0x48);
    CHECK(offsetof(LatencyFrameReport, osRenderQueueStartTime) == 0x50);
    CHECK(offsetof(LatencyFrameReport, osRenderQueueEndTime) == 0x58);
    CHECK(offsetof(LatencyFrameReport, gpuRenderStartTime) == 0x60);
    CHECK(offsetof(LatencyFrameReport, gpuRenderEndTime) == 0x68);
    CHECK(offsetof(LatencyFrameReport, gpuActiveRenderTimeUs) == 0x70);
    CHECK(offsetof(LatencyFrameReport, gpuFrameTimeUs) == 0x74);
    CHECK(offsetof(LatencyFrameReport, rsvd) == 0x78);

    LatencyFrameReport report {};
    CHECK(sizeof(report.rsvd) == 120);

    CHECK(sizeof(LatencyResultParams) == 15400);
    CHECK(offsetof(LatencyResultParams, version) == 0);
    CHECK(offsetof(LatencyResultParams, frameReport) == 8);
    CHECK(offsetof(LatencyResultParams, rsvd) == 15368);
    CHECK(kLatencyFrameReportCount == 64);
    CHECK(kLatencyResultParamsVersion == 0x00013C28u);
    CHECK(kLatencyResultParamsVersion == (sizeof(LatencyResultParams) | (1u << 16)));
    LatencyResultParams result {};
    CHECK(sizeof(result.rsvd) == 32);
    CHECK(result.version == 0);
}

void test_summarize_latency_report()
{
    using namespace ngx_reflex;

    // 1) 空表。
    {
        LatencyResultParams empty {};
        const LatencySummary s = summarize_latency_report(empty);
        CHECK_EQ(s.valid_count, 0u);
        CHECK_EQ(s.pcl_count, 0u);
        CHECK_EQ(s.latest_frame_id, 0u);
        CHECK_EQ(s.sim_us, 0u);
        CHECK_EQ(s.submit_us, 0u);
        CHECK_EQ(s.present_us, 0u);
        CHECK_EQ(s.drv_us, 0u);
        CHECK_EQ(s.osq_us, 0u);
        CHECK_EQ(s.gpu_us, 0u);
        CHECK_EQ(s.gpu_active_us, 0u);
        CHECK_EQ(s.gpu_frame_us, 0u);
        CHECK_EQ(s.pcl_us, 0u);
    }

    // 2) 64 帧真实微秒量级（参考 E1 FLIP_DISCARD slot[63] 样本）。
    {
        LatencyResultParams params {};
        for (std::size_t i = 0; i < kLatencyFrameReportCount; ++i)
        {
            LatencyFrameReport &r = params.frameReport[i];
            r.frameID = 16u + static_cast<std::uint64_t>(i);
            const std::uint64_t base = 1000000u + static_cast<std::uint64_t>(i) * 16000u;
            r.simStartTime = base;
            r.simEndTime = base + 2050u;
            r.renderSubmitStartTime = base + 2050u;
            r.renderSubmitEndTime = base + 3126u;
            r.presentStartTime = base + 3126u;
            r.presentEndTime = base + 6330u;
            r.driverStartTime = base + 3200u;
            r.driverEndTime = base + 6331u;
            r.osRenderQueueStartTime = base + 6331u;
            r.osRenderQueueEndTime = base + 12402u;
            r.gpuRenderStartTime = base + 12402u;
            r.gpuRenderEndTime = base + 12411u;
            r.gpuActiveRenderTimeUs = 8u;
            r.gpuFrameTimeUs = 6208u;
        }
        const LatencySummary s = summarize_latency_report(params);
        CHECK_EQ(s.valid_count, 64u);
        CHECK_EQ(s.pcl_count, 64u);
        CHECK_EQ(s.latest_frame_id, 79u);
        CHECK_EQ(s.sim_us, 2050u);
        CHECK_EQ(s.submit_us, 1076u);
        CHECK_EQ(s.present_us, 3204u);
        CHECK_EQ(s.drv_us, 3131u);
        CHECK_EQ(s.osq_us, 6071u);
        CHECK_EQ(s.gpu_us, 9u);
        CHECK_EQ(s.gpu_active_us, 8u);
        CHECK_EQ(s.gpu_frame_us, 6208u);
        CHECK_EQ(s.pcl_us, 12411u);
    }

    // 3) 非单调 end < start 防下溢 + 零起点保护。
    {
        LatencyResultParams params {};
        LatencyFrameReport &r = params.frameReport[10];
        r.frameID = 42u;
        r.simStartTime = 5000u;
        r.simEndTime = 4000u; // end < start -> 0
        r.renderSubmitStartTime = 0u; // 零起点 -> 0
        r.renderSubmitEndTime = 9000u;
        r.presentStartTime = 2000u;
        r.presentEndTime = 2500u;
        r.driverStartTime = 3000u;
        r.driverEndTime = 2999u; // end < start -> 0
        r.osRenderQueueStartTime = 0u;
        r.osRenderQueueEndTime = 1234u;
        r.gpuRenderStartTime = 6000u;
        r.gpuRenderEndTime = 4999u; // gpuRenderEnd < simStart -> pcl=0且不计 pcl_count
        r.gpuActiveRenderTimeUs = 12u;
        r.gpuFrameTimeUs = 4659u;

        // 另一条零 simStartTime 的有效帧：不计 pcl_count。
        LatencyFrameReport &older = params.frameReport[5];
        older.frameID = 41u;
        older.simStartTime = 0u;
        older.gpuRenderEndTime = 8000u;

        const LatencySummary s = summarize_latency_report(params);
        CHECK_EQ(s.valid_count, 2u);
        CHECK_EQ(s.pcl_count, 0u);
        CHECK_EQ(s.latest_frame_id, 42u);
        CHECK_EQ(s.sim_us, 0u);
        CHECK_EQ(s.submit_us, 0u);
        CHECK_EQ(s.present_us, 500u);
        CHECK_EQ(s.drv_us, 0u);
        CHECK_EQ(s.osq_us, 0u);
        CHECK_EQ(s.gpu_us, 0u);
        CHECK_EQ(s.gpu_active_us, 12u);
        CHECK_EQ(s.gpu_frame_us, 4659u);
        CHECK_EQ(s.pcl_us, 0u);
    }
}

void test_optiscaler_probes_and_conflict()
{
    using namespace ngx_reflex;

    // Enabled
    CHECK(!parse_optiscaler_fg_enabled(nullptr, 0, 64));
    CHECK(!probe_str(parse_optiscaler_fg_enabled, L""));
    CHECK(!probe_str(parse_optiscaler_fg_enabled, L"   "));
    CHECK(!probe_str(parse_optiscaler_fg_enabled, L"0"));
    CHECK(!probe_str(parse_optiscaler_fg_enabled, L"false"));
    CHECK(!probe_str(parse_optiscaler_fg_enabled, L"FALSE"));
    CHECK(!probe_str(parse_optiscaler_fg_enabled, L"off"));
    CHECK(!probe_str(parse_optiscaler_fg_enabled, L"auto"));
    CHECK(!probe_str(parse_optiscaler_fg_enabled, L"truex"));
    CHECK(!probe_str(parse_optiscaler_fg_enabled, L"no"));
    CHECK(probe_str(parse_optiscaler_fg_enabled, L"1"));
    CHECK(probe_str(parse_optiscaler_fg_enabled, L"true"));
    CHECK(probe_str(parse_optiscaler_fg_enabled, L"TRUE"));
    CHECK(probe_str(parse_optiscaler_fg_enabled, L" True "));
    CHECK(probe_str(parse_optiscaler_fg_enabled, L"on"));
    CHECK(probe_str(parse_optiscaler_fg_enabled, L"ON"));
    CHECK(probe_str(parse_optiscaler_fg_enabled, L"yes"));

    // Enabled 显式非启用态（auto/false/0/off/no）：用于在 OptiScaler 关闭 FG 时忽略残留 FGOutput。
    CHECK(!parse_optiscaler_fg_enabled_inactive(nullptr, 0, 64));
    CHECK(!probe_str(parse_optiscaler_fg_enabled_inactive, L""));
    CHECK(!probe_str(parse_optiscaler_fg_enabled_inactive, L"   "));
    CHECK(!probe_str(parse_optiscaler_fg_enabled_inactive, L"1"));
    CHECK(!probe_str(parse_optiscaler_fg_enabled_inactive, L"true"));
    CHECK(!probe_str(parse_optiscaler_fg_enabled_inactive, L"TRUEX"));
    CHECK(!probe_str(parse_optiscaler_fg_enabled_inactive, L"on"));
    CHECK(!probe_str(parse_optiscaler_fg_enabled_inactive, L"yes"));
    CHECK(!probe_str(parse_optiscaler_fg_enabled_inactive, L"autox"));
    CHECK(!probe_str(parse_optiscaler_fg_enabled_inactive, L"auto1"));
    CHECK(probe_str(parse_optiscaler_fg_enabled_inactive, L"auto"));
    CHECK(probe_str(parse_optiscaler_fg_enabled_inactive, L"AUTO"));
    CHECK(probe_str(parse_optiscaler_fg_enabled_inactive, L" auto "));
    CHECK(probe_str(parse_optiscaler_fg_enabled_inactive, L"false"));
    CHECK(probe_str(parse_optiscaler_fg_enabled_inactive, L"FALSE"));
    CHECK(probe_str(parse_optiscaler_fg_enabled_inactive, L"0"));
    CHECK(probe_str(parse_optiscaler_fg_enabled_inactive, L"off"));
    CHECK(probe_str(parse_optiscaler_fg_enabled_inactive, L"OFF"));
    CHECK(probe_str(parse_optiscaler_fg_enabled_inactive, L"no"));
    CHECK(probe_str(parse_optiscaler_fg_enabled_inactive, L"NO"));
    {
        // 截断（count >= buf_cap - 1）保守判非 inactive ⇒ 继续检查 FGOutput。
        wchar_t trunc[4] = {L'a', L'u', L't', L'o'};
        CHECK(!parse_optiscaler_fg_enabled_inactive(trunc, 4, sizeof(trunc) / sizeof(trunc[0])));
    }

    // FGOutput：缺失/空/空白/auto/nofg 无冲突；其余非空值冲突。
    CHECK(!parse_optiscaler_fg_output_active(nullptr, 0, 64));
    CHECK(!probe_str(parse_optiscaler_fg_output_active, L""));
    CHECK(!probe_str(parse_optiscaler_fg_output_active, L" \t\r\n"));
    CHECK(!probe_str(parse_optiscaler_fg_output_active, L"auto"));
    CHECK(!probe_str(parse_optiscaler_fg_output_active, L"AUTO"));
    CHECK(!probe_str(parse_optiscaler_fg_output_active, L" Auto "));
    CHECK(!probe_str(parse_optiscaler_fg_output_active, L"nofg"));
    CHECK(!probe_str(parse_optiscaler_fg_output_active, L"NoFG"));
    CHECK(!probe_str(parse_optiscaler_fg_output_active, L" nofg\n"));
    CHECK(probe_str(parse_optiscaler_fg_output_active, L"dlssg"));
    CHECK(probe_str(parse_optiscaler_fg_output_active, L"DLSSG"));
    CHECK(probe_str(parse_optiscaler_fg_output_active, L"dlssgWithNvngx"));
    CHECK(probe_str(parse_optiscaler_fg_output_active, L"fsrfg"));
    CHECK(probe_str(parse_optiscaler_fg_output_active, L"xefg"));

    // 截断（count >= buf_cap-1）保守视为非 auto/nofg ⇒ 冲突。
    {
        wchar_t tiny[4] = {L'd', L'l', L's', L's'};
        CHECK(parse_optiscaler_fg_output_active(tiny, 4, sizeof(tiny) / sizeof(tiny[0])));
    }

    // FramerateLimit
    CHECK(!parse_optiscaler_framerate_limit(nullptr, 0, 64));
    CHECK(!probe_str(parse_optiscaler_framerate_limit, L""));
    CHECK(!probe_str(parse_optiscaler_framerate_limit, L"   "));
    CHECK(!probe_str(parse_optiscaler_framerate_limit, L"0"));
    CHECK(!probe_str(parse_optiscaler_framerate_limit, L" 0 "));
    CHECK(!probe_str(parse_optiscaler_framerate_limit, L"0.0"));
    CHECK(!probe_str(parse_optiscaler_framerate_limit, L"0.000"));
    CHECK(!probe_str(parse_optiscaler_framerate_limit, L"-1"));
    CHECK(!probe_str(parse_optiscaler_framerate_limit, L"-60"));
    CHECK(!probe_str(parse_optiscaler_framerate_limit, L"-0.0"));
    CHECK(!probe_str(parse_optiscaler_framerate_limit, L"+0"));
    CHECK(!probe_str(parse_optiscaler_framerate_limit, L"off"));
    CHECK(!probe_str(parse_optiscaler_framerate_limit, L"auto"));
    CHECK(!probe_str(parse_optiscaler_framerate_limit, L"60fps"));
    CHECK(!probe_str(parse_optiscaler_framerate_limit, L"1.2.3"));
    CHECK(!probe_str(parse_optiscaler_framerate_limit, L"."));
    CHECK(probe_str(parse_optiscaler_framerate_limit, L"1"));
    CHECK(probe_str(parse_optiscaler_framerate_limit, L"60"));
    CHECK(probe_str(parse_optiscaler_framerate_limit, L" 60 "));
    CHECK(probe_str(parse_optiscaler_framerate_limit, L"60.0"));
    CHECK(probe_str(parse_optiscaler_framerate_limit, L"60.5"));
    CHECK(probe_str(parse_optiscaler_framerate_limit, L"+30"));
    CHECK(probe_str(parse_optiscaler_framerate_limit, L"0001"));
    CHECK(probe_str(parse_optiscaler_framerate_limit, L"0.001"));
    CHECK(probe_str(parse_optiscaler_framerate_limit, L".5"));

    // Conflict decision + precedence
    {
        ConflictProbe none {};
        const ConflictDecision d0 = decide_conflict(none);
        CHECK(!d0.yield);
        CHECK(d0.reason == ConflictReason::None);
        CHECK(std::strcmp(conflict_reason_token(d0.reason), "none") == 0);

        ConflictProbe streamline {};
        streamline.streamline_present = true;
        const ConflictDecision d1 = decide_conflict(streamline);
        CHECK(d1.yield);
        CHECK(d1.reason == ConflictReason::Streamline);
        CHECK(std::strcmp(conflict_reason_token(d1.reason), "streamline") == 0);

        // 2026-12-23（NgxReflex 默认挂载）：OptiScaler 的 FG / FGOutput / FramerateLimit 不再触发退让；
        // 保留 ConflictReason 枚举与 token 映射的稳定断言。
        ConflictProbe fg {};
        fg.optiscaler_fg_enabled = true;
        const ConflictDecision d2 = decide_conflict(fg);
        CHECK(!d2.yield);
        CHECK(d2.reason == ConflictReason::None);
        CHECK(std::strcmp(conflict_reason_token(ConflictReason::OptiscalerFg), "optiscaler_fg") == 0);

        ConflictProbe output {};
        output.optiscaler_fg_output_active = true;
        const ConflictDecision d3 = decide_conflict(output);
        CHECK(!d3.yield);
        CHECK(d3.reason == ConflictReason::None);
        CHECK(std::strcmp(conflict_reason_token(ConflictReason::OptiscalerFgOutput), "optiscaler_fg_output") == 0);

        ConflictProbe limit {};
        limit.optiscaler_framerate_limit = true;
        const ConflictDecision d4 = decide_conflict(limit);
        CHECK(!d4.yield);
        CHECK(d4.reason == ConflictReason::None);
        CHECK(std::strcmp(conflict_reason_token(ConflictReason::OptiscalerFramerateLimit), "optiscaler_framerate_limit") == 0);

        // 2026-12-20（Stage B）：ConflictReason::NgxDlssg = 5，token 为 "ngx_dlssg"。
        // decide_conflict 的输入不含 dlssg 字段（由 set_yielded 主动触发）；确认枚举值、
        // token 映射与默认分支稳定。
        CHECK(static_cast<std::uint8_t>(ConflictReason::NgxDlssg) == 5u);
        CHECK(std::strcmp(conflict_reason_token(ConflictReason::NgxDlssg), "ngx_dlssg") == 0);
        CHECK(std::strcmp(conflict_reason_token(static_cast<ConflictReason>(99)), "none") == 0);

        ConflictProbe all {};
        all.streamline_present = true;
        all.optiscaler_fg_enabled = true;
        all.optiscaler_fg_output_active = true;
        all.optiscaler_framerate_limit = true;
        CHECK(decide_conflict(all).reason == ConflictReason::Streamline);

        ConflictProbe no_streamline = all;
        no_streamline.streamline_present = false;
        CHECK(!decide_conflict(no_streamline).yield);
        CHECK(decide_conflict(no_streamline).reason == ConflictReason::None);
    }
}

void check_markers(const ngx_reflex::FrameActions &a, std::uint64_t want_frame,
                   const ngx_reflex::LatencyMarker *want, std::size_t count, bool want_sleep,
                   const char *tag, int line)
{
    ++g_checks;
    if (a.frame_id != want_frame || a.marker_count != count || a.should_sleep != want_sleep)
    {
        ++g_failures;
        std::printf("FAIL [line %d] %s frame=%llu/%llu count=%zu/%zu sleep=%d/%d\n", line, tag,
                    static_cast<unsigned long long>(a.frame_id),
                    static_cast<unsigned long long>(want_frame), a.marker_count, count,
                    a.should_sleep ? 1 : 0, want_sleep ? 1 : 0);
    }
    for (std::size_t i = 0; i < count && i < a.marker_count; ++i)
    {
        ++g_checks;
        if (static_cast<std::uint32_t>(a.markers[i]) != static_cast<std::uint32_t>(want[i]))
        {
            ++g_failures;
            std::printf("FAIL [line %d] %s marker[%zu] got=%u want=%u\n", line, tag, i,
                        static_cast<unsigned>(a.markers[i]),
                        static_cast<unsigned>(want[i]));
        }
    }
}

#define CHECK_MARKERS(actions, frame, want, count, sleep, tag) \
    check_markers((actions), (frame), (want), (count), (sleep), (tag), __LINE__)

void test_frame_no_upscale()
{
    using namespace ngx_reflex;
    FrameState s {};
    const LatencyMarker pre_all[] = {LatencyMarker::SimulationStart, LatencyMarker::SimulationEnd,
                                     LatencyMarker::RenderSubmitStart, LatencyMarker::RenderSubmitEnd,
                                     LatencyMarker::PresentStart};
    const LatencyMarker post_only[] = {LatencyMarker::PresentEnd};

    CHECK(s.frame_id == 0);
    CHECK(!s.in_frame);

    FrameActions a = frame_present_pre(s);
    CHECK_MARKERS(a, 1, pre_all, 5, false, "frame1 pre no-upscale");
    CHECK(!a.reset_binding);

    // 同帧重复 present_pre 不得重复发标记。
    FrameActions dup_pre = frame_present_pre(s);
    CHECK_MARKERS(dup_pre, 1, nullptr, 0, false, "frame1 duplicate pre");

    FrameActions p = frame_present_post(s, 0);
    CHECK_MARKERS(p, 1, post_only, 1, true, "frame1 post ok");

    // 已闭合帧重复 present_post 无动作。
    FrameActions dup_post = frame_present_post(s, 0);
    CHECK_MARKERS(dup_post, 1, nullptr, 0, false, "frame1 duplicate post");

    // 第 2 帧：负 HRESULT（失败）→ 仍发 5，但不 Sleep。
    a = frame_present_pre(s);
    CHECK_MARKERS(a, 2, pre_all, 5, false, "frame2 pre");
    p = frame_present_post(s, static_cast<std::int32_t>(0x80004005u));
    CHECK_MARKERS(p, 2, post_only, 1, false, "frame2 post failed hr");

    // 第 3 帧：正状态码（SUCCEEDED）→ 允许 Sleep。
    a = frame_present_pre(s);
    CHECK_MARKERS(a, 3, pre_all, 5, false, "frame3 pre");
    p = frame_present_post(s, static_cast<std::int32_t>(0x087A0001u));
    CHECK_MARKERS(p, 3, post_only, 1, true, "frame3 post positive status");
}

void test_frame_one_upscale()
{
    using namespace ngx_reflex;
    FrameState s {};
    const LatencyMarker submit_markers[] = {LatencyMarker::SimulationStart,
                                            LatencyMarker::SimulationEnd,
                                            LatencyMarker::RenderSubmitStart};
    const LatencyMarker pre_tail[] = {LatencyMarker::RenderSubmitEnd,
                                      LatencyMarker::PresentStart};
    const LatencyMarker post_only[] = {LatencyMarker::PresentEnd};

    FrameActions u = frame_upscale_submit(s);
    CHECK_MARKERS(u, 1, submit_markers, 3, false, "frame1 submit");
    FrameActions pre = frame_present_pre(s);
    CHECK_MARKERS(pre, 1, pre_tail, 2, false, "frame1 pre after submit");
    FrameActions post = frame_present_post(s, 0);
    CHECK_MARKERS(post, 1, post_only, 1, true, "frame1 post");

    u = frame_upscale_submit(s);
    CHECK_MARKERS(u, 2, submit_markers, 3, false, "frame2 submit");
    pre = frame_present_pre(s);
    CHECK_MARKERS(pre, 2, pre_tail, 2, false, "frame2 pre");
    post = frame_present_post(s, -1);
    CHECK_MARKERS(post, 2, post_only, 1, false, "frame2 post failed");
}

void test_frame_multiple_upscale()
{
    using namespace ngx_reflex;
    FrameState s {};
    const LatencyMarker submit_markers[] = {LatencyMarker::SimulationStart,
                                            LatencyMarker::SimulationEnd,
                                            LatencyMarker::RenderSubmitStart};
    const LatencyMarker pre_tail[] = {LatencyMarker::RenderSubmitEnd,
                                      LatencyMarker::PresentStart};
    const LatencyMarker post_only[] = {LatencyMarker::PresentEnd};
    const LatencyMarker pre_all[] = {LatencyMarker::SimulationStart, LatencyMarker::SimulationEnd,
                                     LatencyMarker::RenderSubmitStart, LatencyMarker::RenderSubmitEnd,
                                     LatencyMarker::PresentStart};

    FrameActions u1 = frame_upscale_submit(s);
    CHECK_MARKERS(u1, 1, submit_markers, 3, false, "multi submit first");
    FrameActions u2 = frame_upscale_submit(s);
    CHECK_MARKERS(u2, 1, nullptr, 0, false, "multi submit second");
    FrameActions u3 = frame_upscale_submit(s);
    CHECK_MARKERS(u3, 1, nullptr, 0, false, "multi submit third");

    FrameActions pre = frame_present_pre(s);
    CHECK_MARKERS(pre, 1, pre_tail, 2, false, "multi pre");

    // present_pre 之后才来的 upscale_submit 不得补发 0/1/2。
    FrameActions late = frame_upscale_submit(s);
    CHECK_MARKERS(late, 1, nullptr, 0, false, "multi late submit");

    FrameActions post = frame_present_post(s, 0);
    CHECK_MARKERS(post, 1, post_only, 1, true, "multi post");

    // 下一帧无 upscale ⇒ 完整 0..4。
    FrameActions next_pre = frame_present_pre(s);
    CHECK_MARKERS(next_pre, 2, pre_all, 5, false, "multi next frame no-upscale");
}

void test_frame_post_without_pre()
{
    using namespace ngx_reflex;
    FrameState s {};
    const LatencyMarker submit_markers[] = {LatencyMarker::SimulationStart,
                                            LatencyMarker::SimulationEnd,
                                            LatencyMarker::RenderSubmitStart};
    const LatencyMarker pre_tail[] = {LatencyMarker::RenderSubmitEnd,
                                      LatencyMarker::PresentStart};
    const LatencyMarker post_only[] = {LatencyMarker::PresentEnd};

    FrameActions post = frame_present_post(s, 0);
    CHECK_MARKERS(post, 0, nullptr, 0, false, "post without pre fresh");
    CHECK(s.frame_id == 0);

    FrameActions u = frame_upscale_submit(s);
    CHECK_MARKERS(u, 1, submit_markers, 3, false, "submit before stray post");

    // 只有 submit、未 present_pre 时 present_post 无动作，且不破坏未闭合帧。
    FrameActions stray = frame_present_post(s, 0);
    CHECK_MARKERS(stray, 1, nullptr, 0, false, "post without pre after submit");
    CHECK(s.in_frame);

    FrameActions pre = frame_present_pre(s);
    CHECK_MARKERS(pre, 1, pre_tail, 2, false, "pre recovers frame after stray post");
    FrameActions ok_post = frame_present_post(s, 0);
    CHECK_MARKERS(ok_post, 1, post_only, 1, true, "post after recovered pre");
}

void test_frame_id_progression_and_reset_binding()
{
    using namespace ngx_reflex;
    FrameState s {};
    const LatencyMarker submit_markers[] = {LatencyMarker::SimulationStart,
                                            LatencyMarker::SimulationEnd,
                                            LatencyMarker::RenderSubmitStart};
    const LatencyMarker pre_tail[] = {LatencyMarker::RenderSubmitEnd,
                                      LatencyMarker::PresentStart};
    const LatencyMarker pre_all[] = {LatencyMarker::SimulationStart, LatencyMarker::SimulationEnd,
                                     LatencyMarker::RenderSubmitStart, LatencyMarker::RenderSubmitEnd,
                                     LatencyMarker::PresentStart};
    const LatencyMarker post_only[] = {LatencyMarker::PresentEnd};

    // 帧 1：无 upscale；帧 2：有 upscale；帧 3：无 upscale；帧 4：有 upscale。
    FrameActions a = frame_present_pre(s);
    CHECK_MARKERS(a, 1, pre_all, 5, false, "progression frame1");
    frame_present_post(s, 0);

    frame_upscale_submit(s);
    a = frame_present_pre(s);
    CHECK_MARKERS(a, 2, pre_tail, 2, false, "progression frame2");
    frame_present_post(s, 0);

    a = frame_present_pre(s);
    CHECK_MARKERS(a, 3, pre_all, 5, false, "progression frame3");
    frame_present_post(s, 0);

    frame_upscale_submit(s);
    a = frame_present_pre(s);
    CHECK_MARKERS(a, 4, pre_tail, 2, false, "progression frame4");
    frame_present_post(s, 0);

    // 未闭合帧（提交后未 present）上重置绑定：丢弃未闭合帧但保留 frame_id=5。
    a = frame_upscale_submit(s);
    CHECK_MARKERS(a, 5, submit_markers, 3, false, "reset submit frame5");
    FrameActions reset = frame_reset_binding(s);
    CHECK(reset.reset_binding);
    CHECK_MARKERS(reset, 5, nullptr, 0, false, "reset drops open frame");
    CHECK(!s.in_frame);
    CHECK(s.frame_id == 5);

    // 下一帧从 6 继续，不得重用 5。
    a = frame_present_pre(s);
    CHECK_MARKERS(a, 6, pre_all, 5, false, "after reset next frame");

    // present_pre 后重置：不补发 PRESENT_END，post 无动作。
    reset = frame_reset_binding(s);
    CHECK(reset.reset_binding);
    CHECK(s.frame_id == 6);
    FrameActions post = frame_present_post(s, 0);
    CHECK_MARKERS(post, 6, nullptr, 0, false, "post after reset drop");

    // 无未闭合帧时重置：frame_id 保持，下一帧继续递增到 7。
    reset = frame_reset_binding(s);
    CHECK(reset.reset_binding);
    CHECK(s.frame_id == 6);
    a = frame_present_pre(s);
    CHECK_MARKERS(a, 7, pre_all, 5, false, "after idle reset next frame");
    post = frame_present_post(s, 0);
    CHECK_MARKERS(post, 7, post_only, 1, true, "after reset frame7 post");
}

void test_phase2_state_machine()
{
    using namespace ngx_reflex;
    const LatencyMarker sim_start_only[] = {LatencyMarker::SimulationStart};
    const LatencyMarker sim_end_submit[] = {LatencyMarker::SimulationEnd,
                                            LatencyMarker::RenderSubmitStart};
    const LatencyMarker pre_tail[] = {LatencyMarker::RenderSubmitEnd,
                                      LatencyMarker::PresentStart};
    const LatencyMarker pre_after_sim[] = {LatencyMarker::SimulationEnd,
                                           LatencyMarker::RenderSubmitStart,
                                           LatencyMarker::RenderSubmitEnd,
                                           LatencyMarker::PresentStart};
    const LatencyMarker pre_all[] = {LatencyMarker::SimulationStart, LatencyMarker::SimulationEnd,
                                     LatencyMarker::RenderSubmitStart, LatencyMarker::RenderSubmitEnd,
                                     LatencyMarker::PresentStart};
    const LatencyMarker post_only[] = {LatencyMarker::PresentEnd};

    // 1) 标准 Phase 2：Sleep->SIM_START -> 首 RT 绑定 [1,2] -> 重复 no-op -> present_pre [3,4] -> present_post(0) [5]+sleep。
    {
        FrameState s {};
        FrameActions a = frame_sim_start_after_sleep(s);
        CHECK_MARKERS(a, 1, sim_start_only, 1, false, "p2 sim_start");
        // 已在帧内重复调用 frame_sim_start_after_sleep 应 no-op。
        FrameActions dup_sim = frame_sim_start_after_sleep(s);
        CHECK_MARKERS(dup_sim, 1, nullptr, 0, false, "p2 sim_start in_frame noop");

        a = frame_render_submit_start(s);
        CHECK_MARKERS(a, 1, sim_end_submit, 2, false, "p2 first rt bind");
        FrameActions dup_rt = frame_render_submit_start(s);
        CHECK_MARKERS(dup_rt, 1, nullptr, 0, false, "p2 dup rt bind noop");
        // upscale 兜底委托同样应 no-op。
        FrameActions dup_up = frame_upscale_submit(s);
        CHECK_MARKERS(dup_up, 1, nullptr, 0, false, "p2 upscale fallback noop");

        a = frame_present_pre(s);
        CHECK_MARKERS(a, 1, pre_tail, 2, false, "p2 present_pre");
        // present_pre_done == true 时 render_submit_start 应 no-op。
        FrameActions late_rt = frame_render_submit_start(s);
        CHECK_MARKERS(late_rt, 1, nullptr, 0, false, "p2 late rt bind noop");

        a = frame_present_post(s, 0);
        CHECK_MARKERS(a, 1, post_only, 1, true, "p2 present_post ok");
    }

    // 2) 无绘制帧：Sleep->SIM_START -> present_pre [1,2,3,4] -> present_post(0) [5]+sleep。
    {
        FrameState s {};
        FrameActions a = frame_sim_start_after_sleep(s);
        CHECK_MARKERS(a, 1, sim_start_only, 1, false, "p2 nodraw sim_start");
        a = frame_present_pre(s);
        CHECK_MARKERS(a, 1, pre_after_sim, 4, false, "p2 nodraw pre");
        // present_pre_done == true 后 render_submit_start no-op。
        FrameActions late_rt = frame_render_submit_start(s);
        CHECK_MARKERS(late_rt, 1, nullptr, 0, false, "p2 nodraw late rt noop");
        a = frame_present_post(s, 0);
        CHECK_MARKERS(a, 1, post_only, 1, true, "p2 nodraw post ok");
    }

    // 3) 无绘制帧 + 失败 Present（present_hr < 0）：[0] -> [1,2,3,4] -> [5] 且 should_sleep=false。
    {
        FrameState s {};
        FrameActions a = frame_sim_start_after_sleep(s);
        CHECK_MARKERS(a, 1, sim_start_only, 1, false, "p2 nodraw fail sim_start");
        a = frame_present_pre(s);
        CHECK_MARKERS(a, 1, pre_after_sim, 4, false, "p2 nodraw fail pre");
        a = frame_present_post(s, static_cast<std::int32_t>(0x887A0005u));
        CHECK_MARKERS(a, 1, post_only, 1, false, "p2 nodraw fail post no sleep");
    }

    // 4) sim_start 后 frame_reset_binding 丢弃未闭合帧并保持递增 frame_id。
    {
        FrameState s {};
        FrameActions a = frame_sim_start_after_sleep(s);
        CHECK_MARKERS(a, 1, sim_start_only, 1, false, "p2 reset sim_start");
        FrameActions reset = frame_reset_binding(s);
        CHECK(reset.reset_binding);
        CHECK_MARKERS(reset, 1, nullptr, 0, false, "p2 reset drops sim_start frame");
        CHECK(!s.in_frame);
        CHECK(!s.sim_started);
        CHECK(!s.render_submit_started);
        CHECK(!s.present_pre_done);
        CHECK_EQ(s.frame_id, 1u);

        // 下一帧无 Sleep 时由 present_pre 补齐 [0,1,2,3,4]，frame_id 递增到 2。
        a = frame_present_pre(s);
        CHECK_MARKERS(a, 2, pre_all, 5, false, "p2 after reset next frame");
        a = frame_present_post(s, 0);
        CHECK_MARKERS(a, 2, post_only, 1, true, "p2 after reset post");
    }
}

void test_latch_state_machine()
{
    using namespace ngx_reflex;
    CHECK(kSleepFailureThreshold == 3);

    LatchState s {};
    CHECK(s.consecutive_sleep_failures == 0);
    CHECK(!s.disabled);

    // 2 次失败不触发锁存。
    LatchDecision d = latch_on_sleep_failure(s);
    CHECK(!d.newly_disabled);
    CHECK(!d.should_disable_sleep_mode);
    CHECK(d.failure_count == 1);
    CHECK(s.consecutive_sleep_failures == 1);
    CHECK(!s.disabled);

    d = latch_on_sleep_failure(s);
    CHECK(!d.newly_disabled);
    CHECK(!d.should_disable_sleep_mode);
    CHECK(d.failure_count == 2);

    // 一次成功清零连续失败计数。
    d = latch_on_sleep_success(s);
    CHECK(!d.newly_disabled);
    CHECK(!d.should_disable_sleep_mode);
    CHECK(s.consecutive_sleep_failures == 0);
    CHECK(!s.disabled);

    // 再次两次失败 + 一次成功 ⇒ 仍不锁存。
    (void)latch_on_sleep_failure(s);
    (void)latch_on_sleep_failure(s);
    (void)latch_on_sleep_success(s);
    CHECK(s.consecutive_sleep_failures == 0);
    CHECK(!s.disabled);

    // 连续 3 次失败 ⇒ 锁存并请求关闭 sleep mode。
    d = latch_on_sleep_failure(s);
    CHECK(!d.newly_disabled);
    d = latch_on_sleep_failure(s);
    CHECK(!d.newly_disabled);
    d = latch_on_sleep_failure(s);
    CHECK(d.newly_disabled);
    CHECK(d.should_disable_sleep_mode);
    CHECK(d.failure_count == 3);
    CHECK(s.disabled);
    CHECK(s.consecutive_sleep_failures == 3);

    // 已锁存后再次失败/成功：不得重复触发 disable。
    d = latch_on_sleep_failure(s);
    CHECK(!d.newly_disabled);
    CHECK(!d.should_disable_sleep_mode);
    CHECK(s.consecutive_sleep_failures == 3);
    d = latch_on_sleep_success(s);
    CHECK(!d.newly_disabled);
    CHECK(!d.should_disable_sleep_mode);
    CHECK(s.consecutive_sleep_failures == 3);
    CHECK(s.disabled);

    // 直接 latch_disable（SetLatencyMarker / GetDevice / SetSleepMode 失败路径）。
    LatchState s2 {};
    d = latch_disable(s2);
    CHECK(d.newly_disabled);
    CHECK(d.should_disable_sleep_mode);
    CHECK(s2.disabled);
    d = latch_disable(s2);
    CHECK(!d.newly_disabled);
    CHECK(!d.should_disable_sleep_mode);

    // 带已有失败计数的直接锁存：报告计数且只触发一次。
    LatchState s3 {};
    (void)latch_on_sleep_failure(s3);
    (void)latch_on_sleep_failure(s3);
    d = latch_disable(s3);
    CHECK(d.newly_disabled);
    CHECK(d.should_disable_sleep_mode);
    CHECK(d.failure_count == 2);
    CHECK(s3.disabled);
}

void test_can_hot_switch_boost()
{
    using ngx_reflex::Mode;
    using ngx_reflex::can_hot_switch_boost;

    const Mode all[3] = { Mode::Off, Mode::On, Mode::Boost };
    for (Mode cur : all)
    {
        for (Mode target : all)
        {
            const bool expected = (cur == Mode::On || cur == Mode::Boost) &&
                                  (target == Mode::On || target == Mode::Boost);
            CHECK_EQ(can_hot_switch_boost(cur, target), expected);
        }
    }
}

void test_pcl_ping_helpers()
{
    using ngx_reflex::LatencyMarker;
    using ngx_reflex::compute_pcl_ping_interval_ms;
    using ngx_reflex::is_valid_pcl_ping_message;

    CHECK_EQ(static_cast<std::uint32_t>(LatencyMarker::PcLatencyPing), 8u);

    CHECK(!is_valid_pcl_ping_message(0u));
    CHECK(!is_valid_pcl_ping_message(0x000Fu));
    CHECK(!is_valid_pcl_ping_message(0x0400u));
    CHECK(!is_valid_pcl_ping_message(0x7FFFu));
    CHECK(!is_valid_pcl_ping_message(0x8000u));
    CHECK(!is_valid_pcl_ping_message(0xBFFFu));
    CHECK(is_valid_pcl_ping_message(0xC000u));
    CHECK(is_valid_pcl_ping_message(0xC2E3u));
    CHECK(is_valid_pcl_ping_message(0xFFFFu));
    CHECK(!is_valid_pcl_ping_message(0x10000u));
    CHECK(!is_valid_pcl_ping_message(0xFFFFFFFFu));

    CHECK_EQ(compute_pcl_ping_interval_ms(0u), 100u);
    CHECK_EQ(compute_pcl_ping_interval_ms(1u), 101u);
    CHECK_EQ(compute_pcl_ping_interval_ms(199u), 299u);
    CHECK_EQ(compute_pcl_ping_interval_ms(200u), 100u);
    CHECK_EQ(compute_pcl_ping_interval_ms(399u), 299u);
    CHECK_EQ(compute_pcl_ping_interval_ms(0xFFFFFFFFu), 100u + (0xFFFFFFFFu % 200u));
    for (std::uint32_t r = 0u; r < 1000u; ++r)
    {
        const std::uint32_t interval = compute_pcl_ping_interval_ms(r);
        CHECK(interval >= 100u && interval <= 299u);
    }
}

} // namespace

int main()
{
    test_parse_mode();
    test_can_hot_switch_boost();
    test_abi_and_constants();
    test_summarize_latency_report();
    test_optiscaler_probes_and_conflict();
    test_frame_no_upscale();
    test_frame_one_upscale();
    test_frame_multiple_upscale();
    test_frame_post_without_pre();
    test_frame_id_progression_and_reset_binding();
    test_phase2_state_machine();
    test_latch_state_machine();
    test_pcl_ping_helpers();

    std::printf("NgxReflexTest: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
