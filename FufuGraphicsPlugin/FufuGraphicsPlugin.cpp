#include <windows.h>
#include <tlhelp32.h>
#include <dxgi.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace
{
HMODULE g_module = nullptr;
std::filesystem::path g_module_directory;
std::filesystem::path g_log_path;
std::mutex g_log_mutex;

struct BootstrapConfig
{
    bool enable_bridge = true;
    bool enable_optiscaler = true;
    // ReShade 缺键时的默认值必须与**安装器的 GPU 策略**一致（2026-09-19）。
    //
    // 三方原本不一致：
    //   - Lua 安装器：当时**N 卡整体跳过写 config**；2026-09-27 起改为**恒写**
    //     （N 卡只多打一行日志，见该脚本的 `install.write_config` 调用），
    //     写 `EnableReShade = is_nvidia and "0" or "1"`
    //   - 包内 `config.ini` 模板：`EnableReShade = 0`（N 卡走这条）
    //   - 本处缺键默认：**恒 `true`**
    // 后果：N 卡用户若 config.ini 缺失/损坏，会落到"恒 true" → **开启本应关闭的
    // ReShade**，与安装器策略相反。现改为与 Lua 完全对应的 GPU 判定。
    //
    // 初值仅占位；真正的缺键默认在读取配置处按 `has_nvidia_adapter()` 解析
    //（见 enable_reshade 的读取分支）。`has_nvidia_adapter()` 定义在本文件后文，
    // 但使用点在它之后，故可见。
    bool enable_reshade = true;
    // TextureLoader 为可选组件（opt-in）：config.ini 中**没有该键即视为关闭**。
    // 这与发布包一致（config.ini 模板与两个 Lua 安装器都写 Value=0），键缺失必须落到
    // "关闭"而不是"开启"；所有自动路径（安装 / 还原配置 / 配置缺省）都不会开启它。
    // 2026-09-27 解除 NVIDIA 封锁：N 卡上不再强制停用，用户显式打开开关即按显式启用处理
    //（仅在配置界面标注"不推荐"，见 config.ini 模板的说明）。
    bool enable_texture_loader = false;
    bool reset_configurations = false;
    std::filesystem::path bridge_path;
    std::filesystem::path optiscaler_path;
    // OptiScaler 超分组件所在目录（2026-09-20）。
    // 两种发行布局下不同：平铺 = optiscaler_path.parent_path()；
    // 嵌套 = optiscaler_path.parent_path() / "OptiScaler"。
    // 供 `[Libraries] OptiDllPath` 使用（OptiScaler 查找超分组件的唯一依据）。
    std::filesystem::path optiscaler_component_directory;
    std::filesystem::path reshade_path;
    std::filesystem::path texture_loader_path;
    std::wstring texture_loader_mod_path; // 自定义 Mod 加载路径（空 = DLL 同目录 Mods）
    std::wstring trigger_module = L"WINTRUST.dll";
    DWORD timeout_ms = 30000;
    // 轮询间隔（2026-09-19）：原为 **2ms** —— 配合 30s 超时意味着最多
    // **15000 次** `GetModuleHandleW` 轮询，纯烧 CPU。
    //
    // 而被等待的事件是"游戏加载 WINTRUST.dll"，属**毫秒级以上的模块加载**，
    // 不是纳秒级状态变化：25ms 粒度下最坏只多等 25ms，对启动时序无可感影响，
    // 却把轮询次数降到 1200 次（**约 1/12**）。
    // 该值仍可由 config.ini 覆盖（见下方解析，范围 1..1000）。
    DWORD poll_interval_ms = 25;
    bool reject_game_directory_proxies = true;
};

std::string wide_to_utf8(const std::wstring_view value)
{
    if (value.empty())
        return {};
    const int length = WideCharToMultiByte(
        CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0)
        return {};
    std::string output(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, value.data(), static_cast<int>(value.size()), output.data(), length, nullptr, nullptr);
    return output;
}

std::wstring utf8_to_wide(const std::string_view value)
{
    if (value.empty())
        return {};
    const int length = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (length <= 0)
        return {};
    std::wstring output(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), output.data(), length);
    return output;
}

std::wstring trim(std::wstring value)
{
    const auto is_space = [](const wchar_t c) { return std::iswspace(c) != 0; };
    value.erase(value.begin(), std::find_if_not(value.begin(), value.end(), is_space));
    value.erase(std::find_if_not(value.rbegin(), value.rend(), is_space).base(), value.end());
    if (value.size() >= 2 && value.front() == L'"' && value.back() == L'"')
        value = value.substr(1, value.size() - 2);
    return value;
}

std::wstring lower(std::wstring value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](const wchar_t c) {
        return static_cast<wchar_t>(std::towlower(c));
    });
    return value;
}

// 日志文件句柄（2026-09-19：原先它是 `write_log` 内的**函数局部 static**，
// 导致两个真实缺陷）：
//   1. **永不关闭** —— 进程生命周期内一直持有该文件句柄；
//   2. `reset_log()` 用 CREATE_ALWAYS 截断文件后**无法使其失效** —— 缓存的句柄
//      仍指向被截断后的旧文件对象，后续 write_log 追加的位置与预期不符。
// 提到文件作用域后，`reset_log()` 可以先关闭再让 `write_log` 重新打开。
//
// ⚠️ 2026-09-19（实机回归：进程残留）：**句柄本身用原子量**，不要用 mutex 保护。
// 前一次改动让 `DllMain(DLL_PROCESS_DETACH)` 调用一个**取 mutex** 的关闭函数 ——
// 那是 Windows 上最经典的死锁模式之一：
//   DllMain 在 DETACH 时持有 loader lock；若此时 worker 线程正持该 mutex 在写日志
//   （或它随后要在 loader lock 下做任何事），两边互等 → **DETACH 永不返回**
//   → 进程退不掉 → **残留**。
// 当时注释只论证了"`CloseHandle` 不依赖 loader lock"，**漏了外层 mutex**。
// 现在：句柄用 `std::atomic<HANDLE>` 交换（无锁），DETACH 路径不再取任何锁。
std::mutex g_log_handle_mutex;
std::atomic<HANDLE> g_log_handle { INVALID_HANDLE_VALUE };

// 常规路径（非 DETACH）：可取锁，语义与 `write_log` 的句柄获取串行。
void close_log_handle()
{
    std::lock_guard lock(g_log_handle_mutex);
    HANDLE handle = g_log_handle.exchange(INVALID_HANDLE_VALUE, std::memory_order_acq_rel);
    if (handle != INVALID_HANDLE_VALUE)
        CloseHandle(handle);
}

// **DETACH 专用**：不取任何锁，只用原子交换取出句柄再关闭。
//
// 为什么必须单独有一个：`DllMain` 在 loader lock 下执行，取 mutex 会死锁（见上）。
// 原子交换本身是用户态操作，`CloseHandle` 是内核调用，两者都不需要 loader lock。
// 代价：若 worker 线程**恰好**在同一瞬间也持有旧句柄值并正在 `WriteFile`，
// 那次写入可能失败 —— 这是可接受的（进程正在退出，丢最后一行日志无所谓），
// 远优于进程残留。
void close_log_handle_no_lock()
{
    HANDLE handle = g_log_handle.exchange(INVALID_HANDLE_VALUE, std::memory_order_acq_rel);
    if (handle != INVALID_HANDLE_VALUE)
        CloseHandle(handle);
}

