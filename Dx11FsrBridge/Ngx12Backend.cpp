// Ngx12Backend.cpp —— D3D12 NGX（DLSS Super Resolution）后端，共享 D3D12SwapChainProxy 的 ID3D12Device。
//
// 2026-12-20：
//   1) 在共享 native_d12 上运行 NVSDK_NGX_D3D12_* 超分，与 Streamline DLSS-G 共用同一 D3D12
//      设备；OptiScaler 同时识别 DLSSFeatureDx12 + DX12 SwapChain，消除 D3D11 路径下
//      GpuTime_Dx11 跨 API 命令队列崩溃。
//   2) D3D11 侧复用 NgxShaders（深度提取 / 运动解码 / PQ 解码 / 下采样 / PQ 编码）与 0x802
//      共享纹理池 + 单向共享围栏，D3D12 侧直接 OpenSharedHandle 喂给 NGX D3D12。
//   3) 与 NgxBackend.cpp / NgxParamGuard.h / NgxParamSpec.h 完全隔离：本 TU 自带 POD-only SEH
//      包装，不改动既有 D3D11 后端的守卫与账本基线。
//   4) 运行期 ABI 与资源约束（2026-12-20 实测，RTX 4070 SUPER）：
//      - 10 个 NVSDK_NGX_D3D12_* 导出绑定成功，Init_Ext / GetCapabilityParameters / CreateFeature /
//        EvaluateFeature 成功，D3D12 Debug Layer 0 error / 0 warning；
//      - D3D11 0x802 共享池在 HDR FP16(10) 与 SDR R10G10B10A2(24) 下往返像素一致；
//      - Streamline slSetD3DDevice 先于 Init_Ext 调用、PathListInfo 包含 NVIDIA\DLSS 与
//        NVIDIA\Streamline 双目录；退出时先释放 NGX/DLSS-G 特征对象，在 D3D12 设备/交换链
//        仍存活时调用 slShutdown()，最后再释放 D3D12 设备/交换链，且不调 Shutdown1。

#include "Ngx12Backend.h"

#if defined(DX11FSRBRIDGE_ENABLE_NGX)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>
#include <tlhelp32.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <limits>
#include <mutex>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#pragma comment(lib, "advapi32.lib")

#include "BridgeLogger.h"
#include "FfxBackend.h"
#include "MvPrecisionUpgrade.h"
#include "NgxBackend.h"
#include "NgxDepthSrvFmt.h"
#include "NgxFeatureGate.h"
#include "NgxParamMap.h"
#include "NgxProviderPick.h"
#include "NgxDlssG.h"
#include "NgxShaders.h"
#include "third_party/ngx/nvsdk_ngx_params.h"

namespace ngx12
{
namespace
{

using Microsoft::WRL::ComPtr;

// NgxLogLevel 档位换算：NgxLogLevel 1=Error/Warn，2=Info，3=Debug/Trace，0=全关。
// blog::Level 的数值刻度（Error=1/Warn=2/Info=3/Debug=4/Trace=5）与 NgxLogLevel 不同，
// 必须先换算再比较，否则 NgxLogLevel=2 时会误杀 Info 行、NgxLogLevel=1 时会漏放 Info 行。
int g_log_level = 1;

int ngx_level_of(blog::Level lv) noexcept
{
    switch (lv)
    {
    case blog::Level::Error:
    case blog::Level::Warn:
        return 1;
    case blog::Level::Info:
        return 2;
    case blog::Level::Debug:
    case blog::Level::Trace:
        return 3;
    default:
        return 0;
    }
}

// ============================================================================
// 日志（低频；热路径仅首 4 帧与每 1024 帧一次）
// ============================================================================
void log_line(blog::Level lv, const std::string &msg) noexcept
{
    if (g_log_level <= 0)
        return;
    const int req = ngx_level_of(lv);
    if (req <= 0 || req > g_log_level)
        return;
    if (!blog::enabled(lv, blog::cat::upscale))
        return;
    blog::write(lv, blog::cat::upscale, msg);
}

// 一次性生命周期里程碑（init ok=1 / create_feature ok=1 / external_d12 attached）：
// NgxLogLevel 默认档位为 1（仅 Error/Warn），Info 级需 2 档才放行；这些一次性事件是日志
// 取证的关键里程碑，按 Error 级（档位 1）放行以保证默认配置下可见，周期性的 eval ok=1
// 仍走 Info 级（NgxLogLevel >= 2 才输出），避免刷屏。
void log_lifecycle(const std::string &msg) noexcept
{
    log_line(blog::Level::Error, msg);
}

// 计数闸门：热路径持久失败分支在构造日志字符串之前先过此闸门，避免每帧分配与刷屏。
bool allow_throttled_log(std::atomic<std::uint32_t> &counter) noexcept
{
    const std::uint32_t n = counter.fetch_add(1, std::memory_order_relaxed) + 1;
    return n <= 4u || (n % 1024u) == 0u;
}

std::string hex32(std::uint32_t v)
{
    char buf[16] {};
    std::snprintf(buf, sizeof(buf), "0x%08X", v);
    return std::string(buf);
}

// 2026-12-20：NgxShaders 日志回调转发。此前调用方丢弃 fmt 并固定记 shader_error，
// 导致 reactive_variant 选型信息被误报为 Error；按消息内容区分 Info/Error 并限流，
// 其中 Info 仍受 g_log_level >= 2 约束。
void ngx12_shader_log_cb(const wchar_t *fmt, ...)
{
    if (fmt == nullptr)
        return;
    wchar_t wbuf[512] {};
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(wbuf, _countof(wbuf), _TRUNCATE, fmt, args);
    va_end(args);
    // reactive_variant 是选型信息，不是失败；按内容区分 Info/Error，避免误报。
    const bool is_info = wcsstr(wbuf, L"reactive_variant") != nullptr &&
                         wcsstr(wbuf, L"fail") == nullptr;
    static std::atomic<std::uint32_t> s_shader_log_count { 0 };
    if (!allow_throttled_log(s_shader_log_count))
        return;
    char nbuf[1536] {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, nbuf,
                                      static_cast<int>(sizeof(nbuf)), nullptr, nullptr);
    if (n <= 0)
        return;
    log_line(is_info ? blog::Level::Info : blog::Level::Error,
             std::string(nbuf, static_cast<std::size_t>(n - 1)));
}

// ============================================================================
// NVSDK_NGX_D3D12_* 函数指针表（10 入口，运行期动态绑定，不链 .lib）
// ============================================================================
using PFN_NGX12_Init_Ext = NVSDK_NGX_Result (NVSDK_CONV *)(
    unsigned long long, const wchar_t *, ID3D12Device *, NVSDK_NGX_Version,
    const NVSDK_NGX_FeatureCommonInfo *);
using PFN_NGX12_GetCapabilityParameters = NVSDK_NGX_Result (NVSDK_CONV *)(NVSDK_NGX_Parameter **);
using PFN_NGX12_AllocateParameters = NVSDK_NGX_Result (NVSDK_CONV *)(NVSDK_NGX_Parameter **);
using PFN_NGX12_DestroyParameters = NVSDK_NGX_Result (NVSDK_CONV *)(NVSDK_NGX_Parameter *);
using PFN_NGX12_GetScratchBufferSize = NVSDK_NGX_Result (NVSDK_CONV *)(
    NVSDK_NGX_Feature, const NVSDK_NGX_Parameter *, std::size_t *);
using PFN_NGX12_CreateFeature = NVSDK_NGX_Result (NVSDK_CONV *)(
    ID3D12GraphicsCommandList *, NVSDK_NGX_Feature, NVSDK_NGX_Parameter *, NVSDK_NGX_Handle **);
using PFN_NGX12_ReleaseFeature = NVSDK_NGX_Result (NVSDK_CONV *)(NVSDK_NGX_Handle *);
using PFN_NGX12_EvaluateFeature = NVSDK_NGX_Result (NVSDK_CONV *)(
    ID3D12GraphicsCommandList *, const NVSDK_NGX_Handle *, const NVSDK_NGX_Parameter *,
    PFN_NVSDK_NGX_ProgressCallback);
using PFN_NGX12_Shutdown1 = NVSDK_NGX_Result (NVSDK_CONV *)(ID3D12Device *);
using PFN_NGX12_GetFeatureRequirements = NVSDK_NGX_Result (NVSDK_CONV *)(
    IDXGIAdapter *, const NVSDK_NGX_FeatureDiscoveryInfo *, NVSDK_NGX_FeatureRequirement *);

struct Ngx12Entries
{
    PFN_NGX12_Init_Ext init_ext = nullptr;
    PFN_NGX12_GetCapabilityParameters get_caps = nullptr;
    PFN_NGX12_AllocateParameters alloc = nullptr;
    PFN_NGX12_DestroyParameters destroy = nullptr;
    PFN_NGX12_GetScratchBufferSize scratch = nullptr;
    PFN_NGX12_CreateFeature create = nullptr;
    PFN_NGX12_ReleaseFeature release = nullptr;
    PFN_NGX12_EvaluateFeature eval = nullptr;
    PFN_NGX12_Shutdown1 shutdown1 = nullptr;
    PFN_NGX12_GetFeatureRequirements req = nullptr;
};

// ============================================================================
// POD-only SEH 守卫（不依赖 std::string/ComPtr，避免 MSVC C2712）
// ============================================================================
__declspec(noinline) NVSDK_NGX_Result guarded_init_ext(
    PFN_NGX12_Init_Ext fn, unsigned long long app_id, const wchar_t *appdata,
    ID3D12Device *dev, NVSDK_NGX_Version ver, const NVSDK_NGX_FeatureCommonInfo *fc,
    unsigned long *crash_ex) noexcept
{
    if (crash_ex != nullptr)
        *crash_ex = 0;
    if (fn == nullptr)
        return NVSDK_NGX_Result_Fail;
    __try
    {
        return fn(app_id, appdata, dev, ver, fc);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_ex != nullptr)
            *crash_ex = static_cast<unsigned long>(GetExceptionCode());
        return NVSDK_NGX_Result_Fail;
    }
}

__declspec(noinline) NVSDK_NGX_Result guarded_get_caps(
    PFN_NGX12_GetCapabilityParameters fn, NVSDK_NGX_Parameter **out,
    unsigned long *crash_ex) noexcept
{
    if (crash_ex != nullptr)
        *crash_ex = 0;
    if (fn == nullptr || out == nullptr)
        return NVSDK_NGX_Result_Fail;
    __try
    {
        return fn(out);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_ex != nullptr)
            *crash_ex = static_cast<unsigned long>(GetExceptionCode());
        return NVSDK_NGX_Result_Fail;
    }
}

__declspec(noinline) NVSDK_NGX_Result guarded_alloc_params(
    PFN_NGX12_AllocateParameters fn, NVSDK_NGX_Parameter **out,
    unsigned long *crash_ex) noexcept
{
    if (crash_ex != nullptr)
        *crash_ex = 0;
    if (fn == nullptr || out == nullptr)
        return NVSDK_NGX_Result_Fail;
    __try
    {
        return fn(out);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_ex != nullptr)
            *crash_ex = static_cast<unsigned long>(GetExceptionCode());
        return NVSDK_NGX_Result_Fail;
    }
}

__declspec(noinline) NVSDK_NGX_Result guarded_destroy_params(
    PFN_NGX12_DestroyParameters fn, NVSDK_NGX_Parameter *p, unsigned long *crash_ex) noexcept
{
    if (crash_ex != nullptr)
        *crash_ex = 0;
    if (fn == nullptr || p == nullptr)
        return NVSDK_NGX_Result_Fail;
    __try
    {
        return fn(p);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_ex != nullptr)
            *crash_ex = static_cast<unsigned long>(GetExceptionCode());
        return NVSDK_NGX_Result_Fail;
    }
}

__declspec(noinline) NVSDK_NGX_Result guarded_get_scratch(
    PFN_NGX12_GetScratchBufferSize fn, NVSDK_NGX_Feature feat, const NVSDK_NGX_Parameter *p,
    std::size_t *out, unsigned long *crash_ex) noexcept
{
    if (crash_ex != nullptr)
        *crash_ex = 0;
    if (fn == nullptr || out == nullptr)
        return NVSDK_NGX_Result_Fail;
    __try
    {
        return fn(feat, p, out);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_ex != nullptr)
            *crash_ex = static_cast<unsigned long>(GetExceptionCode());
        return NVSDK_NGX_Result_Fail;
    }
}

__declspec(noinline) NVSDK_NGX_Result guarded_create_feature(
    PFN_NGX12_CreateFeature fn, ID3D12GraphicsCommandList *cmd, NVSDK_NGX_Feature feat,
    NVSDK_NGX_Parameter *p, NVSDK_NGX_Handle **out, unsigned long *crash_ex) noexcept
{
    if (crash_ex != nullptr)
        *crash_ex = 0;
    if (fn == nullptr || out == nullptr)
        return NVSDK_NGX_Result_Fail;
    __try
    {
        return fn(cmd, feat, p, out);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_ex != nullptr)
            *crash_ex = static_cast<unsigned long>(GetExceptionCode());
        return NVSDK_NGX_Result_Fail;
    }
}

__declspec(noinline) NVSDK_NGX_Result guarded_release_feature(
    PFN_NGX12_ReleaseFeature fn, NVSDK_NGX_Handle *h, unsigned long *crash_ex) noexcept
{
    if (crash_ex != nullptr)
        *crash_ex = 0;
    if (fn == nullptr || h == nullptr)
        return NVSDK_NGX_Result_Fail;
    __try
    {
        return fn(h);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_ex != nullptr)
            *crash_ex = static_cast<unsigned long>(GetExceptionCode());
        return NVSDK_NGX_Result_Fail;
    }
}

__declspec(noinline) NVSDK_NGX_Result guarded_eval_feature(
    PFN_NGX12_EvaluateFeature fn, ID3D12GraphicsCommandList *cmd, const NVSDK_NGX_Handle *h,
    const NVSDK_NGX_Parameter *p, PFN_NVSDK_NGX_ProgressCallback cb,
    unsigned long *crash_ex) noexcept
{
    if (crash_ex != nullptr)
        *crash_ex = 0;
    if (fn == nullptr || h == nullptr)
        return NVSDK_NGX_Result_Fail;
    __try
    {
        return fn(cmd, h, p, cb);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_ex != nullptr)
            *crash_ex = static_cast<unsigned long>(GetExceptionCode());
        return NVSDK_NGX_Result_Fail;
    }
}

__declspec(noinline) NVSDK_NGX_Result guarded_get_feature_req(
    PFN_NGX12_GetFeatureRequirements fn, IDXGIAdapter *ad,
    const NVSDK_NGX_FeatureDiscoveryInfo *di, NVSDK_NGX_FeatureRequirement *req,
    unsigned long *crash_ex) noexcept
{
    if (crash_ex != nullptr)
        *crash_ex = 0;
    if (fn == nullptr || ad == nullptr || di == nullptr || req == nullptr)
        return NVSDK_NGX_Result_Fail;
    __try
    {
        return fn(ad, di, req);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_ex != nullptr)
            *crash_ex = static_cast<unsigned long>(GetExceptionCode());
        return NVSDK_NGX_Result_Fail;
    }
}

// ---- 参数袋虚表调用 SEH 守卫（进程级粘滞位，失败即全局 fail-open）----
std::atomic<bool> g_release_all { false };
std::atomic<bool> g_let_go_released { false };
std::atomic<bool> g_param_guard_tripped { false };
RetireAction release_feature_and_pool_locked();

void note_param_guard(unsigned long crash_ex, const char *failed_key = nullptr) noexcept
{
    if (crash_ex != 0 && !g_param_guard_tripped.exchange(true, std::memory_order_acq_rel))
    {
        g_release_all.store(true, std::memory_order_release);
        g_let_go_released.store(true, std::memory_order_release);
        std::string msg = "ngx12_core param_guard tripped ex=" +
                          hex32(static_cast<std::uint32_t>(crash_ex));
        if (failed_key != nullptr)
        {
            msg += " key=";
            msg += failed_key;
        }
        log_line(blog::Level::Error, msg);
        log_line(blog::Level::Error, "ngx12_core release_all reason=param_guard");
        (void)release_feature_and_pool_locked();
    }
}

__declspec(noinline) bool guarded_param_set_u32(
    NVSDK_NGX_Parameter *p, const char *name, unsigned int v, unsigned long *crash_ex) noexcept
{
    if (crash_ex != nullptr)
        *crash_ex = 0;
    if (p == nullptr || name == nullptr)
        return false;
    if (g_param_guard_tripped.load(std::memory_order_relaxed))
        return false;
    __try
    {
        p->Set(name, v);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_ex != nullptr)
            *crash_ex = static_cast<unsigned long>(GetExceptionCode());
        return false;
    }
}

__declspec(noinline) bool guarded_param_set_i32(
    NVSDK_NGX_Parameter *p, const char *name, int v, unsigned long *crash_ex) noexcept
{
    if (crash_ex != nullptr)
        *crash_ex = 0;
    if (p == nullptr || name == nullptr)
        return false;
    if (g_param_guard_tripped.load(std::memory_order_relaxed))
        return false;
    __try
    {
        p->Set(name, v);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_ex != nullptr)
            *crash_ex = static_cast<unsigned long>(GetExceptionCode());
        return false;
    }
}

__declspec(noinline) bool guarded_param_set_f32(
    NVSDK_NGX_Parameter *p, const char *name, float v, unsigned long *crash_ex) noexcept
{
    if (crash_ex != nullptr)
        *crash_ex = 0;
    if (p == nullptr || name == nullptr)
        return false;
    if (g_param_guard_tripped.load(std::memory_order_relaxed))
        return false;
    __try
    {
        p->Set(name, v);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_ex != nullptr)
            *crash_ex = static_cast<unsigned long>(GetExceptionCode());
        return false;
    }
}

__declspec(noinline) bool guarded_param_set_tex12(
    NVSDK_NGX_Parameter *p, const char *name, ID3D12Resource *v,
    unsigned long *crash_ex) noexcept
{
    if (crash_ex != nullptr)
        *crash_ex = 0;
    if (p == nullptr || name == nullptr)
        return false;
    if (g_param_guard_tripped.load(std::memory_order_relaxed))
        return false;
    __try
    {
        p->Set(name, v);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_ex != nullptr)
            *crash_ex = static_cast<unsigned long>(GetExceptionCode());
        return false;
    }
}

__declspec(noinline) NVSDK_NGX_Result guarded_param_get_i32(
    NVSDK_NGX_Parameter *p, const char *name, int *out, unsigned long *crash_ex) noexcept
{
    if (crash_ex != nullptr)
        *crash_ex = 0;
    if (p == nullptr || name == nullptr || out == nullptr)
        return NVSDK_NGX_Result_Fail;
    if (g_param_guard_tripped.load(std::memory_order_relaxed))
        return NVSDK_NGX_Result_Fail;
    __try
    {
        return p->Get(name, out);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_ex != nullptr)
            *crash_ex = static_cast<unsigned long>(GetExceptionCode());
        return NVSDK_NGX_Result_Fail;
    }
}

__declspec(noinline) NVSDK_NGX_Result guarded_param_get_u32(
    NVSDK_NGX_Parameter *p, const char *name, unsigned int *out,
    unsigned long *crash_ex) noexcept
{
    if (crash_ex != nullptr)
        *crash_ex = 0;
    if (p == nullptr || name == nullptr || out == nullptr)
        return NVSDK_NGX_Result_Fail;
    if (g_param_guard_tripped.load(std::memory_order_relaxed))
        return NVSDK_NGX_Result_Fail;
    __try
    {
        return p->Get(name, out);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_ex != nullptr)
            *crash_ex = static_cast<unsigned long>(GetExceptionCode());
        return NVSDK_NGX_Result_Fail;
    }
}

__declspec(noinline) NVSDK_NGX_Result guarded_param_get_ptr(
    NVSDK_NGX_Parameter *p, const char *name, void **out, unsigned long *crash_ex) noexcept
{
    if (crash_ex != nullptr)
        *crash_ex = 0;
    if (p == nullptr || name == nullptr || out == nullptr)
        return NVSDK_NGX_Result_Fail;
    if (g_param_guard_tripped.load(std::memory_order_relaxed))
        return NVSDK_NGX_Result_Fail;
    __try
    {
        return p->Get(name, out);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_ex != nullptr)
            *crash_ex = static_cast<unsigned long>(GetExceptionCode());
        return NVSDK_NGX_Result_Fail;
    }
}

__declspec(noinline) NVSDK_NGX_Result guarded_optimal_cb(
    PFN_NVSDK_NGX_DLSS_GetOptimalSettingsCallback cb, NVSDK_NGX_Parameter *p,
    unsigned long *crash_ex) noexcept
{
    if (crash_ex != nullptr)
        *crash_ex = 0;
    if (cb == nullptr || p == nullptr)
        return NVSDK_NGX_Result_Fail;
    if (g_param_guard_tripped.load(std::memory_order_relaxed))
        return NVSDK_NGX_Result_Fail;
    __try
    {
        return cb(p);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_ex != nullptr)
            *crash_ex = static_cast<unsigned long>(GetExceptionCode());
        return NVSDK_NGX_Result_Fail;
    }
}

// 2026-12-25（Ngx12 P0）：将每帧 17-18 次独立 SEH 参数写入合并为单次 POD 批处理，
// 降低帧内 SEH 帧与原子检查开销，同时保留 cur_key 定位具体崩溃键名。
struct FrameParamBatch12
{
    ID3D12Resource *color;
    ID3D12Resource *output;
    ID3D12Resource *depth;
    ID3D12Resource *motion_vectors;
    ID3D12Resource *bias_current_color_mask;
    float jitter_x;
    float jitter_y;
    float mv_scale_x;
    float mv_scale_y;
    float frame_time_delta_ms;
    float exposure_scale;
    float pre_exposure;
    int reset;
    int indicator_invert_y;
    unsigned int width;
    unsigned int height;
    unsigned int subrect_w;
    unsigned int subrect_h;
    bool has_frame_time_delta;
};
static_assert(std::is_trivially_copyable_v<FrameParamBatch12> &&
              std::is_trivially_destructible_v<FrameParamBatch12>,
              "FrameParamBatch12 must remain pure POD for SEH");

__declspec(noinline) bool guarded_set_frame_params_batch(
    NVSDK_NGX_Parameter *p, const FrameParamBatch12 *b,
    unsigned long *crash_ex, const char **failed_key) noexcept
{
    if (crash_ex != nullptr)
        *crash_ex = 0;
    if (failed_key != nullptr)
        *failed_key = nullptr;
    if (p == nullptr || b == nullptr)
        return false;
    if (g_param_guard_tripped.load(std::memory_order_relaxed))
        return false;

    const char *volatile cur_key = nullptr;
    __try
    {
        cur_key = NVSDK_NGX_Parameter_Color;
        p->Set(cur_key, b->color);
        cur_key = NVSDK_NGX_Parameter_Output;
        p->Set(cur_key, b->output);
        cur_key = NVSDK_NGX_Parameter_Depth;
        p->Set(cur_key, b->depth);
        cur_key = NVSDK_NGX_Parameter_MotionVectors;
        p->Set(cur_key, b->motion_vectors);
        // 每帧无条件写入 reactive 参数（未启用时为 nullptr），避免上一帧残留悬空资源指针。
        cur_key = NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask;
        p->Set(cur_key, b->bias_current_color_mask);
        cur_key = NVSDK_NGX_Parameter_Jitter_Offset_X;
        p->Set(cur_key, b->jitter_x);
        cur_key = NVSDK_NGX_Parameter_Jitter_Offset_Y;
        p->Set(cur_key, b->jitter_y);
        cur_key = NVSDK_NGX_Parameter_MV_Scale_X;
        p->Set(cur_key, b->mv_scale_x);
        cur_key = NVSDK_NGX_Parameter_MV_Scale_Y;
        p->Set(cur_key, b->mv_scale_y);
        cur_key = NVSDK_NGX_Parameter_Reset;
        p->Set(cur_key, b->reset);
        cur_key = NVSDK_NGX_Parameter_Width;
        p->Set(cur_key, b->width);
        cur_key = NVSDK_NGX_Parameter_Height;
        p->Set(cur_key, b->height);
        cur_key = NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width;
        p->Set(cur_key, b->subrect_w);
        cur_key = NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height;
        p->Set(cur_key, b->subrect_h);
        if (b->has_frame_time_delta)
        {
            cur_key = NVSDK_NGX_Parameter_FrameTimeDeltaInMsec;
            p->Set(cur_key, b->frame_time_delta_ms);
        }
        cur_key = NVSDK_NGX_Parameter_DLSS_Exposure_Scale;
        p->Set(cur_key, b->exposure_scale);
        cur_key = NVSDK_NGX_Parameter_DLSS_Pre_Exposure;
        p->Set(cur_key, b->pre_exposure);
        // 2026-12-20（DLSS 超分指示器垂直翻转）：确保 EvaluateFeature 每帧读到 Y 翻转标志。
        cur_key = NVSDK_NGX_Parameter_DLSS_Indicator_Invert_Y_Axis;
        p->Set(cur_key, b->indicator_invert_y);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (crash_ex != nullptr)
            *crash_ex = static_cast<unsigned long>(GetExceptionCode());
        if (failed_key != nullptr)
            *failed_key = cur_key;
        return false;
    }
}

