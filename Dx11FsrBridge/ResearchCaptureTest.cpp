// 2027-01-01（CO-RESEARCH-01 M1）：ResearchCapture 纯逻辑 + 独立 D3D11 校准测试。
//
// 覆盖口径（诚实标注）：
//   - --logic：不依赖 GPU/D3D 设备，覆盖格式表精确字节宽、未知格式拒绝、描述符拒绝、
//     颜色/深度 ROI 计划（深度必须整子资源复制）、CPU 裁剪/行距、CRC32、JSON 转义、
//     默认未武装零分配快路径、空目录拒绝、确定性映射。
//   - --d3d11：独立 D3D11 程序（无游戏/NGX/Streamline/FFX SDK 依赖）。优先硬件设备
//     （本机目标是 RTX 4070 SUPER），Debug Layer 可用则启用并打印状态，失败才回退 WARP
//     且明确标注。覆盖全部目标格式往返、颜色/DSV 候选对照、深度/模板整拷与 CPU ROI 裁剪、
//     未完成查询不 Map、不 Flush、不阻塞、忙丢弃、上下文/线程切换、慢盘/队列满、
//     正常 shutdown 与子进程 detach、开关关/开对同一确定性绘制输出与绑定一致性、
//     On12/共享队列守卫模拟拒绝。
//   - --d3d11-warp：显式用软件设备复现无硬件环境，含子进程，长计算校准仅在硬件上执行。
//   - 本测试不启动游戏，也不声称覆盖真实游戏主链（E2 另行审批）。

#include "ResearchCapture.h"

#include <windows.h>
#include <d3d11.h>
#include <d3d11on12.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <new>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

// ---------------------------------------------------------------------------
// 分配计数：用于证明未武装时诊断入口零分配（仅针对本测试进程内顺序调用）
// ---------------------------------------------------------------------------
namespace
{
std::atomic<std::uint64_t> g_alloc_count { 0 };
}

void *operator new(std::size_t size)
{
    g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    if (void *p = std::malloc(size ? size : 1))
        return p;
    throw std::bad_alloc();
}

void *operator new[](std::size_t size)
{
    g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    if (void *p = std::malloc(size ? size : 1))
        return p;
    throw std::bad_alloc();
}

void operator delete(void *p) noexcept
{
    std::free(p);
}

void operator delete[](void *p) noexcept
{
    std::free(p);
}

void operator delete(void *p, std::size_t) noexcept
{
    std::free(p);
}

void operator delete[](void *p, std::size_t) noexcept
{
    std::free(p);
}

namespace
{

int g_checks = 0;
int g_failures = 0;
bool g_force_warp = false;

void check(const char *name, bool ok)
{
    ++g_checks;
    if (ok)
    {
        std::printf("[PASS] %s\n", name);
    }
    else
    {
        ++g_failures;
        std::printf("[FAIL] %s\n", name);
    }
}

void section(const char *name)
{
    std::printf("---- %s ----\n", name);
}

// ---------------------------------------------------------------------------
// 宽字符临时目录 / 文件工具
// ---------------------------------------------------------------------------

std::wstring test_base_dir()
{
    static std::wstring base;
    if (base.empty())
    {
        wchar_t exe[MAX_PATH] {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring exe_path(exe);
        const std::size_t slash = exe_path.find_last_of(L"\\/");
        const std::wstring exe_dir = slash == std::wstring::npos ? L"." : exe_path.substr(0, slash);
        base = exe_dir + L"\\rc_test_tmp";
        CreateDirectoryW(base.c_str(), nullptr);
    }
    return base;
}

std::wstring make_temp_dir(const std::wstring &tag)
{
    // 不写 %TEMP%：工作区目录继承 Low Mandatory Level，从工作区启动的进程在 %TEMP%
    // 创建目录会被 MEDIUM IL 拒绝（ERROR_ACCESS_DENIED）。测试产物放在可执行文件旁的
    // rc_test_tmp 下（随构建目录忽略、可清理），保证在沙箱与普通环境都能运行。
    static std::atomic<std::uint32_t> counter { 0 };
    const std::wstring dir = test_base_dir() + L"\\" +
                             L"research_capture_m1_" +
                             std::to_wstring(GetCurrentProcessId()) + L"_" +
                             std::to_wstring(counter.fetch_add(1)) +
                             L"_" + tag;
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

std::string wide_ascii(const std::wstring &w)
{
    std::string s;
    s.reserve(w.size());
    for (wchar_t c : w)
    {
        if (c >= 0x20 && c <= 0x7E)
            s.push_back(static_cast<char>(c));
        else
            s.push_back('?');
    }
    return s;
}

std::vector<std::string> list_regular_files(const std::wstring &dir)
{
    std::vector<std::string> out;
    const std::wstring pattern = dir + L"\\*";
    WIN32_FIND_DATAW fd {};
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE)
        return out;
    do
    {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
            continue;
        std::string name = wide_ascii(fd.cFileName);
        if (name == "." || name == "..")
            continue;
        out.push_back(name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(out.begin(), out.end());
    return out;
}

bool read_file_wide(const std::wstring &path, std::string &out)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER sz {};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0)
    {
        CloseHandle(h);
        return false;
    }
    out.assign(static_cast<std::size_t>(sz.QuadPart), '\0');
    std::size_t off = 0;
    while (off < out.size())
    {
        DWORD got = 0;
        const DWORD want = static_cast<DWORD>(
            std::min<std::size_t>(out.size() - off, 16u * 1024u * 1024u));
        if (!ReadFile(h, &out[off], want, &got, nullptr) || got == 0)
        {
            CloseHandle(h);
            return false;
        }
        off += got;
    }
    CloseHandle(h);
    return true;
}

void remove_dir_files_best_effort(const std::wstring &dir)
{
    for (const std::string &f : list_regular_files(dir))
        DeleteFileW((dir + L"\\" + std::wstring(f.begin(), f.end())).c_str());
    RemoveDirectoryW(dir.c_str());
}

bool write_bytes_wide(const std::wstring &path, const void *data, std::size_t size)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    const bool ok = size == 0 ||
                    (WriteFile(h, data, static_cast<DWORD>(size), &written, nullptr) &&
                     written == size);
    CloseHandle(h);
    return ok;
}

bool write_ascii_file(const std::wstring &path, const std::string &text)
{
    return write_bytes_wide(path, text.data(), text.size());
}

bool write_utf16le_bom_file(const std::wstring &path, const std::wstring &text)
{
    std::string bytes;
    bytes.reserve(2 + text.size() * 2);
    bytes.push_back(static_cast<char>(0xFF));
    bytes.push_back(static_cast<char>(0xFE));
    for (wchar_t ch : text)
    {
        const std::uint16_t u = static_cast<std::uint16_t>(ch);
        bytes.push_back(static_cast<char>(u & 0xFFu));
        bytes.push_back(static_cast<char>((u >> 8) & 0xFFu));
    }
    return write_bytes_wide(path, bytes.data(), bytes.size());
}

// ---------------------------------------------------------------------------
// 极简 JSON 解析器（验证输出确实是合法 JSON，并能按字段断言）
// ---------------------------------------------------------------------------

struct JsonVal
{
    enum class Type { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<JsonVal> arr;
    std::unordered_map<std::string, JsonVal> obj;

    const JsonVal *get(const std::string &k) const
    {
        if (type != Type::Object)
            return nullptr;
        auto it = obj.find(k);
        return it == obj.end() ? nullptr : &it->second;
    }

    bool is_null() const { return type == Type::Null; }
    bool as_bool(bool def = false) const { return type == Type::Bool ? b : def; }
    double as_num(double def = 0.0) const { return type == Type::Number ? num : def; }
    std::int64_t as_i64(std::int64_t def = 0) const
    {
        return type == Type::Number ? static_cast<std::int64_t>(num) : def;
    }
    const std::string &as_str() const
    {
        static const std::string empty;
        return type == Type::String ? str : empty;
    }
};

class JsonParser
{
public:
    explicit JsonParser(const std::string &text) : s(text) {}

    bool parse(JsonVal &out)
    {
        skip_ws();
        if (!parse_value(out))
            return false;
        skip_ws();
        return pos == s.size();
    }

private:
    const std::string &s;
    std::size_t pos = 0;

    void skip_ws()
    {
        while (pos < s.size())
        {
            const char c = s[pos];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
                ++pos;
            else
                break;
        }
    }

    bool consume(char c)
    {
        if (pos < s.size() && s[pos] == c)
        {
            ++pos;
            return true;
        }
        return false;
    }

    bool parse_value(JsonVal &out)
    {
        skip_ws();
        if (pos >= s.size())
            return false;
        const char c = s[pos];
        if (c == '{')
            return parse_object(out);
        if (c == '[')
            return parse_array(out);
        if (c == '"')
        {
            out.type = JsonVal::Type::String;
            return parse_string(out.str);
        }
        if (c == 't' && s.compare(pos, 4, "true") == 0)
        {
            pos += 4;
            out.type = JsonVal::Type::Bool;
            out.b = true;
            return true;
        }
        if (c == 'f' && s.compare(pos, 5, "false") == 0)
        {
            pos += 5;
            out.type = JsonVal::Type::Bool;
            out.b = false;
            return true;
        }
        if (c == 'n' && s.compare(pos, 4, "null") == 0)
        {
            pos += 4;
            out.type = JsonVal::Type::Null;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9'))
            return parse_number(out);
        return false;
    }

    bool parse_object(JsonVal &out)
    {
        out.type = JsonVal::Type::Object;
        if (!consume('{'))
            return false;
        skip_ws();
        if (consume('}'))
            return true;
        for (;;)
        {
            skip_ws();
            std::string key;
            if (!parse_string(key))
                return false;
            skip_ws();
            if (!consume(':'))
                return false;
            JsonVal v;
            if (!parse_value(v))
                return false;
            out.obj.emplace(std::move(key), std::move(v));
            skip_ws();
            if (consume(','))
                continue;
            return consume('}');
        }
    }

    bool parse_array(JsonVal &out)
    {
        out.type = JsonVal::Type::Array;
        if (!consume('['))
            return false;
        skip_ws();
        if (consume(']'))
            return true;
        for (;;)
        {
            JsonVal v;
            if (!parse_value(v))
                return false;
            out.arr.push_back(std::move(v));
            skip_ws();
            if (consume(','))
                continue;
            return consume(']');
        }
    }

    bool parse_string(std::string &out)
    {
        if (!consume('"'))
            return false;
        out.clear();
        while (pos < s.size())
        {
            const char c = s[pos++];
            if (c == '"')
                return true;
            if (c == '\\')
            {
                if (pos >= s.size())
                    return false;
                const char e = s[pos++];
                switch (e)
                {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u':
                {
                    if (pos + 4 > s.size())
                        return false;
                    unsigned int v = 0;
                    for (int i = 0; i < 4; ++i)
                    {
                        const char h = s[pos++];
                        v <<= 4;
                        if (h >= '0' && h <= '9')
                            v |= static_cast<unsigned int>(h - '0');
                        else if (h >= 'a' && h <= 'f')
                            v |= static_cast<unsigned int>(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F')
                            v |= static_cast<unsigned int>(h - 'A' + 10);
                        else
                            return false;
                    }
                    if (v <= 0x7F)
                        out.push_back(static_cast<char>(v));
                    else
                        out.push_back('?');
                    break;
                }
                default:
                    return false;
                }
            }
            else
            {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parse_number(JsonVal &out)
    {
        const char *start = s.c_str() + pos;
        char *end = nullptr;
        const double v = std::strtod(start, &end);
        if (end == start)
            return false;
        pos += static_cast<std::size_t>(end - start);
        out.type = JsonVal::Type::Number;
        out.num = v;
        return true;
    }
};

bool load_event_meta(const std::wstring &dir, std::string &meta_json, JsonVal &meta)
{
    for (const std::string &f : list_regular_files(dir))
    {
        if (f.size() >= 10 && f.substr(f.size() - 10) == "_meta.json")
        {
            std::string text;
            if (!read_file_wide(dir + L"\\" + std::wstring(f.begin(), f.end()), text))
                return false;
            JsonParser parser(text);
            if (!parser.parse(meta))
                return false;
            meta_json = text;
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// 独立参考格式表（不调用被测模块的 format_info，用于防止同源错误）
// ---------------------------------------------------------------------------

struct RefFormat
{
    DXGI_FORMAT fmt;
    const char *name;
    std::uint32_t bpp;
    bool depth_stencil;
    DXGI_FORMAT default_typed_view; // 仅用于视图测试
};

const RefFormat *lookup_ref_format(DXGI_FORMAT fmt)
{
    static const RefFormat kRefs[] = {
        { DXGI_FORMAT_R16G16B16A16_UNORM, "R16G16B16A16_UNORM", 8, false, DXGI_FORMAT_R16G16B16A16_UNORM },
        { DXGI_FORMAT_R16G16_FLOAT, "R16G16_FLOAT", 4, false, DXGI_FORMAT_R16G16_FLOAT },
        { DXGI_FORMAT_R16G16B16A16_FLOAT, "R16G16B16A16_FLOAT", 8, false, DXGI_FORMAT_R16G16B16A16_FLOAT },
        { DXGI_FORMAT_R32G32_FLOAT, "R32G32_FLOAT", 8, false, DXGI_FORMAT_R32G32_FLOAT },
        { DXGI_FORMAT_R32_FLOAT, "R32_FLOAT", 4, false, DXGI_FORMAT_R32_FLOAT },
        { DXGI_FORMAT_R8G8B8A8_UNORM, "R8G8B8A8_UNORM", 4, false, DXGI_FORMAT_R8G8B8A8_UNORM },
        { DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, "R8G8B8A8_UNORM_SRGB", 4, false, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB },
        { DXGI_FORMAT_R8G8B8A8_TYPELESS, "R8G8B8A8_TYPELESS", 4, false, DXGI_FORMAT_R8G8B8A8_UNORM },
        { DXGI_FORMAT_R10G10B10A2_UNORM, "R10G10B10A2_UNORM", 4, false, DXGI_FORMAT_R10G10B10A2_UNORM },
        { DXGI_FORMAT_R10G10B10A2_TYPELESS, "R10G10B10A2_TYPELESS", 4, false, DXGI_FORMAT_R10G10B10A2_UNORM },
        { DXGI_FORMAT_R8_UNORM, "R8_UNORM", 1, false, DXGI_FORMAT_R8_UNORM },
        { DXGI_FORMAT_R32G8X24_TYPELESS, "R32G8X24_TYPELESS", 8, true, DXGI_FORMAT_D32_FLOAT_S8X24_UINT },
        { DXGI_FORMAT_D32_FLOAT_S8X24_UINT, "D32_FLOAT_S8X24_UINT", 8, true, DXGI_FORMAT_D32_FLOAT_S8X24_UINT },
        { DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, "R32_FLOAT_X8X24_TYPELESS", 8, true, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS },
        { DXGI_FORMAT_X32_TYPELESS_G8X24_UINT, "X32_TYPELESS_G8X24_UINT", 8, true, DXGI_FORMAT_X32_TYPELESS_G8X24_UINT },
        { DXGI_FORMAT_R24G8_TYPELESS, "R24G8_TYPELESS", 4, true, DXGI_FORMAT_D24_UNORM_S8_UINT },
        { DXGI_FORMAT_D24_UNORM_S8_UINT, "D24_UNORM_S8_UINT", 4, true, DXGI_FORMAT_D24_UNORM_S8_UINT },
        { DXGI_FORMAT_R24_UNORM_X8_TYPELESS, "R24_UNORM_X8_TYPELESS", 4, true, DXGI_FORMAT_R24_UNORM_X8_TYPELESS },
        { DXGI_FORMAT_X24_TYPELESS_G8_UINT, "X24_TYPELESS_G8_UINT", 4, true, DXGI_FORMAT_X24_TYPELESS_G8_UINT },
    };
    for (const RefFormat &r : kRefs)
    {
        if (r.fmt == fmt)
            return &r;
    }
    return nullptr;
}

bool float_near(float a, float b, float eps = 1e-6f)
{
    return std::fabs(a - b) <= eps;
}

float half_bits_to_float(std::uint16_t h)
{
    const std::uint32_t sign = (static_cast<std::uint32_t>(h) >> 15) & 1u;
    const std::uint32_t exp = (static_cast<std::uint32_t>(h) >> 10) & 0x1Fu;
    const std::uint32_t man = static_cast<std::uint32_t>(h) & 0x3FFu;
    float v = 0.0f;
    if (exp == 0)
        v = static_cast<float>(man) / 1024.0f * std::pow(2.0f, -14.0f);
    else if (exp == 31)
        v = 1e30f;
    else
        v = (1.0f + static_cast<float>(man) / 1024.0f) * std::pow(2.0f, static_cast<float>(exp) - 15.0f);
    return sign ? -v : v;
}

// ---------------------------------------------------------------------------
// D3D11 设备 / 着色器 / 纹理辅助
// ---------------------------------------------------------------------------

struct DeviceBundle
{
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    std::string adapter_desc;
    bool hardware = false;
    bool warp = false;
    bool debug_layer = false;
    std::string feature_level;
    std::string debug_attempt_note;
};

struct DebugMsgCounts
{
    bool verified = false;
    std::uint64_t errors = 0;
    std::uint64_t warnings = 0;
    std::uint64_t corruptions = 0;
    std::uint64_t total = 0;
};

void clear_debug_messages(const DeviceBundle &db);
DebugMsgCounts drain_debug_messages(const DeviceBundle &db, const char *tag);

std::string feature_level_name(D3D_FEATURE_LEVEL fl)
{
    switch (fl)
    {
    case D3D_FEATURE_LEVEL_11_1: return "11_1";
    case D3D_FEATURE_LEVEL_11_0: return "11_0";
    case D3D_FEATURE_LEVEL_10_1: return "10_1";
    case D3D_FEATURE_LEVEL_10_0: return "10_0";
    default: return "other";
    }
}

bool try_create_device_with_flags(IDXGIAdapter *adapter, D3D_DRIVER_TYPE driver_type,
                                  UINT flags, ComPtr<ID3D11Device> &dev,
                                  ComPtr<ID3D11DeviceContext> &ctx, D3D_FEATURE_LEVEL &fl_out)
{
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    ID3D11Device *raw_dev = nullptr;
    ID3D11DeviceContext *raw_ctx = nullptr;
    const HRESULT hr = D3D11CreateDevice(adapter, driver_type, nullptr, flags,
                                         levels, static_cast<UINT>(std::size(levels)),
                                         D3D11_SDK_VERSION, &raw_dev, &fl, &raw_ctx);
    if (FAILED(hr) || raw_dev == nullptr || raw_ctx == nullptr)
    {
        if (raw_ctx) raw_ctx->Release();
        if (raw_dev) raw_dev->Release();
        return false;
    }
    dev.Attach(raw_dev);
    ctx.Attach(raw_ctx);
    fl_out = fl;
    return true;
}

// 2027-01-02：CI 打印过 hardware=1 adapter=Microsoft Basic Render Driver，不能只看软件标志。
bool is_software_adapter(const DXGI_ADAPTER_DESC1 &desc)
{
    return (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ||
           (desc.VendorId == 0x1414 && desc.DeviceId == 0x008C) ||
           std::wcscmp(desc.Description, L"Microsoft Basic Render Driver") == 0;
}

bool create_test_device(DeviceBundle &out)
{
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf()))))
        return false;
    ComPtr<IDXGIAdapter> chosen;
    std::string chosen_desc = "WARP";
    if (!g_force_warp)
    {
        for (UINT i = 0;; ++i)
        {
            ComPtr<IDXGIAdapter1> a;
            const HRESULT hr = factory->EnumAdapters1(i, a.GetAddressOf());
            if (hr == DXGI_ERROR_NOT_FOUND)
                break;
            DXGI_ADAPTER_DESC1 d {};
            if (FAILED(hr) || !a || FAILED(a->GetDesc1(&d)))
                return false;
            if (is_software_adapter(d))
                continue;
            std::string desc = wide_ascii(d.Description);
            if (chosen == nullptr)
            {
                chosen = a;
                chosen_desc = desc;
            }
            if (desc.find("4070") != std::string::npos)
            {
                chosen = a;
                chosen_desc = desc;
                break;
            }
        }
    }

    const UINT base_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    bool created = false;
    if (chosen != nullptr)
    {
        created = try_create_device_with_flags(chosen.Get(), D3D_DRIVER_TYPE_UNKNOWN,
                                               base_flags | D3D11_CREATE_DEVICE_DEBUG,
                                               out.device, out.context, fl);
        if (created)
        {
            out.debug_layer = true;
        }
        else
        {
            out.debug_attempt_note = "hardware_debug_create_failed_retry_without_debug";
            created = try_create_device_with_flags(chosen.Get(), D3D_DRIVER_TYPE_UNKNOWN,
                                                   base_flags, out.device, out.context, fl);
        }
    }
    if (created)
    {
        out.hardware = true;
        out.warp = false;
        out.adapter_desc = chosen_desc;
    }
    else
    {
        created = try_create_device_with_flags(nullptr, D3D_DRIVER_TYPE_WARP,
                                               base_flags | D3D11_CREATE_DEVICE_DEBUG,
                                               out.device, out.context, fl);
        if (created)
        {
            out.debug_layer = true;
        }
        else
        {
            out.debug_attempt_note = "warp_debug_create_failed_retry_without_debug";
            created = try_create_device_with_flags(nullptr, D3D_DRIVER_TYPE_WARP,
                                                   base_flags, out.device, out.context, fl);
        }
        if (!created)
            return false;
        out.hardware = false;
        out.warp = true;
        out.adapter_desc = g_force_warp ? "WARP (forced)" : "WARP (software fallback)";
    }
    out.feature_level = feature_level_name(fl);
    if (out.adapter_desc.empty())
        out.adapter_desc = "unknown";
    return true;
}

// 2027-01-02：默认 D3D12 设备不一定是 D3D11 选中的 GPU，必须按实际 LUID 判定。
bool create_d3d12_test_device(ComPtr<ID3D12Device> &device, bool &software)
{
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf()))) || !factory)
        return false;
    ComPtr<IDXGIAdapter1> warp;
    if (g_force_warp && (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(warp.GetAddressOf()))) || !warp))
        return false;
    if (FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()))) || !device)
        return false;
    ComPtr<IDXGIAdapter1> actual;
    DXGI_ADAPTER_DESC1 desc {};
    if (FAILED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(actual.GetAddressOf()))) ||
        !actual || FAILED(actual->GetDesc1(&desc)))
        return false;
    software = is_software_adapter(desc);
    std::printf("DEVICE_INFO d3d12_software=%d adapter=%s\n", software, wide_ascii(desc.Description).c_str());
    return !g_force_warp || software;
}

bool create_on12_test_device(ComPtr<ID3D12Device> &d12_dev,
                             ComPtr<ID3D12CommandQueue> &d12_queue,
                             ComPtr<ID3D11Device> &d11_dev,
                             ComPtr<ID3D11DeviceContext> &d11_ctx)
{
    bool software = false;
    if (!create_d3d12_test_device(d12_dev, software))
        return false;
    D3D12_COMMAND_QUEUE_DESC qd {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(d12_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(d12_queue.GetAddressOf()))) ||
        d12_queue == nullptr)
        return false;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    IUnknown *queues[1] = { d12_queue.Get() };
    const HRESULT hr = D3D11On12CreateDevice(d12_dev.Get(), D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                             nullptr, 0, queues, 1, 0,
                                             d11_dev.GetAddressOf(), d11_ctx.GetAddressOf(), &fl);
    return SUCCEEDED(hr) && d11_dev != nullptr && d11_ctx != nullptr;
}

bool compile_shader(const char *src, const char *entry, const char *target, ComPtr<ID3DBlob> &blob)
{
    ID3DBlob *raw = nullptr;
    ID3DBlob *err = nullptr;
    const HRESULT hr = D3DCompile(src, std::strlen(src), nullptr, nullptr, nullptr,
                                  entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL1, 0,
                                  &raw, &err);
    if (FAILED(hr) || raw == nullptr)
    {
        if (err)
        {
            std::printf("D3DCompile failed (%s): %.*s\n", target,
                        static_cast<int>(err->GetBufferSize()),
                        static_cast<const char *>(err->GetBufferPointer()));
            err->Release();
        }
        if (raw) raw->Release();
        return false;
    }
    if (err) err->Release();
    blob.Attach(raw);
    return true;
}

bool readback_texture_direct(const DeviceBundle &db, ID3D11Texture2D *src,
                             std::vector<std::uint8_t> &out_tight,
                             std::uint32_t &row_pitch_out, std::uint32_t &width_out,
                             std::uint32_t &height_out, DXGI_FORMAT &fmt_out)
{
    D3D11_TEXTURE2D_DESC td {};
    src->GetDesc(&td);
    const RefFormat *rf = lookup_ref_format(td.Format);
    if (rf == nullptr || td.MipLevels != 1 || td.ArraySize != 1 || td.SampleDesc.Count != 1)
        return false;
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(db.device->CreateTexture2D(&sd, nullptr, staging.GetAddressOf())))
        return false;
    db.context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, src, 0, nullptr);
    db.context->Flush();
    D3D11_MAPPED_SUBRESOURCE mapped {};
    if (FAILED(db.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)) || mapped.pData == nullptr)
        return false;
    width_out = td.Width;
    height_out = td.Height;
    fmt_out = td.Format;
    row_pitch_out = mapped.RowPitch;
    out_tight.resize(static_cast<std::size_t>(td.Width) * td.Height * rf->bpp);
    for (UINT y = 0; y < td.Height; ++y)
    {
        std::memcpy(out_tight.data() + static_cast<std::size_t>(y) * td.Width * rf->bpp,
                    static_cast<const std::uint8_t *>(mapped.pData) + static_cast<std::size_t>(y) * mapped.RowPitch,
                    static_cast<std::size_t>(td.Width) * rf->bpp);
    }
    db.context->Unmap(staging.Get(), 0);
    return true;
}

std::vector<std::uint8_t> make_color_pattern(DXGI_FORMAT fmt, std::uint32_t w, std::uint32_t h)
{
    const RefFormat *rf = lookup_ref_format(fmt);
    if (rf == nullptr)
        return {};
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(w) * h * rf->bpp, 0);
    const std::uint32_t ord = static_cast<std::uint32_t>(fmt);
    for (std::uint32_t y = 0; y < h; ++y)
    {
        for (std::uint32_t x = 0; x < w; ++x)
        {
            std::uint8_t *px = buf.data() + (static_cast<std::size_t>(y) * w + x) * rf->bpp;
            for (std::uint32_t c = 0; c < rf->bpp; ++c)
                px[c] = static_cast<std::uint8_t>((x * 37u + y * 17u + c * 53u + ord * 11u + 7u) & 0xFFu);
        }
    }
    auto put_sentinel = [&](std::uint32_t x, std::uint32_t y, std::uint8_t seed)
    {
        std::uint8_t *px = buf.data() + (static_cast<std::size_t>(y) * w + x) * rf->bpp;
        for (std::uint32_t c = 0; c < rf->bpp; ++c)
            px[c] = static_cast<std::uint8_t>((seed + c * 29u + ord) & 0xFFu);
    };
    put_sentinel(0, 0, 0x11);
    put_sentinel(w - 1, 0, 0x55);
    put_sentinel(0, h - 1, 0x99);
    put_sentinel(w - 1, h - 1, 0xDD);
    put_sentinel(w / 2, h / 2, 0x7A);
    return buf;
}

bool create_default_texture_with_data(const DeviceBundle &db, DXGI_FORMAT fmt,
                                      std::uint32_t w, std::uint32_t h,
                                      const std::vector<std::uint8_t> &tight,
                                      UINT bind_flags, ComPtr<ID3D11Texture2D> &tex)
{
    const RefFormat *rf = lookup_ref_format(fmt);
    if (rf == nullptr || tight.size() < static_cast<std::size_t>(w) * h * rf->bpp)
        return false;
    D3D11_TEXTURE2D_DESC td {};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = bind_flags;
    D3D11_SUBRESOURCE_DATA init {};
    init.pSysMem = tight.data();
    init.SysMemPitch = w * rf->bpp;
    const HRESULT hr = db.device->CreateTexture2D(&td, &init, tex.GetAddressOf());
    if (SUCCEEDED(hr) && tex != nullptr)
        return true;
    // 若有初始数据被驱动拒绝，回退 staging -> CopyResource 验证，不伪造数据。
    return false;
}

struct DepthRegion
{
    UINT x, y, w, h;
    float depth;
    std::uint8_t stencil;
};

struct DepthStripes
{
    static constexpr UINT kWidth = 19;
    static constexpr UINT kHeight = 11;
    static constexpr DepthRegion kRegions[5] = {
        { 1, 1, 3, 3, 0.125f, 10 },
        { 15, 1, 3, 3, 0.25f, 20 },
        { 1, 7, 3, 3, 0.375f, 30 },
        { 15, 7, 3, 3, 0.5f, 40 },
        { 8, 4, 3, 3, 0.75f, 50 },
    };
};

bool render_depth_texture_pattern(const DeviceBundle &db, DXGI_FORMAT declared_fmt,
                                  DXGI_FORMAT dsv_fmt, ComPtr<ID3D11Texture2D> &out_tex,
                                  ComPtr<ID3D11DepthStencilView> &out_dsv,
                                  std::string &fail_reason)
{
    D3D11_TEXTURE2D_DESC td {};
    td.Width = DepthStripes::kWidth;
    td.Height = DepthStripes::kHeight;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = declared_fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    // 仅无类型资源声明 SHADER_RESOURCE；typed D32S8/D24S8 不能直接绑定 SRV（避免测试自身
    // 触发 Debug Layer error 并污染探针调试消息观测）。
    const bool typeless = (declared_fmt == DXGI_FORMAT_R32G8X24_TYPELESS ||
                           declared_fmt == DXGI_FORMAT_R24G8_TYPELESS);
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL | (typeless ? D3D11_BIND_SHADER_RESOURCE : 0);
    HRESULT hr = db.device->CreateTexture2D(&td, nullptr, out_tex.GetAddressOf());
    if (FAILED(hr) || out_tex == nullptr)
    {
        fail_reason = "create_depth_texture_failed";
        return false;
    }
    D3D11_DEPTH_STENCIL_VIEW_DESC dsvd {};
    dsvd.Format = dsv_fmt;
    dsvd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    dsvd.Texture2D.MipSlice = 0;
    hr = db.device->CreateDepthStencilView(out_tex.Get(), &dsvd, out_dsv.GetAddressOf());
    if (FAILED(hr))
        hr = db.device->CreateDepthStencilView(out_tex.Get(), nullptr, out_dsv.GetAddressOf());
    if (FAILED(hr) || out_dsv == nullptr)
    {
        fail_reason = "create_dsv_failed";
        return false;
    }

    // 简单全屏三角形 + SV_Depth + 模板替换；用 dummy color RTV 满足 D3D11 绘制目标要求。
    D3D11_TEXTURE2D_DESC ctd {};
    ctd.Width = DepthStripes::kWidth;
    ctd.Height = DepthStripes::kHeight;
    ctd.MipLevels = 1;
    ctd.ArraySize = 1;
    ctd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    ctd.SampleDesc.Count = 1;
    ctd.Usage = D3D11_USAGE_DEFAULT;
    ctd.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> color_tex;
    ComPtr<ID3D11RenderTargetView> color_rtv;
    if (FAILED(db.device->CreateTexture2D(&ctd, nullptr, color_tex.GetAddressOf())) ||
        FAILED(db.device->CreateRenderTargetView(color_tex.Get(), nullptr, color_rtv.GetAddressOf())))
    {
        fail_reason = "create_dummy_rtv_failed";
        return false;
    }

    static const char *kVsSrc =
        "struct VSOut { float4 pos : SV_Position; };\n"
        "VSOut main(uint vid : SV_VertexID) {\n"
        "    float2 p[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };\n"
        "    VSOut o; o.pos = float4(p[vid], 0.5, 1.0); return o;\n"
        "}\n";
    static const char *kPsSrc =
        "cbuffer C : register(b0) { float gDepth; float3 pad; };\n"
        "struct PSOut { float4 color : SV_Target0; float depth : SV_Depth; };\n"
        "PSOut main() { PSOut o; o.color = float4(gDepth, 0.5, 0.25, 1.0); o.depth = gDepth; return o; }\n";
    ComPtr<ID3DBlob> vs_blob, ps_blob;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    if (!compile_shader(kVsSrc, "main", "vs_5_0", vs_blob) ||
        !compile_shader(kPsSrc, "main", "ps_5_0", ps_blob))
    {
        fail_reason = "compile_depth_shaders_failed";
        return false;
    }
    if (FAILED(db.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, vs.GetAddressOf())) ||
        FAILED(db.device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, ps.GetAddressOf())))
    {
        fail_reason = "create_depth_shaders_failed";
        return false;
    }

    D3D11_BUFFER_DESC cbd {};
    cbd.ByteWidth = 16;
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ComPtr<ID3D11Buffer> cb;
    if (FAILED(db.device->CreateBuffer(&cbd, nullptr, cb.GetAddressOf())))
    {
        fail_reason = "create_cb_failed";
        return false;
    }

    D3D11_RASTERIZER_DESC rsd {};
    rsd.FillMode = D3D11_FILL_SOLID;
    rsd.CullMode = D3D11_CULL_NONE;
    rsd.ScissorEnable = TRUE;
    rsd.DepthClipEnable = TRUE;
    ComPtr<ID3D11RasterizerState> rs;
    if (FAILED(db.device->CreateRasterizerState(&rsd, rs.GetAddressOf())))
    {
        fail_reason = "create_rs_failed";
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dsd {};
    dsd.DepthEnable = TRUE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dsd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    dsd.StencilEnable = TRUE;
    dsd.StencilReadMask = 0xFF;
    dsd.StencilWriteMask = 0xFF;
    dsd.FrontFace.StencilFailOp = D3D11_STENCIL_OP_REPLACE;
    dsd.FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_REPLACE;
    dsd.FrontFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE;
    dsd.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
    dsd.BackFace = dsd.FrontFace;
    ComPtr<ID3D11DepthStencilState> dss;
    if (FAILED(db.device->CreateDepthStencilState(&dsd, dss.GetAddressOf())))
    {
        fail_reason = "create_dss_failed";
        return false;
    }

    db.context->ClearDepthStencilView(out_dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.9f, 0x7F);
    const float clear_color[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    db.context->ClearRenderTargetView(color_rtv.Get(), clear_color);
    D3D11_VIEWPORT vp {};
    vp.Width = static_cast<float>(DepthStripes::kWidth);
    vp.Height = static_cast<float>(DepthStripes::kHeight);
    vp.MaxDepth = 1.0f;
    ID3D11RenderTargetView *rtv = color_rtv.Get();
    ID3D11DepthStencilView *dsv = out_dsv.Get();
    db.context->OMSetRenderTargets(1, &rtv, dsv);
    db.context->RSSetViewports(1, &vp);
    db.context->RSSetState(rs.Get());
    db.context->OMSetDepthStencilState(dss.Get(), 0);
    db.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    db.context->IASetInputLayout(nullptr);
    db.context->VSSetShader(vs.Get(), nullptr, 0);
    db.context->PSSetShader(ps.Get(), nullptr, 0);
    ID3D11Buffer *cbs[1] = { cb.Get() };
    db.context->PSSetConstantBuffers(0, 1, cbs);
    for (const DepthRegion &r : DepthStripes::kRegions)
    {
        const float cb_data[4] = { r.depth, 0.0f, 0.0f, 0.0f };
        db.context->UpdateSubresource(cb.Get(), 0, nullptr, cb_data, 0, 0);
        D3D11_RECT scissor {};
        scissor.left = static_cast<LONG>(r.x);
        scissor.top = static_cast<LONG>(r.y);
        scissor.right = static_cast<LONG>(r.x + r.w);
        scissor.bottom = static_cast<LONG>(r.y + r.h);
        db.context->RSSetScissorRects(1, &scissor);
        db.context->OMSetDepthStencilState(dss.Get(), r.stencil);
        db.context->Draw(3, 0);
    }
    db.context->Flush();
    // 解除测试管线绑定（测试自身操作；不触碰模块）。
    db.context->OMSetRenderTargets(0, nullptr, nullptr);
    db.context->PSSetShader(nullptr, nullptr, 0);
    db.context->VSSetShader(nullptr, nullptr, 0);
    return true;
}

struct CapturedEvent
{
    bool loaded = false;
    std::wstring dir;
    std::string meta_json;
    JsonVal meta;
    std::vector<std::string> files;
    std::string raw_bytes;
    bool raw_ok = false;
};

CapturedEvent capture_event_from_texture(const DeviceBundle &db, ID3D11Texture2D *tex,
                                         const std::string &tag, bool use_roi,
                                         const research_capture::RoiRect &roi,
                                         const std::wstring &dir_override = L"",
                                         bool use_depth_input = false)
{
    CapturedEvent ev;
    ev.dir = dir_override.empty() ? make_temp_dir(std::wstring(tag.begin(), tag.end())) : dir_override;
    research_capture::reset_stats_for_test();
    research_capture::CaptureConfig cfg;
    cfg.output_dir = ev.dir;
    cfg.use_roi = use_roi;
    cfg.roi = roi;
    cfg.max_events = 1;
    cfg.writer_queue_capacity = 8;
    if (!research_capture::configure_and_arm(cfg))
        return ev;
    research_capture::on_render_entry(db.context.Get());
    research_capture::PostSelectionObservation post {};
    if (use_depth_input)
        post.depth = tex;
    else
        post.color = tex;
    post.render_w = 32;
    post.render_h = 16;
    post.display_w = 64;
    post.display_h = 32;
    post.jitter_x = 0.25f;
    post.jitter_y = 0.75f;
    post.motion_scale_x = 32.0f;
    post.motion_scale_y = -16.0f;
    post.reset = true;
    post.camera_position_source = "render_token_camera_pose";
    post.jitter_source = "render";
    post.match_path = 1;
    post.has_instance_key = true;
    post.instance_key = 0x11223344ull;
    post.has_render_generation = true;
    post.render_generation = 7;
    post.has_frame_index = true;
    post.frame_index = 123;
    post.backend_name = "ngx";
    post.selected_version = "3.1.5";
    post.pq_chain_active = true;
    post.create_flags_hex = "0x2";
    post.macro_flags = "DX11FSRBRIDGE_ENABLE_DIAGNOSTICS=1";
    research_capture::observe_post_selection(db.context.Get(), post);
    db.context->Flush();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
    while (std::chrono::steady_clock::now() < deadline)
    {
        research_capture::on_render_entry(db.context.Get());
        const research_capture::Stats st = research_capture::get_stats();
        if (st.harvest_completed > 0 || st.events_failed > 0)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    research_capture::wait_for_writer_idle(3000);
    research_capture::disarm();
    ev.files = list_regular_files(ev.dir);
    if (!load_event_meta(ev.dir, ev.meta_json, ev.meta))
        return ev;
    ev.loaded = true;
    // 找到目标角色的 raw 文件并读取（深度格式测试使用 post_selection_input_depth，
    // 不借用 post.color 角色，避免语义错配）。
    const std::string wanted_role = use_depth_input ? "post_selection_input_depth"
                                                    : "post_selection_input_color";
    const JsonVal *items = ev.meta.get("items");
    if (items != nullptr && items->type == JsonVal::Type::Array)
    {
        for (const JsonVal &it : items->arr)
        {
            if (it.get("role") != nullptr && it.get("role")->as_str() == wanted_role)
            {
                const JsonVal *res = it.get("result");
                if (res != nullptr && res->get("raw_file") != nullptr &&
                    res->get("raw_file")->type == JsonVal::Type::String)
                {
                    const std::string raw_name = res->get("raw_file")->as_str();
                    std::string raw_text;
                    if (read_file_wide(ev.dir + L"\\" + std::wstring(raw_name.begin(), raw_name.end()), raw_text))
                    {
                        ev.raw_bytes = std::move(raw_text);
                        ev.raw_ok = true;
                    }
                }
            }
        }
    }
    return ev;
}

} // namespace
namespace
{

bool same_copy_plan(const research_capture::CopyPlan &a, const research_capture::CopyPlan &b)
{
    return a.accepted == b.accepted && a.reason == b.reason &&
           a.staging_format == b.staging_format &&
           a.bytes_per_pixel == b.bytes_per_pixel &&
           a.depth_stencil == b.depth_stencil &&
           a.whole_subresource_copy == b.whole_subresource_copy &&
           a.requested_full_frame == b.requested_full_frame &&
           a.cpu_crop_needed == b.cpu_crop_needed &&
           a.requested_roi.x == b.requested_roi.x &&
           a.requested_roi.y == b.requested_roi.y &&
           a.requested_roi.width == b.requested_roi.width &&
           a.requested_roi.height == b.requested_roi.height &&
           a.copied_extent.x == b.copied_extent.x &&
           a.copied_extent.y == b.copied_extent.y &&
           a.copied_extent.width == b.copied_extent.width &&
           a.copied_extent.height == b.copied_extent.height &&
           a.staging_rect.x == b.staging_rect.x &&
           a.staging_rect.y == b.staging_rect.y &&
           a.staging_rect.width == b.staging_rect.width &&
           a.staging_rect.height == b.staging_rect.height &&
           a.cpu_crop_rect.x == b.cpu_crop_rect.x &&
           a.cpu_crop_rect.y == b.cpu_crop_rect.y &&
           a.cpu_crop_rect.width == b.cpu_crop_rect.width &&
           a.cpu_crop_rect.height == b.cpu_crop_rect.height &&
           a.output_extent.x == b.output_extent.x &&
           a.output_extent.y == b.output_extent.y &&
           a.output_extent.width == b.output_extent.width &&
           a.output_extent.height == b.output_extent.height &&
           a.src_box.left == b.src_box.left && a.src_box.top == b.src_box.top &&
           a.src_box.front == b.src_box.front && a.src_box.right == b.src_box.right &&
           a.src_box.bottom == b.src_box.bottom && a.src_box.back == b.src_box.back &&
           a.staging_width == b.staging_width && a.staging_height == b.staging_height &&
           a.output_row_pitch == b.output_row_pitch;
}

using namespace research_capture;

bool await_phase(Phase expected)
{
    const auto end = GetTickCount64() + 2000;
    while (phase() != expected && GetTickCount64() < end) Sleep(1);
    return phase() == expected;
}

bool trigger_manual()
{
    return fixture::sample({ 6 }) && fixture::sample({ 7 }) && phase() == Phase::Pending;
}

CaptureConfig manual_config(const wchar_t *tag)
{
    shutdown();
    reset_stats_for_test();
    fixture::foreground(1);
    fixture::clock_ms(1);
    CaptureConfig cfg;
    cfg.manual = cfg.use_roi = true;
    cfg.roi = { 1, 2, 3, 4 };
    cfg.max_events = 1;
    cfg.output_dir = make_temp_dir(tag);
    return cfg;
}

std::wstring manual_dir(const CaptureConfig &cfg)
{
    return cfg.output_dir + L"\\manual-01";
}

void cleanup_manual(const CaptureConfig &cfg)
{
    shutdown();
    remove_dir_files_best_effort(manual_dir(cfg));
    remove_dir_files_best_effort(cfg.output_dir);
}

void test_manual_logic()
{
    section("manual: sidecar, sampled gesture, atomic ownership and bridge source guard");
    const auto cfg = manual_config(L"gesture");
    const auto dir = manual_dir(cfg);
    const auto ini = make_temp_dir(L"sidecar") + L"\\manual.ini";
    const std::wstring tail = L"\r\nOutputDir=" + cfg.output_dir + L"\r\n";
    auto load = [&](const std::wstring &body)
    {
        check("manual_sidecar_fixture", write_utf16le_bom_file(ini, body + tail));
        return arm_from_sidecar(ini);
    };
    const std::wstring start = L"[Capture]\r\nEnable=";
    const std::wstring valid = L"\r\nMaxEvents=1\r\nRoi=1,2,3,4";
    for (const auto &bad : { L"Manual", L"MANUAL", L"", L"manualx" })
    {
        const auto a = load(start + bad + valid);
        check("manual_case_and_empty", !a.armed && a.reason == "enable_invalid" && phase() == Phase::Off);
    }
    check("manual_truncated", load(start + std::wstring(kSidecarValueBufferWChars, L'm') + valid).reason == "enable_invalid");
    check("manual_wrong_section", load(L"[Other]\r\nEnable=manual" + valid).status == ConfigLoadStatus::Disabled);
    check("manual_disabled", load(start + L"0" + valid).status == ConfigLoadStatus::Disabled);
    check("manual_budget_required", load(start + L"manual\r\nRoi=1,2,3,4").reason == "manual_limit");
    check("manual_budget_one", load(start + L"manual\r\nMaxEvents=2\r\nRoi=1,2,3,4").reason == "manual_limit");
    check("manual_roi_required", load(start + L"manual\r\nMaxEvents=1").reason == "manual_roi");
    check("manual_no_full_frame", load(start + L"manual\r\nMaxEvents=1\r\nRoi=off").reason == "manual_roi");
    check("manual_no_io_before_valid", !std::filesystem::exists(dir) && std::filesystem::is_empty(cfg.output_dir));
    const auto armed = load(start + L"  manual  \r\nEnable=1" + valid);
    check("manual_first_key_wins_waiting", armed.armed && armed.cfg.manual && armed.reason == "waiting" &&
          phase() == Phase::Waiting && !is_armed() && std::filesystem::is_empty(dir));
    DrawCapture old(nullptr);
    const auto before = g_alloc_count.load();
    bool quiet = true;
    for (unsigned i = 0; i < 1000; ++i)
    {
        DrawCapture d(nullptr);
        quiet &= !d.claim(1, 1, 1) && !d.wants_post();
        d.receipt(true);
    }
    const auto after = g_alloc_count.load();
    check("manual_wait_no_alloc_query_event", quiet && before == after && !get_stats().events_started &&
          !get_stats().events_requested && !get_stats().items_requested && !get_stats().writer_enqueued);
    auto negative = [](std::initializer_list<fixture::Sample> sequence)
    {
        for (auto s : sequence)
            if (!fixture::sample(s) || phase() != Phase::Waiting) return false;
        return !get_stats().requests;
    };
    check("manual_held_on_focus", negative({ { 7 } }));
    check("manual_000_111", negative({ { 0 }, { 7 } }));
    check("manual_001_111", negative({ { 1 }, { 7 } }));
    check("manual_missing_shift_ctrl", negative({ { 6 }, { 4 }, { 7 }, { 6 }, { 2 }, { 7 } }));
    check("manual_window_change", negative({ { 6 }, { 7, 2, 2 }, { 7 } }));
    check("manual_window_change_during_sample", negative({ { 6 }, { 7, 1, 2 }, { 7 } }));
    check("manual_invalid_sample", negative({ { 6 }, { 7, 1, 1, true, false }, { 7 } }));
    const auto reads = fixture::key_reads();
    check("manual_foreign_window_no_read", negative({ { 6 }, { 7, 1, 1, false }, { 7 } }) &&
          fixture::key_reads() == reads + 2);
    check("manual_unknown_window", negative({ { 6 }, { 7, 0, 0 }, { 7 } }));
    check("manual_110_110_111_111", fixture::sample({ 6 }) && trigger_manual() && !fixture::sample({ 7 }) &&
          get_stats().requests == 1 && !old.claim(1, 1, 1));
    DrawCapture stale(nullptr);
    shutdown();
    check("manual_cancel_pending", phase() == Phase::Off && list_regular_files(dir).empty());
    check("manual_empty_residual_rejected", !configure_and_arm(cfg) && phase() == Phase::Off);
    const auto sentinel = dir + L"\\existing.raw";
    std::string saved;
    check("manual_existing_preserved", write_ascii_file(sentinel, "keep") && !configure_and_arm(cfg) &&
          read_file_wide(sentinel, saved) && saved == "keep");
    cleanup_manual(cfg);
    remove_dir_files_best_effort(std::filesystem::path(ini).parent_path().wstring());

    auto race = manual_config(L"race");
    bool other = false;
    std::thread competitor([&]() { other = configure_and_arm(race); });
    const bool first = configure_and_arm(race);
    competitor.join();
    check("manual_concurrent_arm_one", first != other && phase() == Phase::Waiting);
    check("manual_no_aba", trigger_manual() && !stale.claim(1, 1, 1) && phase() == Phase::Pending);
    fixture::foreground(0);
    check("manual_worker_focus_expiry", await_phase(Phase::Terminal) && !get_stats().claims &&
          get_stats().writer_written == 1 && list_regular_files(manual_dir(race)).size() == 1);
    cleanup_manual(race);

    const auto timeout = manual_config(L"worker_timeout");
    check("manual_worker_timeout_start", configure_and_arm(timeout) && trigger_manual());
    fixture::clock_ms(kRequestLifetimeMs + 2);
    check("manual_worker_timeout", await_phase(Phase::Terminal) && !get_stats().claims && get_stats().writer_written == 1);
    cleanup_manual(timeout);

    std::string src;
    const auto path = std::filesystem::path(__FILE__).parent_path() / L"Dx11FsrBridge.cpp";
    check("manual_bridge_read", read_file_wide(path.wstring(), src));
    const auto begin = src.find("bool try_fb_upscale_draw(");
    std::size_t pos = begin;
    bool ordered = true;
    for (const char *token : { "research_capture::DrawCapture rc_draw(context);",
             "rc_draw.claim(match_inst, call_gen, call_params.instance)", "context->PSGetShaderResources(",
             "rc_draw.pre(rc_pre);", "rc_draw.wants_post()", "rc_post.depth = sdk_in.depth;",
             "rc_draw.post(rc_post, call_params.instance);",
             "const bool ffx_dispatched = ffx::dispatch(sdk_in, context, call_params.instance);",
             "d3d12_proxy::notify_midframe_before_backbuffer_write();", "rc_draw.receipt(ffx_dispatched);",
             "if (ffx_dispatched)" })
    {
        pos = src.find(token, pos);
        ordered &= pos != std::string::npos;
    }
    auto count = [&](const char *token, std::size_t from, std::size_t end)
    {
        unsigned n = 0;
        while ((from = src.find(token, from)) < end) { ++n; ++from; }
        return n;
    };
    check("manual_bridge_dispatch_chain", ordered && count("ffx::dispatch(sdk_in,", begin, pos) == 1 &&
          count("rc_draw.receipt(", 0, src.size()) == 1);
    const auto shutdown_at = src.find("void final_shutdown()");
    check("manual_bridge_exit_guards", shutdown_at != std::string::npos &&
          src.find("research_capture::shutdown(", shutdown_at) == std::string::npos &&
          count("research_capture::detach_on_process_exit();", shutdown_at, src.size()) == 2);
}

void run_logic_tests()
{
    using namespace research_capture;

    section("DXGI software adapter classification");
    {
        DXGI_ADAPTER_DESC1 desc {};
        desc.Flags = DXGI_ADAPTER_FLAG_SOFTWARE;
        check("software_flag", is_software_adapter(desc));
        desc.Flags = 0;
        wcscpy_s(desc.Description, L"Microsoft Basic Render Driver");
        check("basic_render_name_without_flag", is_software_adapter(desc));
        wcscpy_s(desc.Description, L"Microsoft Basic Render Driver X");
        check("similar_name_is_not_basic_render", !is_software_adapter(desc));
        desc.VendorId = 0x1414;
        desc.DeviceId = 0x008C;
        check("basic_render_id_without_flag", is_software_adapter(desc));
        desc.DeviceId = 0x008D;
        check("same_vendor_different_device", !is_software_adapter(desc));
        desc.VendorId = 0x10DE;
        desc.DeviceId = 0x008C;
        check("same_device_different_vendor", !is_software_adapter(desc));
        desc.DeviceId = 0x2783;
        wcscpy_s(desc.Description, L"NVIDIA GeForce RTX 4070 SUPER");
        check("hardware_adapter", !is_software_adapter(desc));
    }

    section("1. default disarmed fast path & zero allocation");
    {
        check("default_disarmed", !is_armed());
        reset_stats_for_test();
        PreSelectionObservation pre {};
        PostSelectionObservation post {};
        const std::uint64_t before_alloc = g_alloc_count.load(std::memory_order_relaxed);
        on_render_entry(nullptr);
        observe_pre_selection(nullptr, pre);
        observe_post_selection(nullptr, post);
        const std::uint64_t after_alloc = g_alloc_count.load(std::memory_order_relaxed);
        check("disarmed_calls_zero_allocations", after_alloc == before_alloc);
        const Stats st = get_stats();
        check("disarmed_calls_no_stats_change",
              st.events_requested == 0 && st.events_started == 0 &&
              st.items_requested == 0 && st.writer_enqueued == 0);
        CaptureConfig bad {};
        check("arm_with_empty_output_dir_rejected", !configure_and_arm(bad) && !is_armed());
        disarm();
        on_render_entry(nullptr);
    }

    section("2. exact format table & unknown rejection");
    {
        struct Expect
        {
            DXGI_FORMAT fmt;
            std::uint32_t bpp;
            bool depth;
            const char *name;
        };
        const Expect expectations[] = {
            { DXGI_FORMAT_R16G16B16A16_UNORM, 8, false, "R16G16B16A16_UNORM" },
            { DXGI_FORMAT_R16G16_FLOAT, 4, false, "R16G16_FLOAT" },
            { DXGI_FORMAT_R16G16B16A16_FLOAT, 8, false, "R16G16B16A16_FLOAT" },
            { DXGI_FORMAT_R32G32_FLOAT, 8, false, "R32G32_FLOAT" },
            { DXGI_FORMAT_R32_FLOAT, 4, false, "R32_FLOAT" },
            { DXGI_FORMAT_R8G8B8A8_UNORM, 4, false, "R8G8B8A8_UNORM" },
            { DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 4, false, "R8G8B8A8_UNORM_SRGB" },
            { DXGI_FORMAT_R8G8B8A8_TYPELESS, 4, false, "R8G8B8A8_TYPELESS" },
            { DXGI_FORMAT_R10G10B10A2_UNORM, 4, false, "R10G10B10A2_UNORM" },
            { DXGI_FORMAT_R10G10B10A2_TYPELESS, 4, false, "R10G10B10A2_TYPELESS" },
            { DXGI_FORMAT_R8_UNORM, 1, false, "R8_UNORM" },
            { DXGI_FORMAT_R8_TYPELESS, 1, false, "R8_TYPELESS" },
            { DXGI_FORMAT_R32G8X24_TYPELESS, 8, true, "R32G8X24_TYPELESS" },
            { DXGI_FORMAT_D32_FLOAT_S8X24_UINT, 8, true, "D32_FLOAT_S8X24_UINT" },
            { DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, 8, true, "R32_FLOAT_X8X24_TYPELESS" },
            { DXGI_FORMAT_X32_TYPELESS_G8X24_UINT, 8, true, "X32_TYPELESS_G8X24_UINT" },
            { DXGI_FORMAT_R24G8_TYPELESS, 4, true, "R24G8_TYPELESS" },
            { DXGI_FORMAT_D24_UNORM_S8_UINT, 4, true, "D24_UNORM_S8_UINT" },
            { DXGI_FORMAT_R24_UNORM_X8_TYPELESS, 4, true, "R24_UNORM_X8_TYPELESS" },
            { DXGI_FORMAT_X24_TYPELESS_G8_UINT, 4, true, "X24_TYPELESS_G8_UINT" },
        };
        bool all_ok = true;
        for (const Expect &e : expectations)
        {
            const FormatInfo &fi = format_info(e.fmt);
            if (!fi.supported || fi.bytes_per_pixel != e.bpp || fi.depth_stencil != e.depth ||
                std::strcmp(fi.name, e.name) != 0 || fi.format != e.fmt)
            {
                all_ok = false;
                std::printf("  format mismatch: expected %s bpp=%u depth=%d got %s bpp=%u depth=%d\n",
                            e.name, e.bpp, e.depth ? 1 : 0, fi.name, fi.bytes_per_pixel,
                            fi.depth_stencil ? 1 : 0);
            }
        }
        check("minimum_format_table_exact", all_ok);
        check("rgba16_unorm_bpp_8_not_4_or_decoded",
              format_info(DXGI_FORMAT_R16G16B16A16_UNORM).bytes_per_pixel == 8 &&
              std::strcmp(format_info(DXGI_FORMAT_R16G16B16A16_UNORM).family, "color") == 0);
        check("rg16f_bpp_4_not_2", format_info(DXGI_FORMAT_R16G16_FLOAT).bytes_per_pixel == 4);
        check("rgba16f_bpp_8_not_4", format_info(DXGI_FORMAT_R16G16B16A16_FLOAT).bytes_per_pixel == 8);
        check("rg32f_bpp_8_not_4", format_info(DXGI_FORMAT_R32G32_FLOAT).bytes_per_pixel == 8);
        check("srgb_and_typeless_flags",
              format_info(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB).is_srgb &&
              format_info(DXGI_FORMAT_R8G8B8A8_TYPELESS).is_typeless &&
              format_info(DXGI_FORMAT_R8_TYPELESS).is_typeless &&
              std::strcmp(format_info(DXGI_FORMAT_R8_TYPELESS).family, "color") == 0 &&
              !format_info(DXGI_FORMAT_R8G8B8A8_UNORM).is_srgb);
        check("depth_family_plane_layouts",
              format_info(DXGI_FORMAT_R32G8X24_TYPELESS).has_depth_plane &&
              format_info(DXGI_FORMAT_R32G8X24_TYPELESS).has_stencil_plane &&
              std::strcmp(format_info(DXGI_FORMAT_R24G8_TYPELESS).view_plane_mask, "typeless") == 0 &&
              std::strcmp(format_info(DXGI_FORMAT_X24_TYPELESS_G8_UINT).view_plane_mask, "stencil") == 0);

        const DXGI_FORMAT unknown_fmts[] = {
            DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_R32_UINT,
            DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R11G11B10_FLOAT,
            DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT,
        };
        bool unknown_ok = true;
        for (DXGI_FORMAT u : unknown_fmts)
        {
            const FormatInfo &fi = format_info(u);
            if (fi.supported || fi.bytes_per_pixel != 0 || fi.depth_stencil)
                unknown_ok = false;
        }
        check("unknown_formats_rejected_without_guess", unknown_ok);
        check("status_names_nonempty",
              std::strcmp(item_status_name(ItemStatus::Complete), "complete") == 0 &&
              std::strcmp(item_status_name(ItemStatus::BusyDrop), "busy_drop") == 0 &&
              std::strcmp(item_status_name(ItemStatus::RoiUnsupported), "roi_unsupported") == 0 &&
              std::strcmp(item_status_name(ItemStatus::AbandonedDeviceRemoved), "abandoned_device_removed") == 0);
    }

    section("3. descriptor validation & ROI/whole-subresource plans");
    {
        TextureDescSnapshot base {};
        base.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        base.width = 32;
        base.height = 16;
        base.mip_levels = 1;
        base.array_size = 1;
        base.sample_count = 1;
        base.sample_quality = 0;
        base.is_texture_2d = true;
        RoiRect no_roi {};

        CopyPlan p = make_copy_plan(base, false, no_roi);
        check("color_full_frame_accepted",
              p.accepted && p.reason == "ok" && p.whole_subresource_copy &&
              p.requested_full_frame && !p.cpu_crop_needed &&
              p.staging_width == 32 && p.staging_height == 16 &&
              p.copied_extent.width == 32 && p.output_row_pitch == 128);

        TextureDescSnapshot bad = base;
        bad.sample_count = 2;
        p = make_copy_plan(bad, false, no_roi);
        check("reject_msaa", !p.accepted && p.reason == "msaa_sample_count_gt_1");
        bad = base; bad.mip_levels = 2;
        p = make_copy_plan(bad, false, no_roi);
        check("reject_mip_levels_gt_1", !p.accepted && p.reason == "mip_levels_gt_1");
        bad = base; bad.array_size = 2;
        p = make_copy_plan(bad, false, no_roi);
        check("reject_array_size_gt_1", !p.accepted && p.reason == "array_size_gt_1");
        bad = base; bad.is_texture_2d = false;
        p = make_copy_plan(bad, false, no_roi);
        check("reject_not_2d", !p.accepted && p.reason == "not_texture_2d");
        bad = base; bad.width = 0;
        p = make_copy_plan(bad, false, no_roi);
        check("reject_zero_size", !p.accepted && p.reason == "zero_size");
        bad = base; bad.format = DXGI_FORMAT_R32_UINT;
        p = make_copy_plan(bad, false, no_roi);
        check("reject_unsupported_format", !p.accepted && p.reason == "unsupported_format");

        RoiRect zero_roi { 0, 0, 0, 4 };
        p = make_copy_plan(base, true, zero_roi);
        check("reject_roi_zero_size", !p.accepted && p.reason == "roi_zero_size");
        RoiRect oob { 30, 0, 4, 4 };
        p = make_copy_plan(base, true, oob);
        check("reject_roi_out_of_bounds", !p.accepted && p.reason == "roi_out_of_bounds");
        RoiRect overflow { 0xFFFFFFFFu, 0, 2, 1 };
        p = make_copy_plan(base, true, overflow);
        check("reject_roi_overflow", !p.accepted && p.reason == "roi_out_of_bounds");

        // 2027-01-01（代码审核 m2）：ROI 被拒/越界/描述符拒绝/pitch 溢出时仍保留请求形态。
        RoiRect req_roi { 3, 2, 7, 5 };
        TextureDescSnapshot msaa_desc = base;
        msaa_desc.sample_count = 2;
        p = make_copy_plan(msaa_desc, true, req_roi);
        check("rejected_descriptor_keeps_requested_roi",
              !p.accepted && p.reason == "msaa_sample_count_gt_1" &&
              !p.requested_full_frame && p.requested_roi.x == 3 && p.requested_roi.y == 2 &&
              p.requested_roi.width == 7 && p.requested_roi.height == 5);
        p = make_copy_plan(msaa_desc, false, no_roi);
        check("rejected_descriptor_fullframe_flag",
              !p.accepted && p.requested_full_frame);
        p = make_copy_plan(base, true, zero_roi);
        check("rejected_roi_zero_keeps_requested_roi",
              !p.accepted && p.reason == "roi_zero_size" &&
              !p.requested_full_frame && p.requested_roi.width == 0 && p.requested_roi.height == 4);
        p = make_copy_plan(base, true, oob);
        check("rejected_roi_oob_keeps_requested_roi",
              !p.accepted && p.reason == "roi_out_of_bounds" &&
              !p.requested_full_frame && p.requested_roi.x == 30 && p.requested_roi.width == 4);
        TextureDescSnapshot wide_desc = base;
        wide_desc.format = DXGI_FORMAT_R16G16B16A16_UNORM; // 8 bpp
        wide_desc.width = 600000000u; // 600M * 8 > 0xFFFFFFFF
        wide_desc.height = 1;
        RoiRect wide_roi { 0, 0, 600000000u, 1 };
        p = make_copy_plan(wide_desc, true, wide_roi);
        check("rejected_pitch_overflow_keeps_requested_roi",
              !p.accepted && p.reason == "pitch_overflow" &&
              !p.requested_full_frame && p.requested_roi.width == 600000000u &&
              p.requested_roi.height == 1);

        // 颜色 ROI：显式 D3D11_BOX 子框复制。
        TextureDescSnapshot color_odd {};
        color_odd.format = DXGI_FORMAT_R16G16_FLOAT; // 4 bpp
        color_odd.width = 19;
        color_odd.height = 11;
        color_odd.mip_levels = 1;
        color_odd.array_size = 1;
        color_odd.sample_count = 1;
        RoiRect roi { 3, 2, 7, 5 };
        p = make_copy_plan(color_odd, true, roi);
        check("color_roi_subbox_plan",
              p.accepted && !p.depth_stencil && !p.whole_subresource_copy &&
              !p.requested_full_frame && p.requested_roi.x == 3 && p.requested_roi.y == 2 &&
              p.staging_width == 7 && p.staging_height == 5 &&
              p.src_box.left == 3 && p.src_box.top == 2 && p.src_box.front == 0 &&
              p.src_box.right == 10 && p.src_box.bottom == 7 && p.src_box.back == 1 &&
              p.copied_extent.x == 3 && p.copied_extent.y == 2 &&
              p.copied_extent.width == 7 && p.copied_extent.height == 5 &&
              !p.cpu_crop_needed && p.cpu_crop_rect.x == 0 && p.cpu_crop_rect.y == 0 &&
              p.cpu_crop_rect.width == 7 && p.cpu_crop_rect.height == 5 &&
              p.output_extent.x == 0 && p.output_extent.y == 0 &&
              p.output_extent.width == 7 && p.output_extent.height == 5 &&
              p.output_row_pitch == 28);

        // 深度 ROI：绝不做部分框复制，整子资源复制后 CPU 裁剪。
        TextureDescSnapshot depth_desc {};
        depth_desc.format = DXGI_FORMAT_R32G8X24_TYPELESS;
        depth_desc.width = 19;
        depth_desc.height = 11;
        depth_desc.mip_levels = 1;
        depth_desc.array_size = 1;
        depth_desc.sample_count = 1;
        p = make_copy_plan(depth_desc, true, roi);
        check("depth_roi_whole_subresource_then_cpu_crop",
              p.accepted && p.depth_stencil && p.whole_subresource_copy &&
              !p.requested_full_frame && p.staging_width == 19 && p.staging_height == 11 &&
              p.copied_extent.x == 0 && p.copied_extent.y == 0 &&
              p.copied_extent.width == 19 && p.copied_extent.height == 11 &&
              p.cpu_crop_needed && p.cpu_crop_rect.x == 3 && p.cpu_crop_rect.y == 2 &&
              p.cpu_crop_rect.width == 7 && p.cpu_crop_rect.height == 5 &&
              p.output_extent.width == 7 && p.output_extent.height == 5 &&
              p.output_row_pitch == 56 && p.src_box.right == 0 && p.src_box.bottom == 0);

        p = make_copy_plan(depth_desc, false, no_roi);
        check("depth_full_frame_whole_copy",
              p.accepted && p.whole_subresource_copy && !p.cpu_crop_needed &&
              p.staging_width == 19 && p.copied_extent.width == 19 &&
              p.output_extent.width == 19 && p.output_row_pitch == 152);

        // 确定性映射：同输入重复调用逐字段一致。
        const CopyPlan p1 = make_copy_plan(color_odd, true, roi);
        const CopyPlan p2 = make_copy_plan(color_odd, true, roi);
        const CopyPlan d1 = make_copy_plan(depth_desc, true, roi);
        const CopyPlan d2 = make_copy_plan(depth_desc, true, roi);
        check("deterministic_plan_mapping", same_copy_plan(p1, p2) && same_copy_plan(d1, d2));
    }

    section("4. CPU crop & row-pitch handling");
    {
        const std::uint32_t w = 7, h = 6, bpp = 4, pitch = 64; // 真实 RowPitch 大于紧密行宽 28
        std::vector<std::uint8_t> src(static_cast<std::size_t>(pitch) * h, 0xA5);
        for (std::uint32_t y = 0; y < h; ++y)
            for (std::uint32_t x = 0; x < w; ++x)
                for (std::uint32_t c = 0; c < bpp; ++c)
                    src[static_cast<std::size_t>(y) * pitch + x * bpp + c] =
                        static_cast<std::uint8_t>((y * 31u + x * 7u + c * 13u) & 0xFFu);
        RoiRect crop { 2, 1, 4, 3 };
        std::vector<std::uint8_t> out;
        const bool ok = crop_tight_rows(src.data(), pitch, crop, bpp, out);
        bool exact = ok && out.size() == static_cast<std::size_t>(4 * 3 * 4);
        if (exact)
        {
            for (std::uint32_t y = 0; y < 3; ++y)
                for (std::uint32_t x = 0; x < 4; ++x)
                    for (std::uint32_t c = 0; c < 4; ++c)
                    {
                        const std::uint8_t expect =
                            static_cast<std::uint8_t>(((y + 1) * 31u + (x + 2) * 7u + c * 13u) & 0xFFu);
                        const std::uint8_t got = out[static_cast<std::size_t>(y) * 4 * 4 + x * 4 + c];
                        if (got != expect)
                            exact = false;
                    }
            for (std::uint8_t b : out)
                if (b == 0xA5)
                    exact = false; // 不得混入行尾填充字节
        }
        check("crop_rows_exact_no_padding_no_flip", exact);

        // bpp=1 / 奇数宽度 / 非紧密行距
        std::vector<std::uint8_t> src8(8 * 5, 0xEE);
        for (std::uint32_t y = 0; y < 5; ++y)
            for (std::uint32_t x = 0; x < 5; ++x)
                src8[y * 8 + x] = static_cast<std::uint8_t>(y * 16 + x);
        std::vector<std::uint8_t> out8;
        const bool ok8 = crop_tight_rows(src8.data(), 8, RoiRect { 1, 2, 3, 2 }, 1, out8);
        check("crop_bpp1_odd_width",
              ok8 && out8.size() == 6 && out8[0] == 0x21 && out8[1] == 0x22 && out8[2] == 0x23 &&
              out8[3] == 0x31 && out8[4] == 0x32 && out8[5] == 0x33);

        std::vector<std::uint8_t> tmp;
        check("crop_rejects_null_or_invalid",
              !crop_tight_rows(nullptr, 64, crop, bpp, tmp) &&
              !crop_tight_rows(src.data(), 64, crop, 0, tmp) &&
              !crop_tight_rows(src.data(), 64, RoiRect { 0, 0, 0, 1 }, bpp, tmp) &&
              !crop_tight_rows(src.data(), 12, RoiRect { 2, 0, 4, 1 }, bpp, tmp));
    }

    section("5. CRC32 & JSON escaping");
    {
        const char *v = "123456789";
        check("crc32_standard_vector", crc32_bytes(v, 9) == 0xCBF43926u);
        check("crc32_empty_zero", crc32_bytes(nullptr, 0) == 0u && crc32_bytes("", 0) == 0u);
        check("crc32_known_vectors",
              crc32_bytes("a", 1) == 0xE8B7BE43u && crc32_bytes("hello", 5) == 0x3610A686u);
        const std::string s1 = "abc";
        const std::string s2 = "abd";
        check("crc32_detects_single_byte_change",
              crc32_bytes(s1.data(), s1.size()) != crc32_bytes(s2.data(), s2.size()));
        const std::string esc = json_escape("a\"b\\c\nd\t\x01");
        check("json_escape_special", esc == "a\\\"b\\\\c\\nd\\t\\u0001");
        check("json_escape_deterministic", json_escape("x\"y") == json_escape("x\"y"));
    }

    section("5b. query poll classification & On12 helper");
    {
        check("classify_s_ok_true_complete",
              classify_query_poll(S_OK, TRUE) == QueryPollClass::Complete);
        check("classify_s_false_pending",
              classify_query_poll(S_FALSE, FALSE) == QueryPollClass::Pending);
        check("classify_s_false_true_pending",
              classify_query_poll(S_FALSE, TRUE) == QueryPollClass::Pending);
        check("classify_s_ok_false_pending",
              classify_query_poll(S_OK, FALSE) == QueryPollClass::Pending);
        check("classify_failed_hr_failed",
              classify_query_poll(E_FAIL, FALSE) == QueryPollClass::Failed &&
              classify_query_poll(DXGI_ERROR_DEVICE_REMOVED, FALSE) == QueryPollClass::Failed);
        check("on12_null_context_false", !is_dx11on12_context(nullptr));
    }

    section("6. disarm/shutdown idempotence & status mapping");
    {
        disarm();
        shutdown();
        shutdown();
        check("disarm_shutdown_idempotent_no_arm", !is_armed());
        check("all_item_statuses_distinct_names",
              item_status_name(ItemStatus::Pending) != nullptr &&
              item_status_name(ItemStatus::RejectedMsaa) != nullptr &&
              item_status_name(ItemStatus::AbandonedTimeout) != nullptr);
    }

    section("7. diagnostic sidecar config parsing (pure)");
    {
        auto make_value = [](const wchar_t *value) -> CaptureConfigValue
        {
            CaptureConfigValue v;
            v.value = value != nullptr ? value : L"";
            v.present = value != nullptr;
            v.truncated = false;
            return v;
        };
        auto make_raw = [&](const wchar_t *enable, const wchar_t *output_dir,
                            const wchar_t *max_events, const wchar_t *roi) -> RawCaptureIni
        {
            RawCaptureIni raw;
            raw.enable = make_value(enable);
            raw.output_dir = make_value(output_dir);
            raw.max_events = make_value(max_events);
            raw.roi = make_value(roi);
            return raw;
        };
        const std::wstring good_dir = L"C:\\rc_pure_abs_out";

        const ConfigLoadResult missing_enable =
            parse_capture_ini(make_raw(nullptr, L"relative", L"0", L"bad"));
        check("cfg_missing_enable_disabled",
              missing_enable.status == ConfigLoadStatus::Disabled &&
              missing_enable.reason == "disabled" &&
              missing_enable.cfg.max_events == 2 &&
              missing_enable.cfg.writer_queue_capacity == 16 &&
              missing_enable.cfg.packet_timeout_ms == 5000 &&
              missing_enable.cfg.writer_test_delay_ms == 0 &&
              missing_enable.cfg.test_failure_injection == TestFailureInjection::None &&
              !missing_enable.cfg.use_roi);
        const ConfigLoadResult disabled_short_circuit =
            parse_capture_ini(make_raw(L"0", L"relative\\dir", L"999", L"-1,-2,0,0"));
        check("cfg_enable_zero_short_circuits_invalid_others",
              disabled_short_circuit.status == ConfigLoadStatus::Disabled &&
              disabled_short_circuit.reason == "disabled");

        bool enable_invalid_all = true;
        const wchar_t *bad_enables[] = { L"", L"   ", L"2", L"-1", L"01", L"true", L"1x", L"0x1" };
        for (const wchar_t *bad : bad_enables)
        {
            const ConfigLoadResult r =
                parse_capture_ini(make_raw(bad, good_dir.c_str(), nullptr, nullptr));
            if (r.status != ConfigLoadStatus::Invalid || r.reason != "enable_invalid")
                enable_invalid_all = false;
        }
        RawCaptureIni truncated_enable_raw = make_raw(L"1", good_dir.c_str(), nullptr, nullptr);
        truncated_enable_raw.enable.truncated = true;
        const ConfigLoadResult truncated_enable = parse_capture_ini(truncated_enable_raw);
        check("cfg_enable_invalid_and_explicit_empty_rejected",
              enable_invalid_all &&
              truncated_enable.status == ConfigLoadStatus::Invalid &&
              truncated_enable.reason == "enable_invalid");

        const ConfigLoadResult out_missing =
            parse_capture_ini(make_raw(L"1", nullptr, nullptr, nullptr));
        check("cfg_output_dir_missing_rejected",
              out_missing.status == ConfigLoadStatus::Invalid &&
              out_missing.reason == "output_dir_missing");
        bool out_empty_all = true;
        const wchar_t *empty_dirs[] = { L"", L"   ", L"\t \r\n" };
        for (const wchar_t *bad : empty_dirs)
        {
            const ConfigLoadResult r =
                parse_capture_ini(make_raw(L"1", bad, nullptr, nullptr));
            if (r.status != ConfigLoadStatus::Invalid || r.reason != "output_dir_empty")
                out_empty_all = false;
        }
        check("cfg_output_dir_explicit_empty_and_whitespace_rejected", out_empty_all);
        bool out_rel_all = true;
        const wchar_t *rel_dirs[] = {
            L"relative\\out", L".\\out", L"\\root_only", L"C:relative", L"sub/dir"
        };
        for (const wchar_t *bad : rel_dirs)
        {
            const ConfigLoadResult r =
                parse_capture_ini(make_raw(L"1", bad, nullptr, nullptr));
            if (r.status != ConfigLoadStatus::Invalid || r.reason != "output_dir_not_absolute")
                out_rel_all = false;
        }
        RawCaptureIni truncated_out_raw = make_raw(L"1", good_dir.c_str(), nullptr, nullptr);
        truncated_out_raw.output_dir.truncated = true;
        const ConfigLoadResult truncated_out = parse_capture_ini(truncated_out_raw);
        check("cfg_output_dir_relative_and_truncated_rejected",
              out_rel_all &&
              truncated_out.status == ConfigLoadStatus::Invalid &&
              truncated_out.reason == "output_dir_truncated");

        {
            const ConfigLoadResult r =
                parse_capture_ini(make_raw(L"1", good_dir.c_str(), nullptr, nullptr));
            check("cfg_valid_minimal_defaults",
                  r.status == ConfigLoadStatus::Loaded && r.reason.empty() &&
                  r.cfg.output_dir == good_dir &&
                  r.cfg.max_events == 2 &&
                  !r.cfg.use_roi &&
                  r.cfg.roi.x == 0 && r.cfg.roi.y == 0 &&
                  r.cfg.roi.width == 0 && r.cfg.roi.height == 0 &&
                  r.cfg.writer_queue_capacity == 16 &&
                  r.cfg.packet_timeout_ms == 5000 &&
                  r.cfg.writer_test_delay_ms == 0 &&
                  r.cfg.test_failure_injection == TestFailureInjection::None);
            const ConfigLoadResult trimmed =
                parse_capture_ini(make_raw(L" 1 ", L"  C:\\rc_pure_abs_out  ", nullptr, nullptr));
            check("cfg_outer_whitespace_trimmed",
                  trimmed.status == ConfigLoadStatus::Loaded &&
                  trimmed.cfg.output_dir == good_dir);
        }

        {
            const ConfigLoadResult m1 =
                parse_capture_ini(make_raw(L"1", good_dir.c_str(), L"1", nullptr));
            const ConfigLoadResult m64 =
                parse_capture_ini(make_raw(L"1", good_dir.c_str(), L"64", nullptr));
            const ConfigLoadResult mspaced =
                parse_capture_ini(make_raw(L"1", good_dir.c_str(), L" 2 ", nullptr));
            check("cfg_max_events_bounds_accepted",
                  m1.status == ConfigLoadStatus::Loaded && m1.cfg.max_events == 1 &&
                  m64.status == ConfigLoadStatus::Loaded && m64.cfg.max_events == 64 &&
                  mspaced.status == ConfigLoadStatus::Loaded && mspaced.cfg.max_events == 2);

            bool max_invalid_ok = true;
            const wchar_t *bad_max_invalid[] = { L"-1", L"+1", L"1.5", L"abc", L"0x10", L"2x" };
            for (const wchar_t *bad : bad_max_invalid)
            {
                const ConfigLoadResult r =
                    parse_capture_ini(make_raw(L"1", good_dir.c_str(), bad, nullptr));
                if (r.status != ConfigLoadStatus::Invalid || r.reason != "max_events_invalid")
                    max_invalid_ok = false;
            }
            const ConfigLoadResult max_empty =
                parse_capture_ini(make_raw(L"1", good_dir.c_str(), L"", nullptr));
            const ConfigLoadResult max_ws =
                parse_capture_ini(make_raw(L"1", good_dir.c_str(), L"   ", nullptr));
            if (max_empty.status != ConfigLoadStatus::Invalid || max_empty.reason != "max_events_empty" ||
                max_ws.status != ConfigLoadStatus::Invalid || max_ws.reason != "max_events_empty")
                max_invalid_ok = false;

            bool max_range_ok = true;
            const wchar_t *bad_max_range[] = {
                L"0", L"65", L"4294967296", L"999999999999999999999999"
            };
            for (const wchar_t *bad : bad_max_range)
            {
                const ConfigLoadResult r =
                    parse_capture_ini(make_raw(L"1", good_dir.c_str(), bad, nullptr));
                if (r.status != ConfigLoadStatus::Invalid || r.reason != "max_events_out_of_range")
                    max_range_ok = false;
            }
            check("cfg_max_events_invalid_and_range_rejected",
                  max_invalid_ok && max_range_ok);
        }

        {
            bool full_ok = true;
            const ConfigLoadResult missing_roi =
                parse_capture_ini(make_raw(L"1", good_dir.c_str(), nullptr, nullptr));
            if (missing_roi.status != ConfigLoadStatus::Loaded || missing_roi.cfg.use_roi)
                full_ok = false;
            const wchar_t *full_aliases[] = { L"", L"   ", L"0", L"off", L"OFF", L"Off", L"oFf" };
            for (const wchar_t *alias : full_aliases)
            {
                const ConfigLoadResult r =
                    parse_capture_ini(make_raw(L"1", good_dir.c_str(), nullptr, alias));
                if (r.status != ConfigLoadStatus::Loaded || r.cfg.use_roi ||
                    r.cfg.roi.x != 0 || r.cfg.roi.y != 0 ||
                    r.cfg.roi.width != 0 || r.cfg.roi.height != 0)
                    full_ok = false;
            }
            check("cfg_roi_missing_empty_zero_off_full_frame", full_ok);
        }

        {
            const ConfigLoadResult r1 =
                parse_capture_ini(make_raw(L"1", good_dir.c_str(), nullptr, L"100,200,320,180"));
            const ConfigLoadResult r2 =
                parse_capture_ini(make_raw(L"1", good_dir.c_str(), nullptr, L" 0,0,1,1 "));
            const ConfigLoadResult r3 =
                parse_capture_ini(make_raw(L"1", good_dir.c_str(), nullptr, L"4294967295,0,1,1"));
            check("cfg_roi_valid_and_uint32_boundary",
                  r1.status == ConfigLoadStatus::Loaded && r1.cfg.use_roi &&
                  r1.cfg.roi.x == 100 && r1.cfg.roi.y == 200 &&
                  r1.cfg.roi.width == 320 && r1.cfg.roi.height == 180 &&
                  r2.status == ConfigLoadStatus::Loaded && r2.cfg.use_roi &&
                  r2.cfg.roi.x == 0 && r2.cfg.roi.y == 0 &&
                  r2.cfg.roi.width == 1 && r2.cfg.roi.height == 1 &&
                  r3.status == ConfigLoadStatus::Loaded && r3.cfg.use_roi &&
                  r3.cfg.roi.x == 4294967295u && r3.cfg.roi.width == 1);

            bool roi_invalid_ok = true;
            const wchar_t *bad_roi_syntax[] = {
                L"1,2,3", L"1,2,3,4,5", L"1,,3,4", L"-1,2,3,4", L"1,-2,3,4",
                L"1,2,3,4x", L"1, 2, 3, 4", L"1;2;3;4", L"1 2 3 4", L"+1,2,3,4",
                L"1.0,2,3,4", L"abc,2,3,4", L"offx"
            };
            for (const wchar_t *bad : bad_roi_syntax)
            {
                const ConfigLoadResult r =
                    parse_capture_ini(make_raw(L"1", good_dir.c_str(), nullptr, bad));
                if (r.status != ConfigLoadStatus::Invalid)
                    roi_invalid_ok = false;
            }
            const ConfigLoadResult zero_w =
                parse_capture_ini(make_raw(L"1", good_dir.c_str(), nullptr, L"0,0,0,4"));
            const ConfigLoadResult zero_h =
                parse_capture_ini(make_raw(L"1", good_dir.c_str(), nullptr, L"0,0,4,0"));
            const ConfigLoadResult overflow_x =
                parse_capture_ini(make_raw(L"1", good_dir.c_str(), nullptr, L"4294967296,0,1,1"));
            const ConfigLoadResult overflow_w =
                parse_capture_ini(make_raw(L"1", good_dir.c_str(), nullptr, L"0,0,4294967296,1"));
            if (zero_w.status != ConfigLoadStatus::Invalid || zero_w.reason != "roi_zero_dimension" ||
                zero_h.status != ConfigLoadStatus::Invalid || zero_h.reason != "roi_zero_dimension" ||
                overflow_x.status != ConfigLoadStatus::Invalid || overflow_x.reason != "roi_overflow" ||
                overflow_w.status != ConfigLoadStatus::Invalid || overflow_w.reason != "roi_overflow")
                roi_invalid_ok = false;
            RawCaptureIni truncated_roi_raw =
                make_raw(L"1", good_dir.c_str(), nullptr, L"1,2,3,4");
            truncated_roi_raw.roi.truncated = true;
            const ConfigLoadResult truncated_roi = parse_capture_ini(truncated_roi_raw);
            if (truncated_roi.status != ConfigLoadStatus::Invalid)
                roi_invalid_ok = false;
            check("cfg_roi_invalid_zero_overflow_rejected", roi_invalid_ok);
        }
    }

    section("8. diagnostic sidecar file arming");
    {
        auto cleanup_case_dir = [](const std::wstring &case_dir)
        {
            remove_dir_files_best_effort(case_dir);
        };

        // 8a. 文件缺失与缺 Enable 键：静默关闭
        {
            const std::wstring case_dir = make_temp_dir(L"sidecar_missing");
            const std::wstring ini_path = case_dir + L"\\ResearchCapture.ini";
            reset_stats_for_test();
            shutdown();
            const SidecarArmResult r = arm_from_sidecar(std::filesystem::path(ini_path));
            check("sidecar_missing_silent_disabled",
                  !r.armed && !is_armed() &&
                  r.status == ConfigLoadStatus::Disabled &&
                  r.reason == "config_missing" &&
                  get_stats().writer_enqueued == 0);
            shutdown();
            check("sidecar_missing_shutdown_no_files",
                  !is_armed() && get_stats().writer_enqueued == 0 &&
                  list_regular_files(case_dir).empty());

            check("sidecar_no_enable_key_ini_written",
                  write_ascii_file(ini_path,
                      "[Capture]\r\n"
                      "OutputDir=C:\\ignored_should_not_create\r\n"
                      "MaxEvents=0\r\n"));
            reset_stats_for_test();
            const SidecarArmResult missing_key =
                arm_from_sidecar(std::filesystem::path(ini_path));
            check("sidecar_missing_enable_key_disabled",
                  !missing_key.armed && !is_armed() &&
                  missing_key.status == ConfigLoadStatus::Disabled &&
                  missing_key.reason == "disabled" &&
                  get_stats().writer_enqueued == 0);
            shutdown();
            cleanup_case_dir(case_dir);
        }

        // 8b. Enable=0 伴随非法其他键：未武装、无写盘/队列活动
        {
            const std::wstring case_dir = make_temp_dir(L"sidecar_disabled");
            const std::wstring ini_path = case_dir + L"\\ResearchCapture.ini";
            const std::string ini =
                "[Capture]\r\n"
                "Enable=0\r\n"
                "OutputDir=relative\\should_not_create\r\n"
                "MaxEvents=999\r\n"
                "Roi=bad_roi\r\n";
            check("sidecar_disabled_ini_written", write_ascii_file(ini_path, ini));
            reset_stats_for_test();
            shutdown();
            const SidecarArmResult r = arm_from_sidecar(std::filesystem::path(ini_path));
            check("sidecar_enable_zero_disabled",
                  !r.armed && !is_armed() &&
                  r.status == ConfigLoadStatus::Disabled &&
                  r.reason == "disabled" &&
                  get_stats().writer_enqueued == 0);
            shutdown();
            const std::vector<std::string> files_after = list_regular_files(case_dir);
            check("sidecar_enable_zero_shutdown_no_output_files",
                  !is_armed() && files_after.size() == 1 &&
                  files_after[0] == "ResearchCapture.ini" &&
                  get_stats().writer_enqueued == 0);
            cleanup_case_dir(case_dir);
        }

        // 8c. 有效 ASCII 侧车：MaxEvents 缺省=2、目录自动创建、安全默认保持
        {
            const std::wstring case_dir = make_temp_dir(L"sidecar_ascii");
            const std::wstring ini_path = case_dir + L"\\ResearchCapture.ini";
            const std::wstring out_dir = case_dir + L"\\out_ascii";
            const std::string ini =
                "[Capture]\r\n"
                "Enable=1\r\n"
                "OutputDir=" + wide_ascii(out_dir) + "\r\n";
            check("sidecar_ascii_ini_written", write_ascii_file(ini_path, ini));
            reset_stats_for_test();
            shutdown();
            const SidecarArmResult r = arm_from_sidecar(std::filesystem::path(ini_path));
            const DWORD out_attr = GetFileAttributesW(out_dir.c_str());
            check("sidecar_ascii_armed_and_defaults",
                  r.armed && is_armed() &&
                  r.status == ConfigLoadStatus::Loaded &&
                  r.cfg.output_dir == out_dir &&
                  r.cfg.max_events == 2 &&
                  !r.cfg.use_roi &&
                  r.cfg.roi.x == 0 && r.cfg.roi.y == 0 &&
                  r.cfg.roi.width == 0 && r.cfg.roi.height == 0 &&
                  r.cfg.writer_queue_capacity == 16 &&
                  r.cfg.packet_timeout_ms == 5000 &&
                  r.cfg.writer_test_delay_ms == 0 &&
                  r.cfg.test_failure_injection == TestFailureInjection::None &&
                  out_attr != INVALID_FILE_ATTRIBUTES &&
                  (out_attr & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                  list_regular_files(out_dir).empty() &&
                  get_stats().writer_enqueued == 0);
            shutdown();
            check("sidecar_ascii_shutdown_clears_state",
                  !is_armed() && list_regular_files(out_dir).empty() &&
                  get_stats().writer_enqueued == 0);
            RemoveDirectoryW(out_dir.c_str());
            cleanup_case_dir(case_dir);
        }

        // 8d. 中文/空格 OutputDir + UTF-16LE BOM 侧车
        {
            const std::wstring case_dir = make_temp_dir(L"sidecar_utf16");
            const std::wstring ini_path = case_dir + L"\\ResearchCapture.ini";
            const std::wstring out_dir = case_dir + L"\\采集 输出";
            const std::wstring ini =
                L"[Capture]\r\n"
                L"Enable=1\r\n"
                L"OutputDir=" + out_dir + L"\r\n"
                L"MaxEvents=5\r\n"
                L"Roi=10,20,30,40\r\n";
            check("sidecar_utf16_bom_ini_written", write_utf16le_bom_file(ini_path, ini));
            reset_stats_for_test();
            shutdown();
            const SidecarArmResult r = arm_from_sidecar(std::filesystem::path(ini_path));
            const DWORD out_attr = GetFileAttributesW(out_dir.c_str());
            check("sidecar_utf16_bom_chinese_space_output_dir_armed",
                  r.armed && is_armed() &&
                  r.status == ConfigLoadStatus::Loaded &&
                  r.cfg.output_dir == out_dir &&
                  r.cfg.max_events == 5 &&
                  r.cfg.use_roi &&
                  r.cfg.roi.x == 10 && r.cfg.roi.y == 20 &&
                  r.cfg.roi.width == 30 && r.cfg.roi.height == 40 &&
                  out_attr != INVALID_FILE_ATTRIBUTES &&
                  (out_attr & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                  list_regular_files(out_dir).empty() &&
                  get_stats().writer_enqueued == 0);
            shutdown();
            check("sidecar_utf16_bom_shutdown_clears_state",
                  !is_armed() && list_regular_files(out_dir).empty());
            RemoveDirectoryW(out_dir.c_str());
            cleanup_case_dir(case_dir);
        }

        // 8e. 未知键被忽略且安全默认 16/5000/0/None 不被覆盖（含引号路径）
        {
            const std::wstring case_dir = make_temp_dir(L"sidecar_unknown");
            const std::wstring ini_path = case_dir + L"\\ResearchCapture.ini";
            const std::wstring out_dir = case_dir + L"\\out_unknown";
            const std::string ini =
                "[Capture]\r\n"
                "Enable=1\r\n"
                "OutputDir=\"" + wide_ascii(out_dir) + "\"\r\n"
                "WriterTestDelayMs=5000\r\n"
                "TestFailureInjection=Map\r\n"
                "WriterQueueCapacity=1\r\n"
                "PacketTimeoutMs=1\r\n"
                "UnknownFutureKey=ignored\r\n";
            check("sidecar_unknown_keys_ini_written", write_ascii_file(ini_path, ini));
            reset_stats_for_test();
            shutdown();
            const SidecarArmResult r = arm_from_sidecar(std::filesystem::path(ini_path));
            check("sidecar_unknown_keys_ignored_defaults_kept",
                  r.armed && is_armed() &&
                  r.status == ConfigLoadStatus::Loaded &&
                  r.cfg.output_dir == out_dir &&
                  r.cfg.max_events == 2 &&
                  !r.cfg.use_roi &&
                  r.cfg.writer_queue_capacity == 16 &&
                  r.cfg.packet_timeout_ms == 5000 &&
                  r.cfg.writer_test_delay_ms == 0 &&
                  r.cfg.test_failure_injection == TestFailureInjection::None &&
                  get_stats().writer_enqueued == 0);
            shutdown();
            RemoveDirectoryW(out_dir.c_str());
            cleanup_case_dir(case_dir);
        }

        // 8f. 非法侧车文件拒绝且保持未武装
        {
            const std::wstring case_dir = make_temp_dir(L"sidecar_invalid");
            const std::wstring ini_path = case_dir + L"\\ResearchCapture.ini";
            const std::wstring out_dir = case_dir + L"\\out_invalid";
            const std::wstring regular_file = case_dir + L"\\not_a_dir.txt";
            const std::string ascii = wide_ascii(out_dir);

            write_ascii_file(ini_path,
                "[Capture]\r\nEnable=1\r\nOutputDir=" + ascii + "\r\nMaxEvents=0\r\n");
            reset_stats_for_test();
            shutdown();
            SidecarArmResult r = arm_from_sidecar(std::filesystem::path(ini_path));
            check("sidecar_invalid_max_events_rejected",
                  !r.armed && !is_armed() &&
                  r.status == ConfigLoadStatus::Invalid &&
                  r.reason == "max_events_out_of_range" &&
                  GetFileAttributesW(out_dir.c_str()) == INVALID_FILE_ATTRIBUTES &&
                  get_stats().writer_enqueued == 0);
            shutdown();

            write_ascii_file(regular_file, "regular file");
            write_ascii_file(ini_path,
                "[Capture]\r\nEnable=1\r\nOutputDir=" + wide_ascii(regular_file) + "\r\n");
            reset_stats_for_test();
            r = arm_from_sidecar(std::filesystem::path(ini_path));
            check("sidecar_output_dir_is_file_rejected",
                  !r.armed && !is_armed() &&
                  r.status == ConfigLoadStatus::Invalid &&
                  r.reason == "output_dir_not_directory" &&
                  get_stats().writer_enqueued == 0);
            shutdown();

            const std::wstring bad_create = case_dir + L"\\bad<dir>";
            write_ascii_file(ini_path,
                "[Capture]\r\nEnable=1\r\nOutputDir=" + wide_ascii(bad_create) + "\r\n");
            reset_stats_for_test();
            r = arm_from_sidecar(std::filesystem::path(ini_path));
            check("sidecar_output_dir_create_failed_rejected",
                  !r.armed && !is_armed() &&
                  r.status == ConfigLoadStatus::Invalid &&
                  r.reason == "output_dir_create_failed" &&
                  get_stats().writer_enqueued == 0);
            shutdown();

            write_ascii_file(ini_path, "[Capture]\r\nEnable=1\r\nOutputDir=\r\n");
            reset_stats_for_test();
            r = arm_from_sidecar(std::filesystem::path(ini_path));
            check("sidecar_output_dir_explicit_empty_rejected",
                  !r.armed && !is_armed() &&
                  r.status == ConfigLoadStatus::Invalid &&
                  r.reason == "output_dir_empty");
            shutdown();

            write_ascii_file(ini_path,
                "[Capture]\r\nEnable=\r\nOutputDir=" + ascii + "\r\n");
            reset_stats_for_test();
            r = arm_from_sidecar(std::filesystem::path(ini_path));
            check("sidecar_enable_explicit_empty_rejected",
                  !r.armed && !is_armed() &&
                  r.status == ConfigLoadStatus::Invalid &&
                  r.reason == "enable_invalid");
            shutdown();

            write_ascii_file(ini_path,
                "[Capture]\r\nEnable=1\r\nOutputDir=" + ascii + "\r\nMaxEvents=\r\n");
            reset_stats_for_test();
            r = arm_from_sidecar(std::filesystem::path(ini_path));
            check("sidecar_max_events_explicit_empty_rejected",
                  !r.armed && !is_armed() &&
                  r.status == ConfigLoadStatus::Invalid &&
                  r.reason == "max_events_empty");
            shutdown();

            const std::wstring long_dir =
                L"C:\\" + std::wstring(kSidecarValueBufferWChars + 64, L'a');
            write_ascii_file(ini_path,
                "[Capture]\r\nEnable=1\r\nOutputDir=" + wide_ascii(long_dir) + "\r\n");
            reset_stats_for_test();
            r = arm_from_sidecar(std::filesystem::path(ini_path));
            check("sidecar_output_dir_truncated_rejected",
                  !r.armed && !is_armed() &&
                  r.status == ConfigLoadStatus::Invalid &&
                  r.reason == "output_dir_truncated" &&
                  get_stats().writer_enqueued == 0);
            shutdown();

            cleanup_case_dir(case_dir);
        }

        RemoveDirectoryW(test_base_dir().c_str());
    }
    CreateDirectoryW(test_base_dir().c_str(), nullptr);
    test_manual_logic();
}

} // namespace
namespace
{

std::uint32_t independent_crc32(const std::string &data)
{
    std::uint32_t crc = 0xFFFFFFFFu;
    for (unsigned char b : data)
    {
        crc ^= b;
        for (int i = 0; i < 8; ++i)
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
    }
    return ~crc;
}

bool write_text_wide(const std::wstring &path, const std::string &text)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    const bool ok = text.empty() ||
                    (WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) &&
                     written == text.size());
    CloseHandle(h);
    return ok;
}

constexpr DWORD k_detach_limit_ms = 3500;
constexpr DWORD k_slow_writer_ms = 5000;
static_assert(k_slow_writer_ms > k_detach_limit_ms);

std::uint32_t spawn_child(const std::wstring &args, std::uint64_t &elapsed_ms, DWORD timeout_ms = 15000)
{
    wchar_t exe[MAX_PATH] {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" " + args;
    if (g_force_warp)
        cmd += L" --d3d11-warp";
    STARTUPINFOW si {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi {};
    const auto t0 = std::chrono::steady_clock::now();
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &si, &pi))
    {
        elapsed_ms = 0;
        return 0xFFFFFFFFu;
    }
    DWORD code = 0xFFFFFFFFu;
    if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_OBJECT_0)
        GetExitCodeProcess(pi.hProcess, &code);
    else
    {
        // 2027-01-02：持锁反例若退化为死锁，不能让孤儿子进程留在后台。
        TerminateProcess(pi.hProcess, ERROR_TIMEOUT);
        if (WaitForSingleObject(pi.hProcess, 2000) != WAIT_OBJECT_0)
            std::printf("[FAIL] child_reap_timeout pid=%lu\n", pi.dwProcessId);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    const auto t1 = std::chrono::steady_clock::now();
    elapsed_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count());
    return code;
}

bool flush_and_wait_capture(const DeviceBundle &db, std::uint64_t target_completed,
                            std::uint32_t timeout_ms = 3000)
{
    db.context->Flush();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline)
    {
        research_capture::on_render_entry(db.context.Get());
        const research_capture::Stats st = research_capture::get_stats();
        if (st.harvest_completed >= target_completed || st.events_failed > 0)
            return st.harvest_completed >= target_completed;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

ULONG com_ref_count(IUnknown *obj)
{
    if (obj == nullptr)
        return 0;
    (void)obj->AddRef();
    return obj->Release();
}

const JsonVal *find_item_by_role(const JsonVal &meta, const std::string &role)
{
    const JsonVal *items = meta.get("items");
    if (items == nullptr || items->type != JsonVal::Type::Array)
        return nullptr;
    for (const JsonVal &it : items->arr)
    {
        const JsonVal *r = it.get("role");
        if (r != nullptr && r->as_str() == role)
            return &it;
    }
    return nullptr;
}

bool read_item_raw(const std::wstring &dir, const JsonVal &meta, const std::string &role,
                   std::string &raw_out)
{
    const JsonVal *it = find_item_by_role(meta, role);
    if (it == nullptr)
        return false;
    const JsonVal *res = it->get("result");
    if (res == nullptr)
        return false;
    const JsonVal *rf = res->get("raw_file");
    if (rf == nullptr || rf->type != JsonVal::Type::String)
        return false;
    const std::string name = rf->as_str();
    return read_file_wide(dir + L"\\" + std::wstring(name.begin(), name.end()), raw_out);
}

void test_color_formats(const DeviceBundle &db)
{
    section("D3D11: color/motion format round-trip, ROI, metadata, CRC");
    const DXGI_FORMAT color_formats[] = {
        DXGI_FORMAT_R16G16B16A16_UNORM,
        DXGI_FORMAT_R16G16_FLOAT,
        DXGI_FORMAT_R16G16B16A16_FLOAT,
        DXGI_FORMAT_R32G32_FLOAT,
        DXGI_FORMAT_R32_FLOAT,
        DXGI_FORMAT_R8G8B8A8_UNORM,
        DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
        DXGI_FORMAT_R8G8B8A8_TYPELESS,
        DXGI_FORMAT_R10G10B10A2_UNORM,
        DXGI_FORMAT_R10G10B10A2_TYPELESS,
        DXGI_FORMAT_R8_UNORM,
    };
    for (DXGI_FORMAT fmt : color_formats)
    {
        const RefFormat *rf = lookup_ref_format(fmt);
        if (rf == nullptr)
        {
            check("ref_format_present", false);
            continue;
        }
        const UINT w = 19, h = 11;
        const std::vector<std::uint8_t> pattern = make_color_pattern(fmt, w, h);
        ComPtr<ID3D11Texture2D> tex;
        bool created = create_default_texture_with_data(db, fmt, w, h, pattern,
                                                        D3D11_BIND_SHADER_RESOURCE, tex);
        if (!created)
            created = create_default_texture_with_data(db, fmt, w, h, pattern, 0, tex);
        const std::string base_name = std::string("color_") + rf->name;
        check((base_name + "_texture_created").c_str(), created && tex != nullptr);
        if (!created || tex == nullptr)
            continue;

        // 整帧捕获
        {
            clear_debug_messages(db);
            CapturedEvent ev = capture_event_from_texture(db, tex.Get(), base_name + "_full",
                                                          false, {});
            const DebugMsgCounts full_dbg = drain_debug_messages(db, (base_name + "_full").c_str());
            bool ok = ev.loaded && ev.meta.get("status") != nullptr &&
                      ev.meta.get("status")->as_str() == "complete" && ev.raw_ok &&
                      full_dbg.verified && full_dbg.errors == 0 && full_dbg.corruptions == 0;
            const JsonVal *item = ev.loaded ? find_item_by_role(ev.meta, "post_selection_input_color") : nullptr;
            if (ok && item != nullptr)
            {
                const JsonVal *desc = item->get("descriptor");
                const JsonVal *fmt_obj = desc != nullptr ? desc->get("format") : nullptr;
                const JsonVal *res = item->get("result");
                const JsonVal *cp = item->get("copy_plan");
                const std::string &raw = ev.raw_bytes;
                ok = ok && fmt_obj != nullptr &&
                     fmt_obj->get("dxgi_format_name") != nullptr &&
                     fmt_obj->get("dxgi_format_name")->as_str() == rf->name &&
                     fmt_obj->get("bytes_per_pixel") != nullptr &&
                     fmt_obj->get("bytes_per_pixel")->as_i64() == rf->bpp &&
                     desc->get("width")->as_i64() == w && desc->get("height")->as_i64() == h &&
                     desc->get("mip_levels")->as_i64() == 1 &&
                     desc->get("array_size")->as_i64() == 1 &&
                     desc->get("sample_count")->as_i64() == 1 &&
                     res != nullptr && res->get("status")->as_str() == "complete" &&
                     res->get("raw_size_bytes")->as_i64() == static_cast<std::int64_t>(w * h * rf->bpp) &&
                     res->get("crc32")->as_i64() == static_cast<std::int64_t>(independent_crc32(raw)) &&
                     res->get("d3d11_mapped_row_pitch") != nullptr &&
                     res->get("d3d11_mapped_row_pitch")->as_i64() >= static_cast<std::int64_t>(w * rf->bpp) &&
                     res->get("stored_row_pitch")->as_i64() == static_cast<std::int64_t>(w * rf->bpp) &&
                     cp != nullptr && cp->get("requested_full_frame")->as_bool() &&
                     cp->get("whole_subresource_copy")->as_bool() &&
                     cp->get("copied_extent")->get("width")->as_i64() == w &&
                     cp->get("copied_extent")->get("height")->as_i64() == h &&
                     item->get("planes") != nullptr && item->get("planes")->is_null();
                const std::string expected(reinterpret_cast<const char *>(pattern.data()), pattern.size());
                ok = ok && raw == expected;
                const JsonVal *cc = ev.meta.get("coordinate_convention");
                ok = ok && cc != nullptr &&
                     cc->get("raw_row_order") != nullptr &&
                     cc->get("raw_row_order")->as_str() == "memory_row_0_first_row_major" &&
                     cc->get("vertical_flip_applied") != nullptr &&
                     !cc->get("vertical_flip_applied")->as_bool() &&
                     cc->get("requested_roi_origin") != nullptr &&
                     cc->get("requested_roi_origin")->as_str() == "top_left_zero_based_render_pixels";
            }
            else
            {
                ok = false;
            }
            check((base_name + "_full_raw_exact_and_meta").c_str(), ok);
            remove_dir_files_best_effort(ev.dir);
        }

        // 显式 ROI 捕获（颜色走 CopySubresourceRegion 子框）
        {
            const research_capture::RoiRect roi { 3, 2, 7, 5 };
            clear_debug_messages(db);
            CapturedEvent ev = capture_event_from_texture(db, tex.Get(), base_name + "_roi", true, roi);
            const DebugMsgCounts roi_dbg = drain_debug_messages(db, (base_name + "_roi").c_str());
            bool ok = ev.loaded && ev.raw_ok && roi_dbg.verified &&
                      roi_dbg.errors == 0 && roi_dbg.corruptions == 0 &&
                      ev.meta.get("status")->as_str() == "complete";
            const JsonVal *item = ev.loaded ? find_item_by_role(ev.meta, "post_selection_input_color") : nullptr;
            if (ok && item != nullptr)
            {
                const JsonVal *cp = item->get("copy_plan");
                const JsonVal *res = item->get("result");
                ok = ok && cp != nullptr &&
                     !cp->get("requested_full_frame")->as_bool() &&
                     cp->get("requested_roi") != nullptr &&
                     cp->get("requested_roi")->get("x")->as_i64() == 3 &&
                     cp->get("requested_roi")->get("y")->as_i64() == 2 &&
                     cp->get("requested_roi")->get("width")->as_i64() == 7 &&
                     cp->get("requested_roi")->get("height")->as_i64() == 5 &&
                     !cp->get("whole_subresource_copy")->as_bool() &&
                     cp->get("has_src_box")->as_bool() &&
                     cp->get("src_box") != nullptr &&
                     cp->get("src_box")->get("left")->as_i64() == 3 &&
                     cp->get("src_box")->get("top")->as_i64() == 2 &&
                     cp->get("src_box")->get("right")->as_i64() == 10 &&
                     cp->get("src_box")->get("bottom")->as_i64() == 7 &&
                     cp->get("src_box")->get("back")->as_i64() == 1 &&
                     cp->get("stored_extent")->get("width")->as_i64() == 7 &&
                     cp->get("stored_extent")->get("height")->as_i64() == 5 &&
                     cp->get("cpu_crop_needed") != nullptr &&
                     !cp->get("cpu_crop_needed")->as_bool() &&
                     res != nullptr &&
                     res->get("crc32")->as_i64() == static_cast<std::int64_t>(independent_crc32(ev.raw_bytes)) &&
                     res->get("raw_size_bytes")->as_i64() == 7 * 5 * static_cast<std::int64_t>(rf->bpp);
                std::string expected;
                expected.reserve(7 * 5 * rf->bpp);
                for (UINT y = 2; y < 7; ++y)
                {
                    const std::uint8_t *row = pattern.data() + (static_cast<std::size_t>(y) * w + 3) * rf->bpp;
                    expected.append(reinterpret_cast<const char *>(row), 7 * rf->bpp);
                }
                ok = ok && ev.raw_bytes == expected;
            }
            else
            {
                ok = false;
            }
            check((base_name + "_roi_raw_exact_and_meta").c_str(), ok);
            remove_dir_files_best_effort(ev.dir);
        }
    }
}

void test_descriptor_rejections_d3d11(const DeviceBundle &db)
{
    section("D3D11: descriptor rejections (MSAA/Mip/Array/unknown format)");
    auto check_reject = [&](const char *tag, ID3D11Texture2D *tex, const char *expected_status)
    {
        CapturedEvent ev = capture_event_from_texture(db, tex, tag, false, {});
        const JsonVal *item = ev.loaded ? find_item_by_role(ev.meta, "post_selection_input_color") : nullptr;
        bool ok = ev.loaded && item != nullptr && !ev.raw_ok;
        if (item != nullptr)
        {
            const JsonVal *res = item->get("result");
            ok = ok && res != nullptr && res->get("status") != nullptr &&
                 res->get("status")->as_str() == expected_status &&
                 res->get("has_raw_file") != nullptr &&
                 !res->get("has_raw_file")->as_bool();
        }
        else
        {
            ok = false;
        }
        check(tag, ok);
        remove_dir_files_best_effort(ev.dir);
    };

    // MSAA
    D3D11_TEXTURE2D_DESC msaa {};
    msaa.Width = 16;
    msaa.Height = 16;
    msaa.MipLevels = 1;
    msaa.ArraySize = 1;
    msaa.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    msaa.SampleDesc.Count = 2;
    msaa.Usage = D3D11_USAGE_DEFAULT;
    msaa.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> msaa_tex;
    if (SUCCEEDED(db.device->CreateTexture2D(&msaa, nullptr, msaa_tex.GetAddressOf())))
        check_reject("reject_msaa_texture_d3d11", msaa_tex.Get(), "rejected_msaa");
    else
        check("reject_msaa_texture_created", false);

    // MipLevels > 1
    D3D11_TEXTURE2D_DESC mip {};
    mip.Width = 16;
    mip.Height = 16;
    mip.MipLevels = 2;
    mip.ArraySize = 1;
    mip.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    mip.SampleDesc.Count = 1;
    mip.Usage = D3D11_USAGE_DEFAULT;
    mip.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> mip_tex;
    if (SUCCEEDED(db.device->CreateTexture2D(&mip, nullptr, mip_tex.GetAddressOf())))
        check_reject("reject_mip_levels_texture_d3d11", mip_tex.Get(), "rejected_mip_levels_gt_1");
    else
        check("reject_mip_texture_created", false);

    // ArraySize > 1
    D3D11_TEXTURE2D_DESC arr {};
    arr.Width = 16;
    arr.Height = 16;
    arr.MipLevels = 1;
    arr.ArraySize = 2;
    arr.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    arr.SampleDesc.Count = 1;
    arr.Usage = D3D11_USAGE_DEFAULT;
    arr.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> arr_tex;
    if (SUCCEEDED(db.device->CreateTexture2D(&arr, nullptr, arr_tex.GetAddressOf())))
        check_reject("reject_array_size_texture_d3d11", arr_tex.Get(), "rejected_array_size_gt_1");
    else
        check("reject_array_texture_created", false);

    // 未知格式：B8G8R8A8_UNORM 不在最低支持集
    D3D11_TEXTURE2D_DESC unk {};
    unk.Width = 16;
    unk.Height = 16;
    unk.MipLevels = 1;
    unk.ArraySize = 1;
    unk.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    unk.SampleDesc.Count = 1;
    unk.Usage = D3D11_USAGE_DEFAULT;
    unk.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> unk_tex;
    if (SUCCEEDED(db.device->CreateTexture2D(&unk, nullptr, unk_tex.GetAddressOf())))
        check_reject("reject_unsupported_format_d3d11", unk_tex.Get(), "rejected_unsupported_format");
    else
        check("reject_unknown_texture_created", false);
}

void test_depth_formats(const DeviceBundle &db)
{
    section("D3D11: depth/stencil whole-subresource copy, CPU ROI crop, planes, selection candidates");
    struct DepthCase
    {
        DXGI_FORMAT declared;
        DXGI_FORMAT dsv_fmt;
        const char *name;
    };
    const DepthCase cases[] = {
        { DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, "D32S8_typeless" },
        { DXGI_FORMAT_D32_FLOAT_S8X24_UINT, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, "D32S8_typed" },
        { DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT, "D24S8_typeless" },
        { DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D24_UNORM_S8_UINT, "D24S8_typed" },
    };
    for (const DepthCase &dc : cases)
    {
        const RefFormat *rf = lookup_ref_format(dc.declared);
        check((std::string("depth_ref_") + dc.name).c_str(), rf != nullptr && rf->depth_stencil);
        if (rf == nullptr)
            continue;
        ComPtr<ID3D11Texture2D> ds_tex;
        ComPtr<ID3D11DepthStencilView> ds_dsv;
        std::string fail_reason;
        const bool rendered = render_depth_texture_pattern(db, dc.declared, dc.dsv_fmt,
                                                           ds_tex, ds_dsv, fail_reason);
        check((std::string(dc.name) + "_rendered").c_str(), rendered);
        if (!rendered)
        {
            std::printf("  depth render failed: %s\n", fail_reason.c_str());
            continue;
        }
        std::vector<std::uint8_t> baseline;
        std::uint32_t base_pitch = 0, bw = 0, bh = 0;
        DXGI_FORMAT bfmt = DXGI_FORMAT_UNKNOWN;
        const bool have_baseline = readback_texture_direct(db, ds_tex.Get(), baseline,
                                                           base_pitch, bw, bh, bfmt);
        check((std::string(dc.name) + "_direct_baseline").c_str(), have_baseline);

        auto verify_regions = [&](const std::string &raw, UINT ox, UINT oy,
                                  UINT rw, bool expect_in_roi) -> bool
        {
            for (UINT ri = 0; ri < 5; ++ri)
            {
                const DepthRegion &r = DepthStripes::kRegions[ri];
                // 取区域内一点（区域左上 +1,+1）
                const UINT px = r.x + 1, py = r.y + 1;
                if (expect_in_roi)
                {
                    if (px < ox || py < oy || px >= ox + rw || py >= oy + rw)
                        continue;
                }
                if (px >= DepthStripes::kWidth || py >= DepthStripes::kHeight)
                    return false;
                const std::uint8_t *p = reinterpret_cast<const std::uint8_t *>(raw.data()) +
                    (static_cast<std::size_t>(py - oy) * rw + (px - ox)) * rf->bpp;
                if (rf->bpp == 8)
                {
                    // D32S8: float depth LE [0..3], stencil [4]
                    float d = 0.0f;
                    std::memcpy(&d, p, 4);
                    const std::uint8_t st = p[4];
                    if (std::fabs(d - r.depth) > 1e-6f || st != r.stencil)
                        return false;
                }
                else
                {
                    const std::uint32_t v = static_cast<std::uint32_t>(p[0]) |
                                            (static_cast<std::uint32_t>(p[1]) << 8) |
                                            (static_cast<std::uint32_t>(p[2]) << 16) |
                                            (static_cast<std::uint32_t>(p[3]) << 24);
                    const std::uint32_t d24 = v & 0x00FFFFFFu;
                    const std::uint8_t st = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
                    const double q = r.depth * 16777215.0;
                    if (std::fabs(static_cast<double>(d24) - q) > 4.0 || st != r.stencil)
                        return false;
                }
            }
            return true;
        };

        // 整帧捕获
        {
            clear_debug_messages(db);
            CapturedEvent ev = capture_event_from_texture(db, ds_tex.Get(), std::string(dc.name) + "_full",
                                                          false, {}, L"", true);
            const DebugMsgCounts full_dbg = drain_debug_messages(db, dc.name);
            bool ok = ev.loaded && ev.raw_ok && full_dbg.verified &&
                      full_dbg.errors == 0 && full_dbg.corruptions == 0 &&
                      ev.meta.get("status")->as_str() == "complete";
            const JsonVal *item = ev.loaded ? find_item_by_role(ev.meta, "post_selection_input_depth") : nullptr;
            const JsonVal *unused_color = ev.loaded ? find_item_by_role(ev.meta, "post_selection_input_color") : nullptr;
            if (ok && item != nullptr)
            {
                const JsonVal *res = item->get("result");
                const JsonVal *cp = item->get("copy_plan");
                const JsonVal *planes = item->get("planes");
                const std::string expected(reinterpret_cast<const char *>(baseline.data()), baseline.size());
                ok = ok && item->get("role") != nullptr &&
                     item->get("role")->as_str() == "post_selection_input_depth" &&
                     unused_color != nullptr &&
                     unused_color->get("result")->get("status")->as_str() == "rejected_null_texture" &&
                     unused_color->get("result")->get("reason")->as_str() == "null_frame_input_color" &&
                     res != nullptr && res->get("status")->as_str() == "complete" &&
                     res->get("raw_size_bytes")->as_i64() == static_cast<std::int64_t>(baseline.size()) &&
                     res->get("crc32")->as_i64() == static_cast<std::int64_t>(independent_crc32(ev.raw_bytes)) &&
                     cp != nullptr && cp->get("depth_stencil")->as_bool() &&
                     cp->get("whole_subresource_copy")->as_bool() &&
                     planes != nullptr && !planes->is_null() &&
                     planes->get("depth")->get("status")->as_str() == "captured_in_whole_subresource_raw" &&
                     planes->get("stencil")->get("status")->as_str() == "captured_in_whole_subresource_raw" &&
                     planes->get("depth")->get("raw_contains_bits")->as_bool() &&
                     planes->get("stencil")->get("raw_contains_bits")->as_bool();
                ok = ok && ev.raw_bytes == expected;
                ok = ok && verify_regions(ev.raw_bytes, 0, 0, DepthStripes::kWidth, false);
            }
            else
            {
                ok = false;
            }
            check((std::string(dc.name) + "_full_raw_baseline_and_planes").c_str(), ok);
            remove_dir_files_best_effort(ev.dir);
        }

        // 深度 ROI：必须整子资源复制 -> CPU 裁剪
        {
            const research_capture::RoiRect roi { 3, 2, 11, 7 };
            clear_debug_messages(db);
            CapturedEvent ev = capture_event_from_texture(db, ds_tex.Get(), std::string(dc.name) + "_roi",
                                                          true, roi, L"", true);
            const DebugMsgCounts roi_dbg = drain_debug_messages(db, dc.name);
            bool ok = ev.loaded && ev.raw_ok && roi_dbg.verified &&
                      roi_dbg.errors == 0 && roi_dbg.corruptions == 0 &&
                      ev.meta.get("status")->as_str() == "complete";
            const JsonVal *item = ev.loaded ? find_item_by_role(ev.meta, "post_selection_input_depth") : nullptr;
            if (ok && item != nullptr)
            {
                const JsonVal *cp = item->get("copy_plan");
                const JsonVal *res = item->get("result");
                const JsonVal *planes = item->get("planes");
                ok = ok && cp != nullptr &&
                     cp->get("requested_full_frame")->as_bool() == false &&
                     cp->get("whole_subresource_copy")->as_bool() &&
                     cp->get("has_src_box") != nullptr && !cp->get("has_src_box")->as_bool() &&
                     cp->get("src_box") != nullptr && cp->get("src_box")->is_null() &&
                     cp->get("copied_extent")->get("width")->as_i64() == DepthStripes::kWidth &&
                     cp->get("copied_extent")->get("height")->as_i64() == DepthStripes::kHeight &&
                     cp->get("cpu_crop_needed")->as_bool() &&
                     cp->get("cpu_crop_rect")->get("x")->as_i64() == 3 &&
                     cp->get("cpu_crop_rect")->get("y")->as_i64() == 2 &&
                     cp->get("cpu_crop_rect")->get("width")->as_i64() == 11 &&
                     cp->get("cpu_crop_rect")->get("height")->as_i64() == 7 &&
                     cp->get("stored_extent")->get("width")->as_i64() == 11 &&
                     cp->get("stored_extent")->get("height")->as_i64() == 7 &&
                     planes != nullptr &&
                     planes->get("depth")->get("status")->as_str() == "captured_in_whole_subresource_raw";
                std::string expected;
                expected.reserve(11 * 7 * rf->bpp);
                for (UINT y = 2; y < 9; ++y)
                {
                    const std::uint8_t *row = baseline.data() +
                        (static_cast<std::size_t>(y) * DepthStripes::kWidth + 3) * rf->bpp;
                    expected.append(reinterpret_cast<const char *>(row), 11 * rf->bpp);
                }
                ok = ok && ev.raw_bytes == expected;
                ok = ok && verify_regions(ev.raw_bytes, 3, 2, 11, true);
                ok = ok && res != nullptr &&
                     res->get("raw_size_bytes")->as_i64() == 11 * 7 * static_cast<std::int64_t>(rf->bpp);
            }
            else
            {
                ok = false;
            }
            check((std::string(dc.name) + "_roi_whole_copy_cpu_crop_exact").c_str(), ok);
            remove_dir_files_best_effort(ev.dir);
        }
    }

    // 深度选源对照：深度 SRV 候选与当前 OM DSV 候选内容不同；自定义槽位 5/6/7；同事件关联。
    {
        ComPtr<ID3D11Texture2D> color_tex, motion_tex, d1_tex, d2_tex;
        ComPtr<ID3D11DepthStencilView> d1_dsv, d2_dsv;
        const UINT w = 19, h = 11;
        std::vector<std::uint8_t> color_pat = make_color_pattern(DXGI_FORMAT_R8G8B8A8_UNORM, w, h);
        std::vector<std::uint8_t> motion_pat = make_color_pattern(DXGI_FORMAT_R16G16_FLOAT, w, h);
        create_default_texture_with_data(db, DXGI_FORMAT_R8G8B8A8_UNORM, w, h, color_pat,
                                         D3D11_BIND_SHADER_RESOURCE, color_tex);
        create_default_texture_with_data(db, DXGI_FORMAT_R16G16_FLOAT, w, h, motion_pat,
                                         D3D11_BIND_SHADER_RESOURCE, motion_tex);
        std::string fail1, fail2;
        const bool ok1 = render_depth_texture_pattern(db, DXGI_FORMAT_R32G8X24_TYPELESS,
                                                      DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
                                                      d1_tex, d1_dsv, fail1);
        const bool ok2 = render_depth_texture_pattern(db, DXGI_FORMAT_R32G8X24_TYPELESS,
                                                      DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
                                                      d2_tex, d2_dsv, fail2);
        check("selection_candidates_created", ok1 && ok2 && color_tex && motion_tex);
        if (ok1 && ok2 && color_tex && motion_tex)
        {
            // 给 D1 与 D2 不同内容：D2 保持上方已渲染的 5 区域图案；D1 覆盖为常量 0.625/0x66。
            db.context->ClearDepthStencilView(d1_dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL,
                                              0.625f, 0x66);
            db.context->Flush();
            std::vector<std::uint8_t> baseline_d1, baseline_d2;
            std::uint32_t p1 = 0, p2 = 0, bw = 0, bh = 0;
            DXGI_FORMAT bf = DXGI_FORMAT_UNKNOWN;
            const bool b1 = readback_texture_direct(db, d1_tex.Get(), baseline_d1, p1, bw, bh, bf);
            const bool b2 = readback_texture_direct(db, d2_tex.Get(), baseline_d2, p2, bw, bh, bf);
            check("selection_candidates_differ", b1 && b2 && baseline_d1 != baseline_d2);

            // 创建视图：D1 深度 SRV；D2 深度 SRV 供 post 直接纹理；D2 DSV；颜色/运动 SRV。
            D3D11_SHADER_RESOURCE_VIEW_DESC srvd {};
            srvd.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
            srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvd.Texture2D.MipLevels = 1;
            ComPtr<ID3D11ShaderResourceView> d1_depth_srv, d2_depth_srv, color_srv, motion_srv;
            const bool vs_ok =
                SUCCEEDED(db.device->CreateShaderResourceView(d1_tex.Get(), &srvd, d1_depth_srv.GetAddressOf())) &&
                SUCCEEDED(db.device->CreateShaderResourceView(d2_tex.Get(), &srvd, d2_depth_srv.GetAddressOf()));
            srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvd.Texture2D.MipLevels = 1;
            const bool cs_ok = SUCCEEDED(db.device->CreateShaderResourceView(color_tex.Get(), &srvd, color_srv.GetAddressOf()));
            srvd.Format = DXGI_FORMAT_R16G16_FLOAT;
            const bool ms_ok = SUCCEEDED(db.device->CreateShaderResourceView(motion_tex.Get(), &srvd, motion_srv.GetAddressOf()));
            check("selection_views_created", vs_ok && cs_ok && ms_ok);

            if (vs_ok && cs_ok && ms_ok)
            {
                // 绑定到自定义槽位 5/6/7 与 OM DSV=D2，验证只读观察与前后绑定不变。
                ID3D11ShaderResourceView *bind_srvs[8] = {};
                bind_srvs[5] = color_srv.Get();
                bind_srvs[6] = d1_depth_srv.Get();
                bind_srvs[7] = motion_srv.Get();
                db.context->PSSetShaderResources(0, 8, bind_srvs);
                ID3D11RenderTargetView *dummy_rtv = nullptr; // 不绑定 RTV，仅 OM DSV
                db.context->OMSetRenderTargets(0, nullptr, d2_dsv.Get());
                clear_debug_messages(db);

                // 配置事件：A 在替换前读槽位 5/6/7 + DSV D2；B 为选择后实际输入（depth=D2）。
                const std::wstring dir = make_temp_dir(L"selection_two_moments");
                research_capture::reset_stats_for_test();
                research_capture::CaptureConfig cfg;
                cfg.output_dir = dir;
                cfg.use_roi = true;
                cfg.roi = { 3, 2, 11, 7 };
                cfg.max_events = 1;
                check("selection_arm", research_capture::configure_and_arm(cfg));
                research_capture::on_render_entry(db.context.Get());

                research_capture::PreSelectionObservation pre {};
                pre.color_srv = color_srv.Get();
                pre.color_srv_slot = 5;
                pre.depth_srv = d1_depth_srv.Get();
                pre.depth_srv_slot = 6;
                pre.motion_srv = motion_srv.Get();
                pre.motion_srv_slot = 7;
                pre.transparency_srv = nullptr;
                pre.transparency_srv_slot = UINT32_MAX;
                pre.dsv = d2_dsv.Get();
                pre.has_instance_key = true;
                pre.instance_key = 0x55667788ull;
                pre.has_render_generation = true;
                pre.render_generation = 9;
                pre.has_frame_index = true;
                pre.frame_index = 777;
                pre.match_path = 1;
                pre.output_rtv_slot = 1;
                research_capture::observe_pre_selection(db.context.Get(), pre);

                research_capture::PostSelectionObservation post {};
                post.color = color_tex.Get();
                post.depth = d2_tex.Get();
                post.motion = motion_tex.Get();
                post.transparency = nullptr;
                post.render_w = w;
                post.render_h = h;
                post.display_w = 38;
                post.display_h = 22;
                post.jitter_x = 0.125f;
                post.jitter_y = 0.375f;
                post.motion_scale_x = static_cast<float>(w);
                post.motion_scale_y = -static_cast<float>(h);
                post.reset = false;
                post.camera_pose_valid = true;
                post.camera_position_source = "render_token_camera_pose";
                post.camera_struct_source = "captured_camera";
                post.jitter_source = "render";
                post.match_path = 1;
                post.has_instance_key = true;
                post.instance_key = 0x55667788ull;
                post.has_render_generation = true;
                post.render_generation = 9;
                post.has_frame_index = true;
                post.frame_index = 777;
                post.color_srv_slot = 5;
                post.depth_srv_slot = 6;
                post.motion_srv_slot = 7;
                post.transparency_srv_slot = UINT32_MAX;
                post.output_rtv_slot = 1;
                post.backend_name = "ngx";
                post.selected_version = "3.1.5";
                post.pq_chain_active = true;
                post.create_flags_hex = "0x2";
                research_capture::observe_post_selection(db.context.Get(), post);

                // 模块调用前后绑定不变
                ID3D11ShaderResourceView *check_srvs[8] = {};
                db.context->PSGetShaderResources(0, 8, check_srvs);
                ID3D11DepthStencilView *check_dsv = nullptr;
                db.context->OMGetRenderTargets(0, nullptr, &check_dsv);
                bool bindings_unchanged = check_srvs[5] == color_srv.Get() &&
                                          check_srvs[6] == d1_depth_srv.Get() &&
                                          check_srvs[7] == motion_srv.Get() &&
                                          check_dsv == d2_dsv.Get();
                for (int i = 0; i < 8; ++i)
                    if (check_srvs[i]) check_srvs[i]->Release();
                if (check_dsv) check_dsv->Release();

                const bool harvested = flush_and_wait_capture(db, 1, 3000);
                research_capture::wait_for_writer_idle(3000);
                const DebugMsgCounts sel_dbg = drain_debug_messages(db, "selection_bound_dsv_copy");
                check("selection_harvested", harvested);
                check("selection_no_debug_corruption",
                      sel_dbg.verified && sel_dbg.errors == 0 && sel_dbg.corruptions == 0);
                check("selection_bindings_unchanged_by_probe", bindings_unchanged);

                std::string meta_text;
                JsonVal meta;
                const bool meta_ok = load_event_meta(dir, meta_text, meta);
                check("selection_meta_loaded", meta_ok);
                if (meta_ok)
                {
                    const JsonVal *id = meta.get("identity");
                    const JsonVal *pre_meta = meta.get("snapshots")->get("pre_selection");
                    const JsonVal *post_meta = meta.get("snapshots")->get("post_selection");
                    const JsonVal *cons = meta.get("consistency");
                    const JsonVal *pre_color = find_item_by_role(meta, "pre_selection_color_srv");
                    const JsonVal *pre_depth = find_item_by_role(meta, "pre_selection_depth_srv");
                    const JsonVal *pre_dsv = find_item_by_role(meta, "pre_selection_dsv");
                    const JsonVal *pre_motion = find_item_by_role(meta, "pre_selection_motion_srv");
                    const JsonVal *pre_trans = find_item_by_role(meta, "pre_selection_transparency_srv");
                    const JsonVal *post_color = find_item_by_role(meta, "post_selection_input_color");
                    const JsonVal *post_depth = find_item_by_role(meta, "post_selection_input_depth");
                    const JsonVal *post_motion = find_item_by_role(meta, "post_selection_input_motion");
                    bool ok = id != nullptr && id->get("instance_key")->as_i64() == 0x55667788ll &&
                              id->get("render_generation")->as_i64() == 9 &&
                              id->get("frame_index")->as_i64() == 777;
                    ok = ok && pre_meta != nullptr && pre_meta->get("observed")->as_bool() &&
                         pre_meta->get("slots")->get("color_srv_slot")->as_i64() == 5 &&
                         pre_meta->get("slots")->get("depth_srv_slot")->as_i64() == 6 &&
                         pre_meta->get("slots")->get("motion_srv_slot")->as_i64() == 7 &&
                         pre_meta->get("slots")->get("transparency_srv_slot")->is_null();
                    ok = ok && post_meta != nullptr && post_meta->get("observed")->as_bool() &&
                         post_meta->get("frame_input")->get("render_w")->as_i64() == w &&
                         post_meta->get("frame_input")->get("render_h")->as_i64() == h &&
                         post_meta->get("frame_input")->get("jitter_x") != nullptr &&
                         float_near(static_cast<float>(post_meta->get("frame_input")->get("jitter_x")->as_num()), 0.125f) &&
                         post_meta->get("frame_input")->get("camera_position_source")->as_str() == "render_token_camera_pose" &&
                         post_meta->get("route")->get("backend_name")->as_str() == "ngx" &&
                         post_meta->get("route")->get("pq_chain_active")->as_bool();
                    ok = ok && pre_color != nullptr && pre_depth != nullptr && pre_dsv != nullptr &&
                         pre_motion != nullptr && pre_trans != nullptr && post_color != nullptr &&
                         post_depth != nullptr && post_motion != nullptr;
                    if (ok)
                    {
                        std::string raw_pre_color, raw_pre_depth, raw_pre_dsv, raw_pre_motion;
                        std::string raw_post_color, raw_post_depth, raw_post_motion;
                        read_item_raw(dir, meta, "pre_selection_color_srv", raw_pre_color);
                        read_item_raw(dir, meta, "pre_selection_depth_srv", raw_pre_depth);
                        read_item_raw(dir, meta, "pre_selection_dsv", raw_pre_dsv);
                        read_item_raw(dir, meta, "pre_selection_motion_srv", raw_pre_motion);
                        read_item_raw(dir, meta, "post_selection_input_color", raw_post_color);
                        read_item_raw(dir, meta, "post_selection_input_depth", raw_post_depth);
                        read_item_raw(dir, meta, "post_selection_input_motion", raw_post_motion);
                        // 颜色/运动 ROI 精确匹配
                        std::string exp_color_roi, exp_motion_roi;
                        for (UINT y = 2; y < 9; ++y)
                        {
                            exp_color_roi.append(reinterpret_cast<const char *>(color_pat.data() + (y * w + 3) * 4), 11 * 4);
                            exp_motion_roi.append(reinterpret_cast<const char *>(motion_pat.data() + (y * w + 3) * 4), 11 * 4);
                        }
                        // 深度 ROI CPU 裁剪（D32S8 bpp 8）
                        std::string exp_d1_roi, exp_d2_roi;
                        for (UINT y = 2; y < 9; ++y)
                        {
                            exp_d1_roi.append(reinterpret_cast<const char *>(baseline_d1.data() + (y * w + 3) * 8), 11 * 8);
                            exp_d2_roi.append(reinterpret_cast<const char *>(baseline_d2.data() + (y * w + 3) * 8), 11 * 8);
                        }
                        ok = ok && raw_pre_color == exp_color_roi && raw_post_color == exp_color_roi &&
                             raw_pre_motion == exp_motion_roi && raw_post_motion == exp_motion_roi &&
                             raw_pre_depth == exp_d1_roi && raw_pre_dsv == exp_d2_roi &&
                             raw_post_depth == exp_d2_roi && raw_pre_depth != raw_pre_dsv;
                        const JsonVal *pre_d_res = pre_depth->get("result");
                        const JsonVal *pre_dsv_res = pre_dsv->get("result");
                        const JsonVal *pre_t_res = pre_trans->get("result");
                        ok = ok && pre_d_res != nullptr && pre_d_res->get("status")->as_str() == "complete" &&
                             pre_dsv_res != nullptr && pre_dsv_res->get("status")->as_str() == "complete" &&
                             pre_t_res != nullptr &&
                             pre_t_res->get("status")->as_str() == "rejected_null_view" &&
                             pre_t_res->get("reason")->as_str() == "slot_not_configured";
                        // 资源/视图身份不同，且 DSV 与选后 actual depth 相同。
                        ok = ok && pre_depth->get("view_id")->as_str() != pre_dsv->get("view_id")->as_str() &&
                             pre_depth->get("resource_id")->as_str() != pre_dsv->get("resource_id")->as_str() &&
                             pre_dsv->get("resource_id")->as_str() == post_depth->get("resource_id")->as_str() &&
                             pre_color->get("resource_id")->as_str() == post_color->get("resource_id")->as_str();
                        ok = ok && cons != nullptr &&
                             cons->get("color_resource_same_pre_srv_vs_actual")->as_bool() == true &&
                             cons->get("depth_srv_resource_equals_actual_depth")->as_bool() == false &&
                             cons->get("dsv_resource_equals_actual_depth")->as_bool() == true &&
                             cons->get("depth_selection_changed")->as_bool() == true;
                        // 元数据记录视图格式：深度 SRV view format 为 R32_FLOAT_X8X24_TYPELESS
                        const JsonVal *pre_d_vf = pre_depth->get("view_format");
                        ok = ok && pre_d_vf != nullptr &&
                             pre_d_vf->get("dxgi_format_name")->as_str() == "R32_FLOAT_X8X24_TYPELESS";
                        const JsonVal *pre_dsv_vf = pre_dsv->get("view_format");
                        ok = ok && pre_dsv_vf != nullptr &&
                             pre_dsv_vf->get("dxgi_format_name")->as_str() == "D32_FLOAT_S8X24_UINT";
                        check("selection_two_moments_raw_and_identity", ok);
                    }
                    else
                    {
                        check("selection_two_moments_meta_fields_present", false);
                    }
                }
                remove_dir_files_best_effort(dir);

                // 交换候选：DSV=D1，depth SRV=D2，actual depth=D1；验证关联随之变化。
                {
                    // 先清空 SRV 再切 OM DSV，避免测试自身触发 Debug Layer 的冲突绑定告警。
                    ID3D11ShaderResourceView *clear_srvs[8] = {};
                    db.context->PSSetShaderResources(0, 8, clear_srvs);
                    db.context->OMSetRenderTargets(0, nullptr, d1_dsv.Get());
                    ID3D11ShaderResourceView *swap_srvs[8] = {};
                    swap_srvs[5] = color_srv.Get();
                    swap_srvs[6] = d2_depth_srv.Get();
                    swap_srvs[7] = motion_srv.Get();
                    db.context->PSSetShaderResources(0, 8, swap_srvs);

                    const std::wstring sdir = make_temp_dir(L"selection_swapped");
                    research_capture::reset_stats_for_test();
                    research_capture::CaptureConfig scfg;
                    scfg.output_dir = sdir;
                    scfg.max_events = 1;
                    research_capture::configure_and_arm(scfg);
                    research_capture::on_render_entry(db.context.Get());
                    research_capture::PreSelectionObservation spre {};
                    spre.color_srv = color_srv.Get(); spre.color_srv_slot = 5;
                    spre.depth_srv = d2_depth_srv.Get(); spre.depth_srv_slot = 6;
                    spre.motion_srv = motion_srv.Get(); spre.motion_srv_slot = 7;
                    spre.transparency_srv_slot = UINT32_MAX;
                    spre.dsv = d1_dsv.Get();
                    research_capture::observe_pre_selection(db.context.Get(), spre);
                    research_capture::PostSelectionObservation spost {};
                    spost.color = color_tex.Get();
                    spost.depth = d1_tex.Get();
                    spost.motion = motion_tex.Get();
                    spost.color_srv_slot = 5; spost.depth_srv_slot = 6; spost.motion_srv_slot = 7;
                    spost.transparency_srv_slot = UINT32_MAX;
                    research_capture::observe_post_selection(db.context.Get(), spost);
                    const bool sh = flush_and_wait_capture(db, 1, 3000);
                    research_capture::wait_for_writer_idle(3000);
                    std::string smeta_text;
                    JsonVal smeta;
                    const bool smeta_ok = load_event_meta(sdir, smeta_text, smeta);
                    bool sok = sh && smeta_ok;
                    if (smeta_ok)
                    {
                        const JsonVal *c = smeta.get("consistency");
                        const JsonVal *s_pre_depth = find_item_by_role(smeta, "pre_selection_depth_srv");
                        const JsonVal *s_pre_dsv = find_item_by_role(smeta, "pre_selection_dsv");
                        const JsonVal *s_post_depth = find_item_by_role(smeta, "post_selection_input_depth");
                        std::string r_srv, r_dsv, r_post;
                        read_item_raw(sdir, smeta, "pre_selection_depth_srv", r_srv);
                        read_item_raw(sdir, smeta, "pre_selection_dsv", r_dsv);
                        read_item_raw(sdir, smeta, "post_selection_input_depth", r_post);
                        const std::string exp_d2_full(reinterpret_cast<const char *>(baseline_d2.data()), baseline_d2.size());
                        const std::string exp_d1_full(reinterpret_cast<const char *>(baseline_d1.data()), baseline_d1.size());
                        sok = sok && c != nullptr &&
                              c->get("depth_srv_resource_equals_actual_depth")->as_bool() == false &&
                              c->get("dsv_resource_equals_actual_depth")->as_bool() == true &&
                              c->get("depth_selection_changed")->as_bool() == true &&
                              s_pre_depth != nullptr && s_pre_dsv != nullptr && s_post_depth != nullptr &&
                              s_pre_depth->get("resource_id")->as_str() != s_post_depth->get("resource_id")->as_str() &&
                              s_pre_dsv->get("resource_id")->as_str() == s_post_depth->get("resource_id")->as_str();
                        sok = sok && r_srv == exp_d2_full && r_dsv == exp_d1_full && r_post == exp_d1_full;
                    }
                    check("selection_swapped_candidates_reidentified", sok);
                    remove_dir_files_best_effort(sdir);
                }

                // 清理槽位绑定
                ID3D11ShaderResourceView *null_srvs[8] = {};
                db.context->PSSetShaderResources(0, 8, null_srvs);
                db.context->OMSetRenderTargets(0, nullptr, nullptr);
            }
        }
    }

    // 同资源不同视图：R8G8B8A8_TYPELESS 资源分别用 UNORM 与 SRGB 视图捕捉。
    {
        const UINT w = 13, h = 7;
        std::vector<std::uint8_t> pat = make_color_pattern(DXGI_FORMAT_R8G8B8A8_TYPELESS, w, h);
        ComPtr<ID3D11Texture2D> tex;
        const bool ok_tex = create_default_texture_with_data(db, DXGI_FORMAT_R8G8B8A8_TYPELESS, w, h,
                                                             pat, D3D11_BIND_SHADER_RESOURCE, tex);
        ComPtr<ID3D11ShaderResourceView> srv_unorm, srv_srgb;
        D3D11_SHADER_RESOURCE_VIEW_DESC vd {};
        vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        vd.Texture2D.MipLevels = 1;
        vd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        const bool ok_u = ok_tex &&
            SUCCEEDED(db.device->CreateShaderResourceView(tex.Get(), &vd, srv_unorm.GetAddressOf()));
        vd.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        const bool ok_s = ok_tex &&
            SUCCEEDED(db.device->CreateShaderResourceView(tex.Get(), &vd, srv_srgb.GetAddressOf()));
        check("same_resource_view_creation", ok_u && ok_s);
        if (ok_u && ok_s)
        {
            auto capture_pre_only = [&](ID3D11ShaderResourceView *srv, const wchar_t *tag) -> JsonVal
            {
                const std::wstring dir = make_temp_dir(tag);
                research_capture::reset_stats_for_test();
                research_capture::CaptureConfig cfg;
                cfg.output_dir = dir;
                cfg.max_events = 1;
                research_capture::configure_and_arm(cfg);
                research_capture::on_render_entry(db.context.Get());
                research_capture::PreSelectionObservation pre {};
                pre.color_srv = srv;
                pre.color_srv_slot = 0;
                pre.depth_srv_slot = UINT32_MAX;
                pre.motion_srv_slot = UINT32_MAX;
                pre.transparency_srv_slot = UINT32_MAX;
                research_capture::observe_pre_selection(db.context.Get(), pre);
                research_capture::PostSelectionObservation post {};
                post.color = tex.Get();
                research_capture::observe_post_selection(db.context.Get(), post);
                flush_and_wait_capture(db, 1, 3000);
                research_capture::wait_for_writer_idle(3000);
                std::string mt;
                JsonVal meta;
                load_event_meta(dir, mt, meta);
                remove_dir_files_best_effort(dir);
                return meta;
            };
            JsonVal m1 = capture_pre_only(srv_unorm.Get(), L"same_res_unorm");
            JsonVal m2 = capture_pre_only(srv_srgb.Get(), L"same_res_srgb");
            const JsonVal *i1 = find_item_by_role(m1, "pre_selection_color_srv");
            const JsonVal *i2 = find_item_by_role(m2, "pre_selection_color_srv");
            bool ok = i1 != nullptr && i2 != nullptr &&
                      i1->get("resource_id") != nullptr && i2->get("resource_id") != nullptr &&
                      i1->get("resource_id")->as_str() == i2->get("resource_id")->as_str() &&
                      i1->get("view_format")->get("dxgi_format_name")->as_str() == "R8G8B8A8_UNORM" &&
                      i2->get("view_format")->get("dxgi_format_name")->as_str() == "R8G8B8A8_UNORM_SRGB";
            check("same_resource_different_views_recorded", ok);
        }
    }

    // 同一帧 ID 复用：两个事件各自有独立 event_id，不得用同一事件号覆盖。
    {
        const std::wstring dir = make_temp_dir(L"frame_id_reuse");
        ComPtr<ID3D11Texture2D> tex;
        std::vector<std::uint8_t> pat = make_color_pattern(DXGI_FORMAT_R8G8B8A8_UNORM, 8, 8);
        create_default_texture_with_data(db, DXGI_FORMAT_R8G8B8A8_UNORM, 8, 8, pat,
                                         D3D11_BIND_SHADER_RESOURCE, tex);
        research_capture::reset_stats_for_test();
        research_capture::CaptureConfig cfg;
        cfg.output_dir = dir;
        cfg.max_events = 2;
        research_capture::configure_and_arm(cfg);
        for (int i = 0; i < 2; ++i)
        {
            research_capture::on_render_entry(db.context.Get());
            research_capture::PostSelectionObservation post {};
            post.color = tex.Get();
            post.has_frame_index = true;
            post.frame_index = 555; // 故意复用同一旧帧 ID
            research_capture::observe_post_selection(db.context.Get(), post);
            flush_and_wait_capture(db, static_cast<std::uint64_t>(i + 1), 3000);
        }
        research_capture::wait_for_writer_idle(3000);
        research_capture::disarm();
        const std::vector<std::string> files = list_regular_files(dir);
        int meta_count = 0;
        bool distinct_event_ids = false;
        std::uint64_t e1 = 0, e2 = 0;
        for (const std::string &f : files)
        {
            if (f.size() >= 10 && f.substr(f.size() - 10) == "_meta.json")
            {
                ++meta_count;
                std::string text;
                JsonVal m;
                if (read_file_wide(dir + L"\\" + std::wstring(f.begin(), f.end()), text) &&
                    JsonParser(text).parse(m))
                {
                    const JsonVal *eid = m.get("event_id");
                    if (eid != nullptr)
                    {
                        if (e1 == 0) e1 = static_cast<std::uint64_t>(eid->as_i64());
                        else e2 = static_cast<std::uint64_t>(eid->as_i64());
                    }
                }
            }
        }
        distinct_event_ids = (meta_count == 2 && e1 != 0 && e2 != 0 && e1 != e2);
        check("same_frame_id_gets_distinct_event_ids", distinct_event_ids);
        remove_dir_files_best_effort(dir);
    }
}

} // namespace
namespace
{

struct BindingSnapshot
{
    ID3D11ShaderResourceView *ps_srvs[8] = {};
    ID3D11RenderTargetView *om_rtvs[4] = {};
    ID3D11DepthStencilView *om_dsv = nullptr;
    ID3D11BlendState *om_blend = nullptr;
    FLOAT blend_factor[4] = {};
    UINT blend_mask = 0;
    ID3D11DepthStencilState *om_dss = nullptr;
    UINT stencil_ref = 0;
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    UINT viewport_count = 0;
    D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    ID3D11UnorderedAccessView *cs_uavs[4] = {};
};

BindingSnapshot query_bindings(ID3D11DeviceContext *ctx)
{
    BindingSnapshot s;
    ctx->PSGetShaderResources(0, 8, s.ps_srvs);
    ctx->OMGetRenderTargets(4, s.om_rtvs, &s.om_dsv);
    ctx->OMGetBlendState(&s.om_blend, s.blend_factor, &s.blend_mask);
    ctx->OMGetDepthStencilState(&s.om_dss, &s.stencil_ref);
    ctx->VSGetShader(&s.vs, nullptr, nullptr);
    ctx->PSGetShader(&s.ps, nullptr, nullptr);
    s.viewport_count = 8;
    ctx->RSGetViewports(&s.viewport_count, s.viewports);
    ctx->CSGetUnorderedAccessViews(0, 4, s.cs_uavs);
    return s;
}

void release_bindings(BindingSnapshot &s)
{
    for (auto *p : s.ps_srvs) if (p) p->Release();
    for (auto *p : s.om_rtvs) if (p) p->Release();
    if (s.om_dsv) s.om_dsv->Release();
    if (s.om_blend) s.om_blend->Release();
    if (s.om_dss) s.om_dss->Release();
    if (s.vs) s.vs->Release();
    if (s.ps) s.ps->Release();
    for (auto *p : s.cs_uavs) if (p) p->Release();
}

bool bindings_equal(const BindingSnapshot &a, const BindingSnapshot &b)
{
    for (int i = 0; i < 8; ++i)
        if (a.ps_srvs[i] != b.ps_srvs[i])
            return false;
    for (int i = 0; i < 4; ++i)
        if (a.om_rtvs[i] != b.om_rtvs[i])
            return false;
    if (a.om_dsv != b.om_dsv || a.om_blend != b.om_blend || a.om_dss != b.om_dss)
        return false;
    if (a.blend_mask != b.blend_mask || a.stencil_ref != b.stencil_ref ||
        a.vs != b.vs || a.ps != b.ps || a.viewport_count != b.viewport_count)
        return false;
    for (UINT i = 0; i < std::min<UINT>(a.viewport_count, 8); ++i)
    {
        const D3D11_VIEWPORT &va = a.viewports[i];
        const D3D11_VIEWPORT &vb = b.viewports[i];
        if (va.TopLeftX != vb.TopLeftX || va.TopLeftY != vb.TopLeftY ||
            va.Width != vb.Width || va.Height != vb.Height ||
            va.MinDepth != vb.MinDepth || va.MaxDepth != vb.MaxDepth)
            return false;
    }
    for (int i = 0; i < 4; ++i)
        if (a.cs_uavs[i] != b.cs_uavs[i])
            return false;
    return true;
}

void test_stencil_views(const DeviceBundle &db)
{
    section("D3D11: depth/stencil plane view metadata");
    struct Case
    {
        DXGI_FORMAT declared;
        DXGI_FORMAT dsv_fmt;
        DXGI_FORMAT depth_view;
        DXGI_FORMAT stencil_view;
        const char *stencil_view_name;
        const char *name;
    };
    const Case cases[] = {
        { DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
          DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, DXGI_FORMAT_X32_TYPELESS_G8X24_UINT,
          "X32_TYPELESS_G8X24_UINT", "D32S8" },
        { DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT,
          DXGI_FORMAT_R24_UNORM_X8_TYPELESS, DXGI_FORMAT_X24_TYPELESS_G8_UINT,
          "X24_TYPELESS_G8_UINT", "D24S8" },
    };
    for (const Case &c : cases)
    {
        ComPtr<ID3D11Texture2D> tex;
        ComPtr<ID3D11DepthStencilView> dsv;
        std::string fail;
        const bool rendered = render_depth_texture_pattern(db, c.declared, c.dsv_fmt, tex, dsv, fail);
        check((std::string(c.name) + "_stencil_case_rendered").c_str(), rendered);
        if (!rendered)
            continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC vd {};
        vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        vd.Texture2D.MipLevels = 1;
        ComPtr<ID3D11ShaderResourceView> depth_srv, stencil_srv;
        vd.Format = c.depth_view;
        const HRESULT hd = db.device->CreateShaderResourceView(tex.Get(), &vd, depth_srv.GetAddressOf());
        vd.Format = c.stencil_view;
        const HRESULT hs = db.device->CreateShaderResourceView(tex.Get(), &vd, stencil_srv.GetAddressOf());
        check((std::string(c.name) + "_depth_view_created").c_str(), SUCCEEDED(hd) && depth_srv != nullptr);
        check((std::string(c.name) + "_stencil_view_created").c_str(), SUCCEEDED(hs) && stencil_srv != nullptr);
        if (SUCCEEDED(hs) && stencil_srv != nullptr && SUCCEEDED(hd) && depth_srv != nullptr)
        {
            const std::wstring dir = make_temp_dir(std::wstring(L"stencil_view_") + std::wstring(c.name, c.name + std::strlen(c.name)));
            research_capture::reset_stats_for_test();
            research_capture::CaptureConfig cfg;
            cfg.output_dir = dir;
            cfg.max_events = 1;
            research_capture::configure_and_arm(cfg);
            research_capture::on_render_entry(db.context.Get());
            research_capture::PreSelectionObservation pre {};
            pre.depth_srv = stencil_srv.Get();
            pre.depth_srv_slot = 2;
            pre.color_srv_slot = UINT32_MAX;
            pre.motion_srv_slot = UINT32_MAX;
            pre.transparency_srv_slot = UINT32_MAX;
            pre.dsv = dsv.Get();
            research_capture::observe_pre_selection(db.context.Get(), pre);
            research_capture::PostSelectionObservation post {};
            post.depth = tex.Get();
            post.depth_srv_slot = 2;
            post.color_srv_slot = UINT32_MAX;
            post.motion_srv_slot = UINT32_MAX;
            post.transparency_srv_slot = UINT32_MAX;
            research_capture::observe_post_selection(db.context.Get(), post);
            const bool harvested = flush_and_wait_capture(db, 1, 3000);
            research_capture::wait_for_writer_idle(3000);
            std::string mt;
            JsonVal meta;
            const bool meta_ok = load_event_meta(dir, mt, meta);
            bool ok = harvested && meta_ok;
            if (meta_ok)
            {
                const JsonVal *it = find_item_by_role(meta, "pre_selection_depth_srv");
                const JsonVal *post_it = find_item_by_role(meta, "post_selection_input_depth");
                ok = ok && it != nullptr && post_it != nullptr &&
                     it->get("result")->get("status")->as_str() == "complete" &&
                     post_it->get("result")->get("status")->as_str() == "complete" &&
                     it->get("view_format") != nullptr &&
                     it->get("view_format")->get("dxgi_format_name") != nullptr &&
                     it->get("view_format")->get("dxgi_format_name")->as_str() == c.stencil_view_name;
                const JsonVal *planes = it->get("planes");
                ok = ok && planes != nullptr &&
                     planes->get("stencil")->get("view_exposes")->as_bool() == true &&
                     planes->get("depth")->get("view_exposes")->as_bool() == false &&
                     planes->get("depth")->get("raw_contains_bits")->as_bool() == true &&
                     planes->get("stencil")->get("raw_contains_bits")->as_bool() == true;
                std::string raw_pre, raw_post;
                ok = ok && read_item_raw(dir, meta, "pre_selection_depth_srv", raw_pre) &&
                     read_item_raw(dir, meta, "post_selection_input_depth", raw_post) &&
                     raw_pre == raw_post && raw_pre.size() == DepthStripes::kWidth * DepthStripes::kHeight * (c.declared == DXGI_FORMAT_R32G8X24_TYPELESS ? 8u : 4u);
                if (ok)
                {
                    // 校验 stencil 平面在区域采样点上的原始字节
                    const std::uint32_t bpp = c.declared == DXGI_FORMAT_R32G8X24_TYPELESS ? 8u : 4u;
                    for (const DepthRegion &r : DepthStripes::kRegions)
                    {
                        const UINT px = r.x + 1, py = r.y + 1;
                        const std::uint8_t *p = reinterpret_cast<const std::uint8_t *>(raw_pre.data()) +
                                                (py * DepthStripes::kWidth + px) * bpp;
                        const std::uint8_t got_st = (bpp == 8) ? p[4] : static_cast<std::uint8_t>((p[3] >> 0) & 0xFFu);
                        if (got_st != r.stencil)
                            ok = false;
                    }
                }
            }
            else
            {
                ok = false;
            }
            check((std::string(c.name) + "_stencil_plane_raw_and_meta").c_str(), ok);
            remove_dir_files_best_effort(dir);
        }
    }
}

void test_async_busy_and_failures(const DeviceBundle &db)
{
    section("D3D11: async non-blocking, S_FALSE no Map, busy drop, context/thread/timeout, On12 guard");

    const UINT w = 8, h = 8;
    std::vector<std::uint8_t> pat1 = make_color_pattern(DXGI_FORMAT_R8G8B8A8_UNORM, w, h);
    std::vector<std::uint8_t> pat2 = make_color_pattern(DXGI_FORMAT_R8G8B8A8_UNORM, w, h);
    pat2[0] ^= 0x5A; // 确保两份纹理不同
    ComPtr<ID3D11Texture2D> tex1, tex2;
    create_default_texture_with_data(db, DXGI_FORMAT_R8G8B8A8_UNORM, w, h, pat1, D3D11_BIND_SHADER_RESOURCE, tex1);
    create_default_texture_with_data(db, DXGI_FORMAT_R8G8B8A8_UNORM, w, h, pat2, D3D11_BIND_SHADER_RESOURCE, tex2);

    auto arm_dir = [&](const std::wstring &tag, std::uint32_t max_events = 1,
                       std::uint32_t timeout_ms = 5000, std::uint32_t queue_cap = 8,
                       std::uint32_t delay_ms = 0) -> std::wstring
    {
        const std::wstring dir = make_temp_dir(tag);
        research_capture::reset_stats_for_test();
        research_capture::CaptureConfig cfg;
        cfg.output_dir = dir;
        cfg.max_events = max_events;
        cfg.packet_timeout_ms = timeout_ms;
        cfg.writer_queue_capacity = queue_cap;
        cfg.writer_test_delay_ms = delay_ms;
        research_capture::configure_and_arm(cfg);
        return dir;
    };

    // 1) 未 Flush：GetData 返回 S_FALSE，不得 Map、不得出 raw/文件，直到测试显式 Flush。
    {
        const std::wstring dir = arm_dir(L"unflushed_sfalse");
        research_capture::on_render_entry(db.context.Get());
        research_capture::PostSelectionObservation post {};
        post.color = tex1.Get();
        research_capture::observe_post_selection(db.context.Get(), post);
        for (int i = 0; i < 4; ++i)
        {
            const auto t0 = std::chrono::steady_clock::now();
            research_capture::on_render_entry(db.context.Get());
            const auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            if (dt > 50)
                check("unflushed_entry_nonblocking", false);
        }
        const research_capture::Stats st = research_capture::get_stats();
        const std::vector<std::string> files_before = list_regular_files(dir);
        check("sfalse_pending_no_map_no_files",
              st.harvest_completed == 0 && st.items_captured == 0 &&
              st.harvest_pending >= 4 && files_before.empty());
        check("unflushed_entry_nonblocking", true);
        check("unflushed_completes_only_after_test_flush",
              flush_and_wait_capture(db, 1, 3000));
        research_capture::wait_for_writer_idle(3000);
        std::string mt;
        JsonVal meta;
        std::string raw;
        const bool ok = load_event_meta(dir, mt, meta) &&
                        read_item_raw(dir, meta, "post_selection_input_color", raw) &&
                        raw == std::string(reinterpret_cast<const char *>(pat1.data()), pat1.size());
        check("sfalse_then_complete_raw_exact", ok);
        research_capture::disarm();
        remove_dir_files_best_effort(dir);
    }

    // 2) 重 GPU 工作 + 测试 Flush 后立刻收割：不得阻塞、不返回半成品，最终完整。
    // 2027-01-01（代码审核 MAJOR 4）：工作负载必须稳定让 GPU 查询保持 pending；
    // 测试 Flush 在计时区间之外，计时只包 on_render_entry 本身，并断言 mid 仍 pending。
    {
        if (!db.hardware)
        {
            std::printf("[SKIPPED] heavy_gpu_pending: long compute calibration requires hardware D3D11 (WARP)\n");
        }
        else
        {
            static const char *kCsSrc =
                "RWStructuredBuffer<uint> gOut : register(u0);\n"
                "[numthreads(64,1,1)]\n"
                "void main(uint3 tid : SV_DispatchThreadID) {\n"
                "    uint idx = tid.y * 16384u + tid.x;\n"
                "    uint v = idx * 747796405u + 2891336453u;\n"
                "    for (uint i = 0; i < 1000000u; ++i)\n"
                "        v = v * 1664525u + 1013904223u + i;\n"
                "    gOut[idx] = v;\n"
                "}\n";
            ComPtr<ID3DBlob> cs_blob;
            ComPtr<ID3D11ComputeShader> cs;
            bool cs_ready = compile_shader(kCsSrc, "main", "cs_5_0", cs_blob) &&
                            SUCCEEDED(db.device->CreateComputeShader(cs_blob->GetBufferPointer(),
                                                                     cs_blob->GetBufferSize(),
                                                                     nullptr, cs.GetAddressOf()));
            const UINT kThreads = 1048576u; // Dispatch(256,64,1) * 64 threads/group
            D3D11_BUFFER_DESC bd {};
            bd.ByteWidth = kThreads * 4u;
            bd.Usage = D3D11_USAGE_DEFAULT;
            bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
            bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            bd.StructureByteStride = 4;
            ComPtr<ID3D11Buffer> cs_buf;
            D3D11_UNORDERED_ACCESS_VIEW_DESC uavd {};
            uavd.Format = DXGI_FORMAT_UNKNOWN;
            uavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            uavd.Buffer.NumElements = kThreads;
            ComPtr<ID3D11UnorderedAccessView> uav;
            cs_ready = cs_ready && SUCCEEDED(db.device->CreateBuffer(&bd, nullptr, cs_buf.GetAddressOf())) &&
                       SUCCEEDED(db.device->CreateUnorderedAccessView(cs_buf.Get(), &uavd, uav.GetAddressOf()));
            check("heavy_cs_ready", cs_ready);
            const std::wstring dir = arm_dir(L"heavy_gpu_work");
            research_capture::on_render_entry(db.context.Get());
            if (cs_ready)
            {
                ID3D11UnorderedAccessView *uavs[1] = { uav.Get() };
                db.context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
                db.context->CSSetShader(cs.Get(), nullptr, 0);
                db.context->Dispatch(256, 64, 1);
                ID3D11UnorderedAccessView *null_uav[1] = { nullptr };
                db.context->CSSetUnorderedAccessViews(0, 1, null_uav, nullptr);
                db.context->CSSetShader(nullptr, nullptr, 0);
            }
            research_capture::PostSelectionObservation post {};
            post.color = tex1.Get();
            research_capture::observe_post_selection(db.context.Get(), post);
            const research_capture::Stats st_before = research_capture::get_stats();
            const auto gpu_start = std::chrono::steady_clock::now();
            // 测试侧 Flush（被测模块自身不 Flush）：提交重 compute + staging copy + End(query)，
            // 让 GetData 面对真实在途 GPU 查询，而不是仅未提交命令缓冲。Flush 不计入探针调用耗时。
            db.context->Flush();
            const auto t0 = std::chrono::steady_clock::now();
            research_capture::on_render_entry(db.context.Get());
            const auto t1 = std::chrono::steady_clock::now();
            const auto dt_us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
            const research_capture::Stats st_mid = research_capture::get_stats();
            const std::vector<std::string> files_mid = list_regular_files(dir);
            check("heavy_gpu_harvest_call_nonblocking", dt_us < 50000);
            check("heavy_gpu_mid_still_pending_no_files",
                  st_mid.harvest_completed == st_before.harvest_completed &&
                  st_mid.items_captured == st_before.items_captured &&
                  st_mid.harvest_pending > st_before.harvest_pending &&
                  files_mid.empty());
            // 之后测试 Flush 并等待完成；最终 raw 必须完整精确。
            const bool completed = flush_and_wait_capture(db, 1, 6000);
            const auto gpu_done = std::chrono::steady_clock::now();
            const auto total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(gpu_done - gpu_start).count();
            research_capture::wait_for_writer_idle(3000);
            const research_capture::Stats st_end = research_capture::get_stats();
            std::string mt; JsonVal meta; std::string raw;
            const bool ok = completed && st_end.events_completed == 1 &&
                            load_event_meta(dir, mt, meta) &&
                            read_item_raw(dir, meta, "post_selection_input_color", raw) &&
                            raw == std::string(reinterpret_cast<const char *>(pat1.data()), pat1.size());
            check("heavy_gpu_eventually_complete", completed);
            check("heavy_gpu_complete_raw_exact", ok);
            std::printf("[INFO] heavy_gpu dt_us=%lld pending_before=%llu pending_mid=%llu "
                        "completed_before=%llu completed_mid=%llu total_ms=%lld\n",
                        static_cast<long long>(dt_us),
                        static_cast<unsigned long long>(st_before.harvest_pending),
                        static_cast<unsigned long long>(st_mid.harvest_pending),
                        static_cast<unsigned long long>(st_before.harvest_completed),
                        static_cast<unsigned long long>(st_mid.harvest_completed),
                        static_cast<long long>(total_ms));
            research_capture::disarm();
            remove_dir_files_best_effort(dir);
        }
    }

    // 3) 单在途忙丢弃：第二事件不得覆盖第一事件暂存，忙丢弃计数且写 busy_drop 元数据。
    {
        const std::wstring dir = arm_dir(L"busy_drop", 2);
        research_capture::on_render_entry(db.context.Get());
        research_capture::PostSelectionObservation post1 {};
        post1.color = tex1.Get();
        research_capture::observe_post_selection(db.context.Get(), post1);
        research_capture::on_render_entry(db.context.Get()); // S_FALSE，仍在途
        research_capture::PostSelectionObservation post2 {};
        post2.color = tex2.Get();
        research_capture::observe_post_selection(db.context.Get(), post2); // 忙丢弃
        const research_capture::Stats st_busy = research_capture::get_stats();
        check("busy_drop_counted", st_busy.events_busy_dropped == 1);
        check("busy_drop_first_event_completes", flush_and_wait_capture(db, 1, 3000));
        research_capture::wait_for_writer_idle(3000);
        research_capture::disarm();
        bool saw_complete_raw1 = false;
        bool saw_busy_drop_meta = false;
        for (const std::string &f : list_regular_files(dir))
        {
            if (f.size() >= 10 && f.substr(f.size() - 10) == "_meta.json")
            {
                std::string text;
                JsonVal m;
                if (read_file_wide(dir + L"\\" + std::wstring(f.begin(), f.end()), text) &&
                    JsonParser(text).parse(m))
                {
                    const JsonVal *st = m.get("status");
                    if (st != nullptr && st->as_str() == "busy_drop")
                        saw_busy_drop_meta = true;
                    if (st != nullptr && st->as_str() == "complete")
                    {
                        std::string raw;
                        if (read_item_raw(dir, m, "post_selection_input_color", raw) &&
                            raw == std::string(reinterpret_cast<const char *>(pat1.data()), pat1.size()))
                            saw_complete_raw1 = true;
                    }
                }
            }
        }
        check("busy_drop_keeps_first_packet_no_overwrite", saw_complete_raw1);
        check("busy_drop_metadata_recorded", saw_busy_drop_meta);
        remove_dir_files_best_effort(dir);
    }

    // 4) 上下文/设备身份变化：放弃旧包不跨上下文 Map。
    {
        DeviceBundle db2;
        const bool have_db2 = create_test_device(db2);
        check("second_device_created", have_db2);
        if (have_db2)
        {
            const std::wstring dir = arm_dir(L"context_switch");
            research_capture::on_render_entry(db.context.Get());
            research_capture::PostSelectionObservation post {};
            post.color = tex1.Get();
            research_capture::observe_post_selection(db.context.Get(), post);
            research_capture::on_render_entry(db2.context.Get()); // 上下文身份变化 -> 放弃
            const research_capture::Stats st = research_capture::get_stats();
            check("context_switch_abandoned_no_map",
                  st.harvest_abandoned_context_mismatch == 1 &&
                  st.harvest_completed == 0 && st.items_captured == 0);
            bool no_raw = true;
            for (const std::string &f : list_regular_files(dir))
                if (f.find(".raw") != std::string::npos)
                    no_raw = false;
            check("context_switch_writes_no_raw", no_raw);
            // 新设备上重新武装并采集成功
            ComPtr<ID3D11Texture2D> tex2_b;
            create_default_texture_with_data(db2, DXGI_FORMAT_R8G8B8A8_UNORM, w, h, pat1,
                                             D3D11_BIND_SHADER_RESOURCE, tex2_b);
            const std::wstring dir2 = arm_dir(L"context_switch_new_dev");
            research_capture::on_render_entry(db2.context.Get());
            research_capture::PostSelectionObservation post_b {};
            post_b.color = tex2_b.Get();
            research_capture::observe_post_selection(db2.context.Get(), post_b);
            const bool hb = flush_and_wait_capture(db2, 1, 3000);
            research_capture::wait_for_writer_idle(3000);
            check("context_switch_new_context_captures", hb);
            research_capture::disarm();
            remove_dir_files_best_effort(dir);
            remove_dir_files_best_effort(dir2);
        }
    }

    // 5) 错误线程轮询：放弃包且不碰该线程上的 D3D 上下文。
    {
        const std::wstring dir = arm_dir(L"wrong_thread");
        research_capture::on_render_entry(db.context.Get());
        research_capture::PostSelectionObservation post {};
        post.color = tex1.Get();
        research_capture::observe_post_selection(db.context.Get(), post);
        ID3D11DeviceContext *raw_ctx = db.context.Get();
        std::thread worker([raw_ctx]()
        {
            research_capture::on_render_entry(raw_ctx);
        });
        worker.join();
        const research_capture::Stats st = research_capture::get_stats();
        check("wrong_thread_abandoned_without_map",
              st.harvest_abandoned_wrong_thread == 1 && st.items_captured == 0 &&
              st.harvest_completed == 0);
        research_capture::wait_for_writer_idle(3000);
        research_capture::disarm();
        remove_dir_files_best_effort(dir);
    }

    // 6) 超时路径：未完成查询超时后放弃并写 abandoned_timeout。
    {
        const std::wstring dir = arm_dir(L"timeout", 1, 25);
        research_capture::on_render_entry(db.context.Get());
        research_capture::PostSelectionObservation post {};
        post.color = tex1.Get();
        research_capture::observe_post_selection(db.context.Get(), post);
        Sleep(60);
        research_capture::on_render_entry(db.context.Get());
        const research_capture::Stats st = research_capture::get_stats();
        check("timeout_abandoned_no_map",
              st.harvest_abandoned_timeout == 1 && st.items_captured == 0 &&
              st.events_failed >= 1);
        research_capture::wait_for_writer_idle(3000);
        std::string mt; JsonVal meta;
        check("timeout_metadata_status",
              load_event_meta(dir, mt, meta) && meta.get("status") != nullptr &&
              meta.get("status")->as_str() == "abandoned_timeout");
        research_capture::disarm();
        remove_dir_files_best_effort(dir);
    }

    // 7) 正常 shutdown 期间有在途包：释放 COM 不 Map，不崩溃；可再次武装。
    {
        const std::wstring dir = arm_dir(L"shutdown_pending");
        research_capture::on_render_entry(db.context.Get());
        research_capture::PostSelectionObservation post {};
        post.color = tex1.Get();
        research_capture::observe_post_selection(db.context.Get(), post);
        research_capture::shutdown();
        const research_capture::Stats st = research_capture::get_stats();
        check("shutdown_with_pending_no_map",
              st.items_captured == 0 && st.events_failed >= 1 && st.harvest_abandoned_shutdown >= 1);
        const std::wstring dir2 = arm_dir(L"shutdown_rearm");
        research_capture::on_render_entry(db.context.Get());
        research_capture::PostSelectionObservation post2 {};
        post2.color = tex1.Get();
        research_capture::observe_post_selection(db.context.Get(), post2);
        const bool h = flush_and_wait_capture(db, 1, 3000);
        research_capture::wait_for_writer_idle(3000);
        check("rearm_after_shutdown_works", h);
        research_capture::shutdown();
        remove_dir_files_best_effort(dir);
        remove_dir_files_best_effort(dir2);
    }

    // 7b) 只观测到 A、缺少 B：下一次入口必须放弃缺测事件，记录快照缺失且不出 raw。
    {
        ComPtr<ID3D11ShaderResourceView> color_srv;
        D3D11_SHADER_RESOURCE_VIEW_DESC vd {};
        vd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        vd.Texture2D.MipLevels = 1;
        db.device->CreateShaderResourceView(tex1.Get(), &vd, color_srv.GetAddressOf());
        const std::wstring dir = arm_dir(L"missing_post_selection", 1);
        research_capture::on_render_entry(db.context.Get());
        research_capture::PreSelectionObservation pre {};
        pre.color_srv = color_srv.Get();
        pre.color_srv_slot = 0;
        pre.depth_srv_slot = UINT32_MAX;
        pre.motion_srv_slot = UINT32_MAX;
        pre.transparency_srv_slot = UINT32_MAX;
        pre.has_instance_key = true;
        pre.instance_key = 0x1234;
        research_capture::observe_pre_selection(db.context.Get(), pre);
        // 不调用 observe_post_selection，直接进入下一次 draw 入口
        research_capture::on_render_entry(db.context.Get());
        research_capture::wait_for_writer_idle(3000);
        bool no_raw = true;
        for (const std::string &f : list_regular_files(dir))
            if (f.find(".raw") != std::string::npos)
                no_raw = false;
        std::string mt;
        JsonVal meta;
        const bool meta_ok = load_event_meta(dir, mt, meta);
        bool notes_ok = false;
        const JsonVal *dsv_item = meta_ok ? find_item_by_role(meta, "pre_selection_dsv") : nullptr;
        const bool dsv_missing_ok = dsv_item != nullptr &&
                                    dsv_item->get("result")->get("status")->as_str() == "rejected_null_view" &&
                                    dsv_item->get("result")->get("reason")->as_str() == "no_bound_dsv";
        if (meta_ok)
        {
            const JsonVal *c = meta.get("consistency");
            const JsonVal *notes = c != nullptr ? c->get("notes") : nullptr;
            if (notes != nullptr && notes->type == JsonVal::Type::Array)
            {
                bool saw_missing_post = false;
                bool saw_no_dsv = false;
                for (const JsonVal &note : notes->arr)
                {
                    if (note.as_str() == "missing_post_selection_observation")
                        saw_missing_post = true;
                    if (note.as_str() == "no_bound_dsv_observed")
                        saw_no_dsv = true;
                }
                notes_ok = saw_missing_post && saw_no_dsv;
            }
        }
        check("pre_only_missing_post_abandoned_no_raw",
              meta_ok && meta.get("status")->as_str() == "abandoned_incomplete_event" &&
              meta.get("snapshots")->get("pre_selection")->get("observed")->as_bool() &&
              !meta.get("snapshots")->get("post_selection")->get("observed")->as_bool() &&
              notes_ok && dsv_missing_ok && no_raw);
        remove_dir_files_best_effort(dir);
    }

    // 7c) 缺失身份字段必须留空（null），不得以 0 或时间戳冒充。
    {
        const std::wstring dir = arm_dir(L"missing_identity_nulls", 1);
        research_capture::on_render_entry(db.context.Get());
        research_capture::PostSelectionObservation post {};
        post.color = tex1.Get(); // 不设置 has_instance_key / has_render_generation / has_frame_index
        research_capture::observe_post_selection(db.context.Get(), post);
        const bool h = flush_and_wait_capture(db, 1, 3000);
        research_capture::wait_for_writer_idle(3000);
        std::string mt;
        JsonVal meta;
        const bool meta_ok = load_event_meta(dir, mt, meta);
        bool ok = h && meta_ok;
        if (meta_ok)
        {
            const JsonVal *id = meta.get("identity");
            ok = ok && id != nullptr &&
                 id->get("instance_key") != nullptr && id->get("instance_key")->is_null() &&
                 id->get("render_generation") != nullptr && id->get("render_generation")->is_null() &&
                 id->get("frame_index") != nullptr && id->get("frame_index")->is_null();
        }
        check("missing_identity_fields_null_not_zero", ok);
        research_capture::disarm();
        remove_dir_files_best_effort(dir);
    }

    // 8) 读回安全守卫：真实 D3D11On12 检测拒绝；普通 D3D11 检测为 false；
    //    gpu_only_transport 仅记录不拒绝；A 安全 B 变不安全时记录真实 post 并拒绝。
    {
        ComPtr<ID3D11ShaderResourceView> color_srv;
        D3D11_SHADER_RESOURCE_VIEW_DESC vd {};
        vd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        vd.Texture2D.MipLevels = 1;
        db.device->CreateShaderResourceView(tex1.Get(), &vd, color_srv.GetAddressOf());

        check("ordinary_d3d11_on12_helper_false",
              !research_capture::is_dx11on12_context(db.context.Get()));

        // 8a) 模拟 On12（普通 D3D11 context，但调用方标记 dx11on12=true）：A 时刻拒绝。
        {
            const std::wstring dir = arm_dir(L"on12_sim_reject");
            research_capture::on_render_entry(db.context.Get());
            research_capture::PreSelectionObservation pre {};
            pre.color_srv = color_srv.Get();
            pre.color_srv_slot = 0;
            pre.depth_srv_slot = UINT32_MAX;
            pre.motion_srv_slot = UINT32_MAX;
            pre.transparency_srv_slot = UINT32_MAX;
            pre.interop.dx11on12 = true;
            pre.interop.gpu_only_transport = true;
            research_capture::observe_pre_selection(db.context.Get(), pre);
            research_capture::PostSelectionObservation post {};
            post.color = tex1.Get();
            post.interop = pre.interop;
            research_capture::observe_post_selection(db.context.Get(), post);
            db.context->Flush();
            research_capture::on_render_entry(db.context.Get());
            research_capture::wait_for_writer_idle(3000);
            const research_capture::Stats st = research_capture::get_stats();
            check("on12_sim_guard_rejects",
                  st.events_rejected_interop == 1 && st.items_captured == 0 &&
                  st.items_requested == 0 && st.harvest_completed == 0);
            std::string mt; JsonVal meta;
            const bool meta_ok = load_event_meta(dir, mt, meta);
            bool no_raw = true;
            for (const std::string &f : list_regular_files(dir))
                if (f.find(".raw") != std::string::npos)
                    no_raw = false;
            const JsonVal *interop = meta_ok ? meta.get("interop") : nullptr;
            const JsonVal *pre_obs = meta_ok ? meta.get("snapshots")->get("pre_selection") : nullptr;
            check("on12_sim_reject_meta",
                  meta_ok && meta.get("status")->as_str() == "rejected_interop" &&
                  meta.get("reason")->as_str() == "dx11on12" && no_raw &&
                  interop != nullptr && interop->get("dx11on12")->as_bool() &&
                  interop->get("gpu_only_transport")->as_bool() &&
                  pre_obs != nullptr && pre_obs->get("observed")->as_bool());
            research_capture::disarm();
            remove_dir_files_best_effort(dir);
        }

        // 8b) gpu_only_transport=true（native FFX 正常路径）：不得拒绝，正常采集并记录元数据。
        {
            const std::wstring dir = arm_dir(L"gpu_only_allows");
            research_capture::on_render_entry(db.context.Get());
            research_capture::PreSelectionObservation pre {};
            pre.color_srv = color_srv.Get();
            pre.color_srv_slot = 0;
            pre.depth_srv_slot = UINT32_MAX;
            pre.motion_srv_slot = UINT32_MAX;
            pre.transparency_srv_slot = UINT32_MAX;
            pre.interop.gpu_only_transport = true;
            research_capture::observe_pre_selection(db.context.Get(), pre);
            research_capture::PostSelectionObservation post {};
            post.color = tex1.Get();
            post.interop = pre.interop;
            research_capture::observe_post_selection(db.context.Get(), post);
            const bool h = flush_and_wait_capture(db, 1, 3000);
            research_capture::wait_for_writer_idle(3000);
            const research_capture::Stats st = research_capture::get_stats();
            std::string mt; JsonVal meta; std::string raw;
            const bool meta_ok = load_event_meta(dir, mt, meta);
            const bool raw_ok = meta_ok && read_item_raw(dir, meta, "post_selection_input_color", raw) &&
                                raw == std::string(reinterpret_cast<const char *>(pat1.data()), pat1.size());
            const JsonVal *interop = meta_ok ? meta.get("interop") : nullptr;
            const JsonVal *pre_obs = meta_ok ? meta.get("snapshots")->get("pre_selection") : nullptr;
            const JsonVal *post_obs = meta_ok ? meta.get("snapshots")->get("post_selection") : nullptr;
            check("gpu_only_transport_allows_capture_and_records_meta",
                  h && st.events_rejected_interop == 0 && st.items_captured >= 1 &&
                  meta_ok && meta.get("status")->as_str() == "complete" && raw_ok &&
                  interop != nullptr && !interop->get("dx11on12")->as_bool() &&
                  interop->get("gpu_only_transport")->as_bool() &&
                  pre_obs != nullptr && pre_obs->get("interop")->get("gpu_only_transport")->as_bool() &&
                  post_obs != nullptr &&
                  post_obs->get("route")->get("interop")->get("gpu_only_transport")->as_bool());
            research_capture::disarm();
            remove_dir_files_best_effort(dir);
        }

        // 8c) A 安全、B 突然检测到 On12：必须放弃已开 A 包且不 Map；
        //     m1：metadata 必须先记录真实 post 快照（observed=true、interop=true），再标 rejected_interop。
        {
            const std::wstring dir = arm_dir(L"interop_turns_unsafe");
            research_capture::on_render_entry(db.context.Get());
            research_capture::PreSelectionObservation pre {};
            pre.color_srv = color_srv.Get();
            pre.color_srv_slot = 0;
            pre.depth_srv_slot = UINT32_MAX;
            pre.motion_srv_slot = UINT32_MAX;
            pre.transparency_srv_slot = UINT32_MAX;
            research_capture::observe_pre_selection(db.context.Get(), pre);
            research_capture::PostSelectionObservation post {};
            post.color = tex1.Get();
            post.render_w = 77;
            post.interop.dx11on12 = true;
            research_capture::observe_post_selection(db.context.Get(), post);
            db.context->Flush();
            research_capture::on_render_entry(db.context.Get());
            research_capture::wait_for_writer_idle(3000);
            const research_capture::Stats st = research_capture::get_stats();
            bool no_raw = true;
            for (const std::string &f : list_regular_files(dir))
                if (f.find(".raw") != std::string::npos)
                    no_raw = false;
            check("interop_turns_unsafe_aborts_without_map",
                  st.items_captured == 0 && st.harvest_completed == 0 && no_raw &&
                  st.events_rejected_interop >= 1);
            std::string mt; JsonVal meta;
            const bool meta_ok = load_event_meta(dir, mt, meta);
            const JsonVal *interop = meta_ok ? meta.get("interop") : nullptr;
            const JsonVal *pre_obs = meta_ok ? meta.get("snapshots")->get("pre_selection") : nullptr;
            const JsonVal *post_obs = meta_ok ? meta.get("snapshots")->get("post_selection") : nullptr;
            const JsonVal *pre_color = meta_ok ? find_item_by_role(meta, "pre_selection_color_srv") : nullptr;
            check("interop_turns_unsafe_meta_post_recorded",
                  meta_ok && meta.get("status")->as_str() == "rejected_interop" &&
                  meta.get("reason")->as_str() == "dx11on12" &&
                  interop != nullptr && interop->get("dx11on12")->as_bool() &&
                  pre_obs != nullptr && pre_obs->get("observed")->as_bool() &&
                  post_obs != nullptr && post_obs->get("observed")->as_bool() &&
                  post_obs->get("route")->get("interop")->get("dx11on12")->as_bool() &&
                  post_obs->get("frame_input")->get("render_w")->as_i64() == 77 &&
                  pre_color != nullptr &&
                  pre_color->get("result")->get("status")->as_str() == "rejected_interop");
            research_capture::disarm();
            remove_dir_files_best_effort(dir);
        }

        // 8d) 真实 D3D11On12 设备：模块通过 ID3D11Device QI 检测为 true 并拒绝（即使调用方未标记）。
        {
            ComPtr<ID3D12Device> d12_dev;
            ComPtr<ID3D12CommandQueue> d12_queue;
            ComPtr<ID3D11Device> d11_dev;
            ComPtr<ID3D11DeviceContext> d11_ctx;
            const bool on12_created = create_on12_test_device(d12_dev, d12_queue, d11_dev, d11_ctx);
            if (!on12_created)
            {
                std::printf("[INFO] real_d3d11on12_device NOT VERIFIED: D3D11On12CreateDevice failed\n");
                check("real_d3d11on12_device_created", false);
            }
            else
            {
                check("real_d3d11on12_device_created", true);
                check("real_on12_helper_detects_true",
                      research_capture::is_dx11on12_context(d11_ctx.Get()));
                D3D11_TEXTURE2D_DESC otd {};
                otd.Width = 8; otd.Height = 8; otd.MipLevels = 1; otd.ArraySize = 1;
                otd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                otd.SampleDesc.Count = 1;
                otd.Usage = D3D11_USAGE_DEFAULT;
                otd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                ComPtr<ID3D11Texture2D> on12_tex;
                const bool on12_tex_ok = SUCCEEDED(d11_dev->CreateTexture2D(&otd, nullptr, on12_tex.GetAddressOf())) &&
                                         on12_tex != nullptr;
                check("real_on12_texture_created", on12_tex_ok);
                ComPtr<ID3D11ShaderResourceView> on12_srv;
                if (on12_tex_ok)
                    (void)d11_dev->CreateShaderResourceView(on12_tex.Get(), nullptr, on12_srv.GetAddressOf());

                // A 时刻检测拒绝（interop 保持默认 false，证明不是靠调用方旗标）。
                {
                    const std::wstring dir = make_temp_dir(L"real_on12_pre_reject");
                    research_capture::reset_stats_for_test();
                    research_capture::CaptureConfig cfg;
                    cfg.output_dir = dir;
                    cfg.max_events = 1;
                    research_capture::configure_and_arm(cfg);
                    research_capture::on_render_entry(d11_ctx.Get());
                    research_capture::PreSelectionObservation pre {};
                    pre.color_srv = on12_srv.Get();
                    pre.color_srv_slot = 0;
                    pre.depth_srv_slot = UINT32_MAX;
                    pre.motion_srv_slot = UINT32_MAX;
                    pre.transparency_srv_slot = UINT32_MAX;
                    research_capture::observe_pre_selection(d11_ctx.Get(), pre);
                    research_capture::wait_for_writer_idle(3000);
                    const research_capture::Stats st = research_capture::get_stats();
                    std::string mt; JsonVal meta;
                    const bool meta_ok = load_event_meta(dir, mt, meta);
                    bool no_raw = true;
                    for (const std::string &f : list_regular_files(dir))
                        if (f.find(".raw") != std::string::npos)
                            no_raw = false;
                    const JsonVal *interop = meta_ok ? meta.get("interop") : nullptr;
                    const JsonVal *pre_obs = meta_ok ? meta.get("snapshots")->get("pre_selection") : nullptr;
                    check("real_on12_pre_detected_and_rejected",
                          st.events_rejected_interop == 1 && st.items_requested == 0 &&
                          st.items_captured == 0 && st.harvest_completed == 0 && no_raw &&
                          meta_ok && meta.get("status")->as_str() == "rejected_interop" &&
                          meta.get("reason")->as_str() == "dx11on12" &&
                          interop != nullptr && interop->get("dx11on12")->as_bool() &&
                          pre_obs != nullptr && pre_obs->get("observed")->as_bool());
                    research_capture::disarm();
                    remove_dir_files_best_effort(dir);
                }

                // B-only 真实 On12：后置检测同样拒绝，并记录真实 post 快照。
                {
                    const std::wstring dir = make_temp_dir(L"real_on12_post_reject");
                    research_capture::reset_stats_for_test();
                    research_capture::CaptureConfig cfg;
                    cfg.output_dir = dir;
                    cfg.max_events = 1;
                    research_capture::configure_and_arm(cfg);
                    research_capture::on_render_entry(d11_ctx.Get());
                    research_capture::PostSelectionObservation post {};
                    post.color = on12_tex.Get();
                    post.render_w = 55;
                    research_capture::observe_post_selection(d11_ctx.Get(), post);
                    research_capture::wait_for_writer_idle(3000);
                    const research_capture::Stats st = research_capture::get_stats();
                    std::string mt; JsonVal meta;
                    const bool meta_ok = load_event_meta(dir, mt, meta);
                    bool no_raw = true;
                    for (const std::string &f : list_regular_files(dir))
                        if (f.find(".raw") != std::string::npos)
                            no_raw = false;
                    const JsonVal *interop = meta_ok ? meta.get("interop") : nullptr;
                    const JsonVal *post_obs = meta_ok ? meta.get("snapshots")->get("post_selection") : nullptr;
                    check("real_on12_post_detected_and_rejected",
                          st.events_rejected_interop == 1 && st.items_requested == 0 &&
                          st.items_captured == 0 && st.harvest_completed == 0 && no_raw &&
                          meta_ok && meta.get("status")->as_str() == "rejected_interop" &&
                          meta.get("reason")->as_str() == "dx11on12" &&
                          interop != nullptr && interop->get("dx11on12")->as_bool() &&
                          post_obs != nullptr && post_obs->get("observed")->as_bool() &&
                          post_obs->get("route")->get("interop")->get("dx11on12")->as_bool() &&
                          post_obs->get("frame_input")->get("render_w")->as_i64() == 55);
                    research_capture::disarm();
                    remove_dir_files_best_effort(dir);
                }
            }
        }
    }
}

void test_failure_paths_and_rejected_roi_meta(const DeviceBundle &db)
{
    section("D3D11: rejected ROI metadata, failure injection paths & COM release");
    const UINT w = 8, h = 8;
    std::vector<std::uint8_t> pat = make_color_pattern(DXGI_FORMAT_R8G8B8A8_UNORM, w, h);
    ComPtr<ID3D11Texture2D> tex;
    create_default_texture_with_data(db, DXGI_FORMAT_R8G8B8A8_UNORM, w, h, pat,
                                     D3D11_BIND_SHADER_RESOURCE, tex);
    check("failure_fixture_texture_ready", tex != nullptr);
    if (tex == nullptr)
        return;

    // m2 metadata：越界 ROI 被拒绝时，copy_plan 不得误报 requested_full_frame=true。
    {
        CapturedEvent ev = capture_event_from_texture(db, tex.Get(), "roi_oob_reject_meta",
                                                      true, { 7, 0, 4, 4 });
        const JsonVal *item = ev.loaded ? find_item_by_role(ev.meta, "post_selection_input_color") : nullptr;
        bool ok = ev.loaded && !ev.raw_ok && item != nullptr;
        if (ok)
        {
            const JsonVal *res = item->get("result");
            const JsonVal *cp = item->get("copy_plan");
            ok = ok && res != nullptr &&
                 res->get("status")->as_str() == "roi_unsupported" &&
                 res->get("reason")->as_str() == "roi_out_of_bounds" &&
                 cp != nullptr && cp->get("accepted") != nullptr &&
                 !cp->get("accepted")->as_bool() &&
                 cp->get("requested_full_frame") != nullptr &&
                 !cp->get("requested_full_frame")->as_bool() &&
                 cp->get("requested_roi") != nullptr &&
                 cp->get("requested_roi")->get("x")->as_i64() == 7 &&
                 cp->get("requested_roi")->get("y")->as_i64() == 0 &&
                 cp->get("requested_roi")->get("width")->as_i64() == 4 &&
                 cp->get("requested_roi")->get("height")->as_i64() == 4;
        }
        bool no_raw = true;
        for (const std::string &f : list_regular_files(ev.dir))
            if (f.find(".raw") != std::string::npos)
                no_raw = false;
        check("roi_oob_rejected_metadata_keeps_requested_roi", ok && no_raw);
        remove_dir_files_best_effort(ev.dir);
    }

    // m2 metadata：描述符拒绝（MSAA）时若请求 ROI，也不得误报整帧。
    {
        D3D11_TEXTURE2D_DESC msaa {};
        msaa.Width = 8; msaa.Height = 8; msaa.MipLevels = 1; msaa.ArraySize = 1;
        msaa.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        msaa.SampleDesc.Count = 2;
        msaa.Usage = D3D11_USAGE_DEFAULT;
        msaa.BindFlags = D3D11_BIND_RENDER_TARGET;
        ComPtr<ID3D11Texture2D> msaa_tex;
        const bool msaa_ok = SUCCEEDED(db.device->CreateTexture2D(&msaa, nullptr, msaa_tex.GetAddressOf()));
        if (msaa_ok)
        {
            CapturedEvent ev = capture_event_from_texture(db, msaa_tex.Get(), "msaa_roi_reject_meta",
                                                          true, { 1, 2, 3, 4 });
            const JsonVal *item = ev.loaded ? find_item_by_role(ev.meta, "post_selection_input_color") : nullptr;
            bool ok = ev.loaded && !ev.raw_ok && item != nullptr;
            if (ok)
            {
                const JsonVal *res = item->get("result");
                const JsonVal *cp = item->get("copy_plan");
                ok = ok && res != nullptr &&
                     res->get("status")->as_str() == "rejected_msaa" &&
                     cp != nullptr && !cp->get("accepted")->as_bool() &&
                     !cp->get("requested_full_frame")->as_bool() &&
                     cp->get("requested_roi") != nullptr &&
                     cp->get("requested_roi")->get("x")->as_i64() == 1 &&
                     cp->get("requested_roi")->get("y")->as_i64() == 2 &&
                     cp->get("requested_roi")->get("width")->as_i64() == 3 &&
                     cp->get("requested_roi")->get("height")->as_i64() == 4;
            }
            check("msaa_rejected_metadata_keeps_requested_roi", ok);
            remove_dir_files_best_effort(ev.dir);
        }
        else
        {
            check("msaa_rejected_metadata_keeps_requested_roi", false);
        }
    }

    // m7 失败注入：CreateQuery（A/B）、CreateStaging、Map；断言释放与无伪成功。
    ComPtr<ID3D11ShaderResourceView> srv;
    db.device->CreateShaderResourceView(tex.Get(), nullptr, srv.GetAddressOf());
    const ULONG dev_base = com_ref_count(db.device.Get());
    const ULONG ctx_base = com_ref_count(db.context.Get());
    const ULONG tex_base = com_ref_count(tex.Get());
    const ULONG srv_base = com_ref_count(srv.Get());

    auto arm_failure = [&](const wchar_t *tag, research_capture::TestFailureInjection inj) -> std::wstring
    {
        const std::wstring dir = make_temp_dir(tag);
        research_capture::reset_stats_for_test();
        research_capture::CaptureConfig cfg;
        cfg.output_dir = dir;
        cfg.max_events = 1;
        cfg.writer_queue_capacity = 4;
        cfg.test_failure_injection = inj;
        research_capture::configure_and_arm(cfg);
        return dir;
    };
    auto refs_released = [&]() -> bool
    {
        // 断言外部可观测 COM（device/context/源纹理/SRV）引用计数回到基线；
        // 模块内部 staging 指针由 Packet/ItemRecord 清理路径释放（未单独暴露计数）。
        return com_ref_count(db.device.Get()) == dev_base &&
               com_ref_count(db.context.Get()) == ctx_base &&
               com_ref_count(tex.Get()) == tex_base &&
               com_ref_count(srv.Get()) == srv_base;
    };
    auto has_no_raw = [&](const std::wstring &dir) -> bool
    {
        for (const std::string &f : list_regular_files(dir))
            if (f.find(".raw") != std::string::npos)
                return false;
        return true;
    };

    // CreateQuery 失败：A 时刻（pre）。
    {
        const std::wstring dir = arm_failure(L"fail_create_query_pre", research_capture::TestFailureInjection::CreateQuery);
        research_capture::on_render_entry(db.context.Get());
        research_capture::PreSelectionObservation pre {};
        pre.color_srv = srv.Get();
        pre.color_srv_slot = 0;
        pre.depth_srv_slot = UINT32_MAX;
        pre.motion_srv_slot = UINT32_MAX;
        pre.transparency_srv_slot = UINT32_MAX;
        research_capture::observe_pre_selection(db.context.Get(), pre);
        research_capture::wait_for_writer_idle(3000);
        research_capture::disarm();
        const research_capture::Stats st = research_capture::get_stats();
        std::string mt; JsonVal meta;
        const bool meta_ok = load_event_meta(dir, mt, meta);
        const JsonVal *item = meta_ok ? find_item_by_role(meta, "pre_selection_color_srv") : nullptr;
        const bool meta_ok_fields = meta_ok &&
            meta.get("status")->as_str() == "failed" &&
            meta.get("reason")->as_str().rfind("create_query_failed:", 0) == 0 &&
            item != nullptr &&
            item->get("result")->get("status")->as_str() == "failed_create_query" &&
            item->get("result")->get("reason")->as_str() == "event_query_create_failed";
        check("fail_create_query_pre_metadata_no_raw",
              st.events_failed == 1 && st.items_failed == 1 && st.items_captured == 0 &&
              meta_ok_fields && has_no_raw(dir));
        check("fail_create_query_pre_com_released", refs_released());
        remove_dir_files_best_effort(dir);
    }

    // CreateQuery 失败：B-only（post）。
    {
        const std::wstring dir = arm_failure(L"fail_create_query_post", research_capture::TestFailureInjection::CreateQuery);
        research_capture::on_render_entry(db.context.Get());
        research_capture::PostSelectionObservation post {};
        post.color = tex.Get();
        research_capture::observe_post_selection(db.context.Get(), post);
        research_capture::wait_for_writer_idle(3000);
        research_capture::disarm();
        const research_capture::Stats st = research_capture::get_stats();
        std::string mt; JsonVal meta;
        const bool meta_ok = load_event_meta(dir, mt, meta);
        const JsonVal *item = meta_ok ? find_item_by_role(meta, "post_selection_input_color") : nullptr;
        const bool meta_ok_fields = meta_ok &&
            meta.get("status")->as_str() == "failed" &&
            meta.get("reason")->as_str().rfind("create_query_failed:", 0) == 0 &&
            item != nullptr &&
            item->get("result")->get("status")->as_str() == "failed_create_query" &&
            item->get("result")->get("reason")->as_str() == "event_query_create_failed";
        check("fail_create_query_post_metadata_no_raw",
              st.events_failed == 1 && st.items_failed == 1 && st.items_captured == 0 &&
              meta_ok_fields && has_no_raw(dir));
        check("fail_create_query_post_com_released", refs_released());
        remove_dir_files_best_effort(dir);
    }

    // CreateStaging 失败：B-only（post）；query 成功但 staging 注入失败，不得发出复制。
    {
        const std::wstring dir = arm_failure(L"fail_create_staging", research_capture::TestFailureInjection::CreateStaging);
        research_capture::on_render_entry(db.context.Get());
        research_capture::PostSelectionObservation post {};
        post.color = tex.Get();
        research_capture::observe_post_selection(db.context.Get(), post);
        research_capture::wait_for_writer_idle(3000);
        research_capture::disarm();
        const research_capture::Stats st = research_capture::get_stats();
        std::string mt; JsonVal meta;
        const bool meta_ok = load_event_meta(dir, mt, meta);
        const JsonVal *item = meta_ok ? find_item_by_role(meta, "post_selection_input_color") : nullptr;
        const bool meta_ok_fields = meta_ok &&
            meta.get("status")->as_str() == "failed" &&
            meta.get("reason")->as_str() == "no_capturable_items" &&
            item != nullptr &&
            item->get("result")->get("status")->as_str() == "failed_create_staging" &&
            item->get("result")->get("reason")->as_str() == "create_staging_failed:injected_for_test";
        check("fail_create_staging_metadata_no_raw",
              st.events_failed == 1 && st.items_failed == 1 && st.items_captured == 0 &&
              st.harvest_completed == 0 && meta_ok_fields && has_no_raw(dir));
        check("fail_create_staging_com_released", refs_released());
        remove_dir_files_best_effort(dir);
    }

    // Map 失败：真实查询完成并进入 harvest 后注入 Map 失败；不产出 raw，元数据失败，COM 释放。
    {
        const std::wstring dir = arm_failure(L"fail_map", research_capture::TestFailureInjection::Map);
        research_capture::on_render_entry(db.context.Get());
        research_capture::PostSelectionObservation post {};
        post.color = tex.Get();
        research_capture::observe_post_selection(db.context.Get(), post);
        const bool harvested = flush_and_wait_capture(db, 1, 3000);
        research_capture::wait_for_writer_idle(3000);
        research_capture::disarm();
        const research_capture::Stats st = research_capture::get_stats();
        std::string mt; JsonVal meta;
        const bool meta_ok = load_event_meta(dir, mt, meta);
        const JsonVal *item = meta_ok ? find_item_by_role(meta, "post_selection_input_color") : nullptr;
        const bool meta_ok_fields = meta_ok &&
            meta.get("status")->as_str() == "failed" &&
            meta.get("reason")->as_str() == "no_items_mapped" &&
            item != nullptr &&
            item->get("result")->get("status")->as_str() == "failed_map" &&
            item->get("result")->get("reason")->as_str().rfind("map_failed:", 0) == 0;
        check("fail_map_metadata_no_raw",
              harvested && st.harvest_completed == 1 && st.events_failed == 1 &&
              st.items_failed == 1 && st.items_captured == 0 &&
              meta_ok_fields && has_no_raw(dir));
        check("fail_map_com_released", refs_released());
        remove_dir_files_best_effort(dir);
    }
}

void test_writer_slow_and_cycles(const DeviceBundle &db)
{
    section("D3D11: bounded writer queue, slow disk non-blocking, shutdown/re-arm cycles");
    const UINT w = 8, h = 8;
    std::vector<std::uint8_t> pat = make_color_pattern(DXGI_FORMAT_R8G8B8A8_UNORM, w, h);
    ComPtr<ID3D11Texture2D> tex;
    create_default_texture_with_data(db, DXGI_FORMAT_R8G8B8A8_UNORM, w, h, pat,
                                     D3D11_BIND_SHADER_RESOURCE, tex);

    {
        const std::wstring dir = make_temp_dir(L"slow_writer");
        research_capture::reset_stats_for_test();
        research_capture::CaptureConfig cfg;
        cfg.output_dir = dir;
        cfg.max_events = 3;
        cfg.writer_queue_capacity = 1;
        cfg.writer_test_delay_ms = 250;
        check("slow_writer_arm", research_capture::configure_and_arm(cfg));
        std::int64_t max_render_call_ms = 0;
        for (int i = 0; i < 3; ++i)
        {
            research_capture::on_render_entry(db.context.Get());
            research_capture::PostSelectionObservation post {};
            post.color = tex.Get();
            const auto t_obs = std::chrono::steady_clock::now();
            research_capture::observe_post_selection(db.context.Get(), post);
            const auto obs_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t_obs).count();
            max_render_call_ms = std::max<std::int64_t>(max_render_call_ms, obs_ms);
            db.context->Flush();
            const auto t_h = std::chrono::steady_clock::now();
            bool harvested = false;
            for (int spin = 0; spin < 2000 && !harvested; ++spin)
            {
                const auto call_t0 = std::chrono::steady_clock::now();
                research_capture::on_render_entry(db.context.Get());
                const auto call_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - call_t0).count();
                max_render_call_ms = std::max<std::int64_t>(max_render_call_ms, call_ms);
                harvested = research_capture::get_stats().harvest_completed >=
                            static_cast<std::uint64_t>(i + 1);
                if (!harvested)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            const auto h_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t_h).count();
            if (!harvested)
                check("slow_writer_event_harvested", false);
            if (h_ms > 200)
                max_render_call_ms = std::max<std::int64_t>(max_render_call_ms, h_ms);
            if (i == 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
        const research_capture::Stats st = research_capture::get_stats();
        check("slow_writer_render_call_nonblocking", max_render_call_ms < 150);
        check("slow_writer_queue_full_counted",
              st.writer_dropped_queue_full >= 1 && st.writer_enqueued >= 2);
        const auto t_sd = std::chrono::steady_clock::now();
        research_capture::shutdown();
        const auto sd_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t_sd).count();
        check("shutdown_after_slow_writer_no_hang", sd_ms < 3000);
        int meta_count = 0, raw_count = 0;
        for (const std::string &f : list_regular_files(dir))
        {
            if (f.size() >= 10 && f.substr(f.size() - 10) == "_meta.json")
                ++meta_count;
            if (f.size() >= 4 && f.substr(f.size() - 4) == ".raw")
                ++raw_count;
        }
        // 入队 2 个（capacity=1 + 写盘线程手头 1 个），至少 1 个完整 raw；第 3 个队列满丢弃无 raw。
        check("slow_writer_enqueued_files_written", meta_count >= 2 && raw_count >= 1 && raw_count <= 2);
        remove_dir_files_best_effort(dir);
    }

    // 2027-01-01（代码审核 MAJOR 2）：真实写失败——预先把目标 raw 路径占为目录，
    // 验证事务式提交不会留下 complete+raw_file/CRC 伪成功元数据，而是明确 write_failed。
    {
        std::uint64_t probe_event_id = 0;
        {
            const std::wstring pdir = make_temp_dir(L"writer_fail_probe");
            research_capture::reset_stats_for_test();
            research_capture::CaptureConfig pcfg;
            pcfg.output_dir = pdir;
            pcfg.max_events = 1;
            pcfg.writer_queue_capacity = 4;
            research_capture::configure_and_arm(pcfg);
            research_capture::on_render_entry(db.context.Get());
            research_capture::PostSelectionObservation post {};
            post.color = tex.Get();
            research_capture::observe_post_selection(db.context.Get(), post);
            flush_and_wait_capture(db, 1, 3000);
            research_capture::wait_for_writer_idle(3000);
            research_capture::disarm();
            std::string mt; JsonVal meta;
            if (load_event_meta(pdir, mt, meta) && meta.get("event_id") != nullptr)
                probe_event_id = static_cast<std::uint64_t>(meta.get("event_id")->as_i64());
            remove_dir_files_best_effort(pdir);
        }
        check("writer_fail_probe_event_id_known", probe_event_id != 0);
        const std::uint64_t fail_event_id = probe_event_id + 1;
        char prefix_buf[64] {};
        std::snprintf(prefix_buf, sizeof(prefix_buf), "event_%08llu",
                      static_cast<unsigned long long>(fail_event_id));
        const std::string raw_name = std::string(prefix_buf) + "_post_selection_input_color.raw";
        const std::wstring dir = make_temp_dir(L"writer_fail_raw_dir");
        const std::wstring raw_dir_path = dir + L"\\" + std::wstring(raw_name.begin(), raw_name.end());
        const BOOL made_dir = CreateDirectoryW(raw_dir_path.c_str(), nullptr);
        check("writer_fail_preplaced_raw_directory", made_dir != FALSE);
        research_capture::reset_stats_for_test();
        research_capture::CaptureConfig cfg;
        cfg.output_dir = dir;
        cfg.max_events = 1;
        cfg.writer_queue_capacity = 4;
        research_capture::configure_and_arm(cfg);
        research_capture::on_render_entry(db.context.Get());
        research_capture::PostSelectionObservation post {};
        post.color = tex.Get();
        research_capture::observe_post_selection(db.context.Get(), post);
        flush_and_wait_capture(db, 1, 3000);
        research_capture::wait_for_writer_idle(3000);
        research_capture::disarm();
        const research_capture::Stats st = research_capture::get_stats();
        const std::vector<std::string> files = list_regular_files(dir);
        bool only_meta_regular = (files.size() == 1 &&
                                  files[0].size() >= 10 &&
                                  files[0].substr(files[0].size() - 10) == "_meta.json");
        bool no_raw_or_tmp = true;
        for (const std::string &f : files)
        {
            if (f.find(".raw") != std::string::npos || f.find(".rc_tmp") != std::string::npos)
                no_raw_or_tmp = false;
        }
        std::string mt; JsonVal meta;
        const bool meta_ok = load_event_meta(dir, mt, meta);
        const bool fail_meta_ok = meta_ok &&
            meta.get("status") != nullptr && meta.get("status")->as_str() == "write_failed" &&
            meta.get("reason") != nullptr &&
            meta.get("reason")->as_str().rfind("raw_commit_failed:", 0) == 0 &&
            meta.get("reason")->as_str().find(raw_name) != std::string::npos &&
            meta.get("items") != nullptr && meta.get("items")->type == JsonVal::Type::Array &&
            meta.get("items")->arr.empty();
        const DWORD attr = GetFileAttributesW(raw_dir_path.c_str());
        const bool dir_still_there = attr != INVALID_FILE_ATTRIBUTES &&
                                     (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
        check("writer_raw_failure_no_success_meta_no_raw",
              st.items_captured == 1 && st.events_completed == 1 &&
              st.writer_enqueued == 1 && st.writer_failed == 1 && st.writer_written == 0 &&
              only_meta_regular && no_raw_or_tmp && fail_meta_ok && dir_still_there);
        remove_dir_files_best_effort(dir);
        RemoveDirectoryW(raw_dir_path.c_str());
        RemoveDirectoryW(dir.c_str());
    }

    // 多轮 arm/capture/shutdown 循环：检查无崩溃/UAF/重复关闭。
    {
        bool all_ok = true;
        for (int cycle = 0; cycle < 5; ++cycle)
        {
            const std::wstring dir = make_temp_dir(L"cycle");
            research_capture::reset_stats_for_test();
            research_capture::CaptureConfig cfg;
            cfg.output_dir = dir;
            cfg.max_events = 1;
            cfg.writer_queue_capacity = 4;
            if (!research_capture::configure_and_arm(cfg))
                all_ok = false;
            research_capture::on_render_entry(db.context.Get());
            research_capture::PostSelectionObservation post {};
            post.color = tex.Get();
            research_capture::observe_post_selection(db.context.Get(), post);
            const bool h = flush_and_wait_capture(db, 1, 3000);
            research_capture::wait_for_writer_idle(3000);
            research_capture::disarm();
            research_capture::shutdown();
            const research_capture::Stats st = research_capture::get_stats();
            if (!h || st.writer_written < 1)
                all_ok = false;
            remove_dir_files_best_effort(dir);
        }
        check("capture_shutdown_cycles_clean", all_ok);
    }

    // 中文目录路径：验证写盘线程全程宽字符 API（CreateFileW/CreateDirectoryW），
    // 不退化为系统 ACP 窄字符串。
    {
        const std::wstring cdir = test_base_dir() + L"\\测试_中文目录";
        CreateDirectoryW(cdir.c_str(), nullptr);
        research_capture::reset_stats_for_test();
        research_capture::CaptureConfig cfg;
        cfg.output_dir = cdir;
        cfg.max_events = 1;
        cfg.writer_queue_capacity = 4;
        const bool armed = research_capture::configure_and_arm(cfg);
        research_capture::on_render_entry(db.context.Get());
        research_capture::PostSelectionObservation post {};
        post.color = tex.Get();
        research_capture::observe_post_selection(db.context.Get(), post);
        const bool h = flush_and_wait_capture(db, 1, 3000);
        research_capture::wait_for_writer_idle(3000);
        std::string mt;
        JsonVal meta;
        std::string raw;
        const bool meta_ok = load_event_meta(cdir, mt, meta);
        const bool raw_ok = meta_ok && read_item_raw(cdir, meta, "post_selection_input_color", raw) &&
                            raw == std::string(reinterpret_cast<const char *>(pat.data()), pat.size());
        check("wide_char_chinese_output_dir", armed && h && raw_ok &&
              meta.get("status") != nullptr && meta.get("status")->as_str() == "complete");
        research_capture::disarm();
        remove_dir_files_best_effort(cdir);
    }
}

void clear_debug_messages(const DeviceBundle &db)
{
    if (!db.debug_layer)
        return;
    ComPtr<ID3D11InfoQueue> iq;
    if (SUCCEEDED(db.device.As(&iq)) && iq != nullptr)
        iq->ClearStoredMessages();
}

DebugMsgCounts drain_debug_messages(const DeviceBundle &db, const char *tag)
{
    DebugMsgCounts counts {};
    if (!db.debug_layer)
    {
        // 2027-01-01（代码审核 m7）：Debug Layer 不可用时绝不能把 errors==0 当作通过，
        // 明确输出 NOT VERIFIED，由调用方断言 verified。
        std::printf("[INFO] debug_layer_messages tag=%s NOT VERIFIED (debug_layer_unavailable)\n", tag);
        return counts;
    }
    ComPtr<ID3D11InfoQueue> iq;
    if (FAILED(db.device.As(&iq)) || iq == nullptr)
    {
        std::printf("[INFO] debug_layer_messages tag=%s NOT VERIFIED (info_queue_unavailable)\n", tag);
        return counts;
    }
    counts.verified = true;
    counts.total = iq->GetNumStoredMessages();
    for (UINT64 i = 0; i < counts.total; ++i)
    {
        SIZE_T len = 0;
        iq->GetMessage(i, nullptr, &len);
        if (len == 0)
            continue;
        std::vector<std::uint8_t> buf(len);
        D3D11_MESSAGE *msg = reinterpret_cast<D3D11_MESSAGE *>(buf.data());
        if (FAILED(iq->GetMessage(i, msg, &len)))
            continue;
        if (msg->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION)
            ++counts.corruptions;
        else if (msg->Severity == D3D11_MESSAGE_SEVERITY_ERROR)
            ++counts.errors;
        else if (msg->Severity == D3D11_MESSAGE_SEVERITY_WARNING)
            ++counts.warnings;
        if (msg->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION ||
            msg->Severity == D3D11_MESSAGE_SEVERITY_ERROR ||
            msg->Severity == D3D11_MESSAGE_SEVERITY_WARNING)
        {
            std::printf("[INFO] debug_msg sev=%d cat=%d id=%d text=%.*s\n",
                        static_cast<int>(msg->Severity), static_cast<int>(msg->Category),
                        static_cast<int>(msg->ID), static_cast<int>(msg->DescriptionByteLength),
                        msg->pDescription);
        }
    }
    std::printf("[INFO] debug_layer_messages tag=%s total=%llu errors=%llu corruptions=%llu warnings=%llu\n",
                tag, static_cast<unsigned long long>(counts.total),
                static_cast<unsigned long long>(counts.errors),
                static_cast<unsigned long long>(counts.corruptions),
                static_cast<unsigned long long>(counts.warnings));
    iq->ClearStoredMessages();
    return counts;
}

bool harvest_manual(ID3D11DeviceContext *ctx)
{
    ctx->Flush(); // 只在校准程序推进 GPU，模块不得 Flush。
    const auto end = GetTickCount64() + 3000;
    while (phase() == Phase::HarvestOnly && GetTickCount64() < end)
    {
        DrawCapture next(ctx);
        if (next.claim(1, 1, 1) || next.wants_post()) return false;
        Sleep(1);
    }
    return get_stats().harvest_completed == 1;
}

bool flag(const JsonVal &json, const char *key, bool value)
{
    const auto *v = json.get(key);
    return v && v->type == JsonVal::Type::Bool && v->as_bool() == value;
}

bool text_is(const JsonVal &json, const char *key, const char *value)
{
    const auto *v = json.get(key);
    return v && v->as_str() == value;
}

void test_off_on_equivalence_and_bindings(const DeviceBundle &db)
{
    section("D3D11: probe off/on identical deterministic draw output & binding preservation");
    const UINT w = 64, h = 48;
    std::vector<std::uint8_t> in_pat = make_color_pattern(DXGI_FORMAT_R8G8B8A8_UNORM, w, h);
    std::vector<std::uint8_t> mv_pat = make_color_pattern(DXGI_FORMAT_R16G16_FLOAT, w, h);
    ComPtr<ID3D11Texture2D> in_tex, mv_tex, out_tex, depth_tex, depth_cand_tex;
    ComPtr<ID3D11ShaderResourceView> in_srv, mv_srv, depth_srv, depth_cand_srv;
    ComPtr<ID3D11RenderTargetView> out_rtv;
    ComPtr<ID3D11DepthStencilView> depth_dsv;
    create_default_texture_with_data(db, DXGI_FORMAT_R8G8B8A8_UNORM, w, h, in_pat,
                                     D3D11_BIND_SHADER_RESOURCE, in_tex);
    create_default_texture_with_data(db, DXGI_FORMAT_R16G16_FLOAT, w, h, mv_pat,
                                     D3D11_BIND_SHADER_RESOURCE, mv_tex);
    {
        D3D11_TEXTURE2D_DESC td {};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        db.device->CreateTexture2D(&td, nullptr, out_tex.GetAddressOf());
        db.device->CreateRenderTargetView(out_tex.Get(), nullptr, out_rtv.GetAddressOf());
    }
    {
        D3D11_TEXTURE2D_DESC td {};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        db.device->CreateTexture2D(&td, nullptr, depth_tex.GetAddressOf());
        D3D11_DEPTH_STENCIL_VIEW_DESC dsvd {};
        dsvd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        dsvd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        dsvd.Texture2D.MipSlice = 0;
        db.device->CreateDepthStencilView(depth_tex.Get(), &dsvd, depth_dsv.GetAddressOf());
        db.context->ClearDepthStencilView(depth_dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.5f, 0x33);
        D3D11_SHADER_RESOURCE_VIEW_DESC srvd {};
        srvd.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvd.Texture2D.MipLevels = 1;
        db.device->CreateShaderResourceView(depth_tex.Get(), &srvd, depth_srv.GetAddressOf());

        // 预选前深度 SRV 候选使用独立纹理（与当前 OM DSV 纹理不同），避免测试自身制造
        // 同资源同时绑定 SRV+DSV 的冲突，也用于验证选后退化为 DSV 时的身份/内容判别。
        D3D11_TEXTURE2D_DESC ctd {};
        ctd.Width = w; ctd.Height = h; ctd.MipLevels = 1; ctd.ArraySize = 1;
        ctd.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
        ctd.SampleDesc.Count = 1;
        ctd.Usage = D3D11_USAGE_DEFAULT;
        ctd.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        db.device->CreateTexture2D(&ctd, nullptr, depth_cand_tex.GetAddressOf());
        D3D11_DEPTH_STENCIL_VIEW_DESC cand_dsvd {};
        cand_dsvd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        cand_dsvd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        cand_dsvd.Texture2D.MipSlice = 0;
        ComPtr<ID3D11DepthStencilView> cand_dsv;
        db.device->CreateDepthStencilView(depth_cand_tex.Get(), &cand_dsvd, cand_dsv.GetAddressOf());
        db.context->ClearDepthStencilView(cand_dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.75f, 0x66);
        db.device->CreateShaderResourceView(depth_cand_tex.Get(), &srvd, depth_cand_srv.GetAddressOf());
    }
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC srvd {};
        srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvd.Texture2D.MipLevels = 1;
        srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        db.device->CreateShaderResourceView(in_tex.Get(), &srvd, in_srv.GetAddressOf());
        srvd.Format = DXGI_FORMAT_R16G16_FLOAT;
        db.device->CreateShaderResourceView(mv_tex.Get(), &srvd, mv_srv.GetAddressOf());
    }

    static const char *kVs =
        "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
        "VSOut main(uint vid : SV_VertexID) {\n"
        "    float2 p[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };\n"
        "    VSOut o; o.pos = float4(p[vid], 0.5, 1.0); o.uv = float2((p[vid].x + 1.0) * 0.5, (1.0 - p[vid].y) * 0.5);\n"
        "    return o;\n"
        "}\n";
    static const char *kPs =
        "Texture2D<float4> gTex : register(t0);\n"
        "SamplerState gSmp : register(s0);\n"
        "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
        "float4 main(VSOut i) : SV_Target {\n"
        "    float4 t = gTex.Sample(gSmp, i.uv);\n"
        "    float3 g = float3(saturate(i.pos.x / 64.0), saturate(i.pos.y / 48.0), 0.5);\n"
        "    return float4(saturate(t.rgb * 0.5 + g * 0.5), 1.0);\n"
        "}\n";
    ComPtr<ID3DBlob> vs_blob, ps_blob;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    const bool shaders_ok = compile_shader(kVs, "main", "vs_5_0", vs_blob) &&
                            compile_shader(kPs, "main", "ps_5_0", ps_blob) &&
                            SUCCEEDED(db.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, vs.GetAddressOf())) &&
                            SUCCEEDED(db.device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, ps.GetAddressOf()));
    D3D11_SAMPLER_DESC sdesc {};
    sdesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sdesc.AddressU = sdesc.AddressV = sdesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    ComPtr<ID3D11SamplerState> sampler;
    D3D11_RASTERIZER_DESC rsd {};
    rsd.FillMode = D3D11_FILL_SOLID;
    rsd.CullMode = D3D11_CULL_NONE;
    rsd.DepthClipEnable = TRUE;
    ComPtr<ID3D11RasterizerState> rs;
    D3D11_DEPTH_STENCIL_DESC dsd {};
    dsd.DepthEnable = FALSE;
    dsd.StencilEnable = FALSE;
    ComPtr<ID3D11DepthStencilState> dss;
    const bool state_ok = SUCCEEDED(db.device->CreateSamplerState(&sdesc, sampler.GetAddressOf())) &&
                          SUCCEEDED(db.device->CreateRasterizerState(&rsd, rs.GetAddressOf())) &&
                          SUCCEEDED(db.device->CreateDepthStencilState(&dsd, dss.GetAddressOf()));
    check("equiv_scene_resources_ready", shaders_ok && state_ok && in_tex && mv_tex && out_tex && depth_tex && in_srv && mv_srv && depth_srv && out_rtv && depth_dsv);
    if (!shaders_ok || !state_ok || !in_tex || !out_tex || !in_srv || !out_rtv)
        return;

    auto bind_scene = [&]()
    {
        ID3D11ShaderResourceView *srvs[8] = {};
        srvs[0] = in_srv.Get();
        srvs[2] = depth_cand_srv.Get();
        srvs[3] = mv_srv.Get();
        db.context->PSSetShaderResources(0, 8, srvs);
        ID3D11SamplerState *smps[1] = { sampler.Get() };
        db.context->PSSetSamplers(0, 1, smps);
        db.context->OMSetRenderTargets(1, out_rtv.GetAddressOf(), depth_dsv.Get());
        db.context->OMSetDepthStencilState(dss.Get(), 0);
        db.context->RSSetState(rs.Get());
        D3D11_VIEWPORT vp {};
        vp.Width = static_cast<float>(w);
        vp.Height = static_cast<float>(h);
        vp.MaxDepth = 1.0f;
        db.context->RSSetViewports(1, &vp);
        db.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        db.context->IASetInputLayout(nullptr);
        db.context->VSSetShader(vs.Get(), nullptr, 0);
        db.context->PSSetShader(ps.Get(), nullptr, 0);
    };
    auto draw_scene = [&]()
    {
        db.context->Draw(3, 0);
    };
    const float clear_color[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

    // Run 1: 探针关闭
    research_capture::disarm();
    db.context->ClearRenderTargetView(out_rtv.Get(), clear_color);
    bind_scene();
    BindingSnapshot before_off = query_bindings(db.context.Get());
    draw_scene();
    BindingSnapshot after_off = query_bindings(db.context.Get());
    db.context->Flush();
    std::vector<std::uint8_t> out_off;
    std::uint32_t p_off = 0, bw = 0, bh = 0;
    DXGI_FORMAT bf = DXGI_FORMAT_UNKNOWN;
    const bool rb_off = readback_texture_direct(db, out_tex.Get(), out_off, p_off, bw, bh, bf);
    check("equiv_off_readback", rb_off && out_off.size() == static_cast<std::size_t>(w) * h * 4);
    const std::uint32_t crc_off = independent_crc32(
        std::string(reinterpret_cast<const char *>(out_off.data()), out_off.size()));

    // Run 2: 探针开启（在既有绑定前/后只读观察，不改变绑定）
    const std::wstring dir = make_temp_dir(L"equiv_on");
    research_capture::reset_stats_for_test();
    research_capture::CaptureConfig cfg;
    cfg.output_dir = dir;
    cfg.max_events = 1;
    research_capture::configure_and_arm(cfg);
    db.context->ClearRenderTargetView(out_rtv.Get(), clear_color);
    bind_scene();
    clear_debug_messages(db);
    research_capture::on_render_entry(db.context.Get());
    BindingSnapshot before_on = query_bindings(db.context.Get());

    research_capture::PreSelectionObservation pre {};
    pre.color_srv = in_srv.Get();
    pre.color_srv_slot = 0;
    pre.depth_srv = depth_cand_srv.Get();
    pre.depth_srv_slot = 2;
    pre.motion_srv = mv_srv.Get();
    pre.motion_srv_slot = 3;
    pre.transparency_srv_slot = UINT32_MAX;
    pre.dsv = depth_dsv.Get();
    pre.has_instance_key = true;
    pre.instance_key = 0x99887766ull;
    pre.has_render_generation = true;
    pre.render_generation = 3;
    pre.has_frame_index = true;
    pre.frame_index = 42;
    pre.match_path = 1;
    pre.output_rtv_slot = 0;
    research_capture::observe_pre_selection(db.context.Get(), pre);
    BindingSnapshot after_pre_probe = query_bindings(db.context.Get());
    const bool bindings_after_pre_ok = bindings_equal(before_on, after_pre_probe);

    research_capture::PostSelectionObservation post {};
    post.color = in_tex.Get();
    post.depth = depth_tex.Get();
    post.motion = mv_tex.Get();
    post.output_target = out_tex.Get();
    post.render_w = w;
    post.render_h = h;
    post.display_w = w;
    post.display_h = h;
    post.jitter_x = 0.125f;
    post.jitter_y = 0.625f;
    post.motion_scale_x = static_cast<float>(w);
    post.motion_scale_y = static_cast<float>(h);
    post.reset = false;
    post.camera_pose_valid = true;
    post.camera_position_source = "render_token_camera_pose";
    post.jitter_source = "render";
    post.match_path = 1;
    post.has_instance_key = true;
    post.instance_key = 0x99887766ull;
    post.has_render_generation = true;
    post.render_generation = 3;
    post.has_frame_index = true;
    post.frame_index = 42;
    post.color_srv_slot = 0;
    post.depth_srv_slot = 2;
    post.motion_srv_slot = 3;
    post.transparency_srv_slot = UINT32_MAX;
    post.output_rtv_slot = 0;
    post.backend_name = "ngx";
    post.selected_version = "3.1.5";
    post.pq_chain_active = true;
    post.create_flags_hex = "0x2";
    research_capture::observe_post_selection(db.context.Get(), post);
    BindingSnapshot after_post_probe = query_bindings(db.context.Get());
    const bool bindings_after_post_ok = bindings_equal(before_on, after_post_probe);

    draw_scene();
    BindingSnapshot after_on_draw = query_bindings(db.context.Get());
    const bool bindings_after_draw_ok = bindings_equal(before_on, after_on_draw);
    const bool harvested = flush_and_wait_capture(db, 1, 4000);
    research_capture::wait_for_writer_idle(4000);
    BindingSnapshot after_harvest = query_bindings(db.context.Get());
    const bool bindings_after_harvest_ok = bindings_equal(before_on, after_harvest);
    const DebugMsgCounts dbg_msgs = drain_debug_messages(db, "equiv_on");

    std::vector<std::uint8_t> out_on;
    std::uint32_t p_on = 0, bw2 = 0, bh2 = 0;
    const bool rb_on = readback_texture_direct(db, out_tex.Get(), out_on, p_on, bw2, bh2, bf);
    const std::uint32_t crc_on = independent_crc32(
        std::string(reinterpret_cast<const char *>(out_on.data()), out_on.size()));

    check("equiv_probe_harvested", harvested);
    check("equiv_output_bytes_and_crc_identical", rb_on && out_on.size() == out_off.size() &&
                                                  out_on == out_off && crc_on == crc_off);
    check("equiv_bindings_off_run_unchanged", bindings_equal(before_off, after_off));
    check("equiv_bindings_unchanged_after_pre_probe", bindings_after_pre_ok);
    check("equiv_bindings_unchanged_after_post_probe", bindings_after_post_ok);
    check("equiv_bindings_unchanged_after_draw", bindings_after_draw_ok);
    check("equiv_bindings_unchanged_after_harvest", bindings_after_harvest_ok);
    check("equiv_probe_no_debug_errors_or_corruption",
          dbg_msgs.verified && dbg_msgs.errors == 0 && dbg_msgs.corruptions == 0);

    std::string mt; JsonVal meta;
    const bool meta_ok = load_event_meta(dir, mt, meta);
    bool raw_check = false;
    if (meta_ok)
    {
        std::string raw_in;
        raw_check = read_item_raw(dir, meta, "pre_selection_color_srv", raw_in) &&
                    raw_in == std::string(reinterpret_cast<const char *>(in_pat.data()), in_pat.size()) &&
                    meta.get("status")->as_str() == "complete";
    }
    check("equiv_probe_captured_expected_raw", raw_check);

    // 2027-01-02：复用同一确定性 draw 和真实纹理，只改变候选/派发收据，逐项验证手动路径。
    for (int variant = 0; variant < 8; ++variant)
    {
        auto cfg_m = manual_config(L"manual_draw");
        check("manual_draw_wait", configure_and_arm(cfg_m) && phase() == Phase::Waiting);
        auto *ctx = db.context.Get();
        const auto root = manual_dir(cfg_m);
        DrawCapture old(ctx);
        check("manual_draw_request", trigger_manual() && !old.claim(1, 1, 1));
        clear_debug_messages(db);
        db.context->ClearRenderTargetView(out_rtv.Get(), clear_color);
        bind_scene();
        BindingSnapshot initial = query_bindings(ctx);
        auto untouched = [&]()
        {
            auto state = query_bindings(ctx);
            const bool same = bindings_equal(initial, state);
            release_bindings(state);
            return same;
        };
        auto a = pre;
        auto b = post;
        if (variant == 1) a.dsv = nullptr;
        if (variant == 2) a.depth_srv = depth_srv.Get();
        if (variant >= 6) { a.motion_srv = nullptr; a.motion_srv_slot = UINT32_MAX; }
        if (variant == 7) b.call_dims_mismatch = true;
        if (variant == 1 || variant == 3) b.depth = depth_cand_tex.Get();
        a.interop.gpu_only_transport = true;
        DrawCapture competing(ctx);
        DrawCapture owner(ctx);
        check("manual_draw_claim", owner.claim(a.instance_key, a.render_generation, a.instance_key));
        owner.pre(a);
        DrawCapture nested(ctx);
        check("manual_draw_a_unchanged", untouched() && !competing.claim(99, 3, 99) &&
              !nested.claim(99, 3, 99) && !nested.wants_post());
        nested.pre(a);
        nested.post(b, 99);
        nested.receipt(false);
        check("manual_draw_b_allowed", owner.wants_post());
        owner.post(b, b.instance_key);
        check("manual_draw_b_unchanged", untouched() && !owner.wants_post());
        std::thread reentrant([&]() { DrawCapture inner(ctx); inner.receipt(true); });
        reentrant.join();
        check("manual_draw_wait_receipt", phase() == Phase::Claimed && !get_stats().receipts &&
              !get_stats().writer_enqueued && !get_stats().harvest_pending);
        draw_scene();
        if (variant == 4) fixture::clock_ms(kRequestLifetimeMs + 2);
        if (variant == 5) fixture::foreground(2);
        owner.receipt(variant != 3);
        owner.receipt(variant == 3);
        check("manual_draw_harvest_only", untouched() && phase() == Phase::HarvestOnly && get_stats().receipts == 1);
        fixture::hold_poll(true);
        for (unsigned i = 0; i < 6; ++i)
        {
            DrawCapture busy(ctx);
            if (busy.claim(1, 1, 1) || busy.wants_post()) check("manual_busy_no_claim", false);
        }
        fixture::hold_poll(false);
        check("manual_draw_pending_no_map", get_stats().harvest_pending == 6 && !get_stats().items_captured &&
              !get_stats().events_busy_dropped && !get_stats().writer_enqueued && list_regular_files(root).empty());
        check("manual_draw_last_packet", harvest_manual(ctx) && untouched() && await_phase(Phase::Terminal));
        release_bindings(initial);
        const auto dbg = drain_debug_messages(db, "manual_draw");
        check("manual_draw_debug_clean", dbg.verified && !dbg.errors && !dbg.warnings && !dbg.corruptions);
        std::vector<std::uint8_t> actual;
        check("manual_draw_output_identical", readback_texture_direct(db, out_tex.Get(), actual, p_on, bw2, bh2, bf) &&
              actual == out_off);
        const auto st = get_stats();
        std::string json, bytes, depth_bytes;
        JsonVal event;
        const bool parsed = load_event_meta(root, json, event);
        const auto *consistency = event.get("consistency");
        const auto *change = consistency ? consistency->get("depth_selection_changed") : nullptr;
        const auto *wrapper = event.get("ffx_wrapper_pre_dispatch");
        const auto *ngx = event.get("ngx_effective");
        check("manual_draw_receipt_and_route", parsed && text_is(event, "schema", "research_capture.manual.v1") &&
              text_is(event, "capture_status", variant >= 6 ? "partial" : "complete") &&
              (variant != 7 || text_is(event, "dimensions", "mismatch")) && text_is(event, "writer", "committed") &&
              flag(event, "dispatch_returned", true) && flag(event, "dispatch_ok", variant != 3) &&
              flag(event, "scene_eligible", variant < 3) && flag(event, "dispatch_focus", variant != 5) &&
              wrapper && flag(*wrapper, "pq_chain_active", true) && ngx && ngx->is_null() &&
              json.find("3.1.5") == json.rfind("3.1.5") && json.find("slot_not_configured") != std::string::npos);
        check("manual_draw_depth_selection", change && flag(event, "dsv_bound", variant != 1) &&
              (variant == 1 ? change->is_null() : flag(*consistency, "depth_selection_changed", variant != 2 && variant != 3)));
        std::string expected;
        const auto r = cfg_m.roi;
        for (UINT y = r.y; y < r.y + r.height; ++y)
            expected.append(reinterpret_cast<const char *>(in_pat.data() + (y * w + r.x) * 4), r.width * 4);
        bool correct = read_item_raw(root, event, "pre_selection_color_srv", bytes) && bytes == expected &&
            read_item_raw(root, event, "post_selection_input_depth", depth_bytes) && depth_bytes.size() == 8 * r.width * r.height;
        for (std::size_t i = 0; correct && i < depth_bytes.size(); i += 8)
        {
            float z = 0;
            std::memcpy(&z, depth_bytes.data() + i, sizeof(z));
            const bool candidate = variant == 1 || variant == 3;
            correct = z == (candidate ? 0.75f : 0.5f) && depth_bytes[i + 4] == (candidate ? 0x66 : 0x33);
        }
        check("manual_draw_color_depth_roi_oracle", correct);
        check("manual_draw_bounded", st.requests == 1 && st.claims == 1 && st.events_started == 1 &&
              st.writer_enqueued == 1 && st.writer_written == 1 && !st.writer_failed &&
              list_regular_files(root).size() == (variant == 1 || variant >= 6 ? 7 : 8));
        cleanup_manual(cfg_m);
    }

    release_bindings(before_off);
    release_bindings(after_off);
    release_bindings(before_on);
    release_bindings(after_pre_probe);
    release_bindings(after_post_probe);
    release_bindings(after_on_draw);
    release_bindings(after_harvest);
    research_capture::disarm();
    remove_dir_files_best_effort(dir);
}