void write_log(const std::string &message)
{
    std::lock_guard lock(g_log_mutex);
    if (g_log_path.empty())
        return;

    SYSTEMTIME time {};
    GetLocalTime(&time);
    char prefix[96] {};
    _snprintf_s(
        prefix,
        _TRUNCATE,
        "%04u-%02u-%02u %02u:%02u:%02u.%03u pid=%lu tid=%lu ",
        time.wYear,
        time.wMonth,
        time.wDay,
        time.wHour,
        time.wMinute,
        time.wSecond,
        time.wMilliseconds,
        GetCurrentProcessId(),
        GetCurrentThreadId());

    const std::string line = std::string(prefix) + message + "\r\n";
    {
        std::lock_guard handle_lock(g_log_handle_mutex);
        HANDLE handle = g_log_handle.load(std::memory_order_acquire);
        if (handle == INVALID_HANDLE_VALUE)
        {
            handle = CreateFileW(
                g_log_path.c_str(),
                FILE_APPEND_DATA,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_ALWAYS,
                FILE_ATTRIBUTE_NORMAL,
                nullptr);
            if (handle == INVALID_HANDLE_VALUE)
                return;
            g_log_handle.store(handle, std::memory_order_release);
        }
        DWORD written = 0;
        WriteFile(handle, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    }
}

void reset_log()
{
    // 先关掉缓存句柄（2026-09-19）：否则下面的 CREATE_ALWAYS 截断之后，
    // write_log 仍会往**旧句柄**追加，日志位置与预期不符。
    close_log_handle();
    HANDLE file = CreateFileW(
        g_log_path.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (file != INVALID_HANDLE_VALUE)
        CloseHandle(file);
}

std::filesystem::path module_path(const HMODULE module)
{
    // 动态缓冲（2026-09-19）：原为 `wchar_t buffer[32768]`（**64KB 栈**）。
    // `module_path` 在启动路径上被多次调用（`is_target_process`、`absolute_from`、
    // 各路径解析），每次压 64KB 栈既浪费又逼近默认 1MB 栈上限。
    // 用 `std::wstring` 按需分配，语义不变（仍按 length 构造，失败返回空路径）。
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetModuleFileNameW(module, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size())
        return {};
    buffer.resize(length);
    return std::filesystem::path(buffer);
}

// 从**本模块自身的版本资源**读取版本串（2026-09-19）。
//
// 为什么需要：日志原硬编码 `version=2.0.0`，而 `.rc` 已是 `2.2.0.0`
// （`config.ini` 与 Lua 也写 `2.2.0`）—— 版本号多处硬编码、日志与实际不符。
// 现改为读自身的 `VS_VERSION_INFO`，使 **`.rc` 成为唯一事实源**：
// 改 rc 后日志自动跟随，不会再出现"日志版本落后"。
//
// 取 `FileVersion` 字符串（如 "2.2.0.0"）；查询失败返回空串，调用方自行降级。
std::string module_version_string(const HMODULE module)
{
    const std::filesystem::path path = module_path(module);
    if (path.empty())
        return {};

    DWORD handle = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &handle);
    if (size == 0)
        return {};

    std::vector<std::uint8_t> buffer(size);
    if (GetFileVersionInfoW(path.c_str(), handle, size, buffer.data()) == FALSE)
        return {};

    // 语言/代码页取自 rc 的 Translation（0x0804 = zh-CN，1200 与 0x04B0 同值）
    static const wchar_t *k_queries[] = {
        L"\\StringFileInfo\\080404B0\\FileVersion",
        L"\\StringFileInfo\\040904B0\\FileVersion", // en-US 回退
    };
    for (const wchar_t *query : k_queries)
    {
        void *value = nullptr;
        UINT length = 0;
        if (VerQueryValueW(buffer.data(), query, &value, &length) != FALSE &&
            value != nullptr && length > 0)
        {
            const auto *text = static_cast<const wchar_t *>(value);
            // length 含结尾 NUL；用 wcsnlen 兼容两种情况
            const std::size_t chars = wcsnlen(text, length);
            if (chars > 0)
                return wide_to_utf8(std::wstring_view(text, chars));
        }
    }
    return {};
}

bool file_exists(const std::filesystem::path &path)
{
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::filesystem::path absolute_from(const std::filesystem::path &base, const std::filesystem::path &path)
{
    const std::filesystem::path candidate = path.is_absolute() ? path : base / path;
    // 动态缓冲（2026-09-19）：原为 `wchar_t buffer[32768]`（**64KB 栈**）。
    // 语义不变：失败（含过长）时返回未规范化的 candidate，与旧行为一致。
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetFullPathNameW(candidate.c_str(), static_cast<DWORD>(buffer.size()),
                                          buffer.data(), nullptr);
    if (length == 0 || length >= buffer.size())
        return candidate;
    buffer.resize(length);
    return std::filesystem::path(buffer);
}

std::string trim_ascii(std::string value)
{
    const auto is_space = [](const unsigned char c) { return std::isspace(c) != 0; };
    value.erase(value.begin(), std::find_if_not(value.begin(), value.end(), is_space));
    value.erase(std::find_if_not(value.rbegin(), value.rend(), is_space).base(), value.end());
    return value;
}

std::string lower_ascii(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](const unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

bool read_utf8_file(const std::filesystem::path &path, std::string &bytes)
{
    bytes.clear();
    HANDLE file = CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER size {};
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 || size.QuadPart > 4 * 1024 * 1024)
    {
        CloseHandle(file);
        return false;
    }
    bytes.resize(static_cast<std::size_t>(size.QuadPart));
    DWORD read = 0;
    const BOOL ok = bytes.empty() || ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr);
    CloseHandle(file);
    if (!ok)
    {
        bytes.clear();
        return false;
    }
    bytes.resize(read);
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
        static_cast<unsigned char>(bytes[1]) == 0xBB && static_cast<unsigned char>(bytes[2]) == 0xBF)
    {
        bytes.erase(0, 3);
    }
    return true;
}

bool write_utf8_file(const std::filesystem::path &path, const std::string &bytes)
{
    HANDLE file = CreateFileW(
        path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    const BOOL ok = bytes.empty() || WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    CloseHandle(file);
    return ok && written == bytes.size();
}

std::vector<std::string> split_ini_lines(const std::string &text)
{
    std::vector<std::string> lines;
    std::size_t position = 0;
    while (position <= text.size())
    {
        const std::size_t end = text.find('\n', position);
        std::string line = text.substr(position, end == std::string::npos ? end : end - position);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        lines.push_back(std::move(line));
        if (end == std::string::npos)
            break;
        position = end + 1;
    }
    if (!lines.empty() && lines.back().empty())
        lines.pop_back();
    return lines;
}

// 在已按行拆分的 ini 文本中定位 `[section]` 下 `key` 的值。
//
// ⚠️ 2026-09-23（`[待办 4]` ②「section 扫描循环可读性」）：此前
// `ini_has_key_utf8` 与 `ini_value_is_empty_utf8` 各写了一份**逐字相同**的
// 段扫描循环（只差返回值），改一处容易漏改另一处。现在只留这一份。
//
// 语义（与旧实现逐条一致，勿轻改）：
//   - 段名/键名都做 `trim` + 小写比较（ini 大小写不敏感）
//   - 空行、`;` `#` 开头的注释行跳过
//   - 行内以**第一个** `=` 分隔；键名右侧 trim 后比较
//   - 找到返回 true，`*value` 为 `=` 右侧 trim 后的内容（可为空串）
bool find_ini_value_utf8(const std::vector<std::string> &lines,
                         const std::string &section, const std::string &key,
                         std::string *value)
{
    const std::string wanted_section = lower_ascii(section);
    const std::string wanted_key = lower_ascii(key);
    std::string current_section;
    for (const std::string &raw_line : lines)
    {
        const std::string line = trim_ascii(raw_line);
        if (line.size() >= 2 && line.front() == '[' && line.back() == ']')
        {
            current_section = lower_ascii(trim_ascii(line.substr(1, line.size() - 2)));
            continue;
        }
        if (current_section != wanted_section || line.empty() || line.front() == ';' || line.front() == '#')
            continue;
        const std::size_t separator = line.find('=');
        if (separator != std::string::npos &&
            lower_ascii(trim_ascii(line.substr(0, separator))) == wanted_key)
        {
            if (value != nullptr)
                *value = trim_ascii(line.substr(separator + 1));
            return true;
        }
    }
    return false;
}

bool ini_has_key_utf8(const std::filesystem::path &path, const std::string &section, const std::string &key)
{
    std::string bytes;
    if (!read_utf8_file(path, bytes))
        return false;
    return find_ini_value_utf8(split_ini_lines(bytes), section, key, nullptr);
}

// 键的值是否**为空**（键不存在、或 `key=` 后为空白 ⇒ 都算空）。
//
// ⚠️ 2026-09-23：`ini_has_key_utf8` **不能**用于此判断 —— 它对 `PresetPath=`
// 这种"键在但值为空"的情况同样返回 true，会把空值当成"已配置"而跳过写入。
bool ini_value_is_empty_utf8(const std::filesystem::path &path, const std::string &section, const std::string &key)
{
    std::string bytes;
    if (!read_utf8_file(path, bytes))
        return true; // 读不到就当空，交由调用方写入
    std::string value;
    if (!find_ini_value_utf8(split_ini_lines(bytes), section, key, &value))
        return true; // 键不存在 ⇒ 空
    return value.empty();
}

bool set_ini_value_utf8(
    const std::filesystem::path &path,
    const std::string &section,
    const std::string &key,
    const std::string &value)
{
    std::string bytes;
    if (!read_utf8_file(path, bytes))
        return false;
    std::vector<std::string> lines = split_ini_lines(bytes);
    const std::string wanted_section = lower_ascii(section);
    const std::string wanted_key = lower_ascii(key);
    std::size_t section_begin = lines.size();
    std::size_t section_end = lines.size();
    for (std::size_t index = 0; index < lines.size(); ++index)
    {
        const std::string line = trim_ascii(lines[index]);
        if (line.size() < 2 || line.front() != '[' || line.back() != ']')
            continue;
        const std::string current = lower_ascii(trim_ascii(line.substr(1, line.size() - 2)));
        if (section_begin != lines.size())
        {
            section_end = index;
            break;
        }
        if (current == wanted_section)
            section_begin = index;
    }

    if (section_begin == lines.size())
    {
        // 目标 section 不存在：先在整个文件（无 section 区）找同名键替换，
        // 找不到才追加 "key=value"（不带 section）——适配 TextureLoader 的
        // 自研无 section 行解析格式，避免产生重复键导致旧空值遮蔽新值。
        std::size_t any_key = lines.size();
        for (std::size_t index = 0; index < lines.size(); ++index)
        {
            const std::string line = trim_ascii(lines[index]);
            if (line.empty() || line.front() == ';' || line.front() == '#' || line.front() == '[')
                continue;
            const std::size_t separator = line.find('=');
            if (separator != std::string::npos &&
                lower_ascii(trim_ascii(line.substr(0, separator))) == wanted_key)
            {
                any_key = index;
                break;
            }
        }
        const std::string replacement = key + "=" + value;
        if (any_key != lines.size())
        {
            const std::string current = trim_ascii(lines[any_key]);
            const std::size_t eq = current.find('=');
            if (eq != std::string::npos && trim_ascii(current.substr(eq + 1)) == value)
                return true; // 值未变化：不重写文件
            lines[any_key] = replacement;
        }
        else
        {
            if (!lines.empty() && !lines.back().empty())
                lines.push_back({});
            lines.push_back(replacement);
        }
    }
    else
    {
        std::size_t key_index = lines.size();
        for (std::size_t index = section_begin + 1; index < section_end; ++index)
        {
            const std::string line = trim_ascii(lines[index]);
            if (line.empty() || line.front() == ';' || line.front() == '#')
                continue;
            const std::size_t separator = line.find('=');
            if (separator != std::string::npos &&
                lower_ascii(trim_ascii(line.substr(0, separator))) == wanted_key)
            {
                key_index = index;
                break;
            }
        }
        const std::string replacement = key + "=" + value;
        if (key_index != lines.size())
        {
            const std::string current = trim_ascii(lines[key_index]);
            const std::size_t eq = current.find('=');
            if (eq != std::string::npos && trim_ascii(current.substr(eq + 1)) == value)
                return true; // 值未变化：不重写文件
            lines[key_index] = replacement;
        }
        else
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(section_end), replacement);
    }

    std::string output;
    for (const auto &line : lines)
        output += line + "\r\n";
    return write_utf8_file(path, output);
}

bool copy_file_replace(const std::filesystem::path &source, const std::filesystem::path &destination)
{
    return file_exists(source) && CopyFileW(source.c_str(), destination.c_str(), FALSE) != FALSE;
}

