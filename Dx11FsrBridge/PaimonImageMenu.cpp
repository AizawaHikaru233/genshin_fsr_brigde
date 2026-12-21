#include "PaimonImageMenu.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <limits>
#include <mutex>
#include <string>
#include <utility>

namespace paimon_image_menu
{
namespace
{
constexpr std::size_t k_max_config_bytes = 16u * 1024u * 1024u;
constexpr std::size_t k_max_ini_lines = 200000u;
constexpr int k_max_json_depth = 32;

std::mutex g_commit_mutex;

struct UniqueHandle
{
    HANDLE value = INVALID_HANDLE_VALUE;

    explicit UniqueHandle(HANDLE h = INVALID_HANDLE_VALUE) noexcept
        : value(h)
    {
    }

    ~UniqueHandle()
    {
        if (value != INVALID_HANDLE_VALUE)
            CloseHandle(value);
    }

    UniqueHandle(const UniqueHandle &) = delete;
    UniqueHandle &operator=(const UniqueHandle &) = delete;

    HANDLE release() noexcept
    {
        const HANDLE h = value;
        value = INVALID_HANDLE_VALUE;
        return h;
    }

    void reset(HANDLE h = INVALID_HANDLE_VALUE) noexcept
    {
        if (value != INVALID_HANDLE_VALUE)
            CloseHandle(value);
        value = h;
    }
};

struct TempFileGuard
{
    std::filesystem::path path;
    bool active = false;

    explicit TempFileGuard(std::filesystem::path p)
        : path(std::move(p)), active(true)
    {
    }

    ~TempFileGuard()
    {
        if (active && !path.empty())
            DeleteFileW(path.c_str());
    }

