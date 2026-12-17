#pragma once
// CloudProbe.h —— 体积云只读诊断探针（默认随 DX11FSRBRIDGE_CLOUD_PROBE 关闭）。
//
// 【它为什么存在】
//   原神 7.3.0 的体积云管线包含 14 个 VolumetricCloud ComputeShader Kernel
//   （DownSampleDepth / TraceCloud / ResolveCloud / BuildCheckerboardDepth1..3 /
//   ResolveCascadeCloud0..7）以及 4 个 Dynamic Sky/Cloud UpSample PixelShader
//   变体。游戏发布版 DXBC 已剔除 RDEF 符号块（实测 globalgamemanagers.assets
//   3691 个 DXBC 中仅 23 个含 RDEF），因此运行时不能靠 RDEF 名字反射，
//   必须按 FNV-1a 64 字节码哈希 + 字节码长度做精确匹配。
//
// 【纪律】
//   - 只读：只查询已绑定资源（Get* / GetDesc），永远不修改绑定、不写任何游戏状态；
//     取回的每个 COM 接口都在所有返回路径上 Release()。
//   - 例外（主动试派发，CloudProbeForceDispatch=1 时）：按下热键后临时清空 CS 绑定、
//     逐个以 1x1x1 派发已登记的体积云 CS，随后恢复原绑定；默认关闭，不改变常态行为。
//   - 热路径零锁：所有非体积云 draw / dispatch 只做 1 次 relaxed 原子读即返回。
//   - 关闭时（未定义 DX11FSRBRIDGE_CLOUD_PROBE）全部为内联空实现，出版本不产生调用与字符串。
//   - 不依赖 <d3d11.h>（只前置声明），保证 CloudProbeTest 在无 GPU / 无 D3D11 环境可编译运行。

#include <cstddef>
#include <cstdint>

struct ID3D11DeviceContext;