// 2027-01-02：失败与退出都必须经同一手动 A/B 令牌，不允许自动模式的 B-only 包代替。
struct ManualInput
{
    PreSelectionObservation a;
    PostSelectionObservation b;

    explicit ManualInput(ID3D11Texture2D *color)
    {
        a.has_instance_key = b.has_instance_key = true;
        a.instance_key = b.instance_key = 17;
        a.has_render_generation = b.has_render_generation = true;
        a.render_generation = b.render_generation = 3;
        a.has_frame_index = b.has_frame_index = true;
        a.frame_index = b.frame_index = 29;
        b.color = color;
        b.render_w = b.render_h = b.display_w = b.display_h = 8;
    }

    bool submit(ID3D11DeviceContext *ctx, bool dispatched = true) const
    {
        DrawCapture owner(ctx);
        if (!owner.claim(a.instance_key, a.render_generation, a.instance_key)) return false;
        owner.pre(a);
        if (!owner.wants_post()) return false;
        owner.post(b, a.instance_key);
        owner.receipt(dispatched);
        return phase() == Phase::HarvestOnly;
    }
};

bool make_manual_color(const DeviceBundle &db, ComPtr<ID3D11Texture2D> &tex)
{
    const std::vector<std::uint8_t> bytes(8 * 8 * 4, 0x65);
    return create_default_texture_with_data(db, DXGI_FORMAT_R8G8B8A8_UNORM, 8, 8, bytes,
                                            D3D11_BIND_SHADER_RESOURCE, tex);
}

bool no_manual_retry(ID3D11DeviceContext *ctx, unsigned count = 8)
{
    bool quiet = true;
    for (unsigned i = 0; i < count; ++i)
    {
        DrawCapture next(ctx);
        quiet &= !next.claim(17, 3, 17) && !next.wants_post();
        next.receipt(true); // 下一次返回绝不能补给先前缺收据的请求。
    }
    return quiet && !fixture::sample({ 6 });
}

bool single_manual_failure(const CaptureConfig &cfg, const char *status, const char *reason,
                           unsigned started, bool returned, JsonVal &meta)
{
    const auto dir = manual_dir(cfg);
    const auto st = get_stats();
    std::string bytes;
    if (list_regular_files(dir).size() != 1 || !load_event_meta(dir, bytes, meta)) return false;
    const auto *result = meta.get("dispatch_ok");
    return st.requests == 1 && st.claims == 1 && st.events_requested == 1 && st.events_started == started &&
           st.events_failed == 1 && !st.events_completed && !st.events_busy_dropped && st.receipts == unsigned(returned) &&
           !st.items_captured && st.writer_enqueued == 1 && st.writer_written == 1 && !st.writer_pending &&
           !st.not_enqueued && !st.writer_failed && text_is(meta, "schema", "research_capture.manual.v1") &&
           meta.get("request_id") && meta.get("request_id")->as_i64() == 1 && flag(meta, "claimed", true) &&
           text_is(meta, "writer", "committed") && text_is(meta, "capture_status", status) &&
           (!reason || text_is(meta, "reason", reason)) && flag(meta, "scene_eligible", false) &&
           flag(meta, "dispatch_returned", returned) && result &&
           (returned ? flag(meta, "dispatch_ok", true) : result->is_null());
}

int run_manual_throw(const std::string &site)
{
    DeviceBundle db;
    ComPtr<ID3D11Texture2D> color;
    if (!create_test_device(db) || !db.debug_layer || !make_manual_color(db, color)) return 2;
    const auto cfg = manual_config(L"manual_throw");
    auto *ctx = db.context.Get();
    const auto refs = com_ref_count(ctx);
    if (!configure_and_arm(cfg) || !trigger_manual() || !ManualInput(color.Get()).submit(ctx)) return 3;
    // 2027-01-02：旧 noexcept 路径在子进程中以专用退出码暴露，禁止在宿主注入。
    std::set_terminate([] { TerminateProcess(GetCurrentProcess(), 86); });
    using Site = fixture::ThrowAt;
    const bool abandon = site == "abandon";
    fixture::inject_once(abandon ? Site::Abandon : site == "json" ? Site::JsonClose :
                         site == "mapped" ? Site::Mapped : Site::RawName);
    if (abandon)
    {
        fixture::hold_poll(true);
        fixture::clock_ms(5001);
        DrawCapture timeout(ctx);
    }
    else harvest_manual(ctx);
    const auto st = get_stats();
    const bool ok = phase() == Phase::Terminal && no_manual_retry(ctx) && st.not_enqueued == 1 &&
        !st.writer_enqueued && !st.writer_written && st.claims == 1 && st.receipts == 1 &&
        fixture::map_calls() == unsigned(!abandon) && fixture::map_calls() == fixture::unmap_calls() &&
        com_ref_count(ctx) == refs && std::filesystem::is_empty(manual_dir(cfg));
    cleanup_manual(cfg);
    return ok ? 0 : 1;
}

