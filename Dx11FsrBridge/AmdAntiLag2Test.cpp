// AmdAntiLag2Test.cpp —— AmdAntiLag2.h 纯逻辑层的零 D3D / 零 Win32 / 零驱动单测。
// 遵循仓库轻量自计数断言风格，不引入外部测试框架；覆盖配置解析、MaxFps 钳制、
// 官方 ABI 结构体尺寸/偏移/位域及失败锁存状态机。

#include "AmdAntiLag2.h"

#include <cstdio>
#include <cstring>

static int g_checks = 0;
static int g_failures = 0;

static void check(bool cond, const char *expr, int line)
{
    ++g_checks;
    if (!cond)
    {
        ++g_failures;
        std::printf("FAIL line %d: %s\n", line, expr);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

int main()
{
    using namespace amd_antilag2;

    // ---- parse_enabled 合法值（大小写无关 + 两侧空白）----
    {
        wchar_t on1[] = L"1";
        wchar_t on2[] = L"on";
        wchar_t on3[] = L"  TRUE \t";
        wchar_t on4[] = L"Yes";
        wchar_t off1[] = L"0";
        wchar_t off2[] = L"off";
        wchar_t off3[] = L" false\r\n";
        wchar_t off4[] = L"NO";

        auto parse = [](wchar_t *s, std::size_t cap) {
            std::size_t n = 0;
            while (s[n] != L'\0')
                ++n;
            return parse_enabled(s, n, cap);
        };

        auto r1 = parse(on1, 16);
        CHECK(r1.enabled && !r1.invalid);
        auto r2 = parse(on2, 16);
        CHECK(r2.enabled && !r2.invalid);
        auto r3 = parse(on3, 16);
        CHECK(r3.enabled && !r3.invalid);
        auto r4 = parse(on4, 16);
        CHECK(r4.enabled && !r4.invalid);
        auto r5 = parse(off1, 16);
        CHECK(!r5.enabled && !r5.invalid);
        auto r6 = parse(off2, 16);
        CHECK(!r6.enabled && !r6.invalid);
        auto r7 = parse(off3, 16);
        CHECK(!r7.enabled && !r7.invalid);
        auto r8 = parse(off4, 16);
        CHECK(!r8.enabled && !r8.invalid);
    }

    // ---- parse_enabled 非法/空/截断/缺 NUL ----
    {
        wchar_t empty[] = L"";
        wchar_t spaces[] = L"   \t ";
        wchar_t bad[] = L"maybe";
        wchar_t trunc[] = L"true";

        auto re = parse_enabled(empty, 0, 16);
        CHECK(!re.enabled && re.invalid);
        auto rs = parse_enabled(spaces, 5, 16);
        CHECK(!rs.enabled && rs.invalid);
        auto rb = parse_enabled(bad, 5, 16);
        CHECK(!rb.enabled && rb.invalid);
        // cap = 4 -> buf_cap < 3 or len >= buf_cap - 1 triggers invalid
        auto rt = parse_enabled(trunc, 4, 5);
        CHECK(!rt.enabled && rt.invalid);
        auto rn = parse_enabled(nullptr, 0, 16);
        CHECK(!rn.enabled && rn.invalid);
        // count points to non-NUL
        wchar_t nonul[] = { L'o', L'n', L'x' };
        auto rr = parse_enabled(nonul, 1, 3);
        CHECK(!rr.enabled && rr.invalid);
    }

    // ---- clamp_max_fps ----
    CHECK(clamp_max_fps(-5) == 0u);
    CHECK(clamp_max_fps(0) == 0u);
    CHECK(clamp_max_fps(60) == 60u);
    CHECK(clamp_max_fps(360) == 360u);
    CHECK(clamp_max_fps(1000) == 1000u);
    CHECK(clamp_max_fps(1001) == 1000u);
    CHECK(clamp_max_fps(999999) == 1000u);

    // ---- 官方 ABI 结构体尺寸/偏移/位域 ----
    CHECK(sizeof(ApiDataV1) == 32);
    CHECK(sizeof(ApiDataV2) == 176);
    CHECK(sizeof(Dx12Context) == 16);
    CHECK(offsetof(Dx12Context, m_pAntiLagAPI) == 0);
    CHECK(sizeof(FfxSwapChainPrivateData) == 16);
    CHECK(sizeof(Dx11Context) == 16);
    CHECK(offsetof(Dx11Context, m_pAntiLagAPI) == 0);

    {
        ApiDataV2 d {};
        unsigned int raw = 0;
        std::memcpy(&raw, &d.flags, sizeof(raw));
        CHECK(raw == 0u);
        d.flags.signalFgFrameType = 1u;
        std::memcpy(&raw, &d.flags, sizeof(raw));
        CHECK(raw == 0x04u);
        d = {};
        d.flags.isInterpolatedFrame = 1u;
        std::memcpy(&raw, &d.flags, sizeof(raw));
        CHECK(raw == 0x08u);
        d = {};
        d.flags.signalGetUserInputIdx = 1u;
        std::memcpy(&raw, &d.flags, sizeof(raw));
        CHECK(raw == 0x10u);
        d = {};
        d.flags.signalEndOfFrameIdx = 1u;
        std::memcpy(&raw, &d.flags, sizeof(raw));
        CHECK(raw == 0x20u);
    }

    // ---- FailureLatch 3 次连续失败锁存与成功复位 ----
    {
        FailureLatch latch;
        CHECK(!latch.record_failure());
        CHECK(!latch.latched);
        CHECK(!latch.record_failure());
        CHECK(!latch.latched);
        CHECK(latch.record_failure());
        CHECK(latch.latched);
        CHECK(latch.record_failure());
        CHECK(latch.latched);

        latch.reset();
        CHECK(!latch.latched);
        CHECK(!latch.record_failure());
        CHECK(!latch.record_failure());
        latch.record_success();
        CHECK(!latch.record_failure());
        CHECK(!latch.latched);
        CHECK(!latch.record_failure());
        CHECK(!latch.latched);
        CHECK(latch.record_failure());
        CHECK(latch.latched);
    }

    std::printf("AmdAntiLag2Test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
