#pragma once

#include <Windows.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

using render_scale_menu_log_fn = void (*)(const std::string &message);
using render_scale_menu_rva_provider_fn = std::uint32_t (*)();

// 2026-12-19（方案 B）：渲染精度菜单 9 槽默认档位（0.5~2.0；游戏原生 9 档改为由桥覆写）。
// 为什么把默认档位放到头文件：Dx11FsrBridge.cpp 的 load_config 在解析 RenderScaleScales 键
// 失败/留空时要回退到这里，避免两处各自硬编码一份数字。
inline constexpr std::array<float, 9> k_default_render_scales {
    0.5f, 0.6f, 0.7f, 0.8f, 0.9f, 1.0f, 1.2f, 1.5f, 2.0f
};

// 解析 ini 的 RenderScaleScales 键（逗号分隔、恰好 9 项、每项有限且在 [0.2, 2.0]）。
// 失败时绝不改写 out；成功时写入 out 并返回 true。
bool parse_render_scale_scales(const std::wstring &raw, std::array<float, 9> &out);
// 与 parse_render_scale_scales 对称的格式化：四舍五入到 3 位小数、去尾零但至少保留 1 位小数。
std::wstring format_render_scale_label(float scale);

// 2026-12-16（跨版本语义适配）：语义特征定位输出，供离线 C++ 探针与运行时共用。
struct SemanticMenuTargets
{
    std::uint32_t build_rva = 0;
    std::uint32_t update_rva = 0;
    std::uint32_t get_text_rva = 0;
    // 2027-01-01（Issue #52）：引擎 ApplyRenderScale 入口 RVA；未唯一命中时为 0（fail-open 走菜单兜底）。
    std::uint32_t apply_rva = 0;
    std::size_t scale_offset = 0;
};

bool detect_render_scale_menu_targets(HMODULE game_module, std::uint32_t fb_render_rva,
                                      SemanticMenuTargets &out);

// Starts the Genshin render-scale menu integration on a worker thread.
// Safe to call more than once; only the first call starts the module.
// enabled=false（ini [Dx11FsrBridge] RenderScaleMenu=0）时不启动任何工作线程，
// 游戏保持原生渲染精度档位与行为。
void initialize_render_scale_menu(HMODULE bridge_module, render_scale_menu_log_fn log_callback,
                                  bool enabled,
                                  render_scale_menu_rva_provider_fn fb_render_rva_provider = nullptr,
                                  const std::array<float, 9> *custom_scales = nullptr);

// 2026-12-16（生命周期安全）：DLL_PROCESS_DETACH 时无锁通知后台线程退出，避免 UAF。
void request_render_scale_menu_shutdown();