namespace cloud_probe
{

using LogSink = void (*)(const char *line);

enum class ShaderStage : std::uint8_t
{
    Compute = 0,
    Pixel = 1,
};

struct KnownShader
{
    std::uint8_t bit_index;
    ShaderStage stage;
    std::uint64_t fnv64;
    std::size_t bytecode_size;
    const char *name;
};

// 7.3.0 体积云 + 升采样已知着色器表（16 项，对应 14 个 Kernel + 4 个 UpSample 变体；
// 其中 ResolveCascadeCloud0/1 字节码相同共享 bit 6，ResolveCascadeCloud4/5 共享 bit 9）。
// 哈希值由 globalgamemanagers.assets 中 DXBC 字节码实算（与 Dx11FsrBridge.cpp 的 fnv1a64 同算法）。
inline constexpr KnownShader k_known_shaders[] = {
    { 0,  ShaderStage::Compute, 0xbc444177e55301b1ULL, 1280,  "DownSampleDepth"          },
    { 1,  ShaderStage::Compute, 0xe75f84eaeec442c8ULL, 33588, "TraceCloud"               },
    { 2,  ShaderStage::Compute, 0x5573533ebe8ed939ULL, 5168,  "ResolveCloud"             },
    { 3,  ShaderStage::Compute, 0xd6381c6e063bf35eULL, 1868,  "BuildCheckerboardDepth1"  },
    { 4,  ShaderStage::Compute, 0x6256fed7dd268a32ULL, 1224,  "BuildCheckerboardDepth2"  },
    { 5,  ShaderStage::Compute, 0xe91d9b25c7d9e7f5ULL, 1876,  "BuildCheckerboardDepth3"  },
    { 6,  ShaderStage::Compute, 0x9f6149396c52c030ULL, 344,   "ResolveCascadeCloud0_1"   },
    { 7,  ShaderStage::Compute, 0x2123dbd9cb7b5cbcULL, 860,   "ResolveCascadeCloud2"     },
    { 8,  ShaderStage::Compute, 0xf30cf1b4af619b4dULL, 5196,  "ResolveCascadeCloud3"     },
    { 9,  ShaderStage::Compute, 0x022a6af849c2847dULL, 4860,  "ResolveCascadeCloud4_5"   },
    { 10, ShaderStage::Compute, 0x4656a5ed037e9ca8ULL, 5416,  "ResolveCascadeCloud6"     },
    { 11, ShaderStage::Compute, 0xa85d1322430dee50ULL, 9652,  "ResolveCascadeCloud7"     },
    { 12, ShaderStage::Pixel,   0xb2ee4c789d7f2a22ULL, 896,   "CloudUpSample_0"          },
    { 13, ShaderStage::Pixel,   0x385baa2221a9d2a5ULL, 308,   "CloudUpSample_1"          },
    { 14, ShaderStage::Pixel,   0xd0cf71dd14c06dfcULL, 740,   "CloudUpSample_2"          },
    { 15, ShaderStage::Pixel,   0x10e4704704d7fe6eULL, 9584,  "CloudUpSample_3"          },
};

inline constexpr std::size_t k_known_shader_count = sizeof(k_known_shaders) / sizeof(k_known_shaders[0]);

// 已知着色器查找：同时校验 stage + fnv64 + bytecode_size（仅哈希匹配不够，
// 避免碰撞或不同字节码长度的旧版本着色器误判）。
const KnownShader *match_known_shader(ShaderStage stage, std::uint64_t fnv64, std::size_t bytecode_size);

// 只读解析 DXBC 头并仅检查 RDEF 块内是否包含体积云相关关键字。
// 发布版 DXBC 无 RDEF 时快速返回 false；对截断/畸形缓冲做边界检查不崩溃。
bool dxbc_rdef_has_cloud_keyword(const void *bytecode, std::size_t size,
                                 char *out_match, std::size_t out_cap);

// 把 32 位命中掩码格式化为逗号分隔名称（空掩码写 "none"）。
void format_mask_names(std::uint32_t mask, char *out, std::size_t out_cap);

#if !defined(DX11FSRBRIDGE_CLOUD_PROBE)
inline void configure(const wchar_t *, LogSink) {}
inline void log_startup() {}
inline bool enabled() { return false; }
inline void shutdown() {}
inline void final_shutdown() {}
inline void on_cs_created(const void *, std::uint64_t, const void *, std::size_t) {}
inline void on_ps_created(const void *, std::uint64_t, const void *, std::size_t) {}
inline void on_cs_set_shader(const void *) {}
inline void on_ps_set_shader(const void *) {}
inline void on_dispatch(ID3D11DeviceContext *, std::uint32_t, std::uint32_t, std::uint32_t) {}
inline void on_draw(ID3D11DeviceContext *, std::uint32_t, bool) {}
inline void on_present() {}
inline bool take_force_dispatch() { return false; }
inline std::size_t cs_dispatch_kernel_count() { return 0; }
inline bool cs_dispatch_kernel_at(std::size_t, void **, const char **,
                                  std::uint64_t *) { return false; }
#else

void configure(const wchar_t *ini_path, LogSink sink);
// 在 blog::init() 之后调用：把启动配置行真正写入 Dx11FsrBridge.log
// （configure 发生在 load_config 阶段，那时日志器尚未启动，直接 emit 会被丢弃）。
void log_startup();
bool enabled();
void shutdown();
// 由 atexit 的 final_shutdown() 调用：释放试派发所需的着色器 AddRef。
// 不能在 DllMain(DETACH) 里释放 COM（loader lock 下调用驱动/析构有风险）。
void final_shutdown();

void on_cs_created(const void *shader_ptr, std::uint64_t fnv64,
                   const void *bytecode, std::size_t size);
void on_ps_created(const void *shader_ptr, std::uint64_t fnv64,
                   const void *bytecode, std::size_t size);
void on_cs_set_shader(const void *shader_ptr);
void on_ps_set_shader(const void *shader_ptr);
void on_dispatch(ID3D11DeviceContext *context, std::uint32_t group_x,
                 std::uint32_t group_y, std::uint32_t group_z);
void on_draw(ID3D11DeviceContext *context, std::uint32_t count, bool indexed);
void on_present();

// ---- 主动试派发（CloudProbeForceDispatch）----
// 热键边沿在 on_present 内置位；Present 钩子在渲染线程上取走并 dispatch。
// 只对已登记的体积云 CS 做 1x1x1 线程组试调用：绑定全部置空，避免写坏游戏资源，
// 同时空常量缓冲让 kernel 的尺寸判断读到 0、直接走到提前返回。
// 日志由调用方（Dx11FsrBridge.cpp 的 cloud_probe_force_dispatch_from_swapchain）上报。
bool take_force_dispatch();
std::size_t cs_dispatch_kernel_count();
bool cs_dispatch_kernel_at(std::size_t ordinal, void **out_shader, const char **out_name,
                           std::uint64_t *out_hash);

#endif // DX11FSRBRIDGE_CLOUD_PROBE

} // namespace cloud_probe
