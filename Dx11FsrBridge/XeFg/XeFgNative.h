#pragma once

// XeFgNative.h —— 原生内置 XeFG（dlssg-to-xefg）进程内提供者接口。
// 直接编译进 Dx11FsrBridge.dll，无需外部 sl.interposer.dll 或任何占位 DLL。

#include "XeFgConfig.h"

#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
#include <sl.h>
#include <sl_consts.h>
#include <sl_core_types.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>
#endif

#include <cstdint>
#include <string>

namespace xefg_native
{

using LogFn = void (*)(int level, const char *msg);

void set_config(const Config &cfg);
Config get_config();
void set_log_callback(LogFn fn) noexcept;
void set_antilag2_max_fps(std::uint32_t max_fps) noexcept;
void set_soft_low_latency(bool enabled) noexcept;
void set_low_latency_boost(bool boost) noexcept;
void sleep_soft_cap_if_active() noexcept;
void mark_process_exiting() noexcept;
void detach_on_process_exit() noexcept;

// 探测 dlssg_to_xefg_intel_is_better.dll 与 libxess_fg.dll 是否就绪（支持中文路径）。
// 优先搜索 Config::dll_dir -> <BridgeDir>\XeFG -> <BridgeDir>\Streamline -> <BridgeDir>；
// libxess_fg.dll 若同目录缺失则自动复用 <PayloadDir>\OptiScaler\libxess_fg.dll。
bool check_runtime_files(std::wstring &out_dll_dir, std::wstring &out_xess_path);

// 运行期状态查询（供 BridgeOsd 顶栏/低延迟/浮窗原生展示）。
std::string active_mode_label();
int active_low_latency_kind() noexcept; // 0=Off, 1=Anti-Lag 2, 2=NVIDIA Reflex, 3=Soft LL (XeFG), 4=Soft Cap (XeFG)
bool is_reflex_boost_active() noexcept;
bool is_swapchain_active() noexcept;
// 查询当前 XeFG 配置及上游环境变量下是否需要捕获 DLSSG.HUDLess（无锁原子读取，默认 true）。
bool needs_hudless() noexcept;

#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)
// 进程内直连 Streamline 11 核心接口（与 NgxDlssG::SlCoreFns 签名严格 1:1 对齐）。
sl::Result sl_init(const sl::Preferences &pref, std::uint64_t sdk_version);
sl::Result sl_shutdown();
sl::Result sl_is_feature_supported(sl::Feature feature, const sl::AdapterInfo &adapter_info);
sl::Result sl_get_feature_function(sl::Feature feature, const char *function_name, void *&function);
sl::Result sl_set_d3d_device(void *d3d_device);
sl::Result sl_upgrade_interface(void **base_interface);
sl::Result sl_get_native_interface(void *proxy_interface, void **base_interface);
sl::Result sl_get_new_frame_token(sl::FrameToken *&token, const std::uint32_t *frame_index);
sl::Result sl_set_tag_for_frame(const sl::FrameToken &frame, const sl::ViewportHandle &viewport,
                                const sl::ResourceTag *resources, std::uint32_t num_resources,
                                sl::CommandBuffer *cmd_buffer);
sl::Result sl_set_constants(const sl::Constants &values, const sl::FrameToken &frame,
                            const sl::ViewportHandle &viewport);
sl::Result sl_free_resources(sl::Feature feature, const sl::ViewportHandle &viewport);
#endif

} // namespace xefg_native
