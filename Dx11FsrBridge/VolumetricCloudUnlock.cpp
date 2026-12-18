// VolumetricCloudUnlock.cpp —— PC 端 PS5 体积云解锁实现。
//
// 依赖纪律：
//   - 单测定义 VOLUMETRIC_CLOUD_UNLOCK_NO_DETOURS=1，此时不编入 Windows/Detours 代码，
//     纯函数扫描器与状态机仍可完整测试。
//   - Release 构型编译（/EHsc 关闭）⇒ 不使用任何 C++ 异常语法，SEH 内仅用纯 POD 局部变量。
//   - 默认开启（VolumetricCloudUnlock=1）：置 0 时 install() 立即返回 false，不扫描不挂钩不打日志。

#include "VolumetricCloudUnlock.h"

#include <atomic>
#include <cstdio>
#include <cstring>

#if !defined(VOLUMETRIC_CLOUD_UNLOCK_NO_DETOURS) && defined(_WIN32)
#include <Windows.h>
#include "detours.h"
#endif

namespace volumetric_cloud_unlock
{

namespace
{

std::atomic<bool> g_enabled { false };
std::atomic<bool> g_installed { false };
std::atomic<LogSink> g_sink { nullptr };
std::atomic<std::uint64_t> g_calls { 0 };
std::atomic<std::uint64_t> g_promoted { 0 };
std::atomic<std::uint64_t> g_skipped_asset { 0 };
std::atomic<std::uint32_t> g_log_count { 0 };

void emit_line(const char *line)
{
    if (line == nullptr)
        return;
    const LogSink sink = g_sink.load(std::memory_order_acquire);
    if (sink != nullptr)
        sink(line);
}

std::uint32_t read_u32_le(const std::uint8_t *p)
{
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

} // namespace

Targets find_targets(const std::uint8_t *section_bytes,
                     std::size_t section_size,
                     std::uint32_t section_rva)
{
    Targets out {};
    if (section_bytes == nullptr || section_size < 12)
        return out;

    // 7.3.0 Cloud_Switcher::UseVolumetricCloud 序言（15 B，零 RIP-relative）：
    //   push rsi; sub rsp,20h; mov rsi,rcx; mov [rcx+58h],dl; mov rcx,[rcx+50h]
    static const std::uint8_t k_switcher_prologue[15] = {
        0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xCE,
        0x88, 0x51, 0x58, 0x48, 0x8B, 0x49, 0x50,
    };
    // 7.3.0 Cloud_Switcher_ByHeight::UseVolumetricCloud 序言（12 B，零 RIP-relative）：
    //   push rsi; sub rsp,20h; mov [rcx+70h],dl; mov rax,[rcx+68h]
    static const std::uint8_t k_by_height_prologue[12] = {
        0x56, 0x48, 0x83, 0xEC, 0x20, 0x88, 0x51, 0x70, 0x48, 0x8B, 0x41, 0x68,
    };

    for (std::size_t i = 0; i + 12 <= section_size; ++i)
    {
        // 7.3.0 模式：cmp byte ptr [rcx+18h],0; sete dl; jmp rel32（!m_PS5Only）
        if (section_bytes[i] != 0x80 || section_bytes[i + 1] != 0x79 ||
            section_bytes[i + 2] != 0x18 || section_bytes[i + 3] != 0x00 ||
            section_bytes[i + 4] != 0x0F || section_bytes[i + 5] != 0x94 ||
            section_bytes[i + 6] != 0xC2 || section_bytes[i + 7] != 0xE9)
        {
            continue;
        }
        const std::int32_t rel = static_cast<std::int32_t>(read_u32_le(section_bytes + i + 8));
        const std::int64_t dst_off = static_cast<std::int64_t>(i) + 12 + static_cast<std::int64_t>(rel);
        if (dst_off < 0 || static_cast<std::uint64_t>(dst_off) + 12 > section_size)
            continue;

        const std::size_t target = static_cast<std::size_t>(dst_off);
        if (static_cast<std::uint64_t>(target) + sizeof(k_switcher_prologue) <= section_size &&
            std::memcmp(section_bytes + target, k_switcher_prologue,
                        sizeof(k_switcher_prologue)) == 0)
        {
            ++out.switcher_hits;
            if (out.switcher_hits == 1)
            {
                out.switcher_try_rva = section_rva + static_cast<std::uint32_t>(i);
                out.switcher_use_rva = section_rva + static_cast<std::uint32_t>(target);
            }
            else
            {
                // 重复命中 ⇒ 无法唯一确认，fail-closed 归零。
                out.switcher_try_rva = 0;
                out.switcher_use_rva = 0;
            }
        }
        else if (std::memcmp(section_bytes + target, k_by_height_prologue,
                             sizeof(k_by_height_prologue)) == 0)
        {
            ++out.by_height_hits;
            if (out.by_height_hits == 1)
            {
                out.by_height_try_rva = section_rva + static_cast<std::uint32_t>(i);
                out.by_height_use_rva = section_rva + static_cast<std::uint32_t>(target);
            }
            else
            {
                out.by_height_try_rva = 0;
                out.by_height_use_rva = 0;
            }
        }
    }
    return out;
}

bool installed()
{
    return g_installed.load(std::memory_order_acquire);
}

void shutdown()
{
    if (!g_enabled.exchange(false, std::memory_order_acq_rel))
        return;
    char line[256] {};
    std::snprintf(line, sizeof(line),
        "volumetric_cloud_unlock_summary installed=%d calls=%llu promoted=%llu skipped_asset=%llu",
        g_installed.load(std::memory_order_relaxed) ? 1 : 0,
        static_cast<unsigned long long>(g_calls.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_promoted.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_skipped_asset.load(std::memory_order_relaxed)));
    emit_line(line);
}

#if !defined(VOLUMETRIC_CLOUD_UNLOCK_NO_DETOURS) && defined(_WIN32)

namespace
{

using UseVolumetricCloudFn = void (*)(void *self, std::uint8_t use);
UseVolumetricCloudFn g_orig_switcher_use = nullptr;
UseVolumetricCloudFn g_orig_by_height_use = nullptr;

struct SwitcherFields
{
    bool readable;
    bool ps5_only;
    bool has_cr;
    bool has_sampler;
    bool has_mesh;
};

// SEH 护航的实例字段读取（纯 POD 局部变量，无对象析构，规避 C2712；零引擎调用）。
// 字段偏移来自 7.1Dump.cs 与 7.3.0 UseVolumetricCloud 反汇编验证：
//   Cloud_Switcher:            m_PS5Only=+0x18, m_CloudSampler=+0x20, m_MeshRenderer=+0x48, m_CloudRenderer=+0x50
//   Cloud_Switcher_ByHeight:   m_PS5Only=+0x18, m_CloudSamplerAbove=+0x20, m_CloudSamplerBelow=+0x30,
//                              m_MeshRenderer=+0x60, m_CloudRenderer=+0x68
SwitcherFields inspect_switcher_seh(const void *self, bool by_height)
{
    SwitcherFields f {};
    if (self == nullptr)
        return f;
    __try
    {
        const std::uint8_t *base = reinterpret_cast<const std::uint8_t *>(self);
        f.ps5_only = base[0x18] != 0;
        const void *sampler_a = *reinterpret_cast<const void *const *>(base + 0x20);
        const void *sampler_b = by_height
            ? *reinterpret_cast<const void *const *>(base + 0x30)
            : nullptr;
        const void *mesh = by_height
            ? *reinterpret_cast<const void *const *>(base + 0x60)
            : *reinterpret_cast<const void *const *>(base + 0x48);
        const void *cr = by_height
            ? *reinterpret_cast<const void *const *>(base + 0x68)
            : *reinterpret_cast<const void *const *>(base + 0x50);
        f.readable = true;
        f.has_sampler = (sampler_a != nullptr &&
                         *reinterpret_cast<const void *const *>(
                             reinterpret_cast<const std::uint8_t *>(sampler_a) + 0x10) != nullptr) ||
                        (sampler_b != nullptr &&
                         *reinterpret_cast<const void *const *>(
                             reinterpret_cast<const std::uint8_t *>(sampler_b) + 0x10) != nullptr);
        f.has_mesh = (mesh != nullptr &&
                      *reinterpret_cast<const void *const *>(
                          reinterpret_cast<const std::uint8_t *>(mesh) + 0x10) != nullptr);
        f.has_cr = (cr != nullptr &&
                    *reinterpret_cast<const void *const *>(
                        reinterpret_cast<const std::uint8_t *>(cr) + 0x10) != nullptr);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        f.readable = false;
    }
    return f;
}

bool find_il2cpp_section_seh(std::uint64_t exe_base, const std::uint8_t **out_ptr,
                             std::size_t *out_size, std::uint32_t *out_rva)
{
    if (exe_base == 0 || out_ptr == nullptr || out_size == nullptr || out_rva == nullptr)
        return false;
    __try
    {
        const std::uint8_t *base = reinterpret_cast<const std::uint8_t *>(exe_base);
        const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x100000)
            return false;
        const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE)
            return false;
        const unsigned short count = nt->FileHeader.NumberOfSections;
        if (count == 0 || count > 256)
            return false;
        const auto *secs = reinterpret_cast<const IMAGE_SECTION_HEADER *>(
            reinterpret_cast<const std::uint8_t *>(&nt->OptionalHeader) +
            nt->FileHeader.SizeOfOptionalHeader);
        for (unsigned short i = 0; i < count; ++i)
        {
            const IMAGE_SECTION_HEADER &s = secs[i];
            if (std::strncmp(reinterpret_cast<const char *>(s.Name), "il2cpp", 8) != 0)
                continue;
            const std::uint32_t va = s.VirtualAddress;
            std::size_t size = static_cast<std::size_t>(s.Misc.VirtualSize);
            if (size == 0 || va + size > nt->OptionalHeader.SizeOfImage)
                size = static_cast<std::size_t>(s.SizeOfRawData);
            if (size == 0)
                return false;
            *out_ptr = base + va;
            *out_size = size;
            *out_rva = va;
            return true;
        }
        return false;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

void handle_call(const char *kind, bool by_height, void *self, std::uint8_t use,
                 UseVolumetricCloudFn orig)
{
    g_calls.fetch_add(1, std::memory_order_relaxed);
    const SwitcherFields f = inspect_switcher_seh(self, by_height);
    std::uint8_t effective = use;
    if (use == 0 && f.readable && f.ps5_only)
    {
        if (f.has_cr && f.has_sampler)
        {
            effective = 1;
            g_promoted.fetch_add(1, std::memory_order_relaxed);
        }
        else
        {
            g_skipped_asset.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (g_log_count.fetch_add(1, std::memory_order_relaxed) < 64)
    {
        char line[256] {};
        std::snprintf(line, sizeof(line),
            "volumetric_cloud_unlock_call kind=%s self=0x%llX ps5_only=%d orig_use=%u effective_use=%u "
            "has_cr=%d has_sampler=%d has_mesh=%d readable=%d",
            kind != nullptr ? kind : "?",
            static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(self)),
            f.ps5_only ? 1 : 0, static_cast<unsigned>(use), static_cast<unsigned>(effective),
            f.has_cr ? 1 : 0, f.has_sampler ? 1 : 0, f.has_mesh ? 1 : 0, f.readable ? 1 : 0);
        emit_line(line);
    }
    if (orig != nullptr)
        orig(self, effective);
}

void hooked_cloud_switcher_use(void *self, std::uint8_t use)
{
    handle_call("Cloud_Switcher", false, self, use, g_orig_switcher_use);
}

void hooked_cloud_switcher_by_height_use(void *self, std::uint8_t use)
{
    handle_call("Cloud_Switcher_ByHeight", true, self, use, g_orig_by_height_use);
}

} // namespace

bool install(std::uint64_t exe_base, bool enabled, LogSink sink)
{
    g_sink.store(sink, std::memory_order_release);
    g_calls.store(0, std::memory_order_relaxed);
    g_promoted.store(0, std::memory_order_relaxed);
    g_skipped_asset.store(0, std::memory_order_relaxed);
    g_log_count.store(0, std::memory_order_relaxed);
    g_enabled.store(enabled, std::memory_order_relaxed);
    if (!enabled)
        return false;
    if (g_installed.load(std::memory_order_acquire))
        return true;
    if (exe_base == 0)
    {
        emit_line("volumetric_cloud_unlock_failed reason=zero_exe_base");
        return false;
    }
    const std::uint8_t *sec_ptr = nullptr;
    std::size_t sec_size = 0;
    std::uint32_t sec_rva = 0;
    if (!find_il2cpp_section_seh(exe_base, &sec_ptr, &sec_size, &sec_rva))
    {
        emit_line("volumetric_cloud_unlock_failed reason=no_il2cpp_section");
        return false;
    }
    const Targets targets = find_targets(sec_ptr, sec_size, sec_rva);
    {
        char line[256] {};
        std::snprintf(line, sizeof(line),
            "volumetric_cloud_unlock_scan switcher_hits=%u switcher_rva=0x%X "
            "by_height_hits=%u by_height_rva=0x%X",
            targets.switcher_hits, targets.switcher_use_rva,
            targets.by_height_hits, targets.by_height_use_rva);
        emit_line(line);
    }
    if (targets.switcher_use_rva == 0 && targets.by_height_use_rva == 0)
    {
        emit_line("volumetric_cloud_unlock_failed reason=pattern_not_found");
        return false;
    }

    if (DetourTransactionBegin() != NO_ERROR)
    {
        emit_line("volumetric_cloud_unlock_failed reason=detour_begin_failed");
        return false;
    }
    if (DetourUpdateThread(GetCurrentThread()) != NO_ERROR)
    {
        DetourTransactionAbort();
        emit_line("volumetric_cloud_unlock_failed reason=detour_update_thread_failed");
        return false;
    }
    bool attach_ok = true;
    if (targets.switcher_use_rva != 0)
    {
        g_orig_switcher_use = reinterpret_cast<UseVolumetricCloudFn>(
            exe_base + targets.switcher_use_rva);
        if (DetourAttach(reinterpret_cast<PVOID *>(&g_orig_switcher_use),
                         reinterpret_cast<PVOID>(&hooked_cloud_switcher_use)) != NO_ERROR)
        {
            attach_ok = false;
        }
    }
    if (attach_ok && targets.by_height_use_rva != 0)
    {
        g_orig_by_height_use = reinterpret_cast<UseVolumetricCloudFn>(
            exe_base + targets.by_height_use_rva);
        if (DetourAttach(reinterpret_cast<PVOID *>(&g_orig_by_height_use),
                         reinterpret_cast<PVOID>(&hooked_cloud_switcher_by_height_use)) != NO_ERROR)
        {
            attach_ok = false;
        }
    }
    if (!attach_ok)
    {
        DetourTransactionAbort();
        g_orig_switcher_use = nullptr;
        g_orig_by_height_use = nullptr;
        emit_line("volumetric_cloud_unlock_failed reason=detour_attach_failed");
        return false;
    }
    if (DetourTransactionCommit() != NO_ERROR)
    {
        DetourTransactionAbort();
        g_orig_switcher_use = nullptr;
        g_orig_by_height_use = nullptr;
        emit_line("volumetric_cloud_unlock_failed reason=detour_commit_failed");
        return false;
    }

    g_installed.store(true, std::memory_order_release);
    {
        char line[256] {};
        std::snprintf(line, sizeof(line),
            "volumetric_cloud_unlock_installed switcher_va=0x%llX by_height_va=0x%llX",
            static_cast<unsigned long long>(g_orig_switcher_use != nullptr
                ? exe_base + targets.switcher_use_rva : 0),
            static_cast<unsigned long long>(g_orig_by_height_use != nullptr
                ? exe_base + targets.by_height_use_rva : 0));
        emit_line(line);
    }
    return true;
}

void uninstall()
{
    if (!g_installed.exchange(false, std::memory_order_acq_rel))
        return;
    if (DetourTransactionBegin() == NO_ERROR &&
        DetourUpdateThread(GetCurrentThread()) == NO_ERROR)
    {
        if (g_orig_switcher_use != nullptr)
        {
            DetourDetach(reinterpret_cast<PVOID *>(&g_orig_switcher_use),
                         reinterpret_cast<PVOID>(&hooked_cloud_switcher_use));
        }
        if (g_orig_by_height_use != nullptr)
        {
            DetourDetach(reinterpret_cast<PVOID *>(&g_orig_by_height_use),
                         reinterpret_cast<PVOID>(&hooked_cloud_switcher_by_height_use));
        }
        if (DetourTransactionCommit() != NO_ERROR)
            DetourTransactionAbort();
    }
    else
    {
        DetourTransactionAbort();
    }
    g_orig_switcher_use = nullptr;
    g_orig_by_height_use = nullptr;
}

#else // VOLUMETRIC_CLOUD_UNLOCK_NO_DETOURS

bool install(std::uint64_t, bool enabled, LogSink sink)
{
    g_sink.store(sink, std::memory_order_release);
    g_calls.store(0, std::memory_order_relaxed);
    g_promoted.store(0, std::memory_order_relaxed);
    g_skipped_asset.store(0, std::memory_order_relaxed);
    g_log_count.store(0, std::memory_order_relaxed);
    g_enabled.store(enabled, std::memory_order_relaxed);
    return false;
}

void uninstall()
{
}

#endif // !VOLUMETRIC_CLOUD_UNLOCK_NO_DETOURS && _WIN32

} // namespace volumetric_cloud_unlock