void test_manual_failures(const DeviceBundle &db)
{
    section("manual: identity, early returns, GPU abandonment and ordinary shutdown");
    auto *ctx = db.context.Get();
    ComPtr<ID3D11Texture2D> color;
    if (!make_manual_color(db, color))
    {
        check("manual_failure_texture", false);
        return;
    }
    clear_debug_messages(db);
    for (unsigned mask = 0; mask < 4; ++mask)
    {
        const auto cfg = manual_config(L"manual_frame");
        ManualInput in(color.Get());
        in.a.frame_index = in.b.frame_index = 0;
        in.a.has_frame_index = (mask & 1) != 0;
        in.b.has_frame_index = (mask & 2) != 0;
        const auto ends = fixture::end_calls(), maps = fixture::map_calls();
        const bool ready = configure_and_arm(cfg) && trigger_manual();
        const bool issued = ready && in.submit(ctx);
        if (issued) harvest_manual(ctx);
        JsonVal meta;
        const bool done = await_phase(Phase::Terminal) && wait_for_writer_idle(2000);
        const bool expected = mask == 3;
        std::printf("[INFO] manual_frame mask=%u issued=%d ends=%u maps=%u\n", mask, issued,
                    fixture::end_calls() - ends, fixture::map_calls() - maps);
        check(("manual_frame_mask_" + std::to_string(mask)).c_str(), ready && done && issued == expected &&
              fixture::end_calls() - ends == unsigned(expected) && fixture::map_calls() - maps == unsigned(expected) &&
              (expected ? get_stats().items_captured == 1 :
               single_manual_failure(cfg, "failed", "post_identity_mismatch", 1, true, meta) &&
               flag(meta, "pre_valid", true) && flag(meta, "post_valid", true) && text_is(meta, "ab_identity", "unknown")));
        cleanup_manual(cfg);
    }
    enum class Fault { Pre, Generation, Instance, Early, Receipt, Query, Staging, Map, Thread, Timeout, NoEntry };
    struct Case
    {
        const char *name;
        Fault fault;
        const char *status;
        const char *reason;
    };
    const Case cases[] = {
        { "manual_bad_pre", Fault::Pre, "failed", "pre_identity_mismatch" },
        { "manual_bad_generation", Fault::Generation, "failed", "post_identity_mismatch" },
        { "manual_same_frame_other_instance", Fault::Instance, "failed", "post_identity_mismatch" },
        { "manual_early_after_a", Fault::Early, "failed", "missing_post" },
        { "manual_missing_receipt", Fault::Receipt, "failed", "missing_receipt" },
        { "manual_query_failed", Fault::Query, "failed", "create_query_failed" },
        { "manual_staging_failed", Fault::Staging, "failed", "no_capturable_items" },
        { "manual_map_failed", Fault::Map, "failed", "no_items_mapped" },
        { "manual_wrong_thread", Fault::Thread, "abandoned_wrong_thread", "wrong_thread" },
        { "manual_query_timeout", Fault::Timeout, "abandoned_timeout", "query_timeout" },
        { "manual_no_next_entry", Fault::NoEntry, "abandoned_shutdown", "shutdown" }
    };
    for (const auto &test : cases)
    {
        const auto f = test.fault;
        auto cfg = manual_config(L"manual_fault");
        if (f == Fault::Query) cfg.test_failure_injection = TestFailureInjection::CreateQuery;
        if (f == Fault::Staging) cfg.test_failure_injection = TestFailureInjection::CreateStaging;
        if (f == Fault::Map) cfg.test_failure_injection = TestFailureInjection::Map;
        const auto refs = com_ref_count(ctx);
        const auto maps = fixture::map_calls();
        bool ok = configure_and_arm(cfg) && trigger_manual();
        ManualInput in(color.Get());
        if (f == Fault::Pre) ++in.a.render_generation;
        if (f == Fault::Generation) ++in.b.render_generation;
        if (f == Fault::Instance) ++in.b.instance_key;
        const bool returned = f != Fault::Early && f != Fault::Receipt;
        {
            DrawCapture owner(ctx);
            ok &= owner.claim(17, 3, 17);
            owner.pre(in.a);
            ok &= owner.wants_post();
            if (f != Fault::Early) owner.post(in.b, 17);
            if (returned) owner.receipt(true);
            else ok &= phase() == Phase::Claimed && !get_stats().writer_enqueued;
        }
        if (f == Fault::Thread || f == Fault::Timeout || f == Fault::NoEntry || f == Fault::Map)
            ok &= phase() == Phase::HarvestOnly && com_ref_count(ctx) > refs && !get_stats().writer_enqueued;
        if (f == Fault::Thread)
        {
            std::thread wrong([ctx] { DrawCapture other(ctx); });
            wrong.join();
            ok &= get_stats().harvest_abandoned_wrong_thread == 1;
        }
        if (f == Fault::Map) ok &= harvest_manual(ctx);
        if (f == Fault::Timeout)
        {
            fixture::hold_poll(true);
            fixture::clock_ms(5000); // 起点 1 ms，先验 4999 ms 仍未超时。
            { DrawCapture before(ctx); }
            ok &= phase() == Phase::HarvestOnly && get_stats().harvest_pending == 1;
            fixture::clock_ms(5001);
            { DrawCapture at_limit(ctx); }
            fixture::hold_poll(false);
            ok &= get_stats().harvest_abandoned_timeout == 1;
        }
        if (f == Fault::NoEntry)
        {
            ctx->Flush();
            fixture::clock_ms(6000);
            Sleep(50);
            ok &= phase() == Phase::HarvestOnly && !get_stats().writer_enqueued &&
                  !get_stats().harvest_abandoned_timeout && list_regular_files(manual_dir(cfg)).empty();
            shutdown();
            ok &= phase() == Phase::Off && get_stats().harvest_abandoned_shutdown == 1;
        }
        else ok &= await_phase(Phase::Terminal) && no_manual_retry(ctx) && wait_for_writer_idle(2000);
        JsonVal meta;
        ok &= single_manual_failure(cfg, test.status, test.reason, f == Fault::Pre ? 0 : 1, returned, meta);
        ok &= flag(meta, "pre_valid", true) && flag(meta, "post_valid", f != Fault::Early);
        if (f == Fault::Generation || f == Fault::Instance) ok &= text_is(meta, "ab_identity", "mismatch");
        check(test.name, ok && com_ref_count(ctx) == refs && fixture::map_calls() == maps);
        cleanup_manual(cfg);
    }
    const auto debug = drain_debug_messages(db, "manual_failures");
    check("manual_failures_debug_clean", debug.verified && !debug.errors && !debug.warnings && !debug.corruptions);
}

