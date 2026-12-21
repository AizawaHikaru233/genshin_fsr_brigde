#include "PaimonImageMenu.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace
{
int g_failures = 0;

void check(bool condition, const char *expr, int line)
{
    if (!condition)
    {
        std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)
#define REQUIRE(expr) do { if (!(expr)) { check(false, #expr, __LINE__); return; } } while (false)

struct TempDir
{
    std::filesystem::path path;

    TempDir()
    {
        const auto base = std::filesystem::temp_directory_path();
        path = base / (L"paimon-menu-test-" +
            std::to_wstring(GetCurrentProcessId()) + L"-" +
            std::to_wstring(GetTickCount64()));
        std::filesystem::create_directories(path);
    }

    ~TempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void write_raw(const std::filesystem::path &path, const std::string &bytes)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::string read_raw(const std::filesystem::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(
        (std::istreambuf_iterator<char>(in)),
        std::istreambuf_iterator<char>());
}

void test_t1_labels()
{
    using namespace paimon_image_menu;
    const std::wstring_view fps_120 = fps_label(120, false);
    const std::wstring_view fps_120_p = fps_label(120, true);
    CHECK(fps_120 == L"120");
    CHECK(fps_120_p == L"120*");
    CHECK(fps_120.data() == fps_label(120, false).data());
    CHECK(fps_label(240, false) == L"240");
    CHECK(fps_label(200, false).empty());
    CHECK(custom_fps_fallback_label(false) == L"自定");
    CHECK(custom_fps_fallback_label(true) == L"自定*");

    CHECK(aa_label(AaDisplay::Fsr4, false) == L"FSR 4");
    CHECK(aa_label(AaDisplay::Fsr4, true) == L"FSR 4*");
    CHECK(aa_label(AaDisplay::Dlss, false) == L"DLSS");
    CHECK(aa_label(AaDisplay::Dlss, true) == L"DLSS*");
    CHECK(aa_label(AaDisplay::Dlaa, false) == L"DLAA");
    CHECK(aa_label(AaDisplay::Dlaa, true).empty());
    CHECK(aa_label(AaDisplay::Unknown, false).empty());
    CHECK(aa_label(AaDisplay::Dlss, false).data() == aa_label(AaDisplay::Dlss, false).data());
}

void test_t2_fps_and_options()
{
    using namespace paimon_image_menu;
    const auto opts = fps_options();
    REQUIRE(opts.size() == 3);
    CHECK(opts[0] == 30 && opts[1] == 60 && opts[2] == 120);

    TempDir tmp;
    const auto json_path = tmp.path / L"fps_config.json";
    write_raw(json_path,
        "\xEF\xBB\xBF{\r\n"
        "  \"GamePath\": \"F:\\\\Games\\\\YuanShen.exe\",\r\n"
        "  \"Nested\": { \"FPSTarget\": 60 },\r\n"
        "  \"DllList\": [\"a.dll\", \"b.dll\"],\r\n"
        "  \"FPSTarget\": 240\r\n"
        "}\r\n");
    Snapshot snap;
    REQUIRE(read_snapshot(FileKind::FpsJson, json_path, snap).ok());
    std::string val;
    CHECK(read_value(snap, Key::FpsTarget, val).ok());
    CHECK(val == "240");

    // 写入在所有权闭环前保持拒绝
    const Edit edit { Key::FpsTarget, "120" };
    Transaction tx;
    CHECK(prepare_transaction(snap, std::span<const Edit>(&edit, 1), tx).error == Error::Unsupported);
    CHECK(!tx.valid());
    CHECK(commit(tx).error == Error::InvalidValue);

    // 转义根键必须被解码识别，且与字面键构成重复键
    write_raw(json_path, "{\"\\u0046PSTarget\": 120}");
    REQUIRE(read_snapshot(FileKind::FpsJson, json_path, snap).ok());
    CHECK(read_value(snap, Key::FpsTarget, val).ok());
    CHECK(val == "120");
    write_raw(json_path, "{\"\\u0046PSTarget\": 120, \"FPSTarget\": 240}");
    REQUIRE(read_snapshot(FileKind::FpsJson, json_path, snap).ok());
    CHECK(read_value(snap, Key::FpsTarget, val).error == Error::DuplicateKey);

    // 超出 uint32_t 范围拒绝
    write_raw(json_path, "{\"FPSTarget\": 4294967296}");
    REQUIRE(read_snapshot(FileKind::FpsJson, json_path, snap).ok());
    CHECK(read_value(snap, Key::FpsTarget, val).error == Error::InvalidFormat);

    // 非法 UTF-8 拒绝
    write_raw(json_path, std::string("{\"GamePath\":\"\xFF\",\"FPSTarget\":120}", 32));
    REQUIRE(read_snapshot(FileKind::FpsJson, json_path, snap).ok());
    CHECK(read_value(snap, Key::FpsTarget, val).error == Error::InvalidFormat);

    // 尾随垃圾拒绝
    write_raw(json_path, "{\"FPSTarget\": 120} trailing");
    REQUIRE(read_snapshot(FileKind::FpsJson, json_path, snap).ok());
    CHECK(read_value(snap, Key::FpsTarget, val).error == Error::InvalidFormat);
}

void test_t3_aa_and_fsr4()
{
    using namespace paimon_image_menu;
    CHECK(can_write_sr(SrOwner::Unknown));
    CHECK(can_write_sr(SrOwner::Game));
    CHECK(can_write_sr(SrOwner::Bridge));
    CHECK(can_write_sr(SrOwner::OptiScaler));
    CHECK(!can_write_sr(SrOwner::Conflict));

    // 0.999 样本（2556x1438 -> 2560x1440）不得判为 DLAA
    AaObservation obs_0999 { AaDisplay::Dlss, 2556, 1438, 2560, 1440, true };
    CHECK(derive_aa_display(obs_0999) == AaDisplay::Dlss);

    // 1:1 且实际档位确认为 DLAA
    AaObservation obs_dlaa { AaDisplay::Dlss, 2560, 1440, 2560, 1440, true };
    CHECK(derive_aa_display(obs_dlaa) == AaDisplay::Dlaa);

    // 1:1 但档位未知或非 DLAA，保守显示 DLSS
    AaObservation obs_unknown_q { AaDisplay::Dlss, 2560, 1440, 2560, 1440, std::nullopt };
    CHECK(derive_aa_display(obs_unknown_q) == AaDisplay::Dlss);
    AaObservation obs_false_q { AaDisplay::Dlss, 2560, 1440, 2560, 1440, false };
    CHECK(derive_aa_display(obs_false_q) == AaDisplay::Dlss);

    // 超采样输入 != 输出，保守显示 DLSS
    AaObservation obs_ss { AaDisplay::Dlss, 3840, 2160, 2560, 1440, true };
    CHECK(derive_aa_display(obs_ss) == AaDisplay::Dlss);

    // FSR 4 单槽与策略读取/写回/回滚
    CHECK(aa_target_label(AaChoice::Fsr4) == AaDisplay::Fsr4);
    TempDir tmp;
    const auto opti = tmp.path / L"OptiScaler.ini";
    const std::string opti_orig =
        "[FSR]\r\n"
        "Fsr4Update=true ; keep comment\r\n"
        "Fsr4ForceEnableInt8=2\r\n"
        "UpscalerIndex=1\r\n";
    write_raw(opti, opti_orig);
    Snapshot snap;
    REQUIRE(read_snapshot(FileKind::OptiScalerIni, opti, snap).ok());
    Fsr4Policy policy;
    CHECK(read_fsr4_policy(snap, policy).ok());
    CHECK(policy.update == Fsr4Update::Enabled);
    CHECK(policy.int8 == Fsr4Int8::ForceRdna2);
    CHECK(policy.upscaler_index.has_value() && *policy.upscaler_index == 1u);

    const Edit opti_edit { Key::Fsr4ForceEnableInt8, "1" };
    Transaction opti_tx;
    REQUIRE(prepare_transaction(snap, std::span<const Edit>(&opti_edit, 1), opti_tx).ok());
    CHECK(commit(opti_tx).ok());
    CHECK(read_snapshot(FileKind::OptiScalerIni, opti, snap).ok());
    CHECK(read_fsr4_policy(snap, policy).ok() && policy.int8 == Fsr4Int8::Force);
    CHECK(rollback(opti_tx).ok());
    CHECK(read_raw(opti) == opti_orig);

    // 非法策略值拒绝
    write_raw(opti, "[FSR]\r\nFsr4ForceEnableInt8=9\r\n");
    REQUIRE(read_snapshot(FileKind::OptiScalerIni, opti, snap).ok());
    CHECK(read_fsr4_policy(snap, policy).error == Error::InvalidFormat);
}

void test_t4_transactions()
{
    using namespace paimon_image_menu;
    TempDir tmp;
    const auto ini_path = tmp.path / L"中文目录" / L"Dx11FsrBridge.ini";
    std::filesystem::create_directories(ini_path.parent_path());
    const std::string original =
        "\xEF\xBB\xBF[Dx11FsrBridge]\r\n"
        "Ffx12Backend=auto ; keep me\r\n"
        "\r\n"
        "[Log.Categories]\r\n"
        "Ffx12Backend=debug\r\n";
    write_raw(ini_path, original);

    Snapshot snap;
    REQUIRE(read_snapshot(FileKind::BridgeIni, ini_path, snap).ok());
    const Edit edits[] {
        { Key::Ffx12Backend, "ngx" },
        { Key::Ffx12Version, "fsr3.x" }
    };
    Transaction tx;
    REQUIRE(prepare_transaction(snap, edits, tx).ok());
    REQUIRE(tx.valid());
    REQUIRE(tx.changes().size() == 2);
    CHECK(!tx.changes()[0].created && tx.changes()[0].before == "auto");
    CHECK(tx.changes()[1].created && !tx.changes()[1].before.has_value());
    CHECK(tx.after_bytes().starts_with("\xEF\xBB\xBF"));
    // BridgeIni 行尾注释应上移为独立注释行，确保真实 GetPrivateProfileStringW 精确读回 "ngx"。
    CHECK(tx.after_bytes().find("; keep me\r\nFfx12Backend=ngx\r\n") != std::string_view::npos);
    CHECK(tx.after_bytes().find("Ffx12Version=fsr3.x\r\n") != std::string_view::npos);
    CHECK(tx.after_bytes().find("[Log.Categories]\r\nFfx12Backend=debug\r\n") != std::string_view::npos);

    CHECK(commit(tx).ok());
    CHECK(read_raw(ini_path) == tx.after_bytes());

    // 真实 Win32 GetPrivateProfileStringW 回读契约验证（Windows INI API 不识别 UTF-8 BOM；与 Deploy-Bridge.ps1 一致使用无 BOM UTF-8）
    const auto win32_ini = tmp.path / L"中文目录" / L"Dx11FsrBridge.nobom.ini";
    write_raw(win32_ini,
        "[Dx11FsrBridge]\r\n"
        "Ffx12Backend=auto ; keep me\r\n");
    Snapshot win32_snap;
    REQUIRE(read_snapshot(FileKind::BridgeIni, win32_ini, win32_snap).ok());
    const Edit win32_edit { Key::Ffx12Backend, "ngx" };
    Transaction win32_tx;
    REQUIRE(prepare_transaction(win32_snap, std::span<const Edit>(&win32_edit, 1), win32_tx).ok());
    REQUIRE(commit(win32_tx).ok());
    wchar_t win32_buf[64] {};
    GetPrivateProfileStringW(L"Dx11FsrBridge", L"Ffx12Backend", L"",
                             win32_buf, static_cast<DWORD>(std::size(win32_buf)), win32_ini.c_str());
    CHECK(std::wstring(win32_buf) == L"ngx");

    // 回滚恢复原文件并自然移除新增键
    CHECK(rollback(tx).ok());
    CHECK(read_raw(ini_path) == original);

    // 外部修改保护：提交与回滚均返回 ExternalChange
    write_raw(ini_path, original + "; external\r\n");
    CHECK(commit(tx).error == Error::ExternalChange);
    CHECK(rollback(tx).error == Error::ExternalChange);

    // 非法段头拒绝（防止跨段误写）
    write_raw(ini_path, "[Dx11FsrBridge]\nFfx12Backend=auto\n[Log.Categories] trailing\nFfx12Backend=debug\n");
    REQUIRE(read_snapshot(FileKind::BridgeIni, ini_path, snap).ok());
    const Edit bad_edit { Key::Ffx12Backend, "native" };
    CHECK(prepare_transaction(snap, std::span<const Edit>(&bad_edit, 1), tx).error == Error::InvalidFormat);

    // 默认构造的未准备 Transaction 拒绝提交/回滚
    Transaction empty_tx;
    CHECK(!empty_tx.valid());
    CHECK(commit(empty_tx).error == Error::InvalidValue);
    CHECK(rollback(empty_tx).error == Error::InvalidValue);

    // 重复键拒绝
    write_raw(ini_path, "[Dx11FsrBridge]\nFfx12Backend=auto\nFfx12Backend=ngx\n");
    REQUIRE(read_snapshot(FileKind::BridgeIni, ini_path, snap).ok());
    CHECK(prepare_transaction(snap, std::span<const Edit>(&bad_edit, 1), tx).error == Error::DuplicateKey);

    // UTF-16 文件拒绝
    write_raw(ini_path, std::string("\xFF\xFE[\0D\0]\0", 8));
    REQUIRE(read_snapshot(FileKind::BridgeIni, ini_path, snap).ok());
    CHECK(prepare_transaction(snap, std::span<const Edit>(&bad_edit, 1), tx).error == Error::InvalidFormat);

    // 同一事务内重复编辑同一键拒绝
    write_raw(ini_path, "[Dx11FsrBridge]\nFfx12Backend=auto\n");
    REQUIRE(read_snapshot(FileKind::BridgeIni, ini_path, snap).ok());
    const Edit dup_edits[] {
        { Key::Ffx12Backend, "ngx" },
        { Key::Ffx12Backend, "native" }
    };
    CHECK(prepare_transaction(snap, dup_edits, tx).error == Error::DuplicateKey);
}

void test_t5_preview_timers()
{
    using namespace paimon_image_menu;
    using namespace std::chrono_literals;
    const TimePoint t0 {};
    PreviewState st {};

    slider_changed(st, t0);
    CHECK(poll_preview(st, t0 + k_slider_debounce - 1ms) == PreviewAction::None);
    CHECK(poll_preview(st, t0 + k_slider_debounce) == PreviewAction::Apply);
    CHECK(poll_preview(st, t0 + k_slider_debounce + 50ms) == PreviewAction::None);

    // 15s 还原窗口：按严格单调时间测试连续拖动不覆盖最初基线
    const TimePoint t_applied = t0 + k_slider_debounce;
    preview_applied(st, t_applied);
    slider_changed(st, t_applied + 5s);
    preview_applied(st, t_applied + 5s); // 不应把 revert_at 推迟到 +20s
    CHECK(poll_preview(st, t_applied + 5s + k_slider_debounce) == PreviewAction::Apply);

    // 在 revert_at - k_slider_debounce 触发滑动：apply 与 revert 在 t_applied + k_preview_timeout 精确同时到期
    const TimePoint t_race = t_applied + k_preview_timeout - k_slider_debounce;
    slider_changed(st, t_race);
    CHECK(poll_preview(st, t_applied + k_preview_timeout - 1ms) == PreviewAction::None);
    // 精确同时到期时 Revert 优先于 Apply，且只触发一次
    CHECK(poll_preview(st, t_applied + k_preview_timeout) == PreviewAction::Revert);
    CHECK(poll_preview(st, t_applied + k_preview_timeout + 5s) == PreviewAction::None);

    // 显式确认清空所有挂起动作
    slider_changed(st, t0);
    preview_applied(st, t0);
    confirm_preview(st);
    CHECK(poll_preview(st, t0 + k_preview_timeout + 5s) == PreviewAction::None);
}

void test_t6_health()
{
    using namespace paimon_image_menu;
    Capabilities caps {
        Health::HookUnavailable,
        Health::MissingDependency,
        Health::Ready,
        Health::Unsupported
    };

    // 所有 16 种开关组合：总开关关则全部 Disabled
    for (int mask = 0; mask < 16; ++mask)
    {
        Config cfg {
            (mask & 1) != 0,
            (mask & 2) != 0,
            (mask & 4) != 0,
            (mask & 8) != 0
        };
        const HealthStatus st = evaluate_health(cfg, caps);
        if (!cfg.enabled)
        {
            CHECK(st.menu == Health::Disabled);
            CHECK(st.fps == Health::Disabled);
            CHECK(st.aa == Health::Disabled);
            CHECK(st.reshade == Health::Disabled);
        }
        else
        {
            CHECK(st.menu == Health::HookUnavailable);
            CHECK(st.fps == (cfg.fps ? Health::MissingDependency : Health::Disabled));
            CHECK(st.aa == (cfg.aa ? Health::Ready : Health::Disabled));
            CHECK(st.reshade == (cfg.reshade ? Health::Unsupported : Health::Disabled));
        }
    }
}
} // namespace

int main()
{
    test_t1_labels();
    test_t2_fps_and_options();
    test_t3_aa_and_fsr4();
    test_t4_transactions();
    test_t5_preview_timers();
    test_t6_health();
    if (g_failures != 0)
    {
        std::cerr << "PaimonImageMenuTest FAILED: " << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "PaimonImageMenuTest PASSED (6 groups)\n";
    return 0;
}
