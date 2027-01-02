#pragma once
// 2027-01-02（Issue #58）：最小仅诊断 Shader Dump 探针（仅诊断构型）。
//
// 设计约束：
//   - 全模块包裹在 DX11FSRBRIDGE_ENABLE_DIAGNOSTICS 内；发布构型零符号、零代码、零开销。
//   - 仅当 DLL 同目录存在合法 ResearchShaderDump.ini（[ShaderDump] 段）时武装。
//   - 未武装快返为单次 acquire 原子读；命中时短锁去重、锁外原子写盘（.tmp.<tid> -> MoveFileExW）。
//   - DLL_PROCESS_DETACH 仅调用 mark_detached() 置原子位，不取锁、不分配、不做 I/O。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

namespace research_shader_dump
{

inline constexpr std::size_t kMaxHashes = 64;
inline constexpr std::size_t kSidecarValueBufferWChars = 4096;

struct ArmResult
{
    bool armed = false;
    std::size_t hash_count = 0;
    std::wstring output_dir;
    std::string reason;
};

ArmResult arm_from_sidecar(const std::filesystem::path &sidecar_path) noexcept;
bool is_armed() noexcept;
bool wants_cs_hook() noexcept;
bool maybe_dump_once(const char *stage,
                     std::uint64_t hash,
                     const void *bytecode,
                     std::size_t size) noexcept;
void mark_detached() noexcept;

#if defined(RESEARCH_SHADER_DUMP_TEST)
void reset_for_test() noexcept;
#endif

} // namespace research_shader_dump

#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS
