#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <tlhelp32.h>

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "detours.h"
#include "PaimonImageMenuRuntime.h"
#include "RenderScaleMenu.h"
#include "Ffx12Backend.h"

// 2026-12-22（派蒙图像菜单运行时）：在原生图像页的帧率/抗锯齿下拉中追加选项。
//
// 为什么不直接 hook 菜单对象：游戏 7.3.0 的 Custom graphics 行共用
// `settings_dropdown_bind(ctx,row,kind,labels,method)`；行填充时由它把
// List<string> 交给 Dropdown.AddOptions，选中时统一进入 settings_value_changed。
// 我们只在 bind 阶段替换这次调用的临时 label 列表（原生标签 + 追加项），
// 在 value_changed 阶段吞掉追加项的下标并同步外部控制器。
//
// 已知边界：本实现只面向当前 7.3.0 构建；入口字节校验失败时整项关闭。
// 选择在 FpsUnlocker / OptiScaler 的配置里落地；是否即时生效取决于控制器
// 自身是否支持热重载（FpsUnlocker 在下次启动读取；OptiScaler 需重启）。
namespace
{
using LogFn = paimon_image_menu_log_fn;
using BindFn = void (*)(void *ctx, void *row, int kind, void *labels, void *method);
using ValueChangedFn = void (*)(void *ctx, int index, int kind, void *method);
using LabelsFn = void *(*)(int kind, void *method);
using StringAllocFn = void *(*)(int length, void *method);
using DropdownSetValueFn = void (*)(void *dropdown, int value, void *method);
using DropdownRefreshFn = void (*)(void *dropdown, void *method);
using DropdownGetValueFn = int (*)(void *dropdown, void *method);
using DropdownGetOptionsFn = void *(*)(void *dropdown, void *method);

constexpr int kKindFps = 1;        // GraphicsSettingEntryType.TargetFrameRate
constexpr int kKindRenderScale = 2; // 用于取得一个 9 槽 List<string> 当临时容器
constexpr int kKindAntiAliasing = 8;

// 当前游戏构建（YuanShen.exe 7.3.0.49816948）的入口偏移与入口字节。
constexpr std::uint32_t kRvaBind = 0xD7EC530;
constexpr std::uint32_t kRvaValueChangedA = 0xD803870;
constexpr std::uint32_t kRvaValueChangedB = 0xD7F79C0;
constexpr std::uint32_t kRvaLabels = 0xD2F72E0;
constexpr std::uint32_t kRvaStringAlloc = 0x14AB9F70;
constexpr std::uint32_t kRvaSetDropdown = 0x1519D2F0;
constexpr std::uint32_t kRvaRefreshDropdown = 0x1519D060;
constexpr std::uint32_t kRvaGetDropdownValue = 0x1519D2E0;
constexpr std::uint32_t kRvaGetDropdownOptions = 0x1519D260;

constexpr std::uint8_t kBindSig[] {0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x30};
constexpr std::uint8_t kValueChangedSig[] {
    0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x44, 0x89, 0xC7, 0x89, 0xD3,
    0x48, 0x89, 0xCE, 0x48, 0xC7, 0x44, 0x24, 0x28, 0x00, 0x00, 0x00, 0x00,
    0x80, 0x3D
};
constexpr std::uint8_t kLabelsSig[] {
    0x56, 0x48, 0x83, 0xEC, 0x30, 0x89, 0xCE, 0x48, 0xC7, 0x44, 0x24, 0x28,
    0x00, 0x00, 0x00, 0x00, 0x80, 0x3D
};
constexpr std::uint8_t kStringAllocSig[] {
    0x55, 0x56, 0x48, 0x83, 0xEC, 0x38, 0x48, 0x8D, 0x6C, 0x24, 0x30, 0x48,
    0xC7, 0x45, 0x00, 0xFE, 0xFF, 0xFF, 0xFF, 0x85, 0xC9
};
constexpr std::uint8_t kSetDropdownSig[] {
    0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x89, 0xD7, 0x48, 0x89, 0xCE, 0x80, 0x3D
};
constexpr std::uint8_t kRefreshDropdownSig[] {
    0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xCE, 0x48, 0x8B, 0x0D
};
constexpr std::uint8_t kGetDropdownValueSig[] {
    0x8B, 0x81, 0x00, 0x01, 0x00, 0x00, 0xC3
};
constexpr std::uint8_t kGetDropdownOptionsSig[] {
    0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x81, 0x08, 0x01, 0x00, 0x00
};

// 列表/字符串的 IL2CPP 布局；在 7.3.0 上由既有 RenderScaleMenu 与离线模块交叉确认。
constexpr std::size_t kListItems = 0x10;
constexpr std::size_t kListSize = 0x18;
constexpr std::size_t kListVersion = 0x1C;
constexpr std::size_t kArrayLength = 0x18;
constexpr std::size_t kArrayItems = 0x20;
constexpr std::size_t kStringLength = 0x10;
constexpr std::size_t kStringChars = 0x14;

HMODULE g_bridge_module = nullptr;
std::filesystem::path g_module_dir;
LogFn g_log = nullptr;
// 渲染精度行（kind=2）的 Dropdown；只用于切换 AA 后同步游戏 UI 选中项，
// 标签替换仍由 RenderScaleMenu 自己完成。
void *g_render_scale_dropdown = nullptr;
std::atomic_bool g_shutdown_requested { false };
std::atomic_bool g_started { false };
std::atomic_bool g_enabled { false };
std::atomic_bool g_fps_enabled { false };
std::atomic_bool g_aa_enabled { false };
std::atomic<int> g_current_aa_mode { -2 };   // -2 = 未读取；-1 = SMAA；0..3 = AaMode
std::atomic<int> g_opti_loaded_aa_mode { -2 }; // OptiScaler 启动加载的 AA 模式；-2 未知
std::atomic_bool g_aa_opti_present { false };   // OptiScaler 是否实际加载且标准配置可用
std::atomic_bool g_hooks_attached { false };
std::atomic_bool g_in_bind { false };
std::atomic_bool g_applying { false };

BindFn g_original_bind = nullptr;
ValueChangedFn g_original_value_changed_a = nullptr;
ValueChangedFn g_original_value_changed_b = nullptr;
LabelsFn g_labels = nullptr;
StringAllocFn g_string_alloc = nullptr;
DropdownSetValueFn g_set_dropdown_value = nullptr;
DropdownRefreshFn g_refresh_dropdown = nullptr;
DropdownGetValueFn g_get_dropdown_value = nullptr;
DropdownGetOptionsFn g_get_dropdown_options = nullptr;

struct KindState
{
    bool active = false;
    int native_count = 0;
    void *row = nullptr;
    void *dropdown = nullptr;
    std::vector<std::wstring> native_labels;
    // FPS 自定义可见列表与下标到目标值；AA 可见列表与下标到模式（-1 = SMAA）。
    std::vector<std::wstring> visible_labels;
    std::vector<std::uint32_t> fps_targets;
    std::vector<int> aa_modes;
    int native_smaa_index = -1;
    int native_fsr2_index = -1;
    int native_selected_index = -1;
    std::uint32_t current_fps = 0;
};

enum class AaMode
{
    Dlss = 0,
    Fsr4 = 1,
    Fsr4Int8 = 2,
    Xess = 3
};

// FSR4 INT8 / XeSS 依赖 OptiScaler 的内部超分器，切换后需 OptiScaler 内部重建才即时生效。
// DLSS 走桥 NGX 直连 NVIDIA、原生 FSR 4 / SMAA 走桥自带 FFX12，均不依赖 OptiScaler，
// 可即时热切换（与是否加载 OptiScaler 无关）。
bool opti_scaler_dependent_aa_mode(int mode)
{
    return mode == static_cast<int>(AaMode::Fsr4Int8) ||
           mode == static_cast<int>(AaMode::Xess);
}

RenderScaleBackend render_scale_backend_from_aa_mode(int mode)
{
    switch (mode)
    {
    case static_cast<int>(AaMode::Dlss):
        return RenderScaleBackend::Dlss;
    case static_cast<int>(AaMode::Fsr4):
    case static_cast<int>(AaMode::Fsr4Int8):
        return RenderScaleBackend::Fsr;
    case static_cast<int>(AaMode::Xess):
        return RenderScaleBackend::Xess;
    default:
        return RenderScaleBackend::Native;
    }
}

std::mutex g_state_mutex;
KindState g_fps_state;
KindState g_aa_state;

constexpr std::uint32_t kFpsIpcFramerateOffset = 4;
constexpr char kFpsIpcName[] = "Global\\2DE95FDC-6AB7-4593-BFE6-760DD4AB422B";
// FpsUnlocker 3.6.3 的 stub 把目标帧率夹在 10..1000；桥要在“无限制”时真正放开，
// 因此把 stub 写回帧率变量的那一条指令改成 NOP，由桥的 watcher 直接写游戏变量。
constexpr std::uint32_t kFpsUnlimitedTarget = 100000;
constexpr std::uint32_t kFpsMinTarget = 10;
constexpr std::uint32_t kFpsMaxTarget = 100000;
constexpr std::uint32_t kFpsFixedTargets[] {30, 60, 120, 180, 240};
constexpr const wchar_t *kFpsUnlimitedLabel = L"无限制";

// 2026-12-22（用户要求）：帧率菜单不提供 300 帧固定档；固定档仅 30/60/120/180/240，
// 其它数值一律走「自定义」输入。下面断言防止后续误加回 300。
constexpr bool fps_fixed_targets_exclude_300()
{
    for (const std::uint32_t target : kFpsFixedTargets)
    {
        if (target == 300u)
            return false;
    }
    return true;
}
static_assert(fps_fixed_targets_exclude_300(), "300 FPS preset must remain removed");

// UnlockerStub.dll 3.6.3 的帧率写回循环（RVA 来自官方 release 的 disassembly）：
//   0x26AC  mov dword ptr [rsp+0x44], 0x3e8   ; clamp 上界
//   0x26D2  cmp ebx, 0x3e8
//   0x26DE  mov rax, qword ptr [rip+0xe780b]  ; pFramerate 全局指针（RVA 0xE9EF0）
//   0x26E5  mov dword ptr [rax], ecx          ; *pFramerate = target
// 只把最后一条写回改成 NOP；其它逻辑保持原样，桥的 watcher 每 62ms 写一次目标值。
constexpr std::uint32_t kStubRvaWriteFramerate = 0x26E5;
constexpr std::uint32_t kStubRvaFrameratePointer = 0xE9EF0;
constexpr std::uint32_t kStubModuleScanLimit = 0x400000;
constexpr std::uint8_t kStubWriteSig[] {0x89, 0x08};
constexpr std::uint8_t kStubClampSig[] {0xC7, 0x44, 0x24, 0x44, 0xE8, 0x03, 0x00, 0x00};
constexpr std::uint8_t kStubLoadSig[] {0x48, 0x8B, 0x05};

std::atomic<std::uint32_t> g_fps_target {0};
std::atomic_bool g_fps_watcher_started {false};
std::atomic_bool g_fps_stub_patched {false};
std::atomic<std::uintptr_t> g_fps_game_variable {0};
HANDLE g_fps_watcher_thread = nullptr;
std::uint8_t g_stub_write_original[2] {0, 0};
HMODULE g_stub_module = nullptr;

void log_msg(const std::string &message)
{
    if (g_log != nullptr)
        g_log(message);
}

void log_line(const char *message)
{
    if (g_log != nullptr)
        g_log(std::string(message));
}

// 2026-12-22（派蒙 AA 切换）：按所选抗锯齿切换桥的后端。
//   SMAA / FSR 4  → 桥自带 FFX12（FSR4 不再经 OptiScaler 的 NGX 代理）
//   DLSS / XeSS / FSR 4 INT8 → NGX（OptiScaler 提供对应超分）
// 运行时切换只改 ffx12::backend()；桥的 load_config 仍是下次启动的初值。
void apply_aa_bridge_backend(int mode, const char *source)
{
    g_current_aa_mode.store(mode, std::memory_order_release);
    const bool native_backend = mode == -1 || mode == static_cast<int>(AaMode::Fsr4);
    const ffx12::BackendKind target =
        native_backend ? ffx12::BackendKind::Native : ffx12::BackendKind::Ngx;
    if (ffx12::backend() == target)
        return;
    ffx12::set_backend(target);
    log_msg(std::string("aa_bridge_backend source=") + source +
            " backend=" + (native_backend ? "native" : "ngx") +
            " mode=" + std::to_string(mode));
}

// 2026-12-22（OptiScaler 运行时切换限制）：OptiScaler v0.9.5 只在启动时读取核心配置，
// 运行期改 ini 不会更新内存中的 Dx11Upscaler/Fsr4ForceEnableInt8。若派蒙 AA 目标依赖
// OptiScaler 且与启动加载模式不同，当前会话的重点超分器仍是启动项，需要重启后生效。
// 该判定只用于菜单「需重启」标记、日志与待生效期间的 jitter 定向，不改变目标模式的持久化。
bool aa_optiscaler_restart_required(int mode)
{
    if (!g_aa_opti_present.load(std::memory_order_acquire) ||
        !opti_scaler_dependent_aa_mode(mode))
        return false;
    const int loaded = g_opti_loaded_aa_mode.load(std::memory_order_acquire);
    return loaded >= -1 && loaded != mode;
}

bool read_bytes(const void *address, void *out, std::size_t size)
{
    SIZE_T read = 0;
    return ReadProcessMemory(GetCurrentProcess(), address, out, size, &read) != 0 && read == size;
}

bool write_bytes(void *address, const void *data, std::size_t size)
{
    SIZE_T written = 0;
    return WriteProcessMemory(GetCurrentProcess(), address, data, size, &written) != 0 && written == size;
}

template <typename T>
bool read_value(const void *address, T &out)
{
    return read_bytes(address, &out, sizeof(T));
}

template <typename T>
bool write_value(void *address, const T &value)
{
    return write_bytes(address, &value, sizeof(T));
}

bool signature_matches(std::uintptr_t address, const std::uint8_t *sig, std::size_t size)
{
    std::uint8_t actual[32] {};
    if (size > sizeof(actual) || !read_bytes(reinterpret_cast<const void *>(address), actual, size))
        return false;
    return std::memcmp(actual, sig, size) == 0;
}

bool read_managed_string(void *string, std::wstring &out)
{
    out.clear();
    if (string == nullptr)
        return false;
    const auto base = reinterpret_cast<std::uintptr_t>(string);
    std::int32_t length = 0;
    if (!read_value(reinterpret_cast<const void *>(base + kStringLength), length))
        return false;
    if (length < 0 || length > 512)
        return false;
    if (length == 0)
        return true;
    std::vector<wchar_t> chars(static_cast<std::size_t>(length));
    if (!read_bytes(reinterpret_cast<const void *>(base + kStringChars), chars.data(),
                    chars.size() * sizeof(wchar_t)))
        return false;
    out.assign(chars.data(), chars.size());
    return true;
}

void *allocate_managed_string(const std::wstring &text)
{
    if (g_string_alloc == nullptr)
        return nullptr;
    void *memory = g_string_alloc(static_cast<int>(text.size()), nullptr);
    if (memory == nullptr)
        return nullptr;
    if (!text.empty() &&
        !write_bytes(reinterpret_cast<void *>(reinterpret_cast<std::uintptr_t>(memory) + kStringChars),
                     text.data(), text.size() * sizeof(wchar_t)))
        return nullptr;
    return memory;
}

std::string wide_to_utf8(const std::wstring &text)
{
    if (text.empty())
        return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(),
                                           static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0)
        return {};
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                        out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring read_render_scale_caption_text()
{
    if (g_render_scale_dropdown == nullptr)
        return {};
    void *caption = nullptr;
    if (!read_value(reinterpret_cast<const void *>(
                        reinterpret_cast<std::uintptr_t>(g_render_scale_dropdown) + 0xE0),
                    caption) ||
        caption == nullptr)
        return {};
    void *text = nullptr;
    if (!read_value(reinterpret_cast<const void *>(reinterpret_cast<std::uintptr_t>(caption) + 0xE0),
                    text) ||
        text == nullptr)
        return {};
    std::wstring out;
    if (!read_managed_string(text, out))
        return {};
    return out;
}

// 直接调用游戏 Dropdown 的 captionText.set_text（与 Dropdown.RefreshShownValue 内部
// 使用的虚函数槽一致），用于 AA 切换后刷新渲染精度行的显示文本。游戏自己的
// value_changed 在选中项不变时不会重新执行（Unity Dropdown.SetValue 同值直接返回）。
bool set_render_scale_caption_text(const std::wstring &label)
{
    if (g_render_scale_dropdown == nullptr || label.empty())
        return false;
    void *caption = nullptr;
    if (!read_value(reinterpret_cast<const void *>(
                        reinterpret_cast<std::uintptr_t>(g_render_scale_dropdown) + 0xE0),
                    caption) ||
        caption == nullptr)
        return false;
    std::uintptr_t klass = 0;
    if (!read_value(caption, klass) || klass == 0)
        return false;
    void *setter = nullptr;
    if (!read_value(reinterpret_cast<const void *>(klass + 0x358), setter) || setter == nullptr)
        return false;
    void *string = allocate_managed_string(label);
    if (string == nullptr)
        return false;
    using SetTextFn = void (*)(void *, void *, void *);
    reinterpret_cast<SetTextFn>(setter)(caption, string, nullptr);
    return true;
}

bool read_list_shape(void *list, std::uint32_t &size, void *&items, std::uint32_t &capacity)
{
    if (list == nullptr)
        return false;
    const auto base = reinterpret_cast<std::uintptr_t>(list);
    std::int32_t count = 0;
    void *array = nullptr;
    if (!read_value(reinterpret_cast<const void *>(base + kListSize), count) || count < 0)
        return false;
    if (!read_value(reinterpret_cast<const void *>(base + kListItems), array) || array == nullptr)
        return false;
    std::uint32_t length = 0;
    if (!read_value(reinterpret_cast<const void *>(reinterpret_cast<std::uintptr_t>(array) + kArrayLength),
                    length))
        return false;
    size = static_cast<std::uint32_t>(count);
    items = array;
    capacity = length;
    return true;
}

bool read_list_items(void *list, std::vector<void *> &out)
{
    std::uint32_t size = 0;
    std::uint32_t capacity = 0;
    void *array = nullptr;
    if (!read_list_shape(list, size, array, capacity) || size > capacity || size > 64)
        return false;
    out.resize(size);
    if (size == 0)
        return true;
    return read_bytes(reinterpret_cast<const void *>(reinterpret_cast<std::uintptr_t>(array) + kArrayItems),
                      out.data(), size * sizeof(void *));
}

using GetDropdownVirtualFn = void *(*)(void *, void *);

void *read_dropdown_from_row(void *row)
{
    if (row == nullptr)
        return nullptr;
    // 游戏自己的 settings_dropdown_bind 是通过 row 的类方法表取 Dropdown：
    //   rax = [row]; call qword ptr [rax+0x130]（第二个参数传 0）。
    // 旧的 row+0x40 在本构建不能保证是 Dropdown；按游戏同一路径取，避免把非 Dropdown
    // 指针交给 set_value/get_value 造成异常。
    std::uintptr_t klass = 0;
    if (read_value(row, klass) && klass != 0)
    {
        void *method = nullptr;
        if (read_value(reinterpret_cast<const void *>(klass + 0x130), method) && method != nullptr)
        {
            const auto get_dropdown = reinterpret_cast<GetDropdownVirtualFn>(method);
            if (void *dropdown = get_dropdown(row, nullptr); dropdown != nullptr)
                return dropdown;
        }
    }
    // 回退：旧实现使用的组件缓存字段；只在上面取不到时使用。
    void *dropdown = nullptr;
    (void)read_value(reinterpret_cast<const void *>(reinterpret_cast<std::uintptr_t>(row) + 0x40),
                     dropdown);
    return dropdown;
}

// ---- 外部控制器配置读写 -----------------------------------------------------

bool read_file_bytes(const std::filesystem::path &path, std::string &out)
{
    try
    {
        std::ifstream file(path, std::ios::binary);
        if (!file)
            return false;
        out.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        return true;
    }
    catch (...)
    {
        return false;
    }
}

std::string to_lower_ascii(std::string value)
{
    for (char &ch : value)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return value;
}

std::string trim_ascii(std::string value)
{
    std::size_t begin = 0;
    std::size_t end = value.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(value[begin])) != 0)
        ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1])) != 0)
        --end;
    return value.substr(begin, end - begin);
}

bool write_file_atomic(const std::filesystem::path &path, const std::string &bytes)
{
    try
    {
        std::filesystem::path temp = path;
        temp += L".paimon-tmp";
        {
            std::ofstream file(temp, std::ios::binary | std::ios::trunc);
            if (!file)
                return false;
            file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            if (!file)
                return false;
        }
        if (MoveFileExW(temp.c_str(), path.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0)
        {
            std::error_code ignored;
            std::filesystem::remove(temp, ignored);
            return false;
        }
        return true;
    }
    catch (...)
    {
        return false;
    }
}

std::filesystem::path find_first_file(
    const std::vector<std::filesystem::path> &candidates)
{
    for (const auto &candidate : candidates)
    {
        std::error_code error;
        if (std::filesystem::is_regular_file(candidate, error))
            return candidate;
    }
    return {};
}

std::filesystem::path fps_config_path()
{
    if (g_module_dir.empty())
        return {};
    const auto package_root = g_module_dir.parent_path();
    return find_first_file({
        package_root / L"FpsUnlocker" / L"fps_config.json",
        package_root.parent_path() / L"FpsUnlocker" / L"fps_config.json",
    });
}

std::filesystem::path optiscaler_ini_path()
{
    if (g_module_dir.empty())
        return {};
    return find_first_file({
        g_module_dir.parent_path() / L"OptiScaler" / L"OptiScaler.ini",
        g_module_dir / L"OptiScaler.ini",
        g_module_dir / L"OptiScaler" / L"OptiScaler.ini",
    });
}

bool optiscaler_installed()
{
    const auto ini = optiscaler_ini_path();
    if (ini.empty())
        return false;
    std::error_code ec;
    if (!std::filesystem::exists(ini, ec) || ec)
        return false;
    return std::filesystem::exists(ini.parent_path() / L"OptiScaler.dll", ec) && !ec;
}

// 只有模块已实际加载且标准配置存在时才把 OptiScaler 视为可用；FFX/NGX 桥后端
// 本身不依赖 OptiScaler，OptiScaler 未加载时 DLSS(直接 NGX)/FSR 4 原生(FFX) 仍可工作。
bool optiscaler_active()
{
    return GetModuleHandleW(L"OptiScaler.dll") != nullptr && optiscaler_installed();
}

// DllList 是 FpsUnlocker 的注入模块列表；只从中检查 OptiScaler 是否会被加载。
// found=false 表示配置里没有可用的 DllList（调用方回退到文件探测）。
bool dll_list_contains_optiscaler(const std::string &text, bool &found)
{
    found = false;
    const std::string key = "\"DllList\"";
    const std::size_t key_pos = text.find(key);
    if (key_pos == std::string::npos)
        return false;
    const std::size_t colon = text.find(':', key_pos + key.size());
    if (colon == std::string::npos)
        return false;
    const std::size_t begin = text.find('[', colon + 1);
    if (begin == std::string::npos)
        return false;
    const std::size_t end = text.find(']', begin + 1);
    if (end == std::string::npos)
        return false;
    found = true;
    const std::string list = to_lower_ascii(text.substr(begin, end - begin));
    return list.find("optiscaler") != std::string::npos;
}

bool optiscaler_expected_at_startup()
{
    const auto path = fps_config_path();
    if (!path.empty())
    {
        std::string text;
        if (read_file_bytes(path, text))
        {
            bool found = false;
            const bool listed = dll_list_contains_optiscaler(text, found);
            if (found)
            {
                log_msg(std::string("aa_startup_opti_expect=") + (listed ? "1" : "0") +
                        " source=dlllist");
                return listed;
            }
        }
    }
    const bool installed = optiscaler_installed();
    log_msg(std::string("aa_startup_opti_expect=") + (installed ? "1" : "0") +
            " source=files");
    return installed;
}

bool json_find_uint(const std::string &text, const char *key, std::uint32_t &out,
                    std::size_t &digits_begin, std::size_t &digits_end)
{
    const std::string quoted = std::string("\"") + key + "\"";
    const std::size_t key_pos = text.find(quoted);
    if (key_pos == std::string::npos)
        return false;
    std::size_t pos = key_pos + quoted.size();
    while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos])) != 0)
        ++pos;
    if (pos >= text.size() || text[pos] != ':')
        return false;
    ++pos;
    while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos])) != 0)
        ++pos;
    const std::size_t begin = pos;
    if (pos >= text.size() || std::isdigit(static_cast<unsigned char>(text[pos])) == 0)
        return false;
    std::uint64_t parsed = 0;
    while (pos < text.size() && std::isdigit(static_cast<unsigned char>(text[pos])) != 0)
    {
        parsed = parsed * 10 + static_cast<unsigned>(text[pos] - '0');
        if (parsed > 0xFFFFFFFFull)
            return false;
        ++pos;
    }
    digits_begin = begin;
    digits_end = pos;
    out = static_cast<std::uint32_t>(parsed);
    return true;
}

bool read_fps_target(std::uint32_t &target)
{
    const auto path = fps_config_path();
    if (path.empty())
        return false;
    std::string text;
    if (!read_file_bytes(path, text))
        return false;
    std::size_t begin = 0;
    std::size_t end = 0;
    return json_find_uint(text, "FPSTarget", target, begin, end);
}

bool write_fps_target(std::uint32_t target)
{
    const auto path = fps_config_path();
    if (path.empty())
    {
        log_line("fps_config_missing; FpsUnlocker target not written");
        return false;
    }
    std::string text;
    if (!read_file_bytes(path, text))
    {
        log_line("fps_config_read_failed");
        return false;
    }
    std::uint32_t current = 0;
    std::size_t begin = 0;
    std::size_t end = 0;
    if (!json_find_uint(text, "FPSTarget", current, begin, end))
    {
        log_line("fps_config_missing_key FPSTarget");
        return false;
    }
    const std::string replacement = std::to_string(target);
    text.replace(begin, end - begin, replacement);
    if (!write_file_atomic(path, text))
    {
        log_line("fps_config_write_failed");
        return false;
    }
    log_msg("fps_target_applied target=" + std::to_string(target));
    return true;
}

// 桥自有 FPS 状态：解帧器退出时会把 fps_config.json 回写成它启动时读到的旧值，
// 安装器也会在下次启动前覆盖 FPSTarget。为避免菜单选择被这两条路径回退，桥把
// 玩家选择保存在自己的文件里；每次启动时由桥写回 FpsUnlocker 的共享内存 IPC
// （解帧器 stub 每 62ms 轮询该字段），并同步写一份 fps_config.json 供解帧器 UI 使用。
std::filesystem::path fps_sidecar_path()
{
    if (g_module_dir.empty())
        return {};
    return g_module_dir / L"PaimonImageMenuFps.json";
}

bool read_fps_sidecar(std::uint32_t &target)
{
    const auto path = fps_sidecar_path();
    if (path.empty())
        return false;
    std::string text;
    if (!read_file_bytes(path, text))
        return false;
    std::size_t begin = 0;
    std::size_t end = 0;
    return json_find_uint(text, "Target", target, begin, end) && target >= kFpsMinTarget &&
           target <= kFpsMaxTarget;
}

bool write_fps_sidecar(std::uint32_t target)
{
    const auto path = fps_sidecar_path();
    if (path.empty())
        return false;
    const std::string text = "{\n  \"Target\": " + std::to_string(target) + "\n}\n";
    if (!write_file_atomic(path, text))
    {
        log_line("fps_sidecar_write_failed");
        return false;
    }
    return true;
}

// 桥自有 AA 状态：OptiScaler 不安装/不加载时，帧率之外的 AA 选择仍要能由桥菜单持久化，
// 不被 OptiScaler.ini 缺失牵制。ModeIndex = mode + 1（0=SMAA，1..4=AaMode）。
std::filesystem::path aa_sidecar_path()
{
    if (g_module_dir.empty())
        return {};
    return g_module_dir / L"PaimonImageMenuAa.json";
}

bool read_aa_sidecar(int &mode)
{
    mode = -1;
    const auto path = aa_sidecar_path();
    if (path.empty())
        return false;
    std::string text;
    if (!read_file_bytes(path, text))
        return false;
    std::uint32_t index = 0;
    std::size_t begin = 0;
    std::size_t end = 0;
    if (!json_find_uint(text, "ModeIndex", index, begin, end) || index > 4u)
        return false;
    mode = static_cast<int>(index) - 1;
    return true;
}

bool write_aa_sidecar(int mode)
{
    if (mode < -1 || mode > 3)
        return false;
    const auto path = aa_sidecar_path();
    if (path.empty())
        return false;
    const std::string text = "{\n  \"ModeIndex\": " + std::to_string(mode + 1) + "\n}\n";
    if (!write_file_atomic(path, text))
    {
        log_line("aa_sidecar_write_failed");
        return false;
    }
    return true;
}

bool write_fps_ipc_quiet(std::uint32_t target)
{
    if (target < kFpsMinTarget || target > kFpsMaxTarget)
        return false;
    HANDLE mapping = OpenFileMappingA(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, kFpsIpcName);
    if (mapping == nullptr)
        return false;
    void *view = MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0);
    if (view == nullptr)
    {
        CloseHandle(mapping);
        return false;
    }
    const std::int32_t value = static_cast<std::int32_t>(target);
    const bool written = write_value(static_cast<std::uint8_t *>(view) + kFpsIpcFramerateOffset, value);
    UnmapViewOfFile(view);
    CloseHandle(mapping);
    return written;
}

bool apply_fps_ipc(std::uint32_t target)
{
    if (target < kFpsMinTarget || target > kFpsMaxTarget)
        return false;
    HANDLE mapping = OpenFileMappingA(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, kFpsIpcName);
    if (mapping == nullptr)
    {
        log_line("fps_ipc_open_failed");
        return false;
    }
    void *view = MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0);
    if (view == nullptr)
    {
        CloseHandle(mapping);
        log_line("fps_ipc_map_failed");
        return false;
    }
    const std::int32_t value = static_cast<std::int32_t>(target);
    const bool written = write_value(static_cast<std::uint8_t *>(view) + kFpsIpcFramerateOffset, value);
    UnmapViewOfFile(view);
    CloseHandle(mapping);
    if (!written)
        log_line("fps_ipc_write_failed");
    return written;
}

std::string hex_u64(std::uint64_t value)
{
    char buffer[32] {};
    std::snprintf(buffer, sizeof(buffer), "0x%llX", static_cast<unsigned long long>(value));
    return std::string(buffer);
}

HMODULE find_unlocker_stub_module()
{
    HMODULE stub = GetModuleHandleW(L"UnlockerStub.dll");
    if (stub == nullptr)
        stub = GetModuleHandleW(L"UnlockerStub");
    return stub;
}

bool is_writable_pointer(std::uintptr_t address)
{
    if (address == 0)
        return false;
    MEMORY_BASIC_INFORMATION memory {};
    if (VirtualQuery(reinterpret_cast<const void *>(address), &memory, sizeof(memory)) == 0)
        return false;
    if (memory.State != MEM_COMMIT)
        return false;
    const DWORD protect = memory.Protect & 0xFF;
    return protect == PAGE_READWRITE || protect == PAGE_EXECUTE_READWRITE ||
           protect == PAGE_WRITECOPY || protect == PAGE_EXECUTE_WRITECOPY;
}

using NtQueryInformationThreadFn = LONG (WINAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG);

std::vector<HANDLE> suspend_stub_threads(std::uintptr_t base)
{
    std::vector<HANDLE> suspended;
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto query = ntdll != nullptr
        ? reinterpret_cast<NtQueryInformationThreadFn>(
              GetProcAddress(ntdll, "NtQueryInformationThread"))
        : nullptr;
    if (query == nullptr)
        return suspended;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return suspended;
    THREADENTRY32 entry {};
    entry.dwSize = sizeof(entry);
    const DWORD pid = GetCurrentProcessId();
    if (Thread32First(snapshot, &entry))
    {
        do
        {
            if (entry.th32OwnerProcessID != pid)
                continue;
            const HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION,
                                             FALSE, entry.th32ThreadID);
            if (thread == nullptr)
                continue;
            std::uintptr_t start = 0;
            const LONG status = query(thread, 9 /* ThreadQuerySetWin32StartAddress */, &start,
                                      sizeof(start), nullptr);
            if (status == 0 && start >= base && start < base + kStubModuleScanLimit)
            {
                if (SuspendThread(thread) != static_cast<DWORD>(-1))
                    suspended.push_back(thread);
                else
                    CloseHandle(thread);
            }
            else
            {
                CloseHandle(thread);
            }
        } while (Thread32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return suspended;
}

bool patch_stub_write_nop()
{
    if (g_fps_stub_patched.load(std::memory_order_acquire))
        return true;
    const HMODULE stub = find_unlocker_stub_module();
    if (stub == nullptr)
        return false;
    const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(stub);
    if (!signature_matches(base + 0x26AC, kStubClampSig, sizeof(kStubClampSig)) ||
        !signature_matches(base + 0x26DE, kStubLoadSig, sizeof(kStubLoadSig)) ||
        !signature_matches(base + kStubRvaWriteFramerate, kStubWriteSig, sizeof(kStubWriteSig)))
    {
        log_line("fps_stub_patch failed reason=pattern_mismatch");
        return false;
    }
    std::uintptr_t game_variable = 0;
    if (!read_value(reinterpret_cast<const void *>(base + kStubRvaFrameratePointer), game_variable) ||
        !is_writable_pointer(game_variable))
    {
        log_line("fps_stub_patch failed reason=framerate_pointer");
        return false;
    }
    auto *write_instruction = reinterpret_cast<std::uint8_t *>(base + kStubRvaWriteFramerate);
    const std::vector<HANDLE> suspended = suspend_stub_threads(base);
    DWORD old_protect = 0;
    if (VirtualProtect(write_instruction, sizeof(kStubWriteSig), PAGE_EXECUTE_READWRITE,
                       &old_protect) == 0)
    {
        for (const HANDLE thread : suspended)
        {
            ResumeThread(thread);
            CloseHandle(thread);
        }
        log_line("fps_stub_patch failed reason=virtual_protect");
        return false;
    }
    g_stub_write_original[0] = write_instruction[0];
    g_stub_write_original[1] = write_instruction[1];
    write_instruction[0] = 0x90;
    write_instruction[1] = 0x90;
    FlushInstructionCache(GetCurrentProcess(), write_instruction, sizeof(kStubWriteSig));
    DWORD ignored = 0;
    VirtualProtect(write_instruction, sizeof(kStubWriteSig), old_protect, &ignored);
    for (const HANDLE thread : suspended)
    {
        ResumeThread(thread);
        CloseHandle(thread);
    }
    g_stub_module = stub;
    g_fps_game_variable.store(game_variable, std::memory_order_release);
    g_fps_stub_patched.store(true, std::memory_order_release);
    log_msg("fps_stub_patch ok pFramerate=" + hex_u64(game_variable) +
            " suspended=" + std::to_string(suspended.size()));
    return true;
}

void restore_stub_write()
{
    if (!g_fps_stub_patched.exchange(false, std::memory_order_acq_rel))
        return;
    const HMODULE stub = find_unlocker_stub_module();
    if (stub == nullptr)
        return;
    auto *write_instruction = reinterpret_cast<std::uint8_t *>(
        reinterpret_cast<std::uintptr_t>(stub) + kStubRvaWriteFramerate);
    DWORD old_protect = 0;
    if (VirtualProtect(write_instruction, sizeof(g_stub_write_original), PAGE_EXECUTE_READWRITE,
                       &old_protect) == 0)
        return;
    write_instruction[0] = g_stub_write_original[0];
    write_instruction[1] = g_stub_write_original[1];
    FlushInstructionCache(GetCurrentProcess(), write_instruction, sizeof(g_stub_write_original));
    DWORD ignored = 0;
    VirtualProtect(write_instruction, sizeof(g_stub_write_original), old_protect, &ignored);
    log_line("fps_stub_restored");
}

void write_game_framerate(std::uint32_t target)
{
    const std::uintptr_t game_variable = g_fps_game_variable.load(std::memory_order_acquire);
    if (game_variable == 0 || target < kFpsMinTarget || target > kFpsMaxTarget)
        return;
    const std::int32_t value = static_cast<std::int32_t>(target);
    (void)write_value(reinterpret_cast<void *>(game_variable), value);
}

void sync_fps_config_to_target(std::uint32_t target)
{
    std::uint32_t config_target = 0;
    if (read_fps_target(config_target) && config_target != target)
        (void)write_fps_target(target);
}

DWORD WINAPI fps_watcher_thread(void *)
{
    ULONGLONG last_sync = 0;
    ULONGLONG last_patch_attempt = 0;
    bool pending_logged = false;
    while (!g_shutdown_requested.load(std::memory_order_acquire))
    {
        const std::uint32_t target = g_fps_target.load(std::memory_order_acquire);
        if (target >= kFpsMinTarget && target <= kFpsMaxTarget)
        {
            if (!g_fps_stub_patched.load(std::memory_order_acquire))
            {
                const ULONGLONG now = GetTickCount64();
                if (now - last_patch_attempt >= 1000)
                {
                    last_patch_attempt = now;
                    if (!patch_stub_write_nop() && !pending_logged)
                    {
                        log_line("fps_stub_patch pending reason=not_loaded_or_mismatch");
                        pending_logged = true;
                    }
                    else if (g_fps_stub_patched.load(std::memory_order_acquire))
                    {
                        pending_logged = false;
                    }
                }
            }
            if (g_fps_stub_patched.load(std::memory_order_acquire))
                write_game_framerate(target);
            // 即使 stub 尚未打补丁（或版本不匹配导致补丁失败），也持续把目标写进
            // FpsUnlocker 的共享内存；stub 会把 10..1000 内的值写回游戏变量。
            (void)write_fps_ipc_quiet(target);
            const ULONGLONG now = GetTickCount64();
            if (now - last_sync >= 1000)
            {
                last_sync = now;
                sync_fps_config_to_target(target);
            }
        }
        Sleep(62);
    }
    return 0;
}

void start_fps_watcher(std::uint32_t target)
{
    g_fps_target.store(target, std::memory_order_release);
    if (!g_fps_watcher_started.exchange(true, std::memory_order_acq_rel))
    {
        const HANDLE thread = CreateThread(nullptr, 0, fps_watcher_thread, nullptr, 0, nullptr);
        if (thread != nullptr)
            g_fps_watcher_thread = thread;
        else
            log_line("fps_watcher_create_failed");
    }
    if (!g_fps_stub_patched.load(std::memory_order_acquire))
        (void)patch_stub_write_nop();
    write_game_framerate(target);
    sync_fps_config_to_target(target);
}

std::uint32_t effective_fps_target()
{
    std::uint32_t target = 0;
    if (read_fps_sidecar(target))
        return target;
    if (read_fps_target(target) && target >= kFpsMinTarget && target <= kFpsMaxTarget)
        return target;
    return 60;
}

void persist_fps_target(std::uint32_t target)
{
    target = target < kFpsMinTarget ? kFpsMinTarget
             : (target > kFpsMaxTarget ? kFpsMaxTarget : target);
    (void)write_fps_sidecar(target);
    (void)apply_fps_ipc(target);
    // fps_config 仍会被解帧器/安装器写回；这份写入只是保持当前会话内文件观感一致，
    // 真正的持久化来源是 sidecar 与桥对游戏帧率变量的直接写入。
    (void)write_fps_target(target);
    start_fps_watcher(target);
    log_msg("fps_target_persisted target=" + std::to_string(target));
}

std::string strip_cr(std::string line)
{
    if (!line.empty() && line.back() == '\r')
        line.pop_back();
    return line;
}

bool ini_find_section(const std::vector<std::string> &lines, std::string_view section,
                      std::size_t &begin, std::size_t &end)
{
    const std::string wanted = "[" + std::string(section) + "]";
    for (std::size_t i = 0; i < lines.size(); ++i)
    {
        if (trim_ascii(lines[i]) == wanted)
        {
            begin = i + 1;
            end = lines.size();
            for (std::size_t j = begin; j < lines.size(); ++j)
            {
                const std::string line = trim_ascii(lines[j]);
                if (!line.empty() && line.front() == '[')
                {
                    end = j;
                    break;
                }
            }
            return true;
        }
    }
    return false;
}

bool ini_get_value(const std::string &text, std::string_view section, std::string_view key,
                   std::string &out)
{
    std::vector<std::string> lines;
    {
        std::size_t start = 0;
        while (start <= text.size())
        {
            const std::size_t next = text.find('\n', start);
            if (next == std::string::npos)
            {
                lines.push_back(strip_cr(text.substr(start)));
                break;
            }
            lines.push_back(strip_cr(text.substr(start, next - start)));
            start = next + 1;
            if (start == text.size())
            {
                lines.push_back(std::string());
                break;
            }
        }
    }
    std::size_t begin = 0;
    std::size_t end = 0;
    if (!ini_find_section(lines, section, begin, end))
        return false;
    for (std::size_t i = begin; i < end; ++i)
    {
        const std::string line = trim_ascii(lines[i]);
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        if (trim_ascii(line.substr(0, eq)) == key)
        {
            out = trim_ascii(line.substr(eq + 1));
            return true;
        }
    }
    return false;
}

bool ini_set_values(std::string &text, std::string_view section,
                    const std::vector<std::pair<std::string, std::string>> &edits)
{
    const std::string newline = text.find("\r\n") != std::string::npos ? "\r\n" : "\n";
    std::vector<std::string> lines;
    {
        std::size_t start = 0;
        while (start < text.size())
        {
            const std::size_t next = text.find('\n', start);
            if (next == std::string::npos)
            {
                lines.push_back(strip_cr(text.substr(start)));
                break;
            }
            lines.push_back(strip_cr(text.substr(start, next - start)));
            start = next + 1;
        }
        if (lines.empty())
            lines.push_back(std::string());
    }
    const std::string wanted = "[" + std::string(section) + "]";
    std::size_t section_begin = 0;
    std::size_t section_end = 0;
    bool found = ini_find_section(lines, section, section_begin, section_end);
    if (!found)
    {
        if (!lines.empty() && !lines.back().empty())
            lines.push_back(std::string());
        lines.push_back(wanted);
        section_begin = lines.size();
        section_end = lines.size();
        found = true;
    }
    for (const auto &edit : edits)
    {
        bool replaced = false;
        for (std::size_t i = section_begin; i < section_end; ++i)
        {
            const std::string line = trim_ascii(lines[i]);
            const std::size_t eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            if (trim_ascii(line.substr(0, eq)) == edit.first)
            {
                lines[i] = edit.first + "=" + edit.second;
                replaced = true;
                break;
            }
        }
        if (!replaced)
        {
            // 插到该段最后一行非空键值之后，保留段尾空行与注释。
            std::size_t insert_at = section_end;
            while (insert_at > section_begin && trim_ascii(lines[insert_at - 1]).empty())
                --insert_at;
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insert_at),
                         edit.first + "=" + edit.second);
            ++section_end;
        }
    }
    std::string rebuilt;
    for (std::size_t i = 0; i < lines.size(); ++i)
    {
        rebuilt += lines[i];
        if (i + 1 < lines.size())
            rebuilt += newline;
    }
    if (!rebuilt.empty())
        rebuilt += newline;
    text = std::move(rebuilt);
    return true;
}

bool read_aa_mode_from_ini(int &mode)
{
    mode = -1;
    const auto path = optiscaler_ini_path();
    if (path.empty())
        return false;
    std::string text;
    if (!read_file_bytes(path, text))
        return false;
    std::string dx11;
    std::string dx12;
    std::string int8;
    (void)ini_get_value(text, "Upscalers", "Dx11Upscaler", dx11);
    (void)ini_get_value(text, "Upscalers", "Dx12Upscaler", dx12);
    (void)ini_get_value(text, "FSR", "Fsr4ForceEnableInt8", int8);
    const std::string low11 = to_lower_ascii(trim_ascii(dx11));
    const std::string low12 = to_lower_ascii(trim_ascii(dx12));
    if (low11.find("dlss") != std::string::npos || low12.find("dlss") != std::string::npos)
    {
        mode = static_cast<int>(AaMode::Dlss);
        return true;
    }
    if (low11.find("xess") != std::string::npos || low12.find("xess") != std::string::npos)
    {
        mode = static_cast<int>(AaMode::Xess);
        return true;
    }
    if (low11.find("fsr31") != std::string::npos || low12.find("fsr31") != std::string::npos)
    {
        mode = trim_ascii(int8) == "1" ? static_cast<int>(AaMode::Fsr4Int8)
                                       : static_cast<int>(AaMode::Fsr4);
        return true;
    }
    return true; // 文件可读但未命中超分配置 = SMAA/auto（有效）
}

// 桥菜单当前 AA 选择：优先读自有状态（OptiScaler 关闭时仍可用），缺失时回退 OptiScaler.ini。
int read_aa_mode()
{
    int mode = -1;
    if (read_aa_sidecar(mode))
        return mode;
    if (read_aa_mode_from_ini(mode))
        return mode;
    return -1;
}

bool write_aa_mode(int mode, bool clear)
{
    const auto path = optiscaler_ini_path();
    if (path.empty())
    {
        log_line("optiscaler_ini_missing; AA backend not written");
        return false;
    }
    std::string text;
    if (!read_file_bytes(path, text))
    {
        log_line("optiscaler_ini_read_failed");
        return false;
    }
    std::string dx11 = "auto";
    std::string dx12 = "auto";
    std::string fsr_update = "auto";
    std::string fsr_int8 = "auto";
    if (!clear)
    {
        switch (static_cast<AaMode>(mode))
        {
        case AaMode::Dlss:
            dx11 = "dlss";
            dx12 = "dlss";
            break;
        case AaMode::Fsr4:
            dx11 = "fsr31_12";
            dx12 = "fsr31";
            fsr_update = "true";
            fsr_int8 = "0";
            break;
        case AaMode::Fsr4Int8:
            dx11 = "fsr31_12";
            dx12 = "fsr31";
            fsr_update = "true";
            fsr_int8 = "1";
            break;
        case AaMode::Xess:
            dx11 = "xess_12";
            dx12 = "xess";
            break;
        default:
            clear = true;
            break;
        }
    }
    (void)ini_set_values(text, "Upscalers", {{"Dx11Upscaler", dx11}, {"Dx12Upscaler", dx12}});
    (void)ini_set_values(text, "FSR",
                         {{"Fsr4Update", fsr_update}, {"Fsr4ForceEnableInt8", fsr_int8}});
    if (!write_file_atomic(path, text))
    {
        log_line("optiscaler_ini_write_failed");
        return false;
    }
    log_msg("aa_backend_applied mode=" + std::to_string(mode));
    return true;
}

// 仅在 OptiScaler 实际可用时写 OptiScaler.ini；否则只持久化桥自有状态，避免把
// 「没开 OptiScaler」误写成写配置失败。FFX/NGX 桥后端不依赖 OptiScaler.ini。
void persist_aa_mode(int mode, const char *source)
{
    (void)write_aa_sidecar(mode);
    if (g_aa_opti_present.load(std::memory_order_acquire))
    {
        if (mode == -1)
            (void)write_aa_mode(-1, true);
        else
            (void)write_aa_mode(mode, false);
    }
    else
    {
        log_msg(std::string("aa_opti_inactive mode=") + std::to_string(mode) +
                " source=" + source);
    }
}

// ---- 标签列表扩展 -----------------------------------------------------------

struct TempListGuard
{
    void *list = nullptr;
    void *array = nullptr;
    std::int32_t old_size = 0;
    std::int32_t old_version = 0;
    std::vector<void *> saved_items;
    std::uint32_t count = 0;

    ~TempListGuard()
    {
        restore();
    }

    bool prepare(void *list_object, std::uint32_t new_size)
    {
        std::uint32_t current_size = 0;
        void *items = nullptr;
        std::uint32_t capacity = 0;
        if (!read_list_shape(list_object, current_size, items, capacity) || capacity < new_size)
            return false;
        if (!read_value(reinterpret_cast<const void *>(reinterpret_cast<std::uintptr_t>(list_object) +
                                                       kListSize),
                        old_size) ||
            !read_value(reinterpret_cast<const void *>(reinterpret_cast<std::uintptr_t>(list_object) +
                                                       kListVersion),
                        old_version))
            return false;
        list = list_object;
        array = items;
        count = new_size;
        saved_items.resize(new_size);
        if (!read_bytes(reinterpret_cast<const void *>(reinterpret_cast<std::uintptr_t>(array) +
                                                       kArrayItems),
                        saved_items.data(), new_size * sizeof(void *)))
            return false;
        return true;
    }

    bool write_entries(const std::vector<void *> &items, std::uint32_t size)
    {
        if (list == nullptr || size > count)
            return false;
        if (size != 0 &&
            !write_bytes(reinterpret_cast<void *>(reinterpret_cast<std::uintptr_t>(array) + kArrayItems),
                         items.data(), size * sizeof(void *)))
            return false;
        const std::int32_t new_size = static_cast<std::int32_t>(size);
        const std::int32_t new_version = old_version + 1;
        return write_value(reinterpret_cast<void *>(reinterpret_cast<std::uintptr_t>(list) + kListSize),
                           new_size) &&
               write_value(reinterpret_cast<void *>(reinterpret_cast<std::uintptr_t>(list) + kListVersion),
                           new_version);
    }

    void restore()
    {
        if (list == nullptr)
            return;
        if (!saved_items.empty())
            (void)write_bytes(
                reinterpret_cast<void *>(reinterpret_cast<std::uintptr_t>(array) + kArrayItems),
                saved_items.data(), saved_items.size() * sizeof(void *));
        (void)write_value(reinterpret_cast<void *>(reinterpret_cast<std::uintptr_t>(list) + kListSize),
                          old_size);
        (void)write_value(reinterpret_cast<void *>(reinterpret_cast<std::uintptr_t>(list) + kListVersion),
                          old_version);
        list = nullptr;
    }
};

void set_selected_dropdown(void *dropdown, int index)
{
    if (dropdown == nullptr || index < 0 || g_set_dropdown_value == nullptr ||
        g_refresh_dropdown == nullptr)
        return;
    g_applying.store(true, std::memory_order_release);
    g_set_dropdown_value(dropdown, index, nullptr);
    g_refresh_dropdown(dropdown, nullptr);
    g_applying.store(false, std::memory_order_release);
}

// 渲染精度行使用游戏原生下标体系：切换 AA 后要同步它的选中项，并让游戏自己的
// value_changed 正常执行（这样游戏内部设置与 UI 状态一致，RenderScaleMenu 的
// get_text 钩子也会记录新选中项）。因此这里不置 g_applying。
void select_render_scale_dropdown_native(void *dropdown, int index)
{
    if (dropdown == nullptr || index < 0 || g_set_dropdown_value == nullptr ||
        g_refresh_dropdown == nullptr)
        return;
    g_set_dropdown_value(dropdown, index, nullptr);
    g_refresh_dropdown(dropdown, nullptr);
}

bool set_dropdown_option_label(void *dropdown, int index, const std::wstring &label)
{
    if (dropdown == nullptr || index < 0 || g_get_dropdown_options == nullptr)
        return false;
    void *options = g_get_dropdown_options(dropdown, nullptr);
    if (options == nullptr)
        return false;
    std::vector<void *> items;
    if (!read_list_items(options, items) || static_cast<std::size_t>(index) >= items.size())
        return false;
    void *string = allocate_managed_string(label);
    if (string == nullptr)
        return false;
    // Dropdown.OptionData.text 在 +0x10；改写后刷新 caption 即可，不触发 onValueChanged。
    return write_value(reinterpret_cast<void *>(reinterpret_cast<std::uintptr_t>(items[static_cast<std::size_t>(index)]) + 0x10), string);
}

template <typename T>
void assign_state(KindState &target, T &&state)
{
    std::lock_guard lock(g_state_mutex);
    target = std::forward<T>(state);
}

bool is_fixed_fps_target(std::uint32_t target)
{
    for (const std::uint32_t fixed : kFpsFixedTargets)
    {
        if (target == fixed)
            return true;
    }
    return target == kFpsUnlimitedTarget;
}

std::wstring fps_custom_label(std::uint32_t target)
{
    if (!is_fixed_fps_target(target))
        return L"自定义 (" + std::to_wstring(target) + L")";
    return L"自定义";
}

int fps_target_index(std::uint32_t target)
{
    for (int i = 0; i < static_cast<int>(std::size(kFpsFixedTargets)); ++i)
    {
        if (target == kFpsFixedTargets[i])
            return i;
    }
    if (target == kFpsUnlimitedTarget)
        return 5;
    return 6;
}

// ---- 自定义帧率：在菜单内直接键入数字 --------------------------------------
// 游戏在独占全屏下无法可靠显示顶层 Win32 对话框；改为在游戏 UI 线程装
// WH_KEYBOARD_LL（低层键盘钩子），选中“自定义”后把数字直接显示在该行的选项文本里，
// Enter 应用、Esc 取消。钩子按前台窗口过滤，只在游戏窗口位于前台时消费按键。
std::atomic_bool g_custom_fps_capture {false};
std::wstring g_custom_fps_buffer;
HHOOK g_custom_fps_hook = nullptr;
UINT_PTR g_custom_fps_timer = 0;
std::atomic_bool g_custom_fps_key_logged {false};
DWORD g_custom_fps_thread = 0;
ULONGLONG g_custom_fps_deadline = 0;
HWND g_custom_fps_window = nullptr;

void stop_custom_fps_capture(bool restore);

void update_custom_fps_caption()
{
    KindState state;
    {
        std::lock_guard lock(g_state_mutex);
        state = g_fps_state;
    }
    if (state.dropdown == nullptr)
        return;
    std::wstring label = L"自定义: ";
    label += g_custom_fps_buffer.empty() ? L"_" : g_custom_fps_buffer;
    (void)set_dropdown_option_label(state.dropdown, 6, label);
    if (g_refresh_dropdown != nullptr)
    {
        g_applying.store(true, std::memory_order_release);
        g_refresh_dropdown(state.dropdown, nullptr);
        g_applying.store(false, std::memory_order_release);
    }
}

void stop_custom_fps_capture(bool restore)
{
    if (!g_custom_fps_capture.exchange(false, std::memory_order_acq_rel))
        return;
    if (g_custom_fps_hook != nullptr)
    {
        UnhookWindowsHookEx(g_custom_fps_hook);
        g_custom_fps_hook = nullptr;
    }
    if (g_custom_fps_timer != 0)
    {
        KillTimer(nullptr, g_custom_fps_timer);
        g_custom_fps_timer = 0;
    }
    g_custom_fps_buffer.clear();
    if (!restore)
        return;
    KindState state;
    {
        std::lock_guard lock(g_state_mutex);
        state = g_fps_state;
    }
    if (state.dropdown != nullptr)
    {
        (void)set_dropdown_option_label(state.dropdown, 6, fps_custom_label(state.current_fps));
        set_selected_dropdown(state.dropdown, fps_target_index(state.current_fps));
    }
    log_line("fps_custom_capture_cancelled");
}

void finish_custom_fps(std::uint32_t value)
{
    stop_custom_fps_capture(false);
    persist_fps_target(value);
    KindState state;
    {
        std::lock_guard lock(g_state_mutex);
        g_fps_state.current_fps = value;
        state = g_fps_state;
    }
    if (state.dropdown != nullptr)
    {
        (void)set_dropdown_option_label(state.dropdown, 6, fps_custom_label(value));
        set_selected_dropdown(state.dropdown, fps_target_index(value));
    }
    log_msg("fps_pick handler=a custom=" + std::to_string(value) +
            " index=" + std::to_string(fps_target_index(value)));
}

void append_clipboard_digits()
{
    if (OpenClipboard(g_custom_fps_window) == 0)
        return;
    const HANDLE data = GetClipboardData(CF_UNICODETEXT);
    if (data != nullptr)
    {
        const auto *text = static_cast<const wchar_t *>(GlobalLock(data));
        if (text != nullptr)
        {
            for (const wchar_t *cursor = text; *cursor != L'\0' && g_custom_fps_buffer.size() < 6;
                 ++cursor)
            {
                if (*cursor >= L'0' && *cursor <= L'9')
                    g_custom_fps_buffer.push_back(*cursor);
                else if (*cursor == L' ' || *cursor == L'\t' || *cursor == L'\r' ||
                         *cursor == L'\n')
                    continue;
                else
                    break;
            }
            GlobalUnlock(data);
        }
    }
    CloseClipboard();
}

void apply_custom_fps_buffer()
{
    if (g_custom_fps_buffer.empty())
        return;
    wchar_t *end = nullptr;
    const unsigned long value = std::wcstoul(g_custom_fps_buffer.c_str(), &end, 10);
    if (end == nullptr || *end != L'\0' || value < kFpsMinTarget || value > kFpsMaxTarget)
    {
        KindState state;
        {
            std::lock_guard lock(g_state_mutex);
            state = g_fps_state;
        }
        if (state.dropdown != nullptr)
        {
            (void)set_dropdown_option_label(state.dropdown, 6, L"自定义: 10-100000");
            if (g_refresh_dropdown != nullptr)
            {
                g_applying.store(true, std::memory_order_release);
                g_refresh_dropdown(state.dropdown, nullptr);
                g_applying.store(false, std::memory_order_release);
            }
        }
        return;
    }
    finish_custom_fps(static_cast<std::uint32_t>(value));
}

LRESULT CALLBACK custom_fps_keyboard_proc(int code, WPARAM wparam, LPARAM lparam)
{
    if (code != HC_ACTION || !g_custom_fps_capture.load(std::memory_order_acquire))
        return CallNextHookEx(nullptr, code, wparam, lparam);
    if (g_custom_fps_window != nullptr && GetForegroundWindow() != g_custom_fps_window)
    {
        log_line("fps_custom_capture_focus_lost");
        stop_custom_fps_capture(true);
        return CallNextHookEx(nullptr, code, wparam, lparam);
    }
    const auto *key = reinterpret_cast<const KBDLLHOOKSTRUCT *>(lparam);
    if (key == nullptr)
        return CallNextHookEx(nullptr, code, wparam, lparam);
    // 低层键盘钩子的 wParam 是 WM_KEYDOWN/WM_KEYUP 等消息号，真正的虚拟键在
    // KBDLLHOOKSTRUCT::vkCode。之前误把 wParam 当 VK 使用，导致所有按键都被吞掉。
    const bool key_down = wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN;
    const bool key_up = wparam == WM_KEYUP || wparam == WM_SYSKEYUP;
    if (!key_down && !key_up)
        return CallNextHookEx(nullptr, code, wparam, lparam);
    const DWORD vk = key->vkCode;
    const bool handled_key =
        vk == VK_ESCAPE || vk == VK_RETURN || vk == VK_BACK || vk == 'V' ||
        (vk >= '0' && vk <= '9') || (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9);
    if (key_up)
        return handled_key ? 1 : CallNextHookEx(nullptr, code, wparam, lparam);
    if (vk == VK_PACKET)
    {
        // 输入法/软件键盘/远程输入会以 VK_PACKET 投递 Unicode 字符，字符在 scanCode 低 16 位。
        const wchar_t ch = static_cast<wchar_t>(key->scanCode & 0xFFFF);
        if (ch >= L'0' && ch <= L'9')
        {
            if (g_custom_fps_buffer.size() < 6)
            {
                g_custom_fps_buffer.push_back(ch);
                update_custom_fps_caption();
            }
            return 1;
        }
        if (ch == L'\b')
        {
            if (!g_custom_fps_buffer.empty())
                g_custom_fps_buffer.pop_back();
            update_custom_fps_caption();
            return 1;
        }
        if (ch == L'\r' || ch == L'\n')
        {
            apply_custom_fps_buffer();
            return 1;
        }
        if (ch == 27)
        {
            log_line("fps_custom_cancel_escape");
            stop_custom_fps_capture(true);
            return 1;
        }
        return 1;
    }
    if (!g_custom_fps_key_logged.exchange(true, std::memory_order_acq_rel))
        log_msg("fps_custom_key vk=" + std::to_string(static_cast<unsigned long long>(vk)));
    if (vk == VK_ESCAPE)
    {
        log_line("fps_custom_cancel_escape");
        stop_custom_fps_capture(true);
        return 1;
    }
    if (vk == VK_RETURN)
    {
        apply_custom_fps_buffer();
        return 1;
    }
    if (vk == VK_BACK)
    {
        if (!g_custom_fps_buffer.empty())
            g_custom_fps_buffer.pop_back();
        update_custom_fps_caption();
        return 1;
    }
    wchar_t digit = 0;
    if (vk >= '0' && vk <= '9')
        digit = static_cast<wchar_t>(vk);
    else if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9)
        digit = static_cast<wchar_t>(L'0' + (vk - VK_NUMPAD0));
    if (digit != 0)
    {
        if (g_custom_fps_buffer.size() < 6)
        {
            g_custom_fps_buffer.push_back(digit);
            update_custom_fps_caption();
        }
        return 1;
    }
    if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 && vk == 'V')
    {
        append_clipboard_digits();
        update_custom_fps_caption();
        return 1;
    }
    // 让 Alt/Tab/Win 等系统组合键通过；焦点丢失由 250ms 定时器取消捕获。
    if (vk == VK_MENU || vk == VK_TAB || vk == VK_LWIN || vk == VK_RWIN ||
        vk == VK_CONTROL || vk == VK_SHIFT)
        return CallNextHookEx(nullptr, code, wparam, lparam);
    return 1;
}