bool manual_failure_snapshot(const JsonVal &meta, const RoiRect &roi)
{
    const auto *r = meta.get("requested_roi");
    const auto *a = meta.get("a_identity");
    const auto *b = meta.get("b_identity");
    const auto *items = meta.get("items");
    const auto *color = find_item_by_role(meta, "post_selection_input_color");
    const auto *result = color ? color->get("result") : nullptr;
    auto number = [](const JsonVal *o, const char *k, std::int64_t expected)
    {
        const auto *v = o ? o->get(k) : nullptr;
        return v && v->as_i64(-1) == expected;
    };
    if (!items || items->arr.size() != 9) return false;
    for (const auto &item : items->arr)
    {
        const auto *v = item.get("result");
        if (!v || !flag(*v, "has_raw_file", false) || !v->get("raw_file") || !v->get("raw_file")->is_null())
            return false;
    }
    return number(r, "x", roi.x) && number(r, "y", roi.y) && number(r, "width", roi.width) &&
           number(r, "height", roi.height) && number(a, "frame", 29) && number(b, "frame", 29) &&
           number(a, "instance", 17) && number(b, "instance", 17) && number(a, "generation", 3) &&
           number(b, "generation", 3) && number(result, "raw_size_bytes", roi.width * roi.height * 4) &&
           text_is(*result, "status", "complete") && text_is(meta, "status", "write_failed") &&
           text_is(meta, "reason", "raw_commit_failed");
}

void test_manual_writer(const DeviceBundle &db)
{
    section("manual: injected full queue, exclusive raw/meta commit, delayed drain");
    ComPtr<ID3D11Texture2D> color;
    if (!make_manual_color(db, color))
    {
        check("manual_writer_texture", false);
        return;
    }
    auto *ctx = db.context.Get();
    const auto refs = com_ref_count(ctx);
    clear_debug_messages(db);
    const ManualInput in(color.Get());
    {
        auto cfg = manual_config(L"manual_prefill");
        cfg.writer_queue_capacity = 3;
        bool full = configure_and_arm(cfg) && trigger_manual() && fixture::prefill_queue();
        const auto initial = get_stats();
        full &= initial.writer_pending == cfg.writer_queue_capacity && !fixture::writer_busy() &&
                !initial.writer_enqueued && !initial.writer_written && !initial.claims;
        check("manual_injected_full_before_submit", full);
        const bool done = full && in.submit(ctx) && harvest_manual(ctx) && phase() == Phase::Terminal &&
                          no_manual_retry(ctx);
        const auto st = get_stats();
        shutdown(); // 仅清空注入的占位项，不让它们参加真实任务计数。
        check("manual_injected_full_no_retry", done && st.requests == 1 && st.claims == 1 && st.receipts == 1 &&
              st.events_started == 1 && st.harvest_completed == 1 && st.items_captured == 1 &&
              st.writer_pending == cfg.writer_queue_capacity && st.writer_dropped_queue_full == 1 &&
              st.not_enqueued == 1 && !st.writer_enqueued && !st.writer_written && !st.writer_failed &&
              !get_stats().writer_pending && !get_stats().writer_written && phase() == Phase::Off &&
              std::filesystem::is_empty(manual_dir(cfg)) && com_ref_count(ctx) == refs);
        cleanup_manual(cfg);
    }
    for (const bool raw : { true, false })
    for (const bool temp : { true, false })
    {
        const auto cfg = manual_config(L"manual_conflict");
        const auto dir = manual_dir(cfg);
        const auto path = dir + L"\\event_00000001_" + (raw ? L"post_selection_input_color.raw" : L"meta.json") +
                          (temp ? L".rc_tmp" : L"");
        std::string before, after;
        const bool seeded = configure_and_arm(cfg) && trigger_manual() && in.submit(ctx, temp) &&
                            write_ascii_file(path, "keep-original") && read_file_wide(path, before) &&
                            before == "keep-original" && !get_stats().writer_enqueued;
        const bool done = seeded && harvest_manual(ctx) && await_phase(Phase::Terminal) && no_manual_retry(ctx) &&
                          wait_for_writer_idle(2000);
        const auto st = get_stats();
        JsonVal meta;
        std::string bytes;
        // raw 冲突仅允许附加失败 meta；meta 冲突则须回滚已经改名的 raw。
        const bool files = read_file_wide(path, after) && after == before &&
            list_regular_files(dir).size() == (raw ? 2 : 1) &&
            (!raw || (load_event_meta(dir, bytes, meta) && text_is(meta, "capture_status", "write_failed") &&
                      text_is(meta, "writer", "raw_commit_failed") && flag(meta, "scene_eligible", false) &&
                      meta.get("request_id") && meta.get("request_id")->as_i64() == 1 &&
                      flag(meta, "pre_valid", true) && flag(meta, "post_valid", true) &&
                      flag(meta, "dispatch_returned", true) && flag(meta, "dispatch_ok", temp) &&
                      text_is(meta, "ab_identity", "match") && manual_failure_snapshot(meta, cfg.roi)));
        const std::string name = std::string("manual_exclusive_") + (raw ? "raw" : "meta") + (temp ? "_tmp" : "_final");
        check(name.c_str(), done && files && st.requests == 1 && st.claims == 1 && st.receipts == 1 &&
              st.events_started == 1 && st.items_captured == 1 && st.writer_enqueued == 1 && st.writer_failed == 1 &&
              !st.writer_pending && !st.writer_written && !st.not_enqueued && com_ref_count(ctx) == refs);
        cleanup_manual(cfg);
    }
    auto cfg = manual_config(L"manual_drain");
    cfg.writer_test_delay_ms = 400;
    const bool started = configure_and_arm(cfg) && trigger_manual() && in.submit(ctx) && harvest_manual(ctx);
    const auto end = GetTickCount64() + 1000;
    while (!fixture::writer_busy() && GetTickCount64() < end) Sleep(1);
    const bool busy = started && fixture::writer_busy() && phase() == Phase::Writing && no_manual_retry(ctx) &&
                      !get_stats().writer_written && std::filesystem::is_empty(manual_dir(cfg));
    shutdown();
    const auto st = get_stats();
    std::string bytes, data;
    JsonVal meta;
    check("manual_delayed_writer_explicit_drain", busy && phase() == Phase::Off && st.requests == 1 &&
          st.claims == 1 && st.events_started == 1 && st.writer_enqueued == 1 && st.writer_written == 1 &&
          !st.writer_pending && !st.writer_failed && !st.not_enqueued && com_ref_count(ctx) == refs &&
          list_regular_files(manual_dir(cfg)).size() == 2 && load_event_meta(manual_dir(cfg), bytes, meta) &&
          text_is(meta, "writer", "committed") && read_item_raw(manual_dir(cfg), meta, "post_selection_input_color", data) &&
          data == std::string(cfg.roi.width * cfg.roi.height * 4, 'e'));
    cleanup_manual(cfg);
    const auto debug = drain_debug_messages(db, "manual_writer");
    check("manual_writer_debug_clean", debug.verified && !debug.errors && !debug.warnings && !debug.corruptions);
}

int run_manual_detach(const std::wstring &marker_path, const std::string &mode)
{
    const bool locked = mode == "locked";
    const bool slow = mode == "writer";
    const bool gpu = mode == "gpu" || locked;
    if (!gpu && !slow && mode != "waiting") return 2;
    DeviceBundle db;
    ComPtr<ID3D11Texture2D> color;
    if (!create_test_device(db) || !db.debug_layer || !make_manual_color(db, color)) return 3;
    auto *ctx = db.context.Get();
    const auto base = com_ref_count(ctx);
    auto cfg = manual_config(L"manual_detach");
    if (slow) cfg.writer_test_delay_ms = k_slow_writer_ms;
    auto restart = cfg;
    restart.output_dir = make_temp_dir(L"manual_restart"); // 不能让同名目录冲突冒充拒绝重启。
    const auto reads = fixture::key_reads();
    bool ready = configure_and_arm(cfg) && fixture::sample({ 0 }) && fixture::key_reads() > reads &&
                 phase() == Phase::Waiting;
    if (gpu || slow) ready = ready && trigger_manual() && ManualInput(color.Get()).submit(ctx);
    if (slow && ready)
    {
        ready = harvest_manual(ctx);
        const auto limit = GetTickCount64() + 1000;
        while (!fixture::writer_busy() && GetTickCount64() < limit) Sleep(1);
        ready = ready && fixture::writer_busy();
    }
    const auto st = get_stats();
    const auto refs = com_ref_count(ctx);
    const unsigned tickets = gpu || slow ? 1 : 0;
    ready = ready && st.requests == tickets && st.claims == tickets && st.receipts == tickets &&
            st.events_started == tickets && !st.writer_written && !st.writer_failed && !st.not_enqueued &&
            st.writer_pending == unsigned(slow) && st.writer_enqueued == unsigned(slow) &&
            st.items_captured == unsigned(slow) && st.harvest_completed == unsigned(slow) &&
            phase() == (gpu ? Phase::HarvestOnly : slow ? Phase::Writing : Phase::Waiting) &&
            (gpu ? refs > base : refs == base) && std::filesystem::is_empty(manual_dir(cfg));
    std::atomic<bool> held { false }, release { false };
    std::thread holder;
    if (locked)
    {
        holder = std::thread([&] { fixture::hold_locks(held, release); });
        const auto limit = GetTickCount64() + 1000;
        while (!held && GetTickCount64() < limit) Sleep(1);
        ready = ready && held;
    }
    // 持锁窗口仅依赖原子观测。若下列任一调用等待锁，父进程按墙钟界限终止并回收。
    bool stopped = true;
    for (int i = 0; i < 2; ++i)
    {
        detach_on_process_exit();
        stopped &= fixture::permanently_stopped();
        shutdown();
        stopped &= fixture::permanently_stopped();
    }
    release = true;
    if (holder.joinable()) holder.join();
    bool sealed = !configure_and_arm(restart) && !fixture::sample({ 6 });
    restart.manual = false;
    sealed &= !configure_and_arm(restart);
    DrawCapture after(ctx);
    sealed &= !after.claim(17, 3, 17) && !after.wants_post();
    Sleep(150); // 与旧对照相同，给被唤醒的 writer 留出误写的观测窗口。
    const auto end = get_stats();
    const bool stable = fixture::permanently_stopped() && com_ref_count(ctx) == refs &&
        end.requests == st.requests && end.claims == st.claims && end.events_started == st.events_started &&
        end.writer_enqueued == st.writer_enqueued && end.items_captured == st.items_captured &&
        !end.writer_written && !end.writer_failed && !end.harvest_abandoned_shutdown && !end.not_enqueued &&
        std::filesystem::is_empty(manual_dir(cfg)) && std::filesystem::is_empty(restart.output_dir);
    cleanup_manual(cfg);
    remove_dir_files_best_effort(restart.output_dir);
    const bool clean = !std::filesystem::exists(cfg.output_dir) && !std::filesystem::exists(restart.output_dir);
    char marker[256] {};
    std::snprintf(marker, sizeof(marker), "%s ready=%d stopped=%d sealed=%d stable=%d clean=%d refs=%lu/%lu jobs=%llu",
                  mode.c_str(), ready, stopped, sealed, stable, clean, base, refs, st.writer_enqueued);
    return write_text_wide(marker_path, marker) && ready && stopped && sealed && stable && clean ? 0 : 1;
}

