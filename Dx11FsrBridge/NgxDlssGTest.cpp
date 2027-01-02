// NgxDlssGTest.cpp —— NgxDlssG.h 纯逻辑层的零 D3D / 零 Win32 / 零 Streamline 单测。
//
// 2026-12-20（Stage B）：覆盖 parse_mode、decide_precheck 全优先级与 token、
// hudless_typed_format 8 对 + 边界、build_constants（矩阵/NaN/零尺寸/fov_v 透传与回退）、
// FrameStateMachine（3D/非 3D/去重/回滚/闭合后切回 3D/present_hr<0/sleep 锁存/
// suspend 粘滞/fatal/pool_share_failed）。断言风格与 NgxReflexTest.cpp 一致（自计数 +
// 失败行），不引第三方框架。

#include "FbFamilyTakeover.h"
#include "NgxDlssG.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <limits>
#include <vector>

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

bool near_eq(float a, float b)
{
    return std::fabs(a - b) <= 1e-5f;
}

ngx_dlssg::ModeParseResult parse_mode_str(const wchar_t *text)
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
    return ngx_dlssg::parse_mode(buf, len, sizeof(buf) / sizeof(buf[0]));
}

void test_parse_mode()
{
    using ngx_dlssg::Mode;
    using ngx_dlssg::ModeParseResult;

    // null / 空缓冲区 / 最小容量 / 截断。
    {
        const ModeParseResult null_result = ngx_dlssg::parse_mode(nullptr, 0, 64);
        CHECK(null_result.invalid);
        CHECK(null_result.mode == Mode::Off);

        wchar_t buf[64] {};
        const ModeParseResult empty_result = ngx_dlssg::parse_mode(buf, 0, 64);
        CHECK(empty_result.invalid);
        CHECK(empty_result.mode == Mode::Off);

        const ModeParseResult small_cap = ngx_dlssg::parse_mode(buf, 1, 2);
        CHECK(small_cap.invalid);
        CHECK(small_cap.mode == Mode::Off);

        // buf_cap=2 时单个字符已贴合 buf_cap-1 ⇒ 无法与截断区分，保守判非法。
        wchar_t tiny[2] = {L'0', L'\0'};
        const ModeParseResult tiny_result =
            ngx_dlssg::parse_mode(tiny, 1, sizeof(tiny) / sizeof(tiny[0]));
        CHECK(tiny_result.invalid);
        CHECK(tiny_result.mode == Mode::Off);

        // buf_cap=3 时 "0\0" 有余量 ⇒ 合法。
        wchar_t exact[3] = {L'0', L'\0', L'\0'};
        const ModeParseResult exact_result =
            ngx_dlssg::parse_mode(exact, 1, sizeof(exact) / sizeof(exact[0]));
        CHECK(!exact_result.invalid);
        CHECK(exact_result.mode == Mode::Off);

        // 真实截断边界：count == buf_cap - 1 判非法；count == buf_cap - 2 且 NUL 结尾合法。
        wchar_t trunc4[4] = {L'o', L'n', L'x', L'\0'};
        const ModeParseResult trunc_result =
            ngx_dlssg::parse_mode(trunc4, 3, sizeof(trunc4) / sizeof(trunc4[0]));
        CHECK(trunc_result.invalid);
        CHECK(trunc_result.mode == Mode::Off);
        wchar_t exact4[4] = {L'o', L'n', L'\0', L'\0'};
        const ModeParseResult exact4_result =
            ngx_dlssg::parse_mode(exact4, 2, sizeof(exact4) / sizeof(exact4[0]));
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
            ngx_dlssg::parse_mode(non_nul, 2, sizeof(non_nul) / sizeof(non_nul[0]));
        CHECK(non_nul_result.invalid);
        CHECK(non_nul_result.mode == Mode::Off);

        wchar_t embedded[8] = {L'o', L'n', L'\0', L'x', L'\0', L'\0', L'\0', L'\0'};
        const ModeParseResult embedded_result =
            ngx_dlssg::parse_mode(embedded, 4, sizeof(embedded) / sizeof(embedded[0]));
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
        };
        for (const ValidCase &c : cases)
        {
            const ModeParseResult result = parse_mode_str(c.text);
            CHECK(!result.invalid);
            CHECK(result.mode == c.want);
        }
    }

    // 2026-12-23（官方 MFG）：固定 2x..6x 与动态 MFG 解析。
    {
        struct MfgCase
        {
            const wchar_t *text;
            Mode want_mode;
            std::uint32_t want_gen;
            std::uint32_t want_fps;
        };
        const MfgCase mfg_cases[] = {
            {L"on", Mode::On, 1u, 0u},
            {L"1", Mode::On, 1u, 0u},
            {L"2x", Mode::On, 1u, 0u},
            {L" 2X\t", Mode::On, 1u, 0u},
            {L"3x", Mode::On, 2u, 0u},
            {L" 4X\r\n", Mode::On, 3u, 0u},
            {L"5x", Mode::On, 4u, 0u},
            {L"6x", Mode::On, 5u, 0u},
            {L"dynamic", Mode::Dynamic, 1u, 0u},
            {L"DYNAMIC", Mode::Dynamic, 1u, 0u},
            {L"dynamic:30", Mode::Dynamic, 1u, 30u},
            {L"dynamic:120", Mode::Dynamic, 1u, 120u},
            {L"dynamic:240", Mode::Dynamic, 1u, 240u},
            {L"dynamic:1000", Mode::Dynamic, 1u, 1000u},
            {L"  Dynamic:144\t", Mode::Dynamic, 1u, 144u},
        };
        for (const MfgCase &c : mfg_cases)
        {
            const ModeParseResult result = parse_mode_str(c.text);
            CHECK(!result.invalid);
            CHECK(result.mode == c.want_mode);
            CHECK_EQ(result.num_frames_to_generate, c.want_gen);
            CHECK_EQ(result.dynamic_target_fps, c.want_fps);
        }
    }

    // 非法值：越界数字 / 符号 / 拼错 / 非 ASCII 空白 / 布尔词。
    {
        const wchar_t *const invalid_cases[] = {
            L"2",
            L"boost",
            L"-1",
            L"+1",
            L"01",
            L"true",
            L"false",
            L"auto",
            L"onn",
            L"o n",
            L"\u3000on",
            L"on\u3000",
            L"启用",
            // 2026-12-23（官方 MFG）：越界倍率/非法动态目标帧率。
            L"1x",
            L"7x",
            L"0x",
            L"dynamic:",
            L"dynamic:0",
            L"dynamic:29",
            L"dynamic:1001",
            L"dynamic:0120",
            L"dynamic: 120",
            L"dynamic:120.5",
            L"dynamic:abc",
            L"dynamic:-60",
            L"dynamic:+60",
        };
        for (const wchar_t *text : invalid_cases)
        {
            const ModeParseResult result = parse_mode_str(text);
            CHECK(result.invalid);
            CHECK(result.mode == Mode::Off);
            CHECK_EQ(result.num_frames_to_generate, 1u);
            CHECK_EQ(result.dynamic_target_fps, 0u);
        }
        const ModeParseResult off_result = parse_mode_str(L"off");
        CHECK(!off_result.invalid);
        CHECK(off_result.mode == Mode::Off);
        CHECK_EQ(off_result.num_frames_to_generate, 1u);
        CHECK_EQ(off_result.dynamic_target_fps, 0u);
    }
}

void check_dec(const ngx_dlssg::PrecheckDecision &d, bool allow,
               ngx_dlssg::PrecheckReason reason, const char *token, int line)
{
    ++g_checks;
    const char *got_token = ngx_dlssg::precheck_reason_token(d.reason);
    if (d.allow != allow || d.reason != reason || std::strcmp(got_token, token) != 0)
    {
        ++g_failures;
        std::printf("FAIL [line %d] precheck allow=%d/%d reason=%u/%u token=%s/%s\n", line,
                    d.allow ? 1 : 0, allow ? 1 : 0,
                    static_cast<unsigned>(d.reason), static_cast<unsigned>(reason), got_token,
                    token);
    }
}

#define CHECK_DEC(d, allow, reason, token) check_dec((d), (allow), (reason), (token), __LINE__)

void test_precheck()
{
    using namespace ngx_dlssg;

    // 全零输入：ModeOff 优先。
    {
        PrecheckInput p {};
        CHECK_DEC(decide_precheck(p), false, PrecheckReason::ModeOff, "off");
    }

    PrecheckInput good {};
    good.enabled = true;
    good.backend_is_ngx = true;
    good.vendor_nvidia = true;
    good.external_streamline = false;
    good.optiscaler_fg_enabled = false;
    good.optiscaler_fg_output_active = false;
    good.optiscaler_framerate_limit = false;
    good.runtime_files_present = true;
    good.runtime_version_match = true;

    // 全好 → Allow。
    CHECK_DEC(decide_precheck(good), true, PrecheckReason::Allow, "allow");

    // 从后向前逐级注入冲突并保留后续更差条件，验证严格优先级。
    {
        PrecheckInput p = good;
        p.runtime_version_match = false;
        CHECK_DEC(decide_precheck(p), false, PrecheckReason::RuntimeVersionMismatch,
                  "runtime_version_mismatch");
    }
    {
        PrecheckInput p = good;
        p.runtime_files_present = false;
        p.runtime_version_match = false;
        CHECK_DEC(decide_precheck(p), false, PrecheckReason::RuntimeMissing, "runtime_missing");
    }
    // 2026-12-23：OptiScaler.ini 的 FG/输出/限帧标志不再触发预检退让，仍遵守后续硬门禁优先级。
    {
        PrecheckInput p = good;
        p.optiscaler_fg_enabled = true;
        p.optiscaler_fg_output_active = true;
        p.optiscaler_framerate_limit = true;
        CHECK_DEC(decide_precheck(p), true, PrecheckReason::Allow, "allow");

        p = good;
        p.optiscaler_fg_enabled = true;
        p.optiscaler_fg_output_active = true;
        p.optiscaler_framerate_limit = true;
        p.runtime_files_present = false;
        p.runtime_version_match = false;
        CHECK_DEC(decide_precheck(p), false, PrecheckReason::RuntimeMissing, "runtime_missing");

        p = good;
        p.optiscaler_fg_enabled = true;
        p.optiscaler_fg_output_active = true;
        p.optiscaler_framerate_limit = true;
        p.runtime_version_match = false;
        CHECK_DEC(decide_precheck(p), false, PrecheckReason::RuntimeVersionMismatch,
                  "runtime_version_mismatch");
    }
    {
        PrecheckInput p = good;
        p.external_streamline = true;
        p.optiscaler_fg_enabled = true;
        p.optiscaler_fg_output_active = true;
        p.optiscaler_framerate_limit = true;
        p.runtime_files_present = false;
        p.runtime_version_match = false;
        CHECK_DEC(decide_precheck(p), false, PrecheckReason::ExternalStreamline,
                  "external_streamline");
    }
    {
        PrecheckInput p = good;
        p.vendor_nvidia = false;
        p.external_streamline = true;
        p.optiscaler_fg_enabled = true;
        p.optiscaler_fg_output_active = true;
        p.optiscaler_framerate_limit = true;
        p.runtime_files_present = false;
        p.runtime_version_match = false;
        CHECK_DEC(decide_precheck(p), false, PrecheckReason::NonNvidiaVendor, "non_nvidia");
    }
    {
        PrecheckInput p = good;
        p.backend_is_ngx = false;
        p.vendor_nvidia = false;
        p.external_streamline = true;
        p.optiscaler_fg_enabled = true;
        p.optiscaler_fg_output_active = true;
        p.optiscaler_framerate_limit = true;
        p.runtime_files_present = false;
        p.runtime_version_match = false;
        CHECK_DEC(decide_precheck(p), false, PrecheckReason::NotNgxBackend, "not_ngx");
    }
    {
        PrecheckInput p = good;
        p.enabled = false;
        p.backend_is_ngx = false;
        p.vendor_nvidia = false;
        p.external_streamline = true;
        p.optiscaler_fg_enabled = true;
        p.optiscaler_fg_output_active = true;
        p.optiscaler_framerate_limit = true;
        p.runtime_files_present = false;
        p.runtime_version_match = false;
        CHECK_DEC(decide_precheck(p), false, PrecheckReason::ModeOff, "off");
    }

    // 单独触发每个原因（前序条件均正常）。
    {
        PrecheckInput p = good;
        p.external_streamline = true;
        CHECK_DEC(decide_precheck(p), false, PrecheckReason::ExternalStreamline,
                  "external_streamline");
        // 2026-12-23：OptiScaler 三项标志不再触发预检退让；显式保留 token 映射断言。
        CHECK(std::strcmp(precheck_reason_token(PrecheckReason::OptiscalerFg), "optiscaler_fg") == 0);
        CHECK(std::strcmp(precheck_reason_token(PrecheckReason::OptiscalerFgOutput),
                          "optiscaler_fg_output") == 0);
        CHECK(std::strcmp(precheck_reason_token(PrecheckReason::OptiscalerFramerateLimit),
                          "optiscaler_framerate_limit") == 0);
        p = good;
        p.optiscaler_fg_enabled = true;
        CHECK_DEC(decide_precheck(p), true, PrecheckReason::Allow, "allow");
        p = good;
        p.optiscaler_fg_output_active = true;
        CHECK_DEC(decide_precheck(p), true, PrecheckReason::Allow, "allow");
        p = good;
        p.optiscaler_framerate_limit = true;
        CHECK_DEC(decide_precheck(p), true, PrecheckReason::Allow, "allow");
        p = good;
        p.runtime_files_present = false;
        CHECK_DEC(decide_precheck(p), false, PrecheckReason::RuntimeMissing, "runtime_missing");
        p = good;
        p.runtime_version_match = false;
        CHECK_DEC(decide_precheck(p), false, PrecheckReason::RuntimeVersionMismatch,
                  "runtime_version_mismatch");
    }

    // 2026-12-23：OptiScaler 的 FG/输出/限帧三项标志不再触发退让（无论 optiscaler_fg_input_dlssg
    // 取值），但 optiscaler_fg_input_dlssg 仍放行非 NVIDIA 显卡；其余硬门禁照常拒绝。
    {
        PrecheckInput p = good;
        p.optiscaler_fg_input_dlssg = true;
        p.optiscaler_fg_enabled = true;
        p.optiscaler_fg_output_active = true;
        p.optiscaler_framerate_limit = true;
        CHECK_DEC(decide_precheck(p), true, PrecheckReason::Allow, "allow");

        p.enabled = false;
        CHECK_DEC(decide_precheck(p), false, PrecheckReason::ModeOff, "off");

        p = good;
        p.optiscaler_fg_input_dlssg = true;
        p.backend_is_ngx = false;
        CHECK_DEC(decide_precheck(p), false, PrecheckReason::NotNgxBackend, "not_ngx");

        p = good;
        p.optiscaler_fg_input_dlssg = true;
        p.vendor_nvidia = false;
        p.optiscaler_fg_output_active = true;
        CHECK_DEC(decide_precheck(p), true, PrecheckReason::Allow, "allow");

        p = good;
        p.optiscaler_fg_input_dlssg = true;
        p.external_streamline = true;
        CHECK_DEC(decide_precheck(p), false, PrecheckReason::ExternalStreamline,
                  "external_streamline");

        p = good;
        p.optiscaler_fg_input_dlssg = true;
        p.runtime_files_present = false;
        CHECK_DEC(decide_precheck(p), false, PrecheckReason::RuntimeMissing, "runtime_missing");

        p = good;
        p.optiscaler_fg_input_dlssg = true;
        p.runtime_version_match = false;
        CHECK_DEC(decide_precheck(p), false, PrecheckReason::RuntimeVersionMismatch,
                  "runtime_version_mismatch");
    }
}

bool parse_fg_input_dlssg_str(const wchar_t *text)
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
    return ngx_dlssg::parse_optiscaler_fg_input_dlssg(buf, len, sizeof(buf) / sizeof(buf[0]));
}

void test_parse_optiscaler_fg_input_dlssg()
{
    using ngx_dlssg::parse_optiscaler_fg_input_dlssg;

    CHECK(!parse_optiscaler_fg_input_dlssg(nullptr, 0, 64));
    CHECK(!parse_fg_input_dlssg_str(L""));
    CHECK(!parse_fg_input_dlssg_str(L"   "));
    CHECK(!parse_fg_input_dlssg_str(L"\t\r\n\v\f "));

    // 截断边界：5 字符 "dlssg" 需要 buf_cap >= 7（至少留 1 个额外槽位）。
    wchar_t tiny[6] = {L'd', L'l', L's', L's', L'g', L'\0'};
    CHECK(!parse_optiscaler_fg_input_dlssg(tiny, 5, sizeof(tiny) / sizeof(tiny[0])));
    wchar_t exact[7] = {L'd', L'l', L's', L's', L'g', L'\0', L'\0'};
    CHECK(parse_optiscaler_fg_input_dlssg(exact, 5, sizeof(exact) / sizeof(exact[0])));

    // 缺 NUL 与内嵌 NUL。
    wchar_t non_nul[8] = {L'd', L'l', L's', L's', L'g', L'x', L'x', L'x'};
    CHECK(!parse_optiscaler_fg_input_dlssg(non_nul, 5, sizeof(non_nul) / sizeof(non_nul[0])));
    wchar_t embedded[8] = {L'd', L'l', L's', L's', L'g', L'\0', L'x', L'\0'};
    CHECK(!parse_optiscaler_fg_input_dlssg(embedded, 6, sizeof(embedded) / sizeof(embedded[0])));

    // 合法值：trim + ASCII 大小写无关。
    CHECK(parse_fg_input_dlssg_str(L"dlssg"));
    CHECK(parse_fg_input_dlssg_str(L"DLSSG"));
    CHECK(parse_fg_input_dlssg_str(L"  DlSsG\t"));
    CHECK(parse_fg_input_dlssg_str(L"\r\ndlssg\n"));
    CHECK(parse_fg_input_dlssg_str(L"nukems"));
    CHECK(parse_fg_input_dlssg_str(L"Nukems"));
    CHECK(parse_fg_input_dlssg_str(L"  NUKEMS\t"));

    // 非 dlssg/nukems 或非 ASCII 空白。
    CHECK(!parse_fg_input_dlssg_str(L"auto"));
    CHECK(!parse_fg_input_dlssg_str(L"nofg"));
    CHECK(!parse_fg_input_dlssg_str(L"nvngxfg"));
    CHECK(!parse_fg_input_dlssg_str(L"dlssg2"));
    CHECK(!parse_fg_input_dlssg_str(L"dlss"));
    CHECK(!parse_fg_input_dlssg_str(L"nukems2"));
    CHECK(!parse_fg_input_dlssg_str(L"nukem"));
    CHECK(!parse_fg_input_dlssg_str(L"\u3000dlssg"));
    CHECK(!parse_fg_input_dlssg_str(L"dlssg\u3000"));
}

void test_hudless_typed_format()
{
    using namespace ngx_dlssg;

    struct Pair
    {
        std::uint32_t in;
        std::uint32_t out;
    };
    const Pair pairs[] = {
        {23u, 24u}, {24u, 24u}, {27u, 28u}, {28u, 28u},
        {29u, 28u}, {90u, 87u}, {87u, 87u}, {91u, 87u},
    };
    for (const Pair &p : pairs)
        CHECK_EQ(hudless_typed_format(p.in), p.out);

    const std::uint32_t unsupported[] = {
        0u, 10u, 22u, 25u, 26u, 30u, 42u, 86u, 88u, 89u, 92u, 999u, 0xFFFFFFFFu,
    };
    for (std::uint32_t fmt : unsupported)
        CHECK_EQ(hudless_typed_format(fmt), 0u);
}

void test_ui_src_srv_format()
{
    using namespace ngx_dlssg;

    struct Pair
    {
        std::uint32_t in;
        std::uint32_t out;
    };
    const Pair pairs[] = {
        {27u, 28u}, {28u, 28u}, {29u, 28u},
        {90u, 87u}, {87u, 87u}, {91u, 87u},
        {9u, 10u}, {10u, 10u},
    };
    for (const Pair &p : pairs)
        CHECK_EQ(ui_src_srv_format(p.in), p.out);

    const std::uint32_t unsupported[] = {
        0u, 23u, 24u, 61u, 2u, 28u + 100u, 999u, 0xFFFFFFFFu,
    };
    for (std::uint32_t fmt : unsupported)
        CHECK_EQ(ui_src_srv_format(fmt), 0u);
}

void test_build_constants()
{
    using namespace ngx_dlssg;

    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();

    // 默认输入：行主序单位阵、cameraMotionIncluded/depthInverted 恒 true、valid。
    {
        ConstantsInput in {};
        const ConstantsData cd = build_constants(in);
        CHECK(cd.valid);
        for (int i = 0; i < 16; ++i)
        {
            const float want = (i == 0 || i == 5 || i == 10 || i == 15) ? 1.0f : 0.0f;
            CHECK_EQ(cd.m[i], want);
        }
        CHECK(near_eq(cd.jitter[0], 0.0f));
        CHECK(near_eq(cd.jitter[1], 0.0f));
        CHECK(near_eq(cd.mvec_scale[0], 1.0f));
        CHECK(near_eq(cd.mvec_scale[1], 1.0f));
        CHECK(near_eq(cd.aspect, 1.0f));
        CHECK(near_eq(cd.near_z, 0.1f));
        CHECK(near_eq(cd.far_z, 1000.0f));
        CHECK(near_eq(cd.fov_v, 1.0472f));
        CHECK(!cd.reset);
        CHECK(!cd.motion_vectors_jittered);
        CHECK(cd.camera_motion_included);
        CHECK(cd.depth_inverted);
    }

    // 正常值透传：fov_v 等仅在非有限/非正时回退，正常输入必须原样保留。
    {
        ConstantsInput in {};
        in.jitter_x = 0.25f;
        in.jitter_y = -0.5f;
        in.motion_scale_x = 1280.0f;
        in.motion_scale_y = -720.0f;
        in.render_w = 1280.0f;
        in.render_h = 720.0f;
        in.display_w = 1920.0f;
        in.display_h = 1080.0f;
        in.near_z = 0.25f;
        in.far_z = 500.0f;
        in.fov_v = 0.7853981634f * 1.25f;
        in.reset = true;
        in.motion_vectors_jittered = true;
        const ConstantsData cd = build_constants(in);
        CHECK(cd.valid);
        CHECK(near_eq(cd.jitter[0], 0.25f));
        CHECK(near_eq(cd.jitter[1], -0.5f));
        CHECK(near_eq(cd.mvec_scale[0], 1.0f));
        CHECK(near_eq(cd.mvec_scale[1], -1.0f));
        CHECK(near_eq(cd.aspect, 1920.0f / 1080.0f));
        CHECK(near_eq(cd.near_z, 0.25f));
        CHECK(near_eq(cd.far_z, 500.0f));
        CHECK(near_eq(cd.fov_v, 0.7853981634f * 1.25f));
        CHECK(cd.reset);
        CHECK(cd.motion_vectors_jittered);
        CHECK(cd.camera_motion_included);
        CHECK(cd.depth_inverted);
    }

    // 非 ±1 运动缩放归一化。
    {
        ConstantsInput in {};
        in.motion_scale_x = 640.0f;
        in.motion_scale_y = 0.0f;
        in.render_w = 1280.0f;
        in.render_h = 720.0f;
        const ConstantsData cd = build_constants(in);
        CHECK(cd.valid);
        CHECK(near_eq(cd.mvec_scale[0], 0.5f));
        CHECK(near_eq(cd.mvec_scale[1], 0.0f));
    }

    // NaN / Inf 净化：jitter、motion scale、near/far/fov 回退默认，aspect 用 render 比例兜底。
    {
        ConstantsInput in {};
        in.jitter_x = qnan;
        in.jitter_y = inf;
        in.motion_scale_x = qnan;
        in.motion_scale_y = -inf;
        in.render_w = 1280.0f;
        in.render_h = 720.0f;
        in.display_w = qnan;
        in.display_h = inf;
        in.near_z = qnan;
        in.far_z = inf;
        in.fov_v = -inf;
        const ConstantsData cd = build_constants(in);
        CHECK(cd.valid);
        CHECK_EQ(cd.jitter[0], 0.0f);
        CHECK_EQ(cd.jitter[1], 0.0f);
        CHECK_EQ(cd.mvec_scale[0], 0.0f);
        CHECK_EQ(cd.mvec_scale[1], 0.0f);
        CHECK(near_eq(cd.aspect, 1280.0f / 720.0f));
        CHECK(near_eq(cd.near_z, 0.1f));
        CHECK(near_eq(cd.far_z, 1000.0f));
        CHECK(near_eq(cd.fov_v, 1.0472f));
    }

    // 零/负/非有限尺寸保护。
    {
        ConstantsInput in {};
        in.render_w = 0.0f;
        in.render_h = 720.0f;
        const ConstantsData cd = build_constants(in);
        CHECK(!cd.valid);
        CHECK_EQ(cd.mvec_scale[0], 0.0f);
        CHECK_EQ(cd.mvec_scale[1], 0.0f);
    }
    {
        ConstantsInput in {};
        in.render_w = qnan;
        in.render_h = 720.0f;
        const ConstantsData cd = build_constants(in);
        CHECK(!cd.valid);
        CHECK_EQ(cd.mvec_scale[0], 0.0f);
        CHECK_EQ(cd.mvec_scale[1], 0.0f);
    }
    {
        ConstantsInput in {};
        in.render_w = 1280.0f;
        in.render_h = -720.0f;
        const ConstantsData cd = build_constants(in);
        CHECK(!cd.valid);
        CHECK_EQ(cd.mvec_scale[0], 0.0f);
        CHECK_EQ(cd.mvec_scale[1], 0.0f);
    }

    // aspect 回退链：display 合法 → display 比；display_h 零 → render 比；再零 → 1.0。
    {
        ConstantsInput in {};
        in.display_w = 1920.0f;
        in.display_h = 0.0f;
        in.render_w = 1280.0f;
        in.render_h = 720.0f;
        const ConstantsData cd = build_constants(in);
        CHECK(cd.valid);
        CHECK(near_eq(cd.aspect, 1280.0f / 720.0f));
    }
    {
        ConstantsInput in {};
        in.display_w = 0.0f;
        in.display_h = 1080.0f;
        in.render_w = 1280.0f;
        in.render_h = 720.0f;
        const ConstantsData cd = build_constants(in);
        CHECK(cd.valid);
        CHECK(near_eq(cd.aspect, 1280.0f / 720.0f));
    }
    {
        ConstantsInput in {};
        in.display_w = 1920.0f;
        in.display_h = 0.0f;
        in.render_w = 1280.0f;
        in.render_h = 0.0f;
        const ConstantsData cd = build_constants(in);
        CHECK(!cd.valid);
        CHECK(near_eq(cd.aspect, 1.0f));
    }
    {
        ConstantsInput in {};
        in.display_w = 1920.0f;
        in.display_h = qnan;
        in.render_w = 0.0f;
        in.render_h = 0.0f;
        const ConstantsData cd = build_constants(in);
        CHECK(!cd.valid);
        CHECK(near_eq(cd.aspect, 1.0f));
    }

    // near/far/fov：仅非有限或 <=0 回退默认；极小正值也照常透传。
    {
        ConstantsInput in {};
        in.near_z = 0.0f;
        in.far_z = -10.0f;
        in.fov_v = 0.0f;
        const ConstantsData cd = build_constants(in);
        CHECK(near_eq(cd.near_z, 0.1f));
        CHECK(near_eq(cd.far_z, 1000.0f));
        CHECK(near_eq(cd.fov_v, 1.0472f));
    }
    {
        ConstantsInput in {};
        in.near_z = 0.01f;
        in.far_z = 0.5f;
        in.fov_v = 0.3f;
        const ConstantsData cd = build_constants(in);
        CHECK(near_eq(cd.near_z, 0.01f));
        CHECK(near_eq(cd.far_z, 0.5f));
        CHECK(near_eq(cd.fov_v, 0.3f));
    }
}

void test_dilate_mv_pure_logic()
{
    using namespace ngx_dlssg;

    CHECK_EQ(kMaxDilateMvRadius, 16u);

    auto p = [](const wchar_t *s) { return parse_dilate_mv(s, std::wcslen(s), 32u); };

    // auto
    {
        const DilateMvParseResult r = p(L"auto");
        CHECK(!r.invalid && r.mode == DilateMvMode::Auto && r.manual_radius == 0u);
    }
    {
        const DilateMvParseResult r = p(L"AUTO");
        CHECK(!r.invalid && r.mode == DilateMvMode::Auto && r.manual_radius == 0u);
    }
    {
        const DilateMvParseResult r = p(L"  auto  ");
        CHECK(!r.invalid && r.mode == DilateMvMode::Auto && r.manual_radius == 0u);
    }

    // off / 0 / 00
    {
        const DilateMvParseResult r = p(L"off");
        CHECK(!r.invalid && r.mode == DilateMvMode::Off && r.manual_radius == 0u);
    }
    {
        const DilateMvParseResult r = p(L"OFF");
        CHECK(!r.invalid && r.mode == DilateMvMode::Off && r.manual_radius == 0u);
    }
    {
        const DilateMvParseResult r = p(L"0");
        CHECK(!r.invalid && r.mode == DilateMvMode::Off && r.manual_radius == 0u);
    }
    {
        const DilateMvParseResult r = p(L"00");
        CHECK(!r.invalid && r.mode == DilateMvMode::Off && r.manual_radius == 0u);
    }

    // manual 1..16
    {
        const DilateMvParseResult r = p(L"1");
        CHECK(!r.invalid && r.mode == DilateMvMode::Manual && r.manual_radius == 1u);
    }
    {
        const DilateMvParseResult r = p(L"6");
        CHECK(!r.invalid && r.mode == DilateMvMode::Manual && r.manual_radius == 6u);
    }
    {
        const DilateMvParseResult r = p(L"16");
        CHECK(!r.invalid && r.mode == DilateMvMode::Manual && r.manual_radius == 16u);
    }
    {
        const DilateMvParseResult r = p(L"  12  ");
        CHECK(!r.invalid && r.mode == DilateMvMode::Manual && r.manual_radius == 12u);
    }

    // invalid
    CHECK(p(L"-1").invalid);
    CHECK(p(L"+6").invalid);
    CHECK(p(L"17").invalid);
    CHECK(p(L"160").invalid);
    CHECK(p(L"2.5").invalid);
    CHECK(p(L"abc").invalid);
    CHECK(p(L"").invalid);
    CHECK(p(L"   ").invalid);
    CHECK(parse_dilate_mv(nullptr, 4u, 32u).invalid);
    CHECK(parse_dilate_mv(L"auto", 4u, 5u).invalid);  // 截断态 (count >= cap - 1)
    CHECK(parse_dilate_mv(L"1", 1u, 2u).invalid);     // 边界截断态 (count == cap - 1)
    {
        const wchar_t no_nul[4] = { L'a', L'u', L't', L'o' };
        CHECK(parse_dilate_mv(no_nul, 3u, 4u).invalid);  // 截断且缺 NUL（count == cap - 1 且无结尾 '\0'）
        const wchar_t bad_nul[5] = { L'6', L'x', L'y', L'z', L'\0' };
        CHECK(parse_dilate_mv(bad_nul, 1u, 5u).invalid); // 非截断但 buf[count] != L'\0'
    }

    // resolve_dilate_mv_radius
    CHECK_EQ(resolve_dilate_mv_radius({ DilateMvMode::Off, 6u }, 2160u), 0u);
    CHECK_EQ(resolve_dilate_mv_radius({ DilateMvMode::Auto, 0u }, 0u), 0u);
    CHECK_EQ(resolve_dilate_mv_radius({ DilateMvMode::Auto, 0u }, 100u), 1u);
    CHECK_EQ(resolve_dilate_mv_radius({ DilateMvMode::Auto, 0u }, 360u), 1u);
    CHECK_EQ(resolve_dilate_mv_radius({ DilateMvMode::Auto, 0u }, 720u), 2u);
    CHECK_EQ(resolve_dilate_mv_radius({ DilateMvMode::Auto, 0u }, 1080u), 3u);
    CHECK_EQ(resolve_dilate_mv_radius({ DilateMvMode::Auto, 0u }, 1440u), 4u);
    CHECK_EQ(resolve_dilate_mv_radius({ DilateMvMode::Auto, 0u }, 2160u), 6u);
    CHECK_EQ(resolve_dilate_mv_radius({ DilateMvMode::Auto, 0u }, 4320u), 12u);
    CHECK_EQ(resolve_dilate_mv_radius({ DilateMvMode::Auto, 0u }, 8000u), 16u);
    CHECK_EQ(resolve_dilate_mv_radius({ DilateMvMode::Auto, 0u },
                                      std::numeric_limits<std::uint32_t>::max()), 16u);
    CHECK_EQ(resolve_dilate_mv_radius({ DilateMvMode::Manual, 0u }, 2160u), 0u);
    CHECK_EQ(resolve_dilate_mv_radius({ DilateMvMode::Manual, 1u }, 2160u), 1u);
    CHECK_EQ(resolve_dilate_mv_radius({ DilateMvMode::Manual, 6u }, 1080u), 6u);
    CHECK_EQ(resolve_dilate_mv_radius({ DilateMvMode::Manual, 16u }, 720u), 16u);
    CHECK_EQ(resolve_dilate_mv_radius({ DilateMvMode::Manual, 17u }, 2160u), 0u);

    // ConstantsData 透传
    {
        const ConstantsInput in {};
        const ConstantsData cd = build_constants(in);
        CHECK(!cd.motion_vectors_dilated);
    }
    {
        ConstantsInput in {};
        in.motion_vectors_dilated = true;
        const ConstantsData cd = build_constants(in);
        CHECK(cd.motion_vectors_dilated);
    }
}

// 2026-12-29（§43 3a）：边界受限 2D 膨胀纯逻辑层测试。
void test_dilate_mv_boundary_3a_pure_logic()
{
    using ngx_dlssg::DilateBoundary3aStats;
    using ngx_dlssg::dilate_mv_boundary_3a_cpu;
    using ngx_dlssg::dilate_mv_legacy_cpu;
    using ngx_dlssg::dilate_raw_motion_srv_format;
    using ngx_dlssg::is_dilate_raw_motion_format;

    auto fbits = [](float v) noexcept -> std::uint32_t
    {
        std::uint32_t b = 0u;
        std::memcpy(&b, &v, sizeof(b));
        return b;
    };

    // 格式映射正负例（绝不允许把未知格式兜底成 24）
    CHECK_EQ(dilate_raw_motion_srv_format(23u), 24u);
    CHECK_EQ(dilate_raw_motion_srv_format(24u), 24u);
    CHECK_EQ(dilate_raw_motion_srv_format(11u), 11u);
    CHECK(is_dilate_raw_motion_format(23u));
    CHECK(is_dilate_raw_motion_format(24u));
    CHECK(is_dilate_raw_motion_format(11u));
    for (const std::uint32_t bad_fmt : { 0u, 27u, 28u, 41u, 45u, 10u })
    {
        CHECK_EQ(dilate_raw_motion_srv_format(bad_fmt), 0u);
        CHECK(!is_dilate_raw_motion_format(bad_fmt));
    }

    struct Buffers
    {
        std::uint32_t w = 0;
        std::uint32_t h = 0;
        std::vector<float> in_d;
        std::vector<float> in_mx;
        std::vector<float> in_my;
        std::vector<float> in_raw_b;
        std::vector<float> out_d;
        std::vector<float> out_mx;
        std::vector<float> out_my;

        Buffers(std::uint32_t width, std::uint32_t height, float bg_d = 0.1f)
            : w(width), h(height),
              in_d(static_cast<std::size_t>(width) * height, bg_d),
              in_mx(static_cast<std::size_t>(width) * height, 0.0f),
              in_my(static_cast<std::size_t>(width) * height, 0.0f),
              in_raw_b(static_cast<std::size_t>(width) * height, 0.0f),
              out_d(static_cast<std::size_t>(width) * height, 0.0f),
              out_mx(static_cast<std::size_t>(width) * height, 0.0f),
              out_my(static_cast<std::size_t>(width) * height, 0.0f)
        {
        }

        void set_fg(std::uint32_t x, std::uint32_t y, float d, float mx, float my,
                    float raw_b = 1.0f)
        {
            const std::size_t idx = static_cast<std::size_t>(y) * w + x;
            const std::size_t raw_idx = static_cast<std::size_t>(h - 1u - y) * w + x;
            in_d[idx] = d;
            in_mx[idx] = mx;
            in_my[idx] = my;
            in_raw_b[raw_idx] = raw_b;
        }

        DilateBoundary3aStats run(std::uint32_t r)
        {
            return dilate_mv_boundary_3a_cpu(in_d.data(), in_mx.data(), in_my.data(),
                                             in_raw_b.data(), w, h, r, out_d.data(),
                                             out_mx.data(), out_my.data());
        }
    };

    // 1. 240x240 内含 80x140 矩形（r=6）：旧算法与 3a 均覆盖外缘 2,784，前景内部 0 改写
    {
        Buffers b(240u, 240u, 0.1f);
        for (std::uint32_t y = 50u; y < 190u; ++y)
        {
            for (std::uint32_t x = 80u; x < 160u; ++x)
            {
                const bool edge = (x == 80u || x == 159u || y == 50u || y == 189u);
                const float d = edge ? 0.6f : 0.9f; // 内部故意放更大深度，验证不会被当来源扩散
                b.set_fg(x, y, d, edge ? 1.5f : -3.0f, edge ? -0.5f : 2.0f);
            }
        }
        const std::uint64_t legacy_mod =
            dilate_mv_legacy_cpu(b.in_d.data(), b.in_raw_b.data(), b.w, b.h, 6u);
        const DilateBoundary3aStats st = b.run(6u);
        CHECK_EQ(legacy_mod, 2784u);
        CHECK_EQ(st.fg_pixels, 80u * 140u);
        CHECK_EQ(st.fg_boundary_pixels, 2u * 80u + 2u * (140u - 2u));
        CHECK_EQ(st.bg_modified_pixels, 2784u);
        CHECK_EQ(st.fg_preserved_pixels, 80u * 140u);

        bool fg_untouched = true;
        bool paired_ok = true;
        for (std::uint32_t y = 0u; y < b.h; ++y)
        {
            for (std::uint32_t x = 0u; x < b.w; ++x)
            {
                const std::size_t idx = static_cast<std::size_t>(y) * b.w + x;
                const bool fg = (x >= 80u && x < 160u && y >= 50u && y < 190u);
                if (fg)
                {
                    if (fbits(b.out_d[idx]) != fbits(b.in_d[idx]) ||
                        fbits(b.out_mx[idx]) != fbits(b.in_mx[idx]) ||
                        fbits(b.out_my[idx]) != fbits(b.in_my[idx]))
                        fg_untouched = false;
                }
                else if (fbits(b.out_d[idx]) != fbits(b.in_d[idx]))
                {
                    // 所有外缘被改写的像素必须取自边界（d=0.6, mv=(1.5, -0.5)），而非内部（0.9）
                    if (fbits(b.out_d[idx]) != fbits(0.6f) ||
                        fbits(b.out_mx[idx]) != fbits(1.5f) ||
                        fbits(b.out_my[idx]) != fbits(-0.5f))
                        paired_ok = false;
                }
            }
        }
        CHECK(fg_untouched);
        CHECK(paired_ok);
    }

    // 2. 连续斜面（无高 B 与含局部高 B 两种）：0 像素误改
    {
        Buffers b(64u, 64u, 0.2f);
        for (std::uint32_t y = 0u; y < 64u; ++y)
        {
            for (std::uint32_t x = 0u; x < 64u; ++x)
            {
                const std::size_t idx = static_cast<std::size_t>(y) * 64u + x;
                b.in_d[idx] = 0.2f + 0.002f * static_cast<float>(x);
            }
        }
        const std::uint64_t legacy_mod =
            dilate_mv_legacy_cpu(b.in_d.data(), b.in_raw_b.data(), b.w, b.h, 6u);
        const DilateBoundary3aStats st_no_fg = b.run(6u);
        CHECK(legacy_mod > 0u);
        CHECK_EQ(st_no_fg.bg_modified_pixels, 0u);

        // 局部高 B 贴合斜面本身：不应突破 bg_step_p * dist * slope_margin
        for (std::uint32_t y = 28u; y < 36u; ++y)
        {
            for (std::uint32_t x = 28u; x < 36u; ++x)
            {
                const float d = 0.2f + 0.002f * static_cast<float>(x);
                b.set_fg(x, y, d, 1.0f, 0.0f);
            }
        }
        const DilateBoundary3aStats st_with_fg = b.run(6u);
        CHECK_EQ(st_with_fg.bg_modified_pixels, 0u);
    }

    // 3. 近处柱子遮挡（d_p > d_q）：近物 0 像素被远处角色覆盖
    {
        Buffers b(64u, 64u, 0.1f);
        for (std::uint32_t y = 20u; y < 44u; ++y)
            for (std::uint32_t x = 16u; x < 26u; ++x)
                b.in_d[static_cast<std::size_t>(y) * 64u + x] = 0.85f; // 近景非角色柱子
        for (std::uint32_t y = 20u; y < 44u; ++y)
            for (std::uint32_t x = 26u; x < 42u; ++x)
                b.set_fg(x, y, 0.55f, 2.0f, -1.0f); // 角色更远
        (void)b.run(6u);
        bool occluder_safe = true;
        for (std::uint32_t y = 20u; y < 44u; ++y)
        {
            for (std::uint32_t x = 16u; x < 26u; ++x)
            {
                const std::size_t idx = static_cast<std::size_t>(y) * 64u + x;
                if (fbits(b.out_d[idx]) != fbits(0.85f) ||
                    fbits(b.out_mx[idx]) != fbits(0.0f) ||
                    fbits(b.out_my[idx]) != fbits(0.0f))
                    occluder_safe = false;
            }
        }
        CHECK(occluder_safe);
    }

    // 4. 1px 细发丝与 3x3 小精灵：完整外缘覆盖无漏选
    {
        Buffers hair(48u, 48u, 0.1f);
        for (std::uint32_t y = 12u; y < 36u; ++y)
            hair.set_fg(24u, y, 0.7f, -1.0f, 0.5f);
        const DilateBoundary3aStats st_h = hair.run(3u);
        CHECK_EQ(st_h.fg_pixels, 24u);
        CHECK_EQ(st_h.fg_boundary_pixels, 24u);
        CHECK_EQ(st_h.bg_modified_pixels, 7u * 30u - 24u);

        Buffers sprite(48u, 48u, 0.1f);
        for (std::uint32_t y = 20u; y < 23u; ++y)
            for (std::uint32_t x = 20u; x < 23u; ++x)
                sprite.set_fg(x, y, 0.75f, 0.5f, -0.25f);
        const DilateBoundary3aStats st_s = sprite.run(3u);
        CHECK_EQ(st_s.fg_pixels, 9u);
        CHECK_EQ(st_s.fg_boundary_pixels, 8u);
        CHECK_EQ(st_s.bg_modified_pixels, 9u * 9u - 9u);
    }

    // 5. 四角贴边前景（验证越界不视为背景：2x2 角块最外角不应变成边界）
    {
        Buffers b(32u, 32u, 0.1f);
        auto place_corner = [&](std::uint32_t x0, std::uint32_t y0,
                                std::uint32_t outer_x, std::uint32_t outer_y)
        {
            for (std::uint32_t dy = 0u; dy < 2u; ++dy)
            {
                for (std::uint32_t dx = 0u; dx < 2u; ++dx)
                {
                    const std::uint32_t x = x0 + dx;
                    const std::uint32_t y = y0 + dy;
                    const bool is_outer = (x == outer_x && y == outer_y);
                    b.set_fg(x, y, is_outer ? 0.95f : 0.6f,
                             is_outer ? 4.0f : 1.0f, 0.0f);
                }
            }
        };
        place_corner(0u, 0u, 0u, 0u);
        place_corner(30u, 0u, 31u, 0u);
        place_corner(0u, 30u, 0u, 31u);
        place_corner(30u, 30u, 31u, 31u);
        const DilateBoundary3aStats st = b.run(3u);
        CHECK_EQ(st.fg_pixels, 16u);
        CHECK_EQ(st.fg_boundary_pixels, 12u); // 四个最外角必须不是边界
        bool no_outer_leak = true;
        for (std::size_t i = 0; i < b.out_d.size(); ++i)
        {
            const bool is_fg_px = (b.in_d[i] > 0.5f);
            if (!is_fg_px && fbits(b.out_d[i]) == fbits(0.95f))
                no_outer_leak = false;
        }
        CHECK(no_outer_leak);
    }

    // 6. 奇数尺寸 137x103、并列深度确定性、NaN/+Inf/-Inf 深度与 Y 翻转不对称
    {
        Buffers b(137u, 103u, 0.1f);
        // 顶部前景（两像素同深度 0.7，不同 MV，验证行优先先出现者胜出）
        b.set_fg(20u, 5u, 0.7f, 1.0f, 0.25f);
        b.set_fg(22u, 5u, 0.7f, -2.0f, 0.75f);
        // 背景放入 NaN / +Inf / -Inf
        b.in_d[static_cast<std::size_t>(5u) * 137u + 21u] =
            std::numeric_limits<float>::quiet_NaN();
        b.in_d[static_cast<std::size_t>(6u) * 137u + 21u] =
            std::numeric_limits<float>::infinity();
        b.in_d[static_cast<std::size_t>(7u) * 137u + 21u] =
            -std::numeric_limits<float>::infinity();
        // 前景放入 NaN / +Inf / -Inf，不应被选中
        b.set_fg(21u, 4u, std::numeric_limits<float>::quiet_NaN(), 9.0f, 9.0f);
        b.set_fg(23u, 4u, std::numeric_limits<float>::infinity(), 8.0f, 8.0f);
        b.set_fg(24u, 4u, -std::numeric_limits<float>::infinity(), 7.0f, 7.0f);

        (void)b.run(4u);
        for (const std::uint32_t ty : { 5u, 6u, 7u })
        {
            const std::size_t idx = static_cast<std::size_t>(ty) * 137u + 21u;
            CHECK_EQ(fbits(b.out_d[idx]), fbits(0.7f));
            CHECK_EQ(fbits(b.out_mx[idx]), fbits(1.0f));
            CHECK_EQ(fbits(b.out_my[idx]), fbits(0.25f));
        }
        // Y 翻转不对称：底部镜像位置 (20, 97) 必须保持原始背景值未被改写
        const std::size_t mirror_idx = static_cast<std::size_t>(97u) * 137u + 20u;
        CHECK_EQ(fbits(b.out_d[mirror_idx]), fbits(0.1f));
        CHECK_EQ(fbits(b.out_mx[mirror_idx]), fbits(0.0f));
    }
}

// 2026-12-29（§43 3b）：最近显示像素距离前景边界点 + 多层遮挡阻断纯逻辑层测试。
void test_dilate_mv_nearest_3b_pure_logic()
{
    using ngx_dlssg::compute_dilate_display_dist_weights;
    using ngx_dlssg::DilateBoundary3aStats;
    using ngx_dlssg::DilateDisplayDistWeights;
    using ngx_dlssg::dilate_mv_boundary_3a_cpu;
    using ngx_dlssg::dilate_mv_nearest_3b_cpu;
    using ngx_dlssg::dilate_sym_round_div;
    using ngx_dlssg::kDilateMaxDistWeightSq;

    auto fbits = [](float v) noexcept -> std::uint32_t
    {
        std::uint32_t b = 0u;
        std::memcpy(&b, &v, sizeof(b));
        return b;
    };

    // 1. 显示距离权重：零尺寸、等比、非等比、大素数防溢出钳位
    {
        const DilateDisplayDistWeights z0 = compute_dilate_display_dist_weights(0u, 1080u, 1920u, 1080u);
        CHECK_EQ(z0.wx2, 1u);
        CHECK_EQ(z0.wy2, 1u);
        const DilateDisplayDistWeights z1 = compute_dilate_display_dist_weights(1920u, 1080u, 0u, 1080u);
        CHECK_EQ(z1.wx2, 1u);
        CHECK_EQ(z1.wy2, 1u);

        const DilateDisplayDistWeights eq4k = compute_dilate_display_dist_weights(3840u, 2160u, 3840u, 2160u);
        CHECK_EQ(eq4k.wx2, 1u);
        CHECK_EQ(eq4k.wy2, 1u);
        const DilateDisplayDistWeights eq2x = compute_dilate_display_dist_weights(1920u, 1080u, 3840u, 2160u);
        CHECK_EQ(eq2x.wx2, 1u);
        CHECK_EQ(eq2x.wy2, 1u);
        const DilateDisplayDistWeights eq_dn = compute_dilate_display_dist_weights(1920u, 1080u, 1280u, 720u);
        CHECK_EQ(eq_dn.wx2, 1u);
        CHECK_EQ(eq_dn.wy2, 1u);

        const DilateDisplayDistWeights aniso = compute_dilate_display_dist_weights(1920u, 1080u, 2560u, 1080u);
        CHECK_EQ(aniso.wx2, 16u);
        CHECK_EQ(aniso.wy2, 9u);

        // 大互质尺寸：必须被钳位到 [1, 2048^2]，保证 r<=16 时 dist2 不溢出 uint32
        const DilateDisplayDistWeights prime = compute_dilate_display_dist_weights(1999u, 997u, 2557u, 1277u);
        CHECK(prime.wx2 >= 1u && prime.wx2 <= kDilateMaxDistWeightSq);
        CHECK(prime.wy2 >= 1u && prime.wy2 <= kDilateMaxDistWeightSq);
        const std::uint64_t worst =
            static_cast<std::uint64_t>(256u) * prime.wx2 +
            static_cast<std::uint64_t>(256u) * prime.wy2;
        CHECK(worst <= 0xFFFFFFFFull);
    }

    // 2. dilate_sym_round_div：steps<=0 防御、奇对称、严格界内
    {
        CHECK_EQ(dilate_sym_round_div(1, 3, 0), 0);
        CHECK_EQ(dilate_sym_round_div(1, -3, -2), 0);
        for (int steps = 2; steps <= 16; ++steps)
        {
            for (int d = -steps; d <= steps; ++d)
            {
                const int ad = d >= 0 ? d : -d;
                for (int k = 1; k < steps; ++k)
                {
                    const int vp = dilate_sym_round_div(k, d, steps);
                    const int vn = dilate_sym_round_div(k, -d, steps);
                    CHECK_EQ(vp, -vn);
                    const int av = vp >= 0 ? vp : -vp;
                    CHECK(av <= ad);
                    if (ad == steps)
                        CHECK(av >= 1 && av <= steps - 1);
                }
            }
        }
    }

    struct Buffers
    {
        std::uint32_t w = 0;
        std::uint32_t h = 0;
        std::vector<float> in_d;
        std::vector<float> in_mx;
        std::vector<float> in_my;
        std::vector<float> in_raw_b;
        std::vector<float> out_d;
        std::vector<float> out_mx;
        std::vector<float> out_my;

        Buffers(std::uint32_t width, std::uint32_t height, float bg_d = 0.1f)
            : w(width), h(height),
              in_d(static_cast<std::size_t>(width) * height, bg_d),
              in_mx(static_cast<std::size_t>(width) * height, 0.0f),
              in_my(static_cast<std::size_t>(width) * height, 0.0f),
              in_raw_b(static_cast<std::size_t>(width) * height, 0.0f),
              out_d(static_cast<std::size_t>(width) * height, 0.0f),
              out_mx(static_cast<std::size_t>(width) * height, 0.0f),
              out_my(static_cast<std::size_t>(width) * height, 0.0f)
        {
        }

        void set_px(std::uint32_t x, std::uint32_t y, float d, float mx, float my, float b = 0.0f)
        {
            const std::size_t idx = static_cast<std::size_t>(y) * w + x;
            const std::size_t raw_idx = static_cast<std::size_t>(h - 1u - y) * w + x;
            in_d[idx] = d;
            in_mx[idx] = mx;
            in_my[idx] = my;
            in_raw_b[raw_idx] = b;
        }

        void set_fg(std::uint32_t x, std::uint32_t y, float d, float mx, float my)
        {
            set_px(x, y, d, mx, my, 1.0f);
        }

        DilateBoundary3aStats run_3a(std::uint32_t r)
        {
            return dilate_mv_boundary_3a_cpu(in_d.data(), in_mx.data(), in_my.data(),
                                             in_raw_b.data(), w, h, r, out_d.data(),
                                             out_mx.data(), out_my.data());
        }

        DilateBoundary3aStats run_3b(std::uint32_t r, std::uint32_t wx2 = 1u, std::uint32_t wy2 = 1u,
                                     float static_rel_jump = ngx_dlssg::kDilate3bDefaultStaticRelJump)
        {
            return dilate_mv_nearest_3b_cpu(in_d.data(), in_mx.data(), in_my.data(),
                                            in_raw_b.data(), w, h, r, out_d.data(),
                                            out_mx.data(), out_my.data(),
                                            ngx_dlssg::kDilate3aDefaultMinRelJump,
                                            ngx_dlssg::kDilate3aDefaultSlopeMargin,
                                            wx2, wy2, static_rel_jump);
        }
    };

    // 3. 最近距离优先（vs 3a 选远处高 Z）
    {
        Buffers b(32u, 32u, 0.1f);
        b.set_fg(17u, 16u, 0.5f, 1.0f, 0.0f);  // 距 (16,16) dist=1
        b.set_fg(20u, 16u, 0.9f, -4.0f, 2.0f); // 距 (16,16) dist=4，Z 更高
        const std::size_t idx = 16u * 32u + 16u;
        (void)b.run_3a(6u);
        CHECK_EQ(fbits(b.out_d[idx]), fbits(0.9f));
        (void)b.run_3b(6u);
        CHECK_EQ(fbits(b.out_d[idx]), fbits(0.5f));
        CHECK_EQ(fbits(b.out_mx[idx]), fbits(1.0f));
        CHECK_EQ(fbits(b.out_my[idx]), fbits(0.0f));
    }

    // 4. 毕达哥拉斯等距 (3, 4) vs (5, 0)：精确 dist2=25，按最大反向 Z 破平局
    {
        Buffers b(32u, 32u, 0.1f);
        b.set_fg(19u, 20u, 0.6f, 2.0f, 1.0f);  // (+3, +4) dist2=25
        b.set_fg(21u, 16u, 0.85f, -3.0f, 0.5f); // (+5, 0) dist2=25，Z 更高
        (void)b.run_3b(6u);
        const std::size_t idx = 16u * 32u + 16u;
        CHECK_EQ(fbits(b.out_d[idx]), fbits(0.85f));
        CHECK_EQ(fbits(b.out_mx[idx]), fbits(-3.0f));
        CHECK_EQ(fbits(b.out_my[idx]), fbits(0.5f));
    }

    // 5. 同距同深行优先破平局：(0, -2) 早于 (-2, 0) / (+2, 0) / (0, +2)
    {
        Buffers b(32u, 32u, 0.1f);
        b.set_fg(16u, 14u, 0.7f, 1.0f, 0.0f); // dy=-2 最先扫到
        b.set_fg(14u, 16u, 0.7f, 2.0f, 0.0f);
        b.set_fg(18u, 16u, 0.7f, 3.0f, 0.0f);
        b.set_fg(16u, 18u, 0.7f, 4.0f, 0.0f);
        (void)b.run_3b(4u);
        const std::size_t idx = 16u * 32u + 16u;
        CHECK_EQ(fbits(b.out_d[idx]), fbits(0.7f));
        CHECK_EQ(fbits(b.out_mx[idx]), fbits(1.0f));
    }

    // 6. 多层近柱遮挡阻断（vs 3a 穿透借用后方角色 MV；3b-rev2 柱外侧采用柱自身 MV，不穿透）
    {
        Buffers b(32u, 32u, 0.1f);
        b.set_px(18u, 16u, 0.9f, -0.25f, 0.5f, 0.0f); // 静物近柱（给非零 MV 以便正面验证）
        b.set_fg(20u, 16u, 0.6f, 5.0f, -1.0f);        // 柱后角色
        const std::size_t idx = 16u * 32u + 16u;
        (void)b.run_3a(6u);
        CHECK_EQ(fbits(b.out_d[idx]), fbits(0.6f));
        (void)b.run_3b(6u);
        CHECK_EQ(fbits(b.out_d[idx]), fbits(0.9f));
        CHECK_EQ(fbits(b.out_mx[idx]), fbits(-0.25f));
        CHECK_EQ(fbits(b.out_my[idx]), fbits(0.5f));
    }

    // 7. 同表面 1% 深度抖动不误拒；NaN 中间像素不误拒；Y 翻转不对称；权重异常归一化
    {
        // 背景设为 0.55f 使同表面静态像素 0.605f 相对差 (9.1% < 15%) 不构成静态断崖，
        // 单独验证 0.605f-0.6f 的 0.8% 抖动不触发遮挡误拒。
        Buffers b(32u, 32u, 0.55f);
        b.set_px(18u, 16u, 0.605f, 0.0f, 0.0f, 0.0f);
        b.set_fg(20u, 16u, 0.6f, 2.5f, -0.5f);
        const std::size_t idx = 16u * 32u + 16u;
        (void)b.run_3b(6u);
        CHECK_EQ(fbits(b.out_d[idx]), fbits(0.6f));
        CHECK_EQ(fbits(b.out_mx[idx]), fbits(2.5f));

        Buffers bn(32u, 32u, 0.1f);
        bn.set_px(18u, 16u, std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f, 0.0f);
        bn.set_fg(20u, 16u, 0.6f, 3.0f, 1.0f);
        (void)bn.run_3b(6u);
        CHECK_EQ(fbits(bn.out_d[idx]), fbits(0.6f));
        CHECK_EQ(fbits(bn.out_mx[idx]), fbits(3.0f));

        // Y 翻转不对称：顶部 (16, 4) 邻近前景，底部镜像 (16, 27) 保持背景
        Buffers by(32u, 32u, 0.1f);
        by.set_fg(17u, 4u, 0.7f, 1.25f, 0.0f);
        (void)by.run_3b(4u, 0u, 999999999u); // 同时覆盖 0->1 与超上限钳位归一化
        CHECK_EQ(fbits(by.out_d[4u * 32u + 16u]), fbits(0.7f));
        CHECK_EQ(fbits(by.out_d[27u * 32u + 16u]), fbits(0.1f));
    }

    // 8. 2026-12-29（§43 3b-rev2）：静态拱形/梁体对天空轮廓保护（含 1px 紧贴外环与双梁 1px 窄缝）
    {
        Buffers b(40u, 24u, 0.001f);
        for (std::uint32_t x = 10u; x < 30u; ++x)
        {
            b.set_px(x, 8u, 0.15f, -1.0f, 0.25f, 0.0f);  // 上梁
            b.set_px(x, 10u, 0.15f, 1.0f, -0.25f, 0.0f); // 下梁，中间 y=9 为 1px 天空窄缝
        }
        const DilateBoundary3aStats st_a = b.run_3a(6u);
        CHECK_EQ(st_a.bg_modified_pixels, 0ull);
        const DilateBoundary3aStats st_b = b.run_3b(6u);
        CHECK(st_b.bg_modified_pixels > 0ull);
        // 1px 紧贴外环（y=7）与双梁 1px 窄缝（y=9）不得被 bg_step_p 毒化，全部受保护
        for (std::uint32_t x = 10u; x < 30u; ++x)
        {
            const std::size_t top1 = 7u * 40u + x;
            const std::size_t gap = 9u * 40u + x;
            const std::size_t bot1 = 11u * 40u + x;
            CHECK_EQ(fbits(b.out_d[top1]), fbits(0.15f));
            CHECK_EQ(fbits(b.out_mx[top1]), fbits(-1.0f));
            CHECK_EQ(fbits(b.out_d[gap]), fbits(0.15f));
            CHECK_EQ(fbits(b.out_d[bot1]), fbits(0.15f));
            CHECK_EQ(fbits(b.out_mx[bot1]), fbits(1.0f));
            // 梁体内部原样保留
            CHECK_EQ(fbits(b.out_d[8u * 40u + x]), fbits(0.15f));
            CHECK_EQ(fbits(b.out_mx[8u * 40u + x]), fbits(-1.0f));
            CHECK_EQ(fbits(b.out_d[10u * 40u + x]), fbits(0.15f));
            CHECK_EQ(fbits(b.out_mx[10u * 40u + x]), fbits(1.0f));
        }
    }

    // 9. 静态 5% 细小台阶：0 误膨胀（4.76% < 15%）
    {
        Buffers b(32u, 32u, 0.20f);
        for (std::uint32_t y = 8u; y < 24u; ++y)
            for (std::uint32_t x = 12u; x < 20u; ++x)
                b.set_px(x, y, 0.21f, 2.0f, 0.0f, 0.0f);
        const DilateBoundary3aStats st = b.run_3b(6u);
        CHECK_EQ(st.bg_modified_pixels, 0ull);
    }

    // 10. 连续斜坡（含 >15%/px 陡坡顺坡侧）：0 误膨胀
    // 注：单侧抗断崖 bg_step_p 在视口最左列 x=0 缺少下坡邻域时无法测得陡坡梯度，故陡坡仅断言
    // 内区 x>=1 全部零误膨胀；缓坡全图（含 x=0）零误膨胀。
    {
        Buffers b_mild(48u, 16u, 0.2f);
        Buffers b_steep(48u, 16u, 0.2f);
        for (std::uint32_t y = 0u; y < 16u; ++y)
        {
            for (std::uint32_t x = 0u; x < 48u; ++x)
            {
                b_mild.in_d[y * 48u + x] = 0.2f + 0.004f * static_cast<float>(x);
                b_steep.in_d[y * 48u + x] = 0.1f + 0.05f * static_cast<float>(x);
            }
        }
        CHECK_EQ(b_mild.run_3b(6u).bg_modified_pixels, 0ull);
        (void)b_steep.run_3b(6u);
        std::uint64_t steep_interior_mod = 0ull;
        for (std::uint32_t y = 0u; y < 16u; ++y)
        {
            for (std::uint32_t x = 1u; x < 48u; ++x)
            {
                const std::size_t idx = y * 48u + x;
                if (fbits(b_steep.out_d[idx]) != fbits(b_steep.in_d[idx]))
                    ++steep_interior_mod;
            }
        }
        CHECK_EQ(steep_interior_mod, 0ull);
    }

    // 11. 动态前景 vs 静态阈值分层（0.02 vs 0.15）与 static_rel_jump 异常归一化/0.0f 语义
    {
        Buffers b_dyn(24u, 24u, 0.10f);
        b_dyn.set_fg(12u, 12u, 0.105f, 1.5f, 0.0f); // 4.76% > 2%
        CHECK(b_dyn.run_3b(3u).bg_modified_pixels > 0ull);

        Buffers b_sta(24u, 24u, 0.10f);
        b_sta.set_px(12u, 12u, 0.105f, 1.5f, 0.0f, 0.0f); // 4.76% < 15%
        CHECK_EQ(b_sta.run_3b(3u).bg_modified_pixels, 0ull);

        // NaN / +Inf / -Inf / 负值全部回退 0.15f，故 4.76% 静态台阶仍不膨胀
        const float bad_vals[] = {
            std::numeric_limits<float>::quiet_NaN(),
            std::numeric_limits<float>::infinity(),
            -std::numeric_limits<float>::infinity(),
            -0.5f,
        };
        for (const float bv : bad_vals)
            CHECK_EQ(b_sta.run_3b(3u, 1u, 1u, bv).bg_modified_pixels, 0ull);

        // 0.0f 不禁用分支 B，而是将静态相对跳变阈值设为 0%，故 4.76% 静态台阶会膨胀
        CHECK(b_sta.run_3b(3u, 1u, 1u, 0.0f).bg_modified_pixels > 0ull);
    }
}

// 2026-12-29（§43 3c）：选点后相对显示像素速度各向同性自适应宽度纯逻辑单测。
void test_dilate_mv_vel_3c_pure_logic()
{
    using ngx_dlssg::compute_dilate_3c_axis_radius;
    using ngx_dlssg::compute_dilate_display_dist_weights;
    using ngx_dlssg::DilateBoundary3aStats;
    using ngx_dlssg::DilateDisplayDistWeights;
    using ngx_dlssg::dilate_mv_boundary_3a_cpu;
    using ngx_dlssg::dilate_mv_nearest_3b_cpu;
    using ngx_dlssg::dilate_mv_vel_3c_cpu;
    using ngx_dlssg::kDilate3aDefaultMinRelJump;
    using ngx_dlssg::kDilate3aDefaultSlopeMargin;
    using ngx_dlssg::kDilate3bDefaultStaticRelJump;
    using ngx_dlssg::kDilate3cDefaultVelDeadzonePx;
    using ngx_dlssg::kDilate3cDefaultVelHalfScale;

    auto fbits = [](float v) noexcept -> std::uint32_t
    {
        std::uint32_t b = 0u;
        std::memcpy(&b, &v, sizeof(b));
        return b;
    };

    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();

    // 1. 单轴显示宽度 -> 输入半径换算（整数快路径 + 回退路径 + 边界防溢出）
    {
        CHECK_EQ(compute_dilate_3c_axis_radius(4.0f, 0u, 3840u, 3840u), 0u);
        CHECK_EQ(compute_dilate_3c_axis_radius(4.0f, 6u, 0u, 3840u), 6u);
        CHECK_EQ(compute_dilate_3c_axis_radius(4.0f, 6u, 3840u, 0u), 6u);
        CHECK_EQ(compute_dilate_3c_axis_radius(qnan, 6u, 3840u, 3840u), 6u);
        CHECK_EQ(compute_dilate_3c_axis_radius(inf, 6u, 3840u, 3840u), 6u);
        CHECK_EQ(compute_dilate_3c_axis_radius(-inf, 6u, 3840u, 3840u), 6u);
        CHECK_EQ(compute_dilate_3c_axis_radius(1e20f, 6u, 3840u, 3840u), 6u);
        CHECK_EQ(compute_dilate_3c_axis_radius(4294967296.0f, 6u, 3840u, 3840u), 6u);
        CHECK_EQ(compute_dilate_3c_axis_radius(0.0f, 6u, 3840u, 3840u), 0u);
        CHECK_EQ(compute_dilate_3c_axis_radius(-0.0f, 6u, 3840u, 3840u), 0u);
        CHECK_EQ(compute_dilate_3c_axis_radius(-3.0f, 6u, 3840u, 3840u), 0u);
        CHECK_EQ(compute_dilate_3c_axis_radius(0.25f, 6u, 3840u, 3840u), 1u);
        CHECK_EQ(compute_dilate_3c_axis_radius(1.5f, 6u, 3840u, 3840u), 2u);

        // 4K -> 4K (r=6)
        CHECK_EQ(compute_dilate_3c_axis_radius(1.0f, 6u, 3840u, 3840u), 1u);
        CHECK_EQ(compute_dilate_3c_axis_radius(2.0f, 6u, 3840u, 3840u), 2u);
        CHECK_EQ(compute_dilate_3c_axis_radius(4.0f, 6u, 3840u, 3840u), 4u);
        CHECK_EQ(compute_dilate_3c_axis_radius(6.0f, 6u, 3840u, 3840u), 6u);
        CHECK_EQ(compute_dilate_3c_axis_radius(49.0f, 6u, 3840u, 3840u), 6u);

        // 1080p -> 4K (r=3)
        CHECK_EQ(compute_dilate_3c_axis_radius(1.0f, 3u, 1920u, 3840u), 1u);
        CHECK_EQ(compute_dilate_3c_axis_radius(2.0f, 3u, 1920u, 3840u), 1u);
        CHECK_EQ(compute_dilate_3c_axis_radius(4.0f, 3u, 1920u, 3840u), 2u);
        CHECK_EQ(compute_dilate_3c_axis_radius(6.0f, 3u, 1920u, 3840u), 3u);
        CHECK_EQ(compute_dilate_3c_axis_radius(1.0f, 3u, 1080u, 2160u), 1u);
        CHECK_EQ(compute_dilate_3c_axis_radius(2.0f, 3u, 1080u, 2160u), 1u);
        CHECK_EQ(compute_dilate_3c_axis_radius(4.0f, 3u, 1080u, 2160u), 2u);
        CHECK_EQ(compute_dilate_3c_axis_radius(6.0f, 3u, 1080u, 2160u), 3u);

        // 1440p -> 4K (r=4): v=6 -> width=3 -> 2（验证整数快路径无 +1 ULP 浮点误抬升）
        CHECK_EQ(compute_dilate_3c_axis_radius(3.0f, 4u, 2560u, 3840u), 2u);
        CHECK_EQ(compute_dilate_3c_axis_radius(3.0f, 4u, 1440u, 2160u), 2u);
        CHECK_EQ(compute_dilate_3c_axis_radius(6.0f, 4u, 2560u, 3840u), 4u);
        CHECK_EQ(compute_dilate_3c_axis_radius(6.0f, 4u, 1440u, 2160u), 4u);

        // 回退路径：大尺寸 > 65535 与 max_r > 16
        CHECK_EQ(compute_dilate_3c_axis_radius(3.0f, 6u, 70000u, 70000u), 3u);
        CHECK_EQ(compute_dilate_3c_axis_radius(10.0f, 6u, 70000u, 70000u), 6u);
        CHECK_EQ(compute_dilate_3c_axis_radius(3.0f, 20u, 1440u, 2160u), 2u);
        CHECK_EQ(compute_dilate_3c_axis_radius(30.0f, 20u, 1440u, 2160u), 20u);
        CHECK_EQ(compute_dilate_3c_axis_radius(1e12f, 0xFFFFFFFFu, 1920u, 3840u), 0xFFFFFFFFu);
    }

    struct Buffers3c
    {
        std::uint32_t w = 0;
        std::uint32_t h = 0;
        std::vector<float> in_d;
        std::vector<float> in_mx;
        std::vector<float> in_my;
        std::vector<float> in_raw_b;
        std::vector<float> out_d;
        std::vector<float> out_mx;
        std::vector<float> out_my;

        Buffers3c(std::uint32_t width, std::uint32_t height, float bg_d = 0.1f)
            : w(width), h(height),
              in_d(static_cast<std::size_t>(width) * height, bg_d),
              in_mx(static_cast<std::size_t>(width) * height, 0.0f),
              in_my(static_cast<std::size_t>(width) * height, 0.0f),
              in_raw_b(static_cast<std::size_t>(width) * height, 0.0f),
              out_d(static_cast<std::size_t>(width) * height, 0.0f),
              out_mx(static_cast<std::size_t>(width) * height, 0.0f),
              out_my(static_cast<std::size_t>(width) * height, 0.0f)
        {
        }

        void set_px(std::uint32_t x, std::uint32_t y, float d, float mx, float my, float b = 0.0f)
        {
            const std::size_t idx = static_cast<std::size_t>(y) * w + x;
            const std::size_t raw_idx = static_cast<std::size_t>(h - 1u - y) * w + x;
            in_d[idx] = d;
            in_mx[idx] = mx;
            in_my[idx] = my;
            in_raw_b[raw_idx] = b;
        }

        void set_fg(std::uint32_t x, std::uint32_t y, float d, float mx, float my)
        {
            set_px(x, y, d, mx, my, 1.0f);
        }

        DilateBoundary3aStats run_3c(std::uint32_t r,
                                     float mv_to_disp_x,
                                     float mv_to_disp_y,
                                     std::uint32_t dw,
                                     std::uint32_t dh,
                                     std::uint32_t wx2 = 1u,
                                     std::uint32_t wy2 = 1u,
                                     float deadzone = kDilate3cDefaultVelDeadzonePx,
                                     float half_scale = kDilate3cDefaultVelHalfScale)
        {
            return dilate_mv_vel_3c_cpu(in_d.data(), in_mx.data(), in_my.data(),
                                        in_raw_b.data(), w, h, r,
                                        out_d.data(), out_mx.data(), out_my.data(),
                                        kDilate3aDefaultMinRelJump, kDilate3aDefaultSlopeMargin,
                                        wx2, wy2, kDilate3bDefaultStaticRelJump,
                                        mv_to_disp_x, mv_to_disp_y, dw, dh,
                                        deadzone, half_scale);
        }
    };

    // 2. 交接书 §4 速度曲线全表（4K->4K r=6，单个前景像素）
    {
        struct CurveCase
        {
            float vx;
            std::uint32_t want_r;
        };
        const CurveCase cases[] = {
            { 0.0f, 0u },
            { 1.99f, 0u },
            { 2.0f, 1u },
            { 4.0f, 2u },
            { 8.0f, 4u },
            { 12.0f, 6u },
            { 97.9f, 6u },
        };
        for (const CurveCase &c : cases)
        {
            Buffers3c b(32u, 32u, 0.1f);
            b.set_fg(16u, 16u, 0.6f, c.vx, 0.0f);
            const DilateBoundary3aStats st = b.run_3c(6u, 1.0f, 1.0f, 32u, 32u);
            const std::uint64_t side = 2ull * c.want_r + 1ull;
            const std::uint64_t want_mod = (c.want_r == 0u) ? 0ull : (side * side - 1ull);
            CHECK_EQ(st.bg_modified_pixels, want_mod);
        }
    }

    // 3. 同向同速平移（100 px/帧 -> 相对速度 0 -> 零膨胀）
    {
        Buffers3c b(32u, 32u, 0.1f);
        for (std::size_t i = 0; i < b.in_mx.size(); ++i)
            b.in_mx[i] = 100.0f;
        for (std::uint32_t y = 12u; y < 20u; ++y)
            for (std::uint32_t x = 12u; x < 20u; ++x)
                b.set_fg(x, y, 0.7f, 100.0f, 0.0f);
        const DilateBoundary3aStats st = b.run_3c(6u, 1.0f, 1.0f, 32u, 32u);
        CHECK_EQ(st.bg_modified_pixels, 0ull);
    }

    // 4. 非等比 1920x1080 -> 2560x1080 (wx2=16, wy2=9)：v=8 -> width_disp=4 -> rx=3, ry=4
    {
        const DilateDisplayDistWeights wts =
            compute_dilate_display_dist_weights(1920u, 1080u, 2560u, 1080u);
        CHECK(wts.wx2 == 16u && wts.wy2 == 9u);
        // 用 48x48 纹理搭配 display=(64, 48)，保持 48/64 = 1920/2560 = 3/4, 48/48 = 1/1。
        Buffers3c b(48u, 48u, 0.1f);
        b.set_fg(24u, 24u, 0.6f, 8.0f, 0.0f);
        const DilateBoundary3aStats st = b.run_3c(6u, 1.0f, 1.0f, 64u, 48u, wts.wx2, wts.wy2);
        // 矩形 (2*rx+1)*(2*ry+1)-1 = 7*9 - 1 = 62
        CHECK_EQ(st.bg_modified_pixels, 62ull);
        CHECK_EQ(fbits(b.out_d[24u * 48u + 27u]), fbits(0.6f));  // dx=3 == rx
        CHECK_EQ(fbits(b.out_d[24u * 48u + 28u]), fbits(0.1f));  // dx=4 > rx
        CHECK_EQ(fbits(b.out_d[28u * 48u + 24u]), fbits(0.6f));  // dy=4 == ry
        CHECK_EQ(fbits(b.out_d[29u * 48u + 24u]), fbits(0.1f));  // dy=5 > ry
    }

    // 5. 负 mvec_scale 符号无关性
    {
        Buffers3c bp(32u, 32u, 0.1f);
        Buffers3c bn(32u, 32u, 0.1f);
        bp.set_fg(16u, 16u, 0.6f, 0.25f, -0.125f);
        bn.set_fg(16u, 16u, 0.6f, 0.25f, -0.125f);
        const DilateBoundary3aStats sp = bp.run_3c(6u, 32.0f, 32.0f, 32u, 32u);
        const DilateBoundary3aStats sn = bn.run_3c(6u, -32.0f, -32.0f, 32u, 32u);
        CHECK_EQ(sp.bg_modified_pixels, sn.bg_modified_pixels);
        CHECK(sp.bg_modified_pixels > 0ull);
        for (std::size_t i = 0; i < bp.out_d.size(); ++i)
            CHECK_EQ(fbits(bp.out_d[i]), fbits(bn.out_d[i]));
    }

    // 6. Fail-open：mvec_scale==0 / NaN 与 NaN MV 均回退至 3b-rev2 满半径
    {
        Buffers3c b(32u, 32u, 0.1f);
        b.set_fg(16u, 16u, 0.6f, 0.0f, 0.0f); // v=0，若未 fail-open 则改写 0
        std::vector<float> ref_d(32u * 32u), ref_mx(32u * 32u), ref_my(32u * 32u);
        const DilateBoundary3aStats st_ref = dilate_mv_nearest_3b_cpu(
            b.in_d.data(), b.in_mx.data(), b.in_my.data(), b.in_raw_b.data(),
            32u, 32u, 6u, ref_d.data(), ref_mx.data(), ref_my.data());
        CHECK(st_ref.bg_modified_pixels == 168ull);

        CHECK_EQ(b.run_3c(6u, 0.0f, 1.0f, 32u, 32u).bg_modified_pixels, st_ref.bg_modified_pixels);
        CHECK_EQ(b.run_3c(6u, 1.0f, 0.0f, 32u, 32u).bg_modified_pixels, st_ref.bg_modified_pixels);
        CHECK_EQ(b.run_3c(6u, qnan, 1.0f, 32u, 32u).bg_modified_pixels, st_ref.bg_modified_pixels);
        CHECK_EQ(b.run_3c(6u, 1.0f, inf, 32u, 32u).bg_modified_pixels, st_ref.bg_modified_pixels);

        Buffers3c b_nan_mv(32u, 32u, 0.1f);
        b_nan_mv.set_fg(16u, 16u, 0.6f, qnan, 0.0f);
        CHECK_EQ(b_nan_mv.run_3c(6u, 1.0f, 1.0f, 32u, 32u).bg_modified_pixels,
                 st_ref.bg_modified_pixels);
    }

    // 7. 异常 deadzone / half_scale 归一化，以及 deadzone == 0.0f 保留最小 1 显示像素
    {
        Buffers3c b(32u, 32u, 0.1f);
        b.set_fg(16u, 16u, 0.6f, 0.0f, 0.0f);
        // deadzone == 0.0f：关闭死区，v=0 仍保留最小 1 显示像素 (3x3 - 1 = 8)
        CHECK_EQ(b.run_3c(6u, 1.0f, 1.0f, 32u, 32u, 1u, 1u, 0.0f, 0.5f).bg_modified_pixels, 8ull);
        // 负/非有限 deadzone 回退 2.0f -> v=0 仍为 0 膨胀
        CHECK_EQ(b.run_3c(6u, 1.0f, 1.0f, 32u, 32u, 1u, 1u, -1.0f, 0.5f).bg_modified_pixels, 0ull);
        CHECK_EQ(b.run_3c(6u, 1.0f, 1.0f, 32u, 32u, 1u, 1u, qnan, 0.5f).bg_modified_pixels, 0ull);
        // 0/负/非有限 half_scale 回退 0.5f -> v=4 -> r=2 -> 5x5-1 = 24
        b.set_fg(16u, 16u, 0.6f, 4.0f, 0.0f);
        CHECK_EQ(b.run_3c(6u, 1.0f, 1.0f, 32u, 32u, 1u, 1u, 2.0f, 0.0f).bg_modified_pixels, 24ull);
        CHECK_EQ(b.run_3c(6u, 1.0f, 1.0f, 32u, 32u, 1u, 1u, 2.0f, -0.5f).bg_modified_pixels, 24ull);
        CHECK_EQ(b.run_3c(6u, 1.0f, 1.0f, 32u, 32u, 1u, 1u, 2.0f, inf).bg_modified_pixels, 24ull);
    }

    // 8. 多层柱遮挡 0 穿透（即便高速 dv=16）与静态栏杆高速保护
    {
        Buffers3c b_occ(48u, 48u, 0.1f);
        for (std::uint32_t y = 10u; y < 38u; ++y)
            for (std::uint32_t x = 22u; x < 24u; ++x)
                b_occ.set_px(x, y, 0.92f, 0.0f, 0.0f, 0.0f);
        for (std::uint32_t y = 12u; y < 36u; ++y)
            for (std::uint32_t x = 25u; x < 36u; ++x)
                b_occ.set_fg(x, y, 0.62f, 16.0f, 0.0f);
        std::vector<float> ad(48u * 48u), amx(48u * 48u), amy(48u * 48u);
        (void)dilate_mv_boundary_3a_cpu(b_occ.in_d.data(), b_occ.in_mx.data(), b_occ.in_my.data(),
                                        b_occ.in_raw_b.data(), 48u, 48u, 6u,
                                        ad.data(), amx.data(), amy.data());
        (void)b_occ.run_3c(6u, 1.0f, 1.0f, 48u, 48u);
        std::uint64_t pen_3a = 0ull;
        std::uint64_t pen_3c = 0ull;
        for (std::uint32_t y = 14u; y < 34u; ++y)
        {
            for (std::uint32_t x = 19u; x < 22u; ++x)
            {
                const std::size_t idx = static_cast<std::size_t>(y) * 48u + x;
                if (fbits(ad[idx]) == fbits(0.62f))
                    ++pen_3a;
                if (fbits(b_occ.out_d[idx]) == fbits(0.62f))
                    ++pen_3c;
            }
        }
        CHECK(pen_3a > 0ull);
        CHECK_EQ(pen_3c, 0ull);

        Buffers3c b_rail(48u, 32u, 0.001f);
        for (std::uint32_t x = 12u; x < 36u; ++x)
            b_rail.set_px(x, 16u, 0.15f, 0.0f, 0.0f, 0.0f);
        CHECK_EQ(b_rail.run_3c(6u, 1.0f, 1.0f, 48u, 32u).bg_modified_pixels, 0ull);
        for (std::uint32_t x = 12u; x < 36u; ++x)
            b_rail.set_px(x, 16u, 0.15f, 12.0f, 0.0f, 0.0f);
        CHECK(b_rail.run_3c(6u, 1.0f, 1.0f, 48u, 32u).bg_modified_pixels > 0ull);
    }
}

// 2027-01-01（DLSS-G 3c 固定半径特化）：槽位索引与 LDS 跨度纯逻辑映射测试。
void test_dilate_3c_spec_slot_pure_logic()
{
    using ngx_dlssg::dilate_3c_spec_slot_index;
    using ngx_dlssg::dilate_3c_spec_span;
    using ngx_dlssg::kDilate3cSpecMaxRadius;

    CHECK_EQ(kDilate3cSpecMaxRadius, 8u);
    CHECK_EQ(dilate_3c_spec_slot_index(0u), 8u);
    CHECK_EQ(dilate_3c_spec_span(0u), 0u);

    for (std::uint32_t r = 1u; r <= 8u; ++r)
    {
        CHECK_EQ(dilate_3c_spec_slot_index(r), r - 1u);
        CHECK_EQ(dilate_3c_spec_span(r), 10u + 2u * r);
    }

    CHECK_EQ(dilate_3c_spec_slot_index(9u), 8u);
    CHECK_EQ(dilate_3c_spec_span(9u), 0u);
    CHECK_EQ(dilate_3c_spec_slot_index(16u), 8u);
    CHECK_EQ(dilate_3c_spec_span(16u), 0u);
    CHECK_EQ(dilate_3c_spec_slot_index(std::numeric_limits<std::uint32_t>::max()), 8u);
    CHECK_EQ(dilate_3c_spec_span(std::numeric_limits<std::uint32_t>::max()), 0u);
}

bool pcl_eq(const std::uint8_t *got, std::size_t got_n, const std::uint8_t *want,
            std::size_t want_n)
{
    if (got_n != want_n)
        return false;
    return want_n == 0 || std::memcmp(got, want, want_n) == 0;
}

void test_state_machine_3d()
{
    using namespace ngx_dlssg;

    CHECK_EQ(kSleepFailureThreshold, 3u);
    CHECK_EQ(static_cast<std::uint8_t>(Mode::Off), 0u);
    CHECK_EQ(static_cast<std::uint8_t>(Mode::On), 1u);
    CHECK_EQ(static_cast<std::uint8_t>(Mode::Dynamic), 2u);

    const std::uint8_t p012[] = {0, 1, 2};
    const std::uint8_t p34[] = {3, 4};

    FrameStateMachine sm {};
    CHECK(!sm.in_frame && !sm.token_acquired && !sm.present_pre_done && !sm.tags_set &&
          !sm.is_3d_frame && !sm.suspended && !sm.disabled && sm.sleep_fail_streak == 0u);

    // 3D 帧 submit。
    SubmitActions s = sm.on_upscale_submit(true, false);
    CHECK(s.accepted);
    CHECK(!s.duplicate);
    CHECK(!s.fatal);
    CHECK(s.acquire_token);
    CHECK(s.send_constants);
    CHECK(s.set_tags);
    CHECK(s.options_mode == Mode::On);
    CHECK_EQ(s.num_frames_to_generate, 1u);
    CHECK(pcl_eq(s.pcl_markers, s.pcl_count, p012, 3));
    CHECK(sm.in_frame && sm.token_acquired && !sm.present_pre_done && sm.tags_set &&
          sm.is_3d_frame);

    // 同帧双次 submit 去重。
    SubmitActions dup = sm.on_upscale_submit(true, false);
    CHECK(!dup.accepted);
    CHECK(dup.duplicate);
    CHECK(!dup.fatal);
    CHECK(!dup.acquire_token && !dup.send_constants && !dup.set_tags);
    CHECK_EQ(dup.pcl_count, 0u);

    // present_pre：仅补 3,4。
    PresentPreActions pre = sm.on_present_pre();
    CHECK(!pre.acquire_token && !pre.send_constants && !pre.reset && !pre.clear_tags);
    CHECK(pre.options_mode == Mode::Off);
    CHECK_EQ(pre.num_frames_to_generate, 0u);
    CHECK(pcl_eq(pre.pcl_markers, pre.pcl_count, p34, 2));
    CHECK(sm.present_pre_done);

    // present_pre 去重。
    PresentPreActions dup_pre = sm.on_present_pre();
    CHECK(!dup_pre.acquire_token && !dup_pre.send_constants && !dup_pre.reset);
    CHECK_EQ(dup_pre.pcl_count, 0u);

    // present_pre 之后再来的 submit 也不得重开帧。
    SubmitActions late = sm.on_upscale_submit(true, false);
    CHECK(!late.accepted && late.duplicate && !late.fatal);
    CHECK_EQ(late.pcl_count, 0u);

    // present_post：闭合全部帧标志。
    PresentPostActions post = sm.on_present_post(0);
    CHECK(post.emit_present_end && post.should_sleep && post.query_state);
    CHECK(!sm.in_frame && !sm.token_acquired && !sm.present_pre_done && !sm.tags_set &&
          !sm.is_3d_frame);

    // 已闭合帧重复 present_post 无动作。
    PresentPostActions dup_post = sm.on_present_post(0);
    CHECK(!dup_post.emit_present_end && !dup_post.should_sleep && !dup_post.query_state);
}

void test_state_machine_rollback_and_non3d()
{
    using namespace ngx_dlssg;

    const std::uint8_t p34[] = {3, 4};
    const std::uint8_t p01234[] = {0, 1, 2, 3, 4};

    // 3D token 获取失败：5 个帧标志全清；下一次 present_pre 按非 3D 路径完整发 0..4。
    {
        FrameStateMachine sm {};
        SubmitActions s = sm.on_upscale_submit(true, false);
        CHECK(s.accepted);
        sm.on_token_acquire_failed();
        CHECK(!sm.in_frame && !sm.token_acquired && !sm.present_pre_done && !sm.tags_set &&
              !sm.is_3d_frame);
        PresentPreActions pre = sm.on_present_pre();
        CHECK(pre.acquire_token && pre.send_constants && pre.reset && !pre.clear_tags);
        CHECK(pre.options_mode == Mode::Off);
        CHECK_EQ(pre.num_frames_to_generate, 1u);
        CHECK(pcl_eq(pre.pcl_markers, pre.pcl_count, p01234, 5));
        CHECK(sm.in_frame && sm.token_acquired && sm.present_pre_done && !sm.is_3d_frame &&
              !sm.tags_set);
    }

    // 非 3D 帧：present_pre 取 token / 发 constants / reset / 切 Off；去重；token 失败回滚后
    // present_post 不闭合未成立帧。
    {
        FrameStateMachine sm {};
        PresentPreActions pre = sm.on_present_pre();
        CHECK(pre.acquire_token && pre.send_constants && pre.reset && !pre.clear_tags);
        CHECK(pre.options_mode == Mode::Off);
        CHECK_EQ(pre.num_frames_to_generate, 1u);
        CHECK(pcl_eq(pre.pcl_markers, pre.pcl_count, p01234, 5));
        CHECK(sm.in_frame && sm.token_acquired && sm.present_pre_done && !sm.is_3d_frame &&
              !sm.tags_set);

        PresentPreActions dup = sm.on_present_pre();
        CHECK(!dup.acquire_token && dup.pcl_count == 0u);

        sm.on_token_acquire_failed();
        CHECK(!sm.in_frame && !sm.token_acquired && !sm.present_pre_done && !sm.tags_set &&
              !sm.is_3d_frame);
        PresentPostActions post = sm.on_present_post(0);
        CHECK(!post.emit_present_end && !post.should_sleep && !post.query_state);
    }

    // 非 3D 帧 present_pre→present_post 闭合后，下一帧 3D 恢复正常（防死锁回归）。
    {
        FrameStateMachine sm {};
        PresentPreActions pre = sm.on_present_pre();
        CHECK(pcl_eq(pre.pcl_markers, pre.pcl_count, p01234, 5));
        PresentPostActions post = sm.on_present_post(0);
        CHECK(post.emit_present_end && post.should_sleep && post.query_state);
        CHECK(!sm.in_frame && !sm.token_acquired && !sm.present_pre_done && !sm.tags_set &&
              !sm.is_3d_frame);

        SubmitActions s = sm.on_upscale_submit(true, false);
        CHECK(s.accepted && !s.duplicate && !s.fatal);
        PresentPreActions pre2 = sm.on_present_pre();
        CHECK(!pre2.acquire_token && !pre2.send_constants && !pre2.reset);
        CHECK(pcl_eq(pre2.pcl_markers, pre2.pcl_count, p34, 2));
        PresentPostActions post2 = sm.on_present_post(0);
        CHECK(post2.emit_present_end && post2.should_sleep && post2.query_state);
        CHECK(!sm.in_frame && !sm.present_pre_done);
    }

    // present_hr < 0：仍发 PresentEnd，但不 sleep（3D 与非 3D 各测一次）。
    {
        FrameStateMachine sm {};
        SubmitActions s = sm.on_upscale_submit(true, false);
        CHECK(s.accepted);
        PresentPreActions pre = sm.on_present_pre();
        CHECK_EQ(pre.pcl_count, 2u);
        PresentPostActions post = sm.on_present_post(-1);
        CHECK(post.emit_present_end);
        CHECK(!post.should_sleep);
        CHECK(post.query_state);
        CHECK(!sm.in_frame && !sm.present_pre_done);
    }
    {
        FrameStateMachine sm {};
        PresentPreActions pre = sm.on_present_pre();
        CHECK_EQ(pre.pcl_count, 5u);
        PresentPostActions post =
            sm.on_present_post(static_cast<std::int32_t>(0x80004005u));
        CHECK(post.emit_present_end);
        CHECK(!post.should_sleep);
        CHECK(post.query_state);
        CHECK(!sm.in_frame);
    }
}

void test_state_machine_latch_suspend_fatal()
{
    using namespace ngx_dlssg;

    // sleep 失败：成功清零 streak；连续 3 次失败置 disabled 并返回 true；此后拒绝一切帧动作。
    {
        FrameStateMachine sm {};
        CHECK(!sm.on_sleep_result(true));
        CHECK_EQ(sm.sleep_fail_streak, 0u);

        CHECK(!sm.on_sleep_result(false));
        CHECK_EQ(sm.sleep_fail_streak, 1u);
        CHECK(!sm.disabled);
        CHECK(!sm.on_sleep_result(false));
        CHECK_EQ(sm.sleep_fail_streak, 2u);
        CHECK(!sm.disabled);

        CHECK(!sm.on_sleep_result(true));
        CHECK_EQ(sm.sleep_fail_streak, 0u);
        CHECK(!sm.disabled);

        CHECK(!sm.on_sleep_result(false));
        CHECK(!sm.on_sleep_result(false));
        CHECK(sm.on_sleep_result(false));
        CHECK_EQ(sm.sleep_fail_streak, 3u);
        CHECK(sm.disabled);

        CHECK(!sm.on_upscale_submit(true, false).accepted);
        CHECK_EQ(sm.on_present_pre().pcl_count, 0u);
        CHECK(!sm.on_present_post(0).emit_present_end);
    }

    // suspend_pre：清本帧标志并向调用方请求 options Off + clear_tags（依 tags_set）。
    {
        FrameStateMachine sm {};
        SubmitActions s = sm.on_upscale_submit(true, false);
        CHECK(s.accepted);
        SuspendActions sa = sm.on_suspend_pre();
        CHECK(sa.send_options_off);
        CHECK_EQ(sa.num_frames_to_generate, 1u);
        CHECK(sa.clear_tags);
        CHECK(sm.suspended);
        CHECK(!sm.in_frame && !sm.token_acquired && !sm.present_pre_done && !sm.tags_set &&
              !sm.is_3d_frame);
        CHECK(!sm.on_upscale_submit(true, false).accepted);
        CHECK_EQ(sm.on_present_pre().pcl_count, 0u);
        CHECK(!sm.on_present_post(0).emit_present_end);

        // on_state_post(false) 粘滞保持 suspended。
        sm.on_state_post(false);
        CHECK(sm.suspended);
        sm.on_state_post(false);
        CHECK(sm.suspended);
        CHECK(!sm.on_upscale_submit(true, false).accepted);
        CHECK_EQ(sm.on_present_pre().pcl_count, 0u);

        // on_state_post(true) 清除 suspended，随后可恢复 3D 帧。
        sm.on_state_post(true);
        CHECK(!sm.suspended);
        SubmitActions s2 = sm.on_upscale_submit(true, false);
        CHECK(s2.accepted);
        PresentPreActions pre2 = sm.on_present_pre();
        CHECK_EQ(pre2.pcl_count, 2u);
    }

    // 非 3D 路径（tags_set=false）挂起时 clear_tags=false。
    {
        FrameStateMachine sm {};
        PresentPreActions pre = sm.on_present_pre();
        CHECK_EQ(pre.pcl_count, 5u);
        CHECK(!sm.tags_set);
        SuspendActions sa = sm.on_suspend_pre();
        CHECK(sa.send_options_off);
        CHECK_EQ(sa.num_frames_to_generate, 1u);
        CHECK(!sa.clear_tags);
    }

    // on_fatal_error：置 disabled、清帧标志、返回 true。
    {
        FrameStateMachine sm {};
        SubmitActions s = sm.on_upscale_submit(true, false);
        CHECK(s.accepted);
        CHECK(sm.on_fatal_error());
        CHECK(sm.disabled);
        CHECK(!sm.in_frame && !sm.token_acquired && !sm.present_pre_done && !sm.tags_set &&
              !sm.is_3d_frame);
        CHECK(!sm.on_upscale_submit(true, false).accepted);
        CHECK_EQ(sm.on_present_pre().pcl_count, 0u);
        CHECK(!sm.on_present_post(0).emit_present_end);
    }

    // pool_share_failed：立即 disabled + fatal=true，不取 token / 不重打标记。
    {
        FrameStateMachine sm {};
        SubmitActions s = sm.on_upscale_submit(true, true);
        CHECK(!s.accepted && !s.duplicate && s.fatal);
        CHECK(!s.acquire_token && !s.send_constants && !s.set_tags);
        CHECK_EQ(s.pcl_count, 0u);
        CHECK(sm.disabled);
        CHECK(!sm.in_frame && !sm.token_acquired && !sm.present_pre_done && !sm.tags_set &&
              !sm.is_3d_frame);
        CHECK(!sm.on_upscale_submit(true, false).accepted);
    }
    {
        FrameStateMachine sm {};
        SubmitActions s = sm.on_upscale_submit(false, true);
        CHECK(!s.accepted && s.fatal);
        CHECK(sm.disabled);
    }

    // pool_ready=false 且无 share_failed：accepted=false，不 duplicate/fatal，不锁存。
    {
        FrameStateMachine sm {};
        SubmitActions s = sm.on_upscale_submit(false, false);
        CHECK(!s.accepted && !s.duplicate && !s.fatal);
        CHECK(!s.acquire_token && !s.send_constants && !s.set_tags);
        CHECK_EQ(s.pcl_count, 0u);
        CHECK(!sm.disabled);
        CHECK(!sm.in_frame);
    }
}

