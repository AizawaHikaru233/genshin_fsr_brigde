#pragma once

// NgxConfigParse.h —— INI 配置十进制浮点解析（纯标准库、零 Win32/D3D/NGX/全局状态）。
//
// 为什么不直接用 std::wcstof：
//   1. wcstof 依赖 C locale（若宿主或插件切换 LC_NUMERIC 为逗号小数点，合法配置 "1.0" 会被误拒或截断）；
//   2. wcstof 静默吞掉尾随垃圾（如 "1.0abc" -> 1.0f）、放行十六进制浮点（"0x10"）及非有限值（"inf"/"nan"）；
//   3. wcstof 在上下溢时依赖 errno，而 Release 构型关闭 /EHsc 时应避免任何 locale/errno/异常路径。
// 本头使用纯 ASCII 校验 + std::from_chars(..., std::chars_format::general)：
//   完全独立于 C locale、不碰 errno、不抛异常（适配 Release 无 /EHsc）。
//
// 缓冲区容量与截断契约：
//   - buf_cap < 3 恒假：最小可成功容量为 3（至少 1 个有效字符 + 1 个未截断余量 + 1 个结尾 NUL）；
//   - count >= buf_cap - 1 保守拒判为截断：对应 Win32 GetPrivateProfileStringW 在缓冲区满截断时返回 nSize - 1，
//     宁可拒判极长合法数字，也不接受可能已被截断的残缺数值。

#include <charconv>
#include <cmath>
#include <cstddef>

namespace ngx_config
{

struct FloatParseResult
{
    bool ok;
    float value;
};

inline constexpr std::size_t kMaxTokenLen = 128;

// 仅匹配 6 个纯 ASCII 空白字符，避免 std::iswspace 受当前 C locale 影响或放行全角空白等非 ASCII 字符。
inline constexpr bool is_ascii_space(wchar_t ch) noexcept
{
    return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n' || ch == L'\v' || ch == L'\f';
}

inline FloatParseResult parse_ini_decimal_float(
    const wchar_t *buf, std::size_t count, std::size_t buf_cap) noexcept
{
    if (buf == nullptr || buf_cap < 3 || count == 0 || count >= buf_cap - 1 || buf[count] != L'\0')
        return {false, 0.0f};

    std::size_t first = 0;
    std::size_t last = count;
    while (first < last && is_ascii_space(buf[first]))
        ++first;
    while (last > first && is_ascii_space(buf[last - 1]))
        --last;

    if (first == last)
        return {false, 0.0f};

    const std::size_t len = last - first;
    if (len > kMaxTokenLen)
        return {false, 0.0f};

    // 逐字符校验为可见 ASCII（0x21..0x7E），同时拦截内嵌 NUL、控制字符与非 ASCII 字符。
    char ascii[kMaxTokenLen] {};
    for (std::size_t i = 0; i < len; ++i)
    {
        const wchar_t ch = buf[first + i];
        if (ch < L'\x21' || ch > L'\x7E')
            return {false, 0.0f};
        ascii[i] = static_cast<char>(ch);
    }

    // std::from_chars 不接受前导 '+'，手工剥离时同时拦截 "++" / "+-" 等双符号。
    std::size_t start = 0;
    if (ascii[0] == '+')
    {
        if (len < 2 || ascii[1] == '+' || ascii[1] == '-')
            return {false, 0.0f};
        start = 1;
    }

    float v = 0.0f;
    const char *begin = ascii + start;
    const char *end = ascii + len;
    const auto [ptr, ec] = std::from_chars(begin, end, v, std::chars_format::general);
    if (ec != std::errc{} || ptr != end || !std::isfinite(v))
        return {false, 0.0f};

    return {true, v};
}

} // namespace ngx_config
