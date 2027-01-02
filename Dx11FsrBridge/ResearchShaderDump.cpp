#include "ResearchShaderDump.h"

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <atomic>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <mutex>
#include <new>
#include <share.h>
#include <string>
#include <system_error>
#include <unordered_set>

namespace research_shader_dump
{
namespace
{

// 独立 constexpr 零初始化全局原子标志，避免与函数局部静态对象初始化或析构顺序耦合，
// 保证未武装快返与 DLL_PROCESS_DETACH 停机阶段零锁、零分配。
std::atomic<bool> g_armed { false };
std::atomic<bool> g_detached { false };
std::atomic<bool> g_wants_cs_hook { false };

struct State
{
    std::mutex mutex;
    std::wstring output_dir;
    std::unordered_set<std::uint64_t> target_hashes;
    std::unordered_set<std::uint64_t> claimed_hashes;
};

// 永生长存堆对象：防进程退出/DLL_PROCESS_DETACH 时与工作线程发生静态析构竞态。
State *get_state() noexcept
{
    static State *s = new (std::nothrow) State();
    return s;
}

// GetPrivateProfileStringW 对缺键与显式空值（Key=）若不设非空默认值无法区分：
// 使用哨兵默认值，缺键会精确返回哨兵，显式空值则返回长度 0 的空串。
constexpr wchar_t kMissingSentinel[] = L"\x0001__RSD_KEY_MISSING__\x0001";
constexpr std::size_t kMissingSentinelLen =
    sizeof(kMissingSentinel) / sizeof(kMissingSentinel[0]) - 1;

struct SidecarValue
{
    bool present = false;
    bool truncated = false;
    std::wstring value;
};

bool is_ascii_space(wchar_t ch) noexcept
{
    return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n' ||
           ch == L'\v' || ch == L'\f';
}

std::wstring trim_ascii(const std::wstring &text)
{
    std::size_t first = 0;
    const std::size_t n = text.size();
    while (first < n && is_ascii_space(text[first]))
        ++first;
    std::size_t last = n;
    while (last > first && is_ascii_space(text[last - 1]))
        --last;
    return text.substr(first, last - first);
}

bool read_sidecar_value(const std::filesystem::path &sidecar_path,
                        const wchar_t *key,
                        SidecarValue &out) noexcept
{
    // 侧车编码约束：GetPrivateProfileStringW 原生支持 ASCII/ANSI 与 UTF-16LE BOM；
    // 无 BOM 的 UTF-8 文件若含非 ASCII 路径会被系统代码页（如 GBK）解码，须用纯 ASCII 或 UTF-16LE BOM。
    out = SidecarValue {};
    try
    {
        wchar_t buf[kSidecarValueBufferWChars] {};
        const DWORD cap = static_cast<DWORD>(kSidecarValueBufferWChars);
        const DWORD len = GetPrivateProfileStringW(L"ShaderDump",
                                                   key,
                                                   kMissingSentinel,
                                                   buf,
                                                   cap,
                                                   sidecar_path.c_str());
        if (len == static_cast<DWORD>(kMissingSentinelLen) &&
            std::wcscmp(buf, kMissingSentinel) == 0)
        {
            return true;
        }
        out.present = true;
        if (len >= cap - 1)
        {
            // 缓冲满时 Win32 API 返回 cap - 1；截断内容不能作为合法配置/路径。
            out.truncated = true;
            out.value.assign(buf, static_cast<std::size_t>(cap - 1));
            return true;
        }
        out.value.assign(buf, static_cast<std::size_t>(len));
        return true;
    }
    catch (...)
    {
        out = SidecarValue {};
        return false;
    }
}

bool hex_digit_value(wchar_t ch, std::uint64_t &out) noexcept
{
    if (ch >= L'0' && ch <= L'9')
    {
        out = static_cast<std::uint64_t>(ch - L'0');
        return true;
    }
    if (ch >= L'a' && ch <= L'f')
    {
        out = static_cast<std::uint64_t>(10 + (ch - L'a'));
        return true;
    }
    if (ch >= L'A' && ch <= L'F')
    {
        out = static_cast<std::uint64_t>(10 + (ch - L'A'));
        return true;
    }
    return false;
}

bool parse_hashes(const std::wstring &raw,
                  std::unordered_set<std::uint64_t> &out_hashes,
                  std::string &out_reason) noexcept
{
    try
    {
        out_hashes.clear();
        if (raw.empty())
        {
            out_reason = "hashes_empty";
            return false;
        }

        std::size_t raw_item_count = 0;
        std::size_t start = 0;
        const std::size_t n = raw.size();
        for (std::size_t i = 0; i <= n; ++i)
        {
            if (i != n && raw[i] != L',')
                continue;

            ++raw_item_count;
            if (raw_item_count > kMaxHashes)
            {
                out_reason = "hashes_too_many";
                return false;
            }

            const std::wstring item = trim_ascii(raw.substr(start, i - start));
            start = i + 1;

            if (item.empty())
            {
                out_reason = "hashes_empty_item";
                return false;
            }

            std::size_t pos = 0;
            if (item.size() >= 2 && item[0] == L'0' && (item[1] == L'x' || item[1] == L'X'))
            {
                pos = 2;
                if (pos == item.size())
                {
                    out_reason = "hashes_bare_prefix";
                    return false;
                }
            }

            const std::size_t hex_len = item.size() - pos;
            if (hex_len > 16)
            {
                out_reason = "hashes_item_too_long";
                return false;
            }

            std::uint64_t value = 0;
            for (std::size_t k = pos; k < item.size(); ++k)
            {
                std::uint64_t nibble = 0;
                if (!hex_digit_value(item[k], nibble))
                {
                    out_reason = "hashes_invalid_char";
                    return false;
                }
                value = (value << 4) | nibble;
            }

            if (value == 0)
            {
                out_reason = "hashes_zero";
                return false;
            }

            out_hashes.insert(value);
        }

        if (out_hashes.empty())
        {
            out_reason = "hashes_empty";
            return false;
        }
        return true;
    }
    catch (...)
    {
        out_hashes.clear();
        out_reason = "hashes_parse_exception";
        return false;
    }
}

bool ensure_output_directory(const std::filesystem::path &dir_path,
                             std::string &out_reason) noexcept
{
    try
    {
        const DWORD attrs = GetFileAttributesW(dir_path.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES)
        {
            if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
            {
                out_reason = "output_dir_not_directory";
                return false;
            }
            return true;
        }

        std::error_code ec;
        std::filesystem::create_directories(dir_path, ec);
        if (ec)
        {
            out_reason = "output_dir_create_failed";
            return false;
        }

        const DWORD after_attrs = GetFileAttributesW(dir_path.c_str());
        if (after_attrs == INVALID_FILE_ATTRIBUTES ||
            (after_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
        {
            out_reason = "output_dir_not_directory";
            return false;
        }
        return true;
    }
    catch (...)
    {
        out_reason = "output_dir_exception";
        return false;
    }
}

bool is_valid_stage(const char *stage) noexcept
{
    if (stage == nullptr)
        return false;
    return (stage[0] == 'p' && stage[1] == 's' && stage[2] == '\0') ||
           (stage[0] == 'c' && stage[1] == 's' && stage[2] == '\0');
}

} // namespace

ArmResult arm_from_sidecar(const std::filesystem::path &sidecar_path) noexcept
{
    ArmResult result {};
    g_armed.store(false, std::memory_order_release);
    g_wants_cs_hook.store(false, std::memory_order_release);

    if (g_detached.load(std::memory_order_acquire))
    {
        result.reason = "detached";
        return result;
    }

    try
    {
        if (sidecar_path.empty())
        {
            result.reason = "sidecar_path_empty";
            return result;
        }
        if (!sidecar_path.is_absolute())
        {
            result.reason = "sidecar_path_not_absolute";
            return result;
        }

        const DWORD file_attrs = GetFileAttributesW(sidecar_path.c_str());
        if (file_attrs == INVALID_FILE_ATTRIBUTES)
        {
            result.reason = "sidecar_missing";
            return result;
        }
        if ((file_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
            result.reason = "sidecar_not_file";
            return result;
        }

        SidecarValue enable_val;
        if (!read_sidecar_value(sidecar_path, L"Enable", enable_val))
        {
            result.reason = "enable_read_failed";
            return result;
        }
        if (!enable_val.present)
        {
            result.reason = "disabled";
            return result;
        }
        if (enable_val.truncated)
        {
            result.reason = "enable_truncated";
            return result;
        }
        if (enable_val.value != L"1")
        {
            result.reason = "disabled";
            return result;
        }

        SidecarValue dir_val;
        if (!read_sidecar_value(sidecar_path, L"OutputDir", dir_val))
        {
            result.reason = "output_dir_read_failed";
            return result;
        }
        if (!dir_val.present)
        {
            result.reason = "output_dir_missing";
            return result;
        }
        if (dir_val.truncated)
        {
            result.reason = "output_dir_truncated";
            return result;
        }
        if (dir_val.value.empty())
        {
            result.reason = "output_dir_empty";
            return result;
        }
        if (dir_val.value.find(L'\0') != std::wstring::npos)
        {
            result.reason = "output_dir_nul";
            return result;
        }

        const std::filesystem::path output_path(dir_val.value);
        if (!output_path.is_absolute())
        {
            result.reason = "output_dir_not_absolute";
            return result;
        }

        SidecarValue hashes_val;
        if (!read_sidecar_value(sidecar_path, L"Hashes", hashes_val))
        {
            result.reason = "hashes_read_failed";
            return result;
        }
        if (!hashes_val.present)
        {
            result.reason = "hashes_missing";
            return result;
        }
        if (hashes_val.truncated)
        {
            result.reason = "hashes_truncated";
            return result;
        }

        std::unordered_set<std::uint64_t> parsed_hashes;
        if (!parse_hashes(hashes_val.value, parsed_hashes, result.reason))
            return result;

        if (!ensure_output_directory(output_path, result.reason))
            return result;

        State *s = get_state();
        if (s == nullptr)
        {
            result.reason = "state_alloc_failed";
            return result;
        }

        const std::size_t hash_count = parsed_hashes.size();
        {
            std::lock_guard lock(s->mutex);
            s->output_dir = dir_val.value;
            s->target_hashes = std::move(parsed_hashes);
            s->claimed_hashes.clear();
        }

        // 先发布 wants_cs_hook 再发布 armed，读取侧以 acquire 配对可见。
        g_wants_cs_hook.store(true, std::memory_order_release);
        g_armed.store(true, std::memory_order_release);

        result.armed = true;
        result.hash_count = hash_count;
        result.output_dir = dir_val.value;
        result.reason = "ok";
        return result;
    }
    catch (...)
    {
        g_armed.store(false, std::memory_order_release);
        g_wants_cs_hook.store(false, std::memory_order_release);
        result.armed = false;
        result.reason = "arm_exception";
        return result;
    }
}

bool is_armed() noexcept
{
    return g_armed.load(std::memory_order_acquire) &&
           !g_detached.load(std::memory_order_acquire);
}

bool wants_cs_hook() noexcept
{
    return g_wants_cs_hook.load(std::memory_order_acquire) &&
           !g_detached.load(std::memory_order_acquire);
}

bool maybe_dump_once(const char *stage,
                     std::uint64_t hash,
                     const void *bytecode,
                     std::size_t size) noexcept
{
    if (!g_armed.load(std::memory_order_acquire) ||
        g_detached.load(std::memory_order_acquire))
    {
        return false;
    }
    if (!is_valid_stage(stage) || hash == 0 || bytecode == nullptr || size == 0)
        return false;

    State *s = get_state();
    if (s == nullptr)
        return false;

    std::wstring output_dir;
    try
    {
        {
            std::lock_guard lock(s->mutex);
            if (s->target_hashes.find(hash) == s->target_hashes.end())
                return false;
            // 写盘或改名失败时也保持 hash 已认领：异常目录/权限故障下同一着色器可能
            // 反复触发创建，保持已认领可避免在渲染线程上引发持续磁盘 I/O 风暴。
            if (!s->claimed_hashes.insert(hash).second)
                return false;
            output_dir = s->output_dir;
        }

        wchar_t file_name[128] {};
        const int written = std::swprintf(file_name,
                                          sizeof(file_name) / sizeof(file_name[0]),
                                          L"%hs_%016llX_%zu.dxbc",
                                          stage,
                                          static_cast<unsigned long long>(hash),
                                          size);
        if (written <= 0 ||
            static_cast<std::size_t>(written) >= sizeof(file_name) / sizeof(file_name[0]))
        {
            return false;
        }

        const std::filesystem::path final_path = std::filesystem::path(output_dir) / file_name;
        const std::wstring tmp_path =
            final_path.wstring() + L".tmp." + std::to_wstring(GetCurrentThreadId());

        if (g_detached.load(std::memory_order_acquire))
            return false;

        // AGENTS.md §三 #4：使用 _SH_DENYNO 避免 CRT 默认独占共享模式冲突。
        std::FILE *fp = _wfsopen(tmp_path.c_str(), L"wb", _SH_DENYNO);
        if (fp == nullptr)
            return false;

        const std::size_t wrote = std::fwrite(bytecode, 1, size, fp);
        const bool flush_ok = (std::fflush(fp) == 0);
        const bool close_ok = (std::fclose(fp) == 0);
        if (wrote != size || !flush_ok || !close_ok)
        {
            DeleteFileW(tmp_path.c_str());
            return false;
        }

        if (g_detached.load(std::memory_order_acquire))
        {
            DeleteFileW(tmp_path.c_str());
            return false;
        }

        if (!MoveFileExW(tmp_path.c_str(), final_path.c_str(), MOVEFILE_REPLACE_EXISTING))
        {
            DeleteFileW(tmp_path.c_str());
            return false;
        }
        return true;
    }
    catch (...)
    {
        return false;
    }
}

void mark_detached() noexcept
{
    g_detached.store(true, std::memory_order_release);
    g_armed.store(false, std::memory_order_release);
    g_wants_cs_hook.store(false, std::memory_order_release);
}

#if defined(RESEARCH_SHADER_DUMP_TEST)
void reset_for_test() noexcept
{
    g_armed.store(false, std::memory_order_release);
    g_wants_cs_hook.store(false, std::memory_order_release);
    g_detached.store(false, std::memory_order_release);
    State *s = get_state();
    if (s == nullptr)
        return;
    try
    {
        std::lock_guard lock(s->mutex);
        s->output_dir.clear();
        s->target_hashes.clear();
        s->claimed_hashes.clear();
    }
    catch (...)
    {
    }
}
#endif

} // namespace research_shader_dump

#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS
