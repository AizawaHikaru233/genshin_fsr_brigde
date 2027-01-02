// BridgeOsdTest.cpp — BridgeOsdLogic.h 纯逻辑单元测试（零 Win32 / D3D / ImGui 依赖）。

#include "BridgeOsdLogic.h"

#include <cmath>
#include <cstdint>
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
    cur.ffx_fg_version_name = "3.1.6";
    cur.ffx_dll_path = "D:\\AMD\\amd_fidelityfx_upscaler_dx12.dll";
    const auto edits2 = build_ini_edits(cur, &base);
    bool saw_ver = false, saw_fg_ver = false, saw_dll = false;
    for (const IniEdit &e : edits2)
    {
        if (e.key == "FfxVersion" && e.value == "4.1.2") saw_ver = true;
        if (e.key == "FfxFgVersion" && e.value == "3.1.6") saw_fg_ver = true;
        if (e.key == "FfxDllPath" && e.value == cur.ffx_dll_path) saw_dll = true;
    }
    CHECK(saw_ver && saw_fg_ver && saw_dll);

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

static void test_optiscaler_manages_dlssg_mode()
{
    // 全默认/关闭/空值：不应锁定 DLSS-G 倍率
    CHECK(!optiscaler_manages_dlssg_mode("", "", "", ""));
    CHECK(!optiscaler_manages_dlssg_mode("auto", "auto", "auto", "auto"));
    CHECK(!optiscaler_manages_dlssg_mode("nofg", "nofg", "false", "false"));
    CHECK(!optiscaler_manages_dlssg_mode("none", "none", "0", "0"));
    CHECK(!optiscaler_manages_dlssg_mode("auto", "none", "000", "off"));
    CHECK(!optiscaler_manages_dlssg_mode("auto", "none", "no", "no"));
    CHECK(!optiscaler_manages_dlssg_mode("auto", "none", "none", "none"));
    CHECK(!optiscaler_manages_dlssg_mode("auto", "none", "off", "false"));
    // OverrideInterpolationCount 非纯数字异常串（除 true/on/yes 外）应排除
    CHECK(!optiscaler_manages_dlssg_mode("auto", "auto", "1abc", "false"));
    CHECK(!optiscaler_manages_dlssg_mode("auto", "auto", "-1", "false"));
    CHECK(!optiscaler_manages_dlssg_mode("auto", "auto", "2.5", "false"));

    // FGInput / FGOutput 激活
    CHECK(optiscaler_manages_dlssg_mode("dlssg", "auto", "auto", "auto"));
    CHECK(optiscaler_manages_dlssg_mode("fsrfg", "auto", "auto", "auto"));
    CHECK(optiscaler_manages_dlssg_mode("xefg", "auto", "auto", "auto"));
    CHECK(optiscaler_manages_dlssg_mode("auto", "dlssg", "auto", "auto"));
    CHECK(optiscaler_manages_dlssg_mode("auto", "fsrfg", "auto", "auto"));
    CHECK(optiscaler_manages_dlssg_mode("auto", "xefg", "auto", "auto"));

    // OverrideInterpolationCount：true/on/yes 或正整数（含超长数字串防溢出）
    CHECK(optiscaler_manages_dlssg_mode("auto", "auto", "true", "false"));
    CHECK(optiscaler_manages_dlssg_mode("auto", "auto", "on", "false"));
    CHECK(optiscaler_manages_dlssg_mode("auto", "auto", "yes", "false"));
    CHECK(optiscaler_manages_dlssg_mode("auto", "auto", "1", "false"));
    CHECK(optiscaler_manages_dlssg_mode("auto", "auto", "2", "false"));
    CHECK(optiscaler_manages_dlssg_mode("auto", "auto", "5", "false"));
    CHECK(optiscaler_manages_dlssg_mode("auto", "auto", "01", "false"));
    CHECK(optiscaler_manages_dlssg_mode("auto", "auto", "18446744073709551616", "false"));
    CHECK(optiscaler_manages_dlssg_mode("auto", "auto", "999999999999999999999999999999", "false"));

    // OverrideForceDMFG：true/1/on/yes
    CHECK(optiscaler_manages_dlssg_mode("auto", "auto", "auto", "true"));
    CHECK(optiscaler_manages_dlssg_mode("auto", "auto", "auto", "1"));
    CHECK(optiscaler_manages_dlssg_mode("auto", "auto", "auto", "on"));
    CHECK(optiscaler_manages_dlssg_mode("auto", "auto", "auto", "yes"));
}