// 2026-12-21（P5）：DlssgOptionsKey 值语义键逐成员比较（任一字段变化都不相等）。
void test_dlssg_options_key()
{
    using namespace ngx_dlssg;
    DlssgOptionsKey a {};
    a.valid = true;
    a.viewport_id = 0;
    a.mode = 1;
    a.num_frames_to_generate = 1;
    a.dynamic_target_fps = 0;
    a.num_back_buffers = 3;
    a.render_w = 1920;
    a.render_h = 1080;
    a.color_w = 3840;
    a.color_h = 2160;
    a.color_format = 24;
    a.hudless_fmt = 24;
    a.uialpha_fmt = 61;
    DlssgOptionsKey b = a;
    CHECK(a == b);
    CHECK(!(a != b));
    { auto c = a; c.valid = false; CHECK(a != c); }
    { auto c = a; c.viewport_id = 1; CHECK(a != c); }
    { auto c = a; c.mode = 0; CHECK(a != c); }
    { auto c = a; c.num_frames_to_generate = 3; CHECK(a != c); }
    { auto c = a; c.dynamic_target_fps = 120; CHECK(a != c); }
    { auto c = a; c.num_back_buffers = 2; CHECK(a != c); }
    { auto c = a; c.render_w = 1280; CHECK(a != c); }
    { auto c = a; c.render_h = 720; CHECK(a != c); }
    { auto c = a; c.color_w = 1920; CHECK(a != c); }
    { auto c = a; c.color_h = 1080; CHECK(a != c); }
    { auto c = a; c.color_format = 28; CHECK(a != c); }
    { auto c = a; c.hudless_fmt = 0; CHECK(a != c); }
    { auto c = a; c.uialpha_fmt = 0; CHECK(a != c); }
    { auto c = a; c.queue_parallelism_mode = 1u; CHECK(a != c); }
    DlssgOptionsKey d1 {};
    DlssgOptionsKey d2 {};
    CHECK(d1 == d2);
}

// 2026-12-27（精准 Render 线程 PCL/Reflex 边界）：primed 3D 路径、RT 绑定边界、Sleep 失败回退、
// opened_ok==false 回滚保留 primed。
void test_state_machine_primed_3d_and_fallbacks()
{
    using namespace ngx_dlssg;

    const std::uint8_t p012[] = {0, 1, 2};
    const std::uint8_t p12[] = {1, 2};
    const std::uint8_t p34[] = {3, 4};

    // 正常 primed 3D：Sleep ok → RT 绑定 {1,2} → submit pcl_count=0 → present_pre {3,4} → post。
    {
        FrameStateMachine sm {};
        CHECK(sm.on_next_frame_primed(true));
        CHECK(sm.primed && sm.sim_start_emitted && !sm.render_submit_started);
        CHECK(!sm.on_next_frame_primed(true)); // 重复预热被拒

        RenderSubmitActions rs = sm.on_render_submit_start();
        CHECK(rs.emit && pcl_eq(rs.pcl_markers, rs.pcl_count, p12, 2));
        CHECK(sm.render_submit_started);

        RenderSubmitActions rs2 = sm.on_render_submit_start();
        CHECK(!rs2.emit && rs2.pcl_count == 0u);

        SubmitActions s = sm.on_upscale_submit(true, false);
        CHECK(s.accepted && !s.acquire_token && s.send_constants && s.set_tags);
        CHECK(s.options_mode == Mode::On && s.num_frames_to_generate == 1u);
        CHECK_EQ(s.pcl_count, 0u);
        CHECK(!sm.primed && sm.in_frame && sm.is_3d_frame);

        PresentPreActions pre = sm.on_present_pre();
        CHECK(!pre.is_non_3d && !pre.acquire_token && pcl_eq(pre.pcl_markers, pre.pcl_count, p34, 2));

        PresentPostActions post = sm.on_present_post(0);
        CHECK(post.emit_present_end && post.should_sleep && post.query_state);
        CHECK(!sm.primed && !sm.sim_start_emitted && !sm.render_submit_started);
    }

    // primed 3D 无 RT 绑定：submit 直接补 {1,2}。
    {
        FrameStateMachine sm {};
        CHECK(sm.on_next_frame_primed(true));
        SubmitActions s = sm.on_upscale_submit(true, false);
        CHECK(s.accepted && !s.acquire_token && pcl_eq(s.pcl_markers, s.pcl_count, p12, 2));
        PresentPreActions pre = sm.on_present_pre();
        CHECK(!pre.is_non_3d && pcl_eq(pre.pcl_markers, pre.pcl_count, p34, 2));
    }

    // Sleep 失败（on_next_frame_primed(false)）：RT 绑定补 {0,1,2}，submit 不再发。
    {
        FrameStateMachine sm {};
        CHECK(sm.on_next_frame_primed(false));
        RenderSubmitActions rs = sm.on_render_submit_start();
        CHECK(rs.emit && pcl_eq(rs.pcl_markers, rs.pcl_count, p012, 3));
        CHECK(sm.sim_start_emitted && sm.render_submit_started);
        SubmitActions s = sm.on_upscale_submit(true, false);
        CHECK(s.accepted && !s.acquire_token && s.pcl_count == 0u);
    }

    // Sleep 失败且无 RT 绑定：submit 补 {0,1,2}。
    {
        FrameStateMachine sm {};
        CHECK(sm.on_next_frame_primed(false));
        SubmitActions s = sm.on_upscale_submit(true, false);
        CHECK(s.accepted && !s.acquire_token && pcl_eq(s.pcl_markers, s.pcl_count, p012, 3));
    }

    // opened_ok == false 回滚保留 primed 后，非 3D on_present_pre() 复用同一 token。
    {
        FrameStateMachine sm {};
        CHECK(sm.on_next_frame_primed(true));
        RenderSubmitActions rs = sm.on_render_submit_start();
        CHECK(rs.emit && pcl_eq(rs.pcl_markers, rs.pcl_count, p12, 2));

        const FrameStateMachine prev_sm = sm;
        SubmitActions s = sm.on_upscale_submit(true, false);
        CHECK(s.accepted && !s.acquire_token);
        sm = prev_sm; // 模拟 opened_ok == false 回滚
        CHECK(sm.primed && sm.sim_start_emitted && sm.render_submit_started && !sm.in_frame);

        PresentPreActions pre = sm.on_present_pre();
        CHECK(pre.is_non_3d && !pre.acquire_token && pcl_eq(pre.pcl_markers, pre.pcl_count, p34, 2));
        CHECK(!sm.primed && sm.in_frame && !sm.is_3d_frame && sm.present_pre_done);
    }

    // disabled / suspended / in_frame 均拒绝 on_next_frame_primed。
    {
        FrameStateMachine sm {};
        sm.suspended = true;
        CHECK(!sm.on_next_frame_primed(true));
        sm.suspended = false;
        sm.disabled = true;
        CHECK(!sm.on_next_frame_primed(true));
        sm.disabled = false;
        CHECK(sm.on_upscale_submit(true, false).accepted);
        CHECK(!sm.on_next_frame_primed(true));
    }
}

// 2026-12-27：primed 非 3D 路径及 suspend / fatal / token_acquire_failed 清理 primed 状态。
void test_state_machine_primed_non3d_and_clear()
{
    using namespace ngx_dlssg;

    const std::uint8_t p12[] = {1, 2};
    const std::uint8_t p34[] = {3, 4};
    const std::uint8_t p1234[] = {1, 2, 3, 4};
    const std::uint8_t p01234[] = {0, 1, 2, 3, 4};

    // 非 3D 无 RT（Sleep ok）→ {1,2,3,4}。
    {
        FrameStateMachine sm {};
        CHECK(sm.on_next_frame_primed(true));
        PresentPreActions pre = sm.on_present_pre();
        CHECK(pre.is_non_3d && !pre.acquire_token && pre.send_constants && pre.reset);
        CHECK(pre.options_mode == Mode::Off && pre.num_frames_to_generate == 1u);
        CHECK(pcl_eq(pre.pcl_markers, pre.pcl_count, p1234, 4));
        CHECK(!sm.primed);
    }

    // 非 3D 有 RT（Sleep ok）→ RT {1,2}，present_pre {3,4}。
    {
        FrameStateMachine sm {};
        CHECK(sm.on_next_frame_primed(true));
        RenderSubmitActions rs = sm.on_render_submit_start();
        CHECK(rs.emit && pcl_eq(rs.pcl_markers, rs.pcl_count, p12, 2));
        PresentPreActions pre = sm.on_present_pre();
        CHECK(pre.is_non_3d && !pre.acquire_token && pcl_eq(pre.pcl_markers, pre.pcl_count, p34, 2));
        CHECK(!sm.primed);
    }

    // 非 3D 无 RT（Sleep 失败）→ {0,1,2,3,4}。
    {
        FrameStateMachine sm {};
        CHECK(sm.on_next_frame_primed(false));
        PresentPreActions pre = sm.on_present_pre();
        CHECK(pre.is_non_3d && !pre.acquire_token && pcl_eq(pre.pcl_markers, pre.pcl_count, p01234, 5));
        CHECK(!sm.primed);
    }

    // suspend / fatal / token_acquire_failed 清空 primed 状态。
    {
        FrameStateMachine sm {};
        CHECK(sm.on_next_frame_primed(true));
        (void)sm.on_suspend_pre();
        CHECK(!sm.primed && !sm.sim_start_emitted && !sm.render_submit_started);
    }
    {
        FrameStateMachine sm {};
        CHECK(sm.on_next_frame_primed(true));
        CHECK(sm.on_fatal_error());
        CHECK(!sm.primed && !sm.sim_start_emitted && !sm.render_submit_started);
    }
    {
        FrameStateMachine sm {};
        CHECK(sm.on_next_frame_primed(true));
        sm.on_token_acquire_failed();
        CHECK(!sm.primed && !sm.sim_start_emitted && !sm.render_submit_started);
    }
}

// 2026-12-21（P4）：StateSampleGate 采样门控（健康 180 帧 1 次 / 失败 30 帧重试 / 恢复立即）。
void test_state_sample_gate()
{
    using namespace ngx_dlssg;
    StateSampleKey k {};
    k.was_3d = true;
    k.render_w = 1920;
    k.render_h = 1080;
    k.display_w = 3840;
    k.display_h = 2160;
    k.hudless_fmt = 24;
    k.effective_uialpha_fmt = 61;

    StateSampleGate gate {};
    CHECK(!gate.has_prev_key);
    int q = 0;
    for (int i = 0; i < 180; ++i)
        if (gate.begin(k))
            ++q;
    CHECK_EQ(q, 5); // tick 1..4 + tick 180
    CHECK(gate.has_prev_key);
    int q2 = 0;
    for (int i = 0; i < 180; ++i)
        if (gate.begin(k))
            ++q2;
    CHECK_EQ(q2, 1); // 180 帧窗口 1 次（tick 360）

    // 失败：last_failed=true → 每 30 帧重试；恢复 eOk 当帧返回 true。
    CHECK(!gate.on_result(false));
    int q3 = 0;
    for (int i = 0; i < 90; ++i)
        if (gate.begin(k))
            ++q3;
    CHECK_EQ(q3, 3); // 390/420/450
    CHECK(gate.on_result(true)); // recovered -> 当帧应立即记录
    CHECK(!gate.last_failed);
    CHECK(!gate.err_logged);

    // key 变化立即触发查询。
    StateSampleKey k2 = k;
    k2.effective_uialpha_fmt = 0;
    CHECK(gate.begin(k2));
    { auto c = k; c.effective_mode = 2; CHECK(gate.begin(c)); }
    { auto c = k; c.num_frames_to_generate = 3; CHECK(gate.begin(c)); }
    { auto c = k; c.dynamic_target_fps = 120; CHECK(gate.begin(c)); }

    // 生命周期重置：tick/has_prev_key/last_failed/err_logged 清零，下一帧立即采样。
    gate.reset();
    CHECK_EQ(gate.tick, 0u);
    CHECK(!gate.has_prev_key);
    CHECK(!gate.last_failed);
    CHECK(!gate.err_logged);
    CHECK(gate.begin(k));

    // 2026-12-27：poll_interval=30u 下每 30 帧查询一次，但 is_periodic() 仍仅在 tick<=4 或 180 倍数为真。
    gate.reset();
    int dyn_q = 0;
    int dyn_periodic = 0;
    for (int i = 0; i < 180; ++i)
    {
        if (gate.begin(k, 30u))
            ++dyn_q;
        if (gate.is_periodic())
            ++dyn_periodic;
    }
    CHECK_EQ(dyn_q, 10); // tick 1..4 + 30/60/90/120/150/180
    CHECK_EQ(dyn_periodic, 5); // tick 1..4 + 180

    // poll_interval=0u 安全回退到 180u（不触发除零）。
    gate.reset();
    int zero_q = 0;
    for (int i = 0; i < 180; ++i)
        if (gate.begin(k, 0u))
            ++zero_q;
    CHECK_EQ(zero_q, 5); // tick 1..4 + 180
}

// 2026-12-21（P5 复审）：UiAlphaFallbackLatch 锁存命中/指纹失配 + fallback_epoch 并发防回写判据。
void test_ui_alpha_fallback_latch()
{
    using namespace ngx_dlssg;
    DlssgOptionsKey k {};
    k.valid = true;
    k.mode = 1;
    k.num_frames_to_generate = 2;
    k.dynamic_target_fps = 0;
    k.num_back_buffers = 3;
    k.render_w = 1920;
    k.render_h = 1080;
    k.color_w = 3840;
    k.color_h = 2160;
    k.color_format = 24;
    k.hudless_fmt = 24;
    k.uialpha_fmt = 61;
    UiAlphaFallbackLatch latch {};
    CHECK(!uialpha_latch_matches(latch, k)); // active=false 不命中
    latch.active = true;
    latch.mode = k.mode;
    latch.num_frames_to_generate = k.num_frames_to_generate;
    latch.dynamic_target_fps = k.dynamic_target_fps;
    latch.render_w = k.render_w;
    latch.render_h = k.render_h;
    latch.color_w = k.color_w;
    latch.color_h = k.color_h;
    latch.sc_format = k.color_format;
    latch.hudless_fmt = k.hudless_fmt;
    latch.uialpha_fmt = k.uialpha_fmt;
    CHECK(uialpha_latch_matches(latch, k));
    { auto c = k; c.render_w = 1280; CHECK(!uialpha_latch_matches(latch, c)); }
    { auto c = k; c.mode = 3; CHECK(!uialpha_latch_matches(latch, c)); }
    { auto c = k; c.num_frames_to_generate = 3; CHECK(!uialpha_latch_matches(latch, c)); }
    { auto c = k; c.dynamic_target_fps = 120; CHECK(!uialpha_latch_matches(latch, c)); }
    { auto c = k; c.render_h = 720; CHECK(!uialpha_latch_matches(latch, c)); }
    { auto c = k; c.color_w = 1920; CHECK(!uialpha_latch_matches(latch, c)); }
    { auto c = k; c.color_h = 1080; CHECK(!uialpha_latch_matches(latch, c)); }
    { auto c = k; c.color_format = 28; CHECK(!uialpha_latch_matches(latch, c)); }
    { auto c = k; c.hudless_fmt = 0; CHECK(!uialpha_latch_matches(latch, c)); }
    { auto c = k; c.uialpha_fmt = 0; CHECK(!uialpha_latch_matches(latch, c)); }
    CHECK(dlssg_opts_epoch_still_valid(7u, 7u));
    CHECK(!dlssg_opts_epoch_still_valid(7u, 8u)); // 锁外调用期间并发失效 → 不提交
}

// 2026-12-21（SDR UIAlpha 方法 A）：格式判据、SRV 映射与影子 BlendState 决策全矩阵。
void test_sdr_uialpha_pure_logic()
{
    using namespace ngx_dlssg;

    // is_sdr_bb_uialpha_format
    const std::uint32_t sdr_yes[] = { 27u, 28u, 29u, 87u, 90u, 91u };
    for (std::uint32_t f : sdr_yes)
        CHECK(is_sdr_bb_uialpha_format(f));
    const std::uint32_t sdr_no[] = { 24u, 23u, 10u, 9u, 0u, 61u };
    for (std::uint32_t f : sdr_no)
        CHECK(!is_sdr_bb_uialpha_format(f));

    // sdr_bb_srv_format（显式对照 29->29 与 hudless_typed_format(29)==28 / ui_src_srv_format(29)==28）
    CHECK_EQ(sdr_bb_srv_format(27u), 28u);
    CHECK_EQ(sdr_bb_srv_format(28u), 28u);
    CHECK_EQ(sdr_bb_srv_format(29u), 29u);
    CHECK_EQ(hudless_typed_format(29u), 28u);
    CHECK_EQ(ui_src_srv_format(29u), 28u);
    CHECK(sdr_bb_srv_format(29u) != hudless_typed_format(29u));
    CHECK_EQ(sdr_bb_srv_format(90u), 87u);
    CHECK_EQ(sdr_bb_srv_format(87u), 87u);
    CHECK_EQ(sdr_bb_srv_format(91u), 91u);
    for (std::uint32_t f : sdr_no)
        CHECK_EQ(sdr_bb_srv_format(f), 0u);

    auto make_bd = [](std::uint32_t sb, std::uint32_t db, std::uint32_t sba, std::uint32_t dba,
                      std::uint32_t op = kBlendOpAdd, std::uint32_t opa = kBlendOpAdd,
                      std::uint32_t mask = 0xFu)
    {
        SdrBlendDesc d {};
        d.blend_enable = true;
        d.independent_blend = false;
        d.alpha_to_coverage = false;
        d.src_blend = sb;
        d.dest_blend = db;
        d.blend_op = op;
        d.src_blend_alpha = sba;
        d.dest_blend_alpha = dba;
        d.blend_op_alpha = opa;
        d.write_mask = mask;
        return d;
    };

    // 拒改写守卫：!blend_enable / independent_blend / alpha_to_coverage / write_mask==0
    {
        SdrBlendDesc out {};
        auto d = make_bd(kBlendSrcAlpha, kBlendInvSrcAlpha, kBlendSrcAlpha, kBlendInvSrcAlpha);
        d.blend_enable = false;
        CHECK(!decide_sdr_ui_shadow_blend(d, out));

        d = make_bd(kBlendSrcAlpha, kBlendInvSrcAlpha, kBlendSrcAlpha, kBlendInvSrcAlpha);
        d.independent_blend = true;
        CHECK(!decide_sdr_ui_shadow_blend(d, out));

        d = make_bd(kBlendSrcAlpha, kBlendInvSrcAlpha, kBlendSrcAlpha, kBlendInvSrcAlpha);
        d.alpha_to_coverage = true;
        CHECK(!decide_sdr_ui_shadow_blend(d, out));

        d = make_bd(kBlendSrcAlpha, kBlendInvSrcAlpha, kBlendSrcAlpha, kBlendInvSrcAlpha,
                    kBlendOpAdd, kBlendOpAdd, 0u);
        CHECK(!decide_sdr_ui_shadow_blend(d, out));
    }

    // RGB 安全硬守卫：sb 或 db ∈ {7 (DEST_ALPHA), 8 (INV_DEST_ALPHA), 11 (SRC_ALPHA_SAT)}
    const std::uint32_t forbidden[] = { kBlendDestAlpha, kBlendInvDestAlpha, kBlendSrcAlphaSat };
    for (std::uint32_t f : forbidden)
    {
        SdrBlendDesc out {};
        CHECK(!decide_sdr_ui_shadow_blend(make_bd(f, kBlendInvSrcAlpha, kBlendSrcAlpha, kBlendInvSrcAlpha), out));
        CHECK(!decide_sdr_ui_shadow_blend(make_bd(kBlendSrcAlpha, f, kBlendSrcAlpha, kBlendInvSrcAlpha), out));
    }

    // (5,6,5,6) -> true，仅改 Alpha 字段与 write_mask，RGB 原样保留
    {
        SdrBlendDesc in = make_bd(kBlendSrcAlpha, kBlendInvSrcAlpha, kBlendSrcAlpha, kBlendInvSrcAlpha);
        SdrBlendDesc out {};
        CHECK(decide_sdr_ui_shadow_blend(in, out));
        CHECK_EQ(out.src_blend, in.src_blend);
        CHECK_EQ(out.dest_blend, in.dest_blend);
        CHECK_EQ(out.blend_op, in.blend_op);
        CHECK(out.blend_enable == in.blend_enable);
        CHECK_EQ(out.src_blend_alpha, kBlendOne);
        CHECK_EQ(out.dest_blend_alpha, kBlendInvSrcAlpha);
        CHECK_EQ(out.blend_op_alpha, kBlendOpAdd);
        CHECK_EQ(out.write_mask, 0xFu);
    }

    // (5,2,5,2) -> true，仅改 Alpha 字段
    {
        SdrBlendDesc in = make_bd(kBlendSrcAlpha, kBlendOne, kBlendSrcAlpha, kBlendOne);
        SdrBlendDesc out {};
        CHECK(decide_sdr_ui_shadow_blend(in, out));
        CHECK_EQ(out.src_blend, kBlendSrcAlpha);
        CHECK_EQ(out.dest_blend, kBlendOne);
        CHECK_EQ(out.blend_op, kBlendOpAdd);
        CHECK_EQ(out.src_blend_alpha, kBlendOne);
        CHECK_EQ(out.dest_blend_alpha, kBlendInvSrcAlpha);
        CHECK_EQ(out.blend_op_alpha, kBlendOpAdd);
        CHECK_EQ(out.write_mask, 0xFu);
    }

    // (2,2,2,2) -> false（已是干净累加）
    {
        SdrBlendDesc out {};
        CHECK(!decide_sdr_ui_shadow_blend(make_bd(kBlendOne, kBlendOne, kBlendOne, kBlendOne), out));
    }

    // sba=ONE, dba=INV_SRC_ALPHA, opa=ADD, mask=0x7（缺 Alpha 写位）-> true 且补 0x8
    {
        SdrBlendDesc in = make_bd(kBlendSrcAlpha, kBlendInvSrcAlpha, kBlendOne, kBlendInvSrcAlpha,
                                  kBlendOpAdd, kBlendOpAdd, 0x7u);
        SdrBlendDesc out {};
        CHECK(decide_sdr_ui_shadow_blend(in, out));
        CHECK_EQ(out.write_mask, 0xFu);
        CHECK_EQ(out.src_blend_alpha, kBlendOne);
        CHECK_EQ(out.dest_blend_alpha, kBlendInvSrcAlpha);
        CHECK_EQ(out.blend_op_alpha, kBlendOpAdd);
    }

    // sb/db ∈ {9 (DEST_COLOR), 10 (INV_DEST_COLOR)} 允许（区别于误标 9/10）
    {
        SdrBlendDesc out {};
        CHECK(decide_sdr_ui_shadow_blend(make_bd(9u, 10u, kBlendSrcAlpha, kBlendInvSrcAlpha), out));
        CHECK_EQ(out.src_blend, 9u);
        CHECK_EQ(out.dest_blend, 10u);
        CHECK_EQ(out.src_blend_alpha, kBlendOne);
        CHECK_EQ(out.dest_blend_alpha, kBlendInvSrcAlpha);
    }
}

void test_temporal_reset_tracker()
{
    using ngx_dlssg::TemporalResetDecision;
    using ngx_dlssg::TemporalResetKey;
    using ngx_dlssg::TemporalResetReason;
    using ngx_dlssg::TemporalResetTracker;
    using ngx_dlssg::temporal_reset_reason_name;

    // 枚举名全覆盖。
    CHECK(std::strcmp(temporal_reset_reason_name(TemporalResetReason::None), "none") == 0);
    CHECK(std::strcmp(temporal_reset_reason_name(TemporalResetReason::Game), "game") == 0);
    CHECK(std::strcmp(temporal_reset_reason_name(TemporalResetReason::FirstFrame), "first") == 0);
    CHECK(std::strcmp(temporal_reset_reason_name(TemporalResetReason::Discontinuity),
                      "discontinuity") == 0);
    CHECK(std::strcmp(temporal_reset_reason_name(TemporalResetReason::DimsOrFmt),
                      "dims_or_fmt") == 0);
    CHECK(std::strcmp(temporal_reset_reason_name(TemporalResetReason::UirSwitch),
                      "uir_switch") == 0);
    CHECK(std::strcmp(temporal_reset_reason_name(TemporalResetReason::CameraSwitch),
                      "camera_switch") == 0);

    const TemporalResetKey base {1280u, 720u, 1920u, 1080u, 1920u, 1080u, 28u};
    const TemporalResetKey alt {1600u, 900u, 1920u, 1080u, 1920u, 1080u, 28u};

    // FirstFrame → commit → 稳态 None。
    {
        TemporalResetTracker tr {};
        const TemporalResetDecision d0 = tr.evaluate(base, false);
        CHECK(d0.reset);
        CHECK(d0.reason == TemporalResetReason::FirstFrame);
        CHECK(d0.epoch == tr.current_epoch());
        CHECK(tr.commit_submitted_if_epoch(base, d0.epoch));

        const TemporalResetDecision d1 = tr.evaluate(base, false);
        CHECK(!d1.reset);
        CHECK(d1.reason == TemporalResetReason::None);
    }

    // Game 优先于 FirstFrame / Discontinuity / DimsOrFmt / UirSwitch，且 commit 仍清 pending。
    {
        TemporalResetTracker tr {};
        const TemporalResetDecision g0 = tr.evaluate(base, true);
        CHECK(g0.reset);
        CHECK(g0.reason == TemporalResetReason::Game);
        CHECK(tr.commit_submitted_if_epoch(base, g0.epoch));
        CHECK(!tr.evaluate(base, false).reset);

        tr.mark_discontinuity();
        const TemporalResetDecision g1 = tr.evaluate(alt, true);
        CHECK(g1.reset);
        CHECK(g1.reason == TemporalResetReason::Game);
        CHECK(tr.commit_submitted_if_epoch(alt, g1.epoch));
        CHECK(!tr.pending_discontinuity);
        CHECK(!tr.pending_uir_switch);
        CHECK(!tr.evaluate(alt, false).reset);

        CHECK(tr.note_3d_uir_if_epoch(false, tr.current_epoch()));
        CHECK(tr.note_3d_uir_if_epoch(true, tr.current_epoch()));
        CHECK(tr.pending_uir_switch);
        const TemporalResetDecision g2 = tr.evaluate(alt, true);
        CHECK(g2.reset);
        CHECK(g2.reason == TemporalResetReason::Game);
        CHECK(tr.commit_submitted_if_epoch(alt, g2.epoch));
        CHECK(!tr.pending_uir_switch);
        CHECK(!tr.evaluate(alt, false).reset);
    }

    // mark_discontinuity 触发单次 Discontinuity，并清空 UIR 历史。
    {
        TemporalResetTracker tr {};
        const TemporalResetDecision d0 = tr.evaluate(base, false);
        CHECK(tr.commit_submitted_if_epoch(base, d0.epoch));
        CHECK(tr.note_3d_uir_if_epoch(true, tr.current_epoch()));
        const std::uint64_t before_ep = tr.current_epoch();

        tr.mark_discontinuity();
        CHECK(tr.current_epoch() > before_ep);
        CHECK(!tr.has_prev_uir);
        CHECK(!tr.pending_uir_switch);
        CHECK(!tr.prev_uir);

        const TemporalResetDecision d1 = tr.evaluate(base, false);
        CHECK(d1.reset);
        CHECK(d1.reason == TemporalResetReason::Discontinuity);
        CHECK(tr.commit_submitted_if_epoch(base, d1.epoch));
        // 中断后的首个 3D 帧只建 UIR 基线（即使与中断前相反），不误触 uir_switch。
        CHECK(tr.note_3d_uir_if_epoch(false, tr.current_epoch()));
        CHECK(!tr.pending_uir_switch);
        CHECK(!tr.evaluate(base, false).reset);
    }

    // DimsOrFmt 覆盖全部 7 个字段各自变化。
    {
        const TemporalResetKey variants[7] = {
            {1281u, 720u, 1920u, 1080u, 1920u, 1080u, 28u},
            {1280u, 721u, 1920u, 1080u, 1920u, 1080u, 28u},
            {1280u, 720u, 1921u, 1080u, 1920u, 1080u, 28u},
            {1280u, 720u, 1920u, 1081u, 1920u, 1080u, 28u},
            {1280u, 720u, 1920u, 1080u, 1921u, 1080u, 28u},
            {1280u, 720u, 1920u, 1080u, 1920u, 1081u, 28u},
            {1280u, 720u, 1920u, 1080u, 1920u, 1080u, 24u},
        };
        TemporalResetTracker tr {};
        TemporalResetKey cur = base;
        CHECK(tr.commit_submitted_if_epoch(cur, tr.evaluate(cur, false).epoch));
        for (const TemporalResetKey &next : variants)
        {
            CHECK(cur != next);
            const TemporalResetDecision d = tr.evaluate(next, false);
            CHECK(d.reset);
            CHECK(d.reason == TemporalResetReason::DimsOrFmt);
            CHECK(tr.commit_submitted_if_epoch(next, d.epoch));
            cur = next;
            CHECK(!tr.evaluate(cur, false).reset);
        }
    }

    // commit_submitted_if_epoch：并发 mark_discontinuity 后旧 epoch 不吞中断。
    {
        TemporalResetTracker tr {};
        CHECK(tr.commit_submitted_if_epoch(base, tr.evaluate(base, false).epoch));
        const TemporalResetDecision stale = tr.evaluate(base, false);
        CHECK(!stale.reset);
        tr.mark_discontinuity();
        CHECK(!tr.commit_submitted_if_epoch(base, stale.epoch));
        const TemporalResetDecision after = tr.evaluate(base, false);
        CHECK(after.reset);
        CHECK(after.reason == TemporalResetReason::Discontinuity);
    }

    // commit_submitted_if_epoch：并发 reset_all 后旧 epoch 不吞 FirstFrame。
    {
        TemporalResetTracker tr {};
        const TemporalResetDecision stale = tr.evaluate(base, false);
        CHECK(stale.reason == TemporalResetReason::FirstFrame);
        tr.reset_all();
        CHECK(!tr.commit_submitted_if_epoch(base, stale.epoch));
        const TemporalResetDecision after = tr.evaluate(base, false);
        CHECK(after.reset);
        CHECK(after.reason == TemporalResetReason::FirstFrame);
    }

    // UIR A<->B 单帧触发；首帧建基线不触发；Preset A 回退传 false 触发一次。
    {
        TemporalResetTracker tr {};
        CHECK(tr.commit_submitted_if_epoch(base, tr.evaluate(base, false).epoch));
        CHECK(tr.note_3d_uir_if_epoch(false, tr.current_epoch()));
        CHECK(!tr.evaluate(base, false).reset);

        // 稳态不变。
        CHECK(tr.note_3d_uir_if_epoch(false, tr.current_epoch()));
        CHECK(!tr.evaluate(base, false).reset);

        // A -> B。
        CHECK(tr.note_3d_uir_if_epoch(true, tr.current_epoch()));
        const TemporalResetDecision to_b = tr.evaluate(base, false);
        CHECK(to_b.reset);
        CHECK(to_b.reason == TemporalResetReason::UirSwitch);
        CHECK(tr.commit_submitted_if_epoch(base, to_b.epoch));
        CHECK(!tr.evaluate(base, false).reset);

        // B 稳态。
        CHECK(tr.note_3d_uir_if_epoch(true, tr.current_epoch()));
        CHECK(!tr.evaluate(base, false).reset);

        // B -> Preset A 回退（uir_on = false）。
        CHECK(tr.note_3d_uir_if_epoch(false, tr.current_epoch()));
        const TemporalResetDecision to_a = tr.evaluate(base, false);
        CHECK(to_a.reset);
        CHECK(to_a.reason == TemporalResetReason::UirSwitch);
        CHECK(tr.commit_submitted_if_epoch(base, to_a.epoch));
        CHECK(!tr.evaluate(base, false).reset);
    }

    // note_3d_uir_if_epoch：epoch 失配不回写状态。
    {
        TemporalResetTracker tr {};
        CHECK(tr.commit_submitted_if_epoch(base, tr.evaluate(base, false).epoch));
        CHECK(tr.note_3d_uir_if_epoch(true, tr.current_epoch()));
        const std::uint64_t stale_ep = tr.current_epoch();

        tr.mark_discontinuity();
        CHECK(!tr.note_3d_uir_if_epoch(false, stale_ep));
        CHECK(!tr.has_prev_uir);
        CHECK(!tr.prev_uir);
        CHECK(!tr.pending_uir_switch);

        const std::uint64_t ep2 = tr.current_epoch();
        tr.reset_all();
        CHECK(!tr.note_3d_uir_if_epoch(true, ep2));
        CHECK(!tr.has_prev_uir);
        CHECK(!tr.prev_uir);
        CHECK(!tr.pending_uir_switch);
    }

    // reset_all 完整复位。
    {
        TemporalResetTracker tr {};
        CHECK(tr.commit_submitted_if_epoch(base, tr.evaluate(base, false).epoch));
        tr.mark_discontinuity();
        CHECK(tr.note_3d_uir_if_epoch(false, tr.current_epoch()));
        CHECK(tr.note_3d_uir_if_epoch(true, tr.current_epoch()));
        const std::uint64_t before_ep = tr.current_epoch();

        tr.reset_all();
        CHECK(tr.current_epoch() > before_ep);
        CHECK(!tr.has_prev);
        CHECK(!tr.pending_discontinuity);
        CHECK(!tr.pending_uir_switch);
        CHECK(!tr.has_prev_uir);
        CHECK(!tr.prev_uir);
        CHECK(tr.prev_key == TemporalResetKey {});
        const TemporalResetDecision d = tr.evaluate(base, false);
        CHECK(d.reset);
        CHECK(d.reason == TemporalResetReason::FirstFrame);
    }

    // 2027-01-02（CO-H4-3-CAMID-RESET-01）：CameraSwitch 单帧触发、优先级与 switched_from_prev 边界。
    {
        TemporalResetTracker tr {};
        // FirstFrame 优先于 CameraSwitch。
        const TemporalResetDecision ff = tr.evaluate(base, false, true);
        CHECK(ff.reset);
        CHECK(ff.reason == TemporalResetReason::FirstFrame);
        CHECK(tr.commit_submitted_if_epoch(base, ff.epoch));

        // 稳态同 key 下 camera_switched 触发单帧 CameraSwitch，下一帧自动恢复 None。
        const TemporalResetDecision cs = tr.evaluate(base, false, true);
        CHECK(cs.reset);
        CHECK(cs.reason == TemporalResetReason::CameraSwitch);
        CHECK(cs.epoch == tr.current_epoch());
        CHECK(tr.commit_submitted_if_epoch(base, cs.epoch));
        const TemporalResetDecision steady = tr.evaluate(base, false, false);
        CHECK(!steady.reset);
        CHECK(steady.reason == TemporalResetReason::None);

        // Game > CameraSwitch。
        const TemporalResetDecision g_over = tr.evaluate(base, true, true);
        CHECK(g_over.reset);
        CHECK(g_over.reason == TemporalResetReason::Game);
        CHECK(tr.commit_submitted_if_epoch(base, g_over.epoch));

        // Discontinuity > CameraSwitch。
        tr.mark_discontinuity();
        const TemporalResetDecision disc_over = tr.evaluate(base, false, true);
        CHECK(disc_over.reset);
        CHECK(disc_over.reason == TemporalResetReason::Discontinuity);
        CHECK(tr.commit_submitted_if_epoch(base, disc_over.epoch));

        // DimsOrFmt > CameraSwitch。
        const TemporalResetDecision dim_over = tr.evaluate(alt, false, true);
        CHECK(dim_over.reset);
        CHECK(dim_over.reason == TemporalResetReason::DimsOrFmt);
        CHECK(tr.commit_submitted_if_epoch(alt, dim_over.epoch));

        // UirSwitch > CameraSwitch。
        CHECK(tr.note_3d_uir_if_epoch(false, tr.current_epoch()));
        CHECK(tr.note_3d_uir_if_epoch(true, tr.current_epoch()));
        const TemporalResetDecision uir_over = tr.evaluate(alt, false, true);
        CHECK(uir_over.reset);
        CHECK(uir_over.reason == TemporalResetReason::UirSwitch);
        CHECK(tr.commit_submitted_if_epoch(alt, uir_over.epoch));
        CHECK(!tr.evaluate(alt, false, false).reset);
    }

    {
        ngx_dlssg::CameraBasis c1 {};
        c1.valid = true;
        c1.camera_id = 101u;
        ngx_dlssg::CameraBasis c2 = c1;
        c2.camera_id = 202u;
        ngx_dlssg::CameraBasis c_invalid = c2;
        c_invalid.valid = false;
        ngx_dlssg::CameraBasis c_zero_id = c2;
        c_zero_id.camera_id = 0u;

        ngx_dlssg::CameraHistoryTracker ht {};
        // !has_prev。
        CHECK(!ht.switched_from_prev(c1));
        CHECK(!ht.switched_from_prev(c2));

        // prev 无效或 camera_id == 0 不误触。
        ht.has_prev = true;
        ht.prev = c_invalid;
        CHECK(!ht.switched_from_prev(c2));
        ht.prev = c_zero_id;
        CHECK(!ht.switched_from_prev(c2));

        // 提交 c1 后：自身/无效/0 返回 false；不同非零有效 camera_id 返回 true。
        CHECK(ht.commit_if_epoch(c1, 1u, 1u));
        CHECK(!ht.switched_from_prev(c1));
        CHECK(!ht.switched_from_prev(c_invalid));
        CHECK(!ht.switched_from_prev(c_zero_id));
        CHECK(ht.switched_from_prev(c2));

        // 提交 c2 后恢复 false；clear 后返回 false。
        CHECK(ht.commit_if_epoch(c2, 1u, 1u));
        CHECK(!ht.switched_from_prev(c2));
        CHECK(ht.switched_from_prev(c1));
        ht.clear();
        CHECK(!ht.switched_from_prev(c1));
    }
}

void test_camera_matrices_pure_logic()
{
    using namespace ngx_dlssg;

    constexpr double kPi = 3.14159265358979323846;
    constexpr float kDegToRad = static_cast<float>(kPi / 180.0);
    const float qnan = std::numeric_limits<float>::quiet_NaN();

    auto near_d = [](double a, double b, double eps) { return std::fabs(a - b) <= eps; };
    auto is_identity_f = [&](const float m[16], float eps)
    {
        for (int i = 0; i < 16; ++i)
        {
            const float want = (i == 0 || i == 5 || i == 10 || i == 15) ? 1.0f : 0.0f;
            if (std::fabs(m[i] - want) > eps)
                return false;
        }
        return true;
    };
    auto mul4_d = [](const double a[16], const double b[16], double out[16])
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
    };
    auto mul4_f = [](const float a[16], const float b[16], float out[16])
    {
        for (int r = 0; r < 4; ++r)
        {
            for (int c = 0; c < 4; ++c)
            {
                double s = 0.0;
                for (int k = 0; k < 4; ++k)
                    s += static_cast<double>(a[r * 4 + k]) * static_cast<double>(b[k * 4 + c]);
                out[r * 4 + c] = static_cast<float>(s);
            }
        }
    };

    // 1) 实机 e2-camera-probe-20261222.log dcount=1 / dcount=2 样本验证。
    CameraPoseInput in1 {};
    in1.valid = true;
    in1.orthographic = false;
    in1.camera_id = 0x2992ED38090ull;
    const float w2c_d1[16] = {
        -1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 0.995066f, -0.0992157f, 0.0f,
        0.0f, 0.0992157f, 0.995066f, 0.0f,
        0.0f, -5.9704f, 0.595294f, 1.0f,
    };
    std::memcpy(in1.w2c, w2c_d1, sizeof(w2c_d1));
    in1.fov_v_rad = 45.0f * kDegToRad;
    in1.aspect = 1.77795f;
    in1.near_z = 0.25f;
    in1.far_z = 600.0f;

    CameraBasis b1 {};
    CHECK(decode_unity_camera_basis(in1, b1));
    CHECK(near_d(b1.pos[0], 0.0, 1e-4));
    CHECK(near_d(b1.pos[1], 6.0, 1e-4));
    CHECK(near_d(b1.pos[2], 0.0, 1e-4));
    CHECK(near_d(dot3_d(b1.right, b1.up), 0.0, 1e-12));
    CHECK(near_d(dot3_d(b1.right, b1.fwd), 0.0, 1e-12));
    CHECK(near_d(dot3_d(b1.up, b1.fwd), 0.0, 1e-12));
    double cr1[3] {};
    cross3_d(b1.fwd, b1.right, cr1);
    CHECK(near_d(dot3_d(cr1, b1.up), 1.0, 1e-12));

    CameraPoseInput in2 = in1;
    const float w2c_d2[16] = {
        -1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 0.995066f, -0.0992157f, 0.0f,
        0.0f, 0.0992157f, 0.995066f, 0.0f,
        0.0f, -5.9577f, 0.72265f, 1.0f,
    };
    std::memcpy(in2.w2c, w2c_d2, sizeof(w2c_d2));
    CameraBasis b2 {};
    CHECK(decode_unity_camera_basis(in2, b2));
    CHECK(near_d(b2.pos[0], 0.0, 1e-4));
    CHECK(near_d(b2.pos[1], 6.0, 1e-4));
    CHECK(near_d(b2.pos[2], -0.127987, 1e-4));

    // 2) 误传角度制 fov=45.0f 必须被拒绝（弧度制 45*pi/180 通过）。
    {
        CameraPoseInput deg_bug = in1;
        deg_bug.fov_v_rad = 45.0f;
        CameraBasis out {};
        CHECK(!decode_unity_camera_basis(deg_bug, out));
    }

    // 3) 负例：正交 / NaN / 非正交 / 镜像（右手系）/ 非法范围。
    {
        CameraBasis out {};
        CameraPoseInput p = in1;
        p.orthographic = true;
        CHECK(!decode_unity_camera_basis(p, out));

        p = in1;
        p.w2c[12] = qnan;
        CHECK(!decode_unity_camera_basis(p, out));

        p = in1;
        p.w2c[0] = 2.0f; // 缩放破坏正交性
        CHECK(!decode_unity_camera_basis(p, out));

        p = in1;
        p.w2c[0] = 1.0f; // 翻转 X 轴破坏左手手性
        CHECK(!decode_unity_camera_basis(p, out));

        p = in1;
        p.near_z = 0.0f;
        CHECK(!decode_unity_camera_basis(p, out));

        p = in1;
        p.far_z = p.near_z;
        CHECK(!decode_unity_camera_basis(p, out));

        p = in1;
        p.aspect = 0.0f;
        CHECK(!decode_unity_camera_basis(p, out));
    }

    // 4) build_reverse_z_proj_and_inv：P * P_inv = I，near -> 1，far -> 0。
    {
        double p[16] {};
        double inv[16] {};
        CHECK(build_reverse_z_proj_and_inv(45.0 * kPi / 180.0, 1.77795, 0.25, 600.0, p, inv));
        double prod[16] {};
        mul4_d(p, inv, prod);
        for (int i = 0; i < 16; ++i)
        {
            const double want = (i == 0 || i == 5 || i == 10 || i == 15) ? 1.0 : 0.0;
            CHECK(near_d(prod[i], want, 1e-12));
        }
        const double z_near = (0.25 * p[10] + p[14]) / (0.25 * p[11]);
        const double z_far = (600.0 * p[10] + p[14]) / (600.0 * p[11]);
        CHECK(near_d(z_near, 1.0, 1e-12));
        CHECK(near_d(z_far, 0.0, 1e-12));
    }

    // 5) compute_camera_matrices：平移 + clipToPrevClip * prevClipToClip = I。
    {
        const CameraMatricesResult cm = compute_camera_matrices(b2, &b1, false);
        CHECK(cm.valid && cm.has_prev_reprojection);
        float prod[16] {};
        mul4_f(cm.clip_to_prev_clip, cm.prev_clip_to_clip, prod);
        CHECK(is_identity_f(prod, 1e-3f));

        // reset=true 强制单位重投影阵。
        const CameraMatricesResult cm_rst = compute_camera_matrices(b2, &b1, true);
        CHECK(cm_rst.valid && !cm_rst.has_prev_reprojection);
        CHECK(is_identity_f(cm_rst.clip_to_prev_clip, 1e-6f));
        CHECK(is_identity_f(cm_rst.prev_clip_to_clip, 1e-6f));

        // camera_id 切换强制单位重投影阵。
        CameraBasis b2_other = b2;
        b2_other.camera_id = 0x12345678ull;
        const CameraMatricesResult cm_sw = compute_camera_matrices(b2_other, &b1, false);
        CHECK(cm_sw.valid && !cm_sw.has_prev_reprojection);
        CHECK(is_identity_f(cm_sw.clip_to_prev_clip, 1e-6f));
        CHECK(is_identity_f(cm_sw.prev_clip_to_clip, 1e-6f));
    }

    // 6) 90° 偏航旋转 + FOV 变化 + 大坐标(100,000) Camera-Centred 精度。
    {
        CameraBasis p0 {};
        p0.valid = true;
        p0.camera_id = 1u;
        p0.pos[0] = 100000.0; p0.pos[1] = 200.0; p0.pos[2] = -100000.0;
        p0.right[0] = 1.0; p0.up[1] = 1.0; p0.fwd[2] = 1.0;
        p0.fov_v_rad = 45.0 * kPi / 180.0;
        p0.aspect = 16.0 / 9.0;
        p0.near_z = 0.25;
        p0.far_z = 6000.0;

        // 向前移动 1m，同时向 +X 偏航 90°（right=-Z, up=+Y, fwd=+X），FOV 变到 60°。
        CameraBasis p1 = p0;
        p1.pos[0] += 0.0;
        p1.pos[2] += 1.0;
        p1.right[0] = 0.0; p1.right[1] = 0.0; p1.right[2] = -1.0;
        p1.up[0] = 0.0; p1.up[1] = 1.0; p1.up[2] = 0.0;
        p1.fwd[0] = 1.0; p1.fwd[1] = 0.0; p1.fwd[2] = 0.0;
        p1.fov_v_rad = 60.0 * kPi / 180.0;

        const CameraMatricesResult cm = compute_camera_matrices(p1, &p0, false);
        CHECK(cm.valid && cm.has_prev_reprojection);
        float prod[16] {};
        mul4_f(cm.clip_to_prev_clip, cm.prev_clip_to_clip, prod);
        CHECK(is_identity_f(prod, 1e-3f));

        // 零大坐标版本与 100,000 大坐标版本的 clip_to_prev_clip 必须几乎完全一致。
        CameraBasis z0 = p0; z0.pos[0] = 0.0; z0.pos[1] = 0.0; z0.pos[2] = 0.0;
        CameraBasis z1 = p1; z1.pos[0] = 0.0; z1.pos[1] = 0.0; z1.pos[2] = 1.0;
        const CameraMatricesResult cm_z = compute_camera_matrices(z1, &z0, false);
        CHECK(cm_z.valid && cm_z.has_prev_reprojection);
        for (int i = 0; i < 16; ++i)
            CHECK(near_d(cm.clip_to_prev_clip[i], cm_z.clip_to_prev_clip[i], 1e-5));

        // 任意世界点 W 真值断言：分别投影到 prev/cur 裁剪空间后，经 c2p/p2c 互转透视除法后相等。
        const double world_pt[3] = { 100012.5, 203.25, -99997.0 };
        auto mul_row_vec4_f = [](const double v[4], const float m[16], double out[4])
        {
            for (int c = 0; c < 4; ++c)
            {
                double s = 0.0;
                for (int k = 0; k < 4; ++k)
                    s += v[k] * static_cast<double>(m[k * 4 + c]);
                out[c] = s;
            }
        };
        auto project_world = [&](const CameraBasis &cam, const float proj_f[16], double out_clip[4])
        {
            const double rel[3] = {
                world_pt[0] - cam.pos[0],
                world_pt[1] - cam.pos[1],
                world_pt[2] - cam.pos[2],
            };
            const double view_v[4] = {
                dot3_d(rel, cam.right),
                dot3_d(rel, cam.up),
                dot3_d(rel, cam.fwd),
                1.0,
            };
            mul_row_vec4_f(view_v, proj_f, out_clip);
        };
        const CameraMatricesResult cm_prev = compute_camera_matrices(p0, nullptr, true);
        CHECK(cm_prev.valid);
        double clip_cur[4] {};
        double clip_prev[4] {};
        project_world(p1, cm.view_to_clip, clip_cur);
        project_world(p0, cm_prev.view_to_clip, clip_prev);
        CHECK(clip_cur[3] > 0.0 && clip_prev[3] > 0.0);

        double clip_cur_to_prev[4] {};
        double clip_prev_to_cur[4] {};
        mul_row_vec4_f(clip_cur, cm.clip_to_prev_clip, clip_cur_to_prev);
        mul_row_vec4_f(clip_prev, cm.prev_clip_to_clip, clip_prev_to_cur);
        for (int i = 0; i < 3; ++i)
        {
            CHECK(near_d(clip_cur_to_prev[i] / clip_cur_to_prev[3], clip_prev[i] / clip_prev[3], 1e-3));
            CHECK(near_d(clip_prev_to_cur[i] / clip_prev_to_cur[3], clip_cur[i] / clip_cur[3], 1e-3));
        }

        // apply_camera_matrices 写入 ConstantsData，且不影响兼容字段 m[]。
        ConstantsInput ci {};
        ConstantsData cd = build_constants(ci);
        CHECK(!cd.has_real_camera && !cd.has_prev_reprojection);
        apply_camera_matrices(cd, cm);
        CHECK(cd.has_real_camera && cd.has_prev_reprojection);
        CHECK(is_identity_f(cd.m, 1e-6f));
        CHECK(near_eq(cd.fov_v, cm.fov_v_rad));
        CHECK(near_eq(cd.near_z, cm.near_z));
        CHECK(near_eq(cd.far_z, cm.far_z));
        CHECK(near_eq(cd.camera_pos[0], 100000.0f));
    }

    // 7) CameraHistoryTracker：epoch 守卫与 clear。
    {
        CameraHistoryTracker ht {};
        CHECK(!ht.has_prev);
        CHECK(!ht.commit_if_epoch(b1, 1u, 2u));
        CHECK(!ht.has_prev);
        CHECK(ht.commit_if_epoch(b1, 2u, 2u));
        CHECK(ht.has_prev && ht.prev.camera_id == b1.camera_id);
        ht.clear();
        CHECK(!ht.has_prev);
        CHECK(!ht.commit_if_epoch(CameraBasis {}, 2u, 2u));
        CHECK(!ht.has_prev);
    }
}

// 2026-12-22（DLSS-G 静态世界 FP32 运动矢量去量化）：纯函数单测。
void test_dequantize_static_mv_pixel()
{
    using namespace ngx_dlssg;

    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float pinf = std::numeric_limits<float>::infinity();

    // 构造纯平移重投影矩阵，使任意像素处的解析相机运动矢量恰为 (cmvx, cmvy)：
    // prev_clip = (cur_ndc.x + 2*cmvx, cur_ndc.y - 2*cmvy, z, 1)
    // 经 prev_ndc / prev_uv 换算后 cam_mv == (cmvx, cmvy)。
    auto make_clip_to_prev = [](float cmvx, float cmvy, float m[16])
    {
        std::memset(m, 0, sizeof(float) * 16u);
        m[0] = 1.0f;
        m[5] = 1.0f;
        m[10] = 1.0f;
        m[12] = 2.0f * cmvx;
        m[13] = -2.0f * cmvy;
        m[15] = 1.0f;
    };

    const float kRenderW = 3840.0f;
    const float kRenderH = 2160.0f;
    const float kPixelX = 1920.0f;
    const float kPixelY = 1080.0f;
    const float kZ = 0.7f;

    // 1) 静态天空：|cam_mv| ≈ 0.04，game_mv 落在 cam_mv ± q1 内 → 输出 ≈ cam_mv。
    {
        float m[16] {};
        make_clip_to_prev(0.04f, 0.0f, m);
        const float q1 = 4.0f * std::sqrt(0.04f) / 1023.0f;
        const float gx = 0.04f + q1;
        const float gy = 0.0f;
        const MvDequantOut r =
            dequantize_static_mv_pixel(kPixelX, kPixelY, kZ, gx, gy, m, kRenderW, kRenderH);
        CHECK(std::fabs(r.x - 0.04f) < 1e-5f);
        CHECK(std::fabs(r.y - 0.0f) < 1e-5f);
        CHECK(r.replaced);
    }

    // 2) 静态墙面：game_mv 恰为 cam_mv ± 0.75 个 LSB → 输出 ≈ cam_mv。
    {
        float m[16] {};
        make_clip_to_prev(0.04f, 0.04f, m);
        const float q1 = 4.0f * std::sqrt(0.04f) / 1023.0f;
        const float delta = 0.75f * q1;
        {
            const float gx = 0.04f + delta;
            const float gy = 0.04f + delta;
            const MvDequantOut r =
                dequantize_static_mv_pixel(kPixelX, kPixelY, kZ, gx, gy, m, kRenderW, kRenderH);
            CHECK(std::fabs(r.x - 0.04f) < 1e-5f);
            CHECK(std::fabs(r.y - 0.04f) < 1e-5f);
            CHECK(r.replaced);
        }
        {
            const float gx = 0.04f - delta;
            const float gy = 0.04f - delta;
            const MvDequantOut r =
                dequantize_static_mv_pixel(kPixelX, kPixelY, kZ, gx, gy, m, kRenderW, kRenderH);
            CHECK(std::fabs(r.x - 0.04f) < 1e-5f);
            CHECK(std::fabs(r.y - 0.04f) < 1e-5f);
            CHECK(r.replaced);
        }
    }

    // 3) 动态物体：game_mv 与 cam_mv 相差 10 个 LSB 以上 → 输出严格等于 game_mv。
    {
        float m[16] {};
        make_clip_to_prev(0.04f, 0.04f, m);
        const float q1 = 4.0f * std::sqrt(0.04f) / 1023.0f;
        const float gx = 0.04f + 10.0f * q1;
        const float gy = 0.04f - 10.0f * q1;
        const MvDequantOut r =
            dequantize_static_mv_pixel(kPixelX, kPixelY, kZ, gx, gy, m, kRenderW, kRenderH);
        CHECK(r.x == gx);
        CHECK(r.y == gy);
        CHECK(!r.replaced);
    }

    // 3b) 动态伴随物体防钳死回归：err 曾被旧带钳死（err <= 旧 lo）但超出新 hi 时须完整保留 game_mv。
    // 仅对基准 mv = 0.04f 断言 2.5*q1 > hi，不得泛化到任意 mv（如 mv = 0.001 不成立）。
    {
        float m[16] {};
        make_clip_to_prev(0.04f, 0.0f, m);
        const float q1 = 4.0f * std::sqrt(0.04f) / 1023.0f;
        // err = 2.5*q1 > hi（仅对基准 mv = 0.04f）→ blend == 1，输出严格等于 game_mv。
        {
            const float gx = 0.04f + 2.5f * q1;
            const float gy = 0.0f;
            const MvDequantOut r =
                dequantize_static_mv_pixel(kPixelX, kPixelY, kZ, gx, gy, m, kRenderW, kRenderH);
            CHECK(r.x == gx);
            CHECK(r.y == gy);
            CHECK(!r.replaced);
        }
        // err = 1.5*q1 落于新带 (lo, hi) 内 → 部分混合，输出严格介于 cam_mv 与 game_mv 之间。
        {
            const float gx = 0.04f + 1.5f * q1;
            const float gy = 0.0f;
            const MvDequantOut r =
                dequantize_static_mv_pixel(kPixelX, kPixelY, kZ, gx, gy, m, kRenderW, kRenderH);
            CHECK(r.x > 0.04f && r.x < gx);
            CHECK(r.replaced);
        }
        // err == 0：game_mv == cam_mv，输出等于 gx 但不发生替换（不得断言 replaced）。
        {
            const float gx = 0.04f;
            const float gy = 0.0f;
            const MvDequantOut r =
                dequantize_static_mv_pixel(kPixelX, kPixelY, kZ, gx, gy, m, kRenderW, kRenderH);
            CHECK(r.x == gx);
            CHECK(!r.replaced);
        }
        // err = 3.0*q1 > hi → 完整保留 game_mv。
        {
            const float gx = 0.04f + 3.0f * q1;
            const float gy = 0.0f;
            const MvDequantOut r =
                dequantize_static_mv_pixel(kPixelX, kPixelY, kZ, gx, gy, m, kRenderW, kRenderH);
            CHECK(r.x == gx);
            CHECK(!r.replaced);
        }
    }

    // 4) 过渡带单调性：err <= lo 时 blend == 0，err >= hi 时 blend == 1，带内单调过渡。
    {
        float m[16] {};
        const float cmvx = 0.04f;
        make_clip_to_prev(cmvx, 0.0f, m);
        const float q1_base = 4.0f * std::sqrt(cmvx) / 1023.0f;
        const float step = 0.25f * q1_base; // 13 步覆盖 0 .. 3.0*q1_base（含低于 lo、带内、高于 hi）
        const float lo_base = 1.0f * q1_base + 0.35f / kRenderW;

        float prev_dist = 0.0f;
        for (int k = 0; k <= 12; ++k)
        {
            const float err = static_cast<float>(k) * step;
            const float gx = cmvx + err;
            const MvDequantOut r =
                dequantize_static_mv_pixel(kPixelX, kPixelY, kZ, gx, 0.0f, m, kRenderW, kRenderH);
            const float dist = r.x - cmvx;
            CHECK(dist >= prev_dist - 1e-12f);
            prev_dist = dist;
            if (err <= lo_base)
            {
                // err <= lo：blend == 0，输出等于 cam_mv。
                CHECK(std::fabs(r.x - cmvx) < 1e-5f);
            }
        }

        // err > hi（hi ≈ 1.75*q1 + 0.75/w）：cmvx + 0.02 远大于，cmvx + 3*q1_base 严格大于（约 1.5×hi）→ blend == 1，输出严格等于 game_mv。
        {
            const float gx = cmvx + 0.02f;
            const MvDequantOut r =
                dequantize_static_mv_pixel(kPixelX, kPixelY, kZ, gx, 0.0f, m, kRenderW, kRenderH);
            CHECK(r.x == gx);
            CHECK(!r.replaced);
        }
        {
            const float gx = cmvx + 3.0f * q1_base;
            const MvDequantOut r =
                dequantize_static_mv_pixel(kPixelX, kPixelY, kZ, gx, 0.0f, m, kRenderW, kRenderH);
            CHECK(r.x == gx);
            CHECK(!r.replaced);
        }
    }

    // 5) fail-open 边界：任一无效应均返回原 game_mv 且 replaced == false。
    {
        const float gx = 0.123f;
        const float gy = -0.456f;
        float m[16] {};
        make_clip_to_prev(0.04f, 0.0f, m);

        auto expect_fail_open = [&](float z, float gmvx, float gmvy, const float mm[16], float w,
                                    float h)
        {
            const MvDequantOut r =
                dequantize_static_mv_pixel(kPixelX, kPixelY, z, gmvx, gmvy, mm, w, h);
            CHECK(!r.replaced);
            if (std::isnan(gmvx))
                CHECK(std::isnan(r.x));
            else
                CHECK(r.x == gmvx);
            if (std::isnan(gmvy))
                CHECK(std::isnan(r.y));
            else
                CHECK(r.y == gmvy);
        };

        // prev_clip.w <= 1e-5：w == 0、w == 1e-6、w < 0。
        float m_w0[16] {};
        m_w0[0] = 1.0f; m_w0[5] = 1.0f; m_w0[10] = 1.0f; m_w0[15] = 0.0f;
        expect_fail_open(kZ, gx, gy, m_w0, kRenderW, kRenderH);

        float m_w_small[16] {};
        m_w_small[0] = 1.0f; m_w_small[5] = 1.0f; m_w_small[10] = 1.0f; m_w_small[15] = 1e-6f;
        expect_fail_open(kZ, gx, gy, m_w_small, kRenderW, kRenderH);

        float m_w_neg[16] {};
        m_w_neg[0] = 1.0f; m_w_neg[5] = 1.0f; m_w_neg[10] = 1.0f; m_w_neg[15] = -1.0f;
        expect_fail_open(kZ, gx, gy, m_w_neg, kRenderW, kRenderH);

        // prev_clip.w == +Inf（满足 > 1e-5，必须显式排除）与 NaN。
        float m_w_inf[16] {};
        m_w_inf[0] = 1.0f; m_w_inf[5] = 1.0f; m_w_inf[10] = 1.0f; m_w_inf[15] = pinf;
        expect_fail_open(kZ, gx, gy, m_w_inf, kRenderW, kRenderH);

        float m_w_nan[16] {};
        m_w_nan[0] = 1.0f; m_w_nan[5] = 1.0f; m_w_nan[10] = 1.0f; m_w_nan[15] = qnan;
        expect_fail_open(kZ, gx, gy, m_w_nan, kRenderW, kRenderH);

        // prev_clip.xy 非有限（cam_mv 计算来源含 NaN / Inf）。
        float m_xy_nan[16] {};
        make_clip_to_prev(0.04f, 0.0f, m_xy_nan);
        m_xy_nan[12] = qnan;
        expect_fail_open(kZ, gx, gy, m_xy_nan, kRenderW, kRenderH);

        float m_xy_inf[16] {};
        make_clip_to_prev(0.04f, 0.0f, m_xy_inf);
        m_xy_inf[13] = pinf;
        expect_fail_open(kZ, gx, gy, m_xy_inf, kRenderW, kRenderH);

        // cam_mv 非有限：prev_clip.x 有限但 prev_clip.w 极小 → prev_clip.x / prev_clip.w
        // 在 float 范围溢出为 +Inf，必须 fail-open 返回原 game_mv。
        float m_cam_inf[16] {};
        m_cam_inf[0] = 1.0f;
        m_cam_inf[5] = 1.0f;
        m_cam_inf[10] = 1.0f;
        m_cam_inf[12] = 3.0e38f;
        m_cam_inf[15] = 1.1e-5f;
        expect_fail_open(kZ, gx, gy, m_cam_inf, kRenderW, kRenderH);

        // z_ndc NaN / ±Inf。
        expect_fail_open(qnan, gx, gy, m, kRenderW, kRenderH);
        expect_fail_open(pinf, gx, gy, m, kRenderW, kRenderH);
        expect_fail_open(-pinf, gx, gy, m, kRenderW, kRenderH);

        // game_mv 含 NaN / Inf。
        expect_fail_open(kZ, qnan, gy, m, kRenderW, kRenderH);
        expect_fail_open(kZ, gx, qnan, m, kRenderW, kRenderH);
        expect_fail_open(kZ, pinf, gy, m, kRenderW, kRenderH);
        expect_fail_open(kZ, gx, -pinf, m, kRenderW, kRenderH);

        // render_w / render_h 非法（0 或负）。
        expect_fail_open(kZ, gx, gy, m, 0.0f, kRenderH);
        expect_fail_open(kZ, gx, gy, m, kRenderW, 0.0f);
        expect_fail_open(kZ, gx, gy, m, -kRenderW, kRenderH);
        expect_fail_open(kZ, gx, gy, m, kRenderW, -kRenderH);
    }

    // 6) 量化带自洽：分别用下边界 err_lo = 1.0*q1 + 0.35/w 与上边界 err_hi = 1.75*q1 + 0.75/w
    //    反推 q1，与理论 4*sqrt(|mv|)/1023 误差均 < 1%。
    {
        const float mvs[] = { 0.001f, 0.01f, 0.04f, 0.10f };
        for (float mv : mvs)
        {
            float m[16] {};
            make_clip_to_prev(mv, 0.0f, m);
            const double q1_theory = 4.0 * std::sqrt(static_cast<double>(mv)) / 1023.0;
            // err == 0 时 blend == 0，输出即 cam_mv 的浮点值，用作比较基准。
            const float cam_ref =
                dequantize_static_mv_pixel(kPixelX, kPixelY, kZ, mv, 0.0f, m, kRenderW, kRenderH).x;

            // 下边界：out 首次偏离 cam_ref 的阈值略高于 lo（float 舍入偏差远小于 1%，由 rel < 0.01 覆盖）；
            // err <= lo 时输出恒等于 cam_ref。
            double lo = 0.0;
            double hi = 1.5 * static_cast<double>(mv);
            for (int it = 0; it < 80; ++it)
            {
                const double mid = 0.5 * (lo + hi);
                // game = cam - err，使 max(|cam|, |game|) == |mv|，与理论 q1 同口径。
                const float gx = mv - static_cast<float>(mid);
                const MvDequantOut r =
                    dequantize_static_mv_pixel(kPixelX, kPixelY, kZ, gx, 0.0f, m, kRenderW, kRenderH);
                if (r.x != cam_ref)
                    hi = mid;
                else
                    lo = mid;
            }
            const double q1_inferred =
                (hi - 0.35 / static_cast<double>(kRenderW)) / 1.0;
            const double rel = std::fabs(q1_inferred - q1_theory) / q1_theory;
            CHECK(rel < 0.01);

            // 上边界：blend 达到 1 后 out 严格等于 game_mv，以 r.x == gx 为谓词二分搜索阈值。
            // 注意：err == 0 时 gx == cam_mv 使谓词 r.x == gx 也为真（闭区间并非单纯假→真），
            // 故不得在 mid == 0 写端点假断言，也不得把 r.replaced 加入谓词（blend == 1 时
            // 输出等于 game_mv，replaced 必为 false）；err ~ hi < mv 保持 max(|cam|, |game|) == mv。
            lo = 0.0;
            hi = 1.5 * static_cast<double>(mv);
            for (int it = 0; it < 80; ++it)
            {
                const double mid = 0.5 * (lo + hi);
                const float gx = mv - static_cast<float>(mid);
                const MvDequantOut r =
                    dequantize_static_mv_pixel(kPixelX, kPixelY, kZ, gx, 0.0f, m, kRenderW, kRenderH);
                if (r.x == gx)
                    hi = mid;
                else
                    lo = mid;
            }
            const double q1_inferred_hi =
                (hi - 0.75 / static_cast<double>(kRenderW)) / 1.75;
            const double rel_hi = std::fabs(q1_inferred_hi - q1_theory) / q1_theory;
            CHECK(rel_hi < 0.01);
        }
    }
}

