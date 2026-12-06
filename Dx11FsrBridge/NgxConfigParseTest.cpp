// NgxConfigParseTest.cpp —— `NgxConfigParse.h` 的纯函数单测与 Win32 INI 集成测试。
//
// 为什么除了纯函数还要测 GetPrivateProfileStringW：
//   INI 读取链路的契约分布在 Win32 与解析器两侧（截断返回 nSize - 1、外层双引号剥离、
//   UTF-16LE 带 BOM 读取、缺键回落默认值等）。只测纯函数无法钉死 Win32 实测返回口径，
//   因此在同一无 GPU / 无 NGX 的宿主单测中一并验证。

#include "NgxConfigParse.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <clocale>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>

using namespace ngx_config;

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

void check_accept(const wchar_t *s, float expected, const char *tag, int line)
{
    const std::size_t count = std::char_traits<wchar_t>::length(s);
    const FloatParseResult r = parse_ini_decimal_float(s, count, count + 2);
    ++g_checks;
    if (!r.ok || r.value != expected)
    {
        ++g_failures;
        std::printf("FAIL [line %d] %s: got ok=%d val=%.9g, want ok=1 val=%.9g\n",
                    line, tag, r.ok ? 1 : 0, static_cast<double>(r.value), static_cast<double>(expected));
    }
}

void check_reject(const wchar_t *s, const char *tag, int line)
{
    const std::size_t count = std::char_traits<wchar_t>::length(s);
    const FloatParseResult r = parse_ini_decimal_float(s, count, count + 2);
    ++g_checks;
    if (r.ok || r.value != 0.0f)
    {
        ++g_failures;
        std::printf("FAIL [line %d] %s: got ok=%d val=%.9g, want ok=0 val=0\n",
                    line, tag, r.ok ? 1 : 0, static_cast<double>(r.value));
    }
}

#define CHECK_ACCEPT(s, val) check_accept((s), (val), #s, __LINE__)
#define CHECK_REJECT(s) check_reject((s), #s, __LINE__)

class LocaleGuard
{
public:
    LocaleGuard()
    {
        const char *cur = std::setlocale(LC_NUMERIC, nullptr);
        if (cur != nullptr)
            saved_ = cur;
    }

    ~LocaleGuard()
    {
        std::setlocale(LC_NUMERIC, saved_.empty() ? "C" : saved_.c_str());
    }

    LocaleGuard(const LocaleGuard &) = delete;
    LocaleGuard &operator=(const LocaleGuard &) = delete;

private:
    std::string saved_;
};

class TempFileGuard
{
public:
    explicit TempFileGuard(std::wstring path)
        : path_(std::move(path))
    {
    }

    ~TempFileGuard()
    {
        if (!path_.empty())
            DeleteFileW(path_.c_str());
    }

    TempFileGuard(const TempFileGuard &) = delete;
    TempFileGuard &operator=(const TempFileGuard &) = delete;

    const std::wstring &path() const noexcept
    {
        return path_;
    }

private:
    std::wstring path_;
};

void test_pure_normal_and_range()
{
    CHECK_ACCEPT(L"1.0", 1.0f);
    CHECK_ACCEPT(L"2.5", 2.5f);
    CHECK_ACCEPT(L"0.5", 0.5f);
    CHECK_ACCEPT(L".5", 0.5f);
    CHECK_ACCEPT(L"64", 64.0f);
    CHECK_ACCEPT(L"1e1", 10.0f);
    CHECK_ACCEPT(L"+1.25", 1.25f);
    CHECK_ACCEPT(L"  1.5  ", 1.5f);
    CHECK_ACCEPT(L"1.0\t", 1.0f);
    CHECK_ACCEPT(L"0.03125", 0.03125f);

    // 语法合法但超出 set_depth_scale(0, 64] 业务范围：验证解析层与业务范围裁决职责分离。
    CHECK_ACCEPT(L"0", 0.0f);
    CHECK_ACCEPT(L"-0.0", -0.0f);
    CHECK_ACCEPT(L"-1.5", -1.5f);
    CHECK_ACCEPT(L"65.0", 65.0f);
}

void test_pure_reject_garbage_and_non_ascii()
{
    CHECK_REJECT(L"1.0abc");
    CHECK_REJECT(L"1.0 2.0");
    CHECK_REJECT(L"1.0;");
    CHECK_REJECT(L"1.0f");
    CHECK_REJECT(L"1,5");

    // 内嵌 NUL 必须被可见 ASCII 校验拦截。
    const wchar_t embedded_nul[] = L"1.0\0abc";
    const FloatParseResult r_nul = parse_ini_decimal_float(embedded_nul, 7, 16);
    CHECK(!r_nul.ok && r_nul.value == 0.0f);

    CHECK_REJECT(L"\u00A01.0");
    CHECK_REJECT(L"\u30001.0");
    CHECK_REJECT(L"1.0\u3000");
    CHECK_REJECT(L"1.0\u4E2D");

    CHECK_REJECT(L"");
    const wchar_t non_empty[] = L"1.0";
    const FloatParseResult r_zero = parse_ini_decimal_float(non_empty, 0, 4);
    CHECK(!r_zero.ok && r_zero.value == 0.0f);

    CHECK_REJECT(L"   ");
    CHECK_REJECT(L"abc");
    CHECK_REJECT(L"+");
    CHECK_REJECT(L"-");
    CHECK_REJECT(L".");
    CHECK_REJECT(L"++1.0");
    CHECK_REJECT(L"+-1.0");
    CHECK_REJECT(L"-+1.0");
}

void test_pure_reject_hex_and_nonfinite()
{
    CHECK_REJECT(L"0x10");
    CHECK_REJECT(L"0X10");
    CHECK_REJECT(L"0x1p0");
    CHECK_REJECT(L"+0x1p0");
    CHECK_REJECT(L"-0x1p0");

    CHECK_REJECT(L"nan");
    CHECK_REJECT(L"NaN");
    CHECK_REJECT(L"inf");
    CHECK_REJECT(L"-inf");
    CHECK_REJECT(L"+inf");
    CHECK_REJECT(L"1e50");
    CHECK_REJECT(L"1e500");
    CHECK_REJECT(L"1e-50");
    CHECK_REJECT(L"1e-400");
}

void test_pure_capacity_and_truncation()
{
    const wchar_t dummy[] = L"1";
    CHECK(!parse_ini_decimal_float(nullptr, 1, 4).ok);
    CHECK(!parse_ini_decimal_float(dummy, 0, 0).ok);
    CHECK(!parse_ini_decimal_float(dummy, 0, 1).ok);
    CHECK(!parse_ini_decimal_float(dummy, 1, 2).ok);

    const wchar_t no_nul[4] = {L'1', L'.', L'0', L'x'};
    CHECK(!parse_ini_decimal_float(no_nul, 3, 4).ok);

    // buf_cap == 3 最小可成功容量边界：count=1 放行，count=2 拒绝（保守截断）。
    const wchar_t cap3_ok[3] = {L'2', L'\0', L'\0'};
    const FloatParseResult r_cap3_ok = parse_ini_decimal_float(cap3_ok, 1, 3);
    CHECK(r_cap3_ok.ok && r_cap3_ok.value == 2.0f);

    const wchar_t cap3_trunc[3] = {L'2', L'0', L'\0'};
    CHECK(!parse_ini_decimal_float(cap3_trunc, 2, 3).ok);

    // buf_cap == 64 成对边界：count=62 放行且不溢出，count=63 拒绝。
    std::wstring s62 = L"1.";
    s62.append(60, L'0');
    wchar_t buf64[64] {};
    for (std::size_t i = 0; i < s62.size(); ++i)
        buf64[i] = s62[i];
    const FloatParseResult r_62 = parse_ini_decimal_float(buf64, 62, 64);
    CHECK(r_62.ok && r_62.value == 1.0f);

    buf64[62] = L'0';
    buf64[63] = L'\0';
    CHECK(!parse_ini_decimal_float(buf64, 63, 64).ok);

    // 超过 kMaxTokenLen (128) 必须拒绝。
    std::wstring s129 = L"1.";
    s129.append(127, L'0');
    CHECK(!parse_ini_decimal_float(s129.c_str(), s129.size(), 200).ok);
}