static void test_ngx_dlssg_dynamic_fps_preservation()
{
    // effective_ngx_dlssg_dynamic_fps
    CHECK(effective_ngx_dlssg_dynamic_fps(5, 120) == 120);
    CHECK(effective_ngx_dlssg_dynamic_fps(5, 30) == 30);
    CHECK(effective_ngx_dlssg_dynamic_fps(5, 1000) == 1000);
    CHECK(effective_ngx_dlssg_dynamic_fps(5, 29) == 0);
    CHECK(effective_ngx_dlssg_dynamic_fps(5, 1001) == 0);
    CHECK(effective_ngx_dlssg_dynamic_fps(5, 0) == 0);
    CHECK(effective_ngx_dlssg_dynamic_fps(2, 120) == 0);

    // format_ngx_dlssg_mode
    CHECK(format_ngx_dlssg_mode(0, 0) == "2x");
    CHECK(format_ngx_dlssg_mode(1, 0) == "3x");
    CHECK(format_ngx_dlssg_mode(2, 0) == "4x");
    CHECK(format_ngx_dlssg_mode(3, 0) == "5x");
    CHECK(format_ngx_dlssg_mode(4, 0) == "6x");
    CHECK(format_ngx_dlssg_mode(5, 0) == "dynamic");
    CHECK(format_ngx_dlssg_mode(5, 120) == "dynamic:120");
    CHECK(format_ngx_dlssg_mode(5, 29) == "dynamic");
    CHECK(format_ngx_dlssg_mode(5, 1001) == "dynamic");
    CHECK(format_ngx_dlssg_mode(2, 120) == "4x");

    // dynamic:120 -> 4x -> dynamic 保留旧 dyn_fps 字段时不应产生伪脏态或额外 INI 编辑
    EditableConfig base {};
    base.ngx_dlssg_mode = 5;
    base.ngx_dlssg_dynamic_target_fps = 120;
    EditableConfig cur = base;
    CHECK(!has_any_changes(base, cur));
    CHECK(!has_restart_changes(base, cur, true, true, false));
    CHECK(build_ini_edits(cur, &base).empty());

    // 切到 4x（dyn_fps 字段残留 120）：只有 1 条编辑且写 "4x"
    cur.ngx_dlssg_mode = 2;
    CHECK(has_any_changes(base, cur));
    CHECK(has_restart_changes(base, cur, true, true, false));
    CHECK(!has_restart_changes(base, cur, true, true, true));
    const auto edits_4x = build_ini_edits(cur, &base);
    CHECK(edits_4x.size() == 1);
    CHECK(edits_4x[0].key == "NgxDlssgMode" && edits_4x[0].value == "4x");

    // 再切回 dynamic（仍带 120）：相对 base 恢复干净
    cur.ngx_dlssg_mode = 5;
    CHECK(!has_any_changes(base, cur));
    CHECK(!has_restart_changes(base, cur, true, true, false));
    CHECK(build_ini_edits(cur, &base).empty());

    // 修改 dyn_fps（120 -> 144）：触发脏态与编辑 "dynamic:144"
    cur.ngx_dlssg_dynamic_target_fps = 144;
    CHECK(has_any_changes(base, cur));
    CHECK(has_restart_changes(base, cur, true, true, false));
    CHECK(!has_restart_changes(base, cur, true, true, true));
    const auto edits_144 = build_ini_edits(cur, &base);
    CHECK(edits_144.size() == 1);
    CHECK(edits_144[0].key == "NgxDlssgMode" && edits_144[0].value == "dynamic:144");

    // 非 dynamic 模式下改无效/残留 dyn_fps 不应产生伪脏态
    EditableConfig fixed_a {};
    fixed_a.ngx_dlssg_mode = 2;
    fixed_a.ngx_dlssg_dynamic_target_fps = 0;
    EditableConfig fixed_b = fixed_a;
    fixed_b.ngx_dlssg_dynamic_target_fps = 120;
    CHECK(!has_any_changes(fixed_a, fixed_b));
    CHECK(!has_restart_changes(fixed_a, fixed_b, true, true, false));
    CHECK(build_ini_edits(fixed_b, &fixed_a).empty());

    // 越界值 29 / 1001 视作 0（auto）
    EditableConfig dyn_auto {};
    dyn_auto.ngx_dlssg_mode = 5;
    dyn_auto.ngx_dlssg_dynamic_target_fps = 0;
    EditableConfig dyn_oob = dyn_auto;
    dyn_oob.ngx_dlssg_dynamic_target_fps = 29;
    CHECK(!has_any_changes(dyn_auto, dyn_oob));
    dyn_oob.ngx_dlssg_dynamic_target_fps = 1001;
    CHECK(!has_any_changes(dyn_auto, dyn_oob));
}

