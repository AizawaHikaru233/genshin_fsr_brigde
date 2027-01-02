#include "ResearchShaderDump.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <share.h>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace
{

int g_checks = 0;
int g_failures = 0;

void check(bool cond, const char *expr, int line)
{
    ++g_checks;
    if (!cond)
    {
        ++g_failures;
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

bool write_utf16le_ini(const fs::path &path, const std::wstring &content)
{
    std::FILE *fp = _wfsopen(path.c_str(), L"wb", _SH_DENYNO);
    if (fp == nullptr)
        return false;
    const std::uint16_t bom = 0xFEFF;
    bool ok = (std::fwrite(&bom, sizeof(bom), 1, fp) == 1);
    if (ok && !content.empty())
        ok = (std::fwrite(content.data(), sizeof(wchar_t), content.size(), fp) == content.size());
    if (std::fflush(fp) != 0)
        ok = false;
    if (std::fclose(fp) != 0)
        ok = false;
    return ok;
}

bool read_all_bytes(const fs::path &path, std::vector<std::uint8_t> &out)
{
    out.clear();
    std::FILE *fp = _wfsopen(path.c_str(), L"rb", _SH_DENYNO);
    if (fp == nullptr)
        return false;
    std::uint8_t buf[4096];
    for (;;)
    {
        const std::size_t n = std::fread(buf, 1, sizeof(buf), fp);
        if (n == 0)
            break;
        out.insert(out.end(), buf, buf + n);
    }
    const bool err = (std::ferror(fp) != 0);
    std::fclose(fp);
    return !err;
}

bool has_tmp_files(const fs::path &dir)
{
    std::error_code ec;
    for (const fs::directory_entry &entry : fs::directory_iterator(dir, ec))
    {
        if (entry.path().wstring().find(L".tmp.") != std::wstring::npos)
            return true;
    }
    return false;
}

void write_dummy_file(const fs::path &path, const char *text)
{
    std::FILE *fp = _wfsopen(path.c_str(), L"wb", _SH_DENYNO);
    if (fp == nullptr)
        return;
    std::fwrite(text, 1, std::strlen(text), fp);
    std::fclose(fp);
}

bool try_create_and_probe_dir(const fs::path &base, const wchar_t *name, fs::path &out)
{
    std::error_code ec;
    const fs::path candidate = fs::absolute(base / name, ec);
    if (ec || candidate.empty())
        return false;
    fs::remove_all(candidate, ec);
    ec.clear();
    fs::create_directories(candidate, ec);
    if (ec)
        return false;
    const fs::path probe = candidate / L".probe";
    std::FILE *fp = _wfsopen(probe.c_str(), L"wb", _SH_DENYNO);
    if (fp == nullptr)
    {
        fs::remove_all(candidate, ec);
        return false;
    }
    const bool ok = (std::fwrite("1", 1, 1, fp) == 1) && (std::fclose(fp) == 0);
    DeleteFileW(probe.c_str());
    if (!ok)
    {
        fs::remove_all(candidate, ec);
        return false;
    }
    out = candidate;
    return true;
}

// 受限沙箱下 %TEMP% 可能拒绝写入，与 NgxConfigParseTest 同源：先试系统临时目录，再回退工作目录。
fs::path pick_writable_test_root()
{
    const std::wstring name = L"rsd_test_" + std::to_wstring(GetCurrentProcessId());
    fs::path chosen;
    std::error_code ec;
    const fs::path sys_tmp = fs::temp_directory_path(ec);
    if (!ec && !sys_tmp.empty() && try_create_and_probe_dir(sys_tmp, name.c_str(), chosen))
        return chosen;
    ec.clear();
    const fs::path cwd = fs::current_path(ec);
    if (!ec && !cwd.empty() && try_create_and_probe_dir(cwd, name.c_str(), chosen))
        return chosen;
    return {};
}

bool path_exists_noexcept(const fs::path &p)
{
    std::error_code ec;
    return fs::exists(p, ec) && !ec;
}

bool is_dir_noexcept(const fs::path &p)
{
    std::error_code ec;
    return fs::is_directory(p, ec) && !ec;
}

std::wstring make_ini(const std::wstring &enable,
                      const std::wstring &output_dir,
                      const std::wstring &hashes)
{
    std::wstring s = L"[ShaderDump]\r\n";
    if (!enable.empty())
        s += enable + L"\r\n";
    if (!output_dir.empty())
        s += output_dir + L"\r\n";
    if (!hashes.empty())
        s += hashes + L"\r\n";
    return s;
}

void test_unarmed_fast_path(const fs::path &out_dir)
{
    research_shader_dump::reset_for_test();
    CHECK(!research_shader_dump::is_armed());
    CHECK(!research_shader_dump::wants_cs_hook());
    const std::uint8_t data[] = { 1, 2, 3, 4 };
    CHECK(!research_shader_dump::maybe_dump_once("ps", 0x123456789ABCDEF0ull, data, sizeof(data)));
    CHECK(!path_exists_noexcept(out_dir / L"ps_123456789ABCDEF0_4.dxbc"));
}

void test_invalid_sidecar_paths(const fs::path &root)
{
    research_shader_dump::reset_for_test();
    CHECK(!research_shader_dump::arm_from_sidecar(L"").armed);
    CHECK(!research_shader_dump::arm_from_sidecar(L"relative\\ResearchShaderDump.ini").armed);
    CHECK(!research_shader_dump::arm_from_sidecar(root / L"nonexistent.ini").armed);
    CHECK(!research_shader_dump::arm_from_sidecar(root).armed);
    CHECK(!research_shader_dump::is_armed());
    CHECK(!research_shader_dump::wants_cs_hook());
}

void test_invalid_configs(const fs::path &root)
{
    const fs::path ini = root / L"bad.ini";
    const fs::path out_dir = root / L"bad_out";
    std::error_code ec;
    fs::create_directories(out_dir, ec);
    CHECK(!ec);

    const fs::path occupied_file = root / L"not_a_dir.txt";
    write_dummy_file(occupied_file, "x");
    CHECK(path_exists_noexcept(occupied_file));

    const std::wstring long_dir = L"C:\\" + std::wstring(4100, L'a');
    std::wstring hashes_65;
    for (int i = 1; i <= 65; ++i)
    {
        if (i > 1)
            hashes_65 += L",";
        // 用重复合法值凑到 65 个原始项，验证上限按原始项数而非去重后数量卡控。
        hashes_65 += (i == 65) ? L"0x1" : L"0x2";
    }

    const struct Case
    {
        const char *name;
        std::wstring ini_text;
    } cases[] = {
        { "missing_enable", make_ini(L"", L"OutputDir=" + out_dir.wstring(), L"Hashes=0x1234") },
        { "enable_0", make_ini(L"Enable=0", L"OutputDir=" + out_dir.wstring(), L"Hashes=0x1234") },
        { "enable_2", make_ini(L"Enable=2", L"OutputDir=" + out_dir.wstring(), L"Hashes=0x1234") },
        { "enable_true", make_ini(L"Enable=true", L"OutputDir=" + out_dir.wstring(), L"Hashes=0x1234") },
        { "missing_output_dir", make_ini(L"Enable=1", L"", L"Hashes=0x1234") },
        { "explicit_empty_output_dir", make_ini(L"Enable=1", L"OutputDir=", L"Hashes=0x1234") },
        { "relative_output_dir", make_ini(L"Enable=1", L"OutputDir=rel\\out", L"Hashes=0x1234") },
        { "output_dir_is_file", make_ini(L"Enable=1", L"OutputDir=" + occupied_file.wstring(), L"Hashes=0x1234") },
        { "output_dir_truncated", make_ini(L"Enable=1", L"OutputDir=" + long_dir, L"Hashes=0x1234") },
        { "missing_hashes", make_ini(L"Enable=1", L"OutputDir=" + out_dir.wstring(), L"") },
        { "explicit_empty_hashes", make_ini(L"Enable=1", L"OutputDir=" + out_dir.wstring(), L"Hashes=") },
        { "bare_0x", make_ini(L"Enable=1", L"OutputDir=" + out_dir.wstring(), L"Hashes=0x") },
        { "bare_0X", make_ini(L"Enable=1", L"OutputDir=" + out_dir.wstring(), L"Hashes=0X") },
        { "zero_hash", make_ini(L"Enable=1", L"OutputDir=" + out_dir.wstring(), L"Hashes=0") },
        { "zero_hex_hash", make_ini(L"Enable=1", L"OutputDir=" + out_dir.wstring(), L"Hashes=0x0") },
        { "overflow_17_digits", make_ini(L"Enable=1", L"OutputDir=" + out_dir.wstring(), L"Hashes=0x10000000000000000") },
        { "leading_zero_17_digits", make_ini(L"Enable=1", L"OutputDir=" + out_dir.wstring(), L"Hashes=0x0123456789ABCDEF0") },
        { "trailing_comma", make_ini(L"Enable=1", L"OutputDir=" + out_dir.wstring(), L"Hashes=0x1234,") },
        { "leading_comma", make_ini(L"Enable=1", L"OutputDir=" + out_dir.wstring(), L"Hashes=,0x1234") },
        { "empty_middle_item", make_ini(L"Enable=1", L"OutputDir=" + out_dir.wstring(), L"Hashes=0x1234,,0x5678") },
        { "internal_space", make_ini(L"Enable=1", L"OutputDir=" + out_dir.wstring(), L"Hashes=0x12 34") },
        { "plus_sign", make_ini(L"Enable=1", L"OutputDir=" + out_dir.wstring(), L"Hashes=+0x1234") },
        { "minus_sign", make_ini(L"Enable=1", L"OutputDir=" + out_dir.wstring(), L"Hashes=-0x1234") },
        { "invalid_char", make_ini(L"Enable=1", L"OutputDir=" + out_dir.wstring(), L"Hashes=0x123G") },
        { "hashes_65_items", make_ini(L"Enable=1", L"OutputDir=" + out_dir.wstring(), L"Hashes=" + hashes_65) },
    };

    for (const Case &c : cases)
    {
        research_shader_dump::reset_for_test();
        CHECK(write_utf16le_ini(ini, c.ini_text));
        const research_shader_dump::ArmResult ar = research_shader_dump::arm_from_sidecar(ini);
        if (ar.armed)
            std::fprintf(stderr, "Unexpected armed for case=%s\n", c.name);
        CHECK(!ar.armed);
        CHECK(!research_shader_dump::is_armed());
        CHECK(!research_shader_dump::wants_cs_hook());
    }
}

void test_64_hashes_boundary(const fs::path &root)
{
    research_shader_dump::reset_for_test();
    const fs::path ini = root / L"ok64.ini";
    const fs::path out_dir = root / L"out64";
    std::wstring hashes_64;
    for (int i = 1; i <= 64; ++i)
    {
        if (i > 1)
            hashes_64 += L",";
        wchar_t buf[32] {};
        std::swprintf(buf, 32, L"0x%X", i);
        hashes_64 += buf;
    }
    CHECK(write_utf16le_ini(ini, make_ini(L"Enable=1", L"OutputDir=" + out_dir.wstring(), L"Hashes=" + hashes_64)));
    const research_shader_dump::ArmResult ar = research_shader_dump::arm_from_sidecar(ini);
    CHECK(ar.armed);
    CHECK(ar.hash_count == 64);
    CHECK(is_dir_noexcept(out_dir));
}

void test_valid_dump_and_filters(const fs::path &root)
{
    research_shader_dump::reset_for_test();
    const fs::path ini = root / L"valid.ini";
    // 多级不存在目录，验证 N3 create_directories。
    const fs::path out_dir = root / L"nested" / L"lvl2" / L"dumps";
    constexpr std::uint64_t kPsHash = 0x25180CED807AD7CBull;
    constexpr std::uint64_t kCsHash = 0x1BE96F5F3C9121A7ull;

    const std::wstring text = make_ini(
        L"Enable=1",
        L"OutputDir=" + out_dir.wstring(),
        L"Hashes= 0x25180ced807ad7cb , 1BE96F5F3C9121A7 ");
    CHECK(write_utf16le_ini(ini, text));

    const research_shader_dump::ArmResult ar = research_shader_dump::arm_from_sidecar(ini);
    CHECK(ar.armed);
    CHECK(ar.hash_count == 2);
    CHECK(research_shader_dump::is_armed());
    CHECK(research_shader_dump::wants_cs_hook());

    const std::vector<std::uint8_t> ps_bytes = { 'D', 'X', 'B', 'C', 0x01, 0x02, 0xFF, 0x00 };
    const std::vector<std::uint8_t> cs_bytes = { 'D', 'X', 'B', 'C', 0x10, 0x20, 0x30, 0x40, 0x50 };

    // 非白名单与非法 stage 必须拒绝。
    CHECK(!research_shader_dump::maybe_dump_once("ps", 0xDEADBEEFull, ps_bytes.data(), ps_bytes.size()));
    CHECK(!research_shader_dump::maybe_dump_once("vs", kPsHash, ps_bytes.data(), ps_bytes.size()));
    CHECK(!research_shader_dump::maybe_dump_once(nullptr, kPsHash, ps_bytes.data(), ps_bytes.size()));
    CHECK(!research_shader_dump::maybe_dump_once("", kPsHash, ps_bytes.data(), ps_bytes.size()));
    CHECK(!research_shader_dump::maybe_dump_once("PS", kPsHash, ps_bytes.data(), ps_bytes.size()));

    // 合法 ps 与 cs 落盘并逐字节校验。
    CHECK(research_shader_dump::maybe_dump_once("ps", kPsHash, ps_bytes.data(), ps_bytes.size()));
    CHECK(research_shader_dump::maybe_dump_once("cs", kCsHash, cs_bytes.data(), cs_bytes.size()));

    const fs::path ps_file = out_dir / L"ps_25180CED807AD7CB_8.dxbc";
    const fs::path cs_file = out_dir / L"cs_1BE96F5F3C9121A7_9.dxbc";
    CHECK(path_exists_noexcept(ps_file));
    CHECK(path_exists_noexcept(cs_file));
    CHECK(!has_tmp_files(out_dir));

    std::vector<std::uint8_t> readback;
    CHECK(read_all_bytes(ps_file, readback));
    CHECK(readback == ps_bytes);
    CHECK(read_all_bytes(cs_file, readback));
    CHECK(readback == cs_bytes);

    // 同哈希二次调用不得重写原文件。
    const std::vector<std::uint8_t> other = { 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x11, 0x22 };
    CHECK(!research_shader_dump::maybe_dump_once("ps", kPsHash, other.data(), other.size()));
    CHECK(read_all_bytes(ps_file, readback));
    CHECK(readback == ps_bytes);
}

void test_write_failure_keeps_claimed(const fs::path &root)
{
    research_shader_dump::reset_for_test();
    const fs::path ini = root / L"fail_move.ini";
    const fs::path out_dir = root / L"fail_move_out";
    std::error_code ec;
    fs::create_directories(out_dir, ec);
    CHECK(!ec);

    constexpr std::uint64_t kHash = 0xFEAC669E48FD931Eull;
    const std::vector<std::uint8_t> bytes = { 0x44, 0x58, 0x42, 0x43 };
    // 在目标最终文件名位置预建同名目录，确定性触发 MoveFileExW 失败。
    const fs::path blocker_dir = out_dir / L"ps_FEAC669E48FD931E_4.dxbc";
    fs::create_directories(blocker_dir, ec);
    CHECK(!ec);

    CHECK(write_utf16le_ini(ini, make_ini(L"Enable=1", L"OutputDir=" + out_dir.wstring(), L"Hashes=0xFEAC669E48FD931E")));
    CHECK(research_shader_dump::arm_from_sidecar(ini).armed);

    CHECK(!research_shader_dump::maybe_dump_once("ps", kHash, bytes.data(), bytes.size()));
    CHECK(!has_tmp_files(out_dir));

    // 移除障碍目录后，同一哈希仍因已认领而不再重试（防 I/O 风暴）。
    fs::remove(blocker_dir, ec);
    CHECK(!path_exists_noexcept(blocker_dir));
    CHECK(!research_shader_dump::maybe_dump_once("ps", kHash, bytes.data(), bytes.size()));
    CHECK(!path_exists_noexcept(blocker_dir));
}

void test_concurrent_dedup(const fs::path &root)
{
    research_shader_dump::reset_for_test();
    const fs::path ini = root / L"race.ini";
    const fs::path out_dir = root / L"race_out";
    constexpr std::uint64_t kHash = 0xBE162B710C1BFC29ull;

    CHECK(write_utf16le_ini(ini, make_ini(L"Enable=1", L"OutputDir=" + out_dir.wstring(), L"Hashes=0xBE162B710C1BFC29")));
    CHECK(research_shader_dump::arm_from_sidecar(ini).armed);

    std::vector<std::uint8_t> payload(1592);
    for (std::size_t i = 0; i < payload.size(); ++i)
        payload[i] = static_cast<std::uint8_t>((i * 37u + 13u) & 0xFFu);

    constexpr int kThreads = 8;
    std::atomic<int> ready { 0 };
    std::atomic<bool> go { false };
    std::atomic<int> wins { 0 };
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t)
    {
        threads.emplace_back([&]()
        {
            ready.fetch_add(1, std::memory_order_release);
            while (!go.load(std::memory_order_acquire))
                std::this_thread::yield();
            if (research_shader_dump::maybe_dump_once("ps", kHash, payload.data(), payload.size()))
                wins.fetch_add(1, std::memory_order_relaxed);
        });
    }
    while (ready.load(std::memory_order_acquire) < kThreads)
        std::this_thread::yield();
    go.store(true, std::memory_order_release);
    for (std::thread &th : threads)
        th.join();

    CHECK(wins.load() == 1);
    const fs::path out_file = out_dir / L"ps_BE162B710C1BFC29_1592.dxbc";
    CHECK(path_exists_noexcept(out_file));
    CHECK(!has_tmp_files(out_dir));
    std::vector<std::uint8_t> readback;
    CHECK(read_all_bytes(out_file, readback));
    CHECK(readback == payload);
}

void test_detach_stops_dump(const fs::path &root)
{
    research_shader_dump::reset_for_test();
    const fs::path ini = root / L"detach.ini";
    const fs::path out_dir = root / L"detach_out";
    constexpr std::uint64_t kHash = 0x1122334455667788ull;

    CHECK(write_utf16le_ini(ini, make_ini(L"Enable=1", L"OutputDir=" + out_dir.wstring(), L"Hashes=0x1122334455667788")));
    CHECK(research_shader_dump::arm_from_sidecar(ini).armed);

    research_shader_dump::mark_detached();
    CHECK(!research_shader_dump::is_armed());
    CHECK(!research_shader_dump::wants_cs_hook());
    const std::uint8_t data[] = { 9, 8, 7, 6 };
    CHECK(!research_shader_dump::maybe_dump_once("cs", kHash, data, sizeof(data)));
    CHECK(!path_exists_noexcept(out_dir / L"cs_1122334455667788_4.dxbc"));
}

} // namespace

int main()
{
    const fs::path root = pick_writable_test_root();
    CHECK(!root.empty());
    if (root.empty())
    {
        std::printf("=== %d checks, %d failures ===\n", g_checks, g_failures);
        return 1;
    }

    std::error_code ec;
    const fs::path unarmed_out = root / L"unarmed_out";
    fs::create_directories(unarmed_out, ec);
    CHECK(!ec);

    test_unarmed_fast_path(unarmed_out);
    test_invalid_sidecar_paths(root);
    test_invalid_configs(root);
    test_64_hashes_boundary(root);
    test_valid_dump_and_filters(root);
    test_write_failure_keeps_claimed(root);
    test_concurrent_dedup(root);
    test_detach_stops_dump(root);

    fs::remove_all(root, ec);

    std::printf("=== %d checks, %d failures ===\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