void test_pure_locale_independence()
{
    LocaleGuard guard;
    const char *loc = std::setlocale(LC_NUMERIC, "de-DE");
    if (loc == nullptr)
    {
        std::printf("INFO locale de-DE not installed; skipping non-C locale check\n");
        return;
    }

    CHECK_ACCEPT(L"1.0", 1.0f);
    CHECK_REJECT(L"1,5");
}

bool try_write_bytes(const std::filesystem::path &p, const void *data, std::size_t bytes)
{
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open())
        return false;
    ofs.write(static_cast<const char *>(data), static_cast<std::streamsize>(bytes));
    ofs.flush();
    const bool good = ofs.good();
    ofs.close();
    return good && !ofs.fail();
}

std::filesystem::path pick_writable_dir()
{
    const DWORD pid = GetCurrentProcessId();
    const std::wstring probe_name = L"ngx_cfg_probe_" + std::to_wstring(pid) + L".tmp";

    std::error_code ec;
    const std::filesystem::path sys_tmp = std::filesystem::temp_directory_path(ec);
    if (!ec && !sys_tmp.empty())
    {
        const std::filesystem::path probe = std::filesystem::absolute(sys_tmp / probe_name, ec);
        if (!ec && try_write_bytes(probe, "1", 1))
        {
            DeleteFileW(probe.c_str());
            return sys_tmp;
        }
    }

    const std::filesystem::path cwd = std::filesystem::current_path(ec);
    if (!ec && !cwd.empty())
    {
        const std::filesystem::path probe = std::filesystem::absolute(cwd / probe_name, ec);
        if (!ec && try_write_bytes(probe, "1", 1))
        {
            DeleteFileW(probe.c_str());
            return cwd;
        }
    }

    return {};
}

FloatParseResult read_ini_float(const std::wstring &ini_path, const wchar_t *key,
                                const wchar_t *def_val, DWORD *out_count)
{
    wchar_t ds_buf[64] {};
    const DWORD ds_len = GetPrivateProfileStringW(L"Dx11FsrBridge", key, def_val, ds_buf,
                                                  static_cast<DWORD>(std::size(ds_buf)), ini_path.c_str());
    if (out_count != nullptr)
        *out_count = ds_len;
    return parse_ini_decimal_float(ds_buf, static_cast<std::size_t>(ds_len), std::size(ds_buf));
}