bool prepare_reshade_game_configuration(const BootstrapConfig &config)
{
    const std::filesystem::path game_directory = module_path(nullptr).parent_path();
    const std::filesystem::path reshade_directory = config.reshade_path.parent_path();
    const std::filesystem::path default_directory = g_module_directory / L"payload" / L"default_config";
    const std::filesystem::path game_ini = game_directory / L"ReShade.ini";
    const std::filesystem::path game_preset = game_directory / L"ReShadePreset.ini";
    const std::filesystem::path legacy_ini = reshade_directory / L"ReShade.ini";
    const std::filesystem::path legacy_preset = reshade_directory / L"ReShadePreset.ini";
    const bool redirect_config = ini_has_key_utf8(game_ini, "INSTALL", "BasePath");

    if (!file_exists(game_ini) || redirect_config)
    {
        const std::filesystem::path source = file_exists(legacy_ini)
            ? legacy_ini : default_directory / L"ReShade.ini";
        if (!copy_file_replace(source, game_ini))
        {
            write_log("reshade_game_config_failed reason=ini_copy source=" + wide_to_utf8(source.wstring()));
            return false;
        }
    }
    if (!file_exists(game_preset))
    {
        const std::filesystem::path source = file_exists(legacy_preset)
            ? legacy_preset : default_directory / L"ReShadePreset.ini";
        if (!copy_file_replace(source, game_preset))
        {
            write_log("reshade_game_config_failed reason=preset_copy source=" + wide_to_utf8(source.wstring()));
            return false;
        }
    }

    const std::filesystem::path shader_root = reshade_directory / L"reshade-shaders";
    const std::filesystem::path screenshots = game_directory / L"Screenshots";
    CreateDirectoryW(screenshots.c_str(), nullptr);

    // ---------------------------------------------------------------------
    // 路径键写入策略（2026-09-23，与安装器 `Configure.ps1` 保持一致）
    //
    // **3 项指向 payload 的路径：每次覆写。** 它们指向 `payload\ReShade\reshade-shaders\`
    // —— 非默认位置，ReShade 无从猜测；且随安装位置移动，必须刷新到当前实际路径。
    //
    // **2 项指向游戏目录的路径：仅在为空时写入。** `ReShade.ini` 本身就在游戏目录，
    // 而 `.\ReShadePreset.ini` / `.\Screenshots` 正是相对该 ini 的默认基准
    // ⇒ 不随安装位置移动。**本函数每次启动游戏都会执行**，原先无条件覆写会
    // 把用户在 ReShade 界面里改过的设置（例如自定义截图目录）**每次启动都重置**。
    // ---------------------------------------------------------------------
    bool configured = true;
    configured = set_ini_value_utf8(game_ini, "ADDON", "AddonPath",
                     wide_to_utf8((shader_root / L"Addons").wstring())) && configured;
    configured = set_ini_value_utf8(game_ini, "GENERAL", "EffectSearchPaths",
                     wide_to_utf8((shader_root / L"Shaders").wstring())) && configured;
    configured = set_ini_value_utf8(game_ini, "GENERAL", "TextureSearchPaths",
                     wide_to_utf8((shader_root / L"Textures").wstring())) && configured;
    if (ini_value_is_empty_utf8(game_ini, "GENERAL", "PresetPath"))
        configured = set_ini_value_utf8(game_ini, "GENERAL", "PresetPath", ".\\ReShadePreset.ini") && configured;
    if (ini_value_is_empty_utf8(game_ini, "SCREENSHOT", "SavePath"))
        configured = set_ini_value_utf8(game_ini, "SCREENSHOT", "SavePath", ".\\Screenshots") && configured;
    if (!configured)
    {
        write_log("reshade_game_config_failed reason=ini_update path=" + wide_to_utf8(game_ini.wstring()));
        return false;
    }

    write_log("reshade_game_config_ready ini=" + wide_to_utf8(game_ini.wstring()) +
        " log_directory=" + wide_to_utf8(game_directory.wstring()) +
        " effects=" + wide_to_utf8(shader_root.wstring()));
    return true;
}

std::string read_policy_value(
    const std::filesystem::path &path,
    const wchar_t *key,
    const wchar_t *fallback)
{
    wchar_t value[64] {};
    GetPrivateProfileStringW(L"FSR4Policy", key, fallback, value, static_cast<DWORD>(std::size(value)), path.c_str());
    return wide_to_utf8(value);
}

struct DetectedFsr4Policy
{
    bool supported = false;
    bool prefer_fp8 = false;
    bool rdna2 = false; // AMD RX 6000 系：Ffx12AsyncUpscale 默认同步（HDR 下异步会闪烁）
    std::wstring gpu_name;
};

// 系列级匹配：在名称中找 marker（如 "RTX"），跳过空格后要求以某个系列前缀开头
// 且后随数字。这样 "RTX 4070 Ti SUPER"、"RTX 4090D"、"RX 7600M XT" 等任意后缀
// 变体都能命中，而 "RTX 3500 Ada"（35 非 30）、"RX 590"（5 非 9）不会误配。
bool name_contains_series(
    const std::wstring &name,
    const wchar_t *marker,
    std::initializer_list<const wchar_t *> series_prefixes)
{
    const std::wstring normalized_name = lower(name);
    const std::wstring normalized_marker = lower(marker);
    const std::size_t marker_length = normalized_marker.size();
    std::size_t position = normalized_name.find(normalized_marker);
    while (position != std::wstring::npos)
    {
        if (position == 0 || !iswalnum(normalized_name[position - 1]))
        {
            std::size_t cursor = position + marker_length;
            while (cursor < normalized_name.size() && normalized_name[cursor] == L' ')
                ++cursor;
            for (const wchar_t *prefix : series_prefixes)
            {
                const std::wstring normalized_prefix = lower(prefix);
                const std::size_t prefix_length = normalized_prefix.size();
                if (normalized_name.compare(cursor, prefix_length, normalized_prefix) == 0 &&
                    cursor + prefix_length < normalized_name.size() &&
                    normalized_name[cursor + prefix_length] >= L'0' &&
                    normalized_name[cursor + prefix_length] <= L'9')
                {
                    return true;
                }
            }
        }
        position = normalized_name.find(normalized_marker, position + marker_length);
    }
    return false;
}

// 增加按 Device ID 精确分类（核显名字通常只是
// "AMD Radeon(TM) Graphics"，不含型号，名字匹配识别不到——Device ID 才是权威）。
enum class Fsr4GpuClass { Unsupported, Fp8, Int8 };

// AMD（VEN_1002）FSR4 分类：RDNA4 独显 → FP8；RDNA2 独显与 RDNA3/3.5（独显+核显）→ INT8。
// 2026-10：RDNA2 独显不再封锁（旧注释里"4.0.2c 文件渠道未就绪"的前提已不成立：
// 官方 FSR4 由 Adrenalin 26.10.1+ 驱动提供，驱动不足时仍按 INT8 兼容路径跑）。
// Device ID 来源于 GPU 硬件 ID 汇总表（AMD RDNA2-4）。
static Fsr4GpuClass classify_amd_fsr4(std::uint32_t device_id)
{
    static constexpr std::uint32_t fp8_ids[] = {
        0x7550, 0x7551, 0x7590, // RDNA4 Navi 48/44: RX 9070/9070 XT/9060 XT/9050, AI PRO R9700
    };
    static constexpr std::uint32_t rdna2_dgpu_ids[] = {
        // Navi 21 (RX 6900/6800) + Navi 22 (RX 6700/6750)
        0x73BF, 0x73A5, 0x73AF, 0x73A2, 0x73AB, 0x73AE,
        0x73DF, 0x73E3, 0x73E1, 0x73E4, 0x73DE,
        // Navi 23 (RX 6600/6650) + Navi 24 (RX 6500/6400)
        0x73FF, 0x73EF, 0x73F1, 0x73E9, 0x73E8, 0x73EA, 0x73E0, 0x73F0,
        0x743F, 0x7422, 0x7421, 0x7423, 0x7424, 0x7431,
    };
    static constexpr std::uint32_t int8_ids[] = {
        // RDNA3 dGPU (RX 7000, Navi 3x) —— 0x73F0 是 Navi 23，归上面的 RDNA2 组
        0x744C, 0x7448, 0x7449, 0x744A, 0x744B, 0x745E, 0x7460, 0x7461,
        0x7470, 0x747E, 0x7480, 0x7481, 0x7483, 0x7487, 0x748B,
        0x7489, 0x7499, 0x749F,
        // RDNA3 iGPU (740M/760M/780M)
        0x15BF, 0x15C8, 0x164F, 0x1900, 0x1901,
        // RDNA3.5 iGPU (840M/860M/880M/890M/8050S/8060S)
        0x150E, 0x1586, 0x1114, 0x1902,
    };
    for (const std::uint32_t id : fp8_ids)
        if (device_id == id)
            return Fsr4GpuClass::Fp8;
    for (const std::uint32_t id : rdna2_dgpu_ids)
        if (device_id == id)
            return Fsr4GpuClass::Int8;
    for (const std::uint32_t id : int8_ids)
        if (device_id == id)
            return Fsr4GpuClass::Int8;
    return Fsr4GpuClass::Unsupported;
}

// AMD（VEN_1002）RDNA2（RX 6000 系，Navi 21/22/23/24 与 RDNA2 核显）。
// 用途：Ffx12AsyncUpscale 的默认值——RDNA2 在游戏 HDR 渲染下输出目标逐帧
// 双缓冲交替，与异步交叠的单槽 pending 错位（黑屏与正常画面交替），故默认同步。
// 注：0x73F0（RX 6600/6650 XT，Navi 23）历史上被误归 RDNA3，此处归位。
static bool is_amd_rdna2_device(std::uint32_t device_id)
{
    static constexpr std::uint32_t ids[] = {
        // Navi 21 (RX 6900/6800)
        0x73BF, 0x73A5, 0x73AF, 0x73A2, 0x73AB, 0x73AE,
        // Navi 22 (RX 6700/6750)
        0x73DF, 0x73E3, 0x73E1, 0x73E4, 0x73DE,
        // Navi 23 (RX 6600/6650)
        0x73FF, 0x73EF, 0x73F1, 0x73E9, 0x73E8, 0x73EA, 0x73E0, 0x73F0,
        // Navi 24 (RX 6500/6400)
        0x743F, 0x7422, 0x7421, 0x7423, 0x7424, 0x7431,
        // RDNA2 iGPU (Van Gogh / Rembrandt)
        0x1638, 0x164C, 0x1681,
    };
    for (const std::uint32_t id : ids)
        if (device_id == id)
            return true;
    return false;
}

// NVIDIA（VEN_10DE）16-50 系（GTX 16 + RTX 20/30/40/50）→ INT8。
// Device ID 来源于 GPU 硬件 ID 汇总表（NVIDIA RTX 16-50 系）。
static bool is_nvidia_int8_device(std::uint32_t device_id)
{
    static constexpr std::uint32_t ids[] = {
        // Turing: RTX 20 / GTX 16
        0x1E02, 0x1E03, 0x1E04, 0x1E07, 0x1E81, 0x1E82, 0x1E84, 0x1E87, 0x1E89,
        0x1EC2, 0x1EC7, 0x1F02, 0x1F03, 0x1F06, 0x1F07, 0x1F08, 0x1F42, 0x1F47,
        0x2182, 0x2184, 0x2187, 0x2188, 0x21C4, 0x1F82, 0x1F83,
        0x1E90, 0x1ED0, 0x1E91, 0x1ED1, 0x1E93, 0x1ED3, 0x1F10, 0x1F50, 0x1F54,
        0x1F11, 0x1F15, 0x1F51, 0x1F55, 0x1F12, 0x1F14,
        0x2191, 0x21D1, 0x2192, 0x1F91, 0x1F92, 0x1F94, 0x1F96, 0x1F99, 0x1F9D,
        0x1F95, 0x1FD9, 0x1FDD, 0x1F97, 0x1F98, 0x1F9C, 0x1F9F, 0x1FA0,
        0x1E30, 0x1FB0, 0x1FF0, 0x1FB1, 0x1FB2, 0x1FF2, 0x1FB6, 0x1FBA, 0x1FB7,
        0x1FBB, 0x1FBC, 0x1FB8, 0x1FB9, 0x1FF9,
        // Ampere: RTX 30
        0x2203, 0x2204, 0x2205, 0x2206, 0x2207, 0x2208, 0x220A, 0x2216,
        0x2414, 0x2482, 0x2484, 0x2486, 0x2487, 0x2488, 0x2489, 0x248C, 0x248D, 0x248E,
        0x24C7, 0x24C8, 0x24C9, 0x2501, 0x2503, 0x2509, 0x2544, 0x2508,
        0x2582, 0x2583, 0x2584, 0x25A7, 0x25A9, 0x25AD, 0x25ED, 0x25A6, 0x25AA,
        0x2420, 0x2460, 0x249C, 0x24DC, 0x249D, 0x24DD, 0x2520, 0x2521, 0x2560, 0x2561,
        0x2523, 0x2563, 0x25A0, 0x25E0, 0x25A2, 0x25A5, 0x25E2, 0x25E5, 0x25AB, 0x25AC, 0x25EC,
        0x2230, 0x2231, 0x2232, 0x2233, 0x24B0, 0x2531, 0x2571, 0x25B0, 0x25B2, 0x25B6,
        0x2438, 0x24B6, 0x24B7, 0x24B8, 0x24B9, 0x24BB, 0x24BA, 0x25B8, 0x25B9, 0x25BA,
        0x25BB, 0x25BD, 0x25BC,
        // Ada: RTX 40
        0x2684, 0x2685, 0x2702, 0x2704, 0x2705, 0x2709, 0x2782, 0x2783, 0x2786, 0x2788,
        0x2803, 0x2805, 0x2808, 0x2882, 0x2717, 0x2757, 0x27A0, 0x27E0,
        0x2820, 0x2860, 0x28A0, 0x28E0, 0x28A1, 0x28E1, 0x2822, 0x28A3, 0x28E3,
        0x26B1, 0x26B2, 0x26B3, 0x27B0, 0x27B1, 0x27B2, 0x28B0,
        0x2730, 0x27BA, 0x27BB, 0x28B8, 0x28B9, 0x28BA, 0x28BB,
        // Blackwell: RTX 50
        0x2B85, 0x2B87, 0x2B8C, 0x2C02, 0x2C05, 0x2F04, 0x2F06, 0x2D04, 0x2D05, 0x2D83,
        0x2C18, 0x2C58, 0x2C19, 0x2C59, 0x2F18, 0x2F58, 0x2D18, 0x2D58, 0x2D19, 0x2D59,
        0x2D98, 0x2DD8, 0x2BB1, 0x2BB4,
    };
    for (const std::uint32_t id : ids)
        if (device_id == id)
            return true;
    return false;
}

// NVIDIA RTX（20/30/40/50，不含 GTX 16）：DLSS Runtime 只对 RTX 部署。
static bool is_nvidia_rtx_device(std::uint32_t device_id)
{
    // GTX 16（Turing TU116/TU117，含 MX450/MX550）不算 RTX。
    static constexpr std::uint32_t gtx16_ids[] = {
        0x2182, 0x2184, 0x2187, 0x2188, 0x21C4, 0x1F82, 0x1F83,
        0x2191, 0x21D1, 0x2192, 0x1F91, 0x1F92, 0x1F94, 0x1F96, 0x1F99, 0x1F9D,
        0x1F95, 0x1FD9, 0x1FDD, 0x1F97, 0x1F98, 0x1F9C, 0x1F9F, 0x1FA0,
    };
    for (const std::uint32_t id : gtx16_ids)
        if (device_id == id)
            return false;
    return is_nvidia_int8_device(device_id);
}

// Intel Arc 独显（VEN_8086）：Alchemist 0x5600-0x56FF + Battlemage 0xE200-0xE2FF。
static bool is_intel_arc_device(std::uint32_t device_id)
{
    return (device_id >= 0x5600 && device_id <= 0x56FF) ||
           (device_id >= 0xE200 && device_id <= 0xE2FF);
}

// 本机是否存在 NVIDIA 显示适配器。
// 用途：ReShade 缺键时的默认值按 GPU 厂商解析（`EnableReShade = is_nvidia and "0" or "1"`，
// 见 configure 的缺键分支）。
// TextureLoader 自 2026-09-27 起不再据此强制停用：它在 NVIDIA 上只是"不推荐"
//（可能加载丢失，见 TextureLoader/README.md），用户显式启用时照常加载。
// 策略取保守方向：只要存在任一非软件 NVIDIA 适配器即判定为真（覆盖核显 + N 卡独显的混合机型）。
bool has_nvidia_adapter()
{
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))) ||
        factory == nullptr)
    {
        return false;
    }
    bool found = false;
    for (UINT index = 0;; ++index)
    {
        IDXGIAdapter1 *adapter = nullptr;
        if (factory->EnumAdapters1(index, &adapter) != S_OK || adapter == nullptr)
            break;
        DXGI_ADAPTER_DESC1 desc {};
        const HRESULT result = adapter->GetDesc1(&desc);
        adapter->Release();
        if (FAILED(result) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0)
            continue;
        const std::wstring name = lower(desc.Description);
        if (desc.VendorId == 0x10DE || name.find(L"nvidia") != std::wstring::npos ||
            name.find(L"geforce") != std::wstring::npos)
        {
            found = true;
            break;
        }
    }
    factory->Release();
    return found;
}

DetectedFsr4Policy detect_fsr4_gpu_policy()
{
    // 进程内缓存（2026-09-19）：本函数被调用 **3 次**
    //（`apply_optiscaler_managed_settings`、配置初始化、配置 reset），
    // 每次都会 `CreateDXGIFactory1` + 逐个 `EnumAdapters1` —— 纯重复开销。
    //
    // 结果在**进程生命周期内是常量**：适配器集合、厂商 ID、型号名都不会在
    // 插件运行期间变化（换显卡需要重启进程）。故用函数局部 static 缓存一次。
    //
    // 说明：`static` 的初始化是线程安全的（C++11 magic statics），
    // 且本函数目前只在启动线程调用；即便将来多线程调用也不会重复枚举。
    static const DetectedFsr4Policy cached = []
    {
    DetectedFsr4Policy best {};
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))) ||
        factory == nullptr)
    {
        return best;
    }

    for (UINT adapter_index = 0;; ++adapter_index)
    {
        IDXGIAdapter1 *adapter = nullptr;
        if (factory->EnumAdapters1(adapter_index, &adapter) != S_OK || adapter == nullptr)
            break;
        DXGI_ADAPTER_DESC1 desc {};
        const HRESULT desc_result = adapter->GetDesc1(&desc);
        adapter->Release();
        if (FAILED(desc_result) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0)
            continue;

        const std::wstring name = desc.Description;
        bool fp8 = false;
        bool int8 = false;
        bool rdna2 = false;
        // Device ID 精确分类优先（核显/独显都覆盖），名字匹配仅作变体兜底。
        if (desc.VendorId == 0x10DE)
        {
            int8 = is_nvidia_int8_device(desc.DeviceId);
        }
        else if (desc.VendorId == 0x1002)
        {
            const Fsr4GpuClass cls = classify_amd_fsr4(desc.DeviceId);
            fp8 = (cls == Fsr4GpuClass::Fp8);
            int8 = (cls == Fsr4GpuClass::Int8);
            if (is_amd_rdna2_device(desc.DeviceId))
                rdna2 = true;
        }
        else if (desc.VendorId == 0x8086)
        {
            int8 = is_intel_arc_device(desc.DeviceId) ||
                   lower(name).find(L"arc") != std::wstring::npos;
        }

        // 名字兜底：Device ID 未命中时按系列前缀宽松匹配（型号变体/未收录 ID）。
        if (!fp8 && !int8)
        {
            const std::wstring normalized_name = lower(name);
            if (desc.VendorId == 0x10DE || normalized_name.find(L"nvidia") != std::wstring::npos ||
                normalized_name.find(L"geforce") != std::wstring::npos)
            {
                int8 = name_contains_series(name, L"RTX", { L"20", L"30", L"40", L"50" }) ||
                    name_contains_series(name, L"GTX", { L"16" });
            }
            else if (desc.VendorId == 0x1002 || normalized_name.find(L"amd") != std::wstring::npos ||
                normalized_name.find(L"radeon") != std::wstring::npos)
            {
                if (name_contains_series(name, L"RX", { L"9" }) || name_contains_series(name, L"PRO", { L"W9" }))
                    fp8 = true;
                else if (name_contains_series(name, L"RX", { L"7" }) || name_contains_series(name, L"PRO", { L"W7" }))
                    int8 = true;
                else if (name_contains_series(name, L"RX", { L"6" }))
                {
                    // RX 6000 系（Device ID 未收录时的型号兜底）：RDNA2 独显同样吃 FSR4 INT8
                    int8 = true;
                    rdna2 = true;
                }
            }
        }

        if (!fp8 && !int8 && !rdna2)
            continue;
        // rdna2 标志只用于 Ffx12AsyncUpscale 的同步判定；FSR4 能力已由上面的 int8 分支给出。
        if (rdna2)
            best.rdna2 = true;
        if (!best.supported || (fp8 && !best.prefer_fp8))
        {
            if (fp8 || int8)
            {
                best.supported = true;
                best.prefer_fp8 = fp8;
                best.gpu_name = name;
            }
            else if (best.gpu_name.empty())
                best.gpu_name = name;
        }
        if (best.prefer_fp8)
            break;
    }

    factory->Release();
    return best;
    }();
    return cached;
}