bool set_frame_params_batch(NVSDK_NGX_Parameter *p, const FrameParamBatch12 &b)
{
    if (g_param_guard_tripped.load(std::memory_order_acquire))
        return false;
    unsigned long ex = 0;
    const char *failed_key = nullptr;
    const bool ok = guarded_set_frame_params_batch(p, &b, &ex, &failed_key);
    note_param_guard(ex, failed_key);
    return ok && !g_param_guard_tripped.load(std::memory_order_acquire);
}

// 包装常用参数写入并统一检查粘滞位。
bool set_u32(NVSDK_NGX_Parameter *p, const char *name, unsigned int v)
{
    unsigned long ex = 0;
    const bool ok = guarded_param_set_u32(p, name, v, &ex);
    note_param_guard(ex);
    return ok;
}
bool set_i32(NVSDK_NGX_Parameter *p, const char *name, int v)
{
    unsigned long ex = 0;
    const bool ok = guarded_param_set_i32(p, name, v, &ex);
    note_param_guard(ex);
    return ok;
}
bool set_f32(NVSDK_NGX_Parameter *p, const char *name, float v)
{
    unsigned long ex = 0;
    const bool ok = guarded_param_set_f32(p, name, v, &ex);
    note_param_guard(ex);
    return ok;
}
bool set_tex12(NVSDK_NGX_Parameter *p, const char *name, ID3D12Resource *v)
{
    unsigned long ex = 0;
    const bool ok = guarded_param_set_tex12(p, name, v, &ex);
    note_param_guard(ex);
    return ok;
}
bool get_u32(NVSDK_NGX_Parameter *p, const char *name, unsigned int *out)
{
    if (g_param_guard_tripped.load(std::memory_order_relaxed))
        return false;
    unsigned long ex = 0;
    const NVSDK_NGX_Result rc = guarded_param_get_u32(p, name, out, &ex);
    note_param_guard(ex);
    return ex == 0 && rc == NVSDK_NGX_Result_Success;
}

// ============================================================================
// 配置与进程级状态
// ============================================================================
std::atomic<bool> g_exiting { false };

unsigned long long g_app_id = 1337ull;
std::vector<std::wstring> g_feature_dirs;
int g_hdr_mode = 0;
std::atomic<unsigned> g_swapchain_hdr_state { 0 }; // 0=unknown, 1=SDR, 2=HDR
std::atomic<int> g_render_preset { 0 };
bool g_preset_ever_written = false;
bool g_set_frame_time_delta = true;
bool g_use_reactive = false;
std::atomic<bool> g_cloth_depth_repair { false };
std::atomic<bool> g_sr_mv_dequant { false };
float g_depth_scale = 1.0f;
bool g_passthrough = false;
bool g_refuse_unsupported = false;
bool g_cross_key_reuse = true;
std::atomic<bool> g_pq_chain { true };
ngx_provider_pick::Mode g_provider_mode = ngx_provider_pick::Mode::Auto;

// ---- Provider 绑定（进程级缓存；不 FreeLibrary）----
Ngx12Entries g_entries;
bool g_provider_bound = false;
std::wstring g_entry_module_path;
std::string g_provider_kind = "none";
int g_provider_proxy = -1;
std::uint64_t g_init_retry_after_ms = 0;

// ---- 共享外部 D3D12 设备 ----
std::mutex g_mutex;
std::atomic<bool> g_external_d12_present { false };
ComPtr<ID3D12Device> g_external_d12;
ComPtr<ID3D11Device> g_d11_device;
ComPtr<ID3D11Device5> g_d11_device5;
ComPtr<ID3D11DeviceContext4> g_d11_ctx4;
ID3D11DeviceContext *g_cached_d11_ctx = nullptr;
// 2026-12-25（Ngx12 P0）：记录最近持有 g_cached_d11_ctx 的渲染线程 ID，
// 防止 wait_queue_idle() 在非渲染线程跨线程 Flush D3D11 immediate context。
std::atomic<DWORD> g_d11_ctx_tid { 0 };

// ---- NGX D3D12 设备级对象 ----
bool g_inited = false;
ComPtr<ID3D12CommandQueue> g_d12_queue;
ComPtr<ID3D12CommandAllocator> g_cmd_alloc[3];
ComPtr<ID3D12GraphicsCommandList> g_cmd_list;
ComPtr<ID3D12Fence> g_internal_fence;
// 2026-12-25（Ngx12 P0）：拆分单全局围栏事件为 1 个内部排空事件 + 3 个槽位独立事件，
// 避免并发或迟到信号共享同一 auto-reset 事件导致虚假唤醒与互相消费。
std::atomic<HANDLE> g_internal_fence_event { nullptr };
std::atomic<HANDLE> g_slot_fence_events[3] {};
// 两条单向共享围栏（D3D11 -> D3D12 与 D3D12 -> D3D11 分离）：每条围栏仅由一方 Signal、
// 另一方 Wait，避免单条双向围栏上双方交替 Signal 导致数值语义冲突与同步竞态。
ComPtr<ID3D12Fence> g_fence_d11_to_d12_d12;
ComPtr<ID3D11Fence> g_fence_d11_to_d12_d11;
std::uint64_t g_d11_to_d12_val = 0;
ComPtr<ID3D12Fence> g_fence_d12_to_d11_d12;
ComPtr<ID3D11Fence> g_fence_d12_to_d11_d11;
std::uint64_t g_d12_to_d11_val = 0;
// 2026-12-23（每帧双 Signal 合并为单 Signal）：g_internal_fence 仅用于低频
// drain_queue_for_retire_locked() 排空（CreateFeature / 释放 / 失败兜底），热路径不再每帧单独
// Signal；g_slot_fence_val[3] 改为记录 g_fence_d12_to_d11_d12 的值（前置审核 INFO-4），
// 用于 3 槽命令环槽位复用等待。
std::uint64_t g_internal_val = 0;
std::uint64_t g_slot_fence_val[3] = { 0, 0, 0 };
// 2026-12-29（§44 / TODO-NGX 5.1）：单调队列/围栏 ID（受 g_mutex 保护），防止跨队列或异围栏误回收。
std::uint64_t g_fence_id_seq = 0;
std::uint64_t g_internal_fence_id = 0;
std::uint64_t g_d12_to_d11_fence_id = 0;
std::uint64_t g_queue_id_seq = 0;
std::uint64_t g_d12_queue_id = 0;

// 2026-12-26（OSD/FPS 浮窗 NGX12 超分 GPU 耗时）：1/32 帧降采样时间戳，复用 3 槽命令环在
// wait_fence_value 后零等待回读；关闭 OSD/FPS 浮窗时仅 1 次 relaxed 读、零查询。
std::atomic<bool> g_upscale_timing_enabled { false };
std::atomic<float> g_upscale_latest_ms { 0.0f };
std::atomic<float> g_upscale_avg_ms { 0.0f };
ComPtr<ID3D12QueryHeap> g_upscale_ts_heap;
ComPtr<ID3D12Resource> g_upscale_ts_readback;
UINT64 g_upscale_ts_freq = 0;
bool g_upscale_ts_init_attempted = false;
bool g_slot_ts_recorded[3] = { false, false, false };
std::uint32_t g_upscale_ts_seq = 0;

NVSDK_NGX_Parameter *g_caps_params = nullptr;
NVSDK_NGX_Parameter *g_params = nullptr;
bool g_params_owned = false;

// ---- 资源池与 Feature 状态 ----
struct SrcSrvSlot
{
    ComPtr<ID3D11Texture2D> src;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11ShaderResourceView> stencil_srv;
    bool stencil_tried = false;
    std::uint32_t w = 0;
    std::uint32_t h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    std::uint64_t tick = 0;
};

struct PoolDesc
{
    DXGI_FORMAT fmt;
    UINT bind;
    const char *name;
};

// 游戏输出纹理直写 typed UAV 的 4 槽 LRU 缓存项（含负缓存：valid=true 且 uav=nullptr
// 表示该输出纹理不支持直写或建视图失败，避免每帧重复判定/建视图）。src 持强引用，
// 防止输出纹理释放后地址复用（ABA）导致缓存命中错误纹理。
struct DirectOutUav
{
    ComPtr<ID3D11Texture2D> src;
    ComPtr<ID3D11UnorderedAccessView> uav;
    bool valid = false;
    std::uint64_t tick = 0;
};

struct Ngx12Instance
{
    PoolKey key {};
    bool pool_valid = false;
    bool pq_linear_active = false;

    ComPtr<ID3D11Texture2D> color_d11;
    ComPtr<ID3D11Texture2D> depth_d11;
    ComPtr<ID3D11Texture2D> motion_d11;
    ComPtr<ID3D11Texture2D> reactive_d11;
    ComPtr<ID3D11Texture2D> output_d11;
    ComPtr<ID3D11Texture2D> output_pq_fallback;

    ComPtr<ID3D12Resource> color_d12;
    ComPtr<ID3D12Resource> depth_d12;
    ComPtr<ID3D12Resource> motion_d12;
    ComPtr<ID3D12Resource> reactive_d12;
    ComPtr<ID3D12Resource> output_d12;

    ComPtr<ID3D11UnorderedAccessView> color_uav;
    ComPtr<ID3D11UnorderedAccessView> depth_uav;
    ComPtr<ID3D11UnorderedAccessView> motion_uav;
    ComPtr<ID3D11UnorderedAccessView> reactive_uav;
    ComPtr<ID3D11UnorderedAccessView> output_pq_fallback_uav;
    ComPtr<ID3D11ShaderResourceView> output_srv;
    // 2026-12-25（DLSS SR 静态世界 FP32 运动矢量去量化）：只读深度 SRV 与独立相机追踪器。
    ComPtr<ID3D11ShaderResourceView> depth_srv;
    ngx_dlssg::UpscaleCameraTracker cam_tracker;
    bool sr_mv_dequant_logged = false;
    bool sr_cloth_repair_logged = false;

    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11Buffer> motion_cb;
    float cb_uploaded_depth = std::numeric_limits<float>::quiet_NaN();
    float cb_uploaded_flip = std::numeric_limits<float>::quiet_NaN();
    float motion_cb_uploaded_flip = std::numeric_limits<float>::quiet_NaN();

    SrcSrvSlot depth_src_srvs[4];
    SrcSrvSlot motion_src_srvs[4];
    SrcSrvSlot color_src_srvs[4];
    std::uint64_t depth_src_tick = 0;
    std::uint64_t motion_src_tick = 0;
    std::uint64_t color_src_tick = 0;

    NVSDK_NGX_Handle *feature = nullptr;
    bool first_frame = true;
    // 创建失败锁存（独立于资源池，release_feature_and_pool_locked 不清除；仅在创建成功或
    // release_device_objects_locked 时重置）：统一保存 key/flags/归一化 SR 预设/时间戳，
    // 避免相同输入每帧重复建池/阻塞/刷屏。
    CreateFailLatch create_fail_latch;
    std::uint32_t feature_flags = 0;
    bool feature_flags_valid = false;
    int created_render_preset = 0;
    bool pool_share_failed = false;
    std::uint64_t pool_epoch = 0;
    std::uint64_t frame_count = 0;
    std::uint64_t last_instance_key = 0;
    std::uint32_t eval_fail_streak = 0;

    // 输出直写 UAV 4 槽 LRU 缓存（随资源池释放清空）。
    DirectOutUav direct_out_uavs[4];
    std::uint64_t direct_out_tick = 0;
    bool direct_out_logged = false;

    // 2026-12-29（§44 / TODO-NGX 5.1）：追踪活跃代是否曾向队列提交、是否存在未覆盖围栏的提交，
    // 以及最近一次已成功 Signal 的 D3D12->D3D11 围栏值（供 SignalFailed 时回退隔离判据）。
    bool gpu_submitted = false;
    bool has_untracked_submit = false;
    std::uint64_t last_submit_d12_to_d11_val = 0;
};

Ngx12Instance g_inst;

// 2026-12-29（§44 / TODO-NGX 5.1）：排空失败或退出前暂存的一整代资源包（含可选设备级在途 GPU 对象
// 与围栏事件句柄）；由 g_mutex 保护，容量固定为 4 槽。
struct RetiredPoolBundle
{
    NVSDK_NGX_Handle *feature = nullptr;
    PFN_NGX12_ReleaseFeature release_fn = nullptr;
    ComPtr<ID3D12Device> device;
    // 对称缓存 D3D11 设备引用，供退休队列与 is_device_removed_locked() 保持一致的移除判定。
    ComPtr<ID3D11Device> d11_device;
    ComPtr<ID3D12Fence> fence;

    ComPtr<ID3D12Resource> color_d12;
    ComPtr<ID3D12Resource> depth_d12;
    ComPtr<ID3D12Resource> motion_d12;
    ComPtr<ID3D12Resource> reactive_d12;
    ComPtr<ID3D12Resource> output_d12;

    ComPtr<ID3D11Texture2D> color_d11;
    ComPtr<ID3D11Texture2D> depth_d11;
    ComPtr<ID3D11Texture2D> motion_d11;
    ComPtr<ID3D11Texture2D> reactive_d11;
    ComPtr<ID3D11Texture2D> output_d11;
    ComPtr<ID3D11Texture2D> output_pq_fallback;

    ComPtr<ID3D11UnorderedAccessView> color_uav;
    ComPtr<ID3D11UnorderedAccessView> depth_uav;
    ComPtr<ID3D11UnorderedAccessView> motion_uav;
    ComPtr<ID3D11UnorderedAccessView> reactive_uav;
    ComPtr<ID3D11UnorderedAccessView> output_pq_fallback_uav;
    ComPtr<ID3D11ShaderResourceView> output_srv;
    ComPtr<ID3D11ShaderResourceView> depth_srv;

    DirectOutUav direct_out_uavs[4];

    // 可选设备级在途 GPU 对象与围栏事件句柄（仅 release_device_objects_locked 且设备未移除且非退出时挂槽）。
    ComPtr<ID3D12CommandQueue> d12_queue;
    ComPtr<ID3D12GraphicsCommandList> cmd_list;
    ComPtr<ID3D12CommandAllocator> cmd_alloc[3];
    ComPtr<ID3D12QueryHeap> upscale_ts_heap;
    ComPtr<ID3D12Resource> upscale_ts_readback;
    ComPtr<ID3D12Fence> internal_fence;
    ComPtr<ID3D12Fence> fence_d11_to_d12_d12;
    ComPtr<ID3D12Fence> fence_d12_to_d11_d12;
    HANDLE internal_fence_event = nullptr;
    HANDLE slot_fence_events[3] {};

    bool has_resources() const noexcept
    {
        if (feature != nullptr ||
            color_d12 || depth_d12 || motion_d12 || reactive_d12 || output_d12 ||
            color_d11 || depth_d11 || motion_d11 || reactive_d11 || output_d11 ||
            output_pq_fallback ||
            color_uav || depth_uav || motion_uav || reactive_uav ||
            output_pq_fallback_uav || output_srv || depth_srv ||
            d12_queue || cmd_list || cmd_alloc[0] || cmd_alloc[1] || cmd_alloc[2] ||
            upscale_ts_heap || upscale_ts_readback ||
            internal_fence || fence_d11_to_d12_d12 || fence_d12_to_d11_d12 ||
            internal_fence_event != nullptr ||
            slot_fence_events[0] != nullptr || slot_fence_events[1] != nullptr ||
            slot_fence_events[2] != nullptr)
            return true;
        for (const DirectOutUav &entry : direct_out_uavs)
        {
            if (entry.src || entry.uav)
                return true;
        }
        return false;
    }
};

RetiredGenerationQueue<RetiredPoolBundle, 4u> g_retired_pools;

// ---- DLSS-G 共享池快照（叶子锁保护）----
std::mutex g_snap_mutex;
ComPtr<ID3D11Texture2D> g_snap_depth;
ComPtr<ID3D11Texture2D> g_snap_motion;
std::uint32_t g_snap_rw = 0;
std::uint32_t g_snap_rh = 0;
std::uint32_t g_snap_dw = 0;
std::uint32_t g_snap_dh = 0;
std::uint32_t g_snap_output_fmt = 0;
std::uint64_t g_snap_epoch = 0;
bool g_snap_valid = false;
bool g_snap_share_failed = false;

// ---- 最优区间缓存（按 display 尺寸缓存）----
struct OptimalRangeCache
{
    bool valid = false;
    std::uint32_t dw = 0;
    std::uint32_t dh = 0;
    int fails = ngx_param_map::kPerfQualityCount;
    ngx_param_map::RangeQuery q[ngx_param_map::kPerfQualityCount] {};
};
OptimalRangeCache g_range_cache;

// ============================================================================
// Provider 探测与绑定（D3D12 导出）
// ============================================================================
std::wstring module_path_w(HMODULE mod)
{
    std::wstring buf(MAX_PATH, L'\0');
    for (;;)
    {
        const DWORD n = GetModuleFileNameW(mod, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0)
            return std::wstring {};
        if (n < buf.size())
        {
            buf.resize(n);
            return buf;
        }
        if (buf.size() >= 32768u)
            return std::wstring {};
        buf.resize(buf.size() * 2);
    }
}

template <typename T>
bool bind_one(HMODULE mod, const char *name, T &slot, std::string &missing)
{
    slot = reinterpret_cast<T>(GetProcAddress(mod, name));
    if (slot != nullptr)
        return true;
    if (!missing.empty())
        missing += ",";
    missing += name;
    return false;
}

bool bind_entries_d12(HMODULE mod, std::string *missing)
{
    std::string miss;
    bool ok = true;
    ok &= bind_one(mod, "NVSDK_NGX_D3D12_Init_Ext", g_entries.init_ext, miss);
    ok &= bind_one(mod, "NVSDK_NGX_D3D12_GetCapabilityParameters", g_entries.get_caps, miss);
    ok &= bind_one(mod, "NVSDK_NGX_D3D12_CreateFeature", g_entries.create, miss);
    ok &= bind_one(mod, "NVSDK_NGX_D3D12_ReleaseFeature", g_entries.release, miss);
    ok &= bind_one(mod, "NVSDK_NGX_D3D12_EvaluateFeature", g_entries.eval, miss);
    ok &= bind_one(mod, "NVSDK_NGX_D3D12_Shutdown1", g_entries.shutdown1, miss);
    ok &= bind_one(mod, "NVSDK_NGX_D3D12_AllocateParameters", g_entries.alloc, miss);
    ok &= bind_one(mod, "NVSDK_NGX_D3D12_DestroyParameters", g_entries.destroy, miss);
    ok &= bind_one(mod, "NVSDK_NGX_D3D12_GetScratchBufferSize", g_entries.scratch, miss);
    ok &= bind_one(mod, "NVSDK_NGX_D3D12_GetFeatureRequirements", g_entries.req, miss);
    if (!ok)
    {
        g_entries = Ngx12Entries {};
        log_line(blog::Level::Error, "ngx12_core missing_entry names=" + miss);
        if (missing != nullptr)
            *missing = miss;
        return false;
    }
    g_entry_module_path = module_path_w(mod);
    return true;
}

int derive_proxy_from_entry_path(const std::wstring &path) noexcept
{
    if (path.empty())
        return -1;
    return is_real_nvngx_basename(path.c_str()) ? 0 : 1;
}

ngx_provider_pick::RegistryStage try_registry_d12(std::wstring &hit_path)
{
    wchar_t full_path[1024] {};
    DWORD cb = sizeof(full_path);
    const LSTATUS st = RegGetValueW(HKEY_LOCAL_MACHINE,
                                    L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore",
                                    L"FullPath", RRF_RT_REG_SZ, nullptr, full_path, &cb);
    if (st != ERROR_SUCCESS || full_path[0] == L'\0')
        return ngx_provider_pick::RegistryStage::NoRegistry;
    const std::wstring nvngx = std::wstring(full_path) + L"\\_nvngx.dll";
    const HMODULE mod = LoadLibraryW(nvngx.c_str());
    if (mod == nullptr)
        return ngx_provider_pick::RegistryStage::LoadFailed;
    if (!bind_entries_d12(mod, nullptr))
        return ngx_provider_pick::RegistryStage::MissingEntry;
    hit_path = nvngx;
    return ngx_provider_pick::RegistryStage::Ok;
}

// 2026-12-28（Issue #36 审查修复）：若目标模块同目录存在 OptiScaler.ini 且显式关闭了
// [Inputs] EnableDlssInputs=false/0，则跳过直绑，交回后续路径（尊重用户配置）。
bool optiscaler_dlss_inputs_disabled_for_module(const std::wstring &mod_path)
{
    const std::size_t slash = mod_path.find_last_of(L"\\/");
    if (slash == std::wstring::npos)
        return false;
    const std::wstring ini_path = mod_path.substr(0, slash + 1u) + L"OptiScaler.ini";
    if (GetFileAttributesW(ini_path.c_str()) == INVALID_FILE_ATTRIBUTES)
        return false;
    wchar_t buf[32] {};
    GetPrivateProfileStringW(L"Inputs", L"EnableDlssInputs", L"auto",
                             buf, static_cast<DWORD>(std::size(buf)), ini_path.c_str());
    return is_optiscaler_dlss_inputs_disabled_value(buf);
}

// 2026-12-28（Issue #36）：优先直绑进程内已加载的外部 NGX 代理（OptiScaler.dll 或非系统目录改名代理），
// 排除驱动本体 _nvngx.dll、System32、nvngx_dlss*.dll snippet 以及显式关闭 EnableDlssInputs 的 OptiScaler。
bool try_loaded_external_proxy_d12(std::wstring &hit_path)
{
    wchar_t sys_dir[MAX_PATH] {};
    GetSystemDirectoryW(sys_dir, MAX_PATH);

    HMODULE opti = GetModuleHandleW(L"OptiScaler.dll");
    if (opti != nullptr)
    {
        const std::wstring path = module_path_w(opti);
        if (is_external_ngx_proxy_candidate_path(path.c_str(), sys_dir) &&
            !optiscaler_dlss_inputs_disabled_for_module(path) &&
            GetProcAddress(opti, "NVSDK_NGX_D3D12_Init_Ext") != nullptr &&
            GetProcAddress(opti, "NVSDK_NGX_D3D12_GetCapabilityParameters") != nullptr &&
            bind_entries_d12(opti, nullptr))
        {
            hit_path = path;
            return true;
        }
    }

    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32,
                                                 GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE)
        return false;
    bool found = false;
    MODULEENTRY32W me {};
    me.dwSize = sizeof(me);
    for (BOOL ok = Module32FirstW(snap, &me); ok != FALSE; ok = Module32NextW(snap, &me))
    {
        if (me.hModule == nullptr || me.hModule == opti)
            continue;
        if (!is_external_ngx_proxy_candidate_path(me.szExePath, sys_dir))
            continue;
        if (optiscaler_dlss_inputs_disabled_for_module(me.szExePath))
            continue;
        if (GetProcAddress(me.hModule, "NVSDK_NGX_D3D12_Init_Ext") == nullptr ||
            GetProcAddress(me.hModule, "NVSDK_NGX_D3D12_GetCapabilityParameters") == nullptr)
            continue;
        if (!bind_entries_d12(me.hModule, nullptr))
            continue;
        hit_path = me.szExePath;
        found = true;
        break;
    }
    CloseHandle(snap);
    return found;
}

bool try_external_d12(std::wstring &hit_path)
{
    if (try_loaded_external_proxy_d12(hit_path))
        return true;

    wchar_t sys_dir[MAX_PATH] {};
    GetSystemDirectoryW(sys_dir, MAX_PATH);
    const HMODULE mod = LoadLibraryW(L"_nvngx.dll");
    if (mod != nullptr)
    {
        const std::wstring mod_path = module_path_w(mod);
        // 拒绝已加载的驱动本体 _nvngx.dll 或显式关闭 EnableDlssInputs 的模块；遵循不 FreeLibrary 约定
        if (is_external_ngx_proxy_candidate_path(mod_path.c_str(), sys_dir) &&
            !optiscaler_dlss_inputs_disabled_for_module(mod_path) &&
            bind_entries_d12(mod, nullptr))
        {
            hit_path = L"_nvngx.dll";
            return true;
        }
    }
    return false;
}

bool ensure_provider_bound()
{
    if (g_provider_bound && g_entries.init_ext != nullptr)
        return true;

    const std::uint64_t now = GetTickCount64();
    if (g_init_retry_after_ms != 0 && now < g_init_retry_after_ms)
        return false;

    if (g_provider_mode == ngx_provider_pick::Mode::Auto)
    {
        std::wstring ext_path;
        if (try_loaded_external_proxy_d12(ext_path))
        {
            g_provider_kind = "external";
            g_provider_proxy = derive_proxy_from_entry_path(g_entry_module_path);
            g_provider_bound = true;
            g_init_retry_after_ms = 0;
            return true;
        }
    }

    std::wstring reg_path;
    ngx_provider_pick::ProbeResults probes {};
    if (g_provider_mode != ngx_provider_pick::Mode::External)
        probes.registry = try_registry_d12(reg_path);

    ngx_provider_pick::PickOutcome outcome = ngx_provider_pick::pick(g_provider_mode, probes);
    if (outcome.decision == ngx_provider_pick::Decision::SoftFailNoProvider)
    {
        std::wstring ext_path;
        probes.external_found = try_external_d12(ext_path);
        outcome = ngx_provider_pick::pick(g_provider_mode, probes);
        if (outcome.decision == ngx_provider_pick::Decision::UseExternal)
        {
            g_provider_kind = "external";
            g_provider_proxy = derive_proxy_from_entry_path(g_entry_module_path);
            g_provider_bound = true;
            g_init_retry_after_ms = 0;
            return true;
        }
    }
    else if (outcome.decision == ngx_provider_pick::Decision::UseRegistry)
    {
        g_provider_kind = "nvidia_registry";
        g_provider_proxy = derive_proxy_from_entry_path(g_entry_module_path);
        g_provider_bound = true;
        g_init_retry_after_ms = 0;
        return true;
    }

    if (g_provider_mode == ngx_provider_pick::Mode::Nvidia)
    {
        const bool already = g_release_all.exchange(true, std::memory_order_acq_rel);
        g_let_go_released.store(true, std::memory_order_release);
        if (!already)
            log_line(blog::Level::Error, "ngx12_core init_failed reason=provider_nvidia_missing");
        (void)release_feature_and_pool_locked();
        return false;
    }

    // auto / external：软失败（OptiScaler 可能晚加载），5s 退避重试；预算 12 次（60s）后耗尽，
    // 置全局放手位并立即释放资源，避免永久每 5s 阻塞探测。
    g_init_retry_after_ms = now + 5000ull;
    static std::atomic<std::uint32_t> s_soft_fail_count { 0 };
    const std::uint32_t n = s_soft_fail_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (provider_retry_exhausted(n, 12u))
    {
        const bool already = g_release_all.exchange(true, std::memory_order_acq_rel);
        g_let_go_released.store(true, std::memory_order_release);
        if (!already)
            log_line(blog::Level::Error,
                     "ngx12_core init_failed reason=provider_retry_exhausted attempts=12");
        (void)release_feature_and_pool_locked();
        return false;
    }
    if (n <= 4u)
        log_line(blog::Level::Warn,
                 "ngx12_core provider_wait retry_ms=5000 attempts=" + std::to_string(n));
    return false;
}

// ============================================================================
// Feature 搜索目录与 AppData
// ============================================================================
std::wstring self_module_dir()
{
    HMODULE mod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&self_module_dir), &mod) == FALSE ||
        mod == nullptr)
        return std::wstring {};
    const std::wstring path = module_path_w(mod);
    const std::size_t slash = path.find_last_of(L"\\/");
    return (slash == std::wstring::npos) ? std::wstring {} : path.substr(0, slash);
}

std::wstring normalize_dir(const std::wstring &dir)
{
    if (dir.empty())
        return std::wstring {};
    wchar_t buf[MAX_PATH * 2] {};
    const DWORD n = GetFullPathNameW(dir.c_str(), static_cast<DWORD>(std::size(buf)), buf, nullptr);
    if (n == 0 || n >= std::size(buf))
        return dir;
    std::wstring out(buf, n);
    while (out.size() > 3u && (out.back() == L'\\' || out.back() == L'/'))
        out.pop_back();
    return out;
}

bool dir_exists(const std::wstring &dir)
{
    if (dir.empty())
        return false;
    const DWORD attr = GetFileAttributesW(dir.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

void append_unique_dir(std::vector<std::wstring> &storage, const std::wstring &raw,
                       bool require_exists)
{
    const std::wstring norm = normalize_dir(raw);
    if (norm.empty())
        return;
    if (require_exists && !dir_exists(norm))
        return;
    for (const std::wstring &e : storage)
    {
        if (_wcsicmp(e.c_str(), norm.c_str()) == 0)
            return;
    }
    storage.push_back(norm);
}

void build_feature_dirs(std::vector<std::wstring> &storage, std::vector<const wchar_t *> &ptrs)
{
    storage.clear();
    ptrs.clear();
    const std::wstring base = self_module_dir();
    if (!g_feature_dirs.empty())
    {
        for (const std::wstring &d : g_feature_dirs)
            append_unique_dir(storage, d, false);
        if (!base.empty())
            append_unique_dir(storage, base + L"\\..\\NVIDIA\\Streamline", true);
    }
    else if (!base.empty())
    {
        // DLSS 与 Streamline 双目录同时列入 PathListInfo，保证 nvngx_dlss.dll 与
        // nvngx_dlssg.dll 均可发现。
        append_unique_dir(storage, base, true);
        append_unique_dir(storage, base + L"\\..\\NVIDIA\\DLSS", true);
        append_unique_dir(storage, base + L"\\..\\OptiScaler\\Optiscaler", true);
        append_unique_dir(storage, base + L"\\..\\NVIDIA\\Streamline", true);
    }
    ptrs.reserve(storage.size());
    for (const std::wstring &d : storage)
        ptrs.push_back(d.c_str());
}

std::wstring resolve_appdata_path()
{
    wchar_t local_app[1024] {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local_app,
                                            static_cast<DWORD>(std::size(local_app)));
    std::wstring base;
    if (n > 0 && n < std::size(local_app))
        base.assign(local_app, n);
    else
    {
        wchar_t tmp[MAX_PATH] {};
        const DWORD tn = GetTempPathW(static_cast<DWORD>(std::size(tmp)), tmp);
        if (tn > 0 && tn < std::size(tmp))
            base.assign(tmp, tn);
        else
            return std::wstring {};
    }
    const std::wstring parent = base + L"\\Dx11FsrBridge";
    const std::wstring full = parent + L"\\NGX";
    CreateDirectoryW(parent.c_str(), nullptr);
    CreateDirectoryW(full.c_str(), nullptr);
    return full;
}

// ============================================================================
// D3D12 同步、状态转换与工具
// ============================================================================
enum class FenceWaitStatus
{
    Reached,
    TimedOut,
    DeviceRemoved,
    Exiting,
    Failed
};

bool is_device_removed_locked() noexcept
{
    if (g_d11_device && FAILED(g_d11_device->GetDeviceRemovedReason()))
        return true;
    if (g_external_d12 && FAILED(g_external_d12->GetDeviceRemovedReason()))
        return true;
    return false;
}

FenceWaitStatus wait_fence_value_status(ID3D12Fence *fence, std::uint64_t val, HANDLE ev) noexcept
{
    if (g_exiting.load(std::memory_order_acquire))
        return FenceWaitStatus::Exiting;
    if (fence == nullptr)
        return FenceWaitStatus::Failed;
    if (is_fence_device_removed(val))
        return FenceWaitStatus::DeviceRemoved;
    std::uint64_t completed = fence->GetCompletedValue();
    if (is_fence_device_removed(completed))
        return FenceWaitStatus::DeviceRemoved;
    if (is_fence_value_reached(completed, val))
        return FenceWaitStatus::Reached;
    if (ev == nullptr)
        return FenceWaitStatus::Failed;
    // 2026-12-25（Ngx12 P0）：循环外清零并注册完成事件，配合总截止时间与复核循环，
    // 防止旧信号迟到或虚假唤醒时误判已完成，也避免设备移除返回的 UINT64_MAX 被当成成功。
    // 2026-12-29（§44）：改为 <=100ms 切片循环，进程退出标志置位时及时返回 Exiting。
    (void)ResetEvent(ev);
    if (FAILED(fence->SetEventOnCompletion(val, ev)))
    {
        completed = fence->GetCompletedValue();
        if (is_fence_device_removed(completed))
            return FenceWaitStatus::DeviceRemoved;
        return is_fence_value_reached(completed, val) ? FenceWaitStatus::Reached
                                                      : FenceWaitStatus::Failed;
    }
    const std::uint64_t deadline = GetTickCount64() + 5000ull;
    for (;;)
    {
        if (g_exiting.load(std::memory_order_acquire))
            return FenceWaitStatus::Exiting;
        const std::uint64_t now = GetTickCount64();
        if (now >= deadline)
        {
            completed = fence->GetCompletedValue();
            if (is_fence_device_removed(completed))
                return FenceWaitStatus::DeviceRemoved;
            return is_fence_value_reached(completed, val) ? FenceWaitStatus::Reached
                                                          : FenceWaitStatus::TimedOut;
        }
        const std::uint64_t rem64 = deadline - now;
        const DWORD slice_ms = (rem64 > 100ull) ? 100u : static_cast<DWORD>(rem64);
        const DWORD wait_rc = WaitForSingleObject(ev, slice_ms);
        if (g_exiting.load(std::memory_order_acquire))
            return FenceWaitStatus::Exiting;
        completed = fence->GetCompletedValue();
        if (is_fence_device_removed(completed))
            return FenceWaitStatus::DeviceRemoved;
        if (is_fence_value_reached(completed, val))
            return FenceWaitStatus::Reached;
        if (wait_rc == WAIT_TIMEOUT || wait_rc == WAIT_OBJECT_0)
            continue;
        return FenceWaitStatus::Failed;
    }
}

bool wait_fence_value(ID3D12Fence *fence, std::uint64_t val, HANDLE ev) noexcept
{
    return wait_fence_value_status(fence, val, ev) == FenceWaitStatus::Reached;
}

QueueDrainOutcome drain_queue_for_retire_locked(ComPtr<ID3D12Fence> *out_fence = nullptr,
                                                std::uint64_t *out_fence_id = nullptr)
{
    if (out_fence != nullptr)
        out_fence->Reset();
    if (out_fence_id != nullptr)
        *out_fence_id = 0u;
    if (g_exiting.load(std::memory_order_acquire))
        return QueueDrainOutcome { QueueDrainStatus::Idle, 0u, false };
    if (is_device_removed_locked())
        return QueueDrainOutcome { QueueDrainStatus::DeviceRemoved, 0u, false };
    if (!g_d12_queue || !g_internal_fence)
        return QueueDrainOutcome { QueueDrainStatus::Idle, 0u, false };
    // 2026-12-25（Ngx12 P0）：移除热路径 Signal 后立即 Flush 后，冷路径排空前必须仅在
    // 渲染线程本线程显式冲刷 D3D11 immediate context，避免队列前挂 Wait(v_in) 尚未提交导致死锁。
    if (g_d11_ctx4 && g_d11_ctx_tid.load(std::memory_order_acquire) == GetCurrentThreadId())
        g_d11_ctx4->Flush();
    const std::uint64_t next_val = g_internal_val + 1u;
    if (FAILED(g_d12_queue->Signal(g_internal_fence.Get(), next_val)))
    {
        // Signal 失败时严禁推进 g_internal_val，避免未提交的目标值污染后续围栏比较。
        if (is_device_removed_locked())
            return QueueDrainOutcome { QueueDrainStatus::DeviceRemoved, 0u, false };
        if (is_fence_device_removed(g_internal_fence->GetCompletedValue()))
            return QueueDrainOutcome { QueueDrainStatus::DeviceRemoved, 0u, false };
        if (!g_inst.has_untracked_submit && g_fence_d12_to_d11_d12 &&
            g_inst.last_submit_d12_to_d11_val > 0u)
        {
            const std::uint64_t fc = g_fence_d12_to_d11_d12->GetCompletedValue();
            if (is_fence_device_removed(fc))
                return QueueDrainOutcome { QueueDrainStatus::DeviceRemoved, 0u, false };
            if (is_fence_value_reached(fc, g_inst.last_submit_d12_to_d11_val))
                return QueueDrainOutcome { QueueDrainStatus::Idle, 0u, false };
            if (out_fence != nullptr)
                *out_fence = g_fence_d12_to_d11_d12;
            if (out_fence_id != nullptr)
                *out_fence_id = g_d12_to_d11_fence_id;
            return QueueDrainOutcome { QueueDrainStatus::SignalFailed,
                                       g_inst.last_submit_d12_to_d11_val,
                                       g_d12_to_d11_fence_id != 0u };
        }
        return QueueDrainOutcome { QueueDrainStatus::SignalFailed, 0u, false };
    }
    g_internal_val = next_val;
    const FenceWaitStatus ws = wait_fence_value_status(
        g_internal_fence.Get(), next_val,
        g_internal_fence_event.load(std::memory_order_acquire));
    if (ws == FenceWaitStatus::Reached)
        return QueueDrainOutcome { QueueDrainStatus::Idle, next_val, true };
    if (ws == FenceWaitStatus::DeviceRemoved)
        return QueueDrainOutcome { QueueDrainStatus::DeviceRemoved, 0u, false };
    if (ws == FenceWaitStatus::Exiting)
        return QueueDrainOutcome { QueueDrainStatus::TimedOut, next_val, true };
    if (is_device_removed_locked())
        return QueueDrainOutcome { QueueDrainStatus::DeviceRemoved, 0u, false };
    const bool has_valid = (g_internal_fence && g_internal_fence_id != 0u);
    if (has_valid)
    {
        if (out_fence != nullptr)
            *out_fence = g_internal_fence;
        if (out_fence_id != nullptr)
            *out_fence_id = g_internal_fence_id;
    }
    return QueueDrainOutcome { QueueDrainStatus::TimedOut, next_val, has_valid };
}

// 资源池 / 共享句柄 / CreateFeature 失败日志闸门（首 4 条 + 每 1024 条），避免重试时刷屏。
// 2026-12-20：先过计数闸门再构造消息字符串，避免被限流丢弃的失败仍执行 std::to_string / hex32。
template <typename Fn>
void log_pool_error(Fn &&make_msg)
{
    static std::atomic<std::uint32_t> s_pool_err_count { 0 };
    if (!allow_throttled_log(s_pool_err_count))
        return;
    log_line(blog::Level::Error, make_msg());
}

bool create_shared_texture_and_open(ID3D11Device *dev, ID3D12Device *d12, const PoolDesc &d,
                                    std::uint32_t w, std::uint32_t h,
                                    ComPtr<ID3D11Texture2D> &out_d11,
                                    ComPtr<ID3D12Resource> &out_d12)
{
    out_d11.Reset();
    out_d12.Reset();
    if (dev == nullptr || d12 == nullptr || w == 0 || h == 0)
        return false;
    D3D11_TEXTURE2D_DESC td {};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = d.fmt;
    td.SampleDesc.Count = 1;
    td.SampleDesc.Quality = 0;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = d.bind;
    td.CPUAccessFlags = 0;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    const HRESULT hr = dev->CreateTexture2D(&td, nullptr, out_d11.GetAddressOf());
    if (FAILED(hr) || !out_d11)
    {
        log_pool_error([&]() {
            return "ngx12_core pool_tex_fail name=" + std::string(d.name) +
                   " size=" + std::to_string(w) + "x" + std::to_string(h) +
                   " fmt=" + std::to_string(static_cast<unsigned>(d.fmt)) +
                   " hr=" + hex32(static_cast<std::uint32_t>(hr));
        });
        out_d11.Reset();
        out_d12.Reset();
        return false;
    }
    ComPtr<IDXGIResource1> dxgi_res;
    if (FAILED(out_d11.As(&dxgi_res)) || !dxgi_res)
    {
        out_d11.Reset();
        out_d12.Reset();
        return false;
    }
    HANDLE hnd = nullptr;
    const HRESULT hhr = dxgi_res->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &hnd);
    if (FAILED(hhr) || hnd == nullptr)
    {
        if (hnd != nullptr)
            CloseHandle(hnd);
        log_pool_error([&]() {
            return "ngx12_core pool_share_handle_fail name=" + std::string(d.name) +
                   " hr=" + hex32(static_cast<std::uint32_t>(hhr));
        });
        out_d11.Reset();
        out_d12.Reset();
        return false;
    }
    const HRESULT ohr = d12->OpenSharedHandle(hnd, IID_PPV_ARGS(out_d12.GetAddressOf()));
    CloseHandle(hnd);
    if (FAILED(ohr) || !out_d12)
    {
        log_pool_error([&]() {
            return "ngx12_core pool_open_fail name=" + std::string(d.name) +
                   " hr=" + hex32(static_cast<std::uint32_t>(ohr));
        });
        out_d11.Reset();
        out_d12.Reset();
        return false;
    }
    return true;
}

void update_dlssg_snapshot(bool valid, bool share_failed)
{
    std::lock_guard<std::mutex> lock(g_snap_mutex);
    if (!valid)
    {
        g_snap_depth.Reset();
        g_snap_motion.Reset();
        g_snap_rw = g_snap_rh = g_snap_dw = g_snap_dh = 0;
        g_snap_output_fmt = 0;
        g_snap_valid = false;
        g_snap_share_failed = share_failed;
        return;
    }
    g_snap_depth = g_inst.depth_d11;
    g_snap_motion = g_inst.motion_d11;
    g_snap_rw = g_inst.key.rw;
    g_snap_rh = g_inst.key.rh;
    g_snap_dw = g_inst.key.dw;
    g_snap_dh = g_inst.key.dh;
    g_snap_output_fmt = g_inst.key.output_fmt;
    g_snap_epoch = g_inst.pool_epoch;
    g_snap_valid = g_inst.depth_d11 && g_inst.motion_d11 && !share_failed;
    g_snap_share_failed = share_failed;
}

// ============================================================================
// 实例释放与重建（§44 / TODO-NGX 5.1：排空失败延后与单次回收）
// ============================================================================
void release_retired_pool_bundle(RetiredPoolBundle &bundle) noexcept
{
    if (bundle.feature != nullptr)
    {
        unsigned long ex = 0;
        const NVSDK_NGX_Result rc =
            guarded_release_feature(bundle.release_fn, bundle.feature, &ex);
        if (ex != 0)
            log_line(blog::Level::Warn,
                     "ngx12_core release_crash ex=" + hex32(static_cast<std::uint32_t>(ex)));
        else if (rc != NVSDK_NGX_Result_Success)
            log_line(blog::Level::Warn,
                     "ngx12_core release_fail rc=" + hex32(static_cast<std::uint32_t>(rc)));
        bundle.feature = nullptr;
    }
    bundle.release_fn = nullptr;

    bundle.color_d12.Reset();
    bundle.depth_d12.Reset();
    bundle.motion_d12.Reset();
    bundle.reactive_d12.Reset();
    bundle.output_d12.Reset();

    bundle.color_d11.Reset();
    bundle.depth_d11.Reset();
    bundle.motion_d11.Reset();
    bundle.reactive_d11.Reset();
    bundle.output_d11.Reset();
    bundle.output_pq_fallback.Reset();

    bundle.color_uav.Reset();
    bundle.depth_uav.Reset();
    bundle.motion_uav.Reset();
    bundle.reactive_uav.Reset();
    bundle.output_pq_fallback_uav.Reset();
    bundle.output_srv.Reset();
    bundle.depth_srv.Reset();

    for (DirectOutUav &entry : bundle.direct_out_uavs)
    {
        entry.src.Reset();
        entry.uav.Reset();
        entry.valid = false;
        entry.tick = 0;
    }

    bundle.cmd_list.Reset();
    for (int i = 0; i < 3; ++i)
        bundle.cmd_alloc[i].Reset();
    bundle.upscale_ts_heap.Reset();
    bundle.upscale_ts_readback.Reset();
    bundle.d12_queue.Reset();
    bundle.internal_fence.Reset();
    bundle.fence_d11_to_d12_d12.Reset();
    bundle.fence_d12_to_d11_d12.Reset();

    if (bundle.internal_fence_event != nullptr)
    {
        CloseHandle(bundle.internal_fence_event);
        bundle.internal_fence_event = nullptr;
    }
    for (int i = 0; i < 3; ++i)
    {
        if (bundle.slot_fence_events[i] != nullptr)
        {
            CloseHandle(bundle.slot_fence_events[i]);
            bundle.slot_fence_events[i] = nullptr;
        }
    }

    bundle.fence.Reset();
    bundle.device.Reset();
    bundle.d11_device.Reset();
}

void detach_retired_pool_bundle(RetiredPoolBundle &bundle) noexcept
{
    bundle.feature = nullptr;
    bundle.release_fn = nullptr;
    bundle.device.Detach();
    bundle.d11_device.Detach();
    bundle.fence.Detach();

    bundle.color_d12.Detach();
    bundle.depth_d12.Detach();
    bundle.motion_d12.Detach();
    bundle.reactive_d12.Detach();
    bundle.output_d12.Detach();

    bundle.color_d11.Detach();
    bundle.depth_d11.Detach();
    bundle.motion_d11.Detach();
    bundle.reactive_d11.Detach();
    bundle.output_d11.Detach();
    bundle.output_pq_fallback.Detach();

    bundle.color_uav.Detach();
    bundle.depth_uav.Detach();
    bundle.motion_uav.Detach();
    bundle.reactive_uav.Detach();
    bundle.output_pq_fallback_uav.Detach();
    bundle.output_srv.Detach();
    bundle.depth_srv.Detach();

    for (DirectOutUav &entry : bundle.direct_out_uavs)
    {
        entry.src.Detach();
        entry.uav.Detach();
        entry.valid = false;
        entry.tick = 0;
    }

    bundle.d12_queue.Detach();
    bundle.cmd_list.Detach();
    for (int i = 0; i < 3; ++i)
        bundle.cmd_alloc[i].Detach();
    bundle.upscale_ts_heap.Detach();
    bundle.upscale_ts_readback.Detach();
    bundle.internal_fence.Detach();
    bundle.fence_d11_to_d12_d12.Detach();
    bundle.fence_d12_to_d11_d12.Detach();
    bundle.internal_fence_event = nullptr;
    for (int i = 0; i < 3; ++i)
        bundle.slot_fence_events[i] = nullptr;
}

void reclaim_retired_generations_locked() noexcept
{
    if (g_exiting.load(std::memory_order_acquire) || g_retired_pools.empty())
        return;
    const std::size_t reclaimed = g_retired_pools.reclaim(
        [](const RetiredPoolBundle &bundle, std::uint64_t /*fence_id*/,
           std::uint64_t wait_value, bool has_valid_fence) -> FencePollResult
        {
            if ((bundle.device && FAILED(bundle.device->GetDeviceRemovedReason())) ||
                (bundle.d11_device && FAILED(bundle.d11_device->GetDeviceRemovedReason())))
                return FencePollResult::DeviceRemoved;
            if (!has_valid_fence || !bundle.fence)
                return FencePollResult::Pending;
            const std::uint64_t completed = bundle.fence->GetCompletedValue();
            if (is_fence_device_removed(completed))
                return FencePollResult::DeviceRemoved;
            return is_fence_value_reached(completed, wait_value)
                       ? FencePollResult::Completed
                       : FencePollResult::Pending;
        },
        [](RetiredPoolBundle &bundle)
        {
            release_retired_pool_bundle(bundle);
        });
    if (reclaimed > 0u)
    {
        static std::atomic<std::uint32_t> s_reclaim_log { 0 };
        if (allow_throttled_log(s_reclaim_log))
            log_line(blog::Level::Info,
                     "ngx12_core retired_pool_reclaimed count=" + std::to_string(reclaimed) +
                         " remaining=" + std::to_string(g_retired_pools.size()));
    }
}

void detach_src_srv_slots(SrcSrvSlot slots[4]) noexcept
{
    for (int i = 0; i < 4; ++i)
    {
        slots[i].src.Detach();
        slots[i].srv.Detach();
        slots[i].stencil_srv.Detach();
        slots[i].stencil_tried = false;
        slots[i].w = 0;
        slots[i].h = 0;
        slots[i].fmt = DXGI_FORMAT_UNKNOWN;
        slots[i].tick = 0;
    }
}

RetireAction retire_active_generation_locked(const QueueDrainOutcome *known_outcome,
                                             ComPtr<ID3D12Fence> known_fence = {},
                                             std::uint64_t known_fence_id = 0u)
{
    const bool was_gpu_submitted = g_inst.gpu_submitted;
    const bool had_feature = (g_inst.feature != nullptr);
    const bool was_pool_valid = g_inst.pool_valid;
    const std::uint64_t queue_id = g_d12_queue_id;

    RetiredPoolBundle bundle {};
    bundle.feature = g_inst.feature;
    g_inst.feature = nullptr;
    bundle.release_fn = g_entries.release;

    bundle.color_d12 = std::move(g_inst.color_d12);
    bundle.depth_d12 = std::move(g_inst.depth_d12);
    bundle.motion_d12 = std::move(g_inst.motion_d12);
    bundle.reactive_d12 = std::move(g_inst.reactive_d12);
    bundle.output_d12 = std::move(g_inst.output_d12);

    bundle.color_d11 = std::move(g_inst.color_d11);
    bundle.depth_d11 = std::move(g_inst.depth_d11);
    bundle.motion_d11 = std::move(g_inst.motion_d11);
    bundle.reactive_d11 = std::move(g_inst.reactive_d11);
    bundle.output_d11 = std::move(g_inst.output_d11);
    bundle.output_pq_fallback = std::move(g_inst.output_pq_fallback);

    bundle.color_uav = std::move(g_inst.color_uav);
    bundle.depth_uav = std::move(g_inst.depth_uav);
    bundle.motion_uav = std::move(g_inst.motion_uav);
    bundle.reactive_uav = std::move(g_inst.reactive_uav);
    bundle.output_pq_fallback_uav = std::move(g_inst.output_pq_fallback_uav);
    bundle.output_srv = std::move(g_inst.output_srv);
    bundle.depth_srv = std::move(g_inst.depth_srv);

    for (int i = 0; i < 4; ++i)
    {
        bundle.direct_out_uavs[i].src = std::move(g_inst.direct_out_uavs[i].src);
        bundle.direct_out_uavs[i].uav = std::move(g_inst.direct_out_uavs[i].uav);
        g_inst.direct_out_uavs[i].valid = false;
        g_inst.direct_out_uavs[i].tick = 0;
    }

    g_inst.cam_tracker.reset();
    g_inst.sr_mv_dequant_logged = false;
    g_inst.sr_cloth_repair_logged = false;
    g_inst.direct_out_tick = 0;
    g_inst.direct_out_logged = false;
    g_inst.pool_valid = false;
    // 2026-12-20（重建清零）：资源池/feature 释放后清零连续评估失败计数，避免重建后首帧沿用旧失败计数。
    g_inst.eval_fail_streak = 0;
    g_inst.gpu_submitted = false;
    g_inst.has_untracked_submit = false;
    g_inst.last_submit_d12_to_d11_val = 0;
    ++g_inst.pool_epoch;

    auto finish_detach = [&]() -> RetireAction
    {
        detach_src_srv_slots(g_inst.depth_src_srvs);
        detach_src_srv_slots(g_inst.motion_src_srvs);
        detach_retired_pool_bundle(bundle);
        return RetireAction::DetachForExit;
    };

    if (g_exiting.load(std::memory_order_acquire))
        return finish_detach();

    const bool has_res = bundle.has_resources();
    if (!has_res)
    {
        // 2026-12-25：池释放时同步清空 depth_src_srvs / motion_src_srvs 格式与槽，防止复用旧格式标记或悬空历史。
        for (SrcSrvSlot &slot : g_inst.depth_src_srvs)
            slot = SrcSrvSlot {};
        for (SrcSrvSlot &slot : g_inst.motion_src_srvs)
            slot = SrcSrvSlot {};
        if (was_pool_valid)
            update_dlssg_snapshot(false, g_inst.pool_share_failed);
        return RetireAction::ReleaseNow;
    }

    const bool needs_drain = was_gpu_submitted || had_feature;
    QueueDrainOutcome outcome {};
    ComPtr<ID3D12Fence> drain_fence;
    std::uint64_t drain_fence_id = 0u;
    if (needs_drain)
    {
        if (known_outcome != nullptr)
        {
            outcome = *known_outcome;
            drain_fence = std::move(known_fence);
            drain_fence_id = known_fence_id;
        }
        else
        {
            outcome = drain_queue_for_retire_locked(&drain_fence, &drain_fence_id);
        }
    }

    const RetireAction action =
        decide_retire_action(outcome, g_exiting.load(std::memory_order_acquire));
    if (action == RetireAction::DetachForExit)
        return finish_detach();

    for (SrcSrvSlot &slot : g_inst.depth_src_srvs)
        slot = SrcSrvSlot {};
    for (SrcSrvSlot &slot : g_inst.motion_src_srvs)
        slot = SrcSrvSlot {};
    update_dlssg_snapshot(false, g_inst.pool_share_failed);

    if (action == RetireAction::ReleaseNow)
    {
        release_retired_pool_bundle(bundle);
        return RetireAction::ReleaseNow;
    }

    // 排空未确证且设备未移除：严禁提前释放，挂入受限退休队列等待同围栏达标或设备移除。
    bundle.device = g_external_d12;
    bundle.d11_device = g_d11_device;
    const bool has_valid_fence =
        (action == RetireAction::DeferWithFence && drain_fence && drain_fence_id != 0u);
    if (has_valid_fence)
        bundle.fence = std::move(drain_fence);
    else
        bundle.fence.Reset();
    const std::uint64_t rec_fence_id = has_valid_fence ? drain_fence_id : 0u;
    const std::uint64_t rec_wait_val = has_valid_fence ? outcome.wait_value : 0u;
    const bool enqueued = g_retired_pools.enqueue(
        std::move(bundle), queue_id, rec_fence_id, rec_wait_val, has_valid_fence);
    static std::atomic<std::uint32_t> s_idle_fail_count { 0 };
    const std::uint32_t n = s_idle_fail_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 4u || (n % 256u) == 0u)
        log_line(blog::Level::Warn,
                 "ngx12_core wait_queue_idle_fail n=" + std::to_string(n) +
                     " status=" + std::to_string(static_cast<int>(outcome.status)) +
                     " valid_fence=" + std::to_string(has_valid_fence ? 1 : 0) +
                     " queue_id=" + std::to_string(queue_id) +
                     " fence_id=" + std::to_string(rec_fence_id) +
                     " wait_val=" + std::to_string(rec_wait_val) +
                     " retired=" + std::to_string(g_retired_pools.size()));
    if (!enqueued)
    {
        // 极端情况下退休队列已满：宁可泄漏也不释放仍在途的 GPU 资源，避免 UAF 崩溃。
        log_line(blog::Level::Error,
                 "ngx12_core retired_pool_full_detach queue_id=" + std::to_string(queue_id));
        detach_retired_pool_bundle(bundle);
    }
    return action;
}

