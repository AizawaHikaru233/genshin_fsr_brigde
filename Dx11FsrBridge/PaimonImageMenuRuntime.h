#pragma once

#include <Windows.h>

#include <cstdint>
#include <string>

// 派蒙「图像」菜单运行时扩展：在游戏原生图像页的帧率/抗锯齿下拉里追加选项，
// 并把选择同步到上游 bridge 的控制器（FpsUnlocker / OptiScaler）。
//
// 门控：总开关 PaimonImageMenu + 子开关 PaimonFpsMenu / PaimonAaMenu。
// 所有定位都基于当前游戏版本（7.3.0）的固定 RVA；序言/入口字节不符时整项关闭，
// 不盲目挂钩（避免跨版本误伤游戏）。
using paimon_image_menu_log_fn = void (*)(const std::string &message);

void initialize_paimon_image_menu(HMODULE bridge_module, paimon_image_menu_log_fn log_callback,
                                  bool enabled, bool fps_menu, bool aa_menu, bool reshade_menu);

// DllMain(DLL_PROCESS_DETACH) 调用：只置退出标志，不做 I/O（loader lock 纪律）。
void request_paimon_image_menu_shutdown();

// 派蒙 AA 菜单当前要求桥使用的后端：0 = 未启用/未知，1 = Native（FFX12），2 = NGX。
// 供 Ffx12Backend=auto 的首次落位使用：AA=FSR 4/SMAA 时不要让 auto 按显卡型号选成 NGX。
int paimon_aa_backend_preference();

// DLL 卸载（DLL_PROCESS_DETACH 且 lpReserved == nullptr）时摘掉本模块的 Detours 钩子；
// 进程终止路径不需要调用（与主桥其余钩子的处置一致）。
void detach_paimon_image_menu_hooks();

// 当前 GPU/后端可用的抗锯齿选项位图（由主桥实现）：1=SMAA，2=DLSS，4=FSR 4（原生），
// 8=FSR 4 INT8，16=XeSS。位为 0 的选项不应显示在派蒙 AA 下拉中。
std::uint32_t paimon_aa_capability_mask();