// DLSS Runtime 仅在 RTX 上自动补齐。GTX 16 可以运行 FSR4 INT8，
// 但不能以此推断它需要或支持 DLSS，因此不复用 FSR4 的策略判断。
bool has_nvidia_rtx_adapter()
{
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))) ||
        factory == nullptr)
    {
        return false;
    }

    bool has_rtx = false;
    for (UINT adapter_index = 0;; ++adapter_index)
    {
        IDXGIAdapter1 *adapter = nullptr;
        if (factory->EnumAdapters1(adapter_index, &adapter) != S_OK || adapter == nullptr)
            break;

        DXGI_ADAPTER_DESC1 desc {};
        const HRESULT desc_result = adapter->GetDesc1(&desc);
        adapter->Release();
        if (FAILED(desc_result) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ||
            desc.VendorId != 0x10DE)
        {
            continue;
        }

        // RTX 精确判定：Device ID 属 RTX 20/30/40/50（排除 GTX 16）。
        // 非 RTX 的 NVIDIA（GTX 16）不部署 DLSS Runtime。
        if (is_nvidia_rtx_device(desc.DeviceId))
        {
            has_rtx = true;
            break;
        }
        // 名字兜底（未收录 Device ID 的变体）。
        if (lower(desc.Description).find(L"rtx") != std::wstring::npos)
        {
            has_rtx = true;
            break;
        }
    }

    factory->Release();
    return has_rtx;
}

bool apply_optiscaler_managed_settings(
    const std::filesystem::path &ini_path,
    const std::filesystem::path &optiscaler_directory,
    const std::filesystem::path &optiscaler_component_directory)
{
    const std::filesystem::path policy_path = g_module_directory / L"FSR4Policy.ini";
    std::string fsr4_update = read_policy_value(policy_path, L"Fsr4Update", L"auto");
    std::string upscaler_index = read_policy_value(policy_path, L"UpscalerIndex", L"auto");
    std::string force_int8 = read_policy_value(policy_path, L"Fsr4ForceEnableInt8", L"auto");

    // 2026-11-08：插件**不再按显卡型号判定 FSR4 支持**（原来的 auto 解析已删除）。
    // 三键保持 auto，由 OptiScaler 自己问驱动决定；FSR4Policy.ini 里被显式写成
    // true / false / 数字 的（旧安装脚本命中或用户手改）仍然照旧尊重。
    if (fsr4_update == "auto" || upscaler_index == "auto" || force_int8 == "auto")
        write_log("fsr4_policy_delegated_to_optiscaler");

    // 与 FPS 安装脚本（Configure.ps1 Set-OptiScalerManagedSettings）保持同一收敛集：
    // FSR4 策略 + OptiDllPath + Log 三项 + 帧生成版型（芙芙场景固定非帧生成）。
    // Upscalers/Inputs/Plugins 等其余设置由 default_config 模板自足，不再由脚本覆写。
    const struct ManagedSetting
    {
        const char *section;
        const char *key;
        std::string value;
    } settings[] {
        { "FSR", "UpscalerIndex", upscaler_index },
        { "FSR", "Fsr4Update", fsr4_update },
        { "FSR", "Fsr4ForceEnableInt8", force_int8 },
        // FSR4 uses the verified non-linear input path on every GPU.
        // This setting is inert for DLSS/XeSS and other backends.
        { "FSR", "FsrNonLinearColorSpace", "true" },
        // ⚠️ 2026-09-20：必须是**超分组件实际所在目录**，不是 ini 所在目录。
        // 嵌套布局下组件在 `OptiScaler\` 子目录；若写根层，OptiScaler 会
        // 注入成功却找不到任何超分后端（"接管了却无法启用"），且退出时
        // DETACH 卡死 → 游戏进程残留。见 BootstrapConfig 该字段的说明。
        { "Libraries", "OptiDllPath", wide_to_utf8(optiscaler_component_directory.wstring()) },
        { "Log", "LogToFile", "true" },
        { "Log", "LogLevel", "2" },
        // LogFileName 保持 OptiScaler 默认（不覆写路径）
        { "FrameGen", "Enabled", "false" },
        { "FrameGen", "FGInput", "nofg" },
        { "FrameGen", "FGOutput", "nofg" },
    };

    for (const auto &setting : settings)
    {
        if (!set_ini_value_utf8(ini_path, setting.section, setting.key, setting.value))
            return false;
    }
    write_log("optiscaler_config_managed_settings_ready ini=" + wide_to_utf8(ini_path.wstring()) +
        " fsr4_update=" + fsr4_update + " upscaler_index=" + upscaler_index +
        " force_int8=" + force_int8);
    return true;
}

bool ensure_missing_component_configurations(const BootstrapConfig &config)
{
    const std::filesystem::path default_directory = g_module_directory / L"payload" / L"default_config";
    bool success = true;
    if (!config.bridge_path.empty())
    {
        const std::filesystem::path bridge_ini = config.bridge_path.parent_path() / L"Dx11FsrBridge.ini";
        // ⚠️ 2026-09-19（用户澄清设计意图）：配置**只在首次运行时写入**，
        // 之后仅由用户手动重置（`ResetConfigurations`）才改动。
        //
        // 原实现的不对称：Bridge 侧的 `Ffx12AsyncUpscale` **每次启动都写**，
        // 而 OptiScaler 侧只在首次写。这违背上述原则 ——
        // 每次启动覆盖会让"用户手动改过的值"在下次启动被静默改回，
        // 用户无法通过手改 ini 持久化自己的选择。
        // 现统一为首次运行才写（与 OptiScaler 侧一致）。
        //
        // 首次运行 = ini 尚不存在（由模板复制而来）。此时才应用托管设置。
        const bool bridge_ini_missing = !file_exists(bridge_ini);
        if (bridge_ini_missing)
        {
            if (!copy_file_replace(default_directory / L"Dx11FsrBridge.ini", bridge_ini))
            {
                write_log("config_initialize_failed component=bridge reason=template_copy");
                success = false;
            }
            else
            {
                // 托管设置：按 GPU 架构写 Ffx12AsyncUpscale / Ffx12ComputeQueue 默认值。RDNA2（RX 6000 系）
                // 在游戏 HDR 渲染下输出目标逐帧双缓冲交替，与异步交叠的单槽 pending
                // 错位（黑屏与正常画面交替）→ 默认同步且不开 COMPUTE 队列；其余显卡默认异步 + COMPUTE 队列。
                const DetectedFsr4Policy gpu = detect_fsr4_gpu_policy();
                const char *async_value = gpu.rdna2 ? "0" : "1";
                const bool async_ok =
                    set_ini_value_utf8(bridge_ini, "Dx11FsrBridge", "Ffx12AsyncUpscale", async_value);
                if (!async_ok)
                {
                    write_log("config_initialize_failed component=bridge reason=async_upscale_write");
                    success = false;
                }
                else
                {
                    write_log(std::string("bridge_async_upscale_managed gpu=") + wide_to_utf8(gpu.gpu_name) +
                        " rdna2=" + (gpu.rdna2 ? "1" : "0") + " value=" + async_value);
                }
                if (!set_ini_value_utf8(bridge_ini, "Dx11FsrBridge", "Ffx12ComputeQueue", async_value))
                {
                    write_log("config_initialize_failed component=bridge reason=compute_queue_write");
                    success = false;
                }
            }
        }
    }
    if (!config.optiscaler_path.empty())
    {
        const std::filesystem::path optiscaler_directory = config.optiscaler_path.parent_path();
        const std::filesystem::path optiscaler_ini = optiscaler_directory / L"OptiScaler.ini";
        // ⚠️ 2026-09-19（用户澄清设计意图）：配置**只在首次运行时写入**，
        // 之后仅由用户手动重置（`ResetConfigurations`）才改动。
        //
        // 本处曾改为"托管项每次都写"，但那是**误判**：
        // 曾把"已有安装永不收敛"当作缺陷，而按设计意图，配置一旦写入
        // 即归**用户所有** —— 每次启动覆盖会让用户手改的值被静默改回。
        // 现回退为首次运行才写。
        //
        // 首次运行 = ini 尚不存在：复制模板 + 应用托管设置（GPU 相关策略）。
        // 之后启动**完全不碰**该文件；需要重新收敛时用 `ResetConfigurations=1`
        // 触发 `reset_all_configurations()`（它会重新应用托管设置）。
        if (!file_exists(optiscaler_ini))
        {
            if (!copy_file_replace(default_directory / L"OptiScaler.ini", optiscaler_ini))
            {
                write_log("config_initialize_failed component=optiscaler reason=template_copy");
                success = false;
            }
            else if (!apply_optiscaler_managed_settings(
                         optiscaler_ini, optiscaler_directory, config.optiscaler_component_directory))
            {
                write_log("config_initialize_failed component=optiscaler reason=managed_settings");
                success = false;
            }
        }
        const std::filesystem::path nvidia_directory =
            g_module_directory / L"payload" / L"NVIDIA" / L"DLSS";
        // nvngx_dlss.dll 是"库"而非 OptiScaler 自身配置：OptiScaler 按
        // `OptiDllPath`（组件目录）解析 `NvngxDlssPath = auto`，故必须放进
        // **组件目录**（嵌套布局下是子目录），放根层会导致 N 卡找不到 DLSS。
        const std::filesystem::path dlss_destination =
            config.optiscaler_component_directory / L"nvngx_dlss.dll";
        // 先做文件级短路，命中缺失且包内含组件时才枚举 GPU（避免每次启动 DXGI 枚举）。
        if (!file_exists(dlss_destination) &&
            file_exists(nvidia_directory / L"nvngx_dlss.dll") &&
            has_nvidia_rtx_adapter())
        {
            copy_file_replace(nvidia_directory / L"nvngx_dlss.dll", dlss_destination);
            if (file_exists(nvidia_directory / L"nvngx_dlss.license.txt"))
                copy_file_replace(
                    nvidia_directory / L"nvngx_dlss.license.txt",
                    config.optiscaler_component_directory / L"nvngx_dlss.license.txt");
        }
    }
    if (!config.texture_loader_path.empty())
    {
        const std::filesystem::path texture_loader_ini =
            config.texture_loader_path.parent_path() / L"TextureLoader.ini";
        if (!file_exists(texture_loader_ini) &&
            !copy_file_replace(default_directory / L"TextureLoader.ini", texture_loader_ini))
        {
            write_log("config_initialize_failed component=texture_loader");
            success = false;
        }
        // 用户自定义 Mod 加载路径写入 mods_dir（留空 = DLL 同目录 Mods）
        if (!config.texture_loader_mod_path.empty() &&
            !set_ini_value_utf8(
                texture_loader_ini, "General", "mods_dir",
                wide_to_utf8(config.texture_loader_mod_path)))
        {
            write_log("config_initialize_failed component=texture_loader reason=mods_dir_write");
            success = false;
        }
    }
    return success;
}