    void dismiss() noexcept
    {
        active = false;
    }
};

constexpr std::array<std::uint32_t, 3> k_fps_options { 30u, 60u, 120u };
constexpr std::array<AaChoice, 5> k_aa_options {
    AaChoice::Auto,
    AaChoice::Fsr2,
    AaChoice::Fsr3,
    AaChoice::Fsr4,
    AaChoice::Dlss
};

struct FpsLabelEntry
{
    std::uint32_t fps;
    std::wstring_view normal;
    std::wstring_view pending;
};

// 静态标签池：包含基础 30/60/120 与常见自定义目标，避免运行期动态拼接/分配。
constexpr std::array<FpsLabelEntry, 8> k_fps_labels { {
    { 30u, L"30", L"30*" },
    { 60u, L"60", L"60*" },
    { 120u, L"120", L"120*" },
    { 144u, L"144", L"144*" },
    { 165u, L"165", L"165*" },
    { 180u, L"180", L"180*" },
    { 240u, L"240", L"240*" },
    { 360u, L"360", L"360*" }
} };

struct KeySpec
{
    Key key;
    FileKind kind;
    std::string_view section;
    std::string_view name;
    bool allow_create;
    bool writable;
};

// 单一来源的键元数据表；RenoDX 两键在 Phase 0 取得真实配置样本前保持只读/不支持。
// FpsTarget 在安装器/解帧器写回所有权闭环前禁止通过本模块直接覆写。
constexpr std::array<KeySpec, 7> k_key_specs { {
    { Key::Ffx12Backend, FileKind::BridgeIni, "Dx11FsrBridge", "Ffx12Backend", true, true },
    { Key::Ffx12Version, FileKind::BridgeIni, "Dx11FsrBridge", "Ffx12Version", true, true },
    { Key::Fsr4Update, FileKind::OptiScalerIni, "FSR", "Fsr4Update", false, true },
    { Key::Fsr4ForceEnableInt8, FileKind::OptiScalerIni, "FSR", "Fsr4ForceEnableInt8", false, true },
    { Key::ToneMapUINits, FileKind::ReShadeIni, "", "ToneMapUINits", false, false },
    { Key::GammaCorrection, FileKind::ReShadeIni, "", "GammaCorrection", false, false },
    { Key::FpsTarget, FileKind::FpsJson, "", "FPSTarget", false, false }
} };

const KeySpec *find_spec(Key key) noexcept
{
    for (const KeySpec &spec : k_key_specs)
    {
        if (spec.key == key)
            return &spec;
    }
    return nullptr;
}

bool is_ascii_space(char ch) noexcept
{
    return ch == ' ' || ch == '\t';
}

bool is_json_space(char ch) noexcept
{
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

std::string_view trim_ascii(std::string_view s) noexcept
{
    while (!s.empty() && is_ascii_space(s.front()))
        s.remove_prefix(1);
    while (!s.empty() && is_ascii_space(s.back()))
        s.remove_suffix(1);
    return s;
}

bool iequals_ascii(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        if (std::tolower(ca) != std::tolower(cb))
            return false;
    }
    return true;
}

bool is_valid_value(Key key, std::string_view value) noexcept
{
    switch (key)
    {
    case Key::Ffx12Backend:
        return value == "auto" || value == "native" || value == "ngx";
    case Key::Ffx12Version:
        return value == "ffx12-fsr4.x" || value == "fsr3.x" || value == "fsr2.x";
    case Key::Fsr4Update:
        return value == "auto" || value == "true" || value == "false";
    case Key::Fsr4ForceEnableInt8:
        return value == "auto" || value == "0" || value == "1" || value == "2" || value == "3";
    case Key::ToneMapUINits:
    case Key::GammaCorrection:
    case Key::FpsTarget:
        return false;
    }
    return false;
}

bool has_utf16_bom(std::string_view bytes) noexcept
{
    if (bytes.size() < 2)
        return false;
    const unsigned char b0 = static_cast<unsigned char>(bytes[0]);
    const unsigned char b1 = static_cast<unsigned char>(bytes[1]);
    return (b0 == 0xFF && b1 == 0xFE) || (b0 == 0xFE && b1 == 0xFF);
}

bool has_utf8_bom(std::string_view bytes) noexcept
{
    return bytes.size() >= 3 &&
        static_cast<unsigned char>(bytes[0]) == 0xEF &&
        static_cast<unsigned char>(bytes[1]) == 0xBB &&
        static_cast<unsigned char>(bytes[2]) == 0xBF;
}

bool has_embedded_nul(std::string_view bytes) noexcept
{
    return bytes.find('\0') != std::string_view::npos;
}

bool is_valid_utf8(std::string_view s) noexcept
{
    std::size_t i = 0;
    while (i < s.size())
    {
        const unsigned char c0 = static_cast<unsigned char>(s[i]);
        if (c0 <= 0x7Fu)
        {
            ++i;
            continue;
        }
        if (c0 >= 0xC2u && c0 <= 0xDFu)
        {
            if (i + 1 >= s.size())
                return false;
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
            if ((c1 & 0xC0u) != 0x80u)
                return false;
            i += 2;
            continue;
        }
        if (c0 >= 0xE0u && c0 <= 0xEFu)
        {
            if (i + 2 >= s.size())
                return false;
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char c2 = static_cast<unsigned char>(s[i + 2]);
            if ((c1 & 0xC0u) != 0x80u || (c2 & 0xC0u) != 0x80u)
                return false;
            if (c0 == 0xE0u && c1 < 0xA0u)
                return false;
            if (c0 == 0xEDu && c1 >= 0xA0u)
                return false; // surrogate
            i += 3;
            continue;
        }
        if (c0 >= 0xF0u && c0 <= 0xF4u)
        {
            if (i + 3 >= s.size())
                return false;
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char c2 = static_cast<unsigned char>(s[i + 2]);
            const unsigned char c3 = static_cast<unsigned char>(s[i + 3]);
            if ((c1 & 0xC0u) != 0x80u || (c2 & 0xC0u) != 0x80u || (c3 & 0xC0u) != 0x80u)
                return false;
            if (c0 == 0xF0u && c1 < 0x90u)
                return false;
            if (c0 == 0xF4u && c1 >= 0x90u)
                return false;
            i += 4;
            continue;
        }
        return false;
    }
    return true;
}

struct LineSpan
{
    std::size_t start = 0;
    std::size_t content_end = 0;
    std::size_t next = 0;
    std::string_view content;
    std::string_view newline;
};

bool split_lines_bounded(std::string_view text, std::size_t start_offset, std::vector<LineSpan> &lines)
{
    lines.clear();
    std::size_t pos = start_offset;
    while (pos < text.size())
    {
        if (lines.size() >= k_max_ini_lines)
            return false;
        LineSpan span {};
        span.start = pos;
        std::size_t end = pos;
        while (end < text.size() && text[end] != '\r' && text[end] != '\n')
            ++end;
        span.content_end = end;
        std::size_t next = end;
        if (next < text.size() && text[next] == '\r')
        {
            ++next;
            if (next < text.size() && text[next] == '\n')
                ++next;
        }
        else if (next < text.size() && text[next] == '\n')
        {
            ++next;
        }
        span.next = next;
        span.content = text.substr(span.start, span.content_end - span.start);
        span.newline = text.substr(span.content_end, span.next - span.content_end);
        lines.push_back(span);
        pos = next;
    }
    return true;
}

std::string_view detect_dominant_newline(const std::vector<LineSpan> &lines) noexcept
{
    for (const LineSpan &line : lines)
    {
        if (!line.newline.empty())
            return line.newline;
    }
    return "\r\n";
}

enum class HeaderKind
{
    NotHeader,
    Valid,
    Malformed
};

HeaderKind classify_section_header(std::string_view line, std::string_view &out_name) noexcept
{
    out_name = {};
    const std::string_view trimmed = trim_ascii(line);
    if (trimmed.empty() || trimmed.front() != '[')
        return HeaderKind::NotHeader;
    const std::size_t close = trimmed.find(']');
    if (close == std::string_view::npos)
        return HeaderKind::Malformed;
    const std::string_view tail = trim_ascii(trimmed.substr(close + 1));
    if (!tail.empty() && tail.front() != ';' && tail.front() != '#')
        return HeaderKind::Malformed;
    const std::string_view name = trim_ascii(trimmed.substr(1, close - 1));
    if (name.empty())
        return HeaderKind::Malformed;
    out_name = name;
    return HeaderKind::Valid;
}

struct ParsedIniLine
{
    std::string_view key;
    std::size_t value_begin = 0; // 相对行内容起点
    std::size_t value_end = 0;   // 相对行内容起点（不含尾随空白/注释）
    std::size_t comment_pos = std::string_view::npos;
};

bool parse_ini_kv(std::string_view content, ParsedIniLine &out) noexcept
{
    std::size_t lead = 0;
    while (lead < content.size() && is_ascii_space(content[lead]))
        ++lead;
    if (lead >= content.size() || content[lead] == ';' || content[lead] == '#' || content[lead] == '[')
        return false;
    const std::size_t eq = content.find('=', lead);
    if (eq == std::string_view::npos)
        return false;
    const std::string_view key = trim_ascii(content.substr(lead, eq - lead));
    if (key.empty())
        return false;

    std::size_t val_start = eq + 1;
    while (val_start < content.size() && is_ascii_space(content[val_start]))
        ++val_start;

    std::size_t val_limit = content.size();
    std::size_t comment_pos = std::string_view::npos;
    bool in_quote = false;
    for (std::size_t i = val_start; i < content.size(); ++i)
    {
        const char ch = content[i];
        if (ch == '"' && (i == val_start || content[i - 1] != '\\'))
        {
            in_quote = !in_quote;
        }
        else if (!in_quote && (ch == ';' || ch == '#'))
        {
            comment_pos = i;
            val_limit = i;
            break;
        }
    }
    while (val_limit > val_start && is_ascii_space(content[val_limit - 1]))
        --val_limit;

    out.key = key;
    out.value_begin = val_start;
    out.value_end = val_limit;
    out.comment_pos = comment_pos;
    return true;
}

struct SectionLookup
{
    bool section_found = false;
    bool malformed_header = false;
    std::size_t section_line_idx = 0;
    std::size_t section_end_idx = 0;
    std::size_t match_count = 0;
    std::size_t match_line_idx = 0;
    ParsedIniLine match_kv {};
};

SectionLookup locate_ini_key(const std::vector<LineSpan> &lines,
                             std::string_view section,
                             std::string_view key) noexcept
{
    SectionLookup res {};
    bool in_target = false;
    for (std::size_t i = 0; i < lines.size(); ++i)
    {
        std::string_view header;
        const HeaderKind hk = classify_section_header(lines[i].content, header);
        if (hk == HeaderKind::Malformed)
        {
            res.malformed_header = true;
            if (in_target)
            {
                res.section_end_idx = i;
                in_target = false;
            }
            continue;
        }
        if (hk == HeaderKind::Valid)
        {
            if (in_target)
            {
                res.section_end_idx = i;
                in_target = false;
            }
            if (iequals_ascii(header, section))
            {
                res.section_found = true;
                res.section_line_idx = i;
                res.section_end_idx = lines.size();
                in_target = true;
            }
            continue;
        }
        if (!in_target)
            continue;
        ParsedIniLine kv {};
        if (parse_ini_kv(lines[i].content, kv) && iequals_ascii(kv.key, key))
        {
            if (res.match_count == 0)
            {
                res.match_line_idx = i;
                res.match_kv = kv;
            }
            ++res.match_count;
        }
    }
    return res;
}

bool read_ini_key_bytes(std::string_view bytes,
                        std::string_view section,
                        std::string_view key,
                        bool &found_out,
                        std::string &value_out,
                        Error &err_out)
{
    found_out = false;
    value_out.clear();
    if (has_utf16_bom(bytes) || has_embedded_nul(bytes))
    {
        err_out = Error::InvalidFormat;
        return false;
    }
    const std::size_t body_start = has_utf8_bom(bytes) ? 3u : 0u;
    std::vector<LineSpan> lines;
    if (!split_lines_bounded(bytes, body_start, lines))
    {
        err_out = Error::InvalidFormat;
        return false;
    }
    const SectionLookup lookup = locate_ini_key(lines, section, key);
    if (lookup.malformed_header)
    {
        err_out = Error::InvalidFormat;
        return false;
    }
    if (!lookup.section_found)
    {
        err_out = Error::MissingSection;
        return false;
    }
    if (lookup.match_count > 1)
    {
        err_out = Error::DuplicateKey;
        return false;
    }
    if (lookup.match_count == 0)
    {
        err_out = Error::MissingKey;
        return false;
    }
    const LineSpan &span = lines[lookup.match_line_idx];
    value_out.assign(span.content.substr(
        lookup.match_kv.value_begin,
        lookup.match_kv.value_end - lookup.match_kv.value_begin));
    found_out = true;
    err_out = Error::Ok;
    return true;
}

bool parse_hex4(std::string_view s, std::size_t pos, std::uint32_t &out) noexcept
{
    if (pos + 4 > s.size())
        return false;
    std::uint32_t val = 0;
    for (int i = 0; i < 4; ++i)
    {
        const char ch = s[pos + i];
        val <<= 4;
        if (ch >= '0' && ch <= '9') val |= static_cast<std::uint32_t>(ch - '0');
        else if (ch >= 'a' && ch <= 'f') val |= static_cast<std::uint32_t>(10 + ch - 'a');
        else if (ch >= 'A' && ch <= 'F') val |= static_cast<std::uint32_t>(10 + ch - 'A');
        else return false;
    }
    out = val;
    return true;
}

void append_utf8(std::string &out, std::uint32_t cp)
{
    if (cp <= 0x7Fu)
    {
        out.push_back(static_cast<char>(cp));
    }
    else if (cp <= 0x7FFu)
    {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
    else if (cp <= 0xFFFFu)
    {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
    else
    {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

// 极简有界 JSON 读取器：仅用于只读提取根对象 uint32_t 键 FPSTarget，解码 \uXXXX 并拒绝重复键/溢出/非法 UTF-8。
bool parse_json_string(std::string_view s, std::size_t &pos, std::string &decoded)
{
    decoded.clear();
    if (pos >= s.size() || s[pos] != '"')
        return false;
    ++pos;
    while (pos < s.size())
    {
        const char ch = s[pos++];
        if (ch == '"')
            return true;
        if (static_cast<unsigned char>(ch) < 0x20u)
            return false;
        if (ch == '\\')
        {
            if (pos >= s.size())
                return false;
            const char esc = s[pos++];
            switch (esc)
            {
            case '"':
            case '\\':
            case '/':
                decoded.push_back(esc);
                break;
            case 'b': decoded.push_back('\b'); break;
            case 'f': decoded.push_back('\f'); break;
            case 'n': decoded.push_back('\n'); break;
            case 'r': decoded.push_back('\r'); break;
            case 't': decoded.push_back('\t'); break;
            case 'u':
            {
                std::uint32_t u1 = 0;
                if (!parse_hex4(s, pos, u1))
                    return false;
                pos += 4;
                if (u1 >= 0xD800u && u1 <= 0xDBFFu)
                {
                    if (pos + 2 > s.size() || s[pos] != '\\' || s[pos + 1] != 'u')
                        return false;
                    pos += 2;
                    std::uint32_t u2 = 0;
                    if (!parse_hex4(s, pos, u2) || u2 < 0xDC00u || u2 > 0xDFFFu)
                        return false;
                    pos += 4;
                    const std::uint32_t cp = 0x10000u + (((u1 - 0xD800u) << 10) | (u2 - 0xDC00u));
                    append_utf8(decoded, cp);
                }
                else if (u1 >= 0xDC00u && u1 <= 0xDFFFu)
                {
                    return false;
                }
                else
                {
                    append_utf8(decoded, u1);
                }
                break;
            }
            default:
                return false;
            }
        }
        else
        {
            decoded.push_back(ch);
        }
    }
    return false;
}

bool skip_json_value(std::string_view s, std::size_t &pos, int depth);

bool skip_json_number(std::string_view s, std::size_t &pos, std::string_view &token)
{
    const std::size_t start = pos;
    if (pos < s.size() && s[pos] == '-')
        ++pos;
    if (pos >= s.size())
        return false;
    if (s[pos] == '0')
    {
        ++pos;
    }
    else if (std::isdigit(static_cast<unsigned char>(s[pos])))
    {
        while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos])))
            ++pos;
    }
    else
    {
        return false;
    }
    if (pos < s.size() && s[pos] == '.')
    {
        ++pos;
        if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos])))
            return false;
        while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos])))
            ++pos;
    }
    if (pos < s.size() && (s[pos] == 'e' || s[pos] == 'E'))
    {
        ++pos;
        if (pos < s.size() && (s[pos] == '+' || s[pos] == '-'))
            ++pos;
        if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos])))
            return false;
        while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos])))
            ++pos;
    }
    token = s.substr(start, pos - start);
    return true;
}

bool skip_json_value(std::string_view s, std::size_t &pos, int depth)
{
    if (depth > k_max_json_depth)
        return false;
    while (pos < s.size() && is_json_space(s[pos]))
        ++pos;
    if (pos >= s.size())
        return false;
    const char ch = s[pos];
    if (ch == '"')
    {
        std::string ignored;
        return parse_json_string(s, pos, ignored);
    }
    if (ch == '{')
    {
        ++pos;
        while (pos < s.size() && is_json_space(s[pos]))
            ++pos;
        if (pos < s.size() && s[pos] == '}')
        {
            ++pos;
            return true;
        }
        while (true)
        {
            while (pos < s.size() && is_json_space(s[pos]))
                ++pos;
            std::string key;
            if (!parse_json_string(s, pos, key))
                return false;
            while (pos < s.size() && is_json_space(s[pos]))
                ++pos;
            if (pos >= s.size() || s[pos] != ':')
                return false;
            ++pos;
            if (!skip_json_value(s, pos, depth + 1))
                return false;
            while (pos < s.size() && is_json_space(s[pos]))
                ++pos;
            if (pos >= s.size())
                return false;
            if (s[pos] == ',')
            {
                ++pos;
                continue;
            }
            if (s[pos] == '}')
            {
                ++pos;
                return true;
            }
            return false;
        }
    }
    if (ch == '[')
    {
        ++pos;
        while (pos < s.size() && is_json_space(s[pos]))
            ++pos;
        if (pos < s.size() && s[pos] == ']')
        {
            ++pos;
            return true;
        }
        while (true)
        {
            if (!skip_json_value(s, pos, depth + 1))
                return false;
            while (pos < s.size() && is_json_space(s[pos]))
                ++pos;
            if (pos >= s.size())
                return false;
            if (s[pos] == ',')
            {
                ++pos;
                continue;
            }
            if (s[pos] == ']')
            {
                ++pos;
                return true;
            }
            return false;
        }
    }
    if (s.substr(pos).starts_with("true")) { pos += 4; return true; }
    if (s.substr(pos).starts_with("false")) { pos += 5; return true; }
    if (s.substr(pos).starts_with("null")) { pos += 4; return true; }
    std::string_view token;
    return skip_json_number(s, pos, token);
}

Result read_json_root_u32(std::string_view bytes, std::string_view target_key, std::string &out)
{
    out.clear();
    if (has_utf16_bom(bytes) || has_embedded_nul(bytes))
        return { Error::InvalidFormat, 0 };
    const std::size_t body_start = has_utf8_bom(bytes) ? 3u : 0u;
    if (!is_valid_utf8(bytes.substr(body_start)))
        return { Error::InvalidFormat, 0 };
    std::size_t pos = body_start;
    while (pos < bytes.size() && is_json_space(bytes[pos]))
        ++pos;
    if (pos >= bytes.size() || bytes[pos] != '{')
        return { Error::InvalidFormat, 0 };
    ++pos;
    while (pos < bytes.size() && is_json_space(bytes[pos]))
        ++pos;
    std::size_t hits = 0;
    std::string found_val;
    if (pos < bytes.size() && bytes[pos] == '}')
    {
        ++pos;
    }
    else
    {
        while (true)
        {
            while (pos < bytes.size() && is_json_space(bytes[pos]))
                ++pos;
            std::string key;
            if (!parse_json_string(bytes, pos, key))
                return { Error::InvalidFormat, 0 };
            while (pos < bytes.size() && is_json_space(bytes[pos]))
                ++pos;
            if (pos >= bytes.size() || bytes[pos] != ':')
                return { Error::InvalidFormat, 0 };
            ++pos;
            while (pos < bytes.size() && is_json_space(bytes[pos]))
                ++pos;
            if (key == target_key)
            {
                std::string_view num_tok;
                if (!skip_json_number(bytes, pos, num_tok))
                    return { Error::InvalidFormat, 0 };
                if (num_tok.find_first_of("-.eE") != std::string_view::npos)
                    return { Error::InvalidFormat, 0 };
                std::uint32_t parsed = 0;
                const auto *first = num_tok.data();
                const auto *last = first + num_tok.size();
                const auto conv = std::from_chars(first, last, parsed);
                if (conv.ec != std::errc {} || conv.ptr != last)
                    return { Error::InvalidFormat, 0 };
                ++hits;
                found_val.assign(num_tok);
            }
            else if (!skip_json_value(bytes, pos, 1))
            {
                return { Error::InvalidFormat, 0 };
            }
            while (pos < bytes.size() && is_json_space(bytes[pos]))
                ++pos;
            if (pos >= bytes.size())
                return { Error::InvalidFormat, 0 };
            if (bytes[pos] == ',')
            {
                ++pos;
                continue;
            }
            if (bytes[pos] == '}')
            {
                ++pos;
                break;
            }
            return { Error::InvalidFormat, 0 };
        }
    }
    while (pos < bytes.size() && is_json_space(bytes[pos]))
        ++pos;
    if (pos != bytes.size())
        return { Error::InvalidFormat, 0 };
    if (hits > 1)
        return { Error::DuplicateKey, 0 };
    if (hits == 0)
        return { Error::MissingKey, 0 };
    out = std::move(found_val);
    return { Error::Ok, 0 };
}

Result read_file_bytes(const std::filesystem::path &path, std::string &out)
{
    out.clear();
    UniqueHandle handle(CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr));
    if (handle.value == INVALID_HANDLE_VALUE)
    {
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
            return { Error::FileNotFound, err };
        if (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION)
            return { Error::Busy, err };
        return { Error::ReadFailed, err };
    }

    LARGE_INTEGER size {};
    if (!GetFileSizeEx(handle.value, &size) || size.QuadPart < 0 ||
        static_cast<std::uint64_t>(size.QuadPart) > k_max_config_bytes)
    {
        const DWORD err = GetLastError();
        return { size.QuadPart > static_cast<LONGLONG>(k_max_config_bytes)
            ? Error::InvalidFormat : Error::ReadFailed, err };
    }

    std::string bytes(static_cast<std::size_t>(size.QuadPart), '\0');
    std::size_t total = 0;
    while (total < bytes.size())
    {
        const std::size_t remaining = bytes.size() - total;
        const DWORD chunk = static_cast<DWORD>(
            (std::min)(remaining, static_cast<std::size_t>((std::numeric_limits<DWORD>::max)())));
        DWORD read_bytes = 0;
        if (!ReadFile(handle.value, bytes.data() + total, chunk, &read_bytes, nullptr))
            return { Error::ReadFailed, GetLastError() };
        if (read_bytes == 0)
            return { Error::ReadFailed, ERROR_HANDLE_EOF };
        total += read_bytes;
    }

    out = std::move(bytes);
    return { Error::Ok, 0 };
}

std::atomic_uint64_t g_temp_seq { 0 };

Result atomic_replace_bytes(const std::filesystem::path &target,
                            std::string_view expected_before,
                            std::string_view new_bytes)
{
    if (new_bytes.size() > k_max_config_bytes)
        return { Error::InvalidFormat, 0 };

    std::lock_guard lock(g_commit_mutex);

    std::string current;
    const Result cur_res = read_file_bytes(target, current);
    if (!cur_res.ok())
        return cur_res;
    if (current != expected_before)
        return { Error::ExternalChange, 0 };

    const std::uint64_t seq = g_temp_seq.fetch_add(1, std::memory_order_relaxed);
    const std::wstring suffix = L".paimon-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" +
        std::to_wstring(seq);
    const std::filesystem::path temp_path = target.parent_path() /
        (target.filename().wstring() + suffix + L".tmp");
    const std::filesystem::path backup_path = target.parent_path() /
        (target.filename().wstring() + suffix + L".bak");

    TempFileGuard temp_guard(temp_path);
    {
        UniqueHandle tmp(CreateFileW(
            temp_path.c_str(),
            GENERIC_WRITE,
            0,
            nullptr,
            CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL,
            nullptr));
        if (tmp.value == INVALID_HANDLE_VALUE)
            return { Error::WriteFailed, GetLastError() };

        std::size_t written_total = 0;
        while (written_total < new_bytes.size())
        {
            const std::size_t remaining = new_bytes.size() - written_total;
            const DWORD chunk = static_cast<DWORD>(
                (std::min)(remaining, static_cast<std::size_t>((std::numeric_limits<DWORD>::max)())));
            DWORD written = 0;
            if (!WriteFile(tmp.value, new_bytes.data() + written_total, chunk, &written, nullptr) ||
                written == 0)
            {
                return { Error::WriteFailed, GetLastError() };
            }
            written_total += written;
        }

        if (!FlushFileBuffers(tmp.value))
            return { Error::WriteFailed, GetLastError() };
    }

    // 替换前再次确认原文件未在写临时文件期间被外部改动。
    const Result recheck = read_file_bytes(target, current);
    if (!recheck.ok())
        return recheck;
    if (current != expected_before)
        return { Error::ExternalChange, 0 };

    if (!ReplaceFileW(target.c_str(), temp_path.c_str(), backup_path.c_str(),
                      REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr))
    {
        const DWORD err = GetLastError();
        // ReplaceFileW 文档契约：
        // - ERROR_UNABLE_TO_MOVE_REPLACEMENT (1176)：原文件可能已被移走或改名，禁止盲删 temp_path；
        //   若目标文件已不存在但备份存在，尝试恢复备份后再清理临时文件。
        // - ERROR_UNABLE_TO_MOVE_REPLACEMENT_2 (1177)：原文件被重命名为 backup_path，尝试恢复备份。
        if (err == ERROR_UNABLE_TO_MOVE_REPLACEMENT || err == ERROR_UNABLE_TO_MOVE_REPLACEMENT_2)
        {
            const bool target_exists = GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES;
            const bool backup_exists = GetFileAttributesW(backup_path.c_str()) != INVALID_FILE_ATTRIBUTES;
            if (!target_exists && backup_exists)
            {
                if (MoveFileExW(backup_path.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH))
                {
                    // 备份已恢复为原文件，此时清理 temp_path 安全。
                }
                else
                {
                    temp_guard.dismiss();
                }
            }
            else if (!target_exists)
            {
                temp_guard.dismiss();
            }
            return { Error::ReplaceFailed, err };
        }
        if (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION)
            return { Error::Busy, err };
        return { Error::ReplaceFailed, err };
    }

    // ReplaceFileW 成功：temp_path 已被移动到目标路径，不要再删它。
    temp_guard.dismiss();

    // 核验被替换掉的备份文件确实等于 expected_before（捕捉替换瞬间的跨进程并发写入）。
    std::string replaced_backup;
    const Result bak_res = read_file_bytes(backup_path, replaced_backup);
    if (bak_res.ok() && replaced_backup != expected_before)
    {
        // 外部在替换窗口写入了新内容；保留备份避免静默丢失，报告冲突。
        return { Error::ExternalChange, 0 };
    }

    std::string verified;
    const Result verify_res = read_file_bytes(target, verified);
    if (!verify_res.ok())
    {
        // 替换已完成但回读失败：保留备份供人工或上层恢复。
        return { Error::ReplaceFailed, verify_res.win32_error };
    }
    if (verified != new_bytes)
        return { Error::ExternalChange, 0 };

    DeleteFileW(backup_path.c_str());
    return { Error::Ok, 0 };
}

} // namespace

HealthStatus evaluate_health(const Config &config, const Capabilities &caps) noexcept
{
    HealthStatus status {};
    if (!config.enabled)
        return status;

    status.menu = caps.menu_hook;
    status.fps = config.fps ? caps.fps_unlocker : Health::Disabled;
    status.aa = config.aa ? caps.aa_backend : Health::Disabled;
    status.reshade = config.reshade ? caps.reshade_runtime : Health::Disabled;
    return status;
}

bool can_write_sr(SrOwner owner) noexcept
{
    return owner != SrOwner::Conflict;
}

AaDisplay derive_aa_display(const AaObservation &actual) noexcept
{
    if (actual.backend != AaDisplay::Dlss)
        return actual.backend == AaDisplay::Dlaa ? AaDisplay::Unknown : actual.backend;

    if (actual.render_width == 0 || actual.render_height == 0 ||
        actual.output_width == 0 || actual.output_height == 0)
        return AaDisplay::Dlss;

    if (actual.render_width != actual.output_width ||
        actual.render_height != actual.output_height)
        return AaDisplay::Dlss;

    return actual.dlaa_quality.value_or(false) ? AaDisplay::Dlaa : AaDisplay::Dlss;
}

std::span<const std::uint32_t> fps_options() noexcept
{
    return k_fps_options;
}

std::span<const AaChoice> aa_options() noexcept
{
    return k_aa_options;
}

std::wstring_view fps_label(std::uint32_t fps, bool pending) noexcept
{
    for (const FpsLabelEntry &entry : k_fps_labels)
    {
        if (entry.fps == fps)
            return pending ? entry.pending : entry.normal;
    }
    return {};
}