// 2026-12-23（官方 MFG 3x..6x 与 Dynamic MFG）：能力探测判据与硬件钳制/回退解析。
void test_mfg_resolve()
{
    using namespace ngx_dlssg;

    // mfg_needs_capability_probe：仅 3x..6x 与 dynamic 需要探测；on/2x/off 零额外调用。
    {
        MfgConfig c {};
        CHECK(!mfg_needs_capability_probe(c)); // Off
        c.mode = Mode::On;
        c.num_frames_to_generate = 1u;
        CHECK(!mfg_needs_capability_probe(c)); // 2x
        c.num_frames_to_generate = 2u;
        CHECK(mfg_needs_capability_probe(c)); // 3x
        c.num_frames_to_generate = 0u;
        CHECK(!mfg_needs_capability_probe(c)); // 非法 0 归入 2x，无需探测
        c.num_frames_to_generate = 5u;
        CHECK(mfg_needs_capability_probe(c)); // 6x
        c.num_frames_to_generate = 6u;
        CHECK(!mfg_needs_capability_probe(c)); // 越界 6 由解析器归入 2x，无需探测
        c.mode = Mode::Dynamic;
        c.num_frames_to_generate = 1u;
        CHECK(mfg_needs_capability_probe(c));
    }

    // Off：恒 Off/2x Exact。
    {
        MfgConfig cfg {};
        cfg.mode = Mode::Off;
        MfgCapabilities caps {};
        caps.probed = true;
        caps.max_frames_to_generate = 5u;
        caps.dynamic_mfg_supported = true;
        caps.fallback_2x_latched = true;
        const EffectiveMfgOptions e = resolve_effective_mfg(cfg, caps);
        CHECK(e.mode == Mode::Off);
        CHECK_EQ(e.num_frames_to_generate, 1u);
        CHECK_EQ(e.dynamic_target_fps, 0u);
        CHECK(e.outcome == MfgResolveOutcome::Exact);
    }

    // 固定 2x：即使未探测也直接 Exact（不走探测）。
    {
        MfgConfig cfg {};
        cfg.mode = Mode::On;
        cfg.num_frames_to_generate = 1u;
        MfgCapabilities caps {};
        const EffectiveMfgOptions e = resolve_effective_mfg(cfg, caps);
        CHECK(e.mode == Mode::On);
        CHECK_EQ(e.num_frames_to_generate, 1u);
        CHECK(e.outcome == MfgResolveOutcome::Exact);
    }

    // 固定 3x 未探测：PendingProbe2x 暂按 2x；已探测 RTX40(max_gen=1)：钳制 2x；
    // RTX50(max_gen=3)：4x 精确放行、6x 钳制 4x；max_gen=5：6x 精确放行。
    {
        MfgConfig cfg {};
        cfg.mode = Mode::On;
        cfg.num_frames_to_generate = 3u;
        MfgCapabilities unprobed {};
        EffectiveMfgOptions e = resolve_effective_mfg(cfg, unprobed);
        CHECK(e.mode == Mode::On);
        CHECK_EQ(e.num_frames_to_generate, 1u);
        CHECK(e.outcome == MfgResolveOutcome::PendingProbe2x);

        MfgCapabilities rtx40 {};
        rtx40.probed = true;
        rtx40.max_frames_to_generate = 1u;
        e = resolve_effective_mfg(cfg, rtx40);
        CHECK(e.mode == Mode::On);
        CHECK_EQ(e.num_frames_to_generate, 1u);
        CHECK(e.outcome == MfgResolveOutcome::ClampedToMax);

        MfgCapabilities max3 {};
        max3.probed = true;
        max3.max_frames_to_generate = 3u;
        e = resolve_effective_mfg(cfg, max3);
        CHECK(e.mode == Mode::On);
        CHECK_EQ(e.num_frames_to_generate, 3u);
        CHECK(e.outcome == MfgResolveOutcome::Exact);

        MfgConfig cfg6 {};
        cfg6.mode = Mode::On;
        cfg6.num_frames_to_generate = 5u;
        e = resolve_effective_mfg(cfg6, max3);
        CHECK(e.mode == Mode::On);
        CHECK_EQ(e.num_frames_to_generate, 3u);
        CHECK(e.outcome == MfgResolveOutcome::ClampedToMax);

        MfgCapabilities max5 {};
        max5.probed = true;
        max5.max_frames_to_generate = 5u;
        e = resolve_effective_mfg(cfg6, max5);
        CHECK(e.mode == Mode::On);
        CHECK_EQ(e.num_frames_to_generate, 5u);
        CHECK(e.outcome == MfgResolveOutcome::Exact);

        // max_gen 下限钳制与极大值不溢出。
        MfgCapabilities max0 {};
        max0.probed = true;
        max0.max_frames_to_generate = 0u;
        e = resolve_effective_mfg(cfg, max0);
        CHECK(e.mode == Mode::On);
        CHECK_EQ(e.num_frames_to_generate, 1u);
        CHECK(e.outcome == MfgResolveOutcome::ClampedToMax);
        MfgCapabilities max_u32 {};
        max_u32.probed = true;
        max_u32.max_frames_to_generate = 0xFFFFFFFFu;
        e = resolve_effective_mfg(cfg6, max_u32);
        CHECK(e.mode == Mode::On);
        CHECK_EQ(e.num_frames_to_generate, 5u);
        CHECK(e.outcome == MfgResolveOutcome::Exact);

        // 越界请求（0/6）保守回退 2x。
        MfgConfig bad0 {};
        bad0.mode = Mode::On;
        bad0.num_frames_to_generate = 0u;
        e = resolve_effective_mfg(bad0, max5);
        CHECK(e.mode == Mode::On);
        CHECK_EQ(e.num_frames_to_generate, 1u);
        CHECK(e.outcome == MfgResolveOutcome::Exact);
        MfgConfig bad6 {};
        bad6.mode = Mode::On;
        bad6.num_frames_to_generate = 6u;
        e = resolve_effective_mfg(bad6, max5);
        CHECK(e.mode == Mode::On);
        CHECK_EQ(e.num_frames_to_generate, 1u);
        CHECK(e.outcome == MfgResolveOutcome::Exact);
    }

    // 动态 MFG。
    {
        MfgConfig cfg {};
        cfg.mode = Mode::Dynamic;
        cfg.dynamic_target_fps = 0u;
        MfgCapabilities unprobed {};
        EffectiveMfgOptions e = resolve_effective_mfg(cfg, unprobed);
        CHECK(e.mode == Mode::On);
        CHECK_EQ(e.num_frames_to_generate, 1u);
        CHECK(e.outcome == MfgResolveOutcome::PendingProbe2x);

        MfgCapabilities unsupported {};
        unsupported.probed = true;
        unsupported.dynamic_mfg_supported = false;
        e = resolve_effective_mfg(cfg, unsupported);
        CHECK(e.mode == Mode::On);
        CHECK_EQ(e.num_frames_to_generate, 1u);
        CHECK_EQ(e.dynamic_target_fps, 0u);
        CHECK(e.outcome == MfgResolveOutcome::FallbackDynamic);

        MfgCapabilities supported {};
        supported.probed = true;
        supported.dynamic_mfg_supported = true;
        e = resolve_effective_mfg(cfg, supported);
        CHECK(e.mode == Mode::Dynamic);
        CHECK_EQ(e.num_frames_to_generate, 1u);
        CHECK_EQ(e.dynamic_target_fps, 0u);
        CHECK(e.outcome == MfgResolveOutcome::Exact);

        cfg.dynamic_target_fps = 240u;
        e = resolve_effective_mfg(cfg, supported);
        CHECK(e.mode == Mode::Dynamic);
        CHECK_EQ(e.dynamic_target_fps, 240u);
        CHECK(e.outcome == MfgResolveOutcome::Exact);

        cfg.dynamic_target_fps = 20u; // 非法目标帧率归零（自动刷新率）
        e = resolve_effective_mfg(cfg, supported);
        CHECK(e.mode == Mode::Dynamic);
        CHECK_EQ(e.dynamic_target_fps, 0u);
        CHECK(e.outcome == MfgResolveOutcome::Exact);
    }

    // 设置失败后的 2x 锁存覆盖所有非 Off 配置。
    {
        MfgCapabilities latched {};
        latched.probed = true;
        latched.max_frames_to_generate = 5u;
        latched.dynamic_mfg_supported = true;
        latched.fallback_2x_latched = true;

        MfgConfig cfg {};
        cfg.mode = Mode::On;
        cfg.num_frames_to_generate = 5u;
        EffectiveMfgOptions e = resolve_effective_mfg(cfg, latched);
        CHECK(e.mode == Mode::On);
        CHECK_EQ(e.num_frames_to_generate, 1u);
        CHECK(e.outcome == MfgResolveOutcome::FallbackLatched2x);

        cfg.mode = Mode::Dynamic;
        e = resolve_effective_mfg(cfg, latched);
        CHECK(e.mode == Mode::On);
        CHECK_EQ(e.num_frames_to_generate, 1u);
        CHECK(e.outcome == MfgResolveOutcome::FallbackLatched2x);
    }

    // 非法 Mode 枚举保守归入 Off，不向 Streamline 下发未知模式。
    {
        MfgConfig cfg {};
        cfg.mode = static_cast<Mode>(99);
        MfgCapabilities caps {};
        caps.probed = true;
        caps.max_frames_to_generate = 5u;
        caps.dynamic_mfg_supported = true;
        const EffectiveMfgOptions e = resolve_effective_mfg(cfg, caps);
        CHECK(e.mode == Mode::Off);
        CHECK_EQ(e.num_frames_to_generate, 1u);
        CHECK_EQ(e.dynamic_target_fps, 0u);
        CHECK(e.outcome == MfgResolveOutcome::Exact);
    }
}

// 2026-12-23（DLSS-G 无深度半透明布料/丝带前景深度补全，方向 A）：JFA 参数与逐像素回写判据。
void test_cloth_depth_repair_pure_logic()
{
    using namespace ngx_dlssg;

    // 2160p：960x540、44 格半径、6 步 32..1。
    {
        const ClothDepthRepairParams p = compute_cloth_depth_repair_params(3840u, 2160u);
        CHECK(p.valid);
        CHECK_EQ(p.quarter_w, 960u);
        CHECK_EQ(p.quarter_h, 540u);
        CHECK_EQ(p.max_radius_cells, 44u);
        CHECK_EQ(p.max_radius_cells_sq, 44u * 44u);
        CHECK_EQ(p.jfa_step_count, 6u);
        CHECK_EQ(p.jfa_steps[0], 32u);
        CHECK_EQ(p.jfa_steps[1], 16u);
        CHECK_EQ(p.jfa_steps[2], 8u);
        CHECK_EQ(p.jfa_steps[3], 4u);
        CHECK_EQ(p.jfa_steps[4], 2u);
        CHECK_EQ(p.jfa_steps[5], 1u);
    }

    // 1080p：96px 下限 → 24 格、5 步 16..1。
    {
        const ClothDepthRepairParams p = compute_cloth_depth_repair_params(1920u, 1080u);
        CHECK(p.valid);
        CHECK_EQ(p.quarter_w, 480u);
        CHECK_EQ(p.quarter_h, 270u);
        CHECK_EQ(p.max_radius_cells, 24u);
        CHECK_EQ(p.jfa_step_count, 5u);
        CHECK_EQ(p.jfa_steps[0], 16u);
        CHECK_EQ(p.jfa_steps[4], 1u);
    }

    // 非 4 倍数尺寸向上取整。
    {
        const ClothDepthRepairParams p = compute_cloth_depth_repair_params(1921u, 1081u);
        CHECK(p.valid);
        CHECK_EQ(p.quarter_w, 481u);
        CHECK_EQ(p.quarter_h, 271u);
        CHECK_EQ(p.max_radius_cells, 24u);
    }

    // 极大尺寸：半径钳制到 63 格，步数 6 且总和 63 覆盖半径。
    {
        const ClothDepthRepairParams p = compute_cloth_depth_repair_params(65535u * 4u, 100000u);
        CHECK(p.valid);
        CHECK_EQ(p.max_radius_cells, 63u);
        CHECK_EQ(p.jfa_step_count, 6u);
        std::uint32_t sum = 0;
        for (std::uint32_t i = 0; i < p.jfa_step_count; ++i)
            sum += p.jfa_steps[i];
        CHECK(sum >= p.max_radius_cells);
        CHECK_EQ(p.jfa_steps[p.jfa_step_count - 1u], 1u);
    }

    // 非法尺寸。
    {
        CHECK(!compute_cloth_depth_repair_params(0u, 1080u).valid);
        CHECK(!compute_cloth_depth_repair_params(1920u, 0u).valid);
        CHECK(!compute_cloth_depth_repair_params(65535u * 4u + 1u, 1080u).valid);
    }

    // 逐像素回写判据。
    {
        float out = 0.0f;
        // 背景像素：不写。
        CHECK(!repair_cloth_depth_decide_pixel(0.02f, false, false, true, 1u, 1936u, 0.05f, out));
        CHECK(near_eq(out, 0.02f));
        // 不透明角色：不写。
        CHECK(!repair_cloth_depth_decide_pixel(0.02f, true, true, true, 1u, 1936u, 0.05f, out));
        CHECK(near_eq(out, 0.02f));
        // 无种子：不写。
        CHECK(!repair_cloth_depth_decide_pixel(0.02f, true, false, false, 1u, 1936u, 0.05f, out));
        CHECK(near_eq(out, 0.02f));
        // 超最大半径：不写。
        CHECK(!repair_cloth_depth_decide_pixel(0.02f, true, false, true, 1937u, 1936u, 0.05f, out));
        CHECK(near_eq(out, 0.02f));
        // 非法种子：不写。
        CHECK(!repair_cloth_depth_decide_pixel(0.02f, true, false, true, 1u, 1936u,
                                               std::numeric_limits<float>::quiet_NaN(), out));
        CHECK(!repair_cloth_depth_decide_pixel(0.02f, true, false, true, 1u, 1936u,
                                               std::numeric_limits<float>::infinity(), out));
        CHECK(!repair_cloth_depth_decide_pixel(0.02f, true, false, true, 1u, 1936u, 0.0f, out));
        CHECK(!repair_cloth_depth_decide_pixel(0.02f, true, false, true, 1u, 1936u, -1.0f, out));
        // 当前深度更近（reverse-Z 更大）：不覆盖。
        CHECK(!repair_cloth_depth_decide_pixel(0.06f, true, false, true, 1u, 1936u, 0.05f, out));
        CHECK(near_eq(out, 0.06f));
        // 相等：不覆盖。
        CHECK(!repair_cloth_depth_decide_pixel(0.05f, true, false, true, 1u, 1936u, 0.05f, out));
        CHECK(near_eq(out, 0.05f));
        // 无深度丝带（当前为远景 0.02、前景种子 0.05）：写入并返回 true。
        CHECK(repair_cloth_depth_decide_pixel(0.02f, true, false, true, 44u, 1936u, 0.05f, out));
        CHECK(near_eq(out, 0.05f));
        // 当前深度 NaN：容错写入。
        CHECK(repair_cloth_depth_decide_pixel(std::numeric_limits<float>::quiet_NaN(), true, false,
                                              true, 1u, 1936u, 0.05f, out));
        CHECK(near_eq(out, 0.05f));
    }

    // 2026-12-25（DLSS SR 共享深度 1/4 JFA 前景布料深度补全）：格式门控与跳过判据全真值表。
    {
        CHECK(is_cloth_supported_depth_format(19u));
        CHECK(is_cloth_supported_depth_format(20u));
        CHECK(is_cloth_supported_depth_format(21u));
        CHECK(is_cloth_supported_depth_format(22u));
        CHECK(!is_cloth_supported_depth_format(0u));
        CHECK(!is_cloth_supported_depth_format(9u));
        CHECK(!is_cloth_supported_depth_format(11u));
        CHECK(!is_cloth_supported_depth_format(23u));
        CHECK(!is_cloth_supported_depth_format(24u));
        CHECK(!is_cloth_supported_depth_format(39u));
        CHECK(!is_cloth_supported_depth_format(41u));

        CHECK(is_cloth_supported_motion_format(23u));
        CHECK(is_cloth_supported_motion_format(24u));
        CHECK(is_cloth_supported_motion_format(11u));
        // 特别断言排除 9u（R16G16B16A16_TYPELESS），防止 SRV 格式回退为 24u 触发 E_INVALIDARG。
        CHECK(!is_cloth_supported_motion_format(9u));
        CHECK(!is_cloth_supported_motion_format(0u));
        CHECK(!is_cloth_supported_motion_format(19u));
        CHECK(!is_cloth_supported_motion_format(20u));
        CHECK(!is_cloth_supported_motion_format(28u));

        // should_skip_dlssg_cloth_repair(sr_repaired, flip_written, wrote_flip) 全部 8 组组合。
        CHECK(!should_skip_dlssg_cloth_repair(false, false, false));
        CHECK(!should_skip_dlssg_cloth_repair(false, false, true));
        CHECK(!should_skip_dlssg_cloth_repair(false, true, false));
        CHECK(!should_skip_dlssg_cloth_repair(false, true, true));
        CHECK(should_skip_dlssg_cloth_repair(true, false, false));
        CHECK(should_skip_dlssg_cloth_repair(true, false, true));
        CHECK(!should_skip_dlssg_cloth_repair(true, true, false));
        CHECK(should_skip_dlssg_cloth_repair(true, true, true));
    }

    // 2026-12-25：compute_cloth_apply_dispatch_groups 边界（[32,8,1] 每线程 4px，x 组宽 128）。
    {
        CHECK(!compute_cloth_apply_dispatch_groups(0u, 1080u).valid);
        CHECK(!compute_cloth_apply_dispatch_groups(1920u, 0u).valid);
        CHECK(!compute_cloth_apply_dispatch_groups(65535u * 4u + 1u, 1080u).valid);
        CHECK(!compute_cloth_apply_dispatch_groups(1920u, 65535u * 4u + 1u).valid);

        const ClothApplyDispatchGroups g1 = compute_cloth_apply_dispatch_groups(1u, 1u);
        CHECK(g1.valid);
        CHECK_EQ(g1.gx, 1u);
        CHECK_EQ(g1.gy, 1u);

        const ClothApplyDispatchGroups g128 = compute_cloth_apply_dispatch_groups(128u, 8u);
        CHECK(g128.valid);
        CHECK_EQ(g128.gx, 1u);
        CHECK_EQ(g128.gy, 1u);

        const ClothApplyDispatchGroups g129 = compute_cloth_apply_dispatch_groups(129u, 9u);
        CHECK(g129.valid);
        CHECK_EQ(g129.gx, 2u);
        CHECK_EQ(g129.gy, 2u);

        const ClothApplyDispatchGroups g1080 = compute_cloth_apply_dispatch_groups(1920u, 1080u);
        CHECK(g1080.valid);
        CHECK_EQ(g1080.gx, 15u);
        CHECK_EQ(g1080.gy, 135u);

        const ClothApplyDispatchGroups g4k = compute_cloth_apply_dispatch_groups(3840u, 2160u);
        CHECK(g4k.valid);
        CHECK_EQ(g4k.gx, 30u);
        CHECK_EQ(g4k.gy, 270u);

        const ClothApplyDispatchGroups gmax =
            compute_cloth_apply_dispatch_groups(65535u * 4u, 65535u * 4u);
        CHECK(gmax.valid);
        CHECK_EQ(gmax.gx, 2048u);
        CHECK_EQ(gmax.gy, 32768u);
    }

    // 2026-12-25：compute_cloth_seed_dispatch_groups（[32,4,1] 4 线程/格，覆盖 8×4）边界。
    {
        CHECK(!compute_cloth_seed_dispatch_groups(0u, 540u).valid);
        CHECK(!compute_cloth_seed_dispatch_groups(960u, 0u).valid);
        CHECK(!compute_cloth_seed_dispatch_groups(65536u, 540u).valid);
        CHECK(!compute_cloth_seed_dispatch_groups(960u, 65536u).valid);

        const ClothApplyDispatchGroups g1 = compute_cloth_seed_dispatch_groups(1u, 1u);
        CHECK(g1.valid);
        CHECK_EQ(g1.gx, 1u);
        CHECK_EQ(g1.gy, 1u);

        const ClothApplyDispatchGroups g_aligned = compute_cloth_seed_dispatch_groups(8u, 4u);
        CHECK(g_aligned.valid);
        CHECK_EQ(g_aligned.gx, 1u);
        CHECK_EQ(g_aligned.gy, 1u);

        const ClothApplyDispatchGroups g_unaligned = compute_cloth_seed_dispatch_groups(9u, 5u);
        CHECK(g_unaligned.valid);
        CHECK_EQ(g_unaligned.gx, 2u);
        CHECK_EQ(g_unaligned.gy, 2u);

        const ClothApplyDispatchGroups g4k = compute_cloth_seed_dispatch_groups(960u, 540u);
        CHECK(g4k.valid);
        CHECK_EQ(g4k.gx, 120u);
        CHECK_EQ(g4k.gy, 135u);

        const ClothApplyDispatchGroups g_odd = compute_cloth_seed_dispatch_groups(481u, 271u);
        CHECK(g_odd.valid);
        CHECK_EQ(g_odd.gx, 61u);
        CHECK_EQ(g_odd.gy, 68u);

        const ClothApplyDispatchGroups gmax =
            compute_cloth_seed_dispatch_groups(65535u, 65535u);
        CHECK(gmax.valid);
        CHECK_EQ(gmax.gx, 8192u);
        CHECK_EQ(gmax.gy, 16384u);
    }

    // 2026-12-25：compute_cloth_jfa_dispatch_groups（[32,4,1] 2px/thread，覆盖 64×4）边界。
    {
        CHECK(!compute_cloth_jfa_dispatch_groups(0u, 540u).valid);
        CHECK(!compute_cloth_jfa_dispatch_groups(960u, 0u).valid);
        CHECK(!compute_cloth_jfa_dispatch_groups(65536u, 540u).valid);
        CHECK(!compute_cloth_jfa_dispatch_groups(960u, 65536u).valid);

        const ClothApplyDispatchGroups g1 = compute_cloth_jfa_dispatch_groups(1u, 1u);
        CHECK(g1.valid);
        CHECK_EQ(g1.gx, 1u);
        CHECK_EQ(g1.gy, 1u);

        const ClothApplyDispatchGroups g_aligned = compute_cloth_jfa_dispatch_groups(64u, 4u);
        CHECK(g_aligned.valid);
        CHECK_EQ(g_aligned.gx, 1u);
        CHECK_EQ(g_aligned.gy, 1u);

        const ClothApplyDispatchGroups g_unaligned = compute_cloth_jfa_dispatch_groups(65u, 5u);
        CHECK(g_unaligned.valid);
        CHECK_EQ(g_unaligned.gx, 2u);
        CHECK_EQ(g_unaligned.gy, 2u);

        const ClothApplyDispatchGroups g4k = compute_cloth_jfa_dispatch_groups(960u, 540u);
        CHECK(g4k.valid);
        CHECK_EQ(g4k.gx, 15u);
        CHECK_EQ(g4k.gy, 135u);

        const ClothApplyDispatchGroups g_odd = compute_cloth_jfa_dispatch_groups(481u, 271u);
        CHECK(g_odd.valid);
        CHECK_EQ(g_odd.gx, 8u);
        CHECK_EQ(g_odd.gy, 68u);

        const ClothApplyDispatchGroups gmax =
            compute_cloth_jfa_dispatch_groups(65535u, 65535u);
        CHECK(gmax.valid);
        CHECK_EQ(gmax.gx, 1024u);
        CHECK_EQ(gmax.gy, 16384u);
    }

    // 2026-12-25：pack_cloth_apply_dequant_cb 布局、对齐、逐元素复制与 nullptr 防护。
    {
        CHECK_EQ(sizeof(ClothApplyDequantCb), 80u);
        CHECK_EQ(alignof(ClothApplyDequantCb), 16u);

        float mat[16] {};
        for (int i = 0; i < 16; ++i)
            mat[i] = static_cast<float>(i) * 0.25f - 1.5f;
        const ClothApplyDequantCb cb = pack_cloth_apply_dequant_cb(mat, 1936u);
        for (int i = 0; i < 16; ++i)
            CHECK(cb.clip_to_prev_clip[i] == mat[i]);
        CHECK_EQ(cb.max_radius_sq, 1936u);
        CHECK_EQ(cb.pad0, 0u);
        CHECK_EQ(cb.pad1, 0u);
        CHECK_EQ(cb.pad2, 0u);

        const ClothApplyDequantCb cb_null = pack_cloth_apply_dequant_cb(nullptr, 576u);
        for (int i = 0; i < 16; ++i)
            CHECK(cb_null.clip_to_prev_clip[i] == 0.0f);
        CHECK_EQ(cb_null.max_radius_sq, 576u);
        CHECK_EQ(cb_null.pad0, 0u);
        CHECK_EQ(cb_null.pad1, 0u);
        CHECK_EQ(cb_null.pad2, 0u);
    }
}

