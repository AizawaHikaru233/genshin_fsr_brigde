// BridgeOsdTest.cpp — BridgeOsdLogic.h 纯逻辑单元测试（零 Win32 / D3D / ImGui 依赖）。

#include "BridgeOsdLogic.h"

#include <cmath>
#include <cstdio>
#include <string>

using namespace bridge_osd_logic;

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                              \
    do                                                                           \
    {                                                                            \
        ++g_checks;                                                              \
        if (!(cond))                                                             \
        {                                                                        \
            ++g_failures;                                                        \
            std::printf("FAIL line %d: %s\n", __LINE__, #cond);                  \
        }                                                                        \
    } while (0)

static void test_geometry_and_avoidance()
{
    CHECK(std::fabs(compute_auto_scale(1920, 1080) - 1.0f) < 0.001f);
    CHECK(std::fabs(compute_auto_scale(3840, 2160) - 2.0f) < 0.001f);
    CHECK(compute_auto_scale(1280, 720) >= 0.749f);

    // 未注入 OptiScaler：严格居中
    const Rect centered = compute_initial_panel_rect(1920, 1080, 1.0f, false);
    CHECK(std::fabs((centered.x + centered.w * 0.5f) - 960.0f) < 1.0f);
    CHECK(std::fabs((centered.y + centered.h * 0.5f) - 540.0f) < 1.0f);

    // 已注入 OptiScaler：右侧避让
    const Rect docked = compute_initial_panel_rect(1920, 1080, 1.0f, true);
    CHECK(docked.x > centered.x + 200.0f);
    CHECK(docked.x + docked.w <= 1920.0f);

    // FPS 浮窗角位解析
    CHECK(resolve_fps_corner(0, false) == FpsCorner::TopLeft);
    CHECK(resolve_fps_corner(0, true) == FpsCorner::TopRight);
    CHECK(resolve_fps_corner(3, true) == FpsCorner::BottomLeft);
    CHECK(resolve_fps_corner(4, false) == FpsCorner::BottomRight);
}

static void test_fps_tracker()
{
    FpsTracker t;
    CHECK(t.sample_count() == 0);
    CHECK(t.fps_instant() == 0.0);

    // 99 帧 10ms（100 FPS）+ 1 帧 50ms（20 FPS）→ 1% Low 应接近 20 FPS
    for (int i = 0; i < 99; ++i)
        t.record_ms(10.0);
    t.record_ms(50.0);
    CHECK(t.sample_count() == 100);
    CHECK(t.fps_avg() > 90.0 && t.fps_avg() < 100.0);
    CHECK(t.fps_1pct_low() > 19.0 && t.fps_1pct_low() < 21.0);

    float graph[FpsTracker::kGraphPoints] {};
    t.graph_ms(graph);
    CHECK(std::fabs(graph[FpsTracker::kGraphPoints - 1] - 50.0f) < 0.01f);
    CHECK(std::fabs(graph[FpsTracker::kGraphPoints - 2] - 10.0f) < 0.01f);
    CHECK(graph[0] == 0.0f); // 前 20 点未填满补 0

    t.reset();
    CHECK(t.sample_count() == 0);
    CHECK(t.last_presented_mult() == 1u);
}

static void test_fps_tracker_fg_multiplier()
{
    // mult=1 与旧接口一致
    {
        FpsTracker t;
        for (int i = 0; i < 8; ++i)
            t.record_ms(16.0, 1u);
        CHECK(t.last_presented_mult() == 1u);
        CHECK(std::fabs(t.frame_ms_latest() - 16.0) < 0.001);
        CHECK(std::fabs(t.frame_ms_effective_latest() - 16.0) < 0.001);
        CHECK(std::fabs(t.fps_instant() - 62.5) < 0.01);
        CHECK(std::fabs(t.fps_base_instant() - 62.5) < 0.01);
        CHECK(std::fabs(t.fps_avg() - 62.5) < 0.01);
    }

    // mult=2 与 mult=4
    {
        FpsTracker t;
        for (int i = 0; i < 8; ++i)
            t.record_ms(20.0, 2u);
        CHECK(t.last_presented_mult() == 2u);
        CHECK(std::fabs(t.frame_ms_latest() - 20.0) < 0.001);
        CHECK(std::fabs(t.frame_ms_effective_latest() - 10.0) < 0.001);
        CHECK(std::fabs(t.fps_instant() - 100.0) < 0.01);
        CHECK(std::fabs(t.fps_base_instant() - 50.0) < 0.01);
        CHECK(std::fabs(t.fps_avg() - 100.0) < 0.01);

        t.reset();
        CHECK(t.last_presented_mult() == 1u);
        for (int i = 0; i < 8; ++i)
            t.record_ms(20.0, 4u);
        CHECK(t.last_presented_mult() == 4u);
        CHECK(std::fabs(t.frame_ms_effective_latest() - 5.0) < 0.001);
        CHECK(std::fabs(t.fps_instant() - 200.0) < 0.01);
        CHECK(std::fabs(t.fps_base_instant() - 50.0) < 0.01);
        CHECK(std::fabs(t.fps_avg() - 200.0) < 0.01);
    }

    // 钳制：0 -> 1，99 -> 6
    {
        FpsTracker t;
        t.record_ms(10.0, 0u);
        CHECK(t.last_presented_mult() == 1u);
        CHECK(std::fabs(t.fps_instant() - 100.0) < 0.01);
        t.record_ms(10.0, 99u);
        CHECK(t.last_presented_mult() == 6u);
        CHECK(std::fabs(t.frame_ms_effective_latest() - (10.0 / 6.0)) < 0.001);
        CHECK(std::fabs(t.fps_avg() - 350.0) < 0.01);
    }

    // 混合 4x1 + 4x2：sum_mult = 12, sum_ms = 8*20 = 160 -> instant=75 FPS, base=50 FPS
    // 1%L 基于等效帧时间 dt_ms/mult：4 帧 20ms 与 4 帧 10ms，最慢 1% 为 20ms -> 50 FPS
    {
        FpsTracker t;
        for (int i = 0; i < 4; ++i)
            t.record_ms(20.0, 1u);
        for (int i = 0; i < 4; ++i)
            t.record_ms(20.0, 2u);
        CHECK(std::fabs(t.fps_instant() - 75.0) < 0.01);
        CHECK(std::fabs(t.fps_base_instant() - 50.0) < 0.01);
        CHECK(std::fabs(t.fps_avg() - 75.0) < 0.01);
        CHECK(std::fabs(t.fps_1pct_low() - 50.0) < 0.01);

        float graph[FpsTracker::kGraphPoints] {};
        t.graph_ms(graph);
        CHECK(std::fabs(graph[FpsTracker::kGraphPoints - 1] - 10.0f) < 0.01f);
        CHECK(std::fabs(graph[FpsTracker::kGraphPoints - 4] - 10.0f) < 0.01f);
        CHECK(std::fabs(graph[FpsTracker::kGraphPoints - 5] - 20.0f) < 0.01f);
        CHECK(std::fabs(graph[FpsTracker::kGraphPoints - 8] - 20.0f) < 0.01f);
        CHECK(graph[0] == 0.0f);

        t.reset();
        CHECK(t.sample_count() == 0);
        CHECK(t.last_presented_mult() == 1u);
    }
}

static void test_ini_diff_and_comment_preserve()
{
    const std::string src =
        "; 中文注释 保留\r\n"
        "[Dx11FsrBridge]\r\n"
        "; FbUpscale 说明\r\n"
        "FbUpscale=1\r\n"
        "FbUpscaleBackend=auto\r\n"
        "FfxComputeQueue=0\r\n"
        "FbMotionScale=1.0\r\n"
        "; 尾部注释\r\n"
        "\r\n"
        "[Log]\r\n"
        "level=info\r\n"
        "to_file=1\r\n";

    EditableConfig base {};
    EditableConfig cur = base;
    CHECK(!has_any_changes(base, cur));
    CHECK(!has_restart_changes(base, cur));

    // 改实时热切换项（后端 + DLSS 预设 + FPS 浮窗 + 运动矢量 + 日志），不应触发重启提示
    cur.fb_osd_show_fps = true;
    cur.fb_motion_scale = 1.25f;
    cur.fb_upscale_backend = 2; // ngx
    cur.ngx_render_preset = 11; // Preset K
    cur.log_level = 3; // debug
    CHECK(has_any_changes(base, cur));
    CHECK(!has_restart_changes(base, cur));

    const auto edits = build_ini_edits(cur, &base);
    CHECK(edits.size() == 5);

    const std::string out = update_ini_text(src, edits);
    // 注释与 CRLF 保留，未触碰的高级键 FfxComputeQueue=0 完好无损
    CHECK(out.find("; 中文注释 保留\r\n") != std::string::npos);
    CHECK(out.find("; 尾部注释\r\n") != std::string::npos);
    CHECK(out.find("FfxComputeQueue=0\r\n") != std::string::npos);
    CHECK(out.find("FbUpscaleBackend=ngx\r\n") != std::string::npos);
    CHECK(out.find("NgxRenderPreset=11\r\n") != std::string::npos);
    CHECK(out.find("FbMotionScale=1.25\r\n") != std::string::npos);
    CHECK(out.find("FbOsdShowFps=1\r\n") != std::string::npos);
    CHECK(out.find("level=debug\r\n") != std::string::npos);

    // 改启动项（未就绪热切时）应触发 has_restart_changes；就绪热切时则不触发
    cur.fb_frame_gen = true;
    CHECK(has_restart_changes(base, cur, true, false, false));
    CHECK(!has_restart_changes(base, cur, true, true, false));
    // FFX 模型与 DLL 路径差异输出
    cur.ffx_version_name = "4.1.2";
    cur.ffx_dll_path = "D:\\AMD\\amd_fidelityfx_upscaler_dx12.dll";
    const auto edits2 = build_ini_edits(cur, &base);
    bool saw_ver = false, saw_dll = false;
    for (const IniEdit &e : edits2)
    {
        if (e.key == "FfxVersion" && e.value == "4.1.2") saw_ver = true;
        if (e.key == "FfxDllPath" && e.value == cur.ffx_dll_path) saw_dll = true;
    }
    CHECK(saw_ver && saw_dll);

    // 缺键追加到 [Dx11FsrBridge] 段尾（在 [Log] 之前）
    const std::size_t p_fps = out.find("FbOsdShowFps=1");
    const std::size_t p_log = out.find("[Log]\r\n");
    CHECK(p_fps != std::string::npos && p_log != std::string::npos && p_fps < p_log);
}

static void test_fg_yield_no_auto_resume()
{
    RuntimeSnapshot rt {};
    CHECK(!rt.fg_paused_by_backend);

    // 仅在 FG 开启且因超分不匹配退让时才自动取消勾选。
    CHECK(!should_auto_disable_fg_on_yield(false, false));
    CHECK(!should_auto_disable_fg_on_yield(false, true));
    CHECK(!should_auto_disable_fg_on_yield(true, false));
    CHECK(should_auto_disable_fg_on_yield(true, true));
}

static void test_model_version_dedup()
{
    std::vector<ModelVersionOption> raw {
        { "4.1.2", "D:\\OptiScaler\\amd_fidelityfx_upscaler_dx12.dll", "OptiScaler/amd_fidelityfx_upscaler_dx12.dll", 0x1111ull },
        { "4.1.2", "D:\\AMD\\amd_fidelityfx_upscaler_dx12.dll", "AMD/amd_fidelityfx_upscaler_dx12.dll", 0x2222ull },
        { "4.0.2", "D:\\AMD\\amd_fidelityfx_upscaler_dx12.dll", "AMD/amd_fidelityfx_upscaler_dx12.dll", 0x2222ull },
        { "3.1.5", "D:\\Bridge\\amd_fidelityfx_upscaler_dx12.dll", "Bridge/amd_fidelityfx_upscaler_dx12.dll", 0x1111ull },
    };
    const auto deduped = dedup_model_options(raw);
    CHECK(deduped.size() == 2);
    CHECK(deduped[0].version == "4.1.2");
    CHECK(deduped[0].short_src == "OptiScaler/amd_fidelityfx_upscaler_dx12.dll");
    CHECK(deduped[1].version == "4.0.2");
}

static void test_low_latency_hot_switch()
{
    // 全组合穷举：(saved 0/1/2) × (cur 0/1/2) × (reflex_hot_ok false/true)。
    for (int saved = 0; saved <= 2; ++saved)
    {
        for (int cur = 0; cur <= 2; ++cur)
        {
            const bool want_no_hot = (saved != cur);
            CHECK(low_latency_change_needs_restart(saved, cur, false) == want_no_hot);

            const bool on_boost_pair = (saved == 1 || saved == 2) && (cur == 1 || cur == 2);
            const bool want_hot = (saved != cur) && !on_boost_pair;
            CHECK(low_latency_change_needs_restart(saved, cur, true) == want_hot);

            EditableConfig base {};
            EditableConfig next = base;
            base.fb_low_latency = saved;
            next.fb_low_latency = cur;
            CHECK(has_restart_changes(base, next, true, false, false, false) == want_no_hot);
            CHECK(has_restart_changes(base, next, true, false, false, true) == want_hot);
        }
    }

    RuntimeSnapshot rt {};
    CHECK(!rt.reflex_boost_hot_toggleable);
}

int main()
{
    test_geometry_and_avoidance();
    test_fps_tracker();
    test_fps_tracker_fg_multiplier();
    test_ini_diff_and_comment_preserve();
    test_fg_yield_no_auto_resume();
    test_model_version_dedup();
    test_low_latency_hot_switch();
    std::printf("BridgeOsdTest: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
