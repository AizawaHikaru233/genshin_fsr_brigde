#pragma once

#include <Windows.h>

#include <cstddef>
#include <cstdint>
#include <string>

using render_scale_menu_log_fn = void (*)(const std::string &message);
using render_scale_menu_rva_provider_fn = std::uint32_t (*)();

// 2026-12-16（跨版本语义适配）：语义特征定位输出，供离线 C++ 探针与运行时共用。
struct SemanticMenuTargets
{
    std::uint32_t build_rva = 0;
    std::uint32_t update_rva = 0;
    std::uint32_t get_text_rva = 0;
    std::size_t scale_offset = 0;
};

bool detect_render_scale_menu_targets(HMODULE game_module, std::uint32_t fsr2_render_rva,
                                      SemanticMenuTargets &out);

// Starts the Genshin render-scale menu integration on a worker thread.
// Safe to call more than once; only the first call starts the module.
// enabled=false（ini [Dx11FsrBridge] RenderScaleMenu=0）时不启动任何工作线程，
// 游戏保持原生渲染精度档位与行为。
void initialize_render_scale_menu(HMODULE bridge_module, render_scale_menu_log_fn log_callback,
                                  bool enabled,
                                  render_scale_menu_rva_provider_fn fsr2_render_rva_provider = nullptr);

// 2026-12-16（生命周期安全）：DLL_PROCESS_DETACH 时无锁通知后台线程退出，避免 UAF。
void request_render_scale_menu_shutdown();
