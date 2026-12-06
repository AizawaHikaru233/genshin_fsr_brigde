#pragma once
// 2026-12-04（阶段 6-3a）：GPU 侧拷贝计时段从 NgxBackend.cpp 外移到独立 TU。
// 为什么外移：这 372 行只在诊断构型参与编译，却挤在主 TU 里（T-19 之类按行/按块的判据都要绕开它）。
// 为什么不是「删掉」：它是排查零拷贝收益的唯一 GPU 侧口径（CPU 侧 qpc_us 量的是提交开销）。
// ★ 本头在 release 构型里**不声明任何东西** ⇒ 调用点必须留在 #if 内。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)

#include <d3d11.h>
#include <cstdint>
#include "BridgeLogger.h"

namespace ngxdiag
{
using LogCoreFn  = void (*)(blog::Level, const wchar_t *, ...);
using LogErrorFn = void (*)(const wchar_t *, ...);

// 设备创建成功后绑一次（设备丢失后由 copy_gpu_on_device_lost 清空，下次创建再绑）。
void copy_gpu_bind(ID3D11Device *dev, LogCoreFn core, LogErrorFn err);
void copy_gpu_on_device_lost();
// 2026-12-06（M-5b）：进程终止期无锁 Detach 全部诊断静态 ComPtr（由 ngx::detach_on_process_exit 调用）。
void copy_gpu_detach_on_process_exit() noexcept;

// 输入侧 / 输出侧各一套（原实现用 g_copy_gpu_in / g_copy_gpu_out 两个全局，现由本 TU 私有持有）。
void copy_gpu_begin_input(ID3D11DeviceContext *ctx);
void copy_gpu_end_input(ID3D11DeviceContext *ctx);
void copy_gpu_skip_input();
void copy_gpu_begin_output(ID3D11DeviceContext *ctx);
void copy_gpu_end_output(ID3D11DeviceContext *ctx);
void copy_gpu_skip_output();
void copy_gpu_log(std::uint64_t frame_count);

void diag_zc_probe_output_uav(ID3D11DeviceContext *ctx, ID3D11Texture2D *tex,
                              std::uint64_t instance_key);
}
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS
