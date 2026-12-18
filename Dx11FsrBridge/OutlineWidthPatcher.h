#pragma once

// OutlineWidthPatcher.h —— 角色描边 Vertex Shader 一次性 DXBC 修补器（纯标准库、零 D3D/NGX/全局状态）。
//
// 为什么在 CreateVertexShader 阶段做一次性字节码修补，而不是运行时改 Constant Buffer：
//   实机抓取的 57 个角色描边 VS 均将描边宽度基准与视角系数硬编码为 SM5 立即数，
//   且同一 VS 内同时输出 Color 与 MotionVector 的外扩顶点位置；在创建期同步缩放
//   这组立即数，可在零 Draw/帧热路径开销下按倍率加粗描边，同时保持 MV 一致无拖影。

#include <cstddef>
#include <cstdint>
#include <vector>

namespace outline_patcher
{

inline constexpr float k_min_scale = 0.25f;
inline constexpr float k_max_scale = 4.0f;
inline constexpr float k_min_z_offset_scale = 0.25f;
inline constexpr float k_max_z_offset_scale = 8.0f;
inline constexpr float k_auto_ref_height = 1080.0f;

struct PatchResult
{
    bool patched = false;
    std::size_t patched_constants = 0;
    std::size_t patched_z_constants = 0;
};

struct ResolvedScales
{
    float width_scale = 1.0f;
    float z_offset_scale = 1.0f;
};

// 校验倍率是否有限且在允许区间 [0.25, 4.0] 内。
bool is_valid_scale(float scale) noexcept;

// 仅当倍率有效且偏离 1.0 超过阈值时才激活钩子与修补（1.0 保持零开销透传）。
bool is_scale_active(float scale) noexcept;

// 校验 Z 偏移倍率是否有限且在允许区间 [0.25, 8.0] 内。
bool is_valid_z_offset_scale(float scale) noexcept;

// 仅当 Z 偏移倍率有效且偏离 1.0 超过阈值时才激活 Z 偏移常量修补。
bool is_z_offset_scale_active(float scale) noexcept;

// 只要宽度或 Z 偏移任一倍率处于激活状态，就需要挂载 CreateVertexShader 钩子。
bool is_any_scale_active(float width_scale, float z_offset_scale) noexcept;

// 根据当前显示高度自适应计算描边宽度倍率（基准 1080p=1.0，<=1080p 保持 1.0，上限 k_max_scale）。
float resolve_auto_width_scale(std::uint32_t display_height) noexcept;

// 根据有效宽度倍率自适应计算配套 Z 偏移倍率（<=1.0 保持 1.0，否则 1 + 2*(w - 1)，上限 k_max_z_offset_scale）。
float resolve_auto_z_offset_scale(float effective_width_scale) noexcept;

// 解析最终生效的 (width_scale, z_offset_scale)。
ResolvedScales resolve_effective_scales(
    bool width_auto,
    float manual_width_scale,
    bool z_auto,
    float manual_z_scale,
    std::uint32_t display_height) noexcept;

// 判断启动期是否需要挂载 CreateVertexShader 钩子（纯 Release 下 width=1.0 且 z=auto 时返回 false）。
bool should_install_vs_hook(
    bool width_auto,
    float manual_width_scale,
    bool z_auto,
    float manual_z_scale) noexcept;

// 计算 DXBC 文件头 [4..19] 的 16 字节定制 MD5 校验和（输入为完整 DXBC，摘要范围 [20..size)）。
void compute_dxbc_checksum(const std::uint8_t *dxbc, std::size_t size, std::uint8_t out_hash[16]) noexcept;

// 尝试识别并修补角色描边 VS 字节码：未命中指纹或遇到任何结构异常时 fail-open 返回 {false, 0, 0}。
PatchResult try_patch_vertex_shader(
    const void *bytecode,
    std::size_t bytecode_len,
    float scale,
    std::vector<std::uint8_t> &out_patched,
    float z_offset_scale = 1.0f) noexcept;

} // namespace outline_patcher
