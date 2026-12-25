#pragma once

// SamplerMipBias.h —— 自适应负 MipLODBias 与强制各向异性过滤（默认双关：FbMipLodBias=off / FbForceAnisotropy=0）。
//
// 为什么需要独立模块：
//   - 超分（<1.0）下游戏按低渲染分辨率选择贴图 Mip 层，导致地面/服饰/草地偏软；
//     部分材质斜视角各向异性过滤不足。
//   - 纯函数层（配置解析、采样器分类/改写、自适应几何补偿与 0.125 量化）零运行期依赖，
//     可直接用 SamplerMipBiasTest 在无 GPU / 无 Detours 下完整验证。
//   - 运行期层（SamplerRecord 私有数据挂接、2048 槽 seqlock 快表、退出防死锁）仅在未定义
//     SAMPLER_MIP_BIAS_NO_RUNTIME 时编译。

#include <d3d11.h>

#include <cstddef>
#include <cstdint>

namespace sampler_mip_bias
{

using LogSink = void (*)(const char *line);

enum class BiasMode : std::uint8_t
{
    Off = 0,
    Auto = 1,
    Manual = 2,
};

struct Config
{
    BiasMode bias_mode = BiasMode::Off;
    float manual_bias = 0.0f;
    std::uint32_t force_anisotropy = 0; // 0 = 关闭；2..16 = 启用
};

inline constexpr std::uint32_t k_bucket_count = 25; // 步长 0.125，覆盖 0.000..-3.000
inline constexpr float k_bucket_step = 0.125f;
inline constexpr float k_min_manual_bias = -3.0f;
inline constexpr float k_min_auto_bias = -2.0f;
inline constexpr std::uint32_t k_min_anisotropy = 1;
inline constexpr std::uint32_t k_max_anisotropy = 16;

struct BiasParseResult
{
    bool ok;
    BiasMode mode;
    float manual_bias;
};

struct AnisoParseResult
{
    bool ok;
    std::uint32_t value;
};

struct ClassifyRewriteResult
{
    bool eligible;
    bool modified;
    D3D11_SAMPLER_DESC desc;
};

// 解析 FbMipLodBias 字符串（接受 off / 0 / 0.0 / +0.0 / -0.0 / auto / 严格十进制负浮点数 [-3.0, 0.0)）。
// 缓冲截断（count >= buf_cap - 1）、空串、正数、超范围、科学计数法、NaN/Inf、尾随垃圾一律返回 ok=false。
BiasParseResult parse_mip_lod_bias(
    const wchar_t *buf, std::size_t count, std::size_t buf_cap) noexcept;

// 解析 FbForceAnisotropy 字符串（严格纯十进制无符号整数：0/1 关闭，2..16 开启）。
// 不用 GetPrivateProfileIntW，防止 0x/0b/负数回绕与尾随垃圾静默通过。
AnisoParseResult parse_force_anisotropy(
    const wchar_t *buf, std::size_t count, std::size_t buf_cap) noexcept;

// 0.125 步进量化：0 表示无偏移，1..24 对应 -0.125..-3.000。
std::uint32_t quantize_bias_bucket(float bias) noexcept;
float bucket_to_bias(std::uint32_t bucket) noexcept;

// 自适应几何补偿：clamp(log2(min(rw/dw, rh/dh)), -2.0, 0.0)；任一尺寸为 0 或 >=1.0 时返回 0.0f。
float compute_auto_bias(
    std::uint32_t render_w, std::uint32_t render_h,
    std::uint32_t display_w, std::uint32_t display_h) noexcept;

// 采样器分类与纯改写（无副作用）。
bool is_sampler_eligible(const D3D11_SAMPLER_DESC &desc) noexcept;
bool rewrite_sampler_for_create(
    const D3D11_SAMPLER_DESC &orig, std::uint32_t cfg_aniso, D3D11_SAMPLER_DESC &out_desc) noexcept;
bool rewrite_sampler_for_bias(
    const D3D11_SAMPLER_DESC &orig, float target_bias, D3D11_SAMPLER_DESC &out_desc) noexcept;
ClassifyRewriteResult classify_and_rewrite_sampler(
    const D3D11_SAMPLER_DESC &orig, std::uint32_t cfg_aniso, float target_bias) noexcept;

#if !defined(SAMPLER_MIP_BIAS_NO_RUNTIME)

using CreateSamplerStateFn = HRESULT(STDMETHODCALLTYPE *)(
    ID3D11Device *, const D3D11_SAMPLER_DESC *, ID3D11SamplerState **);
using PsSetSamplersFn = void(STDMETHODCALLTYPE *)(
    ID3D11DeviceContext *, UINT, UINT, ID3D11SamplerState *const *);

void configure(const Config &cfg, LogSink sink) noexcept;
bool need_create_sampler_hook() noexcept;
bool need_ps_set_samplers_hook() noexcept;

// 在 ffx::dispatch 成功后调用；仅当量化桶变化时输出 1 行日志。
void on_resolution(
    std::uint32_t render_w, std::uint32_t render_h,
    std::uint32_t display_w, std::uint32_t display_h) noexcept;

HRESULT on_create_sampler_state(
    ID3D11Device *device,
    const D3D11_SAMPLER_DESC *desc,
    ID3D11SamplerState **sampler_state,
    CreateSamplerStateFn orig_fn) noexcept;

void on_ps_set_samplers(
    ID3D11DeviceContext *context,
    UINT start_slot,
    UINT count,
    ID3D11SamplerState *const *samplers,
    PsSetSamplersFn orig_fn) noexcept;

// DLL_PROCESS_DETACH 期间调用：遵循 loader-lock 纪律，先置退出旗标再用 try_lock 仅剥离变体指针。
void detach_on_process_exit() noexcept;

#endif // !defined(SAMPLER_MIP_BIAS_NO_RUNTIME)

} // namespace sampler_mip_bias