RetireAction release_feature_and_pool_locked()
{
    return retire_active_generation_locked(nullptr);
}

void release_device_objects_locked()
{
    const RetireAction last_action = release_feature_and_pool_locked();
    if (last_action == RetireAction::DetachForExit || g_exiting.load(std::memory_order_acquire))
    {
        g_retired_pools.detach_all(detach_retired_pool_bundle);
        g_params = nullptr;
        g_params_owned = false;
        g_caps_params = nullptr;
        g_inited = false;

        g_inst.cb.Detach();
        g_inst.motion_cb.Detach();
        g_inst.cb_uploaded_depth = std::numeric_limits<float>::quiet_NaN();
        g_inst.cb_uploaded_flip = std::numeric_limits<float>::quiet_NaN();
        g_inst.motion_cb_uploaded_flip = std::numeric_limits<float>::quiet_NaN();
        detach_src_srv_slots(g_inst.depth_src_srvs);
        detach_src_srv_slots(g_inst.motion_src_srvs);
        detach_src_srv_slots(g_inst.color_src_srvs);
        g_inst.first_frame = true;
        g_inst.create_fail_latch.reset();
        g_inst.feature_flags_valid = false;
        g_inst.created_render_preset = 0;
        g_inst.eval_fail_streak = 0;
        g_inst.frame_count = 0;
        g_inst.last_instance_key = 0;
        g_inst.gpu_submitted = false;
        g_inst.has_untracked_submit = false;
        g_inst.last_submit_d12_to_d11_val = 0;

        g_cmd_list.Detach();
        for (int i = 0; i < 3; ++i)
        {
            g_cmd_alloc[i].Detach();
            g_slot_fence_val[i] = 0;
            g_slot_ts_recorded[i] = false;
        }
        g_upscale_ts_heap.Detach();
        g_upscale_ts_readback.Detach();
        g_upscale_ts_freq = 0;
        g_upscale_ts_init_attempted = false;
        g_upscale_ts_seq = 0;
        g_upscale_latest_ms.store(0.0f, std::memory_order_relaxed);
        g_upscale_avg_ms.store(0.0f, std::memory_order_relaxed);
        g_d12_queue.Detach();
        g_internal_fence.Detach();
        g_fence_d11_to_d12_d12.Detach();
        g_fence_d11_to_d12_d11.Detach();
        g_fence_d12_to_d11_d12.Detach();
        g_fence_d12_to_d11_d11.Detach();
        (void)g_internal_fence_event.exchange(nullptr, std::memory_order_acq_rel);
        for (int i = 0; i < 3; ++i)
            (void)g_slot_fence_events[i].exchange(nullptr, std::memory_order_acq_rel);
        g_internal_val = 0;
        g_d11_to_d12_val = 0;
        g_d12_to_d11_val = 0;
        g_d12_queue_id = 0;
        g_internal_fence_id = 0;
        g_d12_to_d11_fence_id = 0;

        g_d11_ctx4.Detach();
        g_d11_device5.Detach();
        g_d11_device.Detach();
        g_cached_d11_ctx = nullptr;
        g_d11_ctx_tid.store(0, std::memory_order_release);
        g_range_cache = OptimalRangeCache {};
        return;
    }

    // 先非阻塞回收已达标旧槽，避免把当前设备级对象无谓延后挂载到已完成槽位。
    const bool had_pending_before_reclaim =
        (g_d12_queue_id != 0u && g_retired_pools.has_pending_for_queue(g_d12_queue_id));
    reclaim_retired_generations_locked();
    const bool reclaimed_last_pending =
        had_pending_before_reclaim && !g_retired_pools.has_pending_for_queue(g_d12_queue_id);

    if (g_params != nullptr && g_params_owned && g_entries.destroy != nullptr)
    {
        unsigned long ex = 0;
        const NVSDK_NGX_Result drc = guarded_destroy_params(g_entries.destroy, g_params, &ex);
        if (ex != 0 || drc != NVSDK_NGX_Result_Success)
        {
            static std::atomic<std::uint32_t> s_destroy_params_log { 0 };
            if (allow_throttled_log(s_destroy_params_log))
                log_line(blog::Level::Warn,
                         "ngx12_core destroy_params_fail ex=" +
                             hex32(static_cast<std::uint32_t>(ex)) +
                             " rc=" + hex32(static_cast<std::uint32_t>(drc)));
        }
    }
    g_params = nullptr;
    g_params_owned = false;
    g_caps_params = nullptr;
    g_inited = false;

    g_inst.cb.Reset();
    g_inst.motion_cb.Reset();
    g_inst.cb_uploaded_depth = std::numeric_limits<float>::quiet_NaN();
    g_inst.cb_uploaded_flip = std::numeric_limits<float>::quiet_NaN();
    g_inst.motion_cb_uploaded_flip = std::numeric_limits<float>::quiet_NaN();
    for (int i = 0; i < 4; ++i)
    {
        g_inst.depth_src_srvs[i] = SrcSrvSlot {};
        g_inst.motion_src_srvs[i] = SrcSrvSlot {};
        g_inst.color_src_srvs[i] = SrcSrvSlot {};
    }
    g_inst.first_frame = true;
    g_inst.create_fail_latch.reset();
    g_inst.feature_flags_valid = false;
    g_inst.created_render_preset = 0;
    g_inst.eval_fail_streak = 0;
    g_inst.frame_count = 0;
    g_inst.last_instance_key = 0;

    // 设备未移除且该队列仍存在未完成退休槽时，将设备级在途 GPU 对象与 4 个围栏事件句柄
    // 一并挂入该槽延迟释放/关闭，防止命令队列/分配器或事件句柄在 GPU 仍在使用时被销毁。
    const bool dev_removed = is_device_removed_locked();
    RetiredPoolBundle *target_slot = nullptr;
    if (!dev_removed && g_d12_queue_id != 0u)
        target_slot = g_retired_pools.find_pending_for_queue(g_d12_queue_id);
    if (target_slot != nullptr)
    {
        target_slot->d12_queue = std::move(g_d12_queue);
        target_slot->cmd_list = std::move(g_cmd_list);
        for (int i = 0; i < 3; ++i)
            target_slot->cmd_alloc[i] = std::move(g_cmd_alloc[i]);
        target_slot->upscale_ts_heap = std::move(g_upscale_ts_heap);
        target_slot->upscale_ts_readback = std::move(g_upscale_ts_readback);
        target_slot->internal_fence = std::move(g_internal_fence);
        target_slot->fence_d11_to_d12_d12 = std::move(g_fence_d11_to_d12_d12);
        target_slot->fence_d12_to_d11_d12 = std::move(g_fence_d12_to_d11_d12);
        target_slot->internal_fence_event =
            g_internal_fence_event.exchange(nullptr, std::memory_order_acq_rel);
        for (int i = 0; i < 3; ++i)
            target_slot->slot_fence_events[i] =
                g_slot_fence_events[i].exchange(nullptr, std::memory_order_acq_rel);
        if (!target_slot->device)
            target_slot->device = g_external_d12;
        if (!target_slot->d11_device)
            target_slot->d11_device = g_d11_device;
        g_d12_queue_id = 0u;
        g_internal_fence_id = 0u;
        g_d12_to_d11_fence_id = 0u;
    }
    else if (last_action == RetireAction::ReleaseNow || dev_removed || reclaimed_last_pending)
    {
        g_cmd_list.Reset();
        for (int i = 0; i < 3; ++i)
            g_cmd_alloc[i].Reset();
        g_upscale_ts_heap.Reset();
        g_upscale_ts_readback.Reset();
        g_d12_queue.Reset();
        g_internal_fence.Reset();
        g_fence_d11_to_d12_d12.Reset();
        g_fence_d12_to_d11_d12.Reset();
        if (HANDLE ev = g_internal_fence_event.exchange(nullptr, std::memory_order_acq_rel))
            CloseHandle(ev);
        for (int i = 0; i < 3; ++i)
        {
            if (HANDLE ev = g_slot_fence_events[i].exchange(nullptr, std::memory_order_acq_rel))
                CloseHandle(ev);
        }
        g_d12_queue_id = 0u;
        g_internal_fence_id = 0u;
        g_d12_to_d11_fence_id = 0u;
    }
    else
    {
        // 极端退避：enqueue 失败导致未命中 pending 槽且排空未确证，仅 Detach 避免释放/关闭在途对象。
        g_cmd_list.Detach();
        for (int i = 0; i < 3; ++i)
            g_cmd_alloc[i].Detach();
        g_upscale_ts_heap.Detach();
        g_upscale_ts_readback.Detach();
        g_d12_queue.Detach();
        g_internal_fence.Detach();
        g_fence_d11_to_d12_d12.Detach();
        g_fence_d12_to_d11_d12.Detach();
        (void)g_internal_fence_event.exchange(nullptr, std::memory_order_acq_rel);
        for (int i = 0; i < 3; ++i)
            (void)g_slot_fence_events[i].exchange(nullptr, std::memory_order_acq_rel);
        g_d12_queue_id = 0u;
        g_internal_fence_id = 0u;
        g_d12_to_d11_fence_id = 0u;
    }

    for (int i = 0; i < 3; ++i)
    {
        g_slot_fence_val[i] = 0;
        g_slot_ts_recorded[i] = false;
    }
    g_upscale_ts_freq = 0;
    g_upscale_ts_init_attempted = false;
    g_upscale_ts_seq = 0;
    g_upscale_latest_ms.store(0.0f, std::memory_order_relaxed);
    g_upscale_avg_ms.store(0.0f, std::memory_order_relaxed);
    g_fence_d11_to_d12_d11.Reset();
    g_fence_d12_to_d11_d11.Reset();
    g_internal_val = 0;
    g_d11_to_d12_val = 0;
    g_d12_to_d11_val = 0;

    // 2026-12-20：设备释放/切换前清掉 NgxShaders 缓存的 D3D11 ComputeShader，
    // 防止外部设备重建或设备切换后复用旧设备上的 CS 对象。
    if (g_d11_device)
        ngxshaders::on_device_lost();
    g_d11_ctx4.Reset();
    g_d11_device5.Reset();
    g_d11_device.Reset();
    g_cached_d11_ctx = nullptr;
    g_d11_ctx_tid.store(0, std::memory_order_release);
    g_range_cache = OptimalRangeCache {};
}

// 2026-12-20（设备丢失恢复）：检测 D3D11/D3D12 任一设备是否被移除；若是则仅释放设备级对象
// 并复位一次性放手闸门，不锁存 g_release_all，让上层可在设备重建后自动恢复。
bool check_and_handle_device_removed_locked()
{
    if (!g_exiting.load(std::memory_order_acquire))
        reclaim_retired_generations_locked();
    HRESULT drr11 = S_OK;
    HRESULT drr12 = S_OK;
    bool removed = false;
    if (g_d11_device)
    {
        drr11 = g_d11_device->GetDeviceRemovedReason();
        if (FAILED(drr11))
            removed = true;
    }
    if (g_external_d12)
    {
        drr12 = g_external_d12->GetDeviceRemovedReason();
        if (FAILED(drr12))
            removed = true;
    }
    if (!removed)
        return false;
    static std::atomic<std::uint32_t> s_dev_removed_log { 0 };
    if (allow_throttled_log(s_dev_removed_log))
        log_line(blog::Level::Warn,
                 "ngx12_core dev_removed drr11=" + hex32(static_cast<std::uint32_t>(drr11)) +
                     " drr12=" + hex32(static_cast<std::uint32_t>(drr12)));
    release_device_objects_locked();
    g_let_go_released.store(false, std::memory_order_release);
    return true;
}

// ============================================================================
// 初始化（LUID 校验 -> 队列/围栏 -> FeatureRequirements -> Init_Ext -> 参数）
// ============================================================================
bool ensure_init_locked()
{
    if (g_inited)
        return true;
    if (g_release_all.load(std::memory_order_acquire) ||
        g_param_guard_tripped.load(std::memory_order_acquire))
        return false;
    if (!g_external_d12 || !g_d11_device || !g_d11_device5 || !g_d11_ctx4)
        return false;

    // 2026-12-20（设备丢失恢复）：初始化阶段若任一设备已被移除，只释放设备对象、不锁存
    // g_release_all，避免已移除的 D3D12 设备被误判为永久初始化失败。
    auto handle_dev_removed_init = []() -> bool
    {
        HRESULT drr11 = S_OK;
        HRESULT drr12 = S_OK;
        bool removed = false;
        if (g_d11_device)
        {
            drr11 = g_d11_device->GetDeviceRemovedReason();
            if (FAILED(drr11))
                removed = true;
        }
        if (g_external_d12)
        {
            drr12 = g_external_d12->GetDeviceRemovedReason();
            if (FAILED(drr12))
                removed = true;
        }
        if (!removed)
            return false;
        static std::atomic<std::uint32_t> s_dev_removed_init_log { 0 };
        if (allow_throttled_log(s_dev_removed_init_log))
            log_line(blog::Level::Warn,
                     "ngx12_core dev_removed_init drr11=" +
                         hex32(static_cast<std::uint32_t>(drr11)) +
                         " drr12=" + hex32(static_cast<std::uint32_t>(drr12)));
        release_device_objects_locked();
        return true;
    };
    if (handle_dev_removed_init())
        return false;

    auto fail_init = [](const std::string &msg) -> bool
    {
        g_release_all.store(true, std::memory_order_release);
        g_let_go_released.store(true, std::memory_order_release);
        log_line(blog::Level::Error, msg);
        release_device_objects_locked();
        return false;
    };

    // 1) LUID 校验：确保外部 D3D12 设备与游戏 D3D11 设备在同一物理 GPU 上。
    const LUID luid12 = g_external_d12->GetAdapterLuid();
    {
        ComPtr<IDXGIDevice> dxgi_dev;
        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(g_d11_device.As(&dxgi_dev)) || !dxgi_dev ||
            FAILED(dxgi_dev->GetAdapter(&adapter)) || !adapter)
        {
            return fail_init("ngx12_core init_failed step=d11_adapter");
        }
        DXGI_ADAPTER_DESC adesc {};
        adapter->GetDesc(&adesc);
        if (adesc.AdapterLuid.LowPart != luid12.LowPart ||
            adesc.AdapterLuid.HighPart != luid12.HighPart)
        {
            return fail_init("ngx12_core init_failed step=luid_mismatch");
        }
    }

    if (!ensure_provider_bound())
        return false;

    // 2) 在共享外部 D3D12 设备上创建异步命令队列、3 槽命令环与两条单向共享围栏。
    D3D12_COMMAND_QUEUE_DESC qd {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    qd.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    if (FAILED(g_external_d12->CreateCommandQueue(
                   &qd, IID_PPV_ARGS(g_d12_queue.ReleaseAndGetAddressOf()))) ||
        !g_d12_queue)
    {
        if (handle_dev_removed_init())
            return false;
        return fail_init("ngx12_core init_failed step=create_queue");
    }
    g_d12_queue_id = ++g_queue_id_seq;
    for (int i = 0; i < 3; ++i)
    {
        if (FAILED(g_external_d12->CreateCommandAllocator(
                       D3D12_COMMAND_LIST_TYPE_DIRECT,
                       IID_PPV_ARGS(g_cmd_alloc[i].ReleaseAndGetAddressOf()))) ||
            !g_cmd_alloc[i])
        {
            if (handle_dev_removed_init())
                return false;
            return fail_init("ngx12_core init_failed step=create_allocator");
        }
    }
    if (FAILED(g_external_d12->CreateCommandList(
                   0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_cmd_alloc[0].Get(), nullptr,
                   IID_PPV_ARGS(g_cmd_list.ReleaseAndGetAddressOf()))) ||
        !g_cmd_list)
    {
        if (handle_dev_removed_init())
            return false;
        return fail_init("ngx12_core init_failed step=create_cmdlist");
    }
    const HRESULT cl_hr = g_cmd_list->Close();
    if (FAILED(cl_hr))
    {
        if (handle_dev_removed_init())
            return false;
        return fail_init("ngx12_core init_failed step=close_cmdlist hr=" +
                         hex32(static_cast<std::uint32_t>(cl_hr)));
    }

    if (FAILED(g_external_d12->CreateFence(
                   0, D3D12_FENCE_FLAG_NONE,
                   IID_PPV_ARGS(g_internal_fence.ReleaseAndGetAddressOf()))) ||
        !g_internal_fence)
    {
        if (handle_dev_removed_init())
            return false;
        return fail_init("ngx12_core init_failed step=create_fence");
    }
    g_internal_fence_id = ++g_fence_id_seq;
    const HANDLE internal_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (internal_ev == nullptr)
    {
        if (handle_dev_removed_init())
            return false;
        return fail_init("ngx12_core init_failed step=create_event");
    }
    g_internal_fence_event.store(internal_ev, std::memory_order_release);
    for (int i = 0; i < 3; ++i)
    {
        const HANDLE slot_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (slot_ev == nullptr)
        {
            if (handle_dev_removed_init())
                return false;
            return fail_init("ngx12_core init_failed step=create_slot_event");
        }
        // 成功后立即存入全局原子槽位，确保后续任一初始化步骤失败时
        // release_device_objects_locked() 可统一回收全部已建句柄，零泄漏。
        g_slot_fence_events[i].store(slot_ev, std::memory_order_release);
    }

    auto make_shared_fence = [&fail_init, &handle_dev_removed_init](
                                 const char *step, ComPtr<ID3D12Fence> &f12,
                                 ComPtr<ID3D11Fence> &f11) -> bool
    {
        if (FAILED(g_external_d12->CreateFence(
                       0, D3D12_FENCE_FLAG_SHARED,
                       IID_PPV_ARGS(f12.ReleaseAndGetAddressOf()))) ||
            !f12)
        {
            if (handle_dev_removed_init())
                return false;
            return fail_init(std::string("ngx12_core init_failed step=") + step);
        }
        HANDLE fh = nullptr;
        const HRESULT hhr =
            g_external_d12->CreateSharedHandle(f12.Get(), nullptr, GENERIC_ALL, nullptr, &fh);
        if (FAILED(hhr) || fh == nullptr)
        {
            if (fh != nullptr)
                CloseHandle(fh);
            if (handle_dev_removed_init())
                return false;
            return fail_init(std::string("ngx12_core init_failed step=") + step +
                             " hr=" + hex32(static_cast<std::uint32_t>(hhr)));
        }
        const HRESULT ohr =
            g_d11_device5->OpenSharedFence(fh, IID_PPV_ARGS(f11.ReleaseAndGetAddressOf()));
        CloseHandle(fh);
        if (FAILED(ohr) || !f11)
        {
            if (handle_dev_removed_init())
                return false;
            return fail_init(std::string("ngx12_core init_failed step=") + step +
                             "_open_d11 hr=" + hex32(static_cast<std::uint32_t>(ohr)));
        }
        return true;
    };
    if (!make_shared_fence("create_shared_fence_d11_to_d12", g_fence_d11_to_d12_d12,
                           g_fence_d11_to_d12_d11))
        return false;
    if (!make_shared_fence("create_shared_fence_d12_to_d11", g_fence_d12_to_d11_d12,
                           g_fence_d12_to_d11_d11))
        return false;
    g_d12_to_d11_fence_id = ++g_fence_id_seq;

    // 3) 组装 FeatureCommonInfo：PathListInfo 需同时含 NVIDIA\DLSS 与 NVIDIA\Streamline 目录
    //    （先 slSetD3DDevice 再 Init_Ext 时缺 Streamline 目录会导致 CreateFeature 返回
    //    0xBAD0000B，2026-12-20 实测）。
    std::vector<std::wstring> dir_storage;
    std::vector<const wchar_t *> dir_ptrs;
    build_feature_dirs(dir_storage, dir_ptrs);
    NVSDK_NGX_FeatureCommonInfo fc {};
    fc.PathListInfo.Path = dir_ptrs.empty() ? nullptr : dir_ptrs.data();
    fc.PathListInfo.Length = static_cast<unsigned int>(dir_ptrs.size());
    fc.InternalData = nullptr;
    fc.LoggingInfo.LoggingCallback = nullptr;
    fc.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_OFF;
    fc.LoggingInfo.DisableOtherLoggingSinks = false;

    const std::wstring appdata = resolve_appdata_path();
    if (appdata.empty())
    {
        return fail_init("ngx12_core init_failed step=appdata");
    }

    // 4) GetFeatureRequirements + 准入闸门（NgxRefuseUnsupported）。
    {
        ComPtr<IDXGIDevice> dxgi_dev;
        ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(g_d11_device.As(&dxgi_dev)) && dxgi_dev &&
            SUCCEEDED(dxgi_dev->GetAdapter(&adapter)) && adapter)
        {
            NVSDK_NGX_FeatureDiscoveryInfo di {};
            di.SDKVersion = NVSDK_NGX_Version_API;
            di.FeatureID = NVSDK_NGX_Feature_SuperSampling;
            di.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Application_Id;
            di.Identifier.v.ApplicationId = g_app_id;
            di.ApplicationDataPath = appdata.c_str();
            di.FeatureInfo = &fc;
            NVSDK_NGX_FeatureRequirement req {};
            unsigned long ex = 0;
            const NVSDK_NGX_Result rrc =
                guarded_get_feature_req(g_entries.req, adapter.Get(), &di, &req, &ex);
            const int ok = (ex == 0 && rrc == NVSDK_NGX_Result_Success) ? 1 : 0;
            const unsigned raw = ok ? static_cast<unsigned>(req.FeatureSupported) : 0u;
            const ngx_gate::Decision dec = ngx_gate::decide(g_provider_proxy, ok, raw);
            if (g_refuse_unsupported && dec == ngx_gate::Decision::Refuse)
            {
                return fail_init("ngx12_core init_refused reason=" +
                                 std::string(ngx_gate::refusal_reason(raw)) +
                                 " raw=" + hex32(raw) +
                                 " min_arch=" + std::to_string(req.MinHWArchitecture) +
                                 " proxy=" + std::to_string(g_provider_proxy));
            }
        }
    }

    // 5) NVSDK_NGX_D3D12_Init_Ext（真实 NGX 需 500ms 沉降等待）。
    unsigned long init_ex = 0;
    const NVSDK_NGX_Result init_rc = guarded_init_ext(
        g_entries.init_ext, g_app_id, appdata.c_str(), g_external_d12.Get(),
        NVSDK_NGX_Version_API, &fc, &init_ex);
    if (init_ex != 0 || init_rc != NVSDK_NGX_Result_Success)
    {
        return fail_init("ngx12_core init_failed step=init_ext ex=" +
                         hex32(static_cast<std::uint32_t>(init_ex)) +
                         " rc=" + hex32(static_cast<std::uint32_t>(init_rc)));
    }
    const int settle_ms = ngx_provider_pick::settle_wait_ms(g_provider_proxy);
    if (settle_ms > 0)
        Sleep(static_cast<DWORD>(settle_ms));

    // 6) GetCapabilityParameters + SuperSampling.Available。
    unsigned long caps_ex = 0;
    const NVSDK_NGX_Result caps_rc =
        guarded_get_caps(g_entries.get_caps, &g_caps_params, &caps_ex);
    if (caps_ex != 0 || caps_rc != NVSDK_NGX_Result_Success || g_caps_params == nullptr)
    {
        return fail_init("ngx12_core init_failed step=get_caps ex=" +
                         hex32(static_cast<std::uint32_t>(caps_ex)) +
                         " rc=" + hex32(static_cast<std::uint32_t>(caps_rc)));
    }
    int avail = 0;
    unsigned long get_ex = 0;
    const NVSDK_NGX_Result avail_rc = guarded_param_get_i32(
        g_caps_params, NVSDK_NGX_Parameter_SuperSampling_Available, &avail, &get_ex);
    note_param_guard(get_ex);
    if (get_ex != 0 || avail_rc != NVSDK_NGX_Result_Success || avail == 0)
    {
        return fail_init("ngx12_core init_failed step=unavailable avail_rc=" +
                         hex32(static_cast<std::uint32_t>(avail_rc)) +
                         " avail=" + std::to_string(avail));
    }

    // 7) AllocateParameters（独立于 g_caps_params，避免区间查询污染 CreateFeature 参数袋）。
    if (g_entries.alloc != nullptr)
    {
        NVSDK_NGX_Parameter *alloc_p = nullptr;
        unsigned long aex = 0;
        const NVSDK_NGX_Result arc = guarded_alloc_params(g_entries.alloc, &alloc_p, &aex);
        if (aex == 0 && arc == NVSDK_NGX_Result_Success && alloc_p != nullptr)
        {
            g_params = alloc_p;
            g_params_owned = true;
        }
    }
    if (g_params == nullptr)
    {
        g_params = g_caps_params;
        g_params_owned = false;
    }

    g_inited = true;
    log_lifecycle("ngx12_core init ok=1 provider=" + g_provider_kind +
                  " proxy=" + std::to_string(g_provider_proxy) +
                  " dirs=" + std::to_string(dir_ptrs.size()));
    return true;
}