bool reset_all_configurations(const BootstrapConfig &config)
{
    const std::filesystem::path default_directory = g_module_directory / L"payload" / L"default_config";
    const std::filesystem::path game_directory = module_path(nullptr).parent_path();
    bool success = true;

    const auto reset_file = [&success](
        const std::filesystem::path &source,
        const std::filesystem::path &destination,
        const char *label) {
        if (!copy_file_replace(source, destination))
        {
            write_log(std::string("config_reset_failed component=") + label +
                " source=" + wide_to_utf8(source.wstring()) +
                " destination=" + wide_to_utf8(destination.wstring()));
            success = false;
            return;
        }
        write_log(std::string("config_reset_file component=") + label +
            " destination=" + wide_to_utf8(destination.wstring()));
    };

    if (!config.bridge_path.empty())
    {
        const std::filesystem::path bridge_ini = config.bridge_path.parent_path() / L"Dx11FsrBridge.ini";
        reset_file(default_directory / L"Dx11FsrBridge.ini", bridge_ini, "bridge");
        // 重置后重新应用托管设置（模板值是通用默认，需按显卡收敛）
        const DetectedFsr4Policy gpu = detect_fsr4_gpu_policy();
        const char *async_value = gpu.rdna2 ? "0" : "1";
        if (file_exists(bridge_ini) &&
            !set_ini_value_utf8(bridge_ini, "Dx11FsrBridge", "Ffx12AsyncUpscale", async_value))
        {
            write_log("config_reset_failed component=bridge reason=async_upscale_write");
            success = false;
        }
        else if (file_exists(bridge_ini) &&
                 !set_ini_value_utf8(bridge_ini, "Dx11FsrBridge", "Ffx12ComputeQueue", async_value))
        {
            write_log("config_reset_failed component=bridge reason=compute_queue_write");
            success = false;
        }
    }

    if (!config.optiscaler_path.empty())
    {
        const std::filesystem::path optiscaler_directory = config.optiscaler_path.parent_path();
        const std::filesystem::path optiscaler_ini = optiscaler_directory / L"OptiScaler.ini";
        reset_file(default_directory / L"OptiScaler.ini", optiscaler_ini, "optiscaler");
        if (file_exists(optiscaler_ini) && !apply_optiscaler_managed_settings(
                optiscaler_ini, optiscaler_directory, config.optiscaler_component_directory))
        {
            write_log("config_reset_failed component=optiscaler reason=managed_settings");
            success = false;
        }

        const std::filesystem::path fakenvapi_default = optiscaler_directory / L"fakenvapi.default.ini";
        if (file_exists(fakenvapi_default))
            reset_file(fakenvapi_default, optiscaler_directory / L"fakenvapi.ini", "fakenvapi");

        const std::filesystem::path nvidia_directory =
            g_module_directory / L"payload" / L"NVIDIA" / L"DLSS";
        const std::filesystem::path dlss_dll = nvidia_directory / L"nvngx_dlss.dll";
        const std::filesystem::path dlss_license = nvidia_directory / L"nvngx_dlss.license.txt";
        if (!has_nvidia_rtx_adapter())
        {
            write_log("config_reset_nvidia_skipped reason=rtx_not_detected");
        }
        else
        {
            if (file_exists(dlss_dll))
                reset_file(dlss_dll, optiscaler_directory / L"nvngx_dlss.dll", "nvidia_dlss");
            else
                write_log("config_reset_nvidia_skipped reason=nvngx_dlss_missing");
            if (file_exists(dlss_license))
                reset_file(dlss_license, optiscaler_directory / L"nvngx_dlss.license.txt", "nvidia_dlss_license");
        }
    }

    reset_file(default_directory / L"ReShade.ini", game_directory / L"ReShade.ini", "reshade");
    reset_file(default_directory / L"ReShadePreset.ini", game_directory / L"ReShadePreset.ini", "reshade_preset");
    if (!config.reshade_path.empty() && !prepare_reshade_game_configuration(config))
        success = false;

    if (!config.texture_loader_path.empty())
    {
        const std::filesystem::path texture_loader_ini =
            config.texture_loader_path.parent_path() / L"TextureLoader.ini";
        reset_file(default_directory / L"TextureLoader.ini", texture_loader_ini, "texture_loader");
        // 重置后仍应用用户自定义 Mod 路径
        if (!config.texture_loader_mod_path.empty() &&
            !set_ini_value_utf8(
                texture_loader_ini, "General", "mods_dir",
                wide_to_utf8(config.texture_loader_mod_path)))
        {
            write_log("config_reset_failed component=texture_loader reason=mods_dir_write");
            success = false;
        }
    }

    if (!set_ini_value_utf8(
            g_module_directory / L"config.ini", "ResetConfigurations", "Value", "0"))
    {
        write_log("config_reset_failed component=plugin reason=clear_request");
        success = false;
    }

    write_log(std::string("config_reset_complete success=") + (success ? "1" : "0"));
    return success;
}

// 读取 UTF-8 文本文件为宽字符串（2026-09-19：消除 read_paths_file 与
// read_fufu_settings 约 30 行的完全重复）。
//
// 两者此前各自抄了一份：CreateFileW → GetFileSizeEx（含 1MB 上限）→ ReadFile →
// 剥 UTF-8 BOM → utf8_to_wide。**只有解析逻辑不同**（一个读 `key=value`，
// 另一个读 `[section]` 下的 `value=`）。现共用本函数，解析各留各的。
//
// 返回 false 表示"文件不可读/过大/读失败"—— 调用方返回空表即可（与旧行为一致：
// 旧实现在这些分支都是 `return values;`）。
bool read_utf8_text_file(const std::filesystem::path &path, std::wstring &out_text)
{
    out_text.clear();
    HANDLE file = CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;

    LARGE_INTEGER size {};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > 1024 * 1024)
    {
        CloseHandle(file);
        return false;
    }
    std::string bytes(static_cast<std::size_t>(size.QuadPart), '\0');
    DWORD read = 0;
    const BOOL read_ok = ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr);
    CloseHandle(file);
    if (!read_ok)
        return false;
    bytes.resize(read);
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
        static_cast<unsigned char>(bytes[1]) == 0xBB && static_cast<unsigned char>(bytes[2]) == 0xBF)
    {
        bytes.erase(0, 3);
    }
    out_text = utf8_to_wide(bytes);
    return true;
}

std::unordered_map<std::wstring, std::wstring> read_paths_file(const std::filesystem::path &path)
{
    std::unordered_map<std::wstring, std::wstring> values;
    std::wstring text;
    if (!read_utf8_text_file(path, text))
        return values;

    std::size_t position = 0;
    while (position <= text.size())
    {
        const std::size_t end = text.find(L'\n', position);
        std::wstring line = trim(text.substr(position, end == std::wstring::npos ? end : end - position));
        if (!line.empty() && line.front() != L'#' && line.front() != L';')
        {
            const std::size_t separator = line.find(L'=');
            if (separator != std::wstring::npos)
            {
                std::wstring key = lower(trim(line.substr(0, separator)));
                std::wstring value = trim(line.substr(separator + 1));
                if (!key.empty())
                    values[key] = value;
            }
        }
        if (end == std::wstring::npos)
            break;
        position = end + 1;
    }
    return values;
}

std::unordered_map<std::wstring, std::wstring> read_fufu_settings(const std::filesystem::path &path)
{
    std::unordered_map<std::wstring, std::wstring> values;
    std::wstring text;
    // 读取部分与 read_paths_file 共用（见 read_utf8_text_file 的说明）
    if (!read_utf8_text_file(path, text))
        return values;

    std::wstring section;
    std::size_t position = 0;
    while (position <= text.size())
    {
        const std::size_t end = text.find(L'\n', position);
        std::wstring line = trim(text.substr(position, end == std::wstring::npos ? end : end - position));
        if (!line.empty() && line.front() != L'#' && line.front() != L';')
        {
            if (line.size() >= 2 && line.front() == L'[' && line.back() == L']')
            {
                section = lower(trim(line.substr(1, line.size() - 2)));
            }
            else if (!section.empty() && section != L"general")
            {
                const std::size_t separator = line.find(L'=');
                if (separator != std::wstring::npos)
                {
                    const std::wstring key = lower(trim(line.substr(0, separator)));
                    if (key == L"value")
                        values[section] = trim(line.substr(separator + 1));
                }
            }
        }
        if (end == std::wstring::npos)
            break;
        position = end + 1;
    }
    return values;
}

DWORD parse_dword(const std::wstring &value, const DWORD fallback, const DWORD minimum, const DWORD maximum)
{
    wchar_t *end = nullptr;
    const unsigned long parsed = std::wcstoul(value.c_str(), &end, 10);
    if (end == value.c_str() || *end != L'\0' || parsed < minimum || parsed > maximum)
        return fallback;
    return static_cast<DWORD>(parsed);
}

bool parse_bool(const std::wstring &value, const bool fallback)
{
    const std::wstring normalized = lower(trim(value));
    if (normalized == L"true" || normalized == L"1" || normalized == L"yes")
        return true;
    if (normalized == L"false" || normalized == L"0" || normalized == L"no")
        return false;
    return fallback;
}

std::filesystem::path first_existing(const std::vector<std::filesystem::path> &candidates)
{
    for (const auto &candidate : candidates)
    {
        const auto absolute = absolute_from(g_module_directory, candidate);
        if (file_exists(absolute))
            return absolute;
    }
    return {};
}

BootstrapConfig load_config()
{
    BootstrapConfig config;
    const std::filesystem::path config_path = g_module_directory / L"FufuBridgeBootstrap.paths";
    const auto values = read_paths_file(config_path);
    const auto find = [&values](const wchar_t *key) -> const std::wstring * {
        const auto iterator = values.find(lower(key));
        return iterator == values.end() ? nullptr : &iterator->second;
    };

    if (const auto *value = find(L"BridgePath"))
        config.bridge_path = absolute_from(g_module_directory, *value);
    if (const auto *value = find(L"OptiScalerPath"))
        config.optiscaler_path = absolute_from(g_module_directory, *value);
    if (const auto *value = find(L"TriggerModule"))
        config.trigger_module = *value;
    if (const auto *value = find(L"TimeoutMs"))
        config.timeout_ms = parse_dword(*value, config.timeout_ms, 1000, 120000);
    if (const auto *value = find(L"PollIntervalMs"))
        config.poll_interval_ms = parse_dword(*value, config.poll_interval_ms, 1, 1000);
    if (const auto *value = find(L"RejectGameDirectoryProxies"))
        config.reject_game_directory_proxies = parse_bool(*value, true);

    const auto fufu_values = read_fufu_settings(g_module_directory / L"config.ini");
    const auto find_fufu = [&fufu_values](const wchar_t *section) -> const std::wstring * {
        const auto iterator = fufu_values.find(lower(section));
        return iterator == fufu_values.end() ? nullptr : &iterator->second;
    };
    if (const auto *value = find_fufu(L"EnableBridge"))
        config.enable_bridge = parse_bool(*value, config.enable_bridge);
    if (const auto *value = find_fufu(L"EnableOptiScaler"))
        config.enable_optiscaler = parse_bool(*value, config.enable_optiscaler);
    if (const auto *value = find_fufu(L"EnableReShade"))
    {
        config.enable_reshade = parse_bool(*value, config.enable_reshade);
    }
    else
    {
        // 键缺失时的默认值：与 Lua 安装器的 GPU 策略一致
        //（`EnableReShade = is_nvidia and "0" or "1"`）。
        // 原实现恒为 true，导致 N 卡用户在 config.ini 缺失/损坏时**开启本应关闭的
        // ReShade**，与安装器策略相反（2026-09-19）。
        config.enable_reshade = !has_nvidia_adapter();
        write_log("config_reshade_default_missing_key reshade=" +
                  std::string(config.enable_reshade ? "1" : "0") +
                  " reason=nvidia_policy");
    }
    if (const auto *value = find_fufu(L"EnableTextureLoader"))
        config.enable_texture_loader = parse_bool(*value, config.enable_texture_loader);
    if (const auto *value = find_fufu(L"ResetConfigurations"))
        config.reset_configurations = parse_bool(*value, config.reset_configurations);
    if (const auto *value = find_fufu(L"BridgePath"); value != nullptr && !trim(*value).empty())
        config.bridge_path = absolute_from(g_module_directory, trim(*value));
    if (const auto *value = find_fufu(L"OptiScalerPath"); value != nullptr && !trim(*value).empty())
        config.optiscaler_path = absolute_from(g_module_directory, trim(*value));
    if (const auto *value = find_fufu(L"ReShadePath"); value != nullptr && !trim(*value).empty())
        config.reshade_path = absolute_from(g_module_directory, trim(*value));
    if (const auto *value = find_fufu(L"TextureLoaderPath"); value != nullptr && !trim(*value).empty())
        config.texture_loader_path = absolute_from(g_module_directory, trim(*value));
    if (const auto *value = find_fufu(L"TextureLoaderModPath"); value != nullptr)
        config.texture_loader_mod_path = trim(*value);
    if (const auto *value = find_fufu(L"TriggerModule"))
        config.trigger_module = trim(*value);
    if (const auto *value = find_fufu(L"TimeoutMs"))
        config.timeout_ms = parse_dword(*value, config.timeout_ms, 1000, 120000);
    if (const auto *value = find_fufu(L"RejectGameDirectoryProxies"))
        config.reject_game_directory_proxies = parse_bool(*value, config.reject_game_directory_proxies);

    if (config.bridge_path.empty())
    {
        // ⚠️ 2026-09-23：`..\..\FSRGraphicsPayload\...` 是**旧 Lite 包**的布局
        // （由 `87c1ee5` 引入，存在于 1.2.0~2.2.0 五个发布版）⇒ **不能删**，
        // 否则那些用户会失去可用的组件定位。
        //
        // 但它**必须排在最后**：若用户机器上残留一个**过期的** `FSRGraphicsPayload\`
        // （旧版组件仍在），排在首位会**遮蔽**当前正确路径，导致加载到旧 DLL。
        // 排在末位则：只有当前布局全都找不到时才回退到旧布局 —— 两边都安全。
        config.bridge_path = first_existing({
            L"Dx11FsrBridge.dll",
            L"Bridge\\Dx11FsrBridge.dll",
            L"..\\Bridge\\Dx11FsrBridge.dll",
            L"payload\\Bridge\\Dx11FsrBridge.dll",
            L"..\\payload\\Bridge\\Dx11FsrBridge.dll",
            L"..\\..\\FSRGraphicsPayload\\Bridge\\Dx11FsrBridge.dll", // 旧 Lite 包布局（末位回退）
        });
    }
    if (config.optiscaler_path.empty())
    {
        config.optiscaler_path = first_existing({
            L"OptiScaler.dll",
            L"OptiScaler\\OptiScaler.dll",
            L"OptiScaler\\OptiScaler\\OptiScaler.dll",
            L"..\\OptiScaler\\OptiScaler.dll",
            L"..\\OptiScaler\\OptiScaler\\OptiScaler.dll",
            L"payload\\OptiScaler\\OptiScaler.dll",
            L"payload\\OptiScaler\\OptiScaler\\OptiScaler.dll",
            L"..\\payload\\OptiScaler\\OptiScaler.dll",
            L"..\\payload\\OptiScaler\\OptiScaler\\OptiScaler.dll",
            L"..\\..\\FSRGraphicsPayload\\OptiScaler\\OptiScaler.dll", // 旧 Lite 包布局（末位回退）
        });
    }
    // OptiScaler 超分组件目录（2026-09-20）
    //
    // 上游 OptiScaler 有**且仅有两种**发行布局，两者都必须支持：
    //   平铺：payload\OptiScaler\{OptiScaler.dll, amd_fidelityfx_upscaler_dx12.dll, ...}
    //   嵌套：payload\OptiScaler\{OptiScaler.dll, OptiScaler.ini}
    //         payload\OptiScaler\OptiScaler\{amd_fidelityfx_upscaler_dx12.dll, ...}
    //
    // `[Libraries] OptiDllPath` 是 OptiScaler 查找超分组件的**唯一依据**。
    // 主 DLL 与 ini 恒在根层（OptiScaler 从自身所在目录读 ini），但组件目录随
    // 布局变化。若把嵌套布局当平铺（写根层），OptiScaler 会**注入成功却找不到
    // 任何超分后端** —— 实机表现："接管了超分但无法启用"，且退出时其
    // DETACH 卡死导致**游戏进程残留**（窗口已关、进程可见）。
    //
    // 判定标志物：amd_fidelityfx_upscaler_dx12.dll（FSR 超分主组件，两种布局下
    // 都必须存在），与安装脚本 Configure.ps1 / Installer.ps1 的判定保持一致。
    if (!config.optiscaler_path.empty())
    {
        const std::filesystem::path opti_root = config.optiscaler_path.parent_path();
        const std::filesystem::path nested = opti_root / L"OptiScaler";
        if (file_exists(opti_root / L"amd_fidelityfx_upscaler_dx12.dll"))
            config.optiscaler_component_directory = opti_root;       // 平铺
        else if (file_exists(nested / L"amd_fidelityfx_upscaler_dx12.dll"))
            config.optiscaler_component_directory = nested;          // 嵌套
        else
            config.optiscaler_component_directory = opti_root;       // 未装/缺失：按平铺，后续报错
    }
    if (config.reshade_path.empty())
    {
        config.reshade_path = first_existing({
            L"ReShade64.dll",
            L"ReShade\\ReShade64.dll",
            L"..\\ReShade\\ReShade64.dll",
            L"payload\\ReShade\\ReShade64.dll",
            L"..\\payload\\ReShade\\ReShade64.dll",
            L"..\\..\\FSRGraphicsPayload\\ReShade\\ReShade64.dll", // 旧 Lite 包布局（末位回退）
        });
    }
    if (config.texture_loader_path.empty())
    {
        config.texture_loader_path = first_existing({
            L"TextureLoader.dll",
            L"TextureLoader\\TextureLoader.dll",
            L"..\\TextureLoader\\TextureLoader.dll",
            L"payload\\TextureLoader\\TextureLoader.dll",
            L"..\\payload\\TextureLoader\\TextureLoader.dll",
            L"..\\..\\FSRGraphicsPayload\\TextureLoader\\TextureLoader.dll", // 旧 Lite 包布局（末位回退）
        });
    }
    // TextureLoader 自 2026-09-27 起不再在 NVIDIA 机器上强制停用（解除封锁）：
    // N 卡上该组件只是"不推荐"——极大概率出现替换的贴图纹理 Mod 加载丢失，而不是完全
    // 不可用；是否加载完全由 config.ini 的 EnableTextureLoader 决定（缺键 = 关闭），
    // 即【只有用户显式启用时才会加载 DLL】。
    // 说明见 TextureLoader/README.md 与根 README 的 GPU 支持矩阵。
    return config;
}

bool is_target_process()
{
    const std::wstring filename = lower(module_path(nullptr).filename().wstring());
    return filename == L"yuanshen.exe" || filename == L"genshinimpact.exe";
}

bool wait_for_loader_trigger(const BootstrapConfig &config)
{
    const ULONGLONG start = GetTickCount64();
    while (GetTickCount64() - start < config.timeout_ms)
    {
        if (GetModuleHandleW(L"kernelbase.dll") != nullptr &&
            !config.trigger_module.empty() && GetModuleHandleW(config.trigger_module.c_str()) != nullptr)
        {
            write_log("process_loader_ready trigger=" + wide_to_utf8(config.trigger_module));
            return true;
        }
        Sleep(config.poll_interval_ms);
    }
    write_log("process_loader_timeout trigger=" + wide_to_utf8(config.trigger_module) +
        " timeout_ms=" + std::to_string(config.timeout_ms));
    return false;
}

bool has_game_directory_proxy()
{
    const std::filesystem::path executable_directory = module_path(nullptr).parent_path();
    const std::array<std::wstring, 3> proxy_names { L"dbghelp.dll", L"dxgi.dll", L"d3d11.dll" };
    for (const auto &name : proxy_names)
    {
        const std::filesystem::path proxy_path = executable_directory / name;
        if (file_exists(proxy_path))
        {
            write_log("proxy_file_collision path=" + wide_to_utf8(proxy_path.wstring()));
            return true;
        }
    }

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
    if (snapshot == INVALID_HANDLE_VALUE)
        return false;

    MODULEENTRY32W entry {};
    entry.dwSize = sizeof(entry);
    bool found = false;
    if (Module32FirstW(snapshot, &entry))
    {
        do
        {
            const std::wstring name = lower(entry.szModule);
            if (std::find(proxy_names.begin(), proxy_names.end(), name) == proxy_names.end())
                continue;
            const std::filesystem::path path(entry.szExePath);
            if (lower(path.parent_path().wstring()) == lower(executable_directory.wstring()))
            {
                write_log("proxy_collision module=" + wide_to_utf8(path.wstring()));
                found = true;
                break;
            }
        } while (Module32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return found;
}

HMODULE load_module(const char *label, const std::filesystem::path &path)
{
    write_log(std::string(label) + "_load_begin path=" + wide_to_utf8(path.wstring()));
    SetLastError(ERROR_SUCCESS);
    HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (module == nullptr)
    {
        write_log(std::string(label) + "_load_failed win32=" + std::to_string(GetLastError()));
        return nullptr;
    }
    write_log(std::string(label) + "_load_success module=0x" + [&]() {
        char address[32] {};
        _snprintf_s(address, _TRUNCATE, "%llX", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(module)));
        return std::string(address);
    }());
    return module;
}

DWORD WINAPI bootstrap_thread(void *)
{
    const auto self_path = module_path(g_module);
    g_module_directory = self_path.parent_path();
    g_log_path = g_module_directory / L"FSR-Bridge-Plugin.log";
    reset_log();
    // 版本从自身 `.rc` 资源读取（2026-09-19）：原硬编码 `2.0.0`，
    // 而 rc/config.ini/Lua 均为 `2.2.0` —— 日志版本与实际不符。
    // 现 `.rc` 是唯一事实源；查询失败时写 "unknown" 而不是伪造一个版本号。
    {
        std::string version = module_version_string(g_module);
        if (version.empty())
            version = "unknown";
        write_log("plugin_loaded version=" + version + " path=" + wide_to_utf8(self_path.wstring()));
    }

    if (!is_target_process())
    {
        write_log("unsupported_process path=" + wide_to_utf8(module_path(nullptr).wstring()));
        return 1;
    }

    const BootstrapConfig config = load_config();
    if (config.reset_configurations)
        reset_all_configurations(config);
    else
        ensure_missing_component_configurations(config);
    write_log(std::string("settings bridge=") + (config.enable_bridge ? "1" : "0") +
        " optiscaler=" + (config.enable_optiscaler ? "1" : "0") +
        " reshade=" + (config.enable_reshade ? "1" : "0") +
        " texture_loader=" + (config.enable_texture_loader ? "1" : "0"));
    if (config.enable_optiscaler && !config.enable_bridge)
    {
        write_log("plugin_stopped reason=optiscaler_requires_bridge");
        return 2;
    }
    if (config.enable_bridge)
        write_log("bridge_path=" + wide_to_utf8(config.bridge_path.wstring()));
    if (config.enable_optiscaler)
        write_log("optiscaler_path=" + wide_to_utf8(config.optiscaler_path.wstring()));
    if (config.enable_reshade)
        write_log("reshade_path=" + wide_to_utf8(config.reshade_path.wstring()));
    if (config.enable_texture_loader)
        write_log("texture_loader_path=" + wide_to_utf8(config.texture_loader_path.wstring()) +
            " mod_path=" + wide_to_utf8(config.texture_loader_mod_path));
    if (config.enable_bridge && (config.bridge_path.empty() || !file_exists(config.bridge_path)))
    {
        write_log("bridge_path_invalid");
        return 3;
    }
    if (config.enable_optiscaler && (config.optiscaler_path.empty() || !file_exists(config.optiscaler_path)))
    {
        write_log("optiscaler_path_invalid");
        return 4;
    }
    if (config.enable_reshade && (config.reshade_path.empty() || !file_exists(config.reshade_path)))
    {
        write_log("reshade_path_invalid");
        return 5;
    }
    if (config.enable_texture_loader &&
        (config.texture_loader_path.empty() || !file_exists(config.texture_loader_path)))
    {
        write_log("texture_loader_path_invalid");
        return 17;
    }
    if (!config.enable_bridge && !config.enable_optiscaler && !config.enable_reshade &&
        !config.enable_texture_loader)
    {
        write_log("plugin_success no_components_enabled");
        return 0;
    }
    if (!wait_for_loader_trigger(config))
        return 6;
    if (config.reject_game_directory_proxies && has_game_directory_proxy())
    {
        write_log("plugin_stopped reason=game_directory_proxy_loaded");
        return 7;
    }

    // ReShade must install its graphics hooks before the Bridge/OptiScaler
    // chain.  In particular, loading it afterwards can make NVIDIA + FSR4
    // fail to negotiate the expected D3D interception path.
    if (config.enable_reshade)
    {
        if (GetModuleHandleW(L"ReShade64.dll") != nullptr)
        {
            write_log("plugin_stopped reason=reshade_already_loaded");
            return 14;
        }
        if (!prepare_reshade_game_configuration(config))
            return 15;
        HMODULE reshade = load_module("reshade", config.reshade_path);
        if (reshade == nullptr)
            return 16;
    }

    HMODULE bridge = nullptr;
    if (config.enable_bridge)
    {
        if (GetModuleHandleW(L"Dx11FsrBridge.dll") != nullptr)
        {
            write_log("plugin_stopped reason=bridge_already_loaded");
            return 8;
        }
        bridge = load_module("bridge", config.bridge_path);
        if (bridge == nullptr)
            return 9;
    }

    if (config.enable_optiscaler)
    {
        if (GetModuleHandleW(L"OptiScaler.dll") != nullptr)
        {
            write_log("plugin_stopped reason=optiscaler_already_loaded");
            return 11;
        }
        HMODULE optiscaler = load_module("optiscaler", config.optiscaler_path);
        if (optiscaler == nullptr)
            return 12;
    }

    // TextureLoader（纹理/Mod 加载器）：独立 hook CreateTexture2D，无加载顺序依赖，
    // 置于渲染链之后。Mod 路径已在 ensure/reset 阶段写入其 ini（mods_dir）。
    if (config.enable_texture_loader)
    {
        if (GetModuleHandleW(L"TextureLoader.dll") != nullptr)
        {
            write_log("plugin_stopped reason=texture_loader_already_loaded");
            return 18;
        }
        HMODULE texture_loader = load_module("texture_loader", config.texture_loader_path);
        if (texture_loader == nullptr)
            return 19;
    }

    write_log(std::string("plugin_success bridge=") + (config.enable_bridge ? "1" : "0") +
        " optiscaler=" + (config.enable_optiscaler ? "1" : "0") +
        " reshade=" + (config.enable_reshade ? "1" : "0") +
        " texture_loader=" + (config.enable_texture_loader ? "1" : "0") +
        " order=reshade,bridge,optiscaler,texture_loader");
    return 0;
}
} // namespace

BOOL WINAPI DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_module = module;
        DisableThreadLibraryCalls(module);
        HANDLE thread = CreateThread(nullptr, 0, bootstrap_thread, nullptr, 0, nullptr);
        if (thread != nullptr)
            CloseHandle(thread);
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
        // 关闭日志文件句柄（2026-09-19）。
        //
        // ⚠️ 必须用**无锁**版本：`DllMain` 在 DETACH 时持有 loader lock，
        // 而前一版这里调用的是取 mutex 的 `close_log_handle()` ——
        // 若 worker 线程此刻正持该 mutex 写日志，两边互等 → **DETACH 永不返回
        // → 进程退不掉（实机回归：进程残留）**。
        // `close_log_handle_no_lock()` 只做原子交换 + `CloseHandle`，
        // 两者都不需要 loader lock。
        close_log_handle_no_lock();
    }
    return TRUE;
}