void test_win32_ini_integration()
{
    const std::filesystem::path dir = pick_writable_dir();
    if (dir.empty())
    {
        check(false, "pick_writable_dir failed for both temp_directory_path and current_path", __LINE__);
        return;
    }

    const DWORD pid = GetCurrentProcessId();
    std::error_code ec;
    const std::filesystem::path ascii_path =
        std::filesystem::absolute(dir / (L"ngx_cfg_ascii_" + std::to_wstring(pid) + L".ini"), ec);
    CHECK(!ec);
    const std::filesystem::path u16_path =
        std::filesystem::absolute(dir / (L"ngx_cfg_u16_" + std::to_wstring(pid) + L".ini"), ec);
    CHECK(!ec);

    TempFileGuard ascii_guard(ascii_path.wstring());
    TempFileGuard u16_guard(u16_path.wstring());

    // 文件 1：纯 ASCII 无 BOM。
    std::string ascii_ini =
        "[Dx11FsrBridge]\r\n"
        "k_valid=2.5\r\n"
        "k_empty=\r\n"
        "k_quoted=\" 1.5 \"\r\n"
        "k_garbage=1.0abc\r\n"
        "k_semi=2.5 ; comment\r\n"
        "k_hex=0x10\r\n"
        "k_trunc=";
    ascii_ini.append(70, '1');
    ascii_ini += "\r\n";

    if (!try_write_bytes(ascii_path, ascii_ini.data(), ascii_ini.size()))
    {
        check(false, "failed to write ascii test ini", __LINE__);
        return;
    }

    DWORD cnt = 0;
    const FloatParseResult r_valid = read_ini_float(ascii_guard.path(), L"k_valid", L"1.0", &cnt);
    CHECK(cnt == 3 && r_valid.ok && r_valid.value == 2.5f);

    const FloatParseResult r_empty = read_ini_float(ascii_guard.path(), L"k_empty", L"1.0", &cnt);
    CHECK(cnt == 0 && !r_empty.ok && r_empty.value == 0.0f);

    const FloatParseResult r_quoted = read_ini_float(ascii_guard.path(), L"k_quoted", L"1.0", &cnt);
    CHECK(r_quoted.ok && r_quoted.value == 1.5f);

    const FloatParseResult r_garbage = read_ini_float(ascii_guard.path(), L"k_garbage", L"1.0", &cnt);
    CHECK(!r_garbage.ok && r_garbage.value == 0.0f);

    const FloatParseResult r_semi = read_ini_float(ascii_guard.path(), L"k_semi", L"1.0", &cnt);
    CHECK(!r_semi.ok && r_semi.value == 0.0f);

    const FloatParseResult r_hex = read_ini_float(ascii_guard.path(), L"k_hex", L"1.0", &cnt);
    CHECK(!r_hex.ok && r_hex.value == 0.0f);

    const FloatParseResult r_trunc = read_ini_float(ascii_guard.path(), L"k_trunc", L"1.0", &cnt);
    CHECK(cnt == 63 && !r_trunc.ok && r_trunc.value == 0.0f);

    const FloatParseResult r_missing = read_ini_float(ascii_guard.path(), L"k_missing", L"1.0", &cnt);
    CHECK(cnt == 3 && r_missing.ok && r_missing.value == 1.0f);

    // 文件 2：UTF-16LE 带 BOM (0xFF 0xFE)。
    const std::wstring u16_body =
        L"[Dx11FsrBridge]\r\n"
        L"k_u16ok=3.25\r\n"
        L"k_cjk=1.0\u4E2D\r\n"
        L"k_fwsp=\u30001.5\r\n";
    std::string u16_bytes;
    u16_bytes.reserve(2 + u16_body.size() * 2);
    u16_bytes.push_back(static_cast<char>(0xFF));
    u16_bytes.push_back(static_cast<char>(0xFE));
    for (wchar_t ch : u16_body)
    {
        const std::uint16_t u = static_cast<std::uint16_t>(ch);
        u16_bytes.push_back(static_cast<char>(u & 0xFFu));
        u16_bytes.push_back(static_cast<char>((u >> 8) & 0xFFu));
    }

    if (!try_write_bytes(u16_path, u16_bytes.data(), u16_bytes.size()))
    {
        check(false, "failed to write utf16 test ini", __LINE__);
        return;
    }

    const FloatParseResult r_u16ok = read_ini_float(u16_guard.path(), L"k_u16ok", L"1.0", &cnt);
    CHECK(r_u16ok.ok && r_u16ok.value == 3.25f);

    const FloatParseResult r_cjk = read_ini_float(u16_guard.path(), L"k_cjk", L"1.0", &cnt);
    CHECK(!r_cjk.ok && r_cjk.value == 0.0f);

    const FloatParseResult r_fwsp = read_ini_float(u16_guard.path(), L"k_fwsp", L"1.0", &cnt);
    CHECK(!r_fwsp.ok && r_fwsp.value == 0.0f);
}

} // namespace

int main()
{
    test_pure_normal_and_range();
    test_pure_reject_garbage_and_non_ascii();
    test_pure_reject_hex_and_nonfinite();
    test_pure_capacity_and_truncation();
    test_pure_locale_independence();
    test_win32_ini_integration();

    std::printf("=== %d checks, %d failures ===\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