static void test_closed_hotkey_poll_gate()
{
    CHECK(k_closed_hotkey_poll_interval_ms == 30u);

    // 首次采样（last == 0）放行
    CHECK(should_poll_closed_hotkey(0u, 0u));
    CHECK(should_poll_closed_hotkey(10u, 0u));

    // now == last 与未满 30 ms 抑制
    CHECK(!should_poll_closed_hotkey(100u, 100u));
    CHECK(!should_poll_closed_hotkey(129u, 100u));

    // 恰好 30 ms 与超出 30 ms 放行
    CHECK(should_poll_closed_hotkey(130u, 100u));
    CHECK(should_poll_closed_hotkey(150u, 100u));

    // 自定义间隔
    CHECK(!should_poll_closed_hotkey(149u, 100u, 50u));
    CHECK(should_poll_closed_hotkey(150u, 100u, 50u));

    // 时钟回绕 fail-open
    CHECK(should_poll_closed_hotkey(50u, 100u));
    CHECK(should_poll_closed_hotkey(0u, UINT64_MAX));

    // interval == 0 始终放行
    CHECK(should_poll_closed_hotkey(100u, 100u, 0u));
    CHECK(should_poll_closed_hotkey(101u, 100u, 0u));
}

// 2026-12-28（OSD 子选项按后端解耦）：帧生成后端判定 / DLSS-G 倍率块显示条件 真值表。
static void test_frame_gen_backend_predicates()
{
    // fb_frame_gen_backend：0=auto（跟随实际超分后端）、1=native、2=ngx
    CHECK(frame_gen_backend_is_dlssg(2, true));
    CHECK(frame_gen_backend_is_dlssg(2, false));
    CHECK(frame_gen_backend_is_dlssg(0, false));
    CHECK(!frame_gen_backend_is_dlssg(0, true));
    CHECK(!frame_gen_backend_is_dlssg(1, true));
    CHECK(!frame_gen_backend_is_dlssg(1, false));
    CHECK(!frame_gen_backend_is_dlssg(99, false));

    CHECK(frame_gen_backend_is_native(1, false));
    CHECK(frame_gen_backend_is_native(1, true));
    CHECK(frame_gen_backend_is_native(0, true));
    CHECK(!frame_gen_backend_is_native(0, false));
    CHECK(!frame_gen_backend_is_native(2, true));
    CHECK(!frame_gen_backend_is_native(2, false));
    CHECK(!frame_gen_backend_is_native(99, true));

    // 两谓词互斥（合法取值下不得同时为真）
    for (int bk = 0; bk <= 2; ++bk)
    {
        for (int native = 0; native <= 1; ++native)
        {
            const bool is_native = (native == 1);
            CHECK(!(frame_gen_backend_is_dlssg(bk, is_native) &&
                    frame_gen_backend_is_native(bk, is_native)));
        }
    }

    // dlssg_mode_combo_visible：(fg_backend_dlssg, fb_frame_gen_backend, fg_is_streamline)
    // E2 回归：显式 FFX FG(1) + 未重启 Streamline 仍就绪 → 必须隐藏（原 || 写法会误显示）
    CHECK(!dlssg_mode_combo_visible(false, k_frame_gen_backend_native, true));
    CHECK(!dlssg_mode_combo_visible(false, k_frame_gen_backend_native, false));
    // 评审要求的 auto 兜底：auto(0) + 超分回落 FFX 但 Streamline 仍就绪 → 显示
    CHECK(dlssg_mode_combo_visible(false, k_frame_gen_backend_auto, true));
    CHECK(!dlssg_mode_combo_visible(false, k_frame_gen_backend_auto, false));
    // 帧生成后端为 DLSS-G 时无论 Streamline 状态与 auto 均显示
    CHECK(dlssg_mode_combo_visible(true, k_frame_gen_backend_ngx, true));
    CHECK(dlssg_mode_combo_visible(true, k_frame_gen_backend_ngx, false));
    CHECK(dlssg_mode_combo_visible(true, k_frame_gen_backend_auto, false));
    // 显式 FFX FG 时即使 fg_is_streamline 为真，fg_backend_dlssg 必为 false（与 is_dlssg 谓词一致）
    CHECK(!frame_gen_backend_is_dlssg(k_frame_gen_backend_native, false));
}

