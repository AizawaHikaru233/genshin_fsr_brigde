#pragma once

// AmdAntiLag2.h —— AMD Anti-Lag 2 接入的纯逻辑层（零 D3D / Win32 依赖）。
//
// 2026-12-25（Feat #1）：AMD Anti-Lag+ 为 2023 年已下线的纯驱动注入特性，无任何公开
// SDK/API，官方已由 AMD Anti-Lag 2 SDK 全面替代。本文件把配置解析、ABI 结构体/静态断言
// 与失败锁存状态机集中在此，供：
//   1) 运行期（AmdAntiLag2.cpp）直接调用，避免「测试一份、生产另一份」漂移；
//   2) AmdAntiLag2Test.cpp 在无 GPU / 无 AMD 驱动 / 无 Windows 下穷举验证。
//
// 证据口径（AMD 官方头逐字节对齐）：
//   - ffx_antilag2_dx12.h：APIData_v1 32 B、APIData_v2 176 B、Context 16 B、
//     IID_IAmdExtAntiLagApi {44085fbe-e839-40c5-bf38-0ebc5ab4d0a6}；
//   - FrameInterpolationSwapchainDX12.cpp：私有数据 IID_IFfxAntiLag2Data
//     {5083ae5b-8070-4fca-8ee5-3582dd367d13} = { Context*, bool enabled }（16 B）；
//   - ffx_antilag2_dx11.h：APIData_v1 32 B、Context 16 B、控制串
//     "delag_next_osd_supported_in_dxxp = 1"（36 B）、请求魔数 0xbf380ebc5ab4d0a6；
//     IAmdDxExtInterface 虚表布局为 [0]=AddRef、[1]=Release、[2]=虚析构函数、
//     IAmdDxExtAntiLagApi::UpdateAntiLagStateDx11 位于 [3]（不得手写 vtbl[2]）。
//
// 为什么不 include <Windows.h> / <d3d11.h>：本头被 Dx11FsrBridge.cpp 无条件包含（含
// NGX OFF 构型），且 AmdAntiLag2Test 不链接 D3D/Win32；运行期用不透明 void * 传递设备/
// 交换链指针。

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace amd_antilag2
{

// ---- 配置解析（FbLowLatency / FfxAntiLag2MaxFps）----
struct EnabledParseResult
{
    bool enabled = false;
    bool invalid = false;
};

inline constexpr bool is_ascii_space(wchar_t ch) noexcept
{
    return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n' || ch == L'\v' || ch == L'\f';
}

inline bool span_equals_ascii_ci(const wchar_t *buf, std::size_t first, std::size_t last,
                                 const wchar_t *literal) noexcept
{
    std::size_t i = first;
    std::size_t j = 0;
    while (i < last && literal[j] != L'\0')
    {
        wchar_t c = buf[i];
        if (c >= L'A' && c <= L'Z')
            c = static_cast<wchar_t>(c - L'A' + L'a');
        if (c != literal[j])
            return false;
        ++i;
        ++j;
    }
    return i == last && literal[j] == L'\0';
}

inline bool trimmed_span(const wchar_t *buf, std::size_t count, std::size_t buf_cap,
                         std::size_t &first, std::size_t &last) noexcept
{
    if (buf == nullptr || buf_cap == 0)
        return false;
    std::size_t len = count;
    if (len >= buf_cap)
        len = buf_cap - 1;
    first = 0;
    last = len;
    while (first < last && is_ascii_space(buf[first]))
        ++first;
    while (last > first && is_ascii_space(buf[last - 1]))
        --last;
    return first < last;
}

// 解析 FbLowLatency（经 parse_enabled 复用）：
//   - 缺键由调用方用默认值 L"1" 传入；
//   - 显式空串 / 全空白 / 非法 token / 超长截断（count >= buf_cap - 1）→ invalid=true + false；
//   - 接受（trim + ASCII 大小写无关）：on/1/true/yes、off/0/false/no。
inline EnabledParseResult parse_enabled(const wchar_t *buf, std::size_t count,
                                        std::size_t buf_cap) noexcept
{
    EnabledParseResult result {};
    if (buf == nullptr || buf_cap < 3 || count == 0 || count >= buf_cap - 1)
    {
        result.invalid = true;
        return result;
    }
    if (buf[count] != L'\0')
    {
        result.invalid = true;
        return result;
    }
    std::size_t first = 0;
    std::size_t last = 0;
    if (!trimmed_span(buf, count, buf_cap, first, last))
    {
        result.invalid = true;
        return result;
    }
    if (span_equals_ascii_ci(buf, first, last, L"on") ||
        span_equals_ascii_ci(buf, first, last, L"1") ||
        span_equals_ascii_ci(buf, first, last, L"true") ||
        span_equals_ascii_ci(buf, first, last, L"yes"))
    {
        result.enabled = true;
        return result;
    }
    if (span_equals_ascii_ci(buf, first, last, L"off") ||
        span_equals_ascii_ci(buf, first, last, L"0") ||
        span_equals_ascii_ci(buf, first, last, L"false") ||
        span_equals_ascii_ci(buf, first, last, L"no"))
    {
        result.enabled = false;
        return result;
    }
    result.enabled = false;
    result.invalid = true;
    return result;
}

// 0 = 不限帧；超过 1000 钳制到 1000，避免驱动限帧器配置异常值。
inline std::uint32_t clamp_max_fps(int raw) noexcept
{
    if (raw <= 0)
        return 0u;
    if (raw > 1000)
        return 1000u;
    return static_cast<std::uint32_t>(raw);
}

// ---- AMD 官方 ABI 结构体（逐字节对齐官方头）----
struct ApiDataV1
{
    unsigned int uiSize;
    unsigned int uiVersion;
    unsigned int eMode;
    const char *sControlStr;
    unsigned int uiControlStrLength;
    unsigned int maxFPS;
};
static_assert(sizeof(ApiDataV1) == 32, "ApiDataV1 must match AMD APIData_v1 (32 B)");

struct ApiDataV2
{
    unsigned int uiSize;
    unsigned int uiVersion;
    struct Flags
    {
        unsigned int unused0 : 1;
        unsigned int unused1 : 1;
        unsigned int signalFgFrameType : 1;
        unsigned int isInterpolatedFrame : 1;
        unsigned int signalGetUserInputIdx : 1;
        unsigned int signalEndOfFrameIdx : 1;
        unsigned int reserved : 26;
    } flags;
    unsigned __int64 iiFrameIdx;
    unsigned __int64 uiiReserved[19];
};
static_assert(sizeof(ApiDataV2) == 176, "ApiDataV2 must match AMD APIData_v2 (176 B)");

struct Dx12Context
{
    void *m_pAntiLagAPI = nullptr;
    bool m_enabled = false;
    unsigned int m_maxFPS = 0;
};
static_assert(sizeof(Dx12Context) == 16, "Dx12Context must match AMD DX12 Context (16 B)");
static_assert(offsetof(Dx12Context, m_pAntiLagAPI) == 0, "m_pAntiLagAPI must be at offset 0");

// FFX 4.0.2 FrameInterpolationSwapchainDX12.cpp 私有数据 IID_IFfxAntiLag2Data 的载荷。
struct FfxSwapChainPrivateData
{
    Dx12Context *context = nullptr;
    bool enabled = false;
};
static_assert(sizeof(FfxSwapChainPrivateData) == 16, "FfxSwapChainPrivateData must be 16 B");

struct Dx11Context
{
    void *m_pAntiLagAPI = nullptr;
    bool m_enabled = false;
    unsigned int m_maxFPS = 0;
};
static_assert(sizeof(Dx11Context) == 16, "Dx11Context must match AMD DX11 Context (16 B)");
static_assert(offsetof(Dx11Context, m_pAntiLagAPI) == 0, "m_pAntiLagAPI must be at offset 0");

// AMD 官方 ffx_antilag2_dx11.h 的 DX11 扩展接口 ABI（零 D3D / Win32 依赖复刻）。
// 2026-12-25（修复 DX11 启动崩溃）：官方基类在 AddRef/Release 后声明了 protected 虚析构函数
// （占 MSVC 虚表槽 [2]），派生接口 UpdateAntiLagStateDx11 位于槽 [3]；此前手写 vtbl[2]
// 误调虚析构并触发 amdxx64.dll __fastfail (0xc0000409)。改用接口指针调用后由编译器按真实布局分派。
static_assert(sizeof(long) == 4, "Win32 HRESULT ABI expects 32-bit long");

class IAmdDxExtInterface
{
public:
    virtual unsigned int AddRef() = 0;
    virtual unsigned int Release() = 0;

protected:
    IAmdDxExtInterface() {}
    virtual ~IAmdDxExtInterface() = 0 {}
};

class IAmdDxExtAntiLagApi : public IAmdDxExtInterface
{
public:
    virtual long UpdateAntiLagStateDx11(ApiDataV1 *pApiCallbackData) = 0;
};

// ---- 失败锁存状态机 ----
struct FailureLatch
{
    static constexpr std::uint32_t k_fail_threshold = 3u;
    std::uint32_t consecutive_failures = 0;
    bool latched = false;

    // 返回 true 表示本次失败后已触发锁存。
    bool record_failure() noexcept
    {
        if (latched)
            return true;
        ++consecutive_failures;
        if (consecutive_failures >= k_fail_threshold)
        {
            latched = true;
            return true;
        }
        return false;
    }

    void record_success() noexcept
    {
        consecutive_failures = 0;
    }

    void reset() noexcept
    {
        consecutive_failures = 0;
        latched = false;
    }
};

// ---- 运行期句柄（嵌入 SwapChainProxy，纯标量/原子，不持有任何 COM 强引用）----
struct Dx12State
{
    Dx12Context ctx {};
    std::atomic<bool> ready { false };
    std::atomic<bool> latched_failed { false };
    bool swapchain_bound = false;
    std::uint32_t active_max_fps = 0u;
    FailureLatch latch {};
};

// 2027-01-02（XeFG 接管期按需屏蔽 DX11 Anti-Lag 2）：
// 仅在 XeFG 交换链实际接管期间跳过纯 DX11 回退路径的 Anti-Lag 2，不写入进程级只置位不复位的
// dx11_yield_to_dx12()；若 XeFG 建链失败且 FFX 代理回落也失败而回到原生 DX11，仍可正常启用 DX11 Anti-Lag 2。
inline constexpr bool should_run_dx11_antilag2(
    bool low_latency_uses_antilag2,
    bool low_latency_uses_reflex,
    bool is_present_test,
    bool xefg_swapchain_active) noexcept
{
    return low_latency_uses_antilag2 &&
           !low_latency_uses_reflex &&
           !is_present_test &&
           !xefg_swapchain_active;
}

// ---- 运行期接口（AmdAntiLag2.cpp，Release / 测试构型均无条件编译）----
bool dx12_init(Dx12State &state, void *d12_device, void *real_swapchain,
               bool bind_ffx_swapchain, std::uint32_t max_fps,
               const char **out_diag) noexcept;
void dx12_update(Dx12State &state, bool enabled, std::uint32_t max_fps) noexcept;
void dx12_mark_end_of_frame(Dx12State &state) noexcept;
void dx12_deinit(Dx12State &state, void *real_swapchain) noexcept;
void dx12_detach_on_exit(Dx12State &state) noexcept;

void dx11_yield_to_dx12() noexcept;
bool dx11_is_yielded() noexcept;
using Dx11LogFn = void (*)(const char *line);
void dx11_on_present_post(bool enabled, std::uint32_t max_fps,
                          std::int32_t present_hr, Dx11LogFn log_fn) noexcept;
void dx11_shutdown() noexcept;
void dx11_detach_on_exit() noexcept;

}  // namespace amd_antilag2