// 2027-01-02（角色界面进入/退出）：覆盖选举来源、同帧交还、配对保持及独立的派发代次门。
void test_p1_ngx_return()
{
    using namespace fb_family_takeover;
    const P1Choice a { 11, 200, 1, 100 }, b { 22, 100, 2, 99 };
    const auto pick = p1_effective_pick(true, 0);
    CHECK_EQ(pick, 2u);
    CHECK_EQ(p1_effective_pick(false, 0), 0u);
    CHECK_EQ(p1_effective_pick(true, 1), 1u);
    CHECK_EQ(p1_effective_pick(false, 1), 1u);
    CHECK_EQ(p1_effective_pick(true, 2), 2u);
    CHECK_EQ(p1_effective_pick(false, 2), 2u);
    CHECK(b.beats(a, pick) && !a.beats(b, pick));
    CHECK(a.beats(b, 1) && !b.beats(a, 1));
    P1Choice larger = b;
    larger.area = a.area + 1;
    CHECK(larger.beats(a, 0) && !larger.beats(a, 1));
    larger.area = a.area;
    CHECK(a.beats(larger, 0) && !larger.beats(a, 0));

    // A 在 P-2 交出接管权，P-1 仅 B，P 的首个 draw 带 A 的新 token（此前不在 live 中）。
    const P1ReturnFacts base { true, false, true, pick, 2, a.present, b.instance, 1, 98, 1,
                               2, 0, 1, a.instance, a.instance, 81, 80, 0, 0 };
    const auto refused = [&](P1ReturnFacts f, P1Choice natural, P1Choice self)
    {
        P1ReturnMark mark {};
        std::uint64_t until = 900;
        const auto before = natural;
        return !p1_apply_return(f, self, natural, mark, until) && natural.instance == before.instance &&
               mark.epoch == 0 && until == 900;
    };
    auto f = base;
    f.ngx = false; CHECK(refused(f, b, a));
    f = base; f.pick = 1; CHECK(refused(f, b, a));
    f = base; f.sticky = true; CHECK(refused(f, b, a));
    f = base; f.live = 3; CHECK(refused(f, b, a));
    f = base; f.live = 1; CHECK(refused(f, b, a));
    f = base; f.self_order = 2; CHECK(refused(f, b, a));
    f = base; f.self_prev = 99; CHECK(refused(f, b, a)); // 进入的第二个重叠帧，A 也在 P-1
    f = base; f.self_prev = 0; CHECK(refused(f, b, a));
    f = base; f.self_prev = 101; CHECK(refused(f, b, a));
    f = base; f.epoch = 0; CHECK(refused(f, b, a));
    f = base; f.leaves = 0; CHECK(refused(f, b, a));
    f = base; f.current = a.instance; CHECK(refused(f, b, a));
    f = base; f.first_this_epoch = false; CHECK(refused(f, b, a));
    f = base; f.generation = 0; CHECK(refused(f, b, a));
    f = base; f.generation = f.last_gen; CHECK(refused(f, b, a));
    f = base; f.matched = b.instance; CHECK(refused(f, b, a));
    f = base; f.token_instance = b.instance; CHECK(refused(f, b, a));
    f = base; f.path = 3; CHECK(refused(f, b, a));
    f = base; f.path = 0; CHECK(refused(f, b, a));
    f = base; f.ghost_tokens = 0; CHECK(refused(f, b, a));
    f = base; f.live_tokens = 1; CHECK(refused(f, b, a)); // 一活一隐，无同源正证
    f.input_color = 8; f.claim_color = 9; CHECK(refused(f, b, a));
    f = base; f.ghost_tokens = 2; CHECK(refused(f, b, a));
    P1Choice other = b;
    other.present = 0; CHECK(refused(base, other, a));
    other.present = 98; CHECK(refused(base, other, a));
    other.present = 100; CHECK(refused(base, other, a));
    other.present = 101; CHECK(refused(base, other, a));
    other = b; other.seq = a.seq; CHECK(refused(base, other, a));
    auto self = a;
    self.seq = b.seq + 1; CHECK(refused(base, b, self));
    self.seq = 0; CHECK(refused(base, b, self));

    // 从后端和配置得到排序，再将自然胜者传给回归判据，最后检查窗口与派发资格。
    auto winner = b.beats(a, pick) ? b : a;
    P1ReturnMark mark {};
    std::uint64_t until = 900;
    CHECK(p1_apply_return(base, a, winner, mark, until));
    CHECK(winner.instance == a.instance && winner.area == a.area && winner.seq == a.seq);
    CHECK(mark.epoch == a.present && mark.other_seq == b.seq);
    CHECK(winner.instance == base.matched && until == 0 && p1_fresh_generation(base.generation, base.last_gen));
    f = base;
    f.current = winner.instance;
    f.first_this_epoch = false;
    f.path = 3;
    f.last_gen = base.generation;
    f.generation = f.token_instance = 0;
    winner = b;
    CHECK(p1_apply_return(f, a, winner, mark, until) && winner.instance == a.instance);
    CHECK(!p1_fresh_generation(f.generation, f.last_gen) && !p1_fresh_generation(base.generation, f.last_gen));
    winner = b;
    CHECK(refused(f, b, a)); // 淘汰后即使同地址也没有交还记录
    auto stale = mark;
    --stale.epoch;
    CHECK(!p1_apply_return(f, a, winner, stale, until));
    stale = mark;
    ++stale.other_seq;
    CHECK(!p1_apply_return(f, a, winner, stale, until));
    f.current = b.instance;
    CHECK(!p1_apply_return(f, a, winner, mark, until));
    f.current = a.instance;
    winner.present = a.present;
    CHECK(!p1_apply_return(f, a, winner, mark, until) && winner.instance == b.instance); // B 本帧晚到

    // B 快速重入即便自然胜出，也不能绕过 B 自己的原生保护窗。
    auto late_b = winner;
    f = base;
    f.matched = f.token_instance = late_b.instance;
    f.current = a.instance;
    CHECK(refused(f, winner, late_b));
    winner = b;
    f = base; f.live_tokens = 1; f.input_color = f.claim_color = 9;
    CHECK(p1_apply_return(f, a, winner, mark, until)); // 竞争有正证
    winner = b;
    f = base; f.path = 1; f.ghost_tokens = 0;
    CHECK(p1_apply_return(f, a, winner, mark, until)); // 已有输出归属，不依赖 bootstrap 计数
}

// 2026-12-23（P1 多实例活性改用 Present 帧级 + 同帧次序交棒）：纯函数判据边界全覆盖。
void test_p1_present_liveness()
{
    using fb_family_takeover::P1LivenessInput;
    using fb_family_takeover::p1_candidate_is_live;

    // 基线：落后 1 个 Present 帧、墙钟 50 ms、次序相反（候选晚于当前实例上一帧）
    // ⇒ 保留 1 帧迟滞，判活跃。
    const auto base = []() {
        P1LivenessInput in {};
        in.now_ms = 10000;
        in.live_ms = 200;
        in.stale_cap_ms = 2000;
        in.cur_present = 100;
        in.cand_last_seen_ms = 9950;
        in.cand_last_present = 99;
        in.cand_last_order = 2;
        in.self_prev_present = 99;
        in.self_prev_order = 1;
        in.has_self_order = true;
        in.cand_is_current_taker = true;
        return in;
    };

    CHECK(p1_candidate_is_live(base()));

    // 1) 从未匹配 / 时间戳在未来 ⇒ 不活跃。
    {
        P1LivenessInput in = base();
        in.cand_last_seen_ms = 0;
        CHECK(!p1_candidate_is_live(in));

        in = base();
        in.cand_last_seen_ms = in.now_ms + 1;
        CHECK(!p1_candidate_is_live(in));
    }

    // 2) 无 Present 计数或计数回退 ⇒ 回落 200 ms 墙钟（200 保活 / 201 过期）。
    {
        P1LivenessInput in = base();
        in.cur_present = 0;
        in.cand_last_seen_ms = in.now_ms - 200;
        CHECK(p1_candidate_is_live(in));
        in.cand_last_seen_ms = in.now_ms - 201;
        CHECK(!p1_candidate_is_live(in));
    }
    {
        P1LivenessInput in = base();
        in.cand_last_present = 0;
        in.cand_last_seen_ms = in.now_ms - 200;
        CHECK(p1_candidate_is_live(in));
        in.cand_last_seen_ms = in.now_ms - 201;
        CHECK(!p1_candidate_is_live(in));
    }
    {
        P1LivenessInput in = base();
        in.cur_present = 98;
        in.cand_last_present = 99; // 计数回退（防御）
        in.cand_last_seen_ms = in.now_ms - 200;
        CHECK(p1_candidate_is_live(in));
        in.cand_last_seen_ms = in.now_ms - 201;
        CHECK(!p1_candidate_is_live(in));
    }

    // 3) 帧差 == 0（本帧已出现）⇒ 直接活跃；即使墙钟超过 stale_cap_ms、
    //    且同帧次序条件看似不利，也不受影响。
    {
        P1LivenessInput in = base();
        in.cur_present = 100;
        in.cand_last_present = 100;
        CHECK(p1_candidate_is_live(in));

        in.cand_last_seen_ms = in.now_ms - 5000; // wall_age > stale_cap_ms
        in.has_self_order = true;
        in.cand_is_current_taker = true;
        in.cand_last_order = 1;
        in.self_prev_order = 2; // 次序条件若生效会判失活，但 diff==0 不受影响
        CHECK(p1_candidate_is_live(in));
    }

    // 4) 帧差 == 1 的 stale_cap_ms 边界（2000 保活 / 2001 过期）。
    {
        P1LivenessInput in = base();
        in.cand_last_seen_ms = in.now_ms - 2000;
        CHECK(p1_candidate_is_live(in));
        in.cand_last_seen_ms = in.now_ms - 2001;
        CHECK(!p1_candidate_is_live(in));
    }

    // 5) 帧差 > 1（已错过完成帧）⇒ 直接失活，即使墙钟很小。
    {
        P1LivenessInput in = base();
        in.cur_present = 101;
        in.cand_last_present = 99; // diff == 2
        in.cand_last_seen_ms = in.now_ms;
        CHECK(!p1_candidate_is_live(in));
    }

    // 6) 同帧次序 0 帧交棒：上一帧候选早于当前实例绘制、候选本帧尚未出现、
    //    候选为当前接管者且当前实例已出现 ⇒ 判失活。
    {
        P1LivenessInput in = base();
        in.cand_last_order = 1;
        in.self_prev_order = 2;
        CHECK(!p1_candidate_is_live(in));

        // 任一条件不成立都必须保持活跃（不误交棒）。
        in = base();
        in.cand_last_order = 3;
        in.self_prev_order = 2; // 候选晚于当前实例
        CHECK(p1_candidate_is_live(in));

        in = base();
        in.cand_last_order = 0; // 候选次序未知
        in.self_prev_order = 2;
        CHECK(p1_candidate_is_live(in));

        in = base();
        in.cand_last_order = 1;
        in.self_prev_order = 0; // 当前实例次序未知
        CHECK(p1_candidate_is_live(in));

        in = base();
        in.cand_last_order = 1;
        in.self_prev_order = 2;
        in.self_prev_present = 98; // 不同帧的次序不可比
        CHECK(p1_candidate_is_live(in));

        in = base();
        in.cand_last_order = 1;
        in.self_prev_order = 2;
        in.cand_is_current_taker = false; // 候选不是当前接管者
        CHECK(p1_candidate_is_live(in));

        in = base();
        in.cand_last_order = 1;
        in.self_prev_order = 2;
        in.has_self_order = false; // 无 self 上下文
        CHECK(p1_candidate_is_live(in));
    }

    // 7) 缺省构造（全部取默认值）：从未匹配 ⇒ 不活跃；现场会话且无 Present 计数 ⇒
    //    以默认 live_ms=200 回落墙钟（200 保活 / 201 过期）。
    {
        const P1LivenessInput defaults {};
        CHECK(!p1_candidate_is_live(defaults));

        P1LivenessInput in {};
        in.now_ms = 5000;
        in.cand_last_seen_ms = 4800;
        CHECK(p1_candidate_is_live(in));
        in.cand_last_seen_ms = 4799;
        CHECK(!p1_candidate_is_live(in));
    }
}

// 2026-12-24（重叠期 passthrough 输出备选）：UiExpectedOutputs 纯逻辑判据边界全覆盖。
void test_ui_expected_outputs()
{
    using ngx_dlssg::UiExpectedOutputs;

    int a = 0;
    int b = 0;
    int c = 0;
    int x = 0;
    int y = 0;

    // 1) 默认构造：无主/备选，nullptr 恒不匹配，任意指针不匹配。
    {
        UiExpectedOutputs out {};
        CHECK(!out.any());
        CHECK(!out.matches(nullptr));
        CHECK(!out.matches(&a));
        CHECK_EQ(out.alt_count, 0u);
        CHECK(out.primary == nullptr);
    }

    // 2) set_primary：匹配主指针、不匹配无关指针/nullptr；set_primary(nullptr) 仅清主指针。
    {
        UiExpectedOutputs out {};
        out.set_primary(&a);
        CHECK(out.any());
        CHECK(out.matches(&a));
        CHECK(!out.matches(&b));
        CHECK(!out.matches(nullptr));
        CHECK_EQ(out.alt_count, 0u);

        out.set_primary(nullptr);
        CHECK(!out.any());
        CHECK(!out.matches(&a));
        CHECK(!out.matches(nullptr));
        CHECK(out.primary == nullptr);
    }

    // 3) add_alt：同时接受主/备选；无主指针仅备选时 any() 为真且只匹配备选；
    //    set_primary(nullptr) 仅清主指针、保留已有备选。
    {
        UiExpectedOutputs out {};
        out.set_primary(&a);
        out.add_alt(&b);
        CHECK(out.matches(&a));
        CHECK(out.matches(&b));
        CHECK(!out.matches(&c));
        CHECK_EQ(out.alt_count, 1u);

        UiExpectedOutputs alts_only {};
        alts_only.add_alt(&b);
        CHECK(alts_only.any());
        CHECK(alts_only.primary == nullptr);
        CHECK(alts_only.matches(&b));
        CHECK(!alts_only.matches(&a));
        CHECK(!alts_only.matches(nullptr));
        CHECK_EQ(alts_only.alt_count, 1u);

        UiExpectedOutputs keep_alts {};
        keep_alts.set_primary(&a);
        keep_alts.add_alt(&b);
        keep_alts.set_primary(nullptr);
        CHECK(keep_alts.any());
        CHECK(!keep_alts.matches(&a));
        CHECK(keep_alts.matches(&b));
        CHECK_EQ(keep_alts.alt_count, 1u);
    }

    // 4) add_alt 忽略 nullptr、主指针重复、备选重复（alt_count 不增）。
    {
        UiExpectedOutputs out {};
        out.set_primary(&a);
        out.add_alt(nullptr);
        CHECK_EQ(out.alt_count, 0u);
        out.add_alt(&a);
        CHECK_EQ(out.alt_count, 0u);

        out.add_alt(&b);
        CHECK_EQ(out.alt_count, 1u);
        out.add_alt(&b);
        CHECK_EQ(out.alt_count, 1u);
        out.add_alt(nullptr);
        CHECK_EQ(out.alt_count, 1u);
        CHECK(out.matches(&a));
        CHECK(out.matches(&b));
        CHECK(!out.matches(&c));
    }

    // 5) 槽上限 kMaxAlts：满槽后加第 kMaxAlts+1 个被忽略；满槽重复插入已有项不增计数。
    {
        int slots[UiExpectedOutputs::kMaxAlts + 1] = {};
        UiExpectedOutputs out {};
        for (std::size_t i = 0; i < UiExpectedOutputs::kMaxAlts; ++i)
        {
            out.add_alt(&slots[i]);
            CHECK_EQ(out.alt_count, i + 1);
        }
        CHECK_EQ(out.alt_count, UiExpectedOutputs::kMaxAlts);
        CHECK(!out.matches(&slots[UiExpectedOutputs::kMaxAlts]));
        out.add_alt(&slots[UiExpectedOutputs::kMaxAlts]);
        CHECK_EQ(out.alt_count, UiExpectedOutputs::kMaxAlts);
        CHECK(!out.matches(&slots[UiExpectedOutputs::kMaxAlts]));
        for (std::size_t i = 0; i < UiExpectedOutputs::kMaxAlts; ++i)
            CHECK(out.matches(&slots[i]));
        out.add_alt(&slots[0]);
        CHECK_EQ(out.alt_count, UiExpectedOutputs::kMaxAlts);
    }

    // 6) 反向顺序：先 add_alt(&x) 再 set_primary(&y)（同帧 passthrough 先于 submit）；
    //    set_primary(&c) 仅改主指针、保留已有备选。
    {
        UiExpectedOutputs out {};
        out.add_alt(&x);
        out.set_primary(&y);
        CHECK(out.matches(&x));
        CHECK(out.matches(&y));
        CHECK_EQ(out.alt_count, 1u);

        out.set_primary(&c);
        CHECK(out.matches(&c));
        CHECK(out.matches(&x));
        CHECK(!out.matches(&y));
        CHECK_EQ(out.alt_count, 1u);
    }

    // 7) 整体复制快照（复制构造与默认构造后赋值，对应锁内快照锁外比较）：
    //    修改/清空源后快照保持原匹配结果与原 alt_count。
    {
        UiExpectedOutputs src {};
        src.set_primary(&a);
        src.add_alt(&b);
        src.add_alt(&c);

        UiExpectedOutputs snap = src;
        UiExpectedOutputs snap2 {};
        snap2 = src;

        src.clear_all();
        src.add_alt(&x);
        CHECK(!src.matches(&a));
        CHECK(src.matches(&x));
        CHECK_EQ(src.alt_count, 1u);

        CHECK(snap.matches(&a));
        CHECK(snap.matches(&b));
        CHECK(snap.matches(&c));
        CHECK(!snap.matches(&x));
        CHECK(!snap.matches(nullptr));
        CHECK_EQ(snap.alt_count, 2u);

        CHECK(snap2.matches(&a));
        CHECK(snap2.matches(&b));
        CHECK(snap2.matches(&c));
        CHECK(!snap2.matches(&x));
        CHECK(!snap2.matches(nullptr));
        CHECK_EQ(snap2.alt_count, 2u);
    }

    // 8) clear_alts：保留主指针、清空全部备选槽与计数。
    {
        UiExpectedOutputs out {};
        out.set_primary(&a);
        out.add_alt(&b);
        out.add_alt(&c);
        out.clear_alts();
        CHECK(out.matches(&a));
        CHECK(!out.matches(&b));
        CHECK(!out.matches(&c));
        CHECK(!out.matches(nullptr));
        CHECK(out.any());
        CHECK_EQ(out.alt_count, 0u);
    }

    // 9) clear_primary：仅清主指针、保留备选。
    {
        UiExpectedOutputs out {};
        out.set_primary(&a);
        out.add_alt(&b);
        out.clear_primary();
        CHECK(out.primary == nullptr);
        CHECK(!out.matches(&a));
        CHECK(out.matches(&b));
        CHECK(out.any());
        CHECK_EQ(out.alt_count, 1u);
    }

    // 10) clear_all：主/备选全部清空，!any() 且均不匹配。
    {
        UiExpectedOutputs out {};
        out.set_primary(&a);
        out.add_alt(&b);
        out.clear_all();
        CHECK(!out.any());
        CHECK(!out.matches(nullptr));
        CHECK(!out.matches(&a));
        CHECK(!out.matches(&b));
        CHECK_EQ(out.alt_count, 0u);
        CHECK(out.primary == nullptr);
    }

    // 2027-01-02（同帧双路 SR）：第二路只扩展匹配范围，不能替换首路或占用重复槽位。
    {
        UiExpectedOutputs out {};
        out.add_alt(&x);
        out.set_primary(&a);
        out.add_duplicate_output(&b, 1920, 1080, 1920, 1080, true, true);
        CHECK(out.primary == &a && out.matches(&x) && out.matches(&b));
        out.add_duplicate_output(&a, 1920, 1080, 1920, 1080, true, true);
        out.add_duplicate_output(&b, 1920, 1080, 1920, 1080, true, true);
        CHECK_EQ(out.alt_count, 2u);
        out.clear_all();
        out.set_primary(&c);
        CHECK(!out.matches(&a) && !out.matches(&x) && !out.matches(&b));
    }

    // 锁外判定后可能已解除武装或结束当帧；原生备选也可能早于首路到达。
    {
        UiExpectedOutputs out {};
        out.add_duplicate_output(&b, 1920, 1080, 1920, 1080, true, true);
        CHECK(!out.any());
        out.add_alt(&x);
        out.add_duplicate_output(&b, 1920, 1080, 1920, 1080, true, true);
        CHECK(out.matches(&x) && !out.matches(&b) && out.primary == nullptr);
    }
    {
        const auto rejected = [&](const void *ptr, std::uint32_t w, std::uint32_t h,
                                  std::uint32_t expected_w, std::uint32_t expected_h, bool accepted, bool armed)
        {
            UiExpectedOutputs out {};
            out.set_primary(&a);
            out.add_duplicate_output(ptr, w, h, expected_w, expected_h, accepted, armed);
            return out.primary == &a && out.alt_count == 0u;
        };
        CHECK(rejected(nullptr, 1920, 1080, 1920, 1080, true, true));
        CHECK(rejected(&b, 1920, 1080, 1920, 1080, false, true));
        CHECK(rejected(&b, 1920, 1080, 1920, 1080, true, false));
        CHECK(rejected(&b, 1919, 1080, 1920, 1080, true, true));
        CHECK(rejected(&b, 1920, 1081, 1920, 1080, true, true));
        CHECK(rejected(&b, 0, 1080, 0, 1080, true, true));
        CHECK(rejected(&b, 1920, 0, 1920, 0, true, true));
    }
    {
        UiExpectedOutputs out {};
        int slots[UiExpectedOutputs::kMaxAlts] = {};
        out.set_primary(&a);
        for (int &slot : slots)
            out.add_duplicate_output(&slot, 1920, 1080, 1920, 1080, true, true);
        out.add_duplicate_output(&b, 1920, 1080, 1920, 1080, true, true);
        CHECK_EQ(out.alt_count, UiExpectedOutputs::kMaxAlts);
        CHECK(out.primary == &a && !out.matches(&b));
        for (int &slot : slots)
            CHECK(out.matches(&slot));
    }
}

// 2026-12-25（DLSS SR 静态世界 FP32 运动矢量去量化）：纯逻辑单测。
void test_is_identity_reprojection()
{
    using namespace ngx_dlssg;

    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float pinf = std::numeric_limits<float>::infinity();

    float id[16] {};
    id[0] = 1.0f; id[5] = 1.0f; id[10] = 1.0f; id[15] = 1.0f;
    CHECK(is_identity_reprojection(id));
    CHECK(!is_identity_reprojection(nullptr));

    // 5e-7 <= 1e-6 视为单位阵；2e-6 > 1e-6 视为非单位阵。
    float within[16] {};
    std::memcpy(within, id, sizeof(id));
    within[0] = 1.0f + 5e-7f;
    CHECK(is_identity_reprojection(within));

    float beyond[16] {};
    std::memcpy(beyond, id, sizeof(id));
    beyond[15] = 1.0f - 2e-6f;
    CHECK(!is_identity_reprojection(beyond));

    float offdiag[16] {};
    std::memcpy(offdiag, id, sizeof(id));
    offdiag[12] = 2e-6f;
    CHECK(!is_identity_reprojection(offdiag));

    float has_nan[16] {};
    std::memcpy(has_nan, id, sizeof(id));
    has_nan[3] = qnan;
    CHECK(!is_identity_reprojection(has_nan));

    float has_inf[16] {};
    std::memcpy(has_inf, id, sizeof(id));
    has_inf[7] = pinf;
    CHECK(!is_identity_reprojection(has_inf));
}

void test_dequantize_static_upscale_mv_pixel()
{
    using namespace ngx_dlssg;

    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float pinf = std::numeric_limits<float>::infinity();

    auto make_clip_to_prev = [](float cmvx, float cmvy, float m[16])
    {
        std::memset(m, 0, sizeof(float) * 16u);
        m[0] = 1.0f;
        m[5] = 1.0f;
        m[10] = 1.0f;
        m[12] = 2.0f * cmvx;
        m[13] = -2.0f * cmvy;
        m[15] = 1.0f;
    };

    const float kW = 1920.0f;
    const float kH = 1080.0f;
    const float kZ = 0.5f;

    // 1) 静止镜头门控：cam_px <= 0.05 时 cam_gate == 0，微运动必须原样保留。
    {
        float m[16] {};
        make_clip_to_prev(0.02f / kW, 0.0f, m); // 0.02 px < 0.05 px
        const float raw_x = 0.0005f;
        const float raw_y = -0.0003f;
        const MvDequantOut r =
            dequantize_static_upscale_mv_pixel(100.0f, 200.0f, kZ, raw_x, raw_y, m, kW, kH);
        CHECK(!r.replaced);
        CHECK(r.x == raw_x);
        CHECK(r.y == raw_y);
    }

    // 2) 底向上 Y 映射与 Y 符号往返验证：使用含 Y 缩放的透视/剪切项区分 y_top 与 y_bottom。
    {
        float m[16] {};
        std::memset(m, 0, sizeof(float) * 16u);
        m[0] = 1.0f;
        m[5] = 1.05f; // 非 1 缩放，使得 y_top 与 y_bottom 产生相反符号的 cam_mv.y
        m[10] = 1.0f;
        m[12] = 0.08f; // cam_mv.x = 0.04
        m[15] = 1.0f;
        const float px = 960.0f;
        const float py_bottom = 100.0f; // 对应 y_top = 979
        const double y_top = (static_cast<double>(kH) - 1.0) - static_cast<double>(py_bottom);
        const double uv_y = (y_top + 0.5) / static_cast<double>(kH);
        const double cur_ndc_y = 1.0 - uv_y * 2.0;
        const double prev_uv_y = 0.5 - (cur_ndc_y * 1.05) * 0.5;
        const float expected_cam_top_y = static_cast<float>(prev_uv_y - uv_y);
        const float raw_y = -expected_cam_top_y; // 共享缓冲 Y 符号相反
        const float q1 = 4.0f * std::sqrt(0.04f) / 1023.0f;
        const float raw_x = 0.04f + 0.5f * q1;
        const MvDequantOut r =
            dequantize_static_upscale_mv_pixel(px, py_bottom, kZ, raw_x, raw_y, m, kW, kH);
        CHECK(r.replaced);
        CHECK(std::fabs(r.x - 0.04f) < 1e-5f);
        CHECK(std::fabs(r.y - (-expected_cam_top_y)) < 1e-5f);
        // 若误用 y_bottom 而非 y_top，expected_cam_top_y 会反号（误差极大），此处确保符号正确。
        CHECK(expected_cam_top_y * r.y < 0.0f);
    }

    // 3) 运动镜头静态像素：落在误差带内的 raw_mv 被替换为解析 cam_mv（带 Y 符号翻转）。
    {
        float m[16] {};
        make_clip_to_prev(0.04f, 0.02f, m);
        const float q1 = 4.0f * std::sqrt(0.04f) / 1023.0f;
        const float raw_x = 0.04f + 0.7f * q1;
        const float raw_y = -(0.02f + 0.5f * q1);
        const MvDequantOut r =
            dequantize_static_upscale_mv_pixel(500.0f, 300.0f, kZ, raw_x, raw_y, m, kW, kH);
        CHECK(r.replaced);
        CHECK(std::fabs(r.x - 0.04f) < 1e-5f);
        CHECK(std::fabs(r.y - (-0.02f)) < 1e-5f);
    }

    // 4) 运动镜头动态像素：偏差远超 1.75*q1 + 0.75/dim，必须原样保留。
    {
        float m[16] {};
        make_clip_to_prev(0.04f, 0.02f, m);
        const float q1 = 4.0f * std::sqrt(0.04f) / 1023.0f;
        const float raw_x = 0.04f + 10.0f * q1;
        const float raw_y = -(0.02f - 10.0f * q1);
        const MvDequantOut r =
            dequantize_static_upscale_mv_pixel(500.0f, 300.0f, kZ, raw_x, raw_y, m, kW, kH);
        CHECK(!r.replaced);
        CHECK(r.x == raw_x);
        CHECK(r.y == raw_y);
    }

    // 5) fail-open：NaN / Inf / 小 w / 空矩阵 / 零尺寸。
    {
        float m[16] {};
        make_clip_to_prev(0.04f, 0.02f, m);
        const float rx = 0.11f;
        const float ry = -0.22f;

        MvDequantOut r =
            dequantize_static_upscale_mv_pixel(10.0f, 20.0f, qnan, rx, ry, m, kW, kH);
        CHECK(!r.replaced && r.x == rx && r.y == ry);

        r = dequantize_static_upscale_mv_pixel(10.0f, 20.0f, pinf, rx, ry, m, kW, kH);
        CHECK(!r.replaced && r.x == rx && r.y == ry);

        r = dequantize_static_upscale_mv_pixel(10.0f, 20.0f, kZ, qnan, ry, m, kW, kH);
        CHECK(!r.replaced && std::isnan(r.x) && r.y == ry);

        r = dequantize_static_upscale_mv_pixel(10.0f, 20.0f, kZ, rx, pinf, m, kW, kH);
        CHECK(!r.replaced && r.x == rx && std::isinf(r.y));

        r = dequantize_static_upscale_mv_pixel(10.0f, 20.0f, kZ, rx, ry, nullptr, kW, kH);
        CHECK(!r.replaced && r.x == rx && r.y == ry);

        r = dequantize_static_upscale_mv_pixel(10.0f, 20.0f, kZ, rx, ry, m, 0.0f, kH);
        CHECK(!r.replaced && r.x == rx && r.y == ry);

        float m_small_w[16] {};
        make_clip_to_prev(0.04f, 0.02f, m_small_w);
        m_small_w[15] = 1e-6f;
        r = dequantize_static_upscale_mv_pixel(10.0f, 20.0f, kZ, rx, ry, m_small_w, kW, kH);
        CHECK(!r.replaced && r.x == rx && r.y == ry);
    }

    // 6) Issue #38 回归：1080p 低/中速镜头（0.5 / 1.0 / 4.0 / 6.0 px）及 4K（2.0 / 3.0 px）下
    //    真实 10-bit 量化步长 q1_cam_px <= 0.45，cam_gate 必须为 0，即使 raw_mv == cam_mv 也不替换。
    {
        auto q1_cam_px_of = [](float cam_px, float dim) -> double
        {
            const double cmv = static_cast<double>(cam_px) / static_cast<double>(dim);
            const double d_cam = 0.5 * std::sqrt(std::fabs(cmv));
            const double min_d = 1.0 / 1023.0;
            const double q1 = 8.0 * std::fmax(d_cam, min_d) / 1023.0;
            return q1 * static_cast<double>(dim);
        };

        const float speeds_1080p[] = { 0.5f, 1.0f, 4.0f, 6.0f };
        for (float cpx : speeds_1080p)
        {
            CHECK(q1_cam_px_of(cpx, 1920.0f) <= 0.45);
            float m[16] {};
            const float cmv = cpx / 1920.0f;
            make_clip_to_prev(cmv, 0.0f, m);
            const float raw_x = cmv + 0.0001f;
            const float raw_y = 0.0f;
            const MvDequantOut r =
                dequantize_static_upscale_mv_pixel(500.0f, 300.0f, kZ, raw_x, raw_y, m, 1920.0f, 1080.0f);
            CHECK(!r.replaced && r.x == raw_x && r.y == raw_y);
        }

        const float speeds_4k[] = { 2.0f, 3.0f };
        for (float cpx : speeds_4k)
        {
            CHECK(q1_cam_px_of(cpx, 3840.0f) <= 0.45);
            float m[16] {};
            const float cmv = cpx / 3840.0f;
            make_clip_to_prev(cmv, 0.0f, m);
            const float raw_x = cmv + 0.00005f;
            const float raw_y = 0.0f;
            const MvDequantOut r =
                dequantize_static_upscale_mv_pixel(1000.0f, 600.0f, kZ, raw_x, raw_y, m, 3840.0f, 2160.0f);
            CHECK(!r.replaced && r.x == raw_x && r.y == raw_y);
        }
    }

    // 7) 全分辨率（720p / 1080p / 1440p / 4K / 8K）零 MV 随镜角色不变式：
    //    任一轴 q1_cam_px > 0.45 时，raw_mv = (0, 0) 必须原样保留（!r.replaced）。
    {
        struct Res
        {
            float w;
            float h;
        };
        const Res resolutions[] = {
            { 1280.0f, 720.0f },
            { 1920.0f, 1080.0f },
            { 2560.0f, 1440.0f },
            { 3840.0f, 2160.0f },
            { 7680.0f, 4320.0f },
        };
        auto q1_px = [](float cmv, float dim) -> double
        {
            const double d_cam = 0.5 * std::sqrt(std::fabs(static_cast<double>(cmv)));
            const double min_d = 1.0 / 1023.0;
            return (8.0 * std::fmax(d_cam, min_d) / 1023.0) * static_cast<double>(dim);
        };
        for (const Res &res : resolutions)
        {
            // X 轴刚过 0.45 阈值及更高速度；Y 轴同理。
            const float c_min_x = static_cast<float>(((0.45 * 1023.0 / 4.0) * (0.45 * 1023.0 / 4.0)) / res.w);
            const float c_min_y = static_cast<float>(((0.45 * 1023.0 / 4.0) * (0.45 * 1023.0 / 4.0)) / res.h);
            const float x_cases[] = { c_min_x * 1.02f, c_min_x * 4.0f, 0.04f * res.w };
            for (float cpx : x_cases)
            {
                const float cmvx = cpx / res.w;
                CHECK(q1_px(cmvx, res.w) > 0.45);
                float m[16] {};
                make_clip_to_prev(cmvx, 0.0f, m);
                const MvDequantOut r =
                    dequantize_static_upscale_mv_pixel(res.w * 0.5f, res.h * 0.5f, kZ, 0.0f, 0.0f, m, res.w, res.h);
                CHECK(!r.replaced && r.x == 0.0f && r.y == 0.0f);
            }
            const float y_cases[] = { c_min_y * 1.02f, c_min_y * 4.0f, 0.04f * res.h };
            for (float cpy : y_cases)
            {
                const float cmvy = cpy / res.h;
                CHECK(q1_px(cmvy, res.h) > 0.45);
                float m[16] {};
                make_clip_to_prev(0.0f, cmvy, m);
                const MvDequantOut r =
                    dequantize_static_upscale_mv_pixel(res.w * 0.5f, res.h * 0.5f, kZ, 0.0f, 0.0f, m, res.w, res.h);
                CHECK(!r.replaced && r.x == 0.0f && r.y == 0.0f);
            }
        }
    }

    // 8) 静止镜头高速动态物体防误开：cam_px = 0.02 px、大幅 raw_mv 不得把 cam_gate 拉起。
    {
        float m[16] {};
        make_clip_to_prev(0.02f / kW, 0.0f, m);
        const float raw_x = 0.08f;
        const float raw_y = -0.05f;
        const MvDequantOut r =
            dequantize_static_upscale_mv_pixel(500.0f, 300.0f, kZ, raw_x, raw_y, m, kW, kH);
        CHECK(!r.replaced && r.x == raw_x && r.y == raw_y);
    }

    // 9) 角色掩码排除：高速扫视下 b > 0.5 或 NaN 跳过；b = 0.0 / 0.5 正常替换。
    {
        float m[16] {};
        make_clip_to_prev(0.04f, 0.02f, m);
        const float q1 = 4.0f * std::sqrt(0.04f) / 1023.0f;
        const float raw_x = 0.04f + 0.5f * q1;
        const float raw_y = -(0.02f + 0.5f * q1);

        const float skip_masks[] = { 0.51f, 1.0f, qnan };
        for (float mask_b : skip_masks)
        {
            const MvDequantOut r =
                dequantize_static_upscale_mv_pixel(500.0f, 300.0f, kZ, raw_x, raw_y, m, kW, kH, mask_b);
            CHECK(!r.replaced && r.x == raw_x && r.y == raw_y);
        }

        const float allow_masks[] = { 0.0f, 0.5f };
        for (float mask_b : allow_masks)
        {
            const MvDequantOut r =
                dequantize_static_upscale_mv_pixel(500.0f, 300.0f, kZ, raw_x, raw_y, m, kW, kH, mask_b);
            CHECK(r.replaced);
            CHECK(std::fabs(r.x - 0.04f) < 1e-5f);
            CHECK(std::fabs(r.y - (-0.02f)) < 1e-5f);
        }
    }
}