// 2026-12-28（倍率下拉错位修复）：显示索引 → NgxDlssgMode 配置值的映射。
// 关键不变式：「动态」永远映射到配置值 5，不随 max_gen 改变其在列表中的位置。
static void test_dlssg_mode_combo_mapping()
{
    const auto check_combo = [](const DlssgModeCombo &c, const int *expect_vals, int expect_count,
                                int line) {
        if (c.count != expect_count)
        {
            ++g_failures;
            std::printf("FAIL line %d: count=%d expect=%d\n", line, c.count, expect_count);
            return;
        }
        for (int i = 0; i < expect_count; ++i)
        {
            if (c.vals[static_cast<std::size_t>(i)] != expect_vals[i])
            {
                ++g_failures;
                std::printf("FAIL line %d: vals[%d]=%d expect=%d\n", line, i,
                            c.vals[static_cast<std::size_t>(i)], expect_vals[i]);
                return;
            }
        }
        ++g_checks;
    };

    // max_gen=3 + 动态 → 2x/3x/4x/动态（4 项，动态的配置值仍为 5）
    {
        const int expect[] = { 0, 1, 2, k_dlssg_dynamic_mode_value };
        check_combo(build_dlssg_mode_combo(3, true), expect, 4, __LINE__);
    }
    // max_gen=1 + 动态 → 2x/动态
    {
        const int expect[] = { 0, k_dlssg_dynamic_mode_value };
        check_combo(build_dlssg_mode_combo(1, true), expect, 2, __LINE__);
    }
    // max_gen=3 不支持动态 → 2x/3x/4x
    {
        const int expect[] = { 0, 1, 2 };
        check_combo(build_dlssg_mode_combo(3, false), expect, 3, __LINE__);
    }
    // 未探测（max_gen<=0）→ 原版 6 项，含动态
    {
        const int expect[] = { 0, 1, 2, 3, 4, k_dlssg_dynamic_mode_value };
        check_combo(build_dlssg_mode_combo(0, false), expect, k_dlssg_mode_combo_max_count, __LINE__);
        check_combo(build_dlssg_mode_combo(0, true), expect, k_dlssg_mode_combo_max_count, __LINE__);
        check_combo(build_dlssg_mode_combo(-1, false), expect, k_dlssg_mode_combo_max_count, __LINE__);
    }
    // max_gen=5 + 动态 → 2x/3x/4x/5x/6x/动态
    {
        const int expect[] = { 0, 1, 2, 3, 4, k_dlssg_dynamic_mode_value };
        check_combo(build_dlssg_mode_combo(5, true), expect, k_dlssg_mode_combo_max_count, __LINE__);
    }
    // max_gen 越界（8）→ 钳制为 5 档
    {
        const int expect[] = { 0, 1, 2, 3, 4 };
        check_combo(build_dlssg_mode_combo(8, false), expect, k_dlssg_fixed_mode_count, __LINE__);
    }

    // 索引 → 配置值：max_gen=3+动态 时选「动态」（索引 3）写回 5，而不是 3（5x）
    {
        const DlssgModeCombo c = build_dlssg_mode_combo(3, true);
        CHECK(c.vals[3] == k_dlssg_dynamic_mode_value);
    }
    // 配置值 → 索引：g_cfg.mode=5 时能在 vals 中找到 index 3；未列出的值（如 6x=4）返回 -1
    {
        const DlssgModeCombo c = build_dlssg_mode_combo(3, true);
        CHECK(dlssg_mode_combo_index_of(c, k_dlssg_dynamic_mode_value) == 3);
        CHECK(dlssg_mode_combo_index_of(c, 0) == 0);
        CHECK(dlssg_mode_combo_index_of(c, 2) == 2);
        CHECK(dlssg_mode_combo_index_of(c, 4) == -1);
        CHECK(dlssg_mode_combo_index_of(c, 99) == -1);
    }
}

static void test_xefg_soft_max_fps_and_hot_toggle()
{
    // AMD / Intel / 未知厂商实际运行 XeFG 时改用帧首软件低延迟限帧（与软件低延迟按钮口径一致）
    CHECK(xefg_uses_soft_max_fps(true, 0x1002u));
    CHECK(xefg_uses_soft_max_fps(true, 0x8086u));
    CHECK(xefg_uses_soft_max_fps(true, 0u));
    // 回落 FFX FG（fg_is_xefg=false）后恢复原有 Anti-Lag 2 限帧语义
    CHECK(!xefg_uses_soft_max_fps(false, 0x1002u));
    CHECK(!xefg_uses_soft_max_fps(false, 0x8086u));
    CHECK(!xefg_uses_soft_max_fps(false, 0u));
    // NVIDIA（0x10DE，原生 Reflex）无论 XeFG 是否运行均不切至软件限帧
    CHECK(!xefg_uses_soft_max_fps(true, 0x10DEu));
    CHECK(!xefg_uses_soft_max_fps(false, 0x10DEu));

    // XeFG 软件低延迟按钮对 NVIDIA（0x10DE）隐藏，AMD / Intel / 未知厂商可见
    CHECK(!xefg_soft_low_latency_visible(0x10DEu));
    CHECK(xefg_soft_low_latency_visible(0x1002u));
    CHECK(xefg_soft_low_latency_visible(0x8086u));
    CHECK(xefg_soft_low_latency_visible(0u));

    // XeFgSoftLowLatency 独立热开关：变更进入差量 INI 且无需重启
    EditableConfig base {};
    EditableConfig cur = base;
    CHECK(base.xefg_soft_low_latency == true);
    cur.xefg_soft_low_latency = false;
    CHECK(has_any_changes(base, cur));
    CHECK(!has_restart_changes(base, cur, true, true, true, false, true));
    const auto edits = build_ini_edits(cur, &base);
    CHECK(edits.size() == 1 &&
          edits[0].section == "Dx11FsrBridge" &&
          edits[0].key == "XeFgSoftLowLatency" &&
          edits[0].value == "0");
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
    test_optiscaler_manages_dlssg_mode();
    test_ngx_dlssg_dynamic_fps_preservation();
    test_closed_hotkey_poll_gate();
    test_frame_gen_backend_predicates();
    test_dlssg_mode_combo_mapping();
    test_xefg_soft_max_fps_and_hot_toggle();

    // 2026-12-27（DLSS-G 帧生成渲染预设）：OSD 脏态、重启提示、钳制与 INI 往返测试。
    {
        EditableConfig base {};
        EditableConfig cur = base;
        CHECK(!has_any_changes(base, cur));
        CHECK(!has_restart_changes(base, cur, true, true, true));

        cur.ngx_dlssg_render_preset = 2;
        CHECK(has_any_changes(base, cur));
        CHECK(has_restart_changes(base, cur, true, true, true));
        const auto edits_b = build_ini_edits(cur, &base);
        CHECK(edits_b.size() == 1);
        CHECK(edits_b[0].section == "Dx11FsrBridge" &&
              edits_b[0].key == "NgxDlssgRenderPreset" &&
              edits_b[0].value == "2");

        const std::string ini_in = "[Dx11FsrBridge]\r\nNgxDlssgMode=2x\r\nNgxDlssgRenderPreset=0\r\n";
        const std::string ini_out = update_ini_text(ini_in, edits_b);
        CHECK(ini_out.find("NgxDlssgRenderPreset=2\r\n") != std::string::npos);

        cur.ngx_dlssg_render_preset = 99;
        const auto edits_oob = build_ini_edits(cur, &base);
        CHECK(edits_oob.size() == 1 && edits_oob[0].value == "3");
    }

    std::printf("BridgeOsdTest: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