std::wstring_view custom_fps_fallback_label(bool pending) noexcept
{
    return pending ? L"自定*" : L"自定";
}

std::wstring_view aa_label(AaDisplay value, bool pending) noexcept
{
    switch (value)
    {
    case AaDisplay::Auto: return pending ? L"自动*" : L"自动";
    case AaDisplay::Fsr2: return pending ? L"FSR 2*" : L"FSR 2";
    case AaDisplay::Fsr3: return pending ? L"FSR 3*" : L"FSR 3";
    case AaDisplay::Fsr4: return pending ? L"FSR 4*" : L"FSR 4";
    case AaDisplay::Dlss: return pending ? L"DLSS*" : L"DLSS";
    case AaDisplay::Dlaa: return pending ? std::wstring_view {} : std::wstring_view { L"DLAA" };
    case AaDisplay::Unknown: return {};
    }
    return {};
}

AaDisplay aa_target_label(AaChoice choice) noexcept
{
    switch (choice)
    {
    case AaChoice::Auto: return AaDisplay::Auto;
    case AaChoice::Fsr2: return AaDisplay::Fsr2;
    case AaChoice::Fsr3: return AaDisplay::Fsr3;
    case AaChoice::Fsr4: return AaDisplay::Fsr4;
    case AaChoice::Dlss: return AaDisplay::Dlss;
    }
    return AaDisplay::Unknown;
}

Result read_snapshot(FileKind kind, const std::filesystem::path &path, Snapshot &out)
{
    out = Snapshot {};
    std::string bytes;
    const Result res = read_file_bytes(path, bytes);
    if (!res.ok())
        return res;
    out.kind = kind;
    out.path = path;
    out.bytes = std::move(bytes);
    return { Error::Ok, 0 };
}

Result read_value(const Snapshot &snapshot, Key key, std::string &out)
{
    out.clear();
    const KeySpec *spec = find_spec(key);
    if (spec == nullptr || spec->kind != snapshot.kind)
        return { Error::Unsupported, 0 };
    if (snapshot.kind == FileKind::FpsJson)
        return read_json_root_u32(snapshot.bytes, spec->name, out);
    if (spec->section.empty())
        return { Error::Unsupported, 0 };

    bool found = false;
    Error err = Error::Ok;
    if (!read_ini_key_bytes(snapshot.bytes, spec->section, spec->name, found, out, err))
        return { err, 0 };
    return { Error::Ok, 0 };
}

Result read_fsr4_policy(const Snapshot &snapshot, Fsr4Policy &out)
{
    out = Fsr4Policy {};
    if (snapshot.kind != FileKind::OptiScalerIni)
        return { Error::Unsupported, 0 };

    std::string raw;
    const Result upd_res = read_value(snapshot, Key::Fsr4Update, raw);
    if (upd_res.ok())
    {
        if (iequals_ascii(raw, "auto")) out.update = Fsr4Update::Auto;
        else if (iequals_ascii(raw, "true")) out.update = Fsr4Update::Enabled;
        else if (iequals_ascii(raw, "false")) out.update = Fsr4Update::Disabled;
        else return { Error::InvalidFormat, 0 };
    }
    else if (upd_res.error != Error::MissingKey && upd_res.error != Error::MissingSection)
    {
        return upd_res;
    }

    const Result int8_res = read_value(snapshot, Key::Fsr4ForceEnableInt8, raw);
    if (int8_res.ok())
    {
        if (iequals_ascii(raw, "auto")) out.int8 = Fsr4Int8::Auto;
        else if (raw == "0") out.int8 = Fsr4Int8::Disabled;
        else if (raw == "1") out.int8 = Fsr4Int8::Force;
        else if (raw == "2") out.int8 = Fsr4Int8::ForceRdna2;
        else if (raw == "3") out.int8 = Fsr4Int8::ForceLite;
        else return { Error::InvalidFormat, 0 };
    }
    else if (int8_res.error != Error::MissingKey && int8_res.error != Error::MissingSection)
    {
        return int8_res;
    }

    bool found = false;
    Error idx_err = Error::Ok;
    if (read_ini_key_bytes(snapshot.bytes, "FSR", "UpscalerIndex", found, raw, idx_err) && found)
    {
        if (!iequals_ascii(raw, "auto"))
        {
            std::uint32_t idx = 0;
            const auto *first = raw.data();
            const auto *last = first + raw.size();
            const auto conv = std::from_chars(first, last, idx);
            if (conv.ec != std::errc {} || conv.ptr != last)
                return { Error::InvalidFormat, 0 };
            out.upscaler_index = idx;
        }
    }
    else if (idx_err == Error::DuplicateKey || idx_err == Error::InvalidFormat)
    {
        return { idx_err, 0 };
    }

    return { Error::Ok, 0 };
}

Result prepare_transaction(const Snapshot &snapshot,
                           std::span<const Edit> edits,
                           Transaction &out)
{
    out = Transaction {};
    if (edits.empty())
        return { Error::InvalidValue, 0 };
    if (snapshot.kind == FileKind::FpsJson || snapshot.kind == FileKind::ReShadeIni)
        return { Error::Unsupported, 0 };
    if (has_utf16_bom(snapshot.bytes) || has_embedded_nul(snapshot.bytes))
        return { Error::InvalidFormat, 0 };

    std::string working = snapshot.bytes;
    std::vector<Change> changes;
    changes.reserve(edits.size());

    // 同一事务内拒绝重复编辑同一个键，避免顺序歧义。
    for (std::size_t i = 0; i < edits.size(); ++i)
    {
        for (std::size_t j = i + 1; j < edits.size(); ++j)
        {
            if (edits[i].key == edits[j].key)
                return { Error::DuplicateKey, 0 };
        }
    }

    std::vector<LineSpan> lines;
    for (const Edit &edit : edits)
    {
        const KeySpec *spec = find_spec(edit.key);
        if (spec == nullptr || !spec->writable || spec->kind != snapshot.kind)
            return { Error::Unsupported, 0 };
        if (!is_valid_value(edit.key, edit.value))
            return { Error::InvalidValue, 0 };

        const std::size_t body_start = has_utf8_bom(working) ? 3u : 0u;
        if (!split_lines_bounded(working, body_start, lines))
            return { Error::InvalidFormat, 0 };
        const SectionLookup lookup = locate_ini_key(lines, spec->section, spec->name);
        if (lookup.malformed_header)
            return { Error::InvalidFormat, 0 };
        if (!lookup.section_found)
            return { Error::MissingSection, 0 };
        if (lookup.match_count > 1)
            return { Error::DuplicateKey, 0 };

        const std::string_view nl = detect_dominant_newline(lines);
        if (lookup.match_count == 1)
        {
            const LineSpan &span = lines[lookup.match_line_idx];
            const std::size_t abs_begin = span.start + lookup.match_kv.value_begin;
            const std::size_t abs_end = span.start + lookup.match_kv.value_end;
            std::string before_val = working.substr(abs_begin, abs_end - abs_begin);

            // BridgeIni 运行期由 GetPrivateProfileStringW 精确读取，不剥离行尾注释；
            // 若该行含行尾注释，则上移为独立注释行，确保回读值严格等于目标值。
            if (snapshot.kind == FileKind::BridgeIni &&
                lookup.match_kv.comment_pos != std::string_view::npos)
            {
                const std::string comment(span.content.substr(lookup.match_kv.comment_pos));
                const std::string replacement =
                    comment + std::string(nl) + std::string(spec->name) + "=" + edit.value;
                working.replace(span.start, span.content_end - span.start, replacement);
            }
            else
            {
                working.replace(abs_begin, abs_end - abs_begin, edit.value);
            }
            changes.push_back({ edit.key, std::move(before_val), edit.value, false });
        }
        else
        {
            if (!spec->allow_create)
                return { Error::MissingKey, 0 };
            std::size_t insert_line = lookup.section_end_idx;
            while (insert_line > lookup.section_line_idx + 1 &&
                   trim_ascii(lines[insert_line - 1].content).empty())
            {
                --insert_line;
            }
            const std::size_t anchor_idx = insert_line - 1;
            const LineSpan &prev_line = lines[anchor_idx];
            std::string inserted;
            if (prev_line.newline.empty())
                inserted.append(nl);
            inserted.append(spec->name);
            inserted.push_back('=');
            inserted.append(edit.value);
            inserted.append(nl);
            working.insert(prev_line.next, inserted);
            changes.push_back({ edit.key, std::nullopt, edit.value, true });
        }
    }

    if (working.size() > k_max_config_bytes)
        return { Error::InvalidFormat, 0 };

    out.m_valid = true;
    out.m_before = snapshot;
    out.m_after = std::move(working);
    out.m_changes = std::move(changes);
    return { Error::Ok, 0 };
}

Result commit(const Transaction &transaction)
{
    if (!transaction.m_valid || transaction.m_before.path.empty())
        return { Error::InvalidValue, 0 };
    return atomic_replace_bytes(
        transaction.m_before.path, transaction.m_before.bytes, transaction.m_after);
}

Result rollback(const Transaction &transaction)
{
    if (!transaction.m_valid || transaction.m_before.path.empty())
        return { Error::InvalidValue, 0 };
    const Result res = atomic_replace_bytes(
        transaction.m_before.path, transaction.m_after, transaction.m_before.bytes);
    if (!res.ok() && res.error != Error::ExternalChange)
        return { Error::RollbackFailed, res.win32_error };
    return res;
}

void slider_changed(PreviewState &state, TimePoint now) noexcept
{
    state.apply_at = now + k_slider_debounce;
}

void preview_applied(PreviewState &state, TimePoint now) noexcept
{
    // 连续拖动不得覆盖最初回滚窗口基线。
    if (!state.revert_at.has_value())
        state.revert_at = now + k_preview_timeout;
}

void confirm_preview(PreviewState &state) noexcept
{
    state.apply_at.reset();
    state.revert_at.reset();
}

PreviewAction poll_preview(PreviewState &state, TimePoint now) noexcept
{
    // 回滚优先于尚未执行的防抖应用，避免超时瞬间仍触发一次写入。
    if (state.revert_at.has_value() && now >= *state.revert_at)
    {
        state.apply_at.reset();
        state.revert_at.reset();
        return PreviewAction::Revert;
    }
    if (state.apply_at.has_value() && now >= *state.apply_at)
    {
        state.apply_at.reset();
        return PreviewAction::Apply;
    }
    return PreviewAction::None;
}

} // namespace paimon_image_menu