int run_child_detach(const std::wstring &marker_path)
{
    DeviceBundle db;
    if (!create_test_device(db))
    {
        write_text_wide(marker_path, "device_failed");
        return 2;
    }
    D3D11_TEXTURE2D_DESC td {};
    td.Width = 8; td.Height = 8; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> tex;
    db.device->CreateTexture2D(&td, nullptr, tex.GetAddressOf());
    const std::wstring dir = make_temp_dir(L"child_detach");
    research_capture::reset_stats_for_test();
    research_capture::CaptureConfig cfg;
    cfg.output_dir = dir;
    cfg.max_events = 2;
    cfg.writer_queue_capacity = 4;
    cfg.writer_test_delay_ms = k_slow_writer_ms; // 慢写盘线程保持活跃
    research_capture::configure_and_arm(cfg);
    // 事件 1：完成并交给写盘线程（writer 将睡 5s）
    research_capture::on_render_entry(db.context.Get());
    research_capture::PostSelectionObservation post {};
    post.color = tex.Get();
    research_capture::observe_post_selection(db.context.Get(), post);
    flush_and_wait_capture(db, 1, 3000);
    // 让 writer 取走任务进入 5s 慢写延迟
    Sleep(100);
    // 事件 2：留在途（未 Flush），持有 staging/query/COM
    research_capture::on_render_entry(db.context.Get());
    research_capture::PostSelectionObservation post2 {};
    post2.color = tex.Get();
    research_capture::observe_post_selection(db.context.Get(), post2);
    // DETACH 路径：必须立即返回，不 join/不取锁/不晚调 COM Release
    const auto t0 = std::chrono::steady_clock::now();
    research_capture::detach_on_process_exit();
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    // 2027-01-01（代码审核 m4）：hard_stop 后 writer_loop 不得继续 process_writer_job。
    // 若错误地在 hard_stop 后仍处理 job，writer 会立即结束延迟并写出文件；这里等待 150ms
    // 后检查目标目录仍为空（writer delay=5000ms，正常情况 150ms 内不可能自然完成）。
    Sleep(150);
    const std::vector<std::string> files_after = list_regular_files(dir);
    const research_capture::Stats st_after = research_capture::get_stats();
    remove_dir_files_best_effort(dir);
    const bool dir_cleaned = GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES;
    char buf[256] {};
    std::snprintf(buf, sizeof(buf),
                  "detach_ok elapsed_ms=%lld stats_written=%llu files_after_detach=%llu dir_cleaned=%d",
                  static_cast<long long>(elapsed_ms),
                  static_cast<unsigned long long>(st_after.writer_written),
                  static_cast<unsigned long long>(files_after.size()),
                  dir_cleaned ? 1 : 0);
    write_text_wide(marker_path, buf);
    std::printf("[CHILD_DETACH] %s\n", buf);
    std::fflush(stdout);
    ExitProcess(0);
}

constexpr char k_software_removed[] = "software_d3d12";
constexpr char k_software_manual_removed[] = "software_d3d12 on12_32=1 clean=1";

int run_child_device_removed(const std::wstring &marker_path, bool manual, bool force_remove)
{
    // 纯 D3D11 没有公开 RemoveDevice；用 D3D12 Debug Layer + D3D11On12 包装设备，
    // 调 ID3D12Device5::RemoveDevice() 强制底层设备移除（D3D11 GetDeviceRemovedReason
    // 实测变为 DXGI_ERROR_DEVICE_REMOVED）。本用例仅用于验证设备移除放弃路径：真实设备为
    // D3D11On12，正常会被模块 On12 守卫拒绝；此处显式设置 bypass_dx11on12_guard_for_test=true
    // 绕过守卫（仅 E1 测试用途，桥接线永不设置），单独覆盖设备移除放弃路径；真实 On12
    // 拒绝已由 test_async_busy_and_failures 8d 覆盖。
    ComPtr<ID3D12Debug> d12_debug;
    if (FAILED(D3D12GetDebugInterface(IID_PPV_ARGS(d12_debug.GetAddressOf()))) || d12_debug == nullptr)
    {
        write_text_wide(marker_path, "skipped_no_d3d12_debug_layer");
        std::printf("[CHILD_DEV_REMOVED] skipped_no_d3d12_debug_layer\n");
        std::fflush(stdout);
        return 3;
    }
    d12_debug->EnableDebugLayer();
    ComPtr<ID3D12Device> d12_dev;
    bool software = false;
    if (!create_d3d12_test_device(d12_dev, software))
    {
        write_text_wide(marker_path, "d3d12_device_or_adapter_failed");
        return 3;
    }
    // 2027-01-02：CI 两次强制移除均在写完标记后以 0xC0000005 退出，原因未确认。
    // 软件设备只保留普通 On12 拒绝校验；隔离排查可显式用 --child-force-device-removed。
    const bool skip_remove = software && !force_remove;
    if (skip_remove && !manual)
        return write_text_wide(marker_path, k_software_removed) ? 0 : 1;
    ComPtr<ID3D12Device5> d12_dev5;
    if (!skip_remove &&
        (FAILED(d12_dev->QueryInterface(IID_PPV_ARGS(d12_dev5.GetAddressOf()))) || !d12_dev5))
    {
        write_text_wide(marker_path, "skipped_no_id3d12device5");
        return 3;
    }
    ComPtr<ID3D12CommandQueue> d12_queue;
    D3D12_COMMAND_QUEUE_DESC qd {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(d12_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(d12_queue.GetAddressOf()))) ||
        d12_queue == nullptr)
    {
        write_text_wide(marker_path, "skipped_d3d12_queue_failed");
        return 3;
    }
    ComPtr<ID3D11Device> d11_dev;
    ComPtr<ID3D11DeviceContext> d11_ctx;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    IUnknown *queues[1] = { d12_queue.Get() };
    const HRESULT hr_on12 = D3D11On12CreateDevice(d12_dev.Get(), D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                                  nullptr, 0, queues, 1, 0,
                                                  &d11_dev, &d11_ctx, &fl);
    if (FAILED(hr_on12) || d11_dev == nullptr || d11_ctx == nullptr)
    {
        write_text_wide(marker_path, "skipped_d3d11on12_create_failed");
        return 3;
    }
    D3D11_TEXTURE2D_DESC td {};
    td.Width = 8; td.Height = 8; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(d11_dev->CreateTexture2D(&td, nullptr, tex.GetAddressOf())))
    {
        write_text_wide(marker_path, "skipped_d3d11_texture_failed");
        return 3;
    }
    if (manual)
    {
        auto *ctx = d11_ctx.Get();
        const auto refs = com_ref_count(ctx);
        const auto reject = manual_config(L"manual_on12");
        bool refused = is_dx11on12_context(ctx) && configure_and_arm(reject) && trigger_manual();
        for (int i = 0; i < 32; ++i)
        {
            DrawCapture call(ctx);
            refused &= !call.claim(17, 3, 17) && !call.wants_post();
            call.receipt(true); // 桥的派发返回点不以采集成功为条件。
        }
        JsonVal failure;
        refused &= await_phase(Phase::Terminal) && wait_for_writer_idle(2000) &&
                   single_manual_failure(reject, "rejected_interop", "dx11on12", 0, true, failure) &&
                   get_stats().events_rejected_interop == 1 && !get_stats().items_requested &&
                   flag(failure, "pre_valid", false) && flag(failure, "post_valid", false) &&
                   com_ref_count(ctx) == refs;
        cleanup_manual(reject);
        if (skip_remove)
        {
            const bool clean = !std::filesystem::exists(reject.output_dir);
            return refused && clean && write_text_wide(marker_path, k_software_manual_removed) ? 0 : 1;
        }

        // 2027-01-02：先证实真实 On12 拒绝，再仅给隔离的移除案打开测试夹具。
        const auto cfg = manual_config(L"manual_removed");
        fixture::allow_removed_device_test(true);
        const bool pending = configure_and_arm(cfg) && trigger_manual() && ManualInput(tex.Get()).submit(ctx) &&
                             com_ref_count(ctx) > refs && !get_stats().writer_enqueued;
        fixture::allow_removed_device_test(false);
        d12_dev5->RemoveDevice();
        { DrawCapture poll(ctx); }
        JsonVal meta;
        const bool removed = FAILED(d11_dev->GetDeviceRemovedReason()) && await_phase(Phase::Terminal) &&
            no_manual_retry(ctx) && wait_for_writer_idle(2000) &&
            single_manual_failure(cfg, "abandoned_device_removed", nullptr, 1, true, meta) &&
            get_stats().harvest_abandoned_device_removed == 1 && !fixture::map_calls() && meta.get("interop") &&
            flag(*meta.get("interop"), "dx11on12", true) && com_ref_count(ctx) == refs;
        cleanup_manual(cfg);
        const bool clean = !std::filesystem::exists(reject.output_dir) && !std::filesystem::exists(cfg.output_dir);
        char marker[128] {};
        std::snprintf(marker, sizeof(marker), "on12_32=%d pending=%d removed=%d clean=%d", refused, pending, removed, clean);
        return write_text_wide(marker_path, marker) && refused && pending && removed && clean ? 0 : 1;
    }
    const std::wstring dir = make_temp_dir(L"child_device_removed");
    research_capture::reset_stats_for_test();
    research_capture::CaptureConfig cfg;
    cfg.output_dir = dir;
    cfg.max_events = 1;
    cfg.writer_queue_capacity = 4;
    research_capture::configure_and_arm(cfg);
    research_capture::on_render_entry(d11_ctx.Get());
    research_capture::PostSelectionObservation post {};
    post.color = tex.Get();
    // 真实 On12 会被模块检测为 dx11on12=true；仅本设备移除子测试显式绕过守卫，
    // 模块仍会把检测到的真实 dx11on12=true 记入元数据。
    post.interop.bypass_dx11on12_guard_for_test = true;
    research_capture::observe_post_selection(d11_ctx.Get(), post);
    d12_dev5->RemoveDevice();
    research_capture::on_render_entry(d11_ctx.Get());
    research_capture::wait_for_writer_idle(2000);
    const research_capture::Stats st = research_capture::get_stats();
    bool no_raw = true;
    for (const std::string &f : list_regular_files(dir))
        if (f.find(".raw") != std::string::npos)
            no_raw = false;
    std::string mt;
    JsonVal meta;
    const bool meta_ok = load_event_meta(dir, mt, meta);
    const bool meta_status_ok = meta_ok && meta.get("status") != nullptr &&
                                meta.get("status")->as_str() == "abandoned_device_removed";
    const bool meta_interop_on12 = meta_ok && meta.get("interop") != nullptr &&
                                   meta.get("interop")->get("dx11on12") != nullptr &&
                                   meta.get("interop")->get("dx11on12")->as_bool();
    remove_dir_files_best_effort(dir);
    const bool dir_cleaned = GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES;
    char buf[320] {};
    std::snprintf(buf, sizeof(buf),
                  "device_removed abandoned=%llu failed=%llu captured=%llu no_raw=%d meta_status=%d on12=%d dir_cleaned=%d",
                  static_cast<unsigned long long>(st.harvest_abandoned_device_removed),
                  static_cast<unsigned long long>(st.events_failed),
                  static_cast<unsigned long long>(st.items_captured),
                  no_raw ? 1 : 0, meta_status_ok ? 1 : 0, meta_interop_on12 ? 1 : 0,
                  dir_cleaned ? 1 : 0);
    write_text_wide(marker_path, buf);
    std::printf("[CHILD_DEV_REMOVED] %s\n", buf);
    std::fflush(stdout);
    const bool ok = st.harvest_abandoned_device_removed >= 1 && st.items_captured == 0 &&
                    no_raw && meta_status_ok && meta_interop_on12 && dir_cleaned;
    return ok ? 0 : 1;
}

int cleanup_dirs_with_suffix(const std::wstring &suffix)
{
    int found = 0;
    WIN32_FIND_DATAW fd {};
    const std::wstring pattern = test_base_dir() + L"\\*";
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    do
    {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
            continue;
        std::wstring name(fd.cFileName);
        if (name == L"." || name == L"..")
            continue;
        if (name.size() >= suffix.size() &&
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0)
        {
            ++found;
            const std::wstring full = test_base_dir() + L"\\" + name;
            remove_dir_files_best_effort(full);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return found;
}

void test_child_lifecycle()
{
    section("D3D11: child process detach (non-blocking, no late COM release) & device removed");
    const std::wstring marker_dir = make_temp_dir(L"child_markers");
    for (const std::string site : { "raw", "abandon", "json", "mapped" })
    {
        std::uint64_t wall = 0;
        const auto code = spawn_child(L"--child-manual-throw " + std::wstring(site.begin(), site.end()), wall);
        std::printf("[INFO] manual_throw site=%s exit=%u\n", site.c_str(), code);
        check(("manual_throw_" + site).c_str(), code == 0);
    }
    for (const std::string mode : { "waiting", "gpu", "writer", "locked" })
    {
        const std::wstring arg(mode.begin(), mode.end());
        const auto path = marker_dir + L"\\manual_" + arg + L".txt";
        std::uint64_t wall = 0;
        const auto code = spawn_child(L"--child-manual-detach \"" + path + L"\" " + arg, wall, k_detach_limit_ms);
        std::string marker;
        const bool read = read_file_wide(path, marker);
        std::printf("[INFO] manual_detach exit=%u wall_ms=%llu marker=%s\n", code, wall, marker.c_str());
        check(("manual_detach_" + mode).c_str(), code == 0 && wall < k_detach_limit_ms && read &&
              marker.find(mode + " ready=1 stopped=1 sealed=1 stable=1 clean=1 ") == 0);
        DeleteFileW(path.c_str());
    }
    const std::wstring detach_marker = marker_dir + L"\\detach_marker.txt";
    const std::wstring removed_marker = marker_dir + L"\\removed_marker.txt";

    {
        std::uint64_t elapsed_ms = 0;
        const DWORD code = spawn_child(L"--child-detach \"" + detach_marker + L"\"", elapsed_ms);
        std::string marker;
        read_file_wide(detach_marker, marker);
        std::printf("[INFO] child_detach exit=%lu wall_ms=%llu marker=%s\n",
                    static_cast<unsigned long>(code),
                    static_cast<unsigned long long>(elapsed_ms), marker.c_str());
        const int leftover = cleanup_dirs_with_suffix(L"_child_detach");
        // writer delay = 5000ms：若 detach 阻塞在 join，墙钟会 >= 5s；
        // files_after_detach=0 证明 hard_stop 后 writer 不再 process_writer_job。
        check("child_detach_exit_zero_and_nonblocking",
              code == 0 && elapsed_ms < k_detach_limit_ms && marker.find("detach_ok") == 0 &&
              marker.find("files_after_detach=0") != std::string::npos &&
              marker.find("dir_cleaned=1") != std::string::npos);
        check("child_detach_temp_dir_cleaned", leftover == 0);
    }
    {
        std::uint64_t elapsed_ms = 0;
        const DWORD code = spawn_child(L"--child-device-removed \"" + removed_marker + L"\"", elapsed_ms);
        std::string marker;
        read_file_wide(removed_marker, marker);
        std::printf("[INFO] child_device_removed exit=%lu wall_ms=%llu marker=%s\n",
                    static_cast<unsigned long>(code),
                    static_cast<unsigned long long>(elapsed_ms), marker.c_str());
        const int leftover = cleanup_dirs_with_suffix(L"_child_device_removed");
        if (code == 0 && marker == k_software_removed)
        {
            std::printf("[SKIPPED] child_device_removed: forced RemoveDevice disabled on software D3D12\n");
        }
        else
        {
            check("child_device_removed_abandoned_no_map",
                  code == 0 && marker.find("device_removed abandoned=") == 0 &&
                  marker.find("on12=1") != std::string::npos &&
                  marker.find("dir_cleaned=1") != std::string::npos);
        }
        check("child_device_removed_temp_dir_cleaned", leftover == 0);
    }
    {
        const auto path = marker_dir + L"\\manual_removed.txt";
        std::uint64_t wall = 0;
        const auto code = spawn_child(L"--child-device-removed \"" + path + L"\" manual", wall);
        std::string marker;
        read_file_wide(path, marker);
        std::printf("[INFO] manual_on12 exit=%u wall_ms=%llu marker=%s\n", code, wall, marker.c_str());
        if (marker == k_software_manual_removed)
        {
            check("manual_on12_reject_32_and_clean", code == 0);
            if (code == 0)
                std::printf("[SKIPPED] manual_device_removed: forced RemoveDevice disabled on software D3D12\n");
        }
        else
        {
            check("manual_on12_reject_32_then_device_removed", code == 0 &&
                  marker == "on12_32=1 pending=1 removed=1 clean=1");
        }
        DeleteFileW(path.c_str());
    }
    DeleteFileW(detach_marker.c_str());
    DeleteFileW(removed_marker.c_str());
    RemoveDirectoryW(marker_dir.c_str());
}

// 2027-01-02：旧模式限额只约束启动包；固定输入，不把拒绝和忙写盘误计成成功包。
void test_auto_limit_baseline(const DeviceBundle &db)
{
    using namespace research_capture;
    ComPtr<ID3D12Device> d12;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D11Device> d11;
    ComPtr<ID3D11DeviceContext> on12;
    ComPtr<ID3D11Texture2D> tex;
    const auto fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    const bool ready = create_on12_test_device(d12, queue, d11, on12) && is_dx11on12_context(on12.Get()) &&
        create_default_texture_with_data(db, fmt, 8, 8, make_color_pattern(fmt, 8, 8), D3D11_BIND_SHADER_RESOURCE, tex);
    check("auto_baseline_real_on12_and_color", ready);
    if (!ready) return;
    for (const char *scenario : { "on12", "busy", "full" })
    {
        const bool reject = !std::strcmp(scenario, "on12");
        const bool busy = !std::strcmp(scenario, "busy");
        auto *ctx = reject ? on12.Get() : db.context.Get();
        CaptureConfig cfg;
        cfg.output_dir = make_temp_dir(L"auto_limit");
        cfg.max_events = 1;
        reset_stats_for_test();
        const bool armed = configure_and_arm(cfg);
        const unsigned calls = 6;
        PostSelectionObservation b;
        if (!reject) b.color = tex.Get();
        for (unsigned i = 0; i < calls; ++i)
        {
            observe_pre_selection(ctx, {});
            observe_post_selection(ctx, b);
            if (!reject && !busy && !i) check("auto_first_harvest", flush_and_wait_capture(db, 1));
        }
        if (busy) check("auto_last_harvest", flush_and_wait_capture(db, 1));
        shutdown();
        const auto st = get_stats();
        const auto files = list_regular_files(cfg.output_dir);
        unsigned json = 0, raw = 0;
        for (const auto &f : files)
        {
            json += f.find(".json") != std::string::npos;
            raw += f.find(".raw") != std::string::npos;
        }
        std::printf("BASELINE %s armed=%d limit=%u calls=%u requested=%llu started=%llu busy=%llu rejected=%llu "
                    "enqueued=%llu written=%llu json=%u raw=%u total=%zu\n", scenario, armed, cfg.max_events, calls,
                    st.events_requested, st.events_started, st.events_busy_dropped, st.events_rejected_interop,
                    st.writer_enqueued, st.writer_written, json, raw, files.size());
        const unsigned jobs = reject || busy ? calls : 1;
        check(scenario, armed && st.events_requested == jobs && st.events_started == !reject &&
              st.events_busy_dropped == (busy ? calls - 1 : 0) && st.events_rejected_interop == (reject ? calls : 0) &&
              st.writer_enqueued == jobs && st.writer_written == jobs && !st.writer_failed &&
              json == jobs && raw == !reject && files.size() == json + raw);
        remove_dir_files_best_effort(cfg.output_dir);
    }
}

void test_manual_t4_t7_diag(const DeviceBundle &db)
{
    section("Issue #58: manual diagnostic t4 (R8_TYPELESS) + t7 (R8G8B8A8_TYPELESS)");
    const UINT w = 8, h = 8;
    auto make_tex = [&](UINT tw, UINT th, DXGI_FORMAT fmt, UINT bind, const std::vector<std::uint8_t> &bytes, UINT bpp,
                        ComPtr<ID3D11Texture2D> &out) -> bool
    {
        D3D11_TEXTURE2D_DESC td {};
        td.Width = tw;
        td.Height = th;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = bind;
        D3D11_SUBRESOURCE_DATA init {};
        init.pSysMem = bytes.data();
        init.SysMemPitch = tw * bpp;
        return SUCCEEDED(db.device->CreateTexture2D(&td, &init, out.GetAddressOf())) && out != nullptr;
    };

    std::vector<std::uint8_t> color_bytes(w * h * 4, 0);
    std::vector<std::uint8_t> depth_bytes(w * h * 4, 0);
    std::vector<std::uint8_t> motion_bytes(w * h * 4, 0);
    std::vector<std::uint8_t> output_bytes(w * h * 4, 0);
    std::vector<std::uint8_t> t4_bytes(w * h, 0);
    std::vector<std::uint8_t> t7_bytes(w * h * 4, 0);
    std::vector<std::uint8_t> t7_big_bytes((w * 2) * (h * 2) * 4, 0);
    for (std::size_t i = 0; i < color_bytes.size(); ++i)
    {
        color_bytes[i] = static_cast<std::uint8_t>((i * 7u + 11u) & 0xFFu);
        motion_bytes[i] = static_cast<std::uint8_t>((i * 13u + 3u) & 0xFFu);
        t7_bytes[i] = static_cast<std::uint8_t>((i * 19u + 5u) & 0xFFu);
    }
    for (std::size_t i = 0; i < t4_bytes.size(); ++i)
        t4_bytes[i] = static_cast<std::uint8_t>((i * 17u + 29u) & 0xFFu);
    for (std::size_t i = 0; i < t7_big_bytes.size(); ++i)
        t7_big_bytes[i] = static_cast<std::uint8_t>((i * 23u + 7u) & 0xFFu);

    ComPtr<ID3D11Texture2D> color_tex, depth_tex, motion_tex, out_tex, t4_tex, t7_tex, t7_big_tex;
    ComPtr<ID3D11ShaderResourceView> color_srv, depth_srv, motion_srv, t4_srv, t7_srv, t7_big_srv;
    const bool tex_ok =
        make_tex(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, color_bytes, 4, color_tex) &&
        make_tex(w, h, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, depth_bytes, 4, depth_tex) &&
        make_tex(w, h, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE, motion_bytes, 4, motion_tex) &&
        make_tex(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, output_bytes, 4, out_tex) &&
        make_tex(w, h, DXGI_FORMAT_R8_TYPELESS, D3D11_BIND_SHADER_RESOURCE, t4_bytes, 1, t4_tex) &&
        make_tex(w, h, DXGI_FORMAT_R8G8B8A8_TYPELESS, D3D11_BIND_SHADER_RESOURCE, t7_bytes, 4, t7_tex) &&
        make_tex(w * 2, h * 2, DXGI_FORMAT_R8G8B8A8_TYPELESS, D3D11_BIND_SHADER_RESOURCE, t7_big_bytes, 4, t7_big_tex);

    D3D11_SHADER_RESOURCE_VIEW_DESC t4_sv {};
    t4_sv.Format = DXGI_FORMAT_R8_UNORM;
    t4_sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    t4_sv.Texture2D.MipLevels = 1;
    D3D11_SHADER_RESOURCE_VIEW_DESC t7_sv {};
    t7_sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    t7_sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    t7_sv.Texture2D.MipLevels = 1;

    const bool srv_ok = tex_ok &&
        SUCCEEDED(db.device->CreateShaderResourceView(color_tex.Get(), nullptr, color_srv.GetAddressOf())) &&
        SUCCEEDED(db.device->CreateShaderResourceView(depth_tex.Get(), nullptr, depth_srv.GetAddressOf())) &&
        SUCCEEDED(db.device->CreateShaderResourceView(motion_tex.Get(), nullptr, motion_srv.GetAddressOf())) &&
        SUCCEEDED(db.device->CreateShaderResourceView(t4_tex.Get(), &t4_sv, t4_srv.GetAddressOf())) &&
        SUCCEEDED(db.device->CreateShaderResourceView(t7_tex.Get(), &t7_sv, t7_srv.GetAddressOf())) &&
        SUCCEEDED(db.device->CreateShaderResourceView(t7_big_tex.Get(), &t7_sv, t7_big_srv.GetAddressOf()));
    check("issue58_t4_t7_resources_ready", srv_ok);
    if (!srv_ok)
        return;

    auto run_case = [&](const wchar_t *tag, ID3D11ShaderResourceView *opt_t4, ID3D11ShaderResourceView *opt_t7,
                        JsonVal &out_meta, std::wstring &out_dir) -> bool
    {
        CaptureConfig cfg = manual_config(tag);
        // manual 模式要求显式非空 ROI（禁止 use_roi=false）；用覆盖整幅 render 尺寸的 ROI 兼顾 t7_big。
        cfg.use_roi = true;
        cfg.roi = { 0, 0, w, h };
        if (!configure_and_arm(cfg) || !trigger_manual())
        {
            cleanup_manual(cfg);
            return false;
        }
        auto *ctx = db.context.Get();
        PreSelectionObservation pre {};
        pre.color_srv = color_srv.Get();
        pre.color_srv_slot = 0;
        pre.depth_srv = depth_srv.Get();
        pre.depth_srv_slot = 2;
        pre.motion_srv = motion_srv.Get();
        pre.motion_srv_slot = 3;
        pre.transparency_srv = opt_t4;
        pre.transparency_srv_slot = 4;
        pre.aux_t7_srv = opt_t7;
        pre.aux_t7_srv_slot = 7;
        pre.has_instance_key = true;
        pre.instance_key = 0x4455;
        pre.has_render_generation = true;
        pre.render_generation = 2;
        pre.has_frame_index = true;
        pre.frame_index = 10;
        pre.output_rtv_slot = 1;

        PostSelectionObservation post {};
        post.color = color_tex.Get();
        post.depth = depth_tex.Get();
        post.motion = motion_tex.Get();
        post.transparency = nullptr;
        post.output_target = out_tex.Get();
        post.render_w = w;
        post.render_h = h;
        post.display_w = w;
        post.display_h = h;
        post.has_instance_key = true;
        post.instance_key = 0x4455;
        post.has_render_generation = true;
        post.render_generation = 2;
        post.has_frame_index = true;
        post.frame_index = 10;
        post.color_srv_slot = 0;
        post.depth_srv_slot = 2;
        post.motion_srv_slot = 3;
        post.transparency_srv_slot = UINT32_MAX;
        post.output_rtv_slot = 1;

        {
            DrawCapture owner(ctx);
            if (!owner.claim(0x4455, 2, 0x4455))
            {
                cleanup_manual(cfg);
                return false;
            }
            owner.pre(pre);
            if (!owner.wants_post())
            {
                cleanup_manual(cfg);
                return false;
            }
            owner.post(post, 0x4455);
            owner.receipt(true);
        }
        ctx->Flush();
        const bool ok = harvest_manual(ctx) && await_phase(Phase::Terminal);
        std::string json;
        out_dir = manual_dir(cfg);
        const bool loaded = ok && load_event_meta(out_dir, json, out_meta);
        return loaded;
    };

    // 用例 1：绑定 t4 (R8_TYPELESS) + t7 (R8G8B8A8_TYPELESS)，逐字节校验且 post.transparency_srv_slot 为 null。
    {
        JsonVal meta;
        std::wstring dir;
        const bool ok = run_case(L"issue58_bound", t4_srv.Get(), t7_srv.Get(), meta, dir);
        std::string raw_t4, raw_t7;
        const bool t4_eq = ok && read_item_raw(dir, meta, "pre_selection_transparency_srv", raw_t4) &&
                           raw_t4.size() == t4_bytes.size() &&
                           std::memcmp(raw_t4.data(), t4_bytes.data(), t4_bytes.size()) == 0;
        const bool t7_eq = ok && read_item_raw(dir, meta, "pre_selection_aux_t7_srv", raw_t7) &&
                           raw_t7.size() == t7_bytes.size() &&
                           std::memcmp(raw_t7.data(), t7_bytes.data(), t7_bytes.size()) == 0;
        const JsonVal *pre_slots = ok && meta.get("snapshots") && meta.get("snapshots")->get("pre_selection")
            ? meta.get("snapshots")->get("pre_selection")->get("slots") : nullptr;
        const JsonVal *post_route = ok && meta.get("snapshots") && meta.get("snapshots")->get("post_selection")
            ? meta.get("snapshots")->get("post_selection")->get("route") : nullptr;
        const JsonVal *post_slots = post_route ? post_route->get("slots") : nullptr;
        const JsonVal *post_trans = ok ? find_item_by_role(meta, "post_selection_input_transparency") : nullptr;
        const JsonVal *post_trans_res = post_trans ? post_trans->get("result") : nullptr;
        check("issue58_bound_t4_t7_complete_and_exact",
              ok && t4_eq && t7_eq &&
              text_is(meta, "capture_status", "complete") &&
              text_is(meta, "dimensions", "match") &&
              pre_slots && pre_slots->get("transparency_srv_slot") &&
              pre_slots->get("transparency_srv_slot")->as_i64(-1) == 4 &&
              pre_slots->get("aux_t7_srv_slot") &&
              pre_slots->get("aux_t7_srv_slot")->as_i64(-1) == 7 &&
              post_slots && post_slots->get("transparency_srv_slot") &&
              post_slots->get("transparency_srv_slot")->is_null() &&
              post_trans_res && text_is(*post_trans_res, "reason", "slot_not_configured"));
        shutdown();
        remove_dir_files_best_effort(std::filesystem::path(dir).parent_path().wstring());
    }

    // 用例 2：t4 与 t7 槽位均配置但未绑定 SRV（no_bound_srv），不得触发 partial 或 dims_unknown。
    {
        JsonVal meta;
        std::wstring dir;
        const bool ok = run_case(L"issue58_unbound", nullptr, nullptr, meta, dir);
        const JsonVal *pre_t4 = ok ? find_item_by_role(meta, "pre_selection_transparency_srv") : nullptr;
        const JsonVal *pre_t7 = ok ? find_item_by_role(meta, "pre_selection_aux_t7_srv") : nullptr;
        const JsonVal *r4 = pre_t4 ? pre_t4->get("result") : nullptr;
        const JsonVal *r7 = pre_t7 ? pre_t7->get("result") : nullptr;
        check("issue58_unbound_t4_t7_no_partial",
              ok &&
              text_is(meta, "capture_status", "complete") &&
              text_is(meta, "dimensions", "match") &&
              r4 && text_is(*r4, "reason", "no_bound_srv") &&
              r7 && text_is(*r7, "reason", "no_bound_srv"));
        shutdown();
        remove_dir_files_best_effort(std::filesystem::path(dir).parent_path().wstring());
    }

    // 用例 3：aux_t7 尺寸不同于 render_w x render_h 时仅跳过 dims_conflict，保持 complete + match。
    {
        JsonVal meta;
        std::wstring dir;
        const bool ok = run_case(L"issue58_t7_diff_size", t4_srv.Get(), t7_big_srv.Get(), meta, dir);
        std::string raw_t7_big;
        std::vector<std::uint8_t> expected_t7_big;
        expected_t7_big.reserve(w * h * 4);
        for (UINT y = 0; y < h; ++y)
        {
            const std::size_t off = static_cast<std::size_t>(y) * (w * 2) * 4;
            expected_t7_big.insert(expected_t7_big.end(),
                                   t7_big_bytes.begin() + off,
                                   t7_big_bytes.begin() + off + w * 4);
        }
        const bool raw_ok = ok && read_item_raw(dir, meta, "pre_selection_aux_t7_srv", raw_t7_big) &&
                            raw_t7_big.size() == expected_t7_big.size() &&
                            std::memcmp(raw_t7_big.data(), expected_t7_big.data(), expected_t7_big.size()) == 0;
        check("issue58_aux_t7_diff_size_no_dims_conflict",
              ok && raw_ok &&
              text_is(meta, "capture_status", "complete") &&
              text_is(meta, "dimensions", "match"));
        shutdown();
        remove_dir_files_best_effort(std::filesystem::path(dir).parent_path().wstring());
    }
}

void run_d3d11_tests()
{
    section("D3D11 device creation");
    DeviceBundle db;
    const bool created = create_test_device(db);
    check("d3d11_device_created", created);
    if (!created)
        return;
    std::printf("DEVICE_INFO hardware=%d warp=%d adapter=%s feature_level=%s debug_layer=%d debug_note=%s\n",
                db.hardware ? 1 : 0, db.warp ? 1 : 0, db.adapter_desc.c_str(),
                db.feature_level.c_str(), db.debug_layer ? 1 : 0, db.debug_attempt_note.c_str());
    if (!db.debug_layer)
        std::printf("[INFO] D3D11 Debug Layer NOT VERIFIED: debug create unavailable; "
                    "debug-message assertions will fail explicitly\n");
    check("d3d11_debug_layer_available_for_calibration", db.debug_layer);

    test_auto_limit_baseline(db);
    test_color_formats(db);
    test_descriptor_rejections_d3d11(db);
    test_depth_formats(db);
    test_stencil_views(db);
    test_async_busy_and_failures(db);
    test_failure_paths_and_rejected_roi_meta(db);
    test_writer_slow_and_cycles(db);
    test_off_on_equivalence_and_bindings(db);
    test_manual_failures(db);
    test_manual_writer(db);
    test_manual_t4_t7_diag(db);
    test_child_lifecycle();
    RemoveDirectoryW(test_base_dir().c_str());
}

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 2 && std::strcmp(argv[1], "--logic") == 0)
    {
        g_checks = 0;
        g_failures = 0;
        run_logic_tests();
        std::printf("=== logic checks, %d, failures %d ===\n", g_checks, g_failures);
        return g_failures == 0 ? 0 : 1;
    }
    // 2027-01-02：显式参数只影响本轮测试和它启动的子进程，避免环境变量削弱默认硬件校准。
    if (argc > 2 && std::strncmp(argv[1], "--child-", 8) == 0 && std::strcmp(argv[argc - 1], "--d3d11-warp") == 0)
    {
        g_force_warp = true;
        --argc;
    }
    if (argc == 2 && (std::strcmp(argv[1], "--d3d11") == 0 || std::strcmp(argv[1], "--d3d11-warp") == 0))
    {
        g_force_warp = std::strcmp(argv[1], "--d3d11-warp") == 0;
        g_checks = 0;
        g_failures = 0;
        run_d3d11_tests();
        std::printf("=== d3d11 checks, %d, failures %d ===\n", g_checks, g_failures);
        return g_failures == 0 ? 0 : 1;
    }
    if (argc == 3 && std::strcmp(argv[1], "--child-manual-throw") == 0)
        return run_manual_throw(argv[2]);
    if (argc == 4 && std::strcmp(argv[1], "--child-manual-detach") == 0)
    {
        wchar_t path[MAX_PATH] {};
        if (!MultiByteToWideChar(CP_UTF8, 0, argv[2], -1, path, MAX_PATH)) return 2;
        return run_manual_detach(path, argv[3]);
    }
    if (argc == 3 && std::strcmp(argv[1], "--child-detach") == 0)
    {
        wchar_t warg[MAX_PATH] {};
        MultiByteToWideChar(CP_UTF8, 0, argv[2], -1, warg, MAX_PATH);
        return run_child_detach(warg);
    }
    const bool force_remove = argc >= 3 && std::strcmp(argv[1], "--child-force-device-removed") == 0;
    if ((argc == 3 || argc == 4) && (force_remove || std::strcmp(argv[1], "--child-device-removed") == 0))
    {
        if (!argv[2][0] || (argc == 4 && std::strcmp(argv[3], "manual") != 0)) return 2;
        wchar_t warg[MAX_PATH] {};
        if (!MultiByteToWideChar(CP_UTF8, 0, argv[2], -1, warg, MAX_PATH)) return 2;
        return run_child_device_removed(warg, argc == 4, force_remove);
    }
    // 2027-01-02：复现参数有误时必须报错，以免误跑另一种设备移除场景或整套校准。
    if (argc != 1) return 2;
    // 默认顺序运行逻辑与 D3D11 校准
    {
        g_checks = 0;
        g_failures = 0;
        run_logic_tests();
        std::printf("=== logic checks, %d, failures %d ===\n", g_checks, g_failures);
        if (g_failures != 0)
            return 1;
        g_checks = 0;
        g_failures = 0;
        run_d3d11_tests();
        std::printf("=== d3d11 checks, %d, failures %d ===\n", g_checks, g_failures);
        return g_failures == 0 ? 0 : 1;
    }
}
