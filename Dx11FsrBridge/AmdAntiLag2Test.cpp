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

    // ---- DX11 IAmdDxExtAntiLagApi 虚表布局与回归（[2]=虚析构, [3]=UpdateAntiLagStateDx11）----
    {
        struct MockDx11AntiLagApi : public IAmdDxExtAntiLagApi
        {
            unsigned int addref_calls = 0;
            unsigned int release_calls = 0;
            unsigned int update_calls = 0;
            bool dtor_called = false;
            ApiDataV1 last_data {};

            unsigned int AddRef() override
            {
                ++addref_calls;
                return addref_calls;
            }
            unsigned int Release() override
            {
                ++release_calls;
                return release_calls;
            }
            long UpdateAntiLagStateDx11(ApiDataV1 *pApiCallbackData) override
            {
                ++update_calls;
                if (pApiCallbackData != nullptr)
                    last_data = *pApiCallbackData;
                return 0; // S_OK
            }

            ~MockDx11AntiLagApi() override
            {
                dtor_called = true;
            }
        };

        MockDx11AntiLagApi mock;
        IAmdDxExtAntiLagApi *iface = &mock;
        ApiDataV1 payload {};
        payload.uiSize = sizeof(payload);
        payload.uiVersion = 1u;
        payload.eMode = 1u;
        payload.maxFPS = 120u;

        // 1) 经接口指针调用命中 UpdateAntiLagStateDx11，绝不触发虚析构
        CHECK(iface->UpdateAntiLagStateDx11(&payload) == 0);
        CHECK(mock.update_calls == 1u);
        CHECK(mock.last_data.eMode == 1u && mock.last_data.maxFPS == 120u);
        CHECK(!mock.dtor_called);

        // 2) 裸虚表槽验证：[0]=AddRef、[1]=Release、[2]=虚析构、[3]=UpdateAntiLagStateDx11
        void **vtbl = *reinterpret_cast<void ***>(iface);
        CHECK(vtbl != nullptr);
        using UpdateRawFn = long(__stdcall *)(void *, ApiDataV1 *);
        using ReleaseRawFn = unsigned int(__stdcall *)(void *);
        using AddRefRawFn = unsigned int(__stdcall *)(void *);
        CHECK(reinterpret_cast<AddRefRawFn>(vtbl[0])(iface) == 1u);
        CHECK(reinterpret_cast<ReleaseRawFn>(vtbl[1])(iface) == 1u);
        CHECK(reinterpret_cast<UpdateRawFn>(vtbl[3])(iface, &payload) == 0);
        CHECK(mock.addref_calls == 1u && mock.release_calls == 1u && mock.update_calls == 2u);
        CHECK(!mock.dtor_called);
    }

    // ---- DX11 Anti-Lag 2 运行门控（XeFG 接管期动态屏蔽 & 建链失败回落原生 DX11 恢复）----
    {
        // 1) XeFG 设备已初始化但尚未建链 / 建链失败且 FFX 代理也失败回到原生 DX11：
        //    xefg_swapchain_active=false，允许原生 DX11 Anti-Lag 2 正常运行
        CHECK(should_run_dx11_antilag2(true, false, false, false));

        // 2) XeFG 交换链实际接管期间：屏蔽 DX11 Anti-Lag 2
        CHECK(!should_run_dx11_antilag2(true, false, false, true));

        // 3) 模拟生命周期：XeFG 接管 -> 销毁/回退原生 DX11，非进程级单向锁存，立即可恢复
        bool xefg_active = true;
        CHECK(!should_run_dx11_antilag2(true, false, false, xefg_active));
        xefg_active = false;
        CHECK(should_run_dx11_antilag2(true, false, false, xefg_active));

        // 4) 其他阻断条件：未启 Anti-Lag 2 / 已选 Reflex / DXGI_PRESENT_TEST
        CHECK(!should_run_dx11_antilag2(false, false, false, false));
        CHECK(!should_run_dx11_antilag2(true, true, false, false));
        CHECK(!should_run_dx11_antilag2(true, false, true, false));
    }

    std::printf("AmdAntiLag2Test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