// ============================================================================
// 选档（区间查询 + 比例表回退）
// ============================================================================
bool query_optimal_range(NVSDK_NGX_Parameter *p, std::uint32_t dw, std::uint32_t dh,
                         int perf_quality, ngx_param_map::RenderRange *out)
{
    if (p == nullptr || out == nullptr)
        return false;
    void *callback = nullptr;
    unsigned long ex = 0;
    const NVSDK_NGX_Result cb_get_rc =
        guarded_param_get_ptr(p, NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &callback, &ex);
    note_param_guard(ex);
    if (ex != 0 || cb_get_rc != NVSDK_NGX_Result_Success || callback == nullptr)
        return false;
    if (!set_u32(p, NVSDK_NGX_Parameter_Width, dw) ||
        !set_u32(p, NVSDK_NGX_Parameter_Height, dh) ||
        !set_i32(p, NVSDK_NGX_Parameter_PerfQualityValue, perf_quality) ||
        !set_i32(p, NVSDK_NGX_Parameter_RTXValue, 0))
        return false;

    const auto cb = reinterpret_cast<PFN_NVSDK_NGX_DLSS_GetOptimalSettingsCallback>(callback);
    unsigned long cb_ex = 0;
    const NVSDK_NGX_Result rc = guarded_optimal_cb(cb, p, &cb_ex);
    note_param_guard(cb_ex);
    if (cb_ex != 0 || rc != NVSDK_NGX_Result_Success)
        return false;

    unsigned int ow = 0, oh = 0;
    if (!get_u32(p, NVSDK_NGX_Parameter_OutWidth, &ow))
        return false;
    if (!get_u32(p, NVSDK_NGX_Parameter_OutHeight, &oh))
        return false;
    unsigned int mxw = ow, mxh = oh, mnw = ow, mnh = oh;
    (void)get_u32(p, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Width, &mxw);
    (void)get_u32(p, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Height, &mxh);
    (void)get_u32(p, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Width, &mnw);
    (void)get_u32(p, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Height, &mnh);
    if (g_param_guard_tripped.load(std::memory_order_relaxed))
        return false;
    out->opt_w = ow;
    out->opt_h = oh;
    out->min_w = mnw;
    out->min_h = mnh;
    out->max_w = mxw;
    out->max_h = mxh;
    return out->opt_w != 0 && out->opt_h != 0 && out->min_w != 0 && out->min_h != 0 &&
           out->max_w != 0 && out->max_h != 0 && out->min_w <= out->max_w && out->min_h <= out->max_h;
}

int refresh_optimal_ranges(std::uint32_t dw, std::uint32_t dh)
{
    OptimalRangeCache &c = g_range_cache;
    if (c.valid && c.dw == dw && c.dh == dh)
        return ngx_param_map::kPerfQualityCount - c.fails;
    c = OptimalRangeCache {};
    c.dw = dw;
    c.dh = dh;
    if (dw == 0 || dh == 0 || g_caps_params == nullptr || g_caps_params == g_params)
        return 0;
    int fails = 0;
    for (int i = 0; i < ngx_param_map::kPerfQualityCount; ++i)
    {
        ngx_param_map::RenderRange r {};
        const bool ok = query_optimal_range(g_caps_params, dw, dh, i, &r);
        c.q[i].ok = ok;
        c.q[i].range = ok ? r : ngx_param_map::RenderRange {};
        if (!ok)
            ++fails;
    }
    c.fails = fails;
    c.valid = true;
    return ngx_param_map::kPerfQualityCount - fails;
}

int resolve_create_quality(std::uint32_t rw, std::uint32_t rh, std::uint32_t dw, std::uint32_t dh)
{
    const int ranges_ok = refresh_optimal_ranges(dw, dh);
    const ngx_param_map::QualityDecision dec = ngx_param_map::decide_create_quality(
        g_range_cache.q, ngx_param_map::kPerfQualityCount, ranges_ok, rw, rh, dw);
    return dec.pq;
}

bool resolve_is_hdr(bool pq_linear) noexcept
{
    return pq_linear || (g_hdr_mode == 1);
}

bool want_pq_linear_chain(ID3D11Device *dev, DXGI_FORMAT color_fmt, DXGI_FORMAT output_fmt)
{
    return g_pq_chain.load(std::memory_order_relaxed) &&
           g_swapchain_hdr_state.load(std::memory_order_acquire) == 2u &&
           mv_precision::is_pq_input_color_format(static_cast<std::uint32_t>(color_fmt)) &&
           is_r10g10b10a2_family(static_cast<std::uint32_t>(output_fmt)) &&
           ngxshaders::ensure_pq_shaders(dev, g_use_reactive, &ngx12_shader_log_cb);
}

// ============================================================================
// D3D11 SRV / 常量缓冲 / 资源池 / Feature 创建
// ============================================================================
SrcSrvSlot *find_or_alloc_slot(SrcSrvSlot slots[4], ID3D11Texture2D *src, std::uint64_t &tick)
{
    ++tick;
    SrcSrvSlot *free_slot = nullptr;
    std::uint64_t oldest_tick = UINT64_MAX;
    SrcSrvSlot *oldest = nullptr;
    for (int i = 0; i < 4; ++i)
    {
        if (slots[i].src.Get() == src && slots[i].srv != nullptr)
        {
            slots[i].tick = tick;
            return &slots[i];
        }
        if (slots[i].srv == nullptr && free_slot == nullptr)
            free_slot = &slots[i];
        if (slots[i].srv != nullptr && slots[i].tick < oldest_tick)
        {
            oldest_tick = slots[i].tick;
            oldest = &slots[i];
        }
    }
    SrcSrvSlot *slot = (free_slot != nullptr) ? free_slot : oldest;
    if (slot == nullptr)
        slot = &slots[0];
    slot->srv.Reset();
    slot->stencil_srv.Reset();
    slot->stencil_tried = false;
    slot->src = src;
    slot->w = 0;
    slot->h = 0;
    slot->fmt = DXGI_FORMAT_UNKNOWN;
    slot->tick = tick;
    return slot;
}

bool ensure_depth_srv(ID3D11Texture2D *depth, SrcSrvSlot **out_slot)
{
    if (depth == nullptr || !g_d11_device || out_slot == nullptr)
        return false;
    SrcSrvSlot *slot = find_or_alloc_slot(g_inst.depth_src_srvs, depth, g_inst.depth_src_tick);
    if (slot->srv != nullptr)
    {
        *out_slot = slot;
        return true;
    }
    D3D11_TEXTURE2D_DESC td {};
    depth->GetDesc(&td);
    bool mapped = false;
    const DXGI_FORMAT srv_fmt = ngx_depth_srv::depth_srv_format(td.Format, &mapped);
    if (!mapped)
    {
        static std::atomic<std::uint32_t> s_unmapped { 0 };
        if (s_unmapped.fetch_add(1, std::memory_order_relaxed) < 8u)
            log_line(blog::Level::Error,
                     "ngx12_core depth_srv_fmt_unmapped fmt=" +
                         hex32(static_cast<std::uint32_t>(td.Format)));
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
    sd.Format = srv_fmt;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    const HRESULT hr = g_d11_device->CreateShaderResourceView(depth, &sd, slot->srv.GetAddressOf());
    if (FAILED(hr) || !slot->srv)
    {
        static std::atomic<std::uint32_t> s_depth_srv_fail_log { 0 };
        if (allow_throttled_log(s_depth_srv_fail_log))
            log_line(blog::Level::Error,
                     "ngx12_core depth_srv_fail hr=" + hex32(static_cast<std::uint32_t>(hr)));
        slot->srv.Reset();
        slot->stencil_srv.Reset();
        slot->stencil_tried = false;
        slot->src.Reset();
        slot->fmt = DXGI_FORMAT_UNKNOWN;
        return false;
    }
    slot->w = td.Width;
    slot->h = td.Height;
    slot->fmt = td.Format;
    *out_slot = slot;
    return true;
}

// 2026-12-25（DLSS SR 共享深度 1/4 JFA 前景布料深度补全）：
// 在 depth_src_srvs 槽内按需懒建只读 stencil SRV（每槽仅尝试一次），避免每帧重复 CreateSRV。
ID3D11ShaderResourceView *ensure_depth_stencil_srv(ID3D11Texture2D *depth, SrcSrvSlot *slot)
{
    if (depth == nullptr || slot == nullptr || !g_d11_device)
        return nullptr;
    if (slot->stencil_tried)
        return slot->stencil_srv.Get();
    slot->stencil_tried = true;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
    sd.Format = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    const HRESULT hr =
        g_d11_device->CreateShaderResourceView(depth, &sd, slot->stencil_srv.GetAddressOf());
    if (FAILED(hr) || !slot->stencil_srv)
        slot->stencil_srv.Reset();
    return slot->stencil_srv.Get();
}

bool ensure_motion_srv(ID3D11Texture2D *motion, SrcSrvSlot **out_slot)
{
    if (motion == nullptr || !g_d11_device || out_slot == nullptr)
        return false;
    SrcSrvSlot *slot = find_or_alloc_slot(g_inst.motion_src_srvs, motion, g_inst.motion_src_tick);
    if (slot->srv != nullptr)
    {
        *out_slot = slot;
        return true;
    }
    D3D11_TEXTURE2D_DESC td {};
    motion->GetDesc(&td);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
    sd.Format = static_cast<DXGI_FORMAT>(
        mv_precision::resolved_r10_or_r16_srv_format(static_cast<std::uint32_t>(td.Format)));
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    const HRESULT hr = g_d11_device->CreateShaderResourceView(motion, &sd, slot->srv.GetAddressOf());
    if (FAILED(hr) || !slot->srv)
    {
        static std::atomic<std::uint32_t> s_motion_srv_fail_log { 0 };
        if (allow_throttled_log(s_motion_srv_fail_log))
            log_line(blog::Level::Error,
                     "ngx12_core motion_srv_fail hr=" + hex32(static_cast<std::uint32_t>(hr)));
        slot->srv.Reset();
        slot->src.Reset();
        slot->fmt = DXGI_FORMAT_UNKNOWN;
        return false;
    }
    slot->w = td.Width;
    slot->h = td.Height;
    slot->fmt = td.Format;
    *out_slot = slot;
    return true;
}

bool ensure_color_srv(ID3D11Texture2D *color, SrcSrvSlot **out_slot)
{
    if (color == nullptr || !g_d11_device || out_slot == nullptr)
        return false;
    SrcSrvSlot *slot = find_or_alloc_slot(g_inst.color_src_srvs, color, g_inst.color_src_tick);
    if (slot->srv != nullptr)
    {
        *out_slot = slot;
        return true;
    }
    D3D11_TEXTURE2D_DESC td {};
    color->GetDesc(&td);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
    sd.Format = static_cast<DXGI_FORMAT>(
        mv_precision::resolved_r10_or_r16_srv_format(static_cast<std::uint32_t>(td.Format)));
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    const HRESULT hr = g_d11_device->CreateShaderResourceView(color, &sd, slot->srv.GetAddressOf());
    if (FAILED(hr) || !slot->srv)
    {
        static std::atomic<std::uint32_t> s_color_srv_fail_log { 0 };
        if (allow_throttled_log(s_color_srv_fail_log))
            log_line(blog::Level::Error,
                     "ngx12_core color_srv_fail hr=" + hex32(static_cast<std::uint32_t>(hr)));
        slot->srv.Reset();
        slot->src.Reset();
        return false;
    }
    slot->w = td.Width;
    slot->h = td.Height;
    *out_slot = slot;
    return true;
}

bool ensure_constant_buffers(ID3D11Device *dev)
{
    auto make_cb = [dev](ComPtr<ID3D11Buffer> &out) -> bool
    {
        if (out)
            return true;
        D3D11_BUFFER_DESC bd {};
        bd.ByteWidth = 16;
        // D3D11 规范禁止对 D3D11_USAGE_DYNAMIC 缓冲调用 UpdateSubresource（
        // ngxshaders::upload_cb / upload_motion_cb 用 UpdateSubresource 写 g_depth_scale
        // 与 g_flip），因此常量缓冲必须使用 D3D11_USAGE_DEFAULT 且 CPUAccessFlags=0。
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = 0;
        return SUCCEEDED(dev->CreateBuffer(&bd, nullptr, out.GetAddressOf())) && out;
    };
    return make_cb(g_inst.cb) && make_cb(g_inst.motion_cb);
}

bool ensure_reactive_resource(ID3D11Device *dev, bool *out_share_failed = nullptr)
{
    if (out_share_failed != nullptr)
        *out_share_failed = false;
    if (g_inst.reactive_d11 && g_inst.reactive_d12 && g_inst.reactive_uav)
        return true;
    const std::uint32_t rw = g_inst.key.rw;
    const std::uint32_t rh = g_inst.key.rh;
    const PoolDesc pd { DXGI_FORMAT_R8_UNORM,
                        D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, "reactive" };
    if (!create_shared_texture_and_open(dev, g_external_d12.Get(), pd, rw, rh,
                                        g_inst.reactive_d11, g_inst.reactive_d12))
    {
        // 2026-12-20：仅共享纹理创建/打开失败才上报 pool_share_failed，UAV 创建失败不归因到共享句柄故障。
        if (out_share_failed != nullptr)
            *out_share_failed = true;
        g_inst.reactive_d11.Reset();
        g_inst.reactive_d12.Reset();
        return false;
    }
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud {};
    ud.Format = DXGI_FORMAT_R8_UNORM;
    ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    ud.Texture2D.MipSlice = 0;
    if (FAILED(dev->CreateUnorderedAccessView(g_inst.reactive_d11.Get(), &ud,
                                              g_inst.reactive_uav.GetAddressOf())) ||
        !g_inst.reactive_uav)
    {
        g_inst.reactive_uav.Reset();
        g_inst.reactive_d11.Reset();
        g_inst.reactive_d12.Reset();
        return false;
    }
    return true;
}

bool ensure_output_pq_fallback(ID3D11Device *dev, DXGI_FORMAT fmt)
{
    if (g_inst.output_pq_fallback && g_inst.output_pq_fallback_uav)
        return true;
    D3D11_TEXTURE2D_DESC td {};
    td.Width = g_inst.key.dw;
    td.Height = g_inst.key.dh;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, g_inst.output_pq_fallback.GetAddressOf())) ||
        !g_inst.output_pq_fallback)
    {
        g_inst.output_pq_fallback.Reset();
        return false;
    }
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud {};
    ud.Format = fmt;
    ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    ud.Texture2D.MipSlice = 0;
    if (FAILED(dev->CreateUnorderedAccessView(g_inst.output_pq_fallback.Get(), &ud,
                                              g_inst.output_pq_fallback_uav.GetAddressOf())) ||
        !g_inst.output_pq_fallback_uav)
    {
        g_inst.output_pq_fallback_uav.Reset();
        g_inst.output_pq_fallback.Reset();
        return false;
    }
    return true;
}

void record_feature_fail(const PoolKey &key, std::uint32_t flags, int render_preset,
                         bool retryable)
{
    g_inst.create_fail_latch.record(key, flags, render_preset, retryable, GetTickCount64());
}

bool create_pool_and_feature(ID3D11Device *dev, const PoolKey &key, bool pq_linear,
                             DXGI_FORMAT raw_color_fmt, DXGI_FORMAT raw_output_fmt,
                             std::uint32_t flags, int render_preset)
{
    // 2026-12-29（§45 / TODO-NGX 5.2）：入口一次性归一化入参预设快照，后续 NGX Hint 写入、
    // 失败锁存记录与成功记录共用同一值，避免与 dispatch 二次原子读取产生 TOCTOU 分裂。
    const int cur_preset = clamp_render_preset(render_preset);
    const RetireAction pre_retire = release_feature_and_pool_locked();
    if (pre_retire != RetireAction::ReleaseNow)
        return false;
    if (g_retired_pools.blocks_new_creation(g_d12_queue_id))
    {
        static std::atomic<std::uint32_t> s_backlog_log { 0 };
        if (allow_throttled_log(s_backlog_log))
            log_line(blog::Level::Warn,
                     "ngx12_core create_blocked_by_retired_backlog queue_id=" +
                         std::to_string(g_d12_queue_id) +
                         " retired=" + std::to_string(g_retired_pools.size()));
        return false;
    }
    g_inst.key = key;
    g_inst.pq_linear_active = pq_linear;
    g_inst.pool_share_failed = false;

    const PoolFormatResult fmts = resolve_pool_formats(key.color_fmt, key.output_fmt, pq_linear);
    if (!fmts.ok)
    {
        log_pool_error([&]() {
            return "ngx12_core pool_fmt_unsupported color=" + std::to_string(key.color_fmt) +
                   " output=" + std::to_string(key.output_fmt);
        });
        (void)release_feature_and_pool_locked();
        record_feature_fail(key, flags, cur_preset, false);
        return false;
    }

    if (!ensure_constant_buffers(dev))
    {
        log_pool_error([]() { return std::string("ngx12_core pool_cb_fail"); });
        (void)release_feature_and_pool_locked();
        record_feature_fail(key, flags, cur_preset, false);
        return false;
    }

    const UINT uav_srv = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    const UINT srv_only = D3D11_BIND_SHADER_RESOURCE;
    const DXGI_FORMAT color_dx = static_cast<DXGI_FORMAT>(fmts.color_d12_fmt);
    const DXGI_FORMAT output_dx = static_cast<DXGI_FORMAT>(fmts.output_d12_fmt);

    const PoolDesc color_desc { color_dx, pq_linear ? uav_srv : srv_only, "color" };
    const PoolDesc depth_desc { DXGI_FORMAT_R32_FLOAT, uav_srv, "depth" };
    const PoolDesc motion_desc { DXGI_FORMAT_R16G16_FLOAT, uav_srv, "motion" };
    const PoolDesc output_desc { output_dx, uav_srv, "output" };

    bool ok = true;
    bool share_failed = false;
    if (!create_shared_texture_and_open(dev, g_external_d12.Get(), color_desc,
                                        key.rw, key.rh, g_inst.color_d11, g_inst.color_d12))
    {
        ok = false;
        share_failed = true;
    }
    if (ok && !create_shared_texture_and_open(dev, g_external_d12.Get(), depth_desc,
                                              key.rw, key.rh, g_inst.depth_d11, g_inst.depth_d12))
    {
        ok = false;
        share_failed = true;
    }
    if (ok && !create_shared_texture_and_open(dev, g_external_d12.Get(), motion_desc,
                                              key.rw, key.rh, g_inst.motion_d11, g_inst.motion_d12))
    {
        ok = false;
        share_failed = true;
    }
    if (ok && key.use_reactive)
    {
        bool reactive_share_failed = false;
        if (!ensure_reactive_resource(dev, &reactive_share_failed))
        {
            ok = false;
            if (reactive_share_failed)
                share_failed = true;
        }
    }
    if (ok && !create_shared_texture_and_open(dev, g_external_d12.Get(), output_desc,
                                              key.uw, key.uh, g_inst.output_d11, g_inst.output_d12))
    {
        ok = false;
        share_failed = true;
    }
    if (!ok)
    {
        g_inst.pool_share_failed = share_failed;
        (void)release_feature_and_pool_locked();
        record_feature_fail(key, flags, cur_preset, false);
        return false;
    }

    // 创建 D3D11 UAV / SRV 视图
    auto make_uav = [dev](ID3D11Texture2D *tex, DXGI_FORMAT fmt,
                          ComPtr<ID3D11UnorderedAccessView> &out) -> bool
    {
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud {};
        ud.Format = fmt;
        ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        ud.Texture2D.MipSlice = 0;
        return SUCCEEDED(dev->CreateUnorderedAccessView(tex, &ud, out.GetAddressOf())) && out;
    };
    ok = make_uav(g_inst.depth_d11.Get(), DXGI_FORMAT_R32_FLOAT, g_inst.depth_uav);
    ok = ok && make_uav(g_inst.motion_d11.Get(), DXGI_FORMAT_R16G16_FLOAT, g_inst.motion_uav);
    if (ok)
    {
        // 2026-12-25（DLSS SR 静态世界 FP32 运动矢量去量化）：只读深度 SRV 非致命，
        // 创建失败仅跳过 SR 去量化，不影响超分主链。
        D3D11_SHADER_RESOURCE_VIEW_DESC dsd {};
        dsd.Format = DXGI_FORMAT_R32_FLOAT;
        dsd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        dsd.Texture2D.MipLevels = 1;
        if (FAILED(dev->CreateShaderResourceView(g_inst.depth_d11.Get(), &dsd,
                                                 g_inst.depth_srv.ReleaseAndGetAddressOf())) ||
            !g_inst.depth_srv)
        {
            g_inst.depth_srv.Reset();
        }
    }
    if (ok && pq_linear)
        ok = make_uav(g_inst.color_d11.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, g_inst.color_uav);
    if (ok && (pq_linear || key.downsample_needed))
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
        sd.Format = output_dx;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        ok = SUCCEEDED(dev->CreateShaderResourceView(g_inst.output_d11.Get(), &sd,
                                                     g_inst.output_srv.GetAddressOf())) &&
             g_inst.output_srv;
    }
#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    // 2026-12-21（P2-2A）：SDR 直拷路径（!pq_linear && !downsample）也建 output_srv，
    // 供 on_post_dispatch_pre_overlay 直接读 g_inst.output_srv 跳过 OmBindGuard。
    if (ok && !g_inst.output_srv && ngx::dlssg_shared_input_enabled() && ngx_dlssg::is_active())
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
        sd.Format = output_dx;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        ok = SUCCEEDED(dev->CreateShaderResourceView(g_inst.output_d11.Get(), &sd,
                                                     g_inst.output_srv.GetAddressOf())) &&
             g_inst.output_srv;
    }