VOID CALLBACK custom_fps_timer_proc(HWND, UINT, UINT_PTR id, DWORD)
{
    if (id != g_custom_fps_timer || !g_custom_fps_capture.load(std::memory_order_acquire))
        return;
    const bool timeout = GetTickCount64() > g_custom_fps_deadline;
    const bool focus_lost = g_custom_fps_window != nullptr &&
                            GetForegroundWindow() != g_custom_fps_window;
    if (timeout || focus_lost)
    {
        log_line(timeout ? "fps_custom_capture_timeout" : "fps_custom_capture_focus_lost");
        stop_custom_fps_capture(true);
    }
}

bool start_custom_fps_capture()
{
    if (g_custom_fps_capture.load(std::memory_order_acquire))
        return true;
    KindState state;
    {
        std::lock_guard lock(g_state_mutex);
        state = g_fps_state;
    }
    if (state.dropdown == nullptr)
        return false;
    g_custom_fps_buffer.clear();
    g_custom_fps_window = FindWindowW(L"UnityWndClass", nullptr);
    if (g_custom_fps_window == nullptr)
        g_custom_fps_window = GetForegroundWindow();
    g_custom_fps_deadline = GetTickCount64() + 15000;
    g_custom_fps_thread = GetCurrentThreadId();
    g_custom_fps_capture.store(true, std::memory_order_release);
    g_custom_fps_key_logged.store(false, std::memory_order_release);
    g_custom_fps_hook = SetWindowsHookExW(WH_KEYBOARD_LL, &custom_fps_keyboard_proc,
                                          g_bridge_module, 0);
    if (g_custom_fps_hook == nullptr)
    {
        g_custom_fps_capture.store(false, std::memory_order_release);
        log_msg("fps_custom_hook_failed err=" + std::to_string(GetLastError()));
        return false;
    }
    g_custom_fps_timer = SetTimer(nullptr, 0, 250, &custom_fps_timer_proc);
    set_selected_dropdown(state.dropdown, 6);
    update_custom_fps_caption();
    log_line("fps_custom_capture_start");
    return true;
}

KindState build_fps_state(std::uint32_t target)
{
    KindState state;
    state.active = true;
    state.current_fps = target;
    for (const std::uint32_t fixed : kFpsFixedTargets)
        state.visible_labels.push_back(std::to_wstring(fixed));
    state.visible_labels.push_back(kFpsUnlimitedLabel);
    state.visible_labels.push_back(fps_custom_label(target));
    // 前五项和第六项是固定目标；第七项由自定义输入框写入。
    for (const std::uint32_t fixed : kFpsFixedTargets)
        state.fps_targets.push_back(fixed);
    state.fps_targets.push_back(kFpsUnlimitedTarget);
    state.fps_targets.push_back(0);
    return state;
}

KindState build_aa_state_for_mask(std::uint32_t mask)
{
    KindState state;
    state.active = true;
    const auto add = [&state](const wchar_t *label, int mode)
    {
        // 需重启标记：OptiScaler 只加载启动配置；非启动模式（且依赖 OptiScaler）在
        // 当前会话不会真正换超分器。启动归一化成功时 loaded 与保存项一致，不出现标记。
        std::wstring text(label);
        if (aa_optiscaler_restart_required(mode))
            text += L"（需重启）";
        state.visible_labels.push_back(std::move(text));
        state.aa_modes.push_back(mode);
    };
    add(L"SMAA", -1);
    if ((mask & 2u) != 0)
        add(L"DLSS", static_cast<int>(AaMode::Dlss));
    if ((mask & 4u) != 0)
        add(paimon_aa_fsr_label(), static_cast<int>(AaMode::Fsr4));   // FSR 4 / FSR 3 / FSR 2 / FSR
    if ((mask & 8u) != 0)
        add(L"FSR 4 INT8", static_cast<int>(AaMode::Fsr4Int8));
    if ((mask & 16u) != 0)
        add(L"XeSS", static_cast<int>(AaMode::Xess));
    return state;
}

KindState build_aa_state()
{
    // 2026-12-22（派蒙 AA 能力过滤）：按当前桥后端/GPU 的检测结果生成可见列表，
    // 不可用的超分技术不进入下拉。SMAA / DLSS / 原生 FSR（桥 FFX，标签随实际版本 FSR 4/3/2）
    // 由桥后端直接实现，OptiScaler 不在时仍保留；FSR 4 INT8 / XeSS 仅在 OptiScaler 实际运行时显示。
    const bool opti_active = optiscaler_active();
    g_aa_opti_present.store(opti_active, std::memory_order_release);
    if (opti_active &&
        g_opti_loaded_aa_mode.load(std::memory_order_acquire) == -2)
    {
        // 启动期未能确认 OptiScaler 会加载（如无 fps_config）时的补记：首次打开菜单用
        // 它当前 ini 作为启动加载模式，之后不随运行期写入变化。
        int ini_mode = -1;
        if (read_aa_mode_from_ini(ini_mode))
            g_opti_loaded_aa_mode.store(ini_mode, std::memory_order_release);
    }
    std::uint32_t mask = paimon_aa_capability_mask();
    if (!opti_active)
        mask &= ~(8u | 16u);
    KindState state = build_aa_state_for_mask(mask);
    log_msg("aa_visible mask=" + std::to_string(mask) +
            " opti=" + (opti_active ? "1" : "0") +
            " count=" + std::to_string(state.visible_labels.size()));
    return state;
}

void apply_initial_fps_selection(const KindState &state)
{
    if (state.dropdown == nullptr || state.visible_labels.empty())
        return;
    set_selected_dropdown(state.dropdown, fps_target_index(state.current_fps));
}

bool aa_mode_visible(const KindState &state, int mode)
{
    for (const int visible_mode : state.aa_modes)
    {
        if (visible_mode == mode)
            return true;
    }
    return false;
}

int choose_available_aa_mode(int saved_mode, const KindState &state)
{
    if (aa_mode_visible(state, saved_mode))
        return saved_mode;
    // 保存的选项在当前 GPU/后端不可用时，优先选最接近的可用技术：
    //   原生 FSR 4 → FSR 4 INT8 → DLSS → XeSS → SMAA；
    //   FSR 4 INT8 → 原生 FSR 4 → DLSS → XeSS → SMAA；
    //   其他（DLSS/XeSS 等）→ 原生 FSR 4 → FSR 4 INT8 → DLSS → XeSS → SMAA。
    int preference[4] = {1, 2, 0, 3};
    if (saved_mode == static_cast<int>(AaMode::Fsr4))
    {
        preference[0] = 2;
        preference[1] = 0;
        preference[2] = 1;
        preference[3] = 3;
    }
    else if (saved_mode == static_cast<int>(AaMode::Fsr4Int8))
    {
        preference[0] = 1;
        preference[1] = 0;
        preference[2] = 2;
        preference[3] = 3;
    }
    else if (saved_mode == static_cast<int>(AaMode::Xess))
    {
        preference[0] = 1;
        preference[1] = 0;
        preference[2] = 2;
        preference[3] = 3;
    }
    for (const int mode : preference)
    {
        if (aa_mode_visible(state, mode))
            return mode;
    }
    return -1; // SMAA 始终在可见列表中
}

// 保存的 AA 在当前后端不可用（如 N 卡上保存了原生 FSR 4）时，改写 OptiScaler 配置并
// 切换桥后端到对应的可用技术，返回最终生效的模式。
int resolve_available_aa_mode(KindState &state)
{
    const int saved_mode = read_aa_mode();
    if (aa_mode_visible(state, saved_mode))
        return saved_mode;
    const int fallback = choose_available_aa_mode(saved_mode, state);
    persist_aa_mode(fallback, "aa_fallback");
    apply_aa_bridge_backend(fallback, "aa_fallback");
    log_msg("aa_saved_unavailable saved=" + std::to_string(saved_mode) +
            " fallback=" + std::to_string(fallback) +
            " visible=" + std::to_string(state.visible_labels.size()));
    if (aa_optiscaler_restart_required(fallback))
        log_msg("aa_optiscaler_restart_required source=aa_fallback loaded=" +
                std::to_string(g_opti_loaded_aa_mode.load(std::memory_order_acquire)) +
                " requested=" + std::to_string(fallback));
    return fallback;
}

void apply_initial_aa_selection(const KindState &state, int mode)
{
    if (state.dropdown == nullptr || state.visible_labels.empty())
        return;
    int index = 0;
    for (int i = 0; i < static_cast<int>(state.aa_modes.size()); ++i)
    {
        if (state.aa_modes[static_cast<std::size_t>(i)] == mode)
        {
            index = i;
            break;
        }
    }
    set_selected_dropdown(state.dropdown, index);
}

void __fastcall hooked_dropdown_bind(void *ctx, void *row, int kind, void *labels, void *method)
{
    const bool is_fps = kind == kKindFps && g_fps_enabled.load(std::memory_order_acquire);
    const bool is_aa = kind == kKindAntiAliasing && g_aa_enabled.load(std::memory_order_acquire);
    const bool is_render_scale = kind == kKindRenderScale;
    if (g_original_bind == nullptr || (!is_fps && !is_aa) || labels == nullptr)
    {
        if (g_original_bind != nullptr)
            g_original_bind(ctx, row, kind, labels, method);
        if (is_render_scale)
        {
            g_render_scale_dropdown = read_dropdown_from_row(row);
            log_msg("render_scale_dropdown=" +
                    std::to_string(g_render_scale_dropdown != nullptr ? 1 : 0));
        }
        return;
    }

    bool original_called = false;
    int resolved_aa_mode = -2;
    try
    {
        std::uint32_t native_size = 0;
        void *native_array = nullptr;
        std::uint32_t native_capacity = 0;
        if (!read_list_shape(labels, native_size, native_array, native_capacity) ||
            native_size == 0 || native_size > 32)
        {
            g_original_bind(ctx, row, kind, labels, method);
            return;
        }
        (void)native_capacity;
        std::vector<void *> native_items;
        if (!read_list_items(labels, native_items) || native_items.size() != native_size)
        {
            g_original_bind(ctx, row, kind, labels, method);
            return;
        }
        std::vector<std::wstring> native_labels;
        native_labels.reserve(native_size);
        for (void *item : native_items)
        {
            std::wstring label;
            if (!read_managed_string(item, label))
            {
                g_original_bind(ctx, row, kind, labels, method);
                return;
            }
            native_labels.push_back(std::move(label));
        }

        std::uint32_t target_fps = 0;
        KindState visible;
        if (is_fps)
        {
            target_fps = effective_fps_target();
            visible = build_fps_state(target_fps);
        }
        else
        {
            visible = build_aa_state();
        }

        void *temp_list = g_labels != nullptr ? g_labels(kKindRenderScale, nullptr) : nullptr;
        std::uint32_t temp_size = 0;
        void *temp_array = nullptr;
        std::uint32_t temp_capacity = 0;
        const std::uint32_t visible_count = static_cast<std::uint32_t>(visible.visible_labels.size());
        if (temp_list == nullptr || visible_count == 0 ||
            !read_list_shape(temp_list, temp_size, temp_array, temp_capacity) ||
            temp_capacity < visible_count)
        {
            log_msg(std::string("bind kind=") + std::to_string(kind) +
                    " visible_unavailable capacity=" + std::to_string(temp_capacity));
            g_original_bind(ctx, row, kind, labels, method);
            return;
        }

        std::vector<void *> visible_items;
        visible_items.reserve(visible_count);
        for (const auto &label : visible.visible_labels)
        {
            void *string = allocate_managed_string(label);
            if (string == nullptr)
            {
                log_line("bind label_alloc_failed");
                g_original_bind(ctx, row, kind, labels, method);
                return;
            }
            visible_items.push_back(string);
        }

        TempListGuard temp_guard;
        void *bind_labels = labels;
        if (temp_guard.prepare(temp_list, visible_count) &&
            temp_guard.write_entries(visible_items, visible_count))
            bind_labels = temp_list;
        else
        {
            temp_guard.restore();
            log_line("bind temp_list_prepare_failed");
            g_original_bind(ctx, row, kind, labels, method);
            return;
        }

        g_in_bind.store(true, std::memory_order_release);
        original_called = true;
        g_original_bind(ctx, row, kind, bind_labels, method);
        g_in_bind.store(false, std::memory_order_release);
        temp_guard.restore();
        log_line("bind_original_done");

        visible.native_count = static_cast<int>(native_size);
        visible.row = row;
        visible.dropdown = read_dropdown_from_row(row);
        visible.native_labels = native_labels;
        if (is_aa)
        {
            for (std::size_t i = 0; i < native_labels.size(); ++i)
            {
                if (native_labels[i] == L"SMAA")
                    visible.native_smaa_index = static_cast<int>(i);
                else if (native_labels[i] == L"FSR 2")
                    visible.native_fsr2_index = static_cast<int>(i);
            }
        }
        if (visible.dropdown != nullptr)
        {
            std::int32_t selected = -1;
            if (read_value(reinterpret_cast<const void *>(reinterpret_cast<std::uintptr_t>(visible.dropdown) + 0x100),
                           selected))
                visible.native_selected_index = selected;
        }
        log_msg("bind_dropdown=" + std::to_string(visible.dropdown != nullptr ? 1 : 0) +
                " native_selected=" + std::to_string(visible.native_selected_index));

        if (is_fps)
            assign_state(g_fps_state, visible);
        else
            assign_state(g_aa_state, visible);
        log_line("bind_state_assigned");

        try
        {
            if (is_fps)
            {
                apply_initial_fps_selection(visible);
            }
            else
            {
                resolved_aa_mode = resolve_available_aa_mode(visible);
                apply_initial_aa_selection(visible, resolved_aa_mode);
            }
            log_line("bind_initial_done");
        }
        catch (...)
        {
            log_line("bind_initial_exception");
        }

        if (!is_fps)
        {
            const int current_mode = resolved_aa_mode != -2 ? resolved_aa_mode : read_aa_mode();
            set_render_scale_backend(render_scale_backend_from_aa_mode(current_mode));
            apply_aa_bridge_backend(current_mode, "aa_bind");
        }

        log_msg(std::string("bind kind=") + std::to_string(kind) +
                " native=" + std::to_string(native_size) +
                " visible=" + std::to_string(visible_count) +
                " capacity=" + std::to_string(temp_capacity) +
                " dropdown=" + (visible.dropdown != nullptr ? "1" : "0") +
                " smaa=" + std::to_string(visible.native_smaa_index) +
                " fsr2=" + std::to_string(visible.native_fsr2_index));
    }
    catch (...)
    {
        g_in_bind.store(false, std::memory_order_release);
        if (!original_called && g_original_bind != nullptr)
            g_original_bind(ctx, row, kind, labels, method);
        log_line("bind_hook_exception");
    }
}

void handle_value_changed(void *ctx, int index, int kind, void *method, ValueChangedFn original,
                          const char *handler)
{
    if (g_in_bind.load(std::memory_order_acquire))
    {
        if (original != nullptr)
            original(ctx, index, kind, method);
        return;
    }
    if (g_applying.load(std::memory_order_acquire))
        return;

    if (kind == kKindFps && g_fps_enabled.load(std::memory_order_acquire))
    {
        KindState state;
        {
            std::lock_guard lock(g_state_mutex);
            state = g_fps_state;
        }
        if (state.active && index >= 0 && index < static_cast<int>(state.visible_labels.size()))
        {
            if (index == 6)
            {
                if (!start_custom_fps_capture())
                {
                    set_selected_dropdown(state.dropdown, fps_target_index(state.current_fps));
                    log_line("fps_custom_capture_failed");
                }
                return;
            }
            const std::uint32_t target = state.fps_targets[static_cast<std::size_t>(index)];
            persist_fps_target(target);
            {
                std::lock_guard lock(g_state_mutex);
                g_fps_state.current_fps = target;
            }
            (void)set_dropdown_option_label(state.dropdown, 6, L"自定义");
            set_selected_dropdown(state.dropdown, index);
            log_msg(std::string("fps_pick handler=") + handler + " index=" + std::to_string(index) +
                    " target=" + std::to_string(target));
            return;
        }
    }
    else if (kind == kKindAntiAliasing && g_aa_enabled.load(std::memory_order_acquire))
    {
        KindState state;
        {
            std::lock_guard lock(g_state_mutex);
            state = g_aa_state;
        }
        if (state.active && index >= 0 && index < static_cast<int>(state.visible_labels.size()))
        {
            const int mode = state.aa_modes[static_cast<std::size_t>(index)];
            const int native_index = mode == -1 ? state.native_smaa_index : state.native_fsr2_index;
            if (state.dropdown != nullptr && native_index >= 0 && original != nullptr)
            {
                // 先把游戏原生 AA 设为 SMAA 或 FSR 2；桥与 OptiScaler 再接管超分输出。
                g_applying.store(true, std::memory_order_release);
                original(ctx, native_index, kind, method);
                g_applying.store(false, std::memory_order_release);
            }
            else
            {
                log_msg(std::string("aa_pick handler=") + handler +
                        " missing_native_index mode=" + std::to_string(mode));
            }
            persist_aa_mode(mode, "aa_pick");
            apply_aa_bridge_backend(mode, "aa_pick");
            if (aa_optiscaler_restart_required(mode))
                log_msg("aa_optiscaler_restart_required source=aa_pick loaded=" +
                        std::to_string(g_opti_loaded_aa_mode.load(std::memory_order_acquire)) +
                        " requested=" + std::to_string(mode));
            // 2026-12-22（问题1）：SMAA 是纯后处理抗锯齿、不涉及超分；选 SMAA 时不动渲染精度行，
            // 渲染精度保持游戏原生语义，桥不再联动标签/档位/标题。DLSS / FSR4 / FSR4 INT8 / XeSS 才联动。
            if (mode != -1)
            {
                const RenderScaleBackend new_backend = render_scale_backend_from_aa_mode(mode);
                const int target_scale_index = switch_render_scale_backend(new_backend);
                if (g_render_scale_dropdown != nullptr)
                {
                    int scale_index = target_scale_index;
                    if (scale_index < 0)
                    {
                        std::int32_t current = -1;
                        if (read_value(reinterpret_cast<const void *>(
                                           reinterpret_cast<std::uintptr_t>(g_render_scale_dropdown) + 0x100),
                                       current) &&
                            current >= 0)
                            scale_index = current;
                    }
                    if (scale_index >= 0)
                    {
                        // 即使下标不变（如 DLAA → FSR Native AA，均为 1.0）也重新 SetValue；
                        // 游戏同值时不会重跑 value_changed，因此再直接刷新 captionText。
                        select_render_scale_dropdown_native(g_render_scale_dropdown, scale_index);
                        const std::wstring before = read_render_scale_caption_text();
                        const std::wstring label = render_scale_label_for_index(scale_index);
                        const bool caption_set = set_render_scale_caption_text(label);
                        const std::wstring after = read_render_scale_caption_text();
                        log_msg("aa_auto_render_scale index=" + std::to_string(scale_index) +
                                " changed=" + (target_scale_index >= 0 ? "1" : "0") +
                                " caption=" + (caption_set ? "1" : "0") +
                                " before=" + wide_to_utf8(before) +
                                " after=" + wide_to_utf8(after) +
                                " label=" + wide_to_utf8(label));
                    }
                    else if (g_refresh_dropdown != nullptr)
                    {
                        g_refresh_dropdown(g_render_scale_dropdown, nullptr);
                        log_line("aa_render_scale_caption_refresh");
                    }
                }
                else
                {
                    log_line("aa_auto_render_scale_ui_missing");
                }
            }
            else
            {
                log_msg("aa_render_scale_untouched source=aa_pick reason=smaa");
            }
            // original 可能把 dropDown 的显示值改回原生下标；恢复成本菜单的可见项。
            set_selected_dropdown(state.dropdown, index);
            log_msg(std::string("aa_pick handler=") + handler + " index=" + std::to_string(index) +
                    " mode=" + std::to_string(mode));
            return;
        }
    }
    if (original != nullptr)
        original(ctx, index, kind, method);
}

void __fastcall hooked_value_changed_a(void *ctx, int index, int kind, void *method)
{
    handle_value_changed(ctx, index, kind, method, g_original_value_changed_a, "a");
}

void __fastcall hooked_value_changed_b(void *ctx, int index, int kind, void *method)
{
    handle_value_changed(ctx, index, kind, method, g_original_value_changed_b, "b");
}

void install_worker()
{
    const auto game_module = GetModuleHandleW(nullptr);
    if (game_module == nullptr)
    {
        log_line("hook_unavailable reason=no_game_module");
        return;
    }
    const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(game_module);
    bool ready = false;
    for (int attempt = 0; attempt < 120; ++attempt)
    {
        if (g_shutdown_requested.load(std::memory_order_acquire))
            return;
        const bool ok = signature_matches(base + kRvaBind, kBindSig, sizeof(kBindSig)) &&
                        signature_matches(base + kRvaValueChangedA, kValueChangedSig,
                                           sizeof(kValueChangedSig)) &&
                        signature_matches(base + kRvaValueChangedB, kValueChangedSig,
                                           sizeof(kValueChangedSig)) &&
                        signature_matches(base + kRvaLabels, kLabelsSig, sizeof(kLabelsSig)) &&
                        signature_matches(base + kRvaStringAlloc, kStringAllocSig,
                                           sizeof(kStringAllocSig)) &&
                        signature_matches(base + kRvaSetDropdown, kSetDropdownSig,
                                           sizeof(kSetDropdownSig)) &&
                        signature_matches(base + kRvaRefreshDropdown, kRefreshDropdownSig,
                                           sizeof(kRefreshDropdownSig)) &&
                        signature_matches(base + kRvaGetDropdownValue, kGetDropdownValueSig,
                                           sizeof(kGetDropdownValueSig)) &&
                        signature_matches(base + kRvaGetDropdownOptions, kGetDropdownOptionsSig,
                                           sizeof(kGetDropdownOptionsSig));
        if (ok)
        {
            ready = true;
            break;
        }
        Sleep(500);
    }
    if (!ready)
    {
        log_line("hook_unavailable reason=game_version_mismatch");
        return;
    }

    g_original_bind = reinterpret_cast<BindFn>(base + kRvaBind);
    g_original_value_changed_a = reinterpret_cast<ValueChangedFn>(base + kRvaValueChangedA);
    g_original_value_changed_b = reinterpret_cast<ValueChangedFn>(base + kRvaValueChangedB);
    g_labels = reinterpret_cast<LabelsFn>(base + kRvaLabels);
    g_string_alloc = reinterpret_cast<StringAllocFn>(base + kRvaStringAlloc);
    g_set_dropdown_value = reinterpret_cast<DropdownSetValueFn>(base + kRvaSetDropdown);
    g_refresh_dropdown = reinterpret_cast<DropdownRefreshFn>(base + kRvaRefreshDropdown);
    g_get_dropdown_value = reinterpret_cast<DropdownGetValueFn>(base + kRvaGetDropdownValue);
    g_get_dropdown_options = reinterpret_cast<DropdownGetOptionsFn>(base + kRvaGetDropdownOptions);

    if (DetourTransactionBegin() != NO_ERROR || DetourUpdateThread(GetCurrentThread()) != NO_ERROR)
    {
        DetourTransactionAbort();
        log_line("hook_install_failed transaction_begin");
        return;
    }
    const bool attached =
        DetourAttach(reinterpret_cast<PVOID *>(&g_original_bind),
                     reinterpret_cast<PVOID>(&hooked_dropdown_bind)) == NO_ERROR &&
        DetourAttach(reinterpret_cast<PVOID *>(&g_original_value_changed_a),
                     reinterpret_cast<PVOID>(&hooked_value_changed_a)) == NO_ERROR &&
        DetourAttach(reinterpret_cast<PVOID *>(&g_original_value_changed_b),
                     reinterpret_cast<PVOID>(&hooked_value_changed_b)) == NO_ERROR;
    if (!attached)
    {
        DetourTransactionAbort();
        log_line("hook_install_failed attach");
        return;
    }
    if (DetourTransactionCommit() != NO_ERROR)
    {
        DetourTransactionAbort();
        log_line("hook_install_failed commit");
        return;
    }
    g_hooks_attached.store(true, std::memory_order_release);
    log_line("hook_ready bind_rva=0x0d7ec530 value_a_rva=0x0d803870 value_b_rva=0x0d7f79c0");
    if (g_fps_enabled.load(std::memory_order_acquire))
    {
        std::uint32_t target = 0;
        if (read_fps_sidecar(target))
        {
            const bool applied = apply_fps_ipc(target);
            start_fps_watcher(target);
            log_msg("fps_sidecar_startup target=" + std::to_string(target) +
                    " ipc=" + (applied ? "1" : "0") +
                    " stub=" + (g_fps_stub_patched.load(std::memory_order_acquire) ? "1" : "0"));
        }
    }
}

DWORD WINAPI worker_thread(void *)
{
    install_worker();
    return 0;
}
} // namespace

void initialize_paimon_image_menu(HMODULE bridge_module, paimon_image_menu_log_fn log_callback,
                                  bool enabled, bool fps_menu, bool aa_menu, bool reshade_menu)
{
    g_bridge_module = bridge_module;
    g_log = log_callback;
    g_enabled.store(enabled, std::memory_order_release);
    g_fps_enabled.store(fps_menu, std::memory_order_release);
    g_aa_enabled.store(aa_menu, std::memory_order_release);

    wchar_t module_path[MAX_PATH] {};
    const DWORD length = bridge_module != nullptr
        ? GetModuleFileNameW(bridge_module, module_path, static_cast<DWORD>(std::size(module_path)))
        : 0;
    if (length != 0 && length < static_cast<DWORD>(std::size(module_path)))
        g_module_dir = std::filesystem::path(module_path).parent_path();
    if (!enabled)
    {
        log_line("paimon_image_menu disabled_by_ini");
        return;
    }
    if (!fps_menu && !aa_menu)
    {
        log_msg("paimon_image_menu no_enabled_submenu; reshade_only_unimplemented=" +
                std::to_string(reshade_menu ? 1 : 0));
        return;
    }
    if (aa_menu)
    {
        // 2026-12-22（派蒙 AA 启动归一化 + OptiScaler 缺席）：
        //   · 桥自有 AA 状态优先；OptiScaler.ini 作为迁移/回退源，并在预期 OptiScaler
        //     加载时同步回 ini（必须在 OptiScaler 的 DllMain 读配置之前完成）。
        //   · FSR 4 INT8 / XeSS 需要 OptiScaler；未在 DllList 中且未安装时，启动能力位图
        //     不会保留这两种模式，回落到 DLSS(NGX)/FSR 4(FFX)/SMAA 等桥后端模式。
        const bool opti_expected = optiscaler_expected_at_startup();
        const bool opti_installed = optiscaler_installed();
        int side_mode = -1;
        const bool side_ok = read_aa_sidecar(side_mode);
        int ini_mode = -1;
        const bool ini_ok = read_aa_mode_from_ini(ini_mode);
        int initial_mode = side_ok ? side_mode : (ini_ok ? ini_mode : -1);
        if (initial_mode < -1 || initial_mode > 3)
            initial_mode = -1;
        // 2026-12-22（默认策略）：从未通过派蒙菜单选择过（无 sidecar）且没有可迁移的
        // 显式超分配置（ini 为 auto/SMAA 或缺失）时，按 GPU 能力选默认：
        //   RTX → DLSS（桥 NGX 直连 NVIDIA）；非 RTX（A 卡/GTX）→ FSR4（桥 FFX，非 A 卡回落 FSR3.x）。
        // 用户显式选过 SMAA（sidecar 存在且 mode=-1）时不会走这里，尊重用户选择。
        if (!side_ok && initial_mode == -1)
        {
            const std::uint32_t startup_mask = paimon_aa_startup_capability_mask();
            if (startup_mask != 0 && (startup_mask & 2u) != 0)
                initial_mode = static_cast<int>(AaMode::Dlss);
            else if (startup_mask != 0)
                initial_mode = static_cast<int>(AaMode::Fsr4);
            else
                initial_mode = -1;
            log_msg("aa_startup_default mode=" + std::to_string(initial_mode) +
                    " mask=" + std::to_string(startup_mask));
        }
        bool normalized = false;
        if (initial_mode != -1)
        {
            const std::uint32_t startup_mask = paimon_aa_startup_capability_mask();
            if (startup_mask != 0)
            {
                const std::uint32_t effective_mask =
                    opti_expected ? startup_mask : (startup_mask & ~(8u | 16u));
                KindState available = build_aa_state_for_mask(effective_mask);
                const int fallback = choose_available_aa_mode(initial_mode, available);
                if (fallback != initial_mode)
                {
                    log_msg("aa_startup_normalized saved=" + std::to_string(initial_mode) +
                            " fallback=" + std::to_string(fallback) +
                            " mask=" + std::to_string(effective_mask) +
                            " opti=" + (opti_expected ? "1" : "0"));
                    initial_mode = fallback;
                    normalized = true;
                }
                else
                {
                    log_msg("aa_startup_kept saved=" + std::to_string(initial_mode) +
                            " mask=" + std::to_string(effective_mask) +
                            " opti=" + (opti_expected ? "1" : "0"));
                }
            }
            else
            {
                log_msg("aa_startup_skip reason=adapter_unknown saved=" +
                        std::to_string(initial_mode) +
                        " opti=" + (opti_expected ? "1" : "0"));
                if (!opti_expected && opti_scaler_dependent_aa_mode(initial_mode))
                {
                    // OptiScaler 不加载且无法确认 GPU 能力：不保留依赖 OptiScaler 的模式。
                    log_msg("aa_startup_no_opti_fallback saved=" +
                            std::to_string(initial_mode) + " fallback=-1");
                    initial_mode = -1;
                    normalized = true;
                }
            }
        }
        else
        {
            log_msg(std::string("aa_startup_kept saved=-1 reason=auto_or_smaa opti=") +
                    (opti_expected ? "1" : "0"));
        }

        if (!side_ok || side_mode != initial_mode)
            (void)write_aa_sidecar(initial_mode);
        if (opti_expected && opti_installed &&
            (!ini_ok || ini_mode != initial_mode || normalized))
        {
            if (initial_mode == -1)
                (void)write_aa_mode(-1, true);
            else
                (void)write_aa_mode(initial_mode, false);
            log_msg("aa_startup_opti_sync mode=" + std::to_string(initial_mode) +
                    " ini=" + (ini_ok ? std::to_string(ini_mode) : std::string("missing")));
        }

        // 运行期 OptiScaler 是否生效由菜单绑定时实际模块检查决定；这里只记录启动时
        // 预期其会加载的模式（供重启标记/待生效 jitter 定向使用）。
        g_opti_loaded_aa_mode.store(opti_expected ? initial_mode : -2, std::memory_order_release);
        g_aa_opti_present.store(false, std::memory_order_release);
        log_msg("aa_startup_mode mode=" + std::to_string(initial_mode) +
                " opti_expected=" + (opti_expected ? "1" : "0") +
                " sidecar=" + (side_ok ? "1" : "0") +
                " ini=" + (ini_ok ? "1" : "0"));
        set_render_scale_backend(render_scale_backend_from_aa_mode(initial_mode));
        apply_aa_bridge_backend(initial_mode, "init");
    }
    if (g_started.exchange(true, std::memory_order_acq_rel))
        return;
    log_msg("paimon_image_menu start fps=" + std::to_string(fps_menu ? 1 : 0) +
            " aa=" + std::to_string(aa_menu ? 1 : 0) +
            " reshade=" + std::to_string(reshade_menu ? 1 : 0));
    if (const HANDLE thread = CreateThread(nullptr, 0, worker_thread, nullptr, 0, nullptr))
        CloseHandle(thread);
    else
        log_line("paimon_image_menu create_worker_thread_failed");
}

int paimon_aa_backend_preference()
{
    if (!g_aa_enabled.load(std::memory_order_acquire))
        return 0;
    const int mode = g_current_aa_mode.load(std::memory_order_acquire);
    if (mode == -2)
        return 0;
    if (mode == -1 || mode == static_cast<int>(AaMode::Fsr4))
        return 1;
    return 2;
}

// 返回 -2 = 不覆盖（桥照旧读 OptiScaler.ini）；-1 = 覆盖为 Fsr/无 jitter 夹紧；
// 0/1/2/3 = 覆盖为 DLSS/FSR4/FSR4 INT8/XeSS 对应输出。
// 1) OptiScaler 未加载：桥 NGX 直连 NVIDIA 与 FFX 原生路径不依赖 OptiScaler.ini，
//    输出定向跟桥当前 AA 模式（DLSS→Dlss，原生 FSR/SMAA→Fsr）。
// 2) OptiScaler 已加载：运行期目标与其启动加载模式不同期间，实际仍是启动模式，
//    定向跟随实际加载模式直到重启。
int paimon_aa_bridge_output_override()
{
    if (!g_aa_enabled.load(std::memory_order_acquire))
        return -2;
    const int target = g_current_aa_mode.load(std::memory_order_acquire);
    if (target < -1 || target > 3)
        return -2;
    if (!optiscaler_active())
    {
        if (target == 0)
            return 0;
        if (target == 1 || target == -1)
            return -1;
        return -2;
    }
    const int loaded = g_opti_loaded_aa_mode.load(std::memory_order_acquire);
    if (loaded < -1 || loaded > 3)
        return -2;
    if (!opti_scaler_dependent_aa_mode(target))
        return -2;
    if (target == loaded)
        return -2;
    return loaded;
}

// 2026-12-22（AGENTS §二.6：DetourAttach 必须有对应 DetourDetach）：
// 仅由主桥在 DLL_PROCESS_DETACH 且 lpReserved == nullptr（DLL 卸载，不是进程终止）时调用。
// 进程终止时游戏直接退出，不需要也无法安全摘钩；DLL 卸载时若不摘，游戏会跳进已解除映射的
// trampoline。先由 request_paimon_image_menu_shutdown 停掉线程，再调用本函数。
void detach_paimon_image_menu_hooks()
{
    if (!g_hooks_attached.exchange(false, std::memory_order_acq_rel))
        return;
    LONG status = DetourTransactionBegin();
    if (status == NO_ERROR)
        status = DetourUpdateThread(GetCurrentThread());
    if (status == NO_ERROR)
        status = DetourDetach(reinterpret_cast<PVOID *>(&g_original_bind),
                              reinterpret_cast<PVOID>(&hooked_dropdown_bind));
    if (status == NO_ERROR)
        status = DetourDetach(reinterpret_cast<PVOID *>(&g_original_value_changed_a),
                              reinterpret_cast<PVOID>(&hooked_value_changed_a));
    if (status == NO_ERROR)
        status = DetourDetach(reinterpret_cast<PVOID *>(&g_original_value_changed_b),
                              reinterpret_cast<PVOID>(&hooked_value_changed_b));
    if (status == NO_ERROR)
        status = DetourTransactionCommit();
    else
        DetourTransactionAbort();
    log_msg(std::string("hook_detach ") + (status == NO_ERROR ? "ok" : "failed") +
            " status=" + std::to_string(status));
}

void request_paimon_image_menu_shutdown()
{
    g_shutdown_requested.store(true, std::memory_order_release);
    g_custom_fps_capture.store(false, std::memory_order_release);
    if (g_custom_fps_hook != nullptr)
    {
        UnhookWindowsHookEx(g_custom_fps_hook);
        g_custom_fps_hook = nullptr;
    }
    if (g_custom_fps_timer != 0)
    {
        KillTimer(nullptr, g_custom_fps_timer);
        g_custom_fps_timer = 0;
    }
    if (g_fps_watcher_thread != nullptr)
    {
        WaitForSingleObject(g_fps_watcher_thread, 1000);
        CloseHandle(g_fps_watcher_thread);
        g_fps_watcher_thread = nullptr;
    }
    restore_stub_write();
}
