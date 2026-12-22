#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>   // std::hash（可写性缓存键的哈希器需要）
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "detours.h"
#include "Il2CppCallSiteHook.h"
#include "RenderScaleMenu.h"
#include "PerfProbe.h"

namespace
{
using build_cmd_buffers_fn = void(__fastcall *)(void *);
using update_inner_target_fn = void(__fastcall *)(void *);
using get_text_fn = void *(__fastcall *)(void *);

// 2026-12-19（方案 B）：运行期 9 档与标签。原先是硬编码 0.2..0.999，现改由
// RenderScaleScales ini 键自定义；在该数组初始化（CreateThread 前）后全程只读，
// 零热路径锁。
std::array<float, 9> g_render_scales = k_default_render_scales;
constexpr std::array<const wchar_t *, 9> k_native_labels {
    L"0.6", L"0.8", L"0.9", L"1.0", L"1.1", L"1.2", L"1.3", L"1.4", L"1.5"
};

std::array<std::wstring, 9> g_bridge_labels {
    L"0.5", L"0.6", L"0.7", L"0.8", L"0.9", L"1.0", L"1.2", L"1.5", L"2.0"
};
RenderScaleBackend g_render_scale_backend = RenderScaleBackend::Native;

constexpr std::array<float, 9> k_native_scales {
    0.6f, 0.8f, 0.9f, 1.0f, 1.1f, 1.2f, 1.3f, 1.4f, 1.5f
};

struct Il2CppStringSnapshot
{
    std::int32_t length = 0;
    wchar_t text[8] {};
};

HMODULE g_bridge_module = nullptr;
render_scale_menu_log_fn g_log_callback = nullptr;
std::atomic<render_scale_menu_rva_provider_fn> g_fsr2_render_rva_provider { nullptr };
std::atomic_bool g_shutdown_requested { false };
build_cmd_buffers_fn g_original_build_cmd_buffers = nullptr;
update_inner_target_fn g_original_update_inner_target = nullptr;
get_text_fn g_original_get_text = nullptr;
std::array<std::atomic<void *>, 9> g_label_replacements {};
std::mutex g_replacement_mutex;
std::unordered_map<std::uintptr_t, std::size_t> g_last_label_by_object;
std::mutex g_selection_mutex;
std::atomic_int32_t g_selected_index { -1 };
// 2026-12-16（跨版本语义适配）：由语义扫描或 version 2 缓存动态填充，提交事务前 release 写入。
std::atomic<std::size_t> g_render_scale_member_offset { 0 };
std::atomic_int32_t g_last_written_index { -1 };
std::atomic_bool g_started { false };
std::atomic_uint64_t g_build_call_count { 0 };
std::atomic_uintptr_t g_last_build_instance { 0 };
std::atomic_uint32_t g_build_diagnostic_mismatches { 0 };
std::atomic_uint64_t g_last_menu_snapshot_tick { 0 };
std::array<std::atomic_bool, 9> g_label_option_layout_logged {};
std::array<std::uint8_t, 0x400> g_recent_object_snapshot {};
std::uintptr_t g_recent_object_snapshot_instance = 0;
std::uint64_t g_recent_object_snapshot_tick = 0;
std::mutex g_recent_object_snapshot_mutex;
std::mutex g_writable_cache_mutex;
// 2026-12-20：单槽无锁缓存（针对热路径每帧 sizeof(float) 查询，避免每帧取 g_writable_cache_mutex 查哈希表）。
std::atomic<std::uintptr_t> g_last_writable_float_addr { 0 };
// 实例字段可写性缓存（跨帧稳定；上限防实例重建残留）。
//
// ⚠️ 缓存键必须**同时含地址与长度**（2026-09-19）：
// 可写性判定里 `result` 的最后一项是"length 是否落在该内存区域内"
// （见 is_writable_address 末尾的区间检查），即结果**依赖 length**。
// 旧实现只用地址作键 → 同一地址先以 length=4 查询得到 true 后，
// 再以 length=0x400 查询会**直接命中缓存返回 true**，跳过区间检查 →
// 跨区域写入风险（可能写到不可写页 → 崩溃）。
// 当前唯一调用点固定传 sizeof(float)，故该缺陷尚未触发；但函数签名接受
// 任意 length，必须让缓存与语义一致。
struct WritableCacheKey
{
    std::uintptr_t address = 0;
    std::size_t length = 0;
    bool operator==(const WritableCacheKey &other) const
    {
        return address == other.address && length == other.length;
    }
};
struct WritableCacheKeyHash
{
    std::size_t operator()(const WritableCacheKey &key) const
    {
        // 简单混合：地址与长度各自参与，避免 (addr,len) 与 (addr',len') 碰撞
        std::size_t h = std::hash<std::uintptr_t> {}(key.address);
        h ^= std::hash<std::size_t> {}(key.length) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        return h;
    }
};
std::unordered_map<WritableCacheKey, bool, WritableCacheKeyHash> g_writable_cache;

bool is_executable_address(const void *address, std::size_t length = 1);
bool read_float_value(const void *address, float &value);

// 无 C++ 栈展开对象的 SEH 读取/解码 helper
bool safe_copy_bytes(const void *src, void *dst, std::size_t len)
{
    if (src == nullptr || dst == nullptr || len == 0)
        return false;
    __try
    {
        std::memcpy(dst, src, len);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

std::size_t safe_decode_prologue_len(const std::uint8_t *code, std::size_t avail,
                                     std::size_t min_len, std::size_t max_len)
{
    if (code == nullptr)
        return 0;
    __try
    {
        return il2cpp_callsite::decode_safe_prologue_len(code, avail, min_len, max_len);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}

bool safe_scan_rvas_chunk(const std::uint64_t *ptrs, std::size_t count,
                          std::uint64_t il2_lo_va, std::uint64_t il2_hi_va,
                          std::uint64_t base,
                          std::uint32_t *out_rvas, std::size_t out_cap, std::size_t &out_count)
{
    out_count = 0;
    __try
    {
        for (std::size_t i = 0; i < count; ++i)
        {
            const std::uint64_t v = ptrs[i];
            if (v >= il2_lo_va && v < il2_hi_va && out_count < out_cap)
                out_rvas[out_count++] = static_cast<std::uint32_t>(v - base);
        }
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

struct ScaleFieldInstruction
{
    std::uintptr_t instruction = 0;
    std::uintptr_t function = 0;
    std::uint32_t function_size = 0;
    bool writes_field = false;
};

struct ModuleFingerprint
{
    std::uint32_t timestamp = 0;
    std::uint32_t image_size = 0;
    std::uint32_t checksum = 0;
};

std::filesystem::path module_directory(HMODULE module)
{
    wchar_t path[MAX_PATH] {};
    const auto length = GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path)));
    return std::filesystem::path(std::wstring(path, path + length)).parent_path();
}

bool get_module_fingerprint(HMODULE module, ModuleFingerprint &fingerprint)
{
    if (module == nullptr)
        return false;
    const auto *base = reinterpret_cast<const std::uint8_t *>(module);
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return false;
    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        return false;
    fingerprint.timestamp = nt->FileHeader.TimeDateStamp;
    fingerprint.image_size = nt->OptionalHeader.SizeOfImage;
    fingerprint.checksum = nt->OptionalHeader.CheckSum;
    return true;
}

bool read_feature_cache(HMODULE module, const ModuleFingerprint &fingerprint,
                        SemanticMenuTargets &out)
{
    out = SemanticMenuTargets {};
    std::ifstream input(module_directory(g_bridge_module) / L"Dx11FsrBridge.features.cache");
    if (!input)
        return false;

    std::string key;
    std::uint64_t version = 0;
    std::uint64_t timestamp = 0;
    std::uint64_t image_size = 0;
    std::uint64_t checksum = 0;
    std::uint64_t build_rva = 0;
    std::uint64_t update_rva = 0;
    std::uint64_t get_text_rva = 0;
    std::uint64_t scale_offset = 0;
    while (input >> key)
    {
        if (key == "version") input >> version;
        else if (key == "timestamp") input >> timestamp;
        else if (key == "image_size") input >> image_size;
        else if (key == "checksum") input >> checksum;
        else if (key == "build_rva") input >> build_rva;
        else if (key == "update_rva") input >> update_rva;
        else if (key == "get_text_rva") input >> get_text_rva;
        else if (key == "scale_offset") input >> scale_offset;
        else { std::string ignored; input >> ignored; }
    }
    if (version != 2 ||
        timestamp != fingerprint.timestamp || image_size != fingerprint.image_size ||
        checksum != fingerprint.checksum ||
        build_rva == 0 || build_rva >= fingerprint.image_size ||
        get_text_rva == 0 || get_text_rva >= fingerprint.image_size ||
        (update_rva != 0 && update_rva >= fingerprint.image_size) ||
        scale_offset < 0x20 || scale_offset > 0x400 || (scale_offset % 4) != 0)
        return false;

    const auto base = reinterpret_cast<std::uintptr_t>(module);
    const auto *cached_build = reinterpret_cast<const std::uint8_t *>(base + build_rva);
    const auto *cached_update = reinterpret_cast<const std::uint8_t *>(base + update_rva);
    const auto *cached_get_text = reinterpret_cast<const std::uint8_t *>(base + get_text_rva);

    if (!is_executable_address(cached_build, 24) ||
        safe_decode_prologue_len(cached_build, 64, 12, 24) < 12)
        return false;
    if (update_rva != 0 &&
        (!is_executable_address(cached_update, 24) ||
         safe_decode_prologue_len(cached_update, 64, 12, 24) < 12))
        return false;
    if (!is_executable_address(cached_get_text, 16))
        return false;

    // 轻量局部语义复检：Text::get_text 首指令必须为 `mov rax, [rcx+off32]; ret` (48 8B 81 <off32> C3)
    std::uint8_t gt_head[8] {};
    if (!safe_copy_bytes(cached_get_text, gt_head, sizeof(gt_head)))
        return false;
    if (gt_head[0] != 0x48 || gt_head[1] != 0x8B || gt_head[2] != 0x81 || gt_head[7] != 0xC3)
        return false;
    std::uint32_t text_off = 0;
    std::memcpy(&text_off, gt_head + 3, 4);
    if (text_off < 0x20 || text_off > 0x400 || (text_off % 4) != 0)
        return false;

    out.build_rva = static_cast<std::uint32_t>(build_rva);
    out.update_rva = static_cast<std::uint32_t>(update_rva);
    out.get_text_rva = static_cast<std::uint32_t>(get_text_rva);
    out.scale_offset = static_cast<std::size_t>(scale_offset);
    return true;
}

void write_feature_cache(const ModuleFingerprint &fingerprint, const SemanticMenuTargets &targets)
{
    // 2026-12-16（缓存完整性）：仅在全部目标与偏移均成功定位时写盘，避免写入残缺缓存。
    if (targets.build_rva == 0 || targets.update_rva == 0 ||
        targets.get_text_rva == 0 || targets.scale_offset == 0)
        return;
    std::ofstream output(module_directory(g_bridge_module) / L"Dx11FsrBridge.features.cache", std::ios::trunc);
    if (!output)
        return;
    output << "version 2\n"
        << "timestamp " << fingerprint.timestamp << "\n"
        << "image_size " << fingerprint.image_size << "\n"
        << "checksum " << fingerprint.checksum << "\n"
        << "build_rva " << targets.build_rva << "\n"
        << "update_rva " << targets.update_rva << "\n"
        << "get_text_rva " << targets.get_text_rva << "\n"
        << "scale_offset " << targets.scale_offset << "\n";
}

void log_line(const std::string &message)
{
    if (g_log_callback != nullptr)
        g_log_callback("render_scale_menu " + message);
}

std::string hex_address(std::uintptr_t value)
{
    std::ostringstream output;
    output << std::hex << value;
    return output.str();
}

std::filesystem::path selection_cache_path()
{
    return module_directory(g_bridge_module) / L"Dx11FsrBridge.render-scale.cache";
}

void save_selection_cache(std::int32_t index)
{
    if (index < 0 || index >= static_cast<std::int32_t>(g_render_scales.size()))
        return;

    std::ofstream output(selection_cache_path(), std::ios::trunc);
    if (!output)
        return;
    output << "version 1\nindex " << index << "\n";
}

void load_selection_cache()
{
    std::ifstream input(selection_cache_path());
    if (!input)
        return;

    std::string key;
    std::int32_t index = -1;
    while (input >> key)
    {
        if (key == "index")
            input >> index;
        else
        {
            std::string ignored;
            input >> ignored;
        }
    }
    if (index < 0 || index >= static_cast<std::int32_t>(g_render_scales.size()))
        return;

    g_selected_index.store(index, std::memory_order_release);
    log_line("startup_selection_cache_hit index=" + std::to_string(index) +
        " scale=" + std::to_string(g_render_scales[static_cast<std::size_t>(index)]));
}

bool is_executable_address(const void *address, std::size_t length)
{
    if (address == nullptr || length == 0)
        return false;
    std::uintptr_t cur = reinterpret_cast<std::uintptr_t>(address);
    const std::uintptr_t end = cur + length;
    if (end < cur)
        return false;
    while (cur < end)
    {
        MEMORY_BASIC_INFORMATION memory {};
        if (VirtualQuery(reinterpret_cast<const void *>(cur), &memory, sizeof(memory)) != sizeof(memory) ||
            memory.RegionSize == 0)
            return false;
        if (memory.State != MEM_COMMIT || (memory.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0)
            return false;
        if ((memory.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ |
             PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) == 0)
            return false;
        const std::uintptr_t region_end =
            reinterpret_cast<std::uintptr_t>(memory.BaseAddress) + memory.RegionSize;
        if (region_end <= cur)
            return false;
        cur = region_end;
    }
    return true;
}

bool snapshot_il2cpp_string(void *object, Il2CppStringSnapshot &snapshot)
{
    if (object == nullptr)
        return false;
    __try
    {
        const auto address = reinterpret_cast<std::uintptr_t>(object);
        const auto length = *reinterpret_cast<const std::int32_t *>(address + 0x10);
        if (length <= 0 || length >= static_cast<std::int32_t>(std::size(snapshot.text)))
            return false;
        const auto *characters = reinterpret_cast<const wchar_t *>(address + 0x14);
        for (std::int32_t index = 0; index < length; ++index)
            snapshot.text[index] = characters[index];
        snapshot.text[length] = L'\0';
        snapshot.length = length;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

std::int32_t label_index(const Il2CppStringSnapshot &snapshot)
{
    // 2026-12-20：k_native_labels 全为 "0.6".."1.5"（长度 3 且第 2 字符为 '.'），
    // 绝大多数 UI 文本在 1 次整数/字符比较后直接排除。
    if (snapshot.length != 3 || snapshot.text[1] != L'.')
        return -1;
    for (std::size_t index = 0; index < k_native_labels.size(); ++index)
    {
        const auto length = static_cast<std::int32_t>(wcslen(k_native_labels[index]));
        if (snapshot.length == length &&
            std::memcmp(snapshot.text, k_native_labels[index], static_cast<std::size_t>(length) * sizeof(wchar_t)) == 0)
            return static_cast<std::int32_t>(index);
    }
    return -1;
}

// 构造 il2cpp String 的替身（托管堆外的裸内存，布局与 il2cpp 期望一致）。
//
// ⚠️ **这是有意的进程内泄漏**（2026-09-19 明确标注）：
// 返回的 `memory` **从不 Free**。原因是该指针会被交给**游戏 il2cpp 运行时**当作
// 合法 String 对象持有——我们无法得知运行时何时（或是否）还会读它，
// 提前 VirtualFree 会造成 use-after-free（游戏侧读取已释放页 → 崩溃）。
// 而游戏自己也不会释放它（它不是托管堆分配的对象）。
//
// 为什么可以接受：调用频次极低（仅在写入菜单文本/精度标签时），
// 每次约 0x14 + 2*(len+1) 字节（几十字节），整个进程生命周期内累计量可忽略。
// 若将来调用频次上升，需要改为"注册表登记 + 在确认安全时批量释放"的方案。
void *make_il2cpp_string(void *template_string, const wchar_t *text)
{
    if (template_string == nullptr || text == nullptr)
        return nullptr;

    const auto length = wcslen(text);
    const auto bytes = (0x14 + (length + 1) * sizeof(wchar_t) + 15) & ~std::size_t(15);
    auto *memory = static_cast<std::uint8_t *>(VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (memory == nullptr)
        return nullptr;

    __try
    {
        *reinterpret_cast<void **>(memory) = *reinterpret_cast<void **>(template_string);
        *reinterpret_cast<void **>(memory + 8) = nullptr;
        *reinterpret_cast<std::int32_t *>(memory + 0x10) = static_cast<std::int32_t>(length);
        std::memcpy(memory + 0x14, text, (length + 1) * sizeof(wchar_t));
        return memory;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        VirtualFree(memory, 0, MEM_RELEASE);
        return nullptr;
    }
}

void record_selection(void *instance, std::int32_t index)
{
    const auto object = reinterpret_cast<std::uintptr_t>(instance);
    std::lock_guard lock(g_selection_mutex);
    const auto [entry, inserted] = g_last_label_by_object.emplace(object, static_cast<std::size_t>(index));
    if (inserted)
    {
        // get_text is also called while the menu enumerates every available
        // label.  A first observation only identifies an option object; it is
        // not evidence that the player selected that option.  Persisting it
        // here made the final enumerated label (often 0.7) become the startup
        // render scale on the next launch.
        return;
    }
    if (entry->second == static_cast<std::size_t>(index))
        return;

    entry->second = static_cast<std::size_t>(index);
    g_selected_index.store(index, std::memory_order_release);
    save_selection_cache(index);
    log_line("selection_changed index=" + std::to_string(index) +
        " scale=" + std::to_string(g_render_scales[static_cast<std::size_t>(index)]));
}

bool seed_selection_from_native_scale(void *instance)
{
    const std::size_t scale_offset = g_render_scale_member_offset.load(std::memory_order_acquire);
    if (instance == nullptr || scale_offset == 0)
        return false;

    const auto field = reinterpret_cast<std::uintptr_t>(instance) + scale_offset;
    float native_scale = 0.0f;
    if (!read_float_value(reinterpret_cast<const void *>(field), native_scale))
        return false;

    std::int32_t index = -1;
    for (std::size_t candidate = 0; candidate < k_native_scales.size(); ++candidate)
    {
        if (std::fabs(native_scale - k_native_scales[candidate]) <= 0.0001f)
        {
            index = static_cast<std::int32_t>(candidate);
            break;
        }
    }
    if (index < 0)
        return false;

    std::int32_t expected = -1;
    if (!g_selected_index.compare_exchange_strong(expected, index, std::memory_order_acq_rel))
        return true;

    save_selection_cache(index);
    log_line("startup_selection_seed native=" + std::to_string(native_scale) +
        " index=" + std::to_string(index) +
        " scale=" + std::to_string(g_render_scales[static_cast<std::size_t>(index)]));
    return true;
}

bool is_writable_address(const void *address, std::size_t length)
{
    // 2026-12-20：sizeof(float) 查询先走单槽无锁快路径（steady-state 同一地址每帧命中）。
    if (length == sizeof(float) &&
        g_last_writable_float_addr.load(std::memory_order_relaxed) == reinterpret_cast<std::uintptr_t>(address))
        return true;
    const WritableCacheKey key { reinterpret_cast<std::uintptr_t>(address), length };
    {
        std::lock_guard lock(g_writable_cache_mutex);
        const auto it = g_writable_cache.find(key);
        if (it != g_writable_cache.end())
            return it->second;
    }
    MEMORY_BASIC_INFORMATION memory {};
    const bool result = VirtualQuery(address, &memory, sizeof(memory)) == sizeof(memory) &&
        memory.State == MEM_COMMIT &&
        memory.Protect != PAGE_NOACCESS && (memory.Protect & PAGE_GUARD) == 0 &&
        (memory.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0 &&
        reinterpret_cast<std::uintptr_t>(address) <=
            reinterpret_cast<std::uintptr_t>(memory.BaseAddress) + memory.RegionSize &&
        length <= (reinterpret_cast<std::uintptr_t>(memory.BaseAddress) + memory.RegionSize) -
            reinterpret_cast<std::uintptr_t>(address);
    std::lock_guard lock(g_writable_cache_mutex);
    if (g_writable_cache.size() >= 128)
    {
        g_writable_cache.clear(); // 实例重建后重新评估
        g_last_writable_float_addr.store(0, std::memory_order_relaxed);
    }
    g_writable_cache.emplace(key, result);
    if (length == sizeof(float) && result)
        g_last_writable_float_addr.store(reinterpret_cast<std::uintptr_t>(address), std::memory_order_relaxed);
    return result;
}

bool read_float_value(const void *address, float &value)
{
    if (address == nullptr)
        return false;
    __try
    {
        value = *reinterpret_cast<const float *>(address);
        return std::isfinite(value);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool read_pointer_value(const void *address, std::uintptr_t &value)
{
    if (address == nullptr)
        return false;
    __try
    {
        value = *reinterpret_cast<const std::uintptr_t *>(address);
        return value != 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool is_scale_candidate(float value)
{
    if (!std::isfinite(value))
        return false;
    for (const float scale : g_render_scales)
    {
        if (std::fabs(value - scale) <= 0.0001f)
            return true;
    }
    for (const float scale : k_native_scales)
    {
        if (std::fabs(value - scale) <= 0.0001f)
            return true;
    }
    return false;
}

std::string snapshot_scale_members(std::uintptr_t object)
{
    std::ostringstream output;
    bool first = true;
    std::size_t found = 0;
    for (std::size_t offset = 0x10; offset <= 0x200; offset += sizeof(float))
    {
        float value = 0.0f;
        if (!read_float_value(reinterpret_cast<const void *>(object + offset), value) || !is_scale_candidate(value))
            continue;
        const std::size_t scale_offset = g_render_scale_member_offset.load(std::memory_order_relaxed);
        const bool watched_offset = (scale_offset != 0 && (offset == scale_offset || offset == scale_offset + 4)) ||
            offset == 0x168 || offset == 0x16C || offset == 0x170;
        if (!watched_offset && std::fabs(value - 1.0f) <= 0.0001f)
            continue;
        if (!first)
            output << ',';
        first = false;
        output << "+0x" << std::hex << offset << '=' << std::dec << value;
        if (++found == 24)
            break;
    }
    return first ? "none" : output.str();
}

void log_menu_scale_members()
{
    const auto now = GetTickCount64();
    const auto previous = g_last_menu_snapshot_tick.load(std::memory_order_relaxed);
    if (previous != 0 && now >= previous && now - previous < 1000)
        return;
    g_last_menu_snapshot_tick.store(now, std::memory_order_relaxed);

    const auto instance = g_last_build_instance.load(std::memory_order_acquire);
    if (instance == 0)
        return;
    log_line("menu_scale_members instance=0x" + hex_address(instance) +
        " values={" + snapshot_scale_members(instance) + "}");
}

bool copy_object_snapshot(std::uintptr_t object, std::array<std::uint8_t, 0x400> &snapshot)
{
    if (object == 0)
        return false;
    __try
    {
        std::memcpy(snapshot.data(), reinterpret_cast<const void *>(object), snapshot.size());
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

void refresh_object_snapshot(std::uintptr_t object)
{
    const auto now = GetTickCount64();
    std::lock_guard lock(g_recent_object_snapshot_mutex);
    if (g_recent_object_snapshot_instance == object && now >= g_recent_object_snapshot_tick &&
        now - g_recent_object_snapshot_tick < 100)
        return;
    if (copy_object_snapshot(object, g_recent_object_snapshot))
    {
        g_recent_object_snapshot_instance = object;
        g_recent_object_snapshot_tick = now;
    }
}

void log_menu_object_delta()
{
    const auto object = g_last_build_instance.load(std::memory_order_acquire);
    if (object == 0)
        return;
    std::array<std::uint8_t, 0x400> current {};
    if (!copy_object_snapshot(object, current))
        return;

    std::lock_guard lock(g_recent_object_snapshot_mutex);
    if (g_recent_object_snapshot_instance != object)
        return;
    std::ostringstream changes;
    std::size_t count = 0;
    for (std::size_t offset = 0; offset < current.size(); offset += sizeof(std::uint32_t))
    {
        std::uint32_t before = 0;
        std::uint32_t after = 0;
        std::memcpy(&before, g_recent_object_snapshot.data() + offset, sizeof(before));
        std::memcpy(&after, current.data() + offset, sizeof(after));
        if (before == after)
            continue;
        if (count != 0)
            changes << ',';
        float before_float = 0.0f;
        float after_float = 0.0f;
        std::memcpy(&before_float, &before, sizeof(before_float));
        std::memcpy(&after_float, &after, sizeof(after_float));
        changes << "+0x" << std::hex << offset << std::dec
            << "=" << before_float << "->" << after_float;
        if (++count == 24)
            break;
    }
    log_line("menu_object_delta instance=0x" + hex_address(object) +
        " age_ms=" + std::to_string(GetTickCount64() - g_recent_object_snapshot_tick) +
        " changes={" + (count == 0 ? std::string("none") : changes.str()) + "}");
    g_recent_object_snapshot = current;
    g_recent_object_snapshot_tick = GetTickCount64();
}

void log_label_option_layout(void *instance, std::int32_t index)
{
    if (instance == nullptr || index < 0 || index >= static_cast<std::int32_t>(k_native_scales.size()) ||
        g_label_option_layout_logged[static_cast<std::size_t>(index)].exchange(true, std::memory_order_acq_rel))
        return;

    const auto object = reinterpret_cast<std::uintptr_t>(instance);
    std::ostringstream direct;
    std::ostringstream nested;
    std::size_t direct_count = 0;
    std::size_t nested_count = 0;
    for (std::size_t offset = 0x10; offset <= 0x200; offset += sizeof(float))
    {
        float value = 0.0f;
        if (!read_float_value(reinterpret_cast<const void *>(object + offset), value) || !is_scale_candidate(value))
            continue;
        if (direct_count != 0)
            direct << ',';
        direct << "+0x" << std::hex << offset << '=' << std::dec << value;
        if (++direct_count == 12)
            break;
    }
    for (std::size_t pointer_offset = 0x10; pointer_offset <= 0x200 && nested_count < 12;
         pointer_offset += sizeof(std::uintptr_t))
    {
        std::uintptr_t target = 0;
        if (!read_pointer_value(reinterpret_cast<const void *>(object + pointer_offset), target) ||
            target < 0x10000000000ull)
            continue;
        for (std::size_t value_offset = 0x10; value_offset <= 0x100; value_offset += sizeof(float))
        {
            float value = 0.0f;
            if (!read_float_value(reinterpret_cast<const void *>(target + value_offset), value) || !is_scale_candidate(value))
                continue;
            if (nested_count != 0)
                nested << ',';
            nested << "+0x" << std::hex << pointer_offset << "->0x" << value_offset
                << '=' << std::dec << value;
            if (++nested_count == 12)
                break;
        }
    }
    log_line("label_option_layout index=" + std::to_string(index) +
        " object=0x" + hex_address(object) +
        " direct={" + (direct_count == 0 ? std::string("none") : direct.str()) + "}" +
        " nested={" + (nested_count == 0 ? std::string("none") : nested.str()) + "}");
}

void * __fastcall hooked_get_text(void *instance)
{
    void *text = g_original_get_text != nullptr ? g_original_get_text(instance) : nullptr;
    Il2CppStringSnapshot snapshot {};
    if (!snapshot_il2cpp_string(text, snapshot))
        return text;

    const auto index = label_index(snapshot);
    if (index < 0)
        return text;

    record_selection(instance, index);
    // 2026-12-20：替换字符串缓存改原子读，命中后免 g_replacement_mutex。
    void *replacement = g_label_replacements[static_cast<std::size_t>(index)].load(std::memory_order_acquire);
    if (replacement == nullptr)
    {
        std::lock_guard lock(g_replacement_mutex);
        replacement = g_label_replacements[static_cast<std::size_t>(index)].load(std::memory_order_relaxed);
        if (replacement == nullptr)
        {
            replacement = make_il2cpp_string(text, g_bridge_labels[static_cast<std::size_t>(index)].c_str());
            g_label_replacements[static_cast<std::size_t>(index)].store(replacement, std::memory_order_release);
        }
    }
    return replacement != nullptr ? replacement : text;
}

bool apply_selected_render_scale(void *instance, const char *source)
{
    const std::size_t scale_offset = g_render_scale_member_offset.load(std::memory_order_acquire);
    if (instance == nullptr || scale_offset == 0)
        return false;

    auto index = g_selected_index.load(std::memory_order_acquire);
    if (index < 0 && !seed_selection_from_native_scale(instance))
        return false;
    index = g_selected_index.load(std::memory_order_acquire);
    if (index < 0 || index >= static_cast<std::int32_t>(g_render_scales.size()))
        return false;

    const auto field = reinterpret_cast<std::uintptr_t>(instance) + scale_offset;
    if (!is_writable_address(reinterpret_cast<const void *>(field), sizeof(float)))
        return false;

    *reinterpret_cast<float *>(field) = g_render_scales[static_cast<std::size_t>(index)];
    const auto previous = g_last_written_index.exchange(index, std::memory_order_acq_rel);
    if (previous != index)
    {
        log_line(std::string("render_scale_written source=") + source +
            " index=" + std::to_string(index) +
            " scale=" + std::to_string(g_render_scales[static_cast<std::size_t>(index)]));
    }
    return true;
}

void __fastcall hooked_update_inner_target(void *instance)
{
    // 【诊断】PerfProbe：本钩子**每次被游戏调用**都会 `apply_selected_render_scale`
    // （内含一次 `VirtualQuery` + 一个 float 写）。日志只在 index 变化时打，
    // 所以"日志很少"**不能**证明"调用很少" ⇒ 这一段就是用来实测调用频率的。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_probe::Scope perf_scope(perf_probe::Segment::render_scale);
#endif
    apply_selected_render_scale(instance, "update_inner_target");
    if (g_original_update_inner_target != nullptr)
        g_original_update_inner_target(instance);
}

void __fastcall hooked_build_cmd_buffers(void *instance)
{
    // 【诊断】PerfProbe：同上（build_cmd_buffers 路径同样每次调用都写一次精度）。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_probe::Scope perf_scope(perf_probe::Segment::render_scale);
#endif
    apply_selected_render_scale(instance, "build_cmd_buffers");
    if (g_original_build_cmd_buffers != nullptr)
        g_original_build_cmd_buffers(instance);
}

DWORD WINAPI initialize_menu(void *)
{
    load_selection_cache();
    const auto game_module = GetModuleHandleW(nullptr);
    SemanticMenuTargets targets {};
    ModuleFingerprint fingerprint {};
    const bool fingerprint_ready = get_module_fingerprint(game_module, fingerprint);
    if (fingerprint_ready && read_feature_cache(game_module, fingerprint, targets))
    {
        log_line("feature_cache_hit build_rva=0x" + hex_address(targets.build_rva) +
            " update_rva=0x" + hex_address(targets.update_rva) +
            " get_text_rva=0x" + hex_address(targets.get_text_rva) +
            " scale_offset=0x" + hex_address(targets.scale_offset));
    }
    else
    {
        for (int attempt = 0; attempt != 60; ++attempt)
        {
            if (g_shutdown_requested.load(std::memory_order_acquire))
                return 0;

            const auto provider = g_fsr2_render_rva_provider.load(std::memory_order_acquire);
            const std::uint32_t fsr2_render_rva = provider != nullptr ? provider() : 0;
            if (fsr2_render_rva != 0 &&
                detect_render_scale_menu_targets(game_module, fsr2_render_rva, targets))
                break;

            targets = SemanticMenuTargets {};
            if (attempt == 0 || (attempt + 1) % 10 == 0)
            {
                log_line("feature_query_retry attempt=" + std::to_string(attempt + 1) +
                    " fsr2_render_rva=0x" + hex_address(fsr2_render_rva));
            }
            if (g_shutdown_requested.load(std::memory_order_acquire))
                return 0;
            Sleep(500);
            if (g_shutdown_requested.load(std::memory_order_acquire))
                return 0;
        }

        if (targets.build_rva != 0 && targets.update_rva != 0 &&
            targets.get_text_rva != 0 && targets.scale_offset != 0 && fingerprint_ready)
            write_feature_cache(fingerprint, targets);
    }

    if (targets.build_rva == 0 || targets.get_text_rva == 0 || targets.scale_offset == 0)
    {
        log_line("feature_query_failed build_rva=0x" + hex_address(targets.build_rva) +
            " update_rva=0x" + hex_address(targets.update_rva) +
            " get_text_rva=0x" + hex_address(targets.get_text_rva) +
            " scale_offset=0x" + hex_address(targets.scale_offset));
        return 0;
    }

    const auto base = reinterpret_cast<std::uintptr_t>(game_module);
    void *const build_target = reinterpret_cast<void *>(base + targets.build_rva);
    void *const update_target = targets.update_rva != 0
        ? reinterpret_cast<void *>(base + targets.update_rva)
        : nullptr;
    void *const get_text_target = reinterpret_cast<void *>(base + targets.get_text_rva);
    if (!is_executable_address(build_target, 24) || !is_executable_address(get_text_target, 16) ||
        (update_target != nullptr && !is_executable_address(update_target, 24)))
    {
        log_line("feature_query_failed reason=non_executable_target");
        return 0;
    }

    if (update_target != nullptr)
    {
        log_line("update_inner_target_hook_target rva=0x" + hex_address(targets.update_rva) +
            " scale_offset=0x" + hex_address(targets.scale_offset));
    }

    if (g_shutdown_requested.load(std::memory_order_acquire))
        return 0;

    if (DetourTransactionBegin() != NO_ERROR || DetourUpdateThread(GetCurrentThread()) != NO_ERROR)
    {
        DetourTransactionAbort();
        log_line("hook_transaction_failed");
        return 0;
    }

    // 2026-12-16：必须在 DetourTransactionCommit() 之前以 release 写入动态偏移，
    // 保证任意线程首次进入 hooked_update_inner_target / hooked_build_cmd_buffers 时可见。
    g_render_scale_member_offset.store(targets.scale_offset, std::memory_order_release);

    g_original_build_cmd_buffers = reinterpret_cast<build_cmd_buffers_fn>(build_target);
    g_original_update_inner_target = reinterpret_cast<update_inner_target_fn>(update_target);
    g_original_get_text = reinterpret_cast<get_text_fn>(get_text_target);
    if (DetourAttach(reinterpret_cast<PVOID *>(&g_original_build_cmd_buffers), &hooked_build_cmd_buffers) != NO_ERROR ||
        (g_original_update_inner_target != nullptr && DetourAttach(
            reinterpret_cast<PVOID *>(&g_original_update_inner_target), &hooked_update_inner_target) != NO_ERROR) ||
        DetourAttach(reinterpret_cast<PVOID *>(&g_original_get_text), &hooked_get_text) != NO_ERROR)
    {
        DetourTransactionAbort();
        log_line("hook_install_failed");
        return 0;
    }

    if (g_shutdown_requested.load(std::memory_order_acquire))
    {
        DetourTransactionAbort();
        return 0;
    }

    if (DetourTransactionCommit() != NO_ERROR)
    {
        DetourTransactionAbort();
        log_line("hook_install_failed");
        return 0;
    }

    std::string scales_text;
    for (std::size_t i = 0; i < g_render_scales.size(); ++i)
    {
        if (i != 0)
            scales_text += ',';
        scales_text += std::to_string(g_render_scales[i]);
    }
    log_line("hook_ready mode=semantic_query update_inner_target=" + std::to_string(
        g_original_update_inner_target != nullptr ? 1 : 0) +
        " build_rva=0x" + hex_address(targets.build_rva) +
        " get_text_rva=0x" + hex_address(targets.get_text_rva) +
        " scale_offset=0x" + hex_address(targets.scale_offset) +
        " scales=" + scales_text);
    return 0;
}
}

// 2026-12-19（方案 B）：RenderScaleScales 解析/格式化，与默认档位共用规则：
// 四舍五入到 3 位小数、去尾零但至少保留 1 位小数（"1.0" / "1.25" / "0.333"）。
std::wstring format_render_scale_label(float scale)
{
    if (!std::isfinite(scale))
        return L"0.0";
    const long milli = std::lround(static_cast<double>(scale) * 1000.0);
    const long whole = milli / 1000;
    long frac = milli % 1000;
    if (frac < 0)
        frac = -frac;
    std::wostringstream out;
    out << whole << L'.';
    if (frac == 0)
    {
        out << L'0';
    }
    else
    {
        wchar_t digits[4] {};
        digits[0] = static_cast<wchar_t>(L'0' + frac / 100);
        digits[1] = static_cast<wchar_t>(L'0' + (frac / 10) % 10);
        digits[2] = static_cast<wchar_t>(L'0' + frac % 10);
        digits[3] = L'\0';
        int len = 3;
        while (len > 1 && digits[len - 1] == L'0')
            --len;
        digits[len] = L'\0';
        out << digits;
    }
    return out.str();
}

// 2026-12-22（派蒙图像菜单）：按当前超分技术给渲染精度档位命名，并在切换 AA 时
// 按“相同档位名”自动选择新后端对应的档位。
// 依据各 SDK 的质量档名与比例：
//   DLSS：DLAA(1.0) / Ultra Quality(1.3) / Quality(1.5) / Balanced(1.7) /
//         Performance(2.0) / Ultra Performance(3.0)
//   FSR ：Native AA(1.0；AMD 官方名，社区常称 FSR AA) / Quality(1.5) / Balanced(1.7) /
//         Performance(2.0) / Ultra Performance(3.0)
//   XeSS：Native Anti-Aliasing(1.0，这里写 XeSS Native AA) / Ultra Quality Plus(1.3) /
//         Ultra Quality(1.5) / Quality(1.7) / Balanced(2.0) / Performance(2.3) /
//         Ultra Performance(3.0)
// 现有 9 档数值保持不变；括号内保留实际渲染比例，便于区分 0.8/0.9 等非标准档。
enum class RenderMode
{
    Native,
    AA,
    UltraQualityPlus,
    UltraQuality,
    Quality,
    Balanced,
    Performance,
    UltraPerformance,
    Supersample,
    Custom
};

RenderMode render_mode_for_scale(float scale, RenderScaleBackend backend)
{
    if (!std::isfinite(scale) || scale <= 0.0f)
        return RenderMode::Custom;
    if (scale > 1.0f + 0.0001f)
        return RenderMode::Supersample;
    if (backend == RenderScaleBackend::Native)
        return RenderMode::Native;
    const float ratio = 1.0f / scale;
    switch (backend)
    {
    case RenderScaleBackend::Dlss:
        if (ratio > 2.0f)
            return RenderMode::UltraPerformance;
        if (ratio > 1.7f)
            return RenderMode::Performance;
        if (ratio > 1.5f)
            return RenderMode::Balanced;
        if (ratio > 1.3f)
            return RenderMode::Quality;
        if (ratio > 1.0f + 0.0001f)
            return RenderMode::UltraQuality;
        return RenderMode::AA;
    case RenderScaleBackend::Fsr:
        if (ratio > 2.5f)
            return RenderMode::UltraPerformance;
        if (ratio > 1.85f)
            return RenderMode::Performance;
        if (ratio > 1.6f)
            return RenderMode::Balanced;
        if (ratio >= 1.25f)
            return RenderMode::Quality;
        return RenderMode::AA;
    case RenderScaleBackend::Xess:
        if (ratio > 2.0f)
            return RenderMode::UltraPerformance;
        if (ratio > 1.7f)
            return RenderMode::Balanced;
        if (ratio > 1.5f)
            return RenderMode::Quality;
        if (ratio > 1.3f)
            return RenderMode::UltraQuality;
        if (ratio > 1.0f + 0.0001f)
            return RenderMode::UltraQualityPlus;
        return RenderMode::AA;
    default:
        return RenderMode::Native;
    }
}

const wchar_t *render_mode_name(RenderMode mode, RenderScaleBackend backend)
{
    switch (mode)
    {
    case RenderMode::Native:
        return L"原生";
    case RenderMode::AA:
        switch (backend)
        {
        case RenderScaleBackend::Dlss:
            return L"DLAA";
        case RenderScaleBackend::Fsr:
            return L"Native AA";
        case RenderScaleBackend::Xess:
            return L"XeSS Native AA";
        default:
            return L"原生";
        }
    case RenderMode::UltraQualityPlus:
        return L"超高质量+";
    case RenderMode::UltraQuality:
        return L"超高质量";
    case RenderMode::Quality:
        return L"质量";
    case RenderMode::Balanced:
        return L"平衡";
    case RenderMode::Performance:
        return L"性能";
    case RenderMode::UltraPerformance:
        return L"超性能";
    case RenderMode::Supersample:
        return L"超采样";
    default:
        return L"";
    }
}

std::wstring format_render_scale_label_for_backend(float scale, RenderScaleBackend backend)
{
    if (!std::isfinite(scale) || scale <= 0.0f)
        return format_render_scale_label(scale);
    const RenderMode mode = render_mode_for_scale(scale, backend);
    if (mode == RenderMode::Custom)
        return format_render_scale_label(scale);
    return std::wstring(render_mode_name(mode, backend)) + L" (" +
           format_render_scale_label(scale) + L")";
}

void apply_render_scale_labels_locked(RenderScaleBackend backend)
{
    g_render_scale_backend = backend;
    log_line("render_scale_backend=" + std::to_string(static_cast<int>(backend)));
    for (std::size_t i = 0; i < g_bridge_labels.size(); ++i)
    {
        g_bridge_labels[i] = format_render_scale_label_for_backend(g_render_scales[i], backend);
        g_label_replacements[i].store(nullptr, std::memory_order_release);
    }
}

void set_render_scale_backend(RenderScaleBackend backend)
{
    std::lock_guard lock(g_replacement_mutex);
    apply_render_scale_labels_locked(backend);
}

std::wstring render_scale_label_for_index(int index)
{
    std::lock_guard lock(g_replacement_mutex);
    if (index < 0 || index >= static_cast<int>(g_bridge_labels.size()))
        return {};
    return g_bridge_labels[static_cast<std::size_t>(index)];
}

int render_scale_target_index(int current_index, RenderScaleBackend old_backend,
                              RenderScaleBackend new_backend)
{
    if (current_index < 0 || current_index >= static_cast<int>(g_render_scales.size()) ||
        old_backend == new_backend || new_backend == RenderScaleBackend::Native)
        return current_index;
    const float current_scale = g_render_scales[static_cast<std::size_t>(current_index)];
    const RenderMode mode = render_mode_for_scale(current_scale, old_backend);
    if (mode == RenderMode::Custom || mode == RenderMode::Native ||
        mode == RenderMode::Supersample)
        return current_index;
    RenderMode target_mode = mode;
    // 目标后端没有同名档位时，退到最接近的档位名。
    if (new_backend == RenderScaleBackend::Xess && target_mode == RenderMode::Performance)
        target_mode = RenderMode::Balanced;
    if (new_backend == RenderScaleBackend::Dlss && target_mode == RenderMode::UltraQualityPlus)
        target_mode = RenderMode::UltraQuality;
    if (new_backend == RenderScaleBackend::Fsr &&
        (target_mode == RenderMode::UltraQualityPlus || target_mode == RenderMode::UltraQuality))
        target_mode = RenderMode::Quality;
    int best = current_index;
    float best_distance = 1.0e9f;
    for (std::size_t i = 0; i < g_render_scales.size(); ++i)
    {
        if (render_mode_for_scale(g_render_scales[i], new_backend) != target_mode)
            continue;
        const float distance = std::fabs(g_render_scales[i] - current_scale);
        if (distance < best_distance - 1.0e-6f)
        {
            best_distance = distance;
            best = static_cast<int>(i);
        }
    }
    return best;
}

void select_render_scale_index(int index)
{
    if (index < 0 || index >= static_cast<int>(g_render_scales.size()))
        return;
    g_selected_index.store(index, std::memory_order_release);
    save_selection_cache(index);
    log_line("render_scale_auto_selected index=" + std::to_string(index) +
             " scale=" + std::to_string(g_render_scales[static_cast<std::size_t>(index)]));
}

int switch_render_scale_backend(RenderScaleBackend backend)
{
    const int current_index = g_selected_index.load(std::memory_order_acquire);
    int target_index = current_index;
    RenderScaleBackend old_backend = RenderScaleBackend::Native;
    {
        std::lock_guard lock(g_replacement_mutex);
        old_backend = g_render_scale_backend;
        if (old_backend != backend && current_index >= 0)
            target_index = render_scale_target_index(current_index, old_backend, backend);
        apply_render_scale_labels_locked(backend);
    }
    if (target_index >= 0 && target_index != current_index)
    {
        select_render_scale_index(target_index);
        log_line("render_scale_backend_switch from=" + std::to_string(static_cast<int>(old_backend)) +
                 " to=" + std::to_string(static_cast<int>(backend)) +
                 " from_index=" + std::to_string(current_index) +
                 " to_index=" + std::to_string(target_index));
        return target_index;
    }
    return -1;
}

bool parse_render_scale_scales(const std::wstring &raw, std::array<float, 9> &out)
{
    std::array<float, 9> parsed {};
    std::size_t count = 0;
    std::size_t start = 0;
    while (count < parsed.size())
    {
        const std::size_t comma = raw.find(L',', start);
        const std::size_t end = comma == std::wstring::npos ? raw.size() : comma;
        std::wstring token = raw.substr(start, end - start);
        const auto is_space = [](wchar_t ch)
        {
            return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n' || ch == 0x3000;
        };
        while (!token.empty() && is_space(token.front()))
            token.erase(token.begin());
        while (!token.empty() && is_space(token.back()))
            token.pop_back();
        if (token.empty())
            return false;
        wchar_t *parsed_end = nullptr;
        const float value = std::wcstof(token.c_str(), &parsed_end);
        if (parsed_end == nullptr || parsed_end == token.c_str())
            return false;
        while (*parsed_end != L'\0' && is_space(*parsed_end))
            ++parsed_end;
        if (*parsed_end != L'\0')
            return false;
        if (!std::isfinite(value) || value < 0.2f || value > 2.0f)
            return false;
        parsed[count++] = value;
        if (comma == std::wstring::npos)
            break;
        start = comma + 1;
    }
    // 要求恰好 9 项（8 个逗号）：尾部逗号或第 10 项一律拒绝。
    if (count != parsed.size())
        return false;
    std::size_t commas = 0;
    for (const wchar_t ch : raw)
    {
        if (ch == L',')
            ++commas;
    }
    if (commas != 8)
        return false;
    out = parsed;
    return true;
}

bool detect_render_scale_menu_targets(HMODULE game_module, std::uint32_t fsr2_render_rva,
                                      SemanticMenuTargets &out)
{
    out = SemanticMenuTargets {};
    if (game_module == nullptr || fsr2_render_rva == 0)
        return false;

    const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(game_module);
    IMAGE_DOS_HEADER dos {};
    if (!safe_copy_bytes(reinterpret_cast<const void *>(base), &dos, sizeof(dos)) ||
        dos.e_magic != IMAGE_DOS_SIGNATURE)
        return false;
    IMAGE_NT_HEADERS64 nt {};
    if (!safe_copy_bytes(reinterpret_cast<const void *>(base + dos.e_lfanew), &nt, sizeof(nt)) ||
        nt.Signature != IMAGE_NT_SIGNATURE || nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        return false;

    const std::uint16_t num_sec = nt.FileHeader.NumberOfSections;
    if (num_sec == 0 || num_sec > 96)
        return false;
    const std::uintptr_t sec_off =
        base + dos.e_lfanew + FIELD_OFFSET(IMAGE_NT_HEADERS64, OptionalHeader) +
        nt.FileHeader.SizeOfOptionalHeader;
    std::vector<IMAGE_SECTION_HEADER> secs(num_sec);
    if (!safe_copy_bytes(reinterpret_cast<const void *>(sec_off),
                         secs.data(), num_sec * sizeof(IMAGE_SECTION_HEADER)))
        return false;

    std::uint64_t il2_va = 0, il2_end = 0;
    struct DataSec { std::uint64_t va, size; };
    std::vector<DataSec> data_secs;
    for (const IMAGE_SECTION_HEADER &s : secs)
    {
        char name[9] {};
        std::memcpy(name, s.Name, 8);
        if (std::strcmp(name, "il2cpp") == 0)
        {
            il2_va = s.VirtualAddress;
            il2_end = il2_va + s.Misc.VirtualSize;
        }
        else if ((s.Characteristics & IMAGE_SCN_MEM_READ) != 0 &&
                 !(s.Characteristics & IMAGE_SCN_MEM_EXECUTE) &&
                 (std::strcmp(name, ".rdata") == 0 || std::strcmp(name, ".data") == 0))
        {
            data_secs.push_back({s.VirtualAddress, s.Misc.VirtualSize});
        }
    }
    if (il2_va == 0 || il2_end <= il2_va || data_secs.empty())
        return false;

    // 1) 在本线程局部构建 il2cpp 函数边界表 rvas（不跨线程共享）
    std::vector<std::uint32_t> rvas;
    const std::uint64_t il2_lo_va = base + il2_va;
    const std::uint64_t il2_hi_va = base + il2_end;
    constexpr std::size_t k_chunk_u64 = 4096;
    std::uint32_t chunk_rvas[k_chunk_u64] {};
    for (const DataSec &ds : data_secs)
    {
        std::uintptr_t cur = base + static_cast<std::size_t>(ds.va);
        const std::uintptr_t end = cur + static_cast<std::size_t>(ds.size);
        while (cur < end)
        {
            MEMORY_BASIC_INFORMATION mbi {};
            if (VirtualQuery(reinterpret_cast<const void *>(cur), &mbi, sizeof(mbi)) != sizeof(mbi) ||
                mbi.RegionSize == 0)
                break;
            const std::uintptr_t reg_lo = (std::max)(cur, reinterpret_cast<std::uintptr_t>(mbi.BaseAddress));
            const std::uintptr_t reg_hi = (std::min)(
                end, reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize);
            cur = reg_hi;
            const bool readable = (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
            if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0 ||
                !readable || reg_hi <= reg_lo)
                continue;

            const std::size_t total_u64 = static_cast<std::size_t>(reg_hi - reg_lo) / 8u;
            const auto *ptrs = reinterpret_cast<const std::uint64_t *>(reg_lo);
            for (std::size_t off = 0; off < total_u64; off += k_chunk_u64)
            {
                const std::size_t n = (std::min)(k_chunk_u64, total_u64 - off);
                std::size_t found = 0;
                if (safe_scan_rvas_chunk(ptrs + off, n, il2_lo_va, il2_hi_va, base,
                                         chunk_rvas, k_chunk_u64, found) && found > 0)
                {
                    rvas.insert(rvas.end(), chunk_rvas, chunk_rvas + found);
                }
            }
        }
    }
    if (rvas.size() < 64)
        return false;
    std::sort(rvas.begin(), rvas.end());
    rvas.erase(std::unique(rvas.begin(), rvas.end()), rvas.end());

    // 2) 单遍扫描 il2cpp：同时收集调用 fsr2_render_rva 的函数（PostProcessLayer::Render）
    //    以及 Text::set_text 语义体（8B 42 10 48 8B 8E <off32> + 前 48B 同偏移 48 8B 81 <off32> C3）
    std::vector<std::size_t> ppl_render_hits;
    std::vector<std::uint32_t> get_text_hits;
    constexpr std::size_t k_code_chunk = 64 * 1024;
    constexpr std::size_t k_overlap = 64;
    std::vector<std::uint8_t> buf(k_code_chunk + k_overlap);

    auto scan_il2cpp_calls_to = [&](std::uint32_t target_rva, std::vector<std::size_t> &caller_indices,
                                    bool also_scan_get_text)
    {
        caller_indices.clear();
        std::uintptr_t cur = static_cast<std::uintptr_t>(il2_lo_va);
        const std::uintptr_t end = static_cast<std::uintptr_t>(il2_hi_va);
        while (cur < end)
        {
            MEMORY_BASIC_INFORMATION mbi {};
            if (VirtualQuery(reinterpret_cast<const void *>(cur), &mbi, sizeof(mbi)) != sizeof(mbi) ||
                mbi.RegionSize == 0)
                break;
            const std::uintptr_t reg_lo = (std::max)(cur, reinterpret_cast<std::uintptr_t>(mbi.BaseAddress));
            const std::uintptr_t reg_hi = (std::min)(
                end, reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize);
            cur = reg_hi;
            const bool exec = (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ |
                PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
            if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0 ||
                !exec || reg_hi <= reg_lo || reg_hi - reg_lo < 10u)
                continue;

            const std::size_t reg_len = static_cast<std::size_t>(reg_hi - reg_lo);
            for (std::size_t off = 0; off < reg_len; off += k_code_chunk)
            {
                const std::size_t to_copy = (std::min)(k_code_chunk + k_overlap, reg_len - off);
                if (to_copy < 5u)
                    break;
                if (!safe_copy_bytes(reinterpret_cast<const void *>(reg_lo + off), buf.data(), to_copy))
                    continue;
                const std::size_t scan_end = (off + k_code_chunk < reg_len) ? k_code_chunk : to_copy;
                for (std::size_t j = 0; j < scan_end; ++j)
                {
                    if (buf[j] == 0xE8 && j + 5 <= to_copy)
                    {
                        std::int32_t rel = 0;
                        std::memcpy(&rel, buf.data() + j + 1, 4);
                        const std::int64_t call_rva =
                            static_cast<std::int64_t>(reg_lo + off + j - base);
                        if (call_rva + 5 + rel == static_cast<std::int64_t>(target_rva))
                        {
                            const auto it = std::upper_bound(rvas.begin(), rvas.end(),
                                                             static_cast<std::uint32_t>(call_rva));
                            if (it != rvas.begin())
                            {
                                const std::size_t fn_idx = static_cast<std::size_t>((it - rvas.begin()) - 1);
                                if (std::find(caller_indices.begin(), caller_indices.end(), fn_idx) ==
                                    caller_indices.end())
                                    caller_indices.push_back(fn_idx);
                            }
                        }
                    }

                    if (also_scan_get_text && j + 10 <= to_copy &&
                        buf[j] == 0x8B && buf[j + 1] == 0x42 && buf[j + 2] == 0x10 &&
                        buf[j + 3] == 0x48 && buf[j + 4] == 0x8B && buf[j + 5] == 0x8E)
                    {
                        std::uint32_t off32 = 0;
                        std::memcpy(&off32, buf.data() + j + 6, 4);
                        if (off32 >= 0x20u && off32 <= 0x400u && (off32 % 4u) == 0u)
                        {
                            const std::uintptr_t set_va = reg_lo + off + j;
                            const std::size_t back_max = (set_va - il2_lo_va >= 48u) ? 48u : static_cast<std::size_t>(set_va - il2_lo_va);
                            if (back_max >= 8u)
                            {
                                std::uint8_t prev[48] {};
                                if (safe_copy_bytes(reinterpret_cast<const void *>(set_va - back_max), prev, back_max))
                                {
                                    for (std::size_t k = 0; k + 8 <= back_max; ++k)
                                    {
                                        if (prev[k] == 0x48 && prev[k + 1] == 0x8B && prev[k + 2] == 0x81 &&
                                            prev[k + 7] == 0xC3 &&
                                            std::memcmp(prev + k + 3, &off32, 4) == 0)
                                        {
                                            const std::uint32_t gt_rva =
                                                static_cast<std::uint32_t>((set_va - back_max + k) - base);
                                            if (std::binary_search(rvas.begin(), rvas.end(), gt_rva) &&
                                                std::find(get_text_hits.begin(), get_text_hits.end(), gt_rva) ==
                                                get_text_hits.end())
                                                get_text_hits.push_back(gt_rva);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    };

    scan_il2cpp_calls_to(fsr2_render_rva, ppl_render_hits, true);
    if (get_text_hits.size() != 1 || ppl_render_hits.size() != 1)
        return false;

    const std::uint32_t ppl_render_rva = rvas[ppl_render_hits[0]];
    std::vector<std::size_t> bcb_hits;
    scan_il2cpp_calls_to(ppl_render_rva, bcb_hits, false);
    if (bcb_hits.size() != 1)
        return false;
    const std::size_t bcb_idx = bcb_hits[0];

    // 3) 在 BuildCmdBuffers 邻域 [bcb_idx-32 .. bcb_idx+16] 匹配 UpdateInnerTarget 与 scale_offset
    const std::size_t win_lo = (bcb_idx >= 32u) ? (bcb_idx - 32u) : 0u;
    const std::size_t win_hi = (std::min)(bcb_idx + 17u, rvas.size());
    struct UpdateMatch { std::uint32_t rva = 0; std::size_t scale_offset = 0; };
    std::vector<UpdateMatch> update_hits;

    auto decode_movss_mem = [](const std::uint8_t *code, std::size_t n, std::size_t pos,
                               std::uint8_t &out_base_reg, std::uint32_t &out_disp,
                               std::size_t &out_next) -> bool
    {
        if (pos + 4 >= n || code[pos] != 0xF3)
            return false;
        std::uint8_t rex = 0;
        std::size_t k = pos + 1;
        if ((code[k] & 0xF0u) == 0x40u)
        {
            rex = code[k];
            ++k;
        }
        if (k + 2 >= n || code[k] != 0x0F || code[k + 1] != 0x10)
            return false;
        const std::uint8_t modrm = code[k + 2];
        const std::uint8_t mod = (modrm >> 6) & 3u;
        const std::uint8_t rm = modrm & 7u;
        if ((mod != 1u && mod != 2u) || rm == 4u)
            return false;
        const std::uint8_t rex_b = (rex & 0x01u);
        if (rex_b == 0u && rm == 5u)
            return false;
        std::int32_t disp = 0;
        if (mod == 1u)
        {
            if (k + 3 >= n)
                return false;
            disp = static_cast<std::int8_t>(code[k + 3]);
            out_next = k + 4;
        }
        else
        {
            if (k + 6 >= n)
                return false;
            std::memcpy(&disp, code + k + 3, 4);
            out_next = k + 7;
        }
        if (disp < 0x20 || disp > 0x400 || (disp % 4) != 0)
            return false;
        out_base_reg = static_cast<std::uint8_t>(rm | (rex_b << 3));
        out_disp = static_cast<std::uint32_t>(disp);
        return true;
    };

    auto match_cvtsi2ss = [](const std::uint8_t *code, std::size_t n, std::size_t pos, std::size_t &out_next) -> bool
    {
        if (pos + 3 >= n || code[pos] != 0xF3)
            return false;
        std::size_t k = pos + 1;
        if ((code[k] & 0xF0u) == 0x40u)
            ++k;
        if (k + 2 >= n || code[k] != 0x0F || code[k + 1] != 0x2A)
            return false;
        if (((code[k + 2] >> 6) & 3u) != 3u)
            return false;
        out_next = k + 3;
        return true;
    };

    for (std::size_t idx = win_lo; idx < win_hi; ++idx)
    {
        const std::uint32_t fn_rva = rvas[idx];
        const std::uint32_t next_rva = (idx + 1 < rvas.size())
            ? rvas[idx + 1]
            : static_cast<std::uint32_t>(il2_end);
        if (next_rva <= fn_rva || next_rva - fn_rva < 32u || next_rva - fn_rva > 0x10000u)
            continue;
        const std::size_t fn_size = next_rva - fn_rva;
        if (!is_executable_address(reinterpret_cast<const void *>(base + fn_rva), fn_size))
            continue;
        std::vector<std::uint8_t> code(fn_size);
        if (!safe_copy_bytes(reinterpret_cast<const void *>(base + fn_rva), code.data(), fn_size))
            continue;

        std::size_t matched_offset = 0;
        bool matched_fn = false;
        for (std::size_t i = 0; i + 16 < fn_size && !matched_fn; ++i)
        {
            std::size_t p1 = 0;
            if (!match_cvtsi2ss(code.data(), fn_size, i, p1))
                continue;
            const std::size_t limit = (std::min)(fn_size, i + 48u);
            for (std::size_t j = p1; j + 4 < limit && !matched_fn; ++j)
            {
                std::uint8_t reg1 = 0;
                std::uint32_t disp1 = 0;
                std::size_t p2 = 0;
                if (!decode_movss_mem(code.data(), fn_size, j, reg1, disp1, p2))
                    continue;
                for (std::size_t k = p2; k + 3 < limit && !matched_fn; ++k)
                {
                    std::size_t p3 = 0;
                    if (!match_cvtsi2ss(code.data(), fn_size, k, p3))
                        continue;
                    for (std::size_t m = p3; m + 4 < limit && !matched_fn; ++m)
                    {
                        std::uint8_t reg2 = 0;
                        std::uint32_t disp2 = 0;
                        std::size_t p4 = 0;
                        if (!decode_movss_mem(code.data(), fn_size, m, reg2, disp2, p4))
                            continue;
                        if (reg2 != reg1 || disp2 != disp1 + 4u)
                            continue;
                        for (std::size_t q = p4; q + 2 < limit; ++q)
                        {
                            const bool is_mulps = (code[q] == 0x0F && code[q + 1] == 0x59);
                            const bool is_mulss = (q + 3 < limit && code[q] == 0xF3 &&
                                                   code[q + 1] == 0x0F && code[q + 2] == 0x59);
                            if (is_mulps || is_mulss)
                            {
                                matched_offset = disp1;
                                matched_fn = true;
                                break;
                            }
                        }
                    }
                }
            }
        }
        if (matched_fn)
            update_hits.push_back({fn_rva, matched_offset});
    }
    if (update_hits.size() != 1)
        return false;

    out.build_rva = rvas[bcb_idx];
    out.update_rva = update_hits[0].rva;
    out.get_text_rva = get_text_hits[0];
    out.scale_offset = update_hits[0].scale_offset;
    return true;
}

void initialize_render_scale_menu(HMODULE bridge_module, render_scale_menu_log_fn log_callback,
                                  bool enabled,
                                  render_scale_menu_rva_provider_fn fsr2_render_rva_provider,
                                  const std::array<float, 9> *custom_scales)
{
    g_bridge_module = bridge_module;
    g_log_callback = log_callback;
    g_fsr2_render_rva_provider.store(fsr2_render_rva_provider, std::memory_order_release);

    // 总开关（ini [Dx11FsrBridge] RenderScaleMenu，默认 1）。关闭时不启动工作线程，
    // 即不 hook 菜单文本 / 渲染命令构建 / 精度应用，也不扩展候选精度档位——
    // 游戏回到原生精度档位。注意此处不置位 g_started，便于将来运行期重新启用。
    if (!enabled)
    {
        log_line("disabled_by_ini (native render-scale list only)");
        return;
    }

    if (g_started.exchange(true, std::memory_order_acq_rel))
        return;
    // 2026-12-19（方案 B）：在启动工作线程前一次性应用自定义 9 档并刷新标签；
    // 之后 g_render_scales / g_bridge_labels 全程只读，热路径零锁。
    std::array<float, 9> chosen = k_default_render_scales;
    if (custom_scales != nullptr)
    {
        bool ok = true;
        for (const float value : *custom_scales)
        {
            if (!std::isfinite(value) || value < 0.2f || value > 2.0f)
            {
                ok = false;
                break;
            }
        }
        if (ok)
            chosen = *custom_scales;
        else
            log_line("custom_scales_invalid fallback=default");
    }
    g_render_scales = chosen;
    // 2026-12-22（整改）：默认用纯数字标签（与上游 RenderScaleMenu 行为一致）；
    // 仅当派蒙图像菜单启用时，由 initialize_paimon_image_menu 调 set_render_scale_backend
    // 再切换成按超分技术命名的标签。这样 PaimonImageMenu=0 时本模块与上游逐字节等价。
    for (std::size_t i = 0; i < g_bridge_labels.size(); ++i)
        g_bridge_labels[i] = format_render_scale_label(g_render_scales[i]);
    g_shutdown_requested.store(false, std::memory_order_release);
    if (const HANDLE thread = CreateThread(nullptr, 0, initialize_menu, nullptr, 0, nullptr))
        CloseHandle(thread);
    else
        log_line("create_worker_thread_failed");
}

void request_render_scale_menu_shutdown()
{
    g_shutdown_requested.store(true, std::memory_order_release);
}