#endif
    if (!ok)
    {
        log_pool_error([]() { return std::string("ngx12_core pool_view_fail"); });
        (void)release_feature_and_pool_locked();
        record_feature_fail(key, flags, cur_preset, false);
        return false;
    }

    // 创建 NGX D3D12 DLSS Feature
    const int pq = resolve_create_quality(key.rw, key.rh, key.dw, key.dh);
    if (g_param_guard_tripped.load(std::memory_order_relaxed))
    {
        (void)release_feature_and_pool_locked();
        record_feature_fail(key, flags, cur_preset, false);
        return false;
    }
    if (g_params == nullptr)
    {
        log_pool_error([]() { return std::string("ngx12_core pool_params_null"); });
        (void)release_feature_and_pool_locked();
        record_feature_fail(key, flags, cur_preset, false);
        return false;
    }

    bool params_ok = true;
    params_ok &= set_u32(g_params, NVSDK_NGX_Parameter_CreationNodeMask, 1u);
    params_ok &= set_u32(g_params, NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
    params_ok &= set_u32(g_params, NVSDK_NGX_Parameter_Width, key.rw);
    params_ok &= set_u32(g_params, NVSDK_NGX_Parameter_Height, key.rh);
    params_ok &= set_u32(g_params, NVSDK_NGX_Parameter_OutWidth, key.uw);
    params_ok &= set_u32(g_params, NVSDK_NGX_Parameter_OutHeight, key.uh);
    params_ok &= set_i32(g_params, NVSDK_NGX_Parameter_PerfQualityValue, pq);
    params_ok &= set_u32(g_params, NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, flags);
    // 2026-12-20：CreateFeature 前重写持久 g_params 中的共享纹理指针与子矩形尺寸，
    // 防止资源池重建后残留上一代已释放的 D3D12 资源指针。
    params_ok &= set_tex12(g_params, NVSDK_NGX_Parameter_Color, g_inst.color_d12.Get());
    params_ok &= set_tex12(g_params, NVSDK_NGX_Parameter_Output, g_inst.output_d12.Get());
    params_ok &= set_tex12(g_params, NVSDK_NGX_Parameter_Depth, g_inst.depth_d12.Get());
    params_ok &= set_tex12(g_params, NVSDK_NGX_Parameter_MotionVectors, g_inst.motion_d12.Get());
    params_ok &= set_tex12(g_params, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask,
                           (key.use_reactive && g_inst.reactive_d12)
                               ? g_inst.reactive_d12.Get()
                               : nullptr);
    params_ok &=
        set_u32(g_params, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, key.rw);
    params_ok &=
        set_u32(g_params, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, key.rh);
    // 2026-12-20（DLSS 超分指示器垂直翻转）：原神离屏 RT 相对 SwapChain BackBuffer 上下镜像，
    // 不设此键时 DLSS 超分调试指示器倒立在屏幕左上角（实机截图证据）。
    params_ok &= set_i32(g_params, NVSDK_NGX_Parameter_DLSS_Indicator_Invert_Y_Axis, 1);
    if (cur_preset > 0 || g_preset_ever_written)
    {
        g_preset_ever_written = true;
        const int pv = (cur_preset > 0) ? cur_preset : 0;
        params_ok &= set_i32(g_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, pv);
        params_ok &= set_i32(g_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, pv);
        params_ok &= set_i32(g_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, pv);
        params_ok &= set_i32(g_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, pv);
        params_ok &= set_i32(g_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, pv);
        params_ok &= set_i32(g_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, pv);
    }
    if (!params_ok || g_param_guard_tripped.load(std::memory_order_relaxed))
    {
        (void)release_feature_and_pool_locked();
        record_feature_fail(key, flags, cur_preset, false);
        return false;
    }

    ComPtr<ID3D12Fence> pre_fence;
    std::uint64_t pre_fence_id = 0u;
    const QueueDrainOutcome pre_drain =
        drain_queue_for_retire_locked(&pre_fence, &pre_fence_id);
    if (g_exiting.load(std::memory_order_acquire))
    {
        (void)release_feature_and_pool_locked();
        return false;
    }
    if (pre_drain.status != QueueDrainStatus::Idle)
    {
        log_pool_error([]() { return std::string("ngx12_core create_feature_queue_idle_fail"); });
        // 本批新池尚未提交且 feature 仍为空，释放新池免等待且严禁继续 Reset g_cmd_alloc[0]。
        (void)release_feature_and_pool_locked();
        const bool dev_removed_handled = check_and_handle_device_removed_locked();
        if (dev_removed_handled)
            return false;
        record_feature_fail(key, flags, cur_preset, false);
        return false;
    }
    const HRESULT ar_hr = g_cmd_alloc[0]->Reset();
    if (FAILED(ar_hr))
    {
        log_pool_error([&]() {
            return "ngx12_core create_feature_alloc_reset_fail hr=" +
                   hex32(static_cast<std::uint32_t>(ar_hr));
        });
        (void)release_feature_and_pool_locked();
        if (check_and_handle_device_removed_locked())
            return false;
        record_feature_fail(key, flags, cur_preset, false);
        return false;
    }
    const HRESULT lr_hr = g_cmd_list->Reset(g_cmd_alloc[0].Get(), nullptr);
    if (FAILED(lr_hr))
    {
        log_pool_error([&]() {
            return "ngx12_core create_feature_list_reset_fail hr=" +
                   hex32(static_cast<std::uint32_t>(lr_hr));
        });
        (void)release_feature_and_pool_locked();
        if (check_and_handle_device_removed_locked())
            return false;
        record_feature_fail(key, flags, cur_preset, false);
        return false;
    }
    NVSDK_NGX_Handle *feat = nullptr;
    auto release_orphan_feature = [](NVSDK_NGX_Handle *h)
    {
        if (h == nullptr)
            return;
        unsigned long rex = 0;
        const NVSDK_NGX_Result rrc = guarded_release_feature(g_entries.release, h, &rex);
        if (rex != 0)
            log_line(blog::Level::Warn,
                     "ngx12_core orphan_release_crash ex=" + hex32(static_cast<std::uint32_t>(rex)));
        else if (rrc != NVSDK_NGX_Result_Success)
            log_line(blog::Level::Warn,
                     "ngx12_core orphan_release_fail rc=" + hex32(static_cast<std::uint32_t>(rrc)));
    };
    unsigned long cex = 0;
    const NVSDK_NGX_Result crc = guarded_create_feature(
        g_entries.create, g_cmd_list.Get(), NVSDK_NGX_Feature_SuperSampling, g_params, &feat, &cex);
    const HRESULT cl_hr = g_cmd_list->Close();
    if (FAILED(cl_hr))
    {
        log_pool_error([&]() {
            return "ngx12_core create_feature_list_close_fail hr=" +
                   hex32(static_cast<std::uint32_t>(cl_hr));
        });
        release_orphan_feature(feat);
        (void)release_feature_and_pool_locked();
        if (cex != 0)
        {
            // 2026-12-20：CreateFeature 内发生 SEH 异常（cex != 0）时即使 Close 失败也必须
            // 锁存全局放手位，避免后续换分辨率时再次进入已崩溃的创建路径。
            log_line(blog::Level::Error,
                     "ngx12_core create_feature ok=0 rc=" +
                         hex32(static_cast<std::uint32_t>(crc)) +
                         " ex=" + hex32(static_cast<std::uint32_t>(cex)) +
                         " preset=" + std::to_string(cur_preset));
            const bool already = g_release_all.exchange(true, std::memory_order_acq_rel);
            g_let_go_released.store(true, std::memory_order_release);
            record_feature_fail(key, flags, cur_preset, false);
            if (!already)
                log_line(blog::Level::Error, "ngx12_core release_all reason=create_feature");
            return false;
        }
        if (check_and_handle_device_removed_locked())
            return false;
        record_feature_fail(key, flags, cur_preset, false);
        return false;
    }
    if (cex == 0)
    {
        g_inst.gpu_submitted = true;
        g_inst.has_untracked_submit = true;
        ID3D12CommandList *lists[] = { g_cmd_list.Get() };
        g_d12_queue->ExecuteCommandLists(1, lists);
        ComPtr<ID3D12Fence> post_fence;
        std::uint64_t post_fence_id = 0u;
        const QueueDrainOutcome post_drain =
            drain_queue_for_retire_locked(&post_fence, &post_fence_id);
        if (post_drain.status != QueueDrainStatus::Idle ||
            g_exiting.load(std::memory_order_acquire))
        {
            if (!g_exiting.load(std::memory_order_acquire))
                log_pool_error([]() { return std::string("ngx12_core create_feature_post_idle_fail"); });
            // 将在途 feat 移交活跃槽后统一退休，不二次等待、不提前调用 release_orphan_feature。
            g_inst.feature = feat;
            feat = nullptr;
            const RetireAction post_action = retire_active_generation_locked(
                &post_drain, std::move(post_fence), post_fence_id);
            if (post_action == RetireAction::DetachForExit ||
                g_exiting.load(std::memory_order_acquire))
                return false;
            const bool dev_removed_handled = check_and_handle_device_removed_locked();
            if (dev_removed_handled)
                return false;
            record_feature_fail(key, flags, cur_preset, false);
            return false;
        }
        g_inst.gpu_submitted = false;
        g_inst.has_untracked_submit = false;
    }

    if (cex != 0 || crc != NVSDK_NGX_Result_Success || feat == nullptr)
    {
        const auto make_err_msg = [&]() {
            return "ngx12_core create_feature ok=0 rc=" + hex32(static_cast<std::uint32_t>(crc)) +
                   " ex=" + hex32(static_cast<std::uint32_t>(cex)) +
                   " rw=" + std::to_string(key.rw) + " rh=" + std::to_string(key.rh) +
                   " uw=" + std::to_string(key.uw) + " uh=" + std::to_string(key.uh) +
                   " flags=" + hex32(flags) + " pq=" + std::to_string(pq) +
                   " preset=" + std::to_string(cur_preset) +
                   " color_fmt=" + std::to_string(static_cast<int>(raw_color_fmt)) +
                   " output_fmt=" + std::to_string(static_cast<int>(raw_output_fmt));
        };
        const bool retry_eligible =
            (cex == 0) && is_retry_eligible_rc(static_cast<std::uint32_t>(crc));
        release_orphan_feature(feat);
        (void)release_feature_and_pool_locked();
        if (!retry_eligible)
        {
            log_line(blog::Level::Error, make_err_msg());
            const bool already = g_release_all.exchange(true, std::memory_order_acq_rel);
            g_let_go_released.store(true, std::memory_order_release);
            record_feature_fail(key, flags, cur_preset, false);
            if (!already)
                log_line(blog::Level::Error, "ngx12_core release_all reason=create_feature");
            return false;
        }
        log_pool_error(make_err_msg);
        record_feature_fail(key, flags, cur_preset, true);
        return false;
    }

    g_inst.feature = feat;
    g_inst.first_frame = true;
    g_inst.create_fail_latch.reset();
    g_inst.feature_flags = flags;
    g_inst.feature_flags_valid = true;
    g_inst.created_render_preset = cur_preset;
    g_inst.pool_valid = true;
    ++g_inst.pool_epoch;
    update_dlssg_snapshot(true, false);
    log_lifecycle("ngx12_core create_feature ok=1 rc=" + hex32(static_cast<std::uint32_t>(crc)) +
                  " rw=" + std::to_string(key.rw) + " rh=" + std::to_string(key.rh) +
                  " uw=" + std::to_string(key.uw) + " uh=" + std::to_string(key.uh) +
                  " flags=" + hex32(flags) + " pq=" + std::to_string(pq) +
                  " preset=" + std::to_string(cur_preset) +
                  " pq_linear=" + std::to_string(pq_linear ? 1 : 0));
    return true;
}

// ---- D3D11 OM 绑定守卫（CS 直写游戏输出纹理前解绑 RTV/DSV，结束原样恢复）----
// 2026-12-20：按 NgxBackend.cpp 同口径保存并恢复全部 8 个 RTV + DSV，
// 并在 restore() 中逐个 Release（OMGetRenderTargets 已 AddRef）。
class OmBindGuard
{
public:
    OmBindGuard() = default;
    OmBindGuard(const OmBindGuard &) = delete;
    OmBindGuard &operator=(const OmBindGuard &) = delete;
    ~OmBindGuard()
    {
        restore();
    }

    void save_and_unbind(ID3D11DeviceContext *ctx)
    {
        if (ctx == nullptr || m_ctx != nullptr)
            return;
        m_ctx = ctx;
        m_ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, m_rtv_ptrs, &m_dsv);
        // 无条件解绑（不是「命中了才解绑」）：保证 CS 写入输出纹理时不与 RTV 绑定冲突。
        m_ctx->OMSetRenderTargets(0, nullptr, nullptr);
    }

    void restore()
    {
        if (m_ctx == nullptr)
            return;
        m_ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, m_rtv_ptrs, m_dsv);
        for (auto &rtv : m_rtv_ptrs)
        {
            if (rtv != nullptr)
            {
                rtv->Release();   // OMGetRenderTargets 逐个 AddRef 过 ⇒ 必须成对释放
                rtv = nullptr;
            }
        }
        if (m_dsv != nullptr)
        {
            m_dsv->Release();     // 同上：OMGetRenderTargets 对非空 DSV 也 AddRef 过
            m_dsv = nullptr;
        }
        m_ctx = nullptr;
    }

private:
    ID3D11DeviceContext *m_ctx = nullptr;
    ID3D11RenderTargetView *m_rtv_ptrs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] {};
    ID3D11DepthStencilView *m_dsv = nullptr;
};

// ============================================================================
// 输出后处理（PQ 编码 / 下采样 / CopyResource）
// ============================================================================
// 为游戏输出纹理懒建/复用 typed UAV（4 槽 LRU 缓存，含负缓存）。
// 命中返回借用指针（归 g_inst 所有，调用方不得 Release）；无 UAV bind、尺寸/格式不符或
// 建视图失败返回 nullptr，由调用方回退中转纹理 + CopyResource。
ID3D11UnorderedAccessView *resolve_direct_output_uav(ID3D11Texture2D *output_target,
                                                     const D3D11_TEXTURE2D_DESC &odesc)
{
    if (output_target == nullptr || !g_d11_device)
        return nullptr;
    for (DirectOutUav &entry : g_inst.direct_out_uavs)
    {
        if (entry.src.Get() == output_target)
        {
            if (entry.uav != nullptr)
            {
                entry.tick = ++g_inst.direct_out_tick;
                return entry.uav.Get();
            }
            if (entry.valid)
            {
                entry.tick = ++g_inst.direct_out_tick;
                return nullptr;
            }
        }
    }
    auto pick_slot = []() -> DirectOutUav *
    {
        DirectOutUav *slot = &g_inst.direct_out_uavs[0];
        for (DirectOutUav &candidate : g_inst.direct_out_uavs)
        {
            if (!candidate.src)
            {
                slot = &candidate;
                break;
            }
            if (candidate.tick < slot->tick)
                slot = &candidate;
        }
        return slot;
    };
    const DXGI_FORMAT uav_fmt = static_cast<DXGI_FORMAT>(
        typed_d12_color_format(static_cast<std::uint32_t>(odesc.Format)));
    const bool can_direct = (odesc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0 &&
                            odesc.Width == g_inst.key.dw && odesc.Height == g_inst.key.dh &&
                            odesc.MipLevels == 1 && odesc.ArraySize == 1 &&
                            odesc.SampleDesc.Count == 1 && uav_fmt != DXGI_FORMAT_UNKNOWN;
    if (!can_direct)
    {
        if (!g_inst.direct_out_logged)
        {
            g_inst.direct_out_logged = true;
            log_line(blog::Level::Warn,
                     "ngx12_core direct_uav_output active=0 fmt=" +
                         std::to_string(static_cast<unsigned>(odesc.Format)) +
                         " bind=" + hex32(static_cast<std::uint32_t>(odesc.BindFlags)) +
                         " mapped_fmt=" + std::to_string(static_cast<unsigned>(uav_fmt)));
        }
        DirectOutUav *neg_slot = pick_slot();
        neg_slot->uav.Reset();
        neg_slot->src = output_target;
        neg_slot->valid = true;
        neg_slot->tick = ++g_inst.direct_out_tick;
        return nullptr;
    }
    DirectOutUav *slot = pick_slot();
    slot->src.Reset();
    slot->uav.Reset();
    slot->valid = false;
    slot->tick = 0;
    D3D11_UNORDERED_ACCESS_VIEW_DESC uav {};
    uav.Format = uav_fmt;
    uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    uav.Texture2D.MipSlice = 0;
    ComPtr<ID3D11UnorderedAccessView> view;
    if (FAILED(g_d11_device->CreateUnorderedAccessView(output_target, &uav, view.GetAddressOf())) ||
        !view)
    {
        if (!g_inst.direct_out_logged)
        {
            g_inst.direct_out_logged = true;
            log_line(blog::Level::Warn,
                     "ngx12_core direct_uav_output active=0 fmt=" +
                         std::to_string(static_cast<unsigned>(odesc.Format)) +
                         " bind=" + hex32(static_cast<std::uint32_t>(odesc.BindFlags)) +
                         " create_failed=1");
        }
        slot->uav.Reset();
        slot->src = output_target;
        slot->valid = true;
        slot->tick = ++g_inst.direct_out_tick;
        return nullptr;
    }
    slot->uav = view;
    slot->src = output_target;
    slot->valid = true;
    slot->tick = ++g_inst.direct_out_tick;
    return slot->uav.Get();
}

bool finalize_output_d11(ID3D11DeviceContext *ctx, ID3D11Texture2D *output_target,
                         const D3D11_TEXTURE2D_DESC &odesc,
                         const ngx_dlssg::DlssgHudlessTarget *hudless_target,
                         bool *out_hudless_written)
{
    const bool use_pq = g_inst.pq_linear_active;
    const bool use_ds = g_inst.key.downsample_needed;
    if (!use_pq && !use_ds)
    {
        // 2026-12-21（P2-2A）：SDR 直拷路径的 output_srv 懒创建兜底（中途开启 DLSS-G 同样生效）。
#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
        if (!g_inst.output_srv && g_inst.output_d11 && g_d11_device &&
            ngx::dlssg_shared_input_enabled() && ngx_dlssg::is_active())
        {
            const DXGI_FORMAT out_dx =
                static_cast<DXGI_FORMAT>(typed_d12_color_format(g_inst.key.output_fmt));
            if (out_dx != DXGI_FORMAT_UNKNOWN)
            {
                D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
                sd.Format = out_dx;
                sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                sd.Texture2D.MipLevels = 1;
                const HRESULT srv_hr = g_d11_device->CreateShaderResourceView(
                    g_inst.output_d11.Get(), &sd, g_inst.output_srv.GetAddressOf());
                if (FAILED(srv_hr))
                    g_inst.output_srv.Reset();
            }
        }
#endif
        // 按目标实际尺寸走 CopyResource 或 CopySubresourceRegion，
        // 避免超分输出尺寸与游戏输出纹理尺寸不一致时 CopyResource 静默失败。
        // 2026-12-25（Ngx12 P0）：复用 dispatch() 已取的 odesc，消除重复 GetDesc。
        // 2026-12-20：非 CS 直拷路径同样要求单 mip、单层、单采样，避免多采样/数组目标上
        // CopyResource 静默失败或写错子资源。
        if (odesc.MipLevels != 1 || odesc.ArraySize != 1 || odesc.SampleDesc.Count != 1)
        {
            static std::atomic<std::uint32_t> s_out_desc_copy_log { 0 };
            if (allow_throttled_log(s_out_desc_copy_log))
                log_line(blog::Level::Warn,
                         "ngx12_core output_desc_mismatch mode=copy w=" +
                             std::to_string(odesc.Width) + " h=" +
                             std::to_string(odesc.Height) +
                             " mips=" + std::to_string(odesc.MipLevels) +
                             " array=" + std::to_string(odesc.ArraySize) +
                             " samples=" + std::to_string(odesc.SampleDesc.Count));
            return false;
        }
        if (odesc.Width == g_inst.key.dw && odesc.Height == g_inst.key.dh)
        {
            ctx->CopyResource(output_target, g_inst.output_d11.Get());
            return true;
        }
        if (odesc.Width < g_inst.key.dw || odesc.Height < g_inst.key.dh)
            return false;
        const D3D11_BOX box { 0u, 0u, 0u, g_inst.key.dw, g_inst.key.dh, 1u };
        ctx->CopySubresourceRegion(output_target, 0u, 0u, 0u, 0u, g_inst.output_d11.Get(), 0u,
                                   &box);
        return true;
    }
    if (!g_inst.output_srv)
        return false;

    // 2026-12-20：CS 编码/下采样写入目标要求 display 尺寸、单 mip、单层、单采样，
    // 不满足时拒绝直写并记限频告警，避免写到错误区域或静默产生黑屏。
    if (odesc.Width != g_inst.key.dw || odesc.Height != g_inst.key.dh ||
        odesc.MipLevels != 1 || odesc.ArraySize != 1 || odesc.SampleDesc.Count != 1)
    {
        static std::atomic<std::uint32_t> s_out_desc_log { 0 };
        const std::uint32_t n = s_out_desc_log.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 4u || (n % 1024u) == 0u)
            log_line(blog::Level::Warn,
                     "ngx12_core output_desc_mismatch w=" + std::to_string(odesc.Width) +
                         " h=" + std::to_string(odesc.Height) +
                         " mips=" + std::to_string(odesc.MipLevels) +
                         " array=" + std::to_string(odesc.ArraySize) +
                         " samples=" + std::to_string(odesc.SampleDesc.Count) +
                         " need=" + std::to_string(g_inst.key.dw) + "x" +
                         std::to_string(g_inst.key.dh));
        return false;
    }

    ID3D11UnorderedAccessView *direct_uav = resolve_direct_output_uav(output_target, odesc);
    OmBindGuard om_guard;
    if (direct_uav != nullptr)
        om_guard.save_and_unbind(ctx);

    // 2026-12-21（P2-2B）：HUDLess 双 UAV 融合。仅直接输出 UAV 路径 + 目标全匹配才启用；
    // 失配/无目标立即保持 nullptr → 原单 UAV 路径 + on_post_dispatch_pre_overlay 的翻转 CS 兜底。
    ID3D11UnorderedAccessView *hudless_flip_uav = nullptr;
#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    if (direct_uav != nullptr && hudless_target != nullptr && hudless_target->valid &&
        hudless_target->dev == g_d11_device.Get() && hudless_target->epoch == g_inst.pool_epoch &&
        hudless_target->w == g_inst.key.dw && hudless_target->h == g_inst.key.dh &&
        hudless_target->fmt != 0u &&
        hudless_target->fmt ==
            ngx_dlssg::hudless_typed_format(static_cast<std::uint32_t>(g_inst.key.output_fmt)) &&
        hudless_target->hudless_uav)
        hudless_flip_uav = hudless_target->hudless_uav.Get();
#endif

    ID3D11UnorderedAccessView *target_uav = direct_uav;
    if (target_uav == nullptr)
    {
        const DXGI_FORMAT fb_fmt = use_pq
            ? DXGI_FORMAT_R10G10B10A2_UNORM
            : static_cast<DXGI_FORMAT>(typed_d12_color_format(g_inst.key.output_fmt));
        if (!ensure_output_pq_fallback(g_d11_device.Get(), fb_fmt))
        {
            om_guard.restore();
            return false;
        }
        target_uav = g_inst.output_pq_fallback_uav.Get();
    }

    bool dispatched = false;
    bool hudless_fused = false;
    if (hudless_flip_uav != nullptr)
    {
        if (use_pq && use_ds)
            dispatched = ngxshaders::dispatch_downsample_pq_encode_cs(
                ctx, g_inst.output_srv.Get(), target_uav, g_inst.key.dw, g_inst.key.dh,
                hudless_flip_uav);
        else if (use_pq)
            dispatched = ngxshaders::dispatch_pq_encode_cs(
                ctx, g_inst.output_srv.Get(), target_uav, g_inst.key.dw, g_inst.key.dh,
                hudless_flip_uav);
        else if (use_ds)
            dispatched = ngxshaders::dispatch_downsample_cs(
                ctx, g_inst.output_srv.Get(), target_uav, g_inst.key.dw, g_inst.key.dh,
                hudless_flip_uav);
        hudless_fused = dispatched;
    }
    if (!dispatched)
    {
        if (use_pq && use_ds)
            dispatched = ngxshaders::dispatch_downsample_pq_encode_cs(
                ctx, g_inst.output_srv.Get(), target_uav, g_inst.key.dw, g_inst.key.dh);
        else if (use_pq)
            dispatched = ngxshaders::dispatch_pq_encode_cs(
                ctx, g_inst.output_srv.Get(), target_uav, g_inst.key.dw, g_inst.key.dh);
        else if (use_ds)
            dispatched = ngxshaders::dispatch_downsample_cs(
                ctx, g_inst.output_srv.Get(), target_uav, g_inst.key.dw, g_inst.key.dh);
    }
    if (!dispatched)
    {
        om_guard.restore();
        return false;
    }
    if (hudless_fused && out_hudless_written != nullptr)
        *out_hudless_written = true;
    om_guard.restore();
    if (direct_uav != nullptr)
        return true;
    ctx->CopyResource(output_target, g_inst.output_pq_fallback.Get());
    return true;
}

} // namespace