void test_upscale_camera_tracker()
{
    using namespace ngx_dlssg;

    auto make_pose = [](std::uint64_t cam_id, float tx, float ty, float tz,
                        bool ortho = false) -> CameraPoseInput
    {
        CameraPoseInput p {};
        p.valid = true;
        p.orthographic = ortho;
        p.camera_id = cam_id;
        p.fov_v_rad = 1.04719755f; // 60 deg
        p.aspect = 16.0f / 9.0f;
        p.near_z = 0.1f;
        p.far_z = 1000.0f;
        // OpenGL 列主序 w2c：平移分量位于 m12/m13/m14。
        p.w2c[0] = 1.0f;
        p.w2c[5] = 1.0f;
        p.w2c[10] = -1.0f;
        p.w2c[15] = 1.0f;
        p.w2c[12] = tx;
        p.w2c[13] = ty;
        p.w2c[14] = tz;
        return p;
    };

    UpscaleCameraTracker tr;
    float out[16] {};

    // 1) 首帧建基线返回 false。
    CHECK(!tr.step(make_pose(101u, 0.0f, 0.0f, 0.0f), 1920u, 1080u, 1u, false, out));
    CHECK(tr.has_prev);

    // 2) 静止帧（单位重投影）返回 false。
    CHECK(!tr.step(make_pose(101u, 0.0f, 0.0f, 0.0f), 1920u, 1080u, 1u, false, out));

    // 3) 移动帧返回 true 且输出非单位矩阵。
    CHECK(tr.step(make_pose(101u, 1.0f, 0.0f, 0.0f), 1920u, 1080u, 1u, false, out));
    CHECK(!is_identity_reprojection(out));

    // 4) camera_id 切换复位返回 false，下一帧移动可恢复。
    CHECK(!tr.step(make_pose(202u, 2.0f, 0.0f, 0.0f), 1920u, 1080u, 1u, false, out));
    CHECK(tr.step(make_pose(202u, 3.0f, 0.0f, 0.0f), 1920u, 1080u, 1u, false, out));

    // 5) instance_key 切换复位返回 false，下一帧移动可恢复。
    CHECK(!tr.step(make_pose(202u, 4.0f, 0.0f, 0.0f), 1920u, 1080u, 2u, false, out));
    CHECK(tr.step(make_pose(202u, 5.0f, 0.0f, 0.0f), 1920u, 1080u, 2u, false, out));

    // 6) 分辨率 (rw, rh) 切换复位返回 false，下一帧移动可恢复。
    CHECK(!tr.step(make_pose(202u, 6.0f, 0.0f, 0.0f), 2560u, 1440u, 2u, false, out));
    CHECK(tr.step(make_pose(202u, 7.0f, 0.0f, 0.0f), 2560u, 1440u, 2u, false, out));

    // 7) frame_reset 复位返回 false，下一帧移动可恢复。
    CHECK(!tr.step(make_pose(202u, 8.0f, 0.0f, 0.0f), 2560u, 1440u, 2u, true, out));
    CHECK(tr.step(make_pose(202u, 9.0f, 0.0f, 0.0f), 2560u, 1440u, 2u, false, out));

    // 8) 无效 / 正交帧必须清除 has_prev，使随后的首个有效帧不能与陈旧历史重投影。
    CHECK(!tr.step(make_pose(202u, 10.0f, 0.0f, 0.0f, true), 2560u, 1440u, 2u, false, out));
    CHECK(!tr.has_prev);
    CHECK(!tr.step(make_pose(202u, 11.0f, 0.0f, 0.0f), 2560u, 1440u, 2u, false, out));
    CHECK(tr.has_prev);
    CHECK(tr.step(make_pose(202u, 12.0f, 0.0f, 0.0f), 2560u, 1440u, 2u, false, out));

    CameraPoseInput invalid {};
    CHECK(!tr.step(invalid, 2560u, 1440u, 2u, false, out));
    CHECK(!tr.has_prev);
    CHECK(!tr.step(make_pose(202u, 13.0f, 0.0f, 0.0f), 2560u, 1440u, 2u, false, out));

    // 9) 显式 reset 清空所有状态。
    tr.reset();
    CHECK(!tr.has_prev);
    CHECK_EQ(tr.last_instance_key, 0u);
    CHECK_EQ(tr.last_rw, 0u);
    CHECK_EQ(tr.last_rh, 0u);
}

// 2026-12-25（OSD 超分后端与 DLSS-G 热切换协同）：统一提交门控真值表校验。
void test_dlssg_should_submit_frame()
{
    using namespace ngx_dlssg;

    CHECK(dlssg_should_submit_frame(true, false, false, true, false));
    CHECK(!dlssg_should_submit_frame(false, false, false, true, false));
    CHECK(!dlssg_should_submit_frame(true, true, false, true, false));
    CHECK(!dlssg_should_submit_frame(true, false, true, true, false));
    CHECK(!dlssg_should_submit_frame(true, false, false, false, false));
    CHECK(!dlssg_should_submit_frame(true, false, false, true, true));
}

// 2026-12-25（OSD/FPS 浮窗 FG 呈现帧率检测）：clamp_presented_frames 边界校验。
void test_clamp_presented_frames()
{
    using namespace ngx_dlssg;

    CHECK_EQ(clamp_presented_frames(0u), 1u);
    CHECK_EQ(clamp_presented_frames(1u), 1u);
    CHECK_EQ(clamp_presented_frames(2u), 2u);
    CHECK_EQ(clamp_presented_frames(6u), 6u);
    CHECK_EQ(clamp_presented_frames(7u), 6u);
    CHECK_EQ(clamp_presented_frames(std::numeric_limits<std::uint32_t>::max()), 6u);
}

// 2026-12-27（MFG 倍率切换追踪）：expected_presented_for_mode 全模式与边界校验。
void test_expected_presented_for_mode()
{
    using namespace ngx_dlssg;

    CHECK_EQ(expected_presented_for_mode(Mode::Off, 1u), 1u);
    CHECK_EQ(expected_presented_for_mode(Mode::Off, 5u), 1u);
    CHECK_EQ(expected_presented_for_mode(Mode::Dynamic, 1u), 2u);
    CHECK_EQ(expected_presented_for_mode(Mode::Dynamic, 5u), 2u);
    CHECK_EQ(expected_presented_for_mode(Mode::On, 1u), 2u);
    CHECK_EQ(expected_presented_for_mode(Mode::On, 2u), 3u);
    CHECK_EQ(expected_presented_for_mode(Mode::On, 3u), 4u);
    CHECK_EQ(expected_presented_for_mode(Mode::On, 4u), 5u);
    CHECK_EQ(expected_presented_for_mode(Mode::On, 5u), 6u);
    CHECK_EQ(expected_presented_for_mode(Mode::On, 0u), 2u);
    CHECK_EQ(expected_presented_for_mode(Mode::On, 6u), 2u);
    CHECK_EQ(expected_presented_for_mode(Mode::On, std::numeric_limits<std::uint32_t>::max()), 2u);
    CHECK_EQ(expected_presented_for_mode(static_cast<Mode>(99), 3u), 1u);
}

// 2026-12-26（SDR RTV 16 槽指针缓存）：覆盖空态、nullptr 防御、双后缓冲共存、
// 16 槽非后缓冲淘汰、重复 record 不推进游标、互斥覆写、后缓冲指针变化整表失效、clear()。
void test_sdr_rtv_bb_cache()
{
    using ngx_dlssg::SdrRtvBbCache;
    using Lookup = SdrRtvBbCache::Lookup;

    const auto fake_ptr = [](std::uintptr_t v) -> const void * {
        return reinterpret_cast<const void *>(v);
    };
    const void *bb_a = fake_ptr(0x1000u);
    const void *bb_b = fake_ptr(0x2000u);
    const void *bb_rtv0 = fake_ptr(0x3000u);
    const void *bb_rtv1 = fake_ptr(0x3010u);
    const void *bb_rtv2 = fake_ptr(0x3020u);

    // 1) 空态与 nullptr 防御。
    SdrRtvBbCache cache {};
    CHECK(cache.lookup(bb_a, bb_rtv0) == Lookup::Miss);
    CHECK(cache.lookup(bb_a, nullptr) == Lookup::Miss);
    CHECK(cache.lookup(nullptr, bb_rtv0) == Lookup::Miss);
    cache.record(nullptr, bb_rtv0, true);
    cache.record(bb_a, nullptr, true);
    CHECK(cache.lookup(bb_a, bb_rtv0) == Lookup::Miss);

    // 2) 双后缓冲 RTV 视图共存（如 UNORM/SRGB），且 rtv0 == nullptr 不清空已有缓存。
    cache.record(bb_a, bb_rtv0, true);
    cache.record(bb_a, bb_rtv1, true);
    CHECK(cache.lookup(bb_a, bb_rtv0) == Lookup::HitBb);
    CHECK(cache.lookup(bb_a, bb_rtv1) == Lookup::HitBb);
    CHECK(cache.lookup(bb_a, nullptr) == Lookup::Miss);
    CHECK(cache.lookup(bb_a, bb_rtv0) == Lookup::HitBb);
    CHECK(cache.lookup(bb_a, bb_rtv1) == Lookup::HitBb);

    // 3) 重复 record 同一后缓冲 RTV 不推进游标、不挤占另一槽位。
    cache.record(bb_a, bb_rtv0, true);
    cache.record(bb_a, bb_rtv0, true);
    CHECK(cache.lookup(bb_a, bb_rtv0) == Lookup::HitBb);
    CHECK(cache.lookup(bb_a, bb_rtv1) == Lookup::HitBb);
    // 写入第 3 个后缓冲 RTV 时应淘汰最早的 bb_rtv0，保留 bb_rtv1。
    cache.record(bb_a, bb_rtv2, true);
    CHECK(cache.lookup(bb_a, bb_rtv0) == Lookup::Miss);
    CHECK(cache.lookup(bb_a, bb_rtv1) == Lookup::HitBb);
    CHECK(cache.lookup(bb_a, bb_rtv2) == Lookup::HitBb);

    // 4) cur_bb_tex == nullptr 清空整表。
    CHECK(cache.lookup(nullptr, bb_rtv1) == Lookup::Miss);
    CHECK(cache.lookup(bb_a, bb_rtv1) == Lookup::Miss);
    CHECK(cache.lookup(bb_a, bb_rtv2) == Lookup::Miss);

    // 5) 16 槽非后缓冲填满与第 17 槽环形淘汰最早项（第 0 项 Miss，第 1..16 项全 HitNonBb）。
    for (std::size_t i = 0; i < SdrRtvBbCache::kNonBbSlots; ++i)
        cache.record(bb_a, fake_ptr(0x4000u + i * 0x10u), false);
    for (std::size_t i = 0; i < SdrRtvBbCache::kNonBbSlots; ++i)
        CHECK(cache.lookup(bb_a, fake_ptr(0x4000u + i * 0x10u)) == Lookup::HitNonBb);

    // 重复 record 第 0 项不推进游标；随后再插入第 17 项应淘汰第 0 项而非第 1 项。
    cache.record(bb_a, fake_ptr(0x4000u), false);
    cache.record(bb_a, fake_ptr(0x4000u), false);
    CHECK(cache.lookup(bb_a, fake_ptr(0x4000u)) == Lookup::HitNonBb);
    CHECK(cache.lookup(bb_a, fake_ptr(0x4010u)) == Lookup::HitNonBb);

    cache.record(bb_a, fake_ptr(0x4000u + SdrRtvBbCache::kNonBbSlots * 0x10u), false);
    CHECK(cache.lookup(bb_a, fake_ptr(0x4000u)) == Lookup::Miss);
    for (std::size_t i = 1; i <= SdrRtvBbCache::kNonBbSlots; ++i)
        CHECK(cache.lookup(bb_a, fake_ptr(0x4000u + i * 0x10u)) == Lookup::HitNonBb);

    // 6) 同指针 non_bb -> bb 与 bb -> non_bb 互斥覆写（直接检查对侧槽位确保无残留）。
    const void *shared_rtv = fake_ptr(0x4010u);
    CHECK(cache.lookup(bb_a, shared_rtv) == Lookup::HitNonBb);
    cache.record(bb_a, shared_rtv, true);
    CHECK(cache.lookup(bb_a, shared_rtv) == Lookup::HitBb);
    for (std::size_t i = 0; i < SdrRtvBbCache::kNonBbSlots; ++i)
        CHECK(cache.non_bb_rtvs[i] != shared_rtv);
    cache.record(bb_a, shared_rtv, false);
    CHECK(cache.lookup(bb_a, shared_rtv) == Lookup::HitNonBb);
    for (std::size_t i = 0; i < SdrRtvBbCache::kBbSlots; ++i)
        CHECK(cache.bb_rtvs[i] != shared_rtv);

    // 7) 后缓冲纹理指针变化自动整表失效。
    cache.record(bb_a, bb_rtv0, true);
    CHECK(cache.lookup(bb_a, bb_rtv0) == Lookup::HitBb);
    CHECK(cache.lookup(bb_b, bb_rtv0) == Lookup::Miss);
    CHECK(cache.lookup(bb_a, bb_rtv0) == Lookup::Miss);
    CHECK(cache.lookup(bb_b, shared_rtv) == Lookup::Miss);

    // 8) record 时后缓冲变化同样整表失效。
    cache.record(bb_b, bb_rtv0, true);
    cache.record(bb_a, bb_rtv1, true);
    CHECK(cache.lookup(bb_a, bb_rtv0) == Lookup::Miss);
    CHECK(cache.lookup(bb_a, bb_rtv1) == Lookup::HitBb);

    // 9) clear() 完整复位（直查数组避免被 lookup() 内部 clear 掩盖）。
    cache.clear();
    CHECK(cache.bb_tex == nullptr);
    CHECK_EQ(cache.bb_cursor, 0u);
    CHECK_EQ(cache.non_bb_cursor, 0u);
    for (std::size_t i = 0; i < SdrRtvBbCache::kBbSlots; ++i)
        CHECK(cache.bb_rtvs[i] == nullptr);
    for (std::size_t i = 0; i < SdrRtvBbCache::kNonBbSlots; ++i)
        CHECK(cache.non_bb_rtvs[i] == nullptr);
    CHECK(cache.lookup(bb_a, bb_rtv1) == Lookup::Miss);
}

// 2026-12-27（DLSS-G PCL Ping 握手）：Windows RegisterWindowMessageW 合法消息号边界校验。
void test_pcl_ping_message_validation()
{
    using namespace ngx_dlssg;

    CHECK(!is_valid_pcl_ping_message(0u));
    CHECK(!is_valid_pcl_ping_message(0x000Fu));
    CHECK(!is_valid_pcl_ping_message(0x0400u));
    CHECK(!is_valid_pcl_ping_message(0x7FFFu));
    CHECK(!is_valid_pcl_ping_message(0x8000u));
    CHECK(!is_valid_pcl_ping_message(0xBFFFu));
    CHECK(is_valid_pcl_ping_message(0xC000u));
    CHECK(is_valid_pcl_ping_message(0xC123u));
    CHECK(is_valid_pcl_ping_message(0xFFFFu));
    CHECK(!is_valid_pcl_ping_message(0x10000u));
    CHECK(!is_valid_pcl_ping_message(0xFFFFFFFFu));
}

// 2026-12-30（XeFG 双缓冲共享输入 Ping-Pong）：纯逻辑翻槽与防两帧前旧 HUDLess 回归单测。
void test_input_bank_flipper()
{
    using namespace ngx_dlssg;

    CHECK_EQ(kInputBankCount, 2u);

    // 1) 非 XeFG（上游原生 DLSS-G）恒返回 0u、不翻槽；
    // 2027-01-02（CO-H4-2-HUDLESS-FRESH-01）：与 XeFG 一致要求本帧新鲜才放行 HUDLess。
    CHECK_EQ(select_input_bank(false, 0u), 0u);
    CHECK_EQ(select_input_bank(false, 1u), 0u);
    CHECK_EQ(select_input_bank(false, 3u), 0u);
    CHECK_EQ(select_input_bank(false, 0xFFFFFFFFu), 0u);
    CHECK_EQ(next_input_bank_after_present(false, false, 0, 0u), 0u);
    CHECK_EQ(next_input_bank_after_present(false, true, 0, 0u), 0u);
    CHECK_EQ(next_input_bank_after_present(false, true, -1, 0u), 0u);
    CHECK_EQ(next_input_bank_after_present(false, false, 0, 1u), 0u);
    CHECK_EQ(next_input_bank_after_present(false, true, 0, 1u), 0u);

    // XeFG 位掩码归一化校验。
    CHECK_EQ(select_input_bank(true, 0u), 0u);
    CHECK_EQ(select_input_bank(true, 1u), 1u);
    CHECK_EQ(select_input_bank(true, 2u), 0u);
    CHECK_EQ(select_input_bank(true, 3u), 1u);
    CHECK_EQ(select_input_bank(true, 0xFFFFFFFFu), 1u);
    CHECK_EQ(next_input_bank_after_present(true, true, 0, 2u), 1u);
    CHECK_EQ(next_input_bank_after_present(true, true, 0, 3u), 0u);
    CHECK_EQ(next_input_bank_after_present(true, false, 0, 3u), 1u);
    CHECK_EQ(next_input_bank_after_present(true, true, -2005270518, 0u), 0u);
    CHECK_EQ(next_input_bank_after_present(true, true, -2147467259, 1u), 1u);
    CHECK_EQ(next_input_bank_after_present(true, true, 0x087A0001, 0u), 1u);

    {
        InputBankFlipper f {};
        CHECK_EQ(f.current(false), 0u);
        CHECK(!f.hudless_ready_this_frame);
        CHECK(!f.can_use_hudless(false, true));
        CHECK(!f.can_use_hudless(false, false));
        f.on_frame_begin();
        CHECK(!f.can_use_hudless(false, true));
        f.on_hudless_written();
        CHECK(f.can_use_hudless(false, true));
        CHECK(!f.can_use_hudless(false, false));
        CHECK_EQ(f.on_present_post(false, true), 0u);
        CHECK(!f.hudless_ready_this_frame);
        CHECK(!f.can_use_hudless(false, true));
        CHECK_EQ(f.current(false), 0u);
        CHECK_EQ(f.on_present_post(false, false), 0u);
        CHECK_EQ(f.current(false), 0u);
    }

    // 2) XeFG 3D 帧连续翻转 0 -> 1 -> 0 -> 1。
    {
        InputBankFlipper f {};
        CHECK_EQ(f.current(true), 0u);
        CHECK_EQ(f.on_present_post(true, true), 1u);
        CHECK_EQ(f.current(true), 1u);
        CHECK_EQ(f.on_present_post(true, true), 0u);
        CHECK_EQ(f.current(true), 0u);
        CHECK_EQ(f.on_present_post(true, true), 1u);
        CHECK_EQ(f.current(true), 1u);
    }

    // 3) 非 3D 帧不翻转，并重置 hudless_ready_this_frame。
    {
        InputBankFlipper f {};
        CHECK_EQ(f.on_present_post(true, true), 1u);
        f.on_hudless_written();
        CHECK(f.hudless_ready_this_frame);
        CHECK(f.can_use_hudless(true, true));
        CHECK_EQ(f.on_present_post(true, false), 1u);
        CHECK_EQ(f.current(true), 1u);
        CHECK(!f.hudless_ready_this_frame);
        CHECK(!f.can_use_hudless(true, true));
    }

    // 3b) Present 失败（present_hr < 0）不翻槽，防止跳过 inputs_fence Wait 后覆写仍在飞的另一 bank。
    {
        InputBankFlipper f {};
        f.on_hudless_written();
        CHECK_EQ(f.current(true), 0u);
        CHECK_EQ(f.on_present_post(true, true, static_cast<std::int32_t>(0x887A000Au)), 0u);
        CHECK_EQ(f.current(true), 0u);
        CHECK(!f.hudless_ready_this_frame);
        // 正常 Present 成功后再翻到 bank 1；bank 1 下若 Present 失败则留在 bank 1。
        CHECK_EQ(f.on_present_post(true, true, 0), 1u);
        f.on_hudless_written();
        CHECK_EQ(f.on_present_post(true, true, -1), 1u);
        CHECK_EQ(f.current(true), 1u);
        CHECK(!f.hudless_ready_this_frame);
    }

    // 4) 两帧前旧 HUDLess 残留拦截回归：
    //    帧 0 写 bank 0 -> 帧 1 写 bank 1 -> 帧 2 回到 bank 0 但跳过写入（cache_valid=true）。
    {
        InputBankFlipper f {};
        // 帧 0（bank 0）
        f.on_frame_begin();
        CHECK_EQ(f.current(true), 0u);
        CHECK(!f.can_use_hudless(true, true));
        f.on_hudless_written();
        CHECK(f.can_use_hudless(true, true));
        CHECK(!f.can_use_hudless(true, false));
        CHECK_EQ(f.on_present_post(true, true), 1u);

        // 帧 1（bank 1）
        f.on_frame_begin();
        CHECK_EQ(f.current(true), 1u);
        f.on_hudless_written();
        CHECK(f.can_use_hudless(true, true));
        CHECK_EQ(f.on_present_post(true, true), 0u);

        // 帧 2（回到 bank 0，跳过写 HUDLess，但 bank 0 缓存仍标 cache_valid=true）
        f.on_frame_begin();
        CHECK_EQ(f.current(true), 0u);
        CHECK(!f.hudless_ready_this_frame);
        CHECK(!f.can_use_hudless(true, true));
        // 2027-01-02（CO-H4-2-HUDLESS-FRESH-01）：同状态下非 XeFG 同样拒绝未刷新旧缓存。
        CHECK(!f.can_use_hudless(false, true));
    }

    // 5) reset() 完整复位。
    {
        InputBankFlipper f {};
        CHECK_EQ(f.on_present_post(true, true), 1u);
        f.on_hudless_written();
        CHECK_EQ(f.active_bank, 1u);
        CHECK(f.hudless_ready_this_frame);
        f.reset();
        CHECK_EQ(f.active_bank, 0u);
        CHECK_EQ(f.current(true), 0u);
        CHECK(!f.hudless_ready_this_frame);
        CHECK(!f.can_use_hudless(true, true));
    }
}

} // namespace

int main()
{
    test_parse_mode();
    test_parse_optiscaler_fg_input_dlssg();
    test_precheck();
    test_hudless_typed_format();
    test_ui_src_srv_format();
    test_build_constants();
    test_dilate_mv_pure_logic();
    test_dilate_mv_boundary_3a_pure_logic();
    test_dilate_mv_nearest_3b_pure_logic();
    test_dilate_mv_vel_3c_pure_logic();
    test_dilate_3c_spec_slot_pure_logic();
    test_state_machine_3d();
    test_state_machine_rollback_and_non3d();
    test_state_machine_latch_suspend_fatal();
    test_dlssg_options_key();
    test_state_machine_primed_3d_and_fallbacks();
    test_state_machine_primed_non3d_and_clear();
    test_state_sample_gate();
    test_ui_alpha_fallback_latch();
    test_sdr_uialpha_pure_logic();
    test_temporal_reset_tracker();
    test_camera_matrices_pure_logic();
    test_dequantize_static_mv_pixel();
    test_is_identity_reprojection();
    test_dequantize_static_upscale_mv_pixel();
    test_upscale_camera_tracker();
    test_mfg_resolve();
    test_cloth_depth_repair_pure_logic();
    test_p1_present_liveness();
    test_p1_ngx_return();
    test_ui_expected_outputs();
    test_dlssg_should_submit_frame();
    test_clamp_presented_frames();
    test_expected_presented_for_mode();
    test_sdr_rtv_bb_cache();
    test_pcl_ping_message_validation();
    test_input_bank_flipper();

    // 2026-12-27（DLSS-G 帧生成渲染预设）：纯逻辑解析与 NVDRS_SETTING_V1 覆写测试。
    {
        auto parse_str = [](const wchar_t *s) {
            return ngx_dlssg::parse_render_preset(s, std::wcslen(s), 32);
        };
        CHECK(parse_str(L"0").preset == 0 && !parse_str(L"0").invalid);
        CHECK(parse_str(L"default").preset == 0 && !parse_str(L"default").invalid);
        CHECK(parse_str(L"OFF").preset == 0 && !parse_str(L"OFF").invalid);
        CHECK(parse_str(L"1").preset == 1 && !parse_str(L"1").invalid);
        CHECK(parse_str(L" A ").preset == 1 && !parse_str(L" A ").invalid);
        CHECK(parse_str(L"preset_a").preset == 1 && !parse_str(L"preset_a").invalid);
        CHECK(parse_str(L"PresetA").preset == 1 && !parse_str(L"PresetA").invalid);
        CHECK(parse_str(L"2").preset == 2 && !parse_str(L"2").invalid);
        CHECK(parse_str(L"b").preset == 2 && !parse_str(L"b").invalid);
        CHECK(parse_str(L"PRESET_B").preset == 2 && !parse_str(L"PRESET_B").invalid);
        CHECK(parse_str(L"3").preset == 3 && !parse_str(L"3").invalid);
        CHECK(parse_str(L"C").preset == 3 && !parse_str(L"C").invalid);
        CHECK(parse_str(L"preset_c").preset == 3 && !parse_str(L"preset_c").invalid);
        CHECK(parse_str(L"").invalid && parse_str(L"").preset == 0);
        CHECK(parse_str(L"4").invalid && parse_str(L"4").preset == 0);
        CHECK(parse_str(L"D").invalid && parse_str(L"D").preset == 0);
        CHECK(ngx_dlssg::parse_render_preset(L"2", 31, 32).invalid);

        CHECK(ngx_dlssg::sanitize_render_preset(-1) == 0);
        CHECK(ngx_dlssg::sanitize_render_preset(0) == 0);
        CHECK(ngx_dlssg::sanitize_render_preset(3) == 3);
        CHECK(ngx_dlssg::sanitize_render_preset(4) == 0);
        CHECK(std::strcmp(ngx_dlssg::render_preset_label(0), "default") == 0);
        CHECK(std::strcmp(ngx_dlssg::render_preset_label(1), "A") == 0);
        CHECK(std::strcmp(ngx_dlssg::render_preset_label(2), "B") == 0);
        CHECK(std::strcmp(ngx_dlssg::render_preset_label(3), "C") == 0);
        CHECK(std::strcmp(ngx_dlssg::render_preset_label(99), "default") == 0);

        ngx_dlssg::NvDrsSettingV1 st {};
        st.version = ngx_dlssg::kNvDrsSettingV1Version;
        st.setting_location = 2u;
        st.is_current_predefined = 1u;
        st.u32_current_value = 9u;
        CHECK(!ngx_dlssg::apply_drs_dlssg_preset_override(0x10E41DF1u, nullptr, 2));
        CHECK(!ngx_dlssg::apply_drs_dlssg_preset_override(0x12345678u, &st, 2));
        CHECK(!ngx_dlssg::apply_drs_dlssg_preset_override(0x10E41DF1u, &st, 0));
        CHECK(!ngx_dlssg::apply_drs_dlssg_preset_override(0x10E41DF1u, &st, 4));
        st.version = 0x10000u;
        CHECK(!ngx_dlssg::apply_drs_dlssg_preset_override(0x10E41DF1u, &st, 2));
        st.version = ngx_dlssg::kNvDrsSettingV1Version;
        CHECK(ngx_dlssg::apply_drs_dlssg_preset_override(ngx_dlssg::kDrsIdDlssFgRenderPreset, &st, 3));
        CHECK(st.setting_id == ngx_dlssg::kDrsIdDlssFgRenderPreset);
        CHECK(st.setting_type == 0u);
        CHECK(st.setting_location == 0u);
        CHECK(st.is_current_predefined == 0u);
        CHECK(st.u32_current_value == 3u);
    }

    // 2026-12-27（DLSS-G 审计 Batch B）：淘汰围栏值饱和 +1 纯逻辑测试。
    {
        constexpr std::uint64_t kMaxU64 = ~static_cast<std::uint64_t>(0u);
        CHECK_EQ(ngx_dlssg::compute_retire_fence_val(0u), 1u);
        CHECK_EQ(ngx_dlssg::compute_retire_fence_val(1u), 2u);
        CHECK_EQ(ngx_dlssg::compute_retire_fence_val(42u), 43u);
        CHECK_EQ(ngx_dlssg::compute_retire_fence_val(kMaxU64 - 1u), kMaxU64);
        CHECK_EQ(ngx_dlssg::compute_retire_fence_val(kMaxU64), kMaxU64);
    }

    // 2026-12-27（DLSS-G 审计 Batch C）：输入完成围栏判定与帧数回退纯逻辑测试。
    {
        constexpr std::uint64_t kMaxU64 = ~static_cast<std::uint64_t>(0u);
        CHECK_EQ(ngx_dlssg::resolve_presented_frames_after_inputs_query(2u, 0u), 2u);
        CHECK_EQ(ngx_dlssg::resolve_presented_frames_after_inputs_query(0u, 2u), 2u);
        CHECK_EQ(ngx_dlssg::resolve_presented_frames_after_inputs_query(3u, 2u), 3u);
        CHECK_EQ(ngx_dlssg::resolve_presented_frames_after_inputs_query(0u, 0u), 0u);

        CHECK(!ngx_dlssg::should_wait_dlssg_inputs_fence(false, 5u, 4u));
        CHECK(!ngx_dlssg::should_wait_dlssg_inputs_fence(true, 0u, 0u));
        CHECK(!ngx_dlssg::should_wait_dlssg_inputs_fence(true, 5u, kMaxU64));
        CHECK(!ngx_dlssg::should_wait_dlssg_inputs_fence(true, 5u, 5u));
        CHECK(!ngx_dlssg::should_wait_dlssg_inputs_fence(true, 5u, 6u));
        CHECK(ngx_dlssg::should_wait_dlssg_inputs_fence(true, 5u, 4u));
    }

    std::printf("NgxDlssGTest: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
