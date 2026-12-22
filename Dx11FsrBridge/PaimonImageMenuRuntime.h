#pragma once

#include <Windows.h>

#include <cstdint>
#include <string>

// 派蒙「图像」菜单运行时扩展：在游戏原生图像页的帧率/抗锯齿下拉里追加选项。
// 帧率同步到 FpsUnlocker；AA 由桥自带 FFX12 / NGX 后端与 OptiScaler（仅在加载时）
// 共同承担，OptiScaler 缺席时 DLSS(NGX) 与原生 FSR 4(FFX) 仍可用。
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

// 当前 GPU/后端可用的抗锯齿选项位图（由主桥实现）：1=SMAA，2=DLSS，4=FSR（桥 FFX，总是可用），
// 8=FSR 4 INT8，16=XeSS。位为 0 的选项不应显示在派蒙 AA 下拉中。
std::uint32_t paimon_aa_capability_mask();

// 桥 FFX 原生超分选项的显示名：按 FFX SDK 实际匹配版本返回 FSR 4 / FSR 3 / FSR 2 / FSR。
const wchar_t *paimon_aa_fsr_label();

// 启动阶段（OptiScaler 读取 OptiScaler.ini 之前）的能力预判位图：用 best-effort DXGI 适配器
// 探测 + OptiScaler 运行时文件，FFX 实际版本尚未就绪时按厂商保守处理。
// 返回 0 = 适配器无法确认；调用方跳过归一化（OptiScaler 未加载且保存项依赖它时回退 SMAA）。
std::uint32_t paimon_aa_startup_capability_mask();

// 桥的 OptiScaler 输出定向覆盖：-2 = 不覆盖（照旧读 ini）；-1 = Fsr/无 jitter 夹紧；
// 0/1/2/3 = DLSS/FSR 4/FSR 4 INT8/XeSS。
//  - OptiScaler 未加载时：DLSS 直连 NGX、FSR 4 原生走 FFX，定向跟随桥当前 AA 模式；
//  - OptiScaler 已加载且目标依赖它但与其启动加载模式不同：定向跟随实际加载模式，直到重启。
int paimon_aa_bridge_output_override();