// ============================================================================
// 配置 setter
// ============================================================================
void set_application_id(unsigned long long id)
{
    g_app_id = (id == 0ull) ? 1337ull : id;
}

void set_feature_dirs(const std::vector<std::wstring> &d)
{
    g_feature_dirs = d;
}

void set_hdr_mode(int mode, const wchar_t * /*raw*/, bool /*invalid*/)
{
    g_hdr_mode = (mode == 1) ? 1 : 0;
}

void set_swapchain_hdr(bool hdr)
{
    g_swapchain_hdr_state.store(hdr ? 2u : 1u, std::memory_order_release);
}

void set_render_preset(int v)
{
    g_render_preset.store(clamp_render_preset(v), std::memory_order_release);
}

void set_frame_time_delta(bool on)
{
    g_set_frame_time_delta = on;
}

void set_use_reactive_mask(bool on)
{
    g_use_reactive = on;
}

void set_cloth_depth_repair(bool on)
{
    g_cloth_depth_repair.store(on, std::memory_order_release);
}

void set_sr_mv_dequant(bool on)
{
    g_sr_mv_dequant.store(on, std::memory_order_release);
}

void set_depth_scale(float scale)
{
    g_depth_scale = (scale > 0.0f && scale <= 64.0f) ? scale : 1.0f;
}

void set_log_level(int lv)
{
    g_log_level = lv;
}

void set_upscale_timing_enabled(bool enabled) noexcept
{
    g_upscale_timing_enabled.store(enabled, std::memory_order_relaxed);
}

void get_upscale_time_ms(float &latest_ms, float &avg_ms) noexcept
{
    latest_ms = g_upscale_latest_ms.load(std::memory_order_relaxed);
    avg_ms = g_upscale_avg_ms.load(std::memory_order_relaxed);
}

void set_passthrough(bool on)
{
    g_passthrough = on;
}

void set_refuse_unsupported(bool on)
{
    g_refuse_unsupported = on;
}

void set_cross_key_reuse(bool on)
{
    g_cross_key_reuse = on;
}

void set_pq_chain(bool on)
{
    g_pq_chain.store(on, std::memory_order_relaxed);
}

void set_provider_mode(int mode)
{
    g_provider_mode = ngx_provider_pick::clamp_mode(mode);
}

// ============================================================================
// 外部 D3D12 设备与生命周期
// ============================================================================
void set_external_d3d12_device(ID3D12Device *device)
{
    if (g_exiting.load(std::memory_order_acquire))
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_exiting.load(std::memory_order_acquire))
        return;
    reclaim_retired_generations_locked();
    const bool same = (g_external_d12.Get() == device);
    if (same)
        return;
    release_device_objects_locked();
    if (g_exiting.load(std::memory_order_acquire))
    {
        g_external_d12.Detach();
        return;
    }
    g_let_go_released.store(false, std::memory_order_release);
    g_external_d12.Reset();
    if (device != nullptr)
    {
        g_external_d12 = device;
        g_external_d12_present.store(true, std::memory_order_release);
        log_lifecycle("ngx12_core external_d12 attached");
    }
    else
    {
        g_external_d12_present.store(false, std::memory_order_release);
    }
}

bool is_routed() noexcept
{
    // 只要外部 D3D12 设备仍挂载，路由必须停留在 Ngx12；即使 should_release_all() 已锁存，
    // 也必须由 ngx12::dispatch 返回 false 让上层 fail-open 到原生 FSR2，不能回落 D3D11 ngx::dispatch。
    return g_external_d12_present.load(std::memory_order_acquire);
}

bool should_release_all() noexcept
{
    return g_release_all.load(std::memory_order_acquire) ||
           g_param_guard_tripped.load(std::memory_order_acquire);
}

bool export_dlssg_pool_snapshot(ngx::DlssgPoolSnapshot &out)
{
    std::lock_guard<std::mutex> lock(g_snap_mutex);
    out.depth = g_snap_depth;
    out.motion = g_snap_motion;
    out.render_w = g_snap_rw;
    out.render_h = g_snap_rh;
    out.display_w = g_snap_dw;
    out.display_h = g_snap_dh;
    out.output_format = g_snap_output_fmt;
    out.pool_epoch = g_snap_epoch;
    out.pool_valid = g_snap_valid;
    out.pool_share_failed = g_snap_share_failed;
    return true;
}

#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
// 2026-12-21（P3）：NgxDlssG::prepare_flip_depth_mv_uavs 的池元信息只读快照（叶子锁 g_snap_mutex）。
bool copy_dlssg_pool_meta(std::uint64_t &epoch, std::uint32_t &rw, std::uint32_t &rh) noexcept
{
    std::lock_guard<std::mutex> lock(g_snap_mutex);
    if (!g_snap_valid)
        return false;
    epoch = g_snap_epoch;
    rw = g_snap_rw;
    rh = g_snap_rh;
    return true;
}

// 2026-12-21（P2-2A）：SDR 直拷路径的独立只读导出（g_mutex 内拷贝 ComPtr 后立即释放锁）。
// 仅 !pq && !downsample 时返回 true；不改 PoolSnapshotLocal / DlssgPoolSnapshot 布局。
bool copy_direct_output_srv(ComPtr<ID3D11ShaderResourceView> &out_srv,
                            std::uint32_t &out_w, std::uint32_t &out_h,
                            DXGI_FORMAT &out_fmt) noexcept
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_exiting.load(std::memory_order_acquire) || !g_inst.pool_valid || !g_inst.output_srv)
        return false;
    if (g_inst.pq_linear_active || g_inst.key.downsample_needed)
        return false;
    out_srv = g_inst.output_srv;
    out_w = g_inst.key.dw;
    out_h = g_inst.key.dh;
    out_fmt = static_cast<DXGI_FORMAT>(typed_d12_color_format(g_inst.key.output_fmt));
    return true;
}
#endif

void detach_on_process_exit() noexcept
{
    g_exiting.store(true, std::memory_order_release);
    g_external_d12_present.store(false, std::memory_order_release);
    g_d11_ctx_tid.store(0, std::memory_order_release);
    // loader-lock 纪律：仅置空句柄指针，绝不调用 CloseHandle。
    (void)g_internal_fence_event.exchange(nullptr, std::memory_order_acq_rel);
    for (int i = 0; i < 3; ++i)
        (void)g_slot_fence_events[i].exchange(nullptr, std::memory_order_acq_rel);

    // loader-lock 纪律：只 try_lock，不阻塞等待 g_mutex（dispatch 全程持锁且可能卡在 GPU
    // fence 等待上）；拿到锁后 Detach 全部文件级 ComPtr，避免 DETACH 期调用 COM Release。
    {
        std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
        if (lock.owns_lock())
        {
            g_retired_pools.detach_all(detach_retired_pool_bundle);
            g_d12_queue_id = 0u;
            g_internal_fence_id = 0u;
            g_d12_to_d11_fence_id = 0u;
            g_external_d12.Detach();
            g_d11_device.Detach();
            g_d11_device5.Detach();
            g_d11_ctx4.Detach();
            g_cached_d11_ctx = nullptr;
            g_d12_queue.Detach();
            for (int i = 0; i < 3; ++i)
            {
                g_cmd_alloc[i].Detach();
                g_slot_ts_recorded[i] = false;
            }
            g_cmd_list.Detach();
            g_upscale_ts_heap.Detach();
            g_upscale_ts_readback.Detach();
            g_upscale_ts_freq = 0;
            g_upscale_ts_init_attempted = false;
            g_upscale_ts_seq = 0;
            g_internal_fence.Detach();
            g_fence_d11_to_d12_d12.Detach();
            g_fence_d11_to_d12_d11.Detach();
            g_fence_d12_to_d11_d12.Detach();
            g_fence_d12_to_d11_d11.Detach();
            g_inst.color_d11.Detach();
            g_inst.depth_d11.Detach();
            g_inst.motion_d11.Detach();
            g_inst.reactive_d11.Detach();
            g_inst.output_d11.Detach();
            g_inst.output_pq_fallback.Detach();
            g_inst.color_d12.Detach();
            g_inst.depth_d12.Detach();
            g_inst.motion_d12.Detach();
            g_inst.reactive_d12.Detach();
            g_inst.output_d12.Detach();
            g_inst.color_uav.Detach();
            g_inst.depth_uav.Detach();
            g_inst.motion_uav.Detach();
            g_inst.reactive_uav.Detach();
            g_inst.output_pq_fallback_uav.Detach();
            g_inst.output_srv.Detach();
            g_inst.depth_srv.Detach();
            g_inst.cam_tracker.reset();
            g_inst.sr_mv_dequant_logged = false;
            g_inst.sr_cloth_repair_logged = false;
            g_inst.cb.Detach();
            g_inst.motion_cb.Detach();
            g_inst.feature = nullptr;
            for (DirectOutUav &entry : g_inst.direct_out_uavs)
            {
                entry.src.Detach();
                entry.uav.Detach();
                entry.valid = false;
                entry.tick = 0;
            }
            g_inst.direct_out_tick = 0;
            g_inst.direct_out_logged = false;
            for (int i = 0; i < 4; ++i)
            {
                g_inst.depth_src_srvs[i].src.Detach();
                g_inst.depth_src_srvs[i].srv.Detach();
                g_inst.depth_src_srvs[i].stencil_srv.Detach();
                g_inst.depth_src_srvs[i].stencil_tried = false;
                g_inst.depth_src_srvs[i].fmt = DXGI_FORMAT_UNKNOWN;
                g_inst.motion_src_srvs[i].src.Detach();
                g_inst.motion_src_srvs[i].srv.Detach();
                g_inst.motion_src_srvs[i].fmt = DXGI_FORMAT_UNKNOWN;
                g_inst.color_src_srvs[i].src.Detach();
                g_inst.color_src_srvs[i].srv.Detach();
            }
        }
    }
    {
        std::unique_lock<std::mutex> lock(g_snap_mutex, std::try_to_lock);
        if (lock.owns_lock())
        {
            g_snap_depth.Detach();
            g_snap_motion.Detach();
            g_snap_valid = false;
            g_snap_share_failed = false;
        }
    }
    ngxshaders::detach_on_process_exit();
}

// ============================================================================
// 每帧入口：D3D11 预处理 -> D3D12 NGX EvaluateFeature（共享围栏异步）-> D3D11 输出后处理
// ============================================================================
bool dispatch(const ffx::FrameInput &in, ID3D11DeviceContext *ctx, std::uint64_t instance_key,
              const ngx_dlssg::DlssgFlipTargets *flip_targets,
              bool *out_did_flip,
              const ngx_dlssg::DlssgHudlessTarget *hudless_target,
              bool *out_hudless_written,
              bool *out_did_cloth_repair)
{
    // 2026-12-21（P3/P2）：入口立即清零本帧融合结果；失败/失配保持 false → 调用方兜底。
    if (out_did_flip != nullptr)
        *out_did_flip = false;
    if (out_hudless_written != nullptr)
        *out_hudless_written = false;
    if (out_did_cloth_repair != nullptr)
        *out_did_cloth_repair = false;
    if (!is_routed() || g_passthrough)
        return false;
    if (ctx == nullptr || in.color == nullptr || in.depth == nullptr || in.motion == nullptr ||
        in.output_target == nullptr)
        return false;
    if (in.render_w == 0 || in.render_h == 0 || in.display_w == 0 || in.display_h == 0)
        return false;

    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_exiting.load(std::memory_order_acquire) || !g_external_d12)
        return false;
    reclaim_retired_generations_locked();

    // 全局放手（g_release_all 或参数袋守卫粘滞位）：一次性释放 feature 与资源池，
    // 返回 false 让上层 fail-open 到原生 FSR2；绝不回落 D3D11 ngx::dispatch。
    if (should_release_all())
    {
        if (!g_let_go_released.load(std::memory_order_acquire))
        {
            g_let_go_released.store(true, std::memory_order_release);
            (void)release_feature_and_pool_locked();
        }
        return false;
    }

    // 1) 首次或 D3D11 设备/上下文变化时缓存设备并确保初始化。
    if (!g_d11_device || ctx != g_cached_d11_ctx)
    {
        ID3D11Device *raw_dev = nullptr;
        ctx->GetDevice(&raw_dev);
        if (raw_dev == nullptr)
            return false;
        if (g_d11_device && g_d11_device.Get() != raw_dev)
        {
            // 设备切换：旧设备上的 D3D12 队列/围栏/共享池与 CS 对象全部失效，先整体释放。
            raw_dev->Release();
            release_device_objects_locked();
            // 退出路径已触发 detach，避免继续调用 ctx->GetDevice()。
            if (g_exiting.load(std::memory_order_acquire))
                return false;
            raw_dev = nullptr;
            ctx->GetDevice(&raw_dev);
            if (raw_dev == nullptr)
                return false;
        }
        if (!g_d11_device)
        {
            g_d11_device.Attach(raw_dev);
            if (FAILED(g_d11_device.As(&g_d11_device5)) || !g_d11_device5)
            {
                if (check_and_handle_device_removed_locked())
                    return false;
                g_release_all.store(true, std::memory_order_release);
                g_let_go_released.store(true, std::memory_order_release);
                log_line(blog::Level::Error, "ngx12_core d11_device5_fail");
                release_device_objects_locked();
                return false;
            }
        }
        else
        {
            raw_dev->Release();
        }
        if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(g_d11_ctx4.ReleaseAndGetAddressOf()))) ||
            !g_d11_ctx4)
        {
            if (check_and_handle_device_removed_locked())
                return false;
            g_release_all.store(true, std::memory_order_release);
            g_let_go_released.store(true, std::memory_order_release);
            log_line(blog::Level::Error, "ngx12_core d11_ctx4_fail");
            release_device_objects_locked();
            return false;
        }
        g_cached_d11_ctx = ctx;
    }
    // 2026-12-25（Ngx12 P0）：放在分支外，避免渲染线程迁移但复用同一 ctx 指针时 tid 滞留旧线程。
    const DWORD cur_tid = GetCurrentThreadId();
    if (g_d11_ctx_tid.load(std::memory_order_relaxed) != cur_tid)
        g_d11_ctx_tid.store(cur_tid, std::memory_order_release);
    if (!ensure_init_locked())
        return false;

    // 2) 判定 PQ 链与资源池 key。
    D3D11_TEXTURE2D_DESC cdesc {};
    D3D11_TEXTURE2D_DESC odesc {};
    in.color->GetDesc(&cdesc);
    in.output_target->GetDesc(&odesc);
    const bool pq_linear = want_pq_linear_chain(g_d11_device.Get(), cdesc.Format, odesc.Format);
    const UpscaleDims ud = compute_upscale_dims(in.render_w, in.render_h, in.display_w, in.display_h);
    if (ud.uw == 0 || ud.uh == 0)
        return false;

    PoolKey key {};
    key.rw = in.render_w;
    key.rh = in.render_h;
    key.uw = ud.uw;
    key.uh = ud.uh;
    key.dw = in.display_w;
    key.dh = in.display_h;
    key.color_fmt = static_cast<std::uint32_t>(cdesc.Format);
    key.output_fmt = static_cast<std::uint32_t>(odesc.Format);
    key.pq_linear = pq_linear;
    key.use_reactive = g_use_reactive;
    key.downsample_needed = ud.downsample_needed;

    if (ud.downsample_needed &&
        !ngxshaders::ensure_downsample_shaders(g_d11_device.Get(), pq_linear, &ngx12_shader_log_cb))
    {
        static std::atomic<std::uint32_t> s_ds_fail_log { 0 };
        if (allow_throttled_log(s_ds_fail_log))
            log_line(blog::Level::Error, "ngx12_core downsample_shader_fail");
        return false;
    }

    const bool pool_changed = !g_inst.pool_valid || !same_pool_key(g_inst.key, key);
    const ngx_param_map::CreateFlagsInput cf_in {
        resolve_is_hdr(pq_linear), ffx::depth_inverted(), ffx::motion_vectors_jittered(),
        pq_linear
    };
    const std::uint32_t want_flags = ngx_param_map::map_create_flags(cf_in).flags;
    const bool flags_changed =
        g_inst.feature_flags_valid && g_inst.feature_flags != want_flags;

    const bool key_rebuild_needed =
        !g_cross_key_reuse && g_inst.feature != nullptr &&
        g_inst.last_instance_key != instance_key;
    // 2026-12-29（§45 / TODO-NGX 5.2）：单次快照并归一化 SR 渲染预设，贯穿变化判定、
    // 重试判定与 create_pool_and_feature，杜绝并发改预设时的快照分裂。
    const int want_preset =
        clamp_render_preset(g_render_preset.load(std::memory_order_acquire));
    const bool preset_changed =
        g_inst.feature != nullptr && g_inst.created_render_preset != want_preset;

    if (g_inst.feature == nullptr || pool_changed || flags_changed || key_rebuild_needed || preset_changed)
    {
        const bool retry_ok =
            g_inst.create_fail_latch.allow_retry(key, want_flags, want_preset, GetTickCount64());
        if (!retry_ok)
            return false;
        if (g_retired_pools.blocks_new_creation(g_d12_queue_id))
        {
            static std::atomic<std::uint32_t> s_dispatch_backlog_log { 0 };
            if (allow_throttled_log(s_dispatch_backlog_log))
                log_line(blog::Level::Warn,
                         "ngx12_core dispatch_blocked_by_retired_backlog queue_id=" +
                             std::to_string(g_d12_queue_id) +
                             " retired=" + std::to_string(g_retired_pools.size()));
            return false;
        }
        if (!create_pool_and_feature(g_d11_device.Get(), key, pq_linear, cdesc.Format,
                                     odesc.Format, want_flags, want_preset))
            return false;
    }
    g_inst.last_instance_key = instance_key;

    // 3) D3D11 CS 预处理：深度提取 + motion 解码 + 可选 PQ 解码。
    if (!ngxshaders::ensure_shaders(g_d11_device.Get(), g_use_reactive, &ngx12_shader_log_cb))
    {
        g_release_all.store(true, std::memory_order_release);
        g_let_go_released.store(true, std::memory_order_release);
        log_line(blog::Level::Error, "ngx12_core shaders_fail");
        log_line(blog::Level::Error, "ngx12_core release_all reason=shaders_fail");
        (void)release_feature_and_pool_locked();
        return false;
    }

    SrcSrvSlot *depth_slot = nullptr;
    SrcSrvSlot *motion_slot = nullptr;
    if (!ensure_depth_srv(in.depth, &depth_slot) || !ensure_motion_srv(in.motion, &motion_slot))
        return false;
    // 2026-12-20：任何 CS 派发前校验颜色/深度/motion 输入尺寸不小于渲染尺寸，
    // 避免 SRV 采样越界或 CS 写入尺寸不匹配。
    if (cdesc.Width < key.rw || cdesc.Height < key.rh || depth_slot == nullptr ||
        motion_slot == nullptr || depth_slot->w < key.rw || depth_slot->h < key.rh ||
        motion_slot->w < key.rw || motion_slot->h < key.rh)
    {
        static std::atomic<std::uint32_t> s_input_too_small_log { 0 };
        if (allow_throttled_log(s_input_too_small_log))
            log_line(blog::Level::Error,
                     "ngx12_core input_too_small color=" + std::to_string(cdesc.Width) + "x" +
                         std::to_string(cdesc.Height) + " depth=" +
                         std::to_string(depth_slot != nullptr ? depth_slot->w : 0u) + "x" +
                         std::to_string(depth_slot != nullptr ? depth_slot->h : 0u) + " motion=" +
                         std::to_string(motion_slot != nullptr ? motion_slot->w : 0u) + "x" +
                         std::to_string(motion_slot != nullptr ? motion_slot->h : 0u) + " need=" +
                         std::to_string(key.rw) + "x" + std::to_string(key.rh));
        return false;
    }

    ngxshaders::upload_cb(ctx, g_inst.cb.Get(), g_inst.cb_uploaded_depth,
                          g_inst.cb_uploaded_flip, g_depth_scale, 1.0f);

    const bool same_dm = depth_slot->w != 0 && depth_slot->w == motion_slot->w &&
                         depth_slot->h == motion_slot->h;
    bool decoded_in_merged = false;
    // 2026-12-21（P3）：翻转融合目标严格校验（dev/epoch/w/h/UAV 与非 same_dm 失配 → 跳过）。
    bool flip_fusion = false;
#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    flip_fusion = flip_targets != nullptr && flip_targets->valid &&
                  flip_targets->dev == g_d11_device.Get() &&
                  flip_targets->epoch == g_inst.pool_epoch &&
                  flip_targets->w == key.rw && flip_targets->h == key.rh &&
                  flip_targets->depth_uav && flip_targets->mv_uav && same_dm;
#endif

    // 函数级作用域覆盖两条融合分支，供后续布料深度补全判定是否需要双 UAV 同步写回 top-down 深度。
    bool flip_written = false;

    if (pq_linear && g_inst.color_uav && g_inst.cb && same_dm &&
        ngxshaders::merged_pq_available())
    {
        SrcSrvSlot *color_slot = nullptr;
        if (ensure_color_srv(in.color, &color_slot) && color_slot != nullptr &&
            color_slot->w >= key.rw && color_slot->h >= key.rh &&
            color_slot->w == depth_slot->w && color_slot->h == depth_slot->h)
        {
            const bool reactive_ok =
                ngxshaders::merged_pq_is_2uav() || ensure_reactive_resource(g_d11_device.Get());
            if (reactive_ok)
            {
                bool flip_dispatched = false;
                if (flip_fusion)
                {
#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
                    flip_dispatched = ngxshaders::dispatch_merged_pq_cs(
                        ctx, depth_slot->srv.Get(), motion_slot->srv.Get(), color_slot->srv.Get(),
                        g_inst.cb.Get(), g_inst.depth_uav.Get(), g_inst.motion_uav.Get(),
                        g_inst.reactive_uav.Get(), g_inst.color_uav.Get(), key.rw, key.rh,
                        flip_targets->depth_uav.Get(), flip_targets->mv_uav.Get());
#endif
                }
                bool merged_dispatched = flip_dispatched;
                if (!flip_dispatched)
                    merged_dispatched = ngxshaders::dispatch_merged_pq_cs(
                        ctx, depth_slot->srv.Get(), motion_slot->srv.Get(), color_slot->srv.Get(),
                        g_inst.cb.Get(), g_inst.depth_uav.Get(), g_inst.motion_uav.Get(),
                        g_inst.reactive_uav.Get(), g_inst.color_uav.Get(), key.rw, key.rh);
                if (merged_dispatched)
                    decoded_in_merged = true;
                if (flip_dispatched)
                {
                    flip_written = true;
                    if (out_did_flip != nullptr)
                        *out_did_flip = true;
                }
            }
        }
    }

    if (!decoded_in_merged)
    {
        if (ngxshaders::merged_available() && g_inst.cb && same_dm)
        {
            if (!ngxshaders::merged_is_2uav())
                (void)ensure_reactive_resource(g_d11_device.Get());
            bool flip_dispatched = false;
            if (flip_fusion)
            {
#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
                flip_dispatched = ngxshaders::dispatch_merged_cs(
                    ctx, depth_slot->srv.Get(), motion_slot->srv.Get(), g_inst.cb.Get(),
                    g_inst.depth_uav.Get(), g_inst.motion_uav.Get(), g_inst.reactive_uav.Get(),
                    key.rw, key.rh, flip_targets->depth_uav.Get(), flip_targets->mv_uav.Get());
#endif
            }
            if (flip_dispatched)
            {
                flip_written = true;
                if (out_did_flip != nullptr)
                    *out_did_flip = true;
            }
            if (!flip_dispatched)
                (void)ngxshaders::dispatch_merged_cs(
                    ctx, depth_slot->srv.Get(), motion_slot->srv.Get(), g_inst.cb.Get(),
                    g_inst.depth_uav.Get(), g_inst.motion_uav.Get(), g_inst.reactive_uav.Get(),
                    key.rw, key.rh);
        }
        else
        {
            ngxshaders::dispatch_depth_cs(ctx, depth_slot->srv.Get(), g_inst.cb.Get(),
                                          g_inst.depth_uav.Get(), key.rw, key.rh);
            ngxshaders::upload_motion_cb(ctx, g_inst.motion_cb.Get(),
                                         g_inst.motion_cb_uploaded_flip, 1.0f);
            if (!ngxshaders::motion_is_1uav())
                (void)ensure_reactive_resource(g_d11_device.Get());
            ngxshaders::dispatch_motion_cs(ctx, motion_slot->srv.Get(), g_inst.motion_cb.Get(),
                                           g_inst.motion_uav.Get(), g_inst.reactive_uav.Get(),
                                           key.rw, key.rh);
        }
        if (pq_linear)
        {
            SrcSrvSlot *color_slot = nullptr;
            if (!ensure_color_srv(in.color, &color_slot) || color_slot == nullptr ||
                color_slot->w < key.rw || color_slot->h < key.rh || !g_inst.color_uav ||
                !ngxshaders::dispatch_pq_decode_cs(ctx, color_slot->srv.Get(),
                                                   g_inst.color_uav.Get(), key.rw, key.rh))
            {
                static std::atomic<std::uint32_t> s_pq_decode_fail_log { 0 };
                if (allow_throttled_log(s_pq_decode_fail_log))
                    log_line(blog::Level::Error, "ngx12_core pq_decode_fail");
                return false;
            }
        }
    }

    // 3b) 非 PQ 链：将游戏颜色纹理拷入共享池 color_d11（PQ 链已在合并/独立解码中写入 color_uav）。
    // SDR 走 CopyResource 进共享池；若漏掉这一步，D3D12 侧 NGX 会读到未初始化/陈旧的 color_d12。
    if (!pq_linear)
    {
        if (cdesc.Width < key.rw || cdesc.Height < key.rh)
            return false;
        if (cdesc.Width == key.rw && cdesc.Height == key.rh)
        {
            ctx->CopyResource(g_inst.color_d11.Get(), in.color);
        }
        else
        {
            const D3D11_BOX box { 0u, 0u, 0u, key.rw, key.rh, 1u };
            ctx->CopySubresourceRegion(g_inst.color_d11.Get(), 0u, 0u, 0u, 0u, in.color, 0u, &box);
        }
    }

    // 2026-12-25（DLSS SR 共享深度 1/4 JFA 前景布料深度补全）：
    // 严格置于 sr_mv_dequant 与 Signal(v_in) 之前，使去量化与 DLSS SR 读到补全后的前景深度。
    if (g_cloth_depth_repair.load(std::memory_order_relaxed) && !in.live_dsv_depth_active &&
        g_depth_scale > 0.0f &&
        depth_slot->w == key.rw && depth_slot->h == key.rh &&
        motion_slot->w == key.rw && motion_slot->h == key.rh &&
        ngx_dlssg::is_cloth_supported_depth_format(static_cast<std::uint32_t>(depth_slot->fmt)) &&
        ngx_dlssg::is_cloth_supported_motion_format(static_cast<std::uint32_t>(motion_slot->fmt)) &&
        g_inst.depth_srv && g_inst.depth_uav)
    {
        ID3D11ShaderResourceView *stencil_srv = ensure_depth_stencil_srv(in.depth, depth_slot);
        if (stencil_srv != nullptr)
        {
            ID3D11UnorderedAccessView *flip_depth_uav = nullptr;
#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
            if (flip_written && flip_targets != nullptr && flip_targets->depth_uav)
                flip_depth_uav = flip_targets->depth_uav.Get();
#endif
            bool wrote_flip = false;
            if (ngxshaders::dispatch_cloth_depth_repair_cs(
                    ctx, g_d11_device.Get(), g_inst.depth_srv.Get(), stencil_srv,
                    motion_slot->srv.Get(), g_inst.depth_uav.Get(), key.rw, key.rh,
                    flip_depth_uav, &wrote_flip, &ngx12_shader_log_cb))
            {
                const bool shared =
                    ngx_dlssg::should_skip_dlssg_cloth_repair(true, flip_written, wrote_flip);
                if (out_did_cloth_repair != nullptr)
                    *out_did_cloth_repair = shared;
                if (!g_inst.sr_cloth_repair_logged)
                {
                    g_inst.sr_cloth_repair_logged = true;
                    log_line(blog::Level::Info,
                             "ngx12_core sr_cloth_depth_repair_active w=" + std::to_string(key.rw) +
                                 " h=" + std::to_string(key.rh) +
                                 " flip_shared=" + (shared ? "1" : "0"));
                }
            }
        }
    }

    // 2026-12-25（DLSS SR 静态世界 FP32 运动矢量去量化）：
    // 仅在非升格 10-bit MV、depth_scale==1 且相机有效运动时原地去量化共享 motion_d11；
    // flip_fusion == false 时，NgxDlssG 会读取已去量化的 motion_d11 并执行近似幂等的二次去量化。
    if (g_sr_mv_dequant.load(std::memory_order_relaxed) &&
        motion_slot != nullptr && motion_slot->srv && depth_slot != nullptr &&
        ngx_dlssg::is_cloth_supported_motion_format(static_cast<std::uint32_t>(motion_slot->fmt)) &&
        !mv_precision::is_upgraded_motion_format(static_cast<std::uint32_t>(motion_slot->fmt)) &&
        std::fabs(g_depth_scale - 1.0f) < 1e-6f && g_inst.depth_srv && g_inst.motion_uav &&
        depth_slot->w == key.rw && depth_slot->h == key.rh &&
        motion_slot->w == key.rw && motion_slot->h == key.rh)
    {
        ngx_dlssg::CameraPoseInput cam_in {};
        cam_in.valid = in.camera_pose.valid;
        cam_in.orthographic = in.camera_pose.orthographic;
        cam_in.camera_id = in.camera_pose.camera_id;
        std::memcpy(cam_in.w2c, in.camera_pose.w2c, sizeof(cam_in.w2c));
        cam_in.fov_v_rad = in.camera_pose.fov_v_rad;
        cam_in.aspect = in.camera_pose.aspect;
        cam_in.near_z = in.camera_pose.near_z;
        cam_in.far_z = in.camera_pose.far_z;
        float clip_to_prev[16] {};
        if (g_inst.cam_tracker.step(cam_in, key.rw, key.rh, instance_key,
                                    in.reset || g_inst.first_frame, clip_to_prev) &&
            ngxshaders::dispatch_dequant_upscale_mv_cs(
                ctx, g_d11_device.Get(), g_inst.depth_srv.Get(), motion_slot->srv.Get(),
                g_inst.motion_uav.Get(), clip_to_prev, key.rw, key.rh, &ngx12_shader_log_cb))
        {
            if (!g_inst.sr_mv_dequant_logged)
            {
                g_inst.sr_mv_dequant_logged = true;
                log_line(blog::Level::Info,
                         "ngx12_core sr_mv_dequant_active w=" + std::to_string(key.rw) +
                             " h=" + std::to_string(key.rh));
            }
        }
    }
    else
    {
        g_inst.cam_tracker.reset();
    }

    // 4) D3D11 -> D3D12 单向共享围栏信号。
    const std::uint64_t v_in = g_d11_to_d12_val + 1;
    if (FAILED(g_d11_ctx4->Signal(g_fence_d11_to_d12_d11.Get(), v_in)))
    {
        static std::atomic<std::uint32_t> s_sig_in_log { 0 };
        if (allow_throttled_log(s_sig_in_log))
            log_line(blog::Level::Error, "ngx12_core signal_d11_to_d12_fail");
        (void)check_and_handle_device_removed_locked();
        return false;
    }
    g_d11_to_d12_val = v_in;
    // 2026-12-25（Ngx12 P0）：已与 FfxBackend.cpp 对齐移除此处冗余 Flush；正常路径由后续
    // D3D12 Wait / D3D11 Wait 同步，冷路径（drain_queue_for_retire_locked）与早退路径显式 Flush 防悬空。

    // 5) 3 槽命令环：仅在该槽上轮任务尚未完成时等待（异步 GPU 流水）。
    // 2026-12-23：槽位完成围栏复用 g_fence_d12_to_d11_d12，与 D3D12->D3D11 交接共用单次 Signal。
    const std::uint32_t slot = static_cast<std::uint32_t>(g_inst.frame_count % 3u);
    if (g_slot_fence_val[slot] != 0 &&
        !wait_fence_value(g_fence_d12_to_d11_d12.Get(), g_slot_fence_val[slot],
                          g_slot_fence_events[slot].load(std::memory_order_acquire)))
    {
        static std::atomic<std::uint32_t> s_slot_wait_log { 0 };
        if (allow_throttled_log(s_slot_wait_log))
            log_line(blog::Level::Error, "ngx12_core slot_wait_fail slot=" + std::to_string(slot));
        (void)check_and_handle_device_removed_locked();
        return false;
    }

    // 2026-12-26（OSD/FPS 浮窗 NGX12 超分 GPU 耗时）：slot 已由上方 wait_fence_value 确认完成，
    // 在此零等待回读上一轮时间戳；关闭 OSD 时仅 1 次 relaxed 读并清标记。
    const bool timing_on = g_upscale_timing_enabled.load(std::memory_order_relaxed);
    if (timing_on)
    {
        if (!g_upscale_ts_init_attempted && g_external_d12 && g_d12_queue)
        {
            g_upscale_ts_init_attempted = true;
            UINT64 freq = 0;
            if (SUCCEEDED(g_d12_queue->GetTimestampFrequency(&freq)) && freq > 0)
            {
                D3D12_QUERY_HEAP_DESC qhd {};
                qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
                qhd.Count = 6u;
                D3D12_HEAP_PROPERTIES hp {};
                hp.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC rd {};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rd.Width = 6ull * sizeof(UINT64);
                rd.Height = 1;
                rd.DepthOrArraySize = 1;
                rd.MipLevels = 1;
                rd.SampleDesc.Count = 1;
                rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if (SUCCEEDED(g_external_d12->CreateQueryHeap(
                        &qhd, IID_PPV_ARGS(g_upscale_ts_heap.ReleaseAndGetAddressOf()))) &&
                    SUCCEEDED(g_external_d12->CreateCommittedResource(
                        &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                        nullptr, IID_PPV_ARGS(g_upscale_ts_readback.ReleaseAndGetAddressOf()))))
                {
                    g_upscale_ts_freq = freq;
                }
                else
                {
                    g_upscale_ts_heap.Reset();
                    g_upscale_ts_readback.Reset();
                }
            }
        }
        if (g_slot_ts_recorded[slot] && g_upscale_ts_heap && g_upscale_ts_readback &&
            g_upscale_ts_freq > 0)
        {
            const std::size_t base_idx = static_cast<std::size_t>(slot) * 2u;
            D3D12_RANGE rr {
                base_idx * sizeof(UINT64),
                (base_idx + 2u) * sizeof(UINT64)
            };
            void *mapped = nullptr;
            if (SUCCEEDED(g_upscale_ts_readback->Map(0, &rr, &mapped)) && mapped != nullptr)
            {
                const auto *ts = reinterpret_cast<const UINT64 *>(mapped);
                const UINT64 t0 = ts[base_idx];
                const UINT64 t1 = ts[base_idx + 1u];
                D3D12_RANGE wr { 0, 0 };
                g_upscale_ts_readback->Unmap(0, &wr);
                if (t1 > t0)
                {
                    const float ms = static_cast<float>(
                        static_cast<double>(t1 - t0) * 1000.0 /
                        static_cast<double>(g_upscale_ts_freq));
                    if (ms > 0.01f && ms < 200.0f)
                    {
                        g_upscale_latest_ms.store(ms, std::memory_order_relaxed);
                        const float prev_avg = g_upscale_avg_ms.load(std::memory_order_relaxed);
                        const float next_avg = (prev_avg <= 0.0f) ? ms : (prev_avg * 0.85f + ms * 0.15f);
                        g_upscale_avg_ms.store(next_avg, std::memory_order_relaxed);
                    }
                }
            }
        }
        g_slot_ts_recorded[slot] = false;
    }
    else
    {
        for (int i = 0; i < 3; ++i)
            g_slot_ts_recorded[i] = false;
    }

    const ngx_param_map::ResetInput rin { in.reset, g_inst.first_frame };
    const int reset_val = ngx_param_map::map_reset(rin) ? 1 : 0;
    const bool use_reactive_param =
        g_use_reactive && g_inst.reactive_d12 &&
        ngx_param_map::reactive_size_ok(key.rw, key.rh, in.render_w, in.render_h);

    // 6) 所有 CPU 侧参数写入与守卫检查必须在 Reset 命令列表之前完成，
    //    确保早退时命令列表保持闭合状态。
    if (g_params == nullptr)
        return false;
    // ffx::FrameInput 的 jitter_x/y 与 motion_scale_x/y 已由 Dx11FsrBridge.cpp 完成像素映射，
    // 直接透传，不得再套 map_jitter/map_mv_scale（会二次翻转）。
    // 2026-12-25（Ngx12 P0）：批量单次 SEH 写入全部每帧参数；禁用 reactive 时无条件写 nullptr。
    FrameParamBatch12 batch {};
    batch.color = g_inst.color_d12.Get();
    batch.output = g_inst.output_d12.Get();
    batch.depth = g_inst.depth_d12.Get();
    batch.motion_vectors = g_inst.motion_d12.Get();
    batch.bias_current_color_mask = use_reactive_param ? g_inst.reactive_d12.Get() : nullptr;
    batch.jitter_x = in.jitter_x;
    batch.jitter_y = in.jitter_y;
    batch.mv_scale_x = in.motion_scale_x;
    batch.mv_scale_y = in.motion_scale_y;
    batch.frame_time_delta_ms = in.frame_time_delta_ms;
    batch.exposure_scale = 1.0f;
    batch.pre_exposure = in.pre_exposure;
    batch.reset = reset_val;
    batch.indicator_invert_y = 1;
    batch.width = key.rw;
    batch.height = key.rh;
    batch.subrect_w = key.rw;
    batch.subrect_h = key.rh;
    batch.has_frame_time_delta = g_set_frame_time_delta;
    if (!set_frame_params_batch(g_params, batch))
        return false;

    // 7) D3D12 侧等待 D3D11 预处理完成，再 Reset 并记录命令列表。
    const HRESULT qw_hr = g_d12_queue->Wait(g_fence_d11_to_d12_d12.Get(), v_in);
    if (FAILED(qw_hr))
    {
        static std::atomic<std::uint32_t> s_queue_wait_log { 0 };
        if (allow_throttled_log(s_queue_wait_log))
            log_line(blog::Level::Error, "ngx12_core queue_wait_d11_to_d12_fail hr=" +
                                             hex32(static_cast<std::uint32_t>(qw_hr)));
        (void)check_and_handle_device_removed_locked();
        return false;
    }
    const HRESULT ar_hr = g_cmd_alloc[slot]->Reset();
    if (FAILED(ar_hr))
    {
        static std::atomic<std::uint32_t> s_alloc_reset_log { 0 };
        if (allow_throttled_log(s_alloc_reset_log))
            log_line(blog::Level::Error, "ngx12_core alloc_reset_fail slot=" + std::to_string(slot) +
                                             " hr=" + hex32(static_cast<std::uint32_t>(ar_hr)));
        // 2026-12-25（Ngx12 P0）：前面已入队 g_d12_queue->Wait(v_in)，早退前须冲刷 D3D11
        // 确保 Signal(v_in) 送达驱动，避免 Wait(v_in) 悬空。
        if (!check_and_handle_device_removed_locked())
            ctx->Flush();
        return false;
    }
    const HRESULT lr_hr = g_cmd_list->Reset(g_cmd_alloc[slot].Get(), nullptr);
    if (FAILED(lr_hr))
    {
        static std::atomic<std::uint32_t> s_list_reset_log { 0 };
        if (allow_throttled_log(s_list_reset_log))
            log_line(blog::Level::Error, "ngx12_core list_reset_fail slot=" + std::to_string(slot) +
                                             " hr=" + hex32(static_cast<std::uint32_t>(lr_hr)));
        if (!check_and_handle_device_removed_locked())
            ctx->Flush();
        return false;
    }

    auto append_transition = [](D3D12_RESOURCE_BARRIER *arr, UINT &count, ID3D12Resource *res,
                                D3D12_RESOURCE_STATES before,
                                D3D12_RESOURCE_STATES after)
    {
        if (res == nullptr || before == after)
            return;
        D3D12_RESOURCE_BARRIER &b = arr[count++];
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
    };

    // 批量提交 EvaluateFeature 前的状态转换（最多 5 个资源屏障）。
    D3D12_RESOURCE_BARRIER pre_bars[5] {};
    UINT pre_count = 0;
    append_transition(pre_bars, pre_count, g_inst.color_d12.Get(), D3D12_RESOURCE_STATE_COMMON,
                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    append_transition(pre_bars, pre_count, g_inst.depth_d12.Get(), D3D12_RESOURCE_STATE_COMMON,
                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    append_transition(pre_bars, pre_count, g_inst.motion_d12.Get(), D3D12_RESOURCE_STATE_COMMON,
                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (use_reactive_param)
        append_transition(pre_bars, pre_count, g_inst.reactive_d12.Get(),
                          D3D12_RESOURCE_STATE_COMMON,
                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    append_transition(pre_bars, pre_count, g_inst.output_d12.Get(), D3D12_RESOURCE_STATE_COMMON,
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (pre_count > 0)
        g_cmd_list->ResourceBarrier(pre_count, pre_bars);

    bool record_ts = false;
    if (timing_on && g_upscale_ts_heap && g_upscale_ts_readback && g_upscale_ts_freq > 0 &&
        ((g_upscale_ts_seq++ & 31u) == 0u))
    {
        g_cmd_list->EndQuery(g_upscale_ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2u);
        record_ts = true;
    }

    unsigned long eval_ex = 0;
    const NVSDK_NGX_Result eval_rc = guarded_eval_feature(
        g_entries.eval, g_cmd_list.Get(), g_inst.feature, g_params, nullptr, &eval_ex);

    if (eval_ex != 0)
    {
        // SEH 崩溃发生在 EvaluateFeature 内部：命令列表可能已损坏，只 Close 不执行，
        // 立即锁存全局放手位并释放资源。
        const HRESULT cl_hr = g_cmd_list->Close();
        if (FAILED(cl_hr))
            log_line(blog::Level::Error, "ngx12_core eval_crash_list_close_fail hr=" +
                                             hex32(static_cast<std::uint32_t>(cl_hr)));
        ++g_inst.eval_fail_streak;
        log_line(blog::Level::Error,
                 "ngx12_core eval_fail rc=" + hex32(static_cast<std::uint32_t>(eval_rc)) +
                     " ex=" + hex32(static_cast<std::uint32_t>(eval_ex)) +
                     " streak=" + std::to_string(g_inst.eval_fail_streak));
        g_release_all.store(true, std::memory_order_release);
        g_let_go_released.store(true, std::memory_order_release);
        log_line(blog::Level::Error, "ngx12_core release_all reason=eval_crash");
        // 前序已入队 g_d12_queue->Wait(v_in)，退出前非移除态补 Flush 防 Wait(v_in) 悬空。
        if (!g_exiting.load(std::memory_order_acquire) && !is_device_removed_locked())
            ctx->Flush();
        (void)release_feature_and_pool_locked();
        return false;
    }

    auto handle_eval_failure = [&]() -> bool
    {
        // 设备丢失检测必须查 GetDeviceRemovedReason（NVSDK_NGX_Result 值域不含 DXGI 码）；
        // D3D11 或 D3D12 任一设备被移除时释放设备对象、不锁存 g_release_all，允许重建自愈。
        if (check_and_handle_device_removed_locked())
            return false;
        ++g_inst.eval_fail_streak;
        if (g_inst.eval_fail_streak <= 8u || (g_inst.eval_fail_streak % 1024u) == 0u)
            log_line(blog::Level::Error,
                     "ngx12_core eval_fail rc=" + hex32(static_cast<std::uint32_t>(eval_rc)) +
                         " ex=" + hex32(static_cast<std::uint32_t>(eval_ex)) +
                         " streak=" + std::to_string(g_inst.eval_fail_streak));
        if (g_inst.eval_fail_streak >= 3u)
        {
            g_release_all.store(true, std::memory_order_release);
            g_let_go_released.store(true, std::memory_order_release);
            log_line(blog::Level::Error, "ngx12_core release_all reason=eval_fail_streak");
            (void)release_feature_and_pool_locked();
        }
        return false;
    };

    // 批量提交 EvaluateFeature 后的状态转换（转回 COMMON）。
    if (record_ts && eval_rc == NVSDK_NGX_Result_Success)
    {
        g_cmd_list->EndQuery(g_upscale_ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2u + 1u);
        g_cmd_list->ResolveQueryData(g_upscale_ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                                     slot * 2u, 2u, g_upscale_ts_readback.Get(),
                                     static_cast<UINT64>(slot * 2u) * sizeof(UINT64));
    }
    D3D12_RESOURCE_BARRIER post_bars[5] {};
    UINT post_count = 0;
    append_transition(post_bars, post_count, g_inst.color_d12.Get(),
                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    append_transition(post_bars, post_count, g_inst.depth_d12.Get(),
                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    append_transition(post_bars, post_count, g_inst.motion_d12.Get(),
                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    if (use_reactive_param)
        append_transition(post_bars, post_count, g_inst.reactive_d12.Get(),
                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                          D3D12_RESOURCE_STATE_COMMON);
    append_transition(post_bars, post_count, g_inst.output_d12.Get(),
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    if (post_count > 0)
        g_cmd_list->ResourceBarrier(post_count, post_bars);

    const HRESULT cl_hr = g_cmd_list->Close();
    if (FAILED(cl_hr))
    {
        static std::atomic<std::uint32_t> s_list_close_log { 0 };
        if (allow_throttled_log(s_list_close_log))
            log_line(blog::Level::Error, "ngx12_core list_close_fail hr=" +
                                             hex32(static_cast<std::uint32_t>(cl_hr)));
        // 2026-12-25（Ngx12 P0）：不论 eval_rc 是否成功，未发生设备移除时均冲刷 D3D11 防 Wait(v_in) 悬空。
        if (check_and_handle_device_removed_locked())
            return false;
        ctx->Flush();
        if (eval_rc != NVSDK_NGX_Result_Success)
            return handle_eval_failure();
        return false;
    }

    g_inst.gpu_submitted = true;
    g_inst.has_untracked_submit = true;
    ID3D12CommandList *lists[] = { g_cmd_list.Get() };
    g_d12_queue->ExecuteCommandLists(1, lists);

    // 2026-12-23（单 Signal 合并）：同一 FIFO 队列 g_d12_queue 严格按提交顺序完成，
    // 单次 Signal(g_fence_d12_to_d11_d12) 同时承担 3 槽命令环完成与 D3D12->D3D11 交接；
    // 热路径每帧少一次内核队列 Signal（仅代码层语义，帧数收益未测前不作承诺）。
    const std::uint64_t v_out = g_d12_to_d11_val + 1;
    const HRESULT sig_out_hr = g_d12_queue->Signal(g_fence_d12_to_d11_d12.Get(), v_out);
    if (FAILED(sig_out_hr))
    {
        static std::atomic<std::uint32_t> s_sig_out_log { 0 };
        if (allow_throttled_log(s_sig_out_log))
            log_line(blog::Level::Error, "ngx12_core signal_d12_to_d11_fail hr=" +
                                             hex32(static_cast<std::uint32_t>(sig_out_hr)));
        // 2026-12-20：跨设备围栏信号失败无法建立 D3D12->D3D11 顺序保证；先判设备移除，
        // 设备仍在则隔离退休当前活跃代（排空失败则挂入退休队列防下帧覆写）。
        if (!check_and_handle_device_removed_locked())
            (void)release_feature_and_pool_locked();
        return false;
    }
    g_d12_to_d11_val = v_out;
    g_inst.last_submit_d12_to_d11_val = v_out;
    g_inst.has_untracked_submit = false;
    // 不变式 1：槽位完成值必须在 D3D11 Wait 之前落位，即使 Wait 失败，下帧复用同槽仍会等 v_out。
    g_slot_fence_val[slot] = v_out;
    if (record_ts && eval_rc == NVSDK_NGX_Result_Success)
        g_slot_ts_recorded[slot] = true;

    // 只要 ExecuteCommandLists 已提交且 D3D12->D3D11 共享围栏 Signal 成功，就必须无条件 Wait
    // 回 D3D11（包括 eval_rc 失败路径），防止 D3D11 下一帧覆写仍在执行的共享纹理。
    const HRESULT wait_out_hr = g_d11_ctx4->Wait(g_fence_d12_to_d11_d11.Get(), v_out);
    if (FAILED(wait_out_hr))
    {
        static std::atomic<std::uint32_t> s_wait_out_log { 0 };
        if (allow_throttled_log(s_wait_out_log))
            log_line(blog::Level::Error, "ngx12_core wait_d12_to_d11_fail hr=" +
                                             hex32(static_cast<std::uint32_t>(wait_out_hr)));
        // 2026-12-20：D3D11 未完成等待前绝不可继续 finalize_output_d11，避免读半成品共享输出。
        // 2026-12-25（Ngx12 P0）：未发生设备移除时冲刷 D3D11 防已入队 Wait(v_in) 导致同槽复用死锁。
        if (!check_and_handle_device_removed_locked())
            ctx->Flush();
        return false;
    }

    ++g_inst.frame_count;

    if (eval_rc != NVSDK_NGX_Result_Success)
        return handle_eval_failure();
    g_inst.first_frame = false;
    g_inst.eval_fail_streak = 0;

    // 8) D3D11 已等待 D3D12 超分完成，执行输出后处理/回写。
    if (!finalize_output_d11(ctx, in.output_target, odesc, hudless_target, out_hudless_written))
    {
        static std::atomic<std::uint32_t> s_out_finalize_fail_log { 0 };
        if (allow_throttled_log(s_out_finalize_fail_log))
            log_line(blog::Level::Error, "ngx12_core output_finalize_fail");
        return false;
    }

    const std::uint64_t fc = g_inst.frame_count;
    if (fc <= 4u || (fc % 1024u) == 0u)
    {
        log_line(blog::Level::Info,
                 "ngx12_core eval ok=1 rw=" + std::to_string(key.rw) +
                     " rh=" + std::to_string(key.rh) + " uw=" + std::to_string(key.uw) +
                     " uh=" + std::to_string(key.uh) + " pq_linear=" +
                     std::to_string(pq_linear ? 1 : 0) +
                     " reactive=" + std::to_string(g_use_reactive ? 1 : 0) +
                     " flags=" + hex32(g_inst.feature_flags));
    }
    return true;
}

} // namespace ngx12

#endif // DX11FSRBRIDGE_ENABLE_NGX
