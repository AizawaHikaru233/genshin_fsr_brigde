// Ngx12Backend.h —— D3D12 NGX（DLSS Super Resolution）后端，共享 D3D12SwapChainProxy 的 ID3D12Device。
//
// 2026-12-20：
//   1) 既有 D3D11 NGX 后端在同时启用 D3D12 代理交换链（Streamline DLSS-G）与 OptiScaler
//      EnableDlssInputs=auto + FGInput=dlssg 时，OptiScaler 会把 DX12 命令队列传入 D3D11
//      GpuTime_Dx11 路径导致 0xC0000005 崩溃。本模块在共享的 ID3D12Device 上直接运行
//      NVSDK_NGX_D3D12_* 超分，使 OptiScaler 同时看到 DLSSFeatureDx12 + DX12 SwapChain。
//   2) 纯逻辑层全部 inline 且仅依赖标准 C++ 头（零 D3D / Win32 / NGX 依赖），供生产运行期
//      （Ngx12Backend.cpp）与单测（Ngx12BackendTest.cpp）共用。
//   3) 不修改 NgxBackend.cpp / NgxParamGuard.h / NgxParamSpec.h，保持既有守卫与账本零扰动。
//   4) 运行期 ABI 与资源约束（2026-12-20 实测，RTX 4070 SUPER）：
//      - 10 个 NVSDK_NGX_D3D12_* 导出绑定成功；Init_Ext / GetCapabilityParameters 成功；
//      - D3D11 0x802 共享池（HDR FP16 fmt=10 flags=0x4B 与 SDR R10G10B10A2 fmt=24 flags=0xA）
//        经 D3D12 NGX EvaluateFeature 往返像素一致、Debug Layer 0 error / 0 warning；
//      - 共享 ID3D12Device 下 Streamline slSetD3DDevice 先于 Init_Ext 调用，配合双路径
//        PathListInfo（DLSS + Streamline）可正常 CreateFeature，退出时不可先于 slShutdown
//        调 Shutdown1（会 0xC0000005）。

#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>

namespace ngx12
{

// ---- 纯逻辑层（零 D3D / Win32 / NGX 依赖，供单测穷举）----

// DXGI 颜色格式 -> 同族 typed D3D12 格式（0 = 不支持，跳过该帧 fail-open）。
// 2026-12-20：NGX D3D12 要求 typed 共享纹理；ID3D12Device::OpenSharedHandle 不接收格式参数，
// 会直接继承 D3D11 共享纹理的格式，因此 D3D11 侧直接按映射后的 typed 格式建共享纹理
// （23/24→24、27/28/29→28、90/87/91→87、9/10→10、26→26）。
inline constexpr std::uint32_t typed_d12_color_format(std::uint32_t dxgi_fmt) noexcept
{
    switch (dxgi_fmt)
    {
    case 23u: // DXGI_FORMAT_R10G10B10A2_TYPELESS
    case 24u: // DXGI_FORMAT_R10G10B10A2_UNORM
        return 24u;
    case 27u: // DXGI_FORMAT_R8G8B8A8_TYPELESS
    case 28u: // DXGI_FORMAT_R8G8B8A8_UNORM
    case 29u: // DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
        return 28u;
    case 90u: // DXGI_FORMAT_B8G8R8A8_TYPELESS
    case 87u: // DXGI_FORMAT_B8G8R8A8_UNORM
    case 91u: // DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
        return 87u;
    case 9u:  // DXGI_FORMAT_R16G16B16A16_TYPELESS
    case 10u: // DXGI_FORMAT_R16G16B16A16_FLOAT
        return 10u;
    case 11u: // DXGI_FORMAT_R16G16B16A16_UNORM（NgxMvPrecisionUpgrade=1 升格后的 16-bit 颜色池）
        return 11u;
    case 26u: // DXGI_FORMAT_R11G11B10_FLOAT
        return 26u;
    default:
        return 0u;
    }
}

struct PoolFormatResult
{
    bool ok = false;
    std::uint32_t color_d12_fmt = 0;
    std::uint32_t output_d12_fmt = 0;
};

// 决定 D3D12 共享颜色池的 typed 格式：
//   - PQ 线性链激活时，color 与 output 统一为 R16G16B16A16_FLOAT(10)；
//   - 否则按输入/输出各自同族映射；任一为 0 则整帧不支持（fail-open）。
inline constexpr PoolFormatResult resolve_pool_formats(std::uint32_t in_color_fmt,
                                                       std::uint32_t in_output_fmt,
                                                       bool pq_linear_active) noexcept
{
    PoolFormatResult r {};
    if (pq_linear_active)
    {
        r.ok = true;
        r.color_d12_fmt = 10u;
        r.output_d12_fmt = 10u;
        return r;
    }
    const std::uint32_t cf = typed_d12_color_format(in_color_fmt);
    const std::uint32_t of = typed_d12_color_format(in_output_fmt);
    if (cf == 0u || of == 0u)
        return r;
    r.ok = true;
    r.color_d12_fmt = cf;
    r.output_d12_fmt = of;
    return r;
}

struct UpscaleDims
{
    std::uint32_t uw = 0;
    std::uint32_t uh = 0;
    bool downsample_needed = false;
};

// 超分输出尺寸：upscale (rw<dw) / native (rw==dw) 用 display 尺寸；
// 超采样 AA (rw>dw) 先按 render 尺寸输出再 Lanczos2 下采样到 display。
inline constexpr UpscaleDims compute_upscale_dims(std::uint32_t rw, std::uint32_t rh,
                                                  std::uint32_t dw, std::uint32_t dh) noexcept
{
    UpscaleDims out {};
    if (rw == 0u || rh == 0u || dw == 0u || dh == 0u)
        return out;
    out.uw = (rw > dw) ? rw : dw;
    out.uh = (rh > dh) ? rh : dh;
    out.downsample_needed = (out.uw != dw || out.uh != dh);
    return out;
}

struct PoolKey
{
    std::uint32_t rw = 0;
    std::uint32_t rh = 0;
    std::uint32_t uw = 0;
    std::uint32_t uh = 0;
    std::uint32_t dw = 0;
    std::uint32_t dh = 0;
    std::uint32_t color_fmt = 0;
    std::uint32_t output_fmt = 0;
    bool pq_linear = false;
    bool use_reactive = false;
    bool downsample_needed = false;
};

inline constexpr bool same_pool_key(const PoolKey &a, const PoolKey &b) noexcept
{
    return a.rw == b.rw && a.rh == b.rh && a.uw == b.uw && a.uh == b.uh && a.dw == b.dw &&
           a.dh == b.dh && a.color_fmt == b.color_fmt && a.output_fmt == b.output_fmt &&
           a.pq_linear == b.pq_linear && a.use_reactive == b.use_reactive &&
           a.downsample_needed == b.downsample_needed;
}

// 原神 HDR10 交换链颜色族判定（R10G10B10A2_TYPELESS(23) / R10G10B10A2_UNORM(24)）。
inline constexpr bool is_r10g10b10a2_family(std::uint32_t fmt) noexcept
{
    return fmt == 23u || fmt == 24u;
}

// CreateFeature 失败后允许重试的窄白名单（与 NgxBackend 同口径：仅 UnsupportedParameter）。
inline constexpr bool is_retry_eligible_rc(std::uint32_t rc) noexcept
{
    return rc == 0xBAD00010u;
}

// 渲染预设合法值：0（关闭/默认）或 NGX 预设枚举 5..15（常用：11=K 一代 Transformer，13=M / 12=L 二代 Transformer）；其余回退 0。
inline constexpr int clamp_render_preset(int v) noexcept
{
    return (v == 0 || (v >= 5 && v <= 15)) ? v : 0;
}

// CreateFeature 失败后的重试判据（创建失败锁存）：
//   - 从未失败：允许创建；
//   - 非可重试失败（池/格式/共享句柄失败或非白名单 rc）：仅当池 key 或 flags 变化时才放行，
//     不因仅修改 SR 渲染预设而重试，避免相同输入每帧重复建池 + 阻塞 + 刷屏；
//   - 可重试失败（UnsupportedParameter 0xBAD00010）：池 key、flags 或 SR 渲染预设任一变化
//     （非法预设经 clamp_render_preset 归一化为 0 后比较），且距上次失败至少 min_interval_ms
//     （默认 2000ms）才放行，防止瞬态参数失败导致每帧阻塞重试；
//   - now_ms < fail_tick_ms 视为时钟回绕/异常，返回 false。
inline constexpr bool should_retry_create(bool prev_failed, bool prev_retryable,
                                         const PoolKey &prev_key, std::uint32_t prev_flags,
                                         const PoolKey &cur_key, std::uint32_t cur_flags,
                                         std::uint64_t fail_tick_ms, std::uint64_t now_ms,
                                         std::uint64_t min_interval_ms = 2000u,
                                         int prev_render_preset = 0,
                                         int cur_render_preset = 0) noexcept
{
    if (!prev_failed)
        return true;
    const bool key_or_flags_changed =
        !same_pool_key(prev_key, cur_key) || prev_flags != cur_flags;
    if (!prev_retryable)
        return key_or_flags_changed;
    const bool preset_changed =
        clamp_render_preset(prev_render_preset) != clamp_render_preset(cur_render_preset);
    if (!key_or_flags_changed && !preset_changed)
        return false;
    if (now_ms < fail_tick_ms)
        return false;
    return (now_ms - fail_tick_ms) >= min_interval_ms;
}

// CreateFeature 失败锁存：把池 key、flags、归一化后的 SR 渲染预设与退避时间戳
// 统一收口，防止散落字段遗漏清零或重试判据与记录值口径分裂。
struct CreateFailLatch
{
    bool failed = false;
    bool retryable = true;
    PoolKey key {};
    std::uint32_t flags = 0;
    int render_preset = 0;
    std::uint64_t fail_tick_ms = 0;

    constexpr void reset() noexcept
    {
        failed = false;
        retryable = true;
        key = PoolKey {};
        flags = 0;
        render_preset = 0;
        fail_tick_ms = 0;
    }

    constexpr void record(const PoolKey &fail_key, std::uint32_t fail_flags,
                          int fail_render_preset, bool is_retryable,
                          std::uint64_t now_ms) noexcept
    {
        failed = true;
        retryable = is_retryable;
        key = fail_key;
        flags = fail_flags;
        render_preset = clamp_render_preset(fail_render_preset);
        fail_tick_ms = now_ms;
    }

    constexpr bool allow_retry(const PoolKey &cur_key, std::uint32_t cur_flags,
                               int cur_render_preset, std::uint64_t now_ms,
                               std::uint64_t min_interval_ms = 2000u) const noexcept
    {
        return should_retry_create(failed, retryable, key, flags, cur_key, cur_flags,
                                   fail_tick_ms, now_ms, min_interval_ms,
                                   render_preset, cur_render_preset);
    }
};

// Provider 软失败重试预算：默认 12 次 × 5s = 60s，耗尽后置 g_release_all 避免无限退避等待。
inline constexpr bool provider_retry_exhausted(std::uint32_t attempts,
                                               std::uint32_t max_attempts = 12u) noexcept
{
    return attempts >= max_attempts;
}

// 全局放手位路由：外部 D3D12 设备存在时只看 Ngx12 的放手位，否则看 D3D11 Ngx 的放手位。
inline constexpr bool route_select_release_all(bool external_d12_present,
                                               bool ngx12_release_all,
                                               bool ngx11_release_all) noexcept
{
    return external_d12_present ? ngx12_release_all : ngx11_release_all;
}

// 2026-12-27（消除非 OptiScaler 场景的中帧 Q0<->Q1 拆分）：
// 仅当 OptiScaler.dll 已加载时将 D3D12 代理设备注入 Ngx12Backend（避免 OptiScaler 的
// GpuTime_Dx11 跨 API 队列崩溃）；未加载 OptiScaler 时 DLSS SR 留在 D3D11 NgxBackend
// 同队列执行并保留三项融合 CS，省去每帧中帧 D3D11<->D3D12 切换开销。
inline constexpr bool should_route_ngx_to_d3d12(bool optiscaler_present) noexcept
{
    return optiscaler_present;
}

// 2026-12-25（Ngx12 P0）：D3D12 设备移除时 GetCompletedValue() 返回 UINT64_MAX，
// 须识别为失败而非已完成，避免掩盖设备移除恢复路径。
inline constexpr bool is_fence_device_removed(std::uint64_t completed) noexcept
{
    return completed == UINT64_MAX;
}

inline constexpr bool is_fence_value_reached(std::uint64_t completed,
                                             std::uint64_t target) noexcept
{
    return !is_fence_device_removed(completed) && completed >= target;
}

// 2026-12-29（§44 / TODO-NGX 5.1）：D3D12 队列排空失败时的资源延后与单次回收纯逻辑契约。
enum class QueueDrainStatus
{
    Idle,
    TimedOut,
    SignalFailed,
    DeviceRemoved
};

enum class RetireAction
{
    ReleaseNow,
    DeferWithFence,
    DeferUntilDeviceLost,
    DetachForExit
};

enum class FencePollResult
{
    Pending,
    Completed,
    DeviceRemoved
};

struct QueueDrainOutcome
{
    QueueDrainStatus status = QueueDrainStatus::Idle;
    std::uint64_t wait_value = 0;
    bool has_valid_fence = false;
};

inline constexpr RetireAction decide_retire_action(const QueueDrainOutcome &outcome,
                                                   bool exiting) noexcept
{
    if (exiting)
        return RetireAction::DetachForExit;
    switch (outcome.status)
    {
    case QueueDrainStatus::Idle:
    case QueueDrainStatus::DeviceRemoved:
        return RetireAction::ReleaseNow;
    case QueueDrainStatus::TimedOut:
    case QueueDrainStatus::SignalFailed:
        return outcome.has_valid_fence ? RetireAction::DeferWithFence
                                       : RetireAction::DeferUntilDeviceLost;
    default:
        return RetireAction::DeferUntilDeviceLost;
    }
}

// 固定容量受限退休队列（零堆分配、零异常），记录 queue_id 与 fence_id 防止跨队列/跨围栏误回收。
template <typename ResourceT, std::size_t kCapacity = 4u>
class RetiredGenerationQueue
{
public:
    struct Slot
    {
        bool occupied = false;
        std::uint64_t seq = 0;
        std::uint64_t queue_id = 0;
        std::uint64_t fence_id = 0;
        std::uint64_t wait_value = 0;
        bool has_valid_fence = false;
        ResourceT resource {};
    };

    static constexpr std::size_t capacity() noexcept
    {
        return kCapacity;
    }

    std::size_t size() const noexcept
    {
        return count_;
    }

    bool empty() const noexcept
    {
        return count_ == 0u;
    }

    bool full() const noexcept
    {
        return count_ >= kCapacity;
    }

    bool has_untracked_pinned() const noexcept
    {
        for (std::size_t i = 0u; i < kCapacity; ++i)
        {
            if (slots_[i].occupied && !slots_[i].has_valid_fence)
                return true;
        }
        return false;
    }

    bool has_pending_for_queue(std::uint64_t queue_id) const noexcept
    {
        if (queue_id == 0u)
            return false;
        for (std::size_t i = 0u; i < kCapacity; ++i)
        {
            if (slots_[i].occupied && slots_[i].queue_id == queue_id)
                return true;
        }
        return false;
    }

    bool blocks_new_creation(std::uint64_t cur_queue_id) const noexcept
    {
        return full() || has_untracked_pinned() ||
               (cur_queue_id != 0u && has_pending_for_queue(cur_queue_id));
    }

    // 优先命中该 queue_id 的 !has_valid_fence pinned 槽；否则命中该 queue_id 中 seq 最大的最新未完成槽。
    ResourceT *find_pending_for_queue(std::uint64_t queue_id) noexcept
    {
        if (queue_id == 0u)
            return nullptr;
        Slot *best_pinned = nullptr;
        Slot *best_any = nullptr;
        for (std::size_t i = 0u; i < kCapacity; ++i)
        {
            Slot &s = slots_[i];
            if (!s.occupied || s.queue_id != queue_id)
                continue;
            if (!s.has_valid_fence)
            {
                if (best_pinned == nullptr || s.seq > best_pinned->seq)
                    best_pinned = &s;
            }
            if (best_any == nullptr || s.seq > best_any->seq)
                best_any = &s;
        }
        Slot *hit = (best_pinned != nullptr) ? best_pinned : best_any;
        return (hit != nullptr) ? &hit->resource : nullptr;
    }

    // 满槽返回 false，不覆写也不释放已有槽位，且不转移 res。
    bool enqueue(ResourceT &&res, std::uint64_t queue_id, std::uint64_t fence_id,
                 std::uint64_t wait_value, bool has_valid_fence) noexcept
    {
        for (std::size_t i = 0u; i < kCapacity; ++i)
        {
            Slot &s = slots_[i];
            if (!s.occupied)
            {
                s.occupied = true;
                s.seq = ++next_seq_;
                s.queue_id = queue_id;
                s.fence_id = fence_id;
                s.wait_value = wait_value;
                s.has_valid_fence = has_valid_fence;
                s.resource = std::move(res);
                ++count_;
                return true;
            }
        }
        return false;
    }

    // 先清槽位并递减计数，再调用 release_fn(tmp)，确保重入场景下仍精确单次释放。
    template <typename PollFn, typename ReleaseFn>
    std::size_t reclaim(PollFn &&poll_fn, ReleaseFn &&release_fn)
    {
        std::size_t reclaimed = 0u;
        for (std::size_t i = 0u; i < kCapacity; ++i)
        {
            Slot &s = slots_[i];
            if (!s.occupied)
                continue;
            const FencePollResult r =
                poll_fn(s.resource, s.fence_id, s.wait_value, s.has_valid_fence);
            if (r == FencePollResult::Completed || r == FencePollResult::DeviceRemoved)
            {
                ResourceT tmp = std::move(s.resource);
                s.resource = ResourceT {};
                s.occupied = false;
                s.seq = 0u;
                s.queue_id = 0u;
                s.fence_id = 0u;
                s.wait_value = 0u;
                s.has_valid_fence = false;
                --count_;
                release_fn(tmp);
                ++reclaimed;
            }
        }
        return reclaimed;
    }

    template <typename DetachFn>
    void detach_all(DetachFn &&detach_fn) noexcept
    {
        for (std::size_t i = 0u; i < kCapacity; ++i)
        {
            Slot &s = slots_[i];
            if (s.occupied)
            {
                detach_fn(s.resource);
                s.resource = ResourceT {};
                s.occupied = false;
                s.seq = 0u;
                s.queue_id = 0u;
                s.fence_id = 0u;
                s.wait_value = 0u;
                s.has_valid_fence = false;
            }
        }
        count_ = 0u;
    }

private:
    Slot slots_[kCapacity] {};
    std::size_t count_ = 0u;
    std::uint64_t next_seq_ = 0u;
};

// 2026-12-28（Issue #36）：外部 NGX 代理（OptiScaler 或改名代理）路径过滤纯逻辑。
// 当 LoadLibraryW("<DriverStore>\\_nvngx.dll") 在特定进程环境未命中 OptiScaler 劫持钩子时，
// Bridge 需要直接绑定进程内已加载的外部代理模块，同时排除驱动本体 _nvngx.dll、
// System32 目录模块以及同样导出 Init_Ext 的特征 snippet（nvngx_dlss*.dll）。
inline constexpr wchar_t ascii_tolower_w(wchar_t c) noexcept
{
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
}

inline constexpr const wchar_t *path_basename_w(const wchar_t *path) noexcept
{
    if (path == nullptr)
        return L"";
    const wchar_t *base = path;
    for (const wchar_t *p = path; *p != L'\0'; ++p)
    {
        if (*p == L'\\' || *p == L'/')
            base = p + 1;
    }
    return base;
}

inline constexpr bool is_real_nvngx_basename(const wchar_t *module_path) noexcept
{
    if (module_path == nullptr || module_path[0] == L'\0')
        return false;
    const wchar_t *base = path_basename_w(module_path);
    constexpr const wchar_t kReal[] = L"_nvngx.dll";
    std::size_t i = 0;
    for (; kReal[i] != L'\0'; ++i)
    {
        if (ascii_tolower_w(base[i]) != kReal[i])
            return false;
    }
    return base[i] == L'\0';
}

inline constexpr bool is_external_ngx_proxy_candidate_path(const wchar_t *module_path,
                                                           const wchar_t *system_dir) noexcept
{
    if (module_path == nullptr || module_path[0] == L'\0')
        return false;
    const wchar_t *base = path_basename_w(module_path);
    if (base[0] == L'\0')
        return false;
    if (is_real_nvngx_basename(base))
        return false;

    // 实测（dumpbin /exports）：nvngx_dlss.dll / nvngx_dlssg.dll 等特征 snippet 也导出
    // NVSDK_NGX_D3D11/12_Init_Ext，但缺少 Core 入口；预先过滤可避免误探测与 missing_entry 噪声。
    constexpr const wchar_t kSnippetPrefix[] = L"nvngx_dlss";
    bool is_snippet = true;
    for (std::size_t i = 0; kSnippetPrefix[i] != L'\0'; ++i)
    {
        if (ascii_tolower_w(base[i]) != kSnippetPrefix[i])
        {
            is_snippet = false;
            break;
        }
    }
    if (is_snippet)
        return false;

    if (system_dir != nullptr && system_dir[0] != L'\0')
    {
        std::size_t sys_len = 0;
        while (system_dir[sys_len] != L'\0')
            ++sys_len;
        while (sys_len > 0u && (system_dir[sys_len - 1u] == L'\\' || system_dir[sys_len - 1u] == L'/'))
            --sys_len;
        if (sys_len > 0u)
        {
            bool prefix_match = true;
            for (std::size_t i = 0; i < sys_len; ++i)
            {
                wchar_t a = ascii_tolower_w(module_path[i]);
                wchar_t b = ascii_tolower_w(system_dir[i]);
                if (a == L'\0')
                {
                    prefix_match = false;
                    break;
                }
                if (a == L'/')
                    a = L'\\';
                if (b == L'/')
                    b = L'\\';
                if (a != b)
                {
                    prefix_match = false;
                    break;
                }
            }
            if (prefix_match && (module_path[sys_len] == L'\\' || module_path[sys_len] == L'/'))
                return false;
        }
    }
    return true;
}

// 2026-12-28（Issue #36 审查修复）：判定 OptiScaler.ini 的 [Inputs] EnableDlssInputs
// 是否被显式关闭（"0" 或 ASCII 大小写不敏感 "false"，允许首尾空白）；
// 缺失/auto/true/1 或其他值一律返回 false（视为允许外部代理接管）。
inline constexpr bool is_optiscaler_dlss_inputs_disabled_value(const wchar_t *raw) noexcept
{
    if (raw == nullptr)
        return false;
    std::size_t start = 0;
    while (raw[start] == L' ' || raw[start] == L'\t' || raw[start] == L'\r' || raw[start] == L'\n')
        ++start;
    std::size_t end = start;
    while (raw[end] != L'\0')
        ++end;
    while (end > start && (raw[end - 1u] == L' ' || raw[end - 1u] == L'\t' ||
                           raw[end - 1u] == L'\r' || raw[end - 1u] == L'\n'))
        --end;
    const std::size_t len = end - start;
    if (len == 1u)
        return raw[start] == L'0';
    if (len == 5u)
    {
        return ascii_tolower_w(raw[start + 0u]) == L'f' &&
               ascii_tolower_w(raw[start + 1u]) == L'a' &&
               ascii_tolower_w(raw[start + 2u]) == L'l' &&
               ascii_tolower_w(raw[start + 3u]) == L's' &&
               ascii_tolower_w(raw[start + 4u]) == L'e';
    }
    return false;
}

#if defined(DX11FSRBRIDGE_ENABLE_NGX)

} // namespace ngx12

#include <string>
#include <vector>

#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
#include <d3d11.h>
#include <wrl/client.h>
#include "NgxDlssG.h"
#endif

struct ID3D11DeviceContext;
struct ID3D12Device;

namespace ngx_dlssg
{
struct DlssgFlipTargets;
struct DlssgHudlessTarget;
}

namespace ffx
{
struct FrameInput;
}

namespace ngx
{
struct DlssgPoolSnapshot;
}

namespace ngx12
{

// ---- 配置 setter（由 Dx11FsrBridge.cpp 的 load_config 镜像调用）----
void set_application_id(unsigned long long id);
void set_feature_dirs(const std::vector<std::wstring> &d);
void set_hdr_mode(int mode, const wchar_t *raw = nullptr, bool invalid = false);
void set_swapchain_hdr(bool hdr);
void set_render_preset(int v);
void set_frame_time_delta(bool on);
void set_use_reactive_mask(bool on);
void set_cloth_depth_repair(bool on);
void set_sr_mv_dequant(bool on);
void set_depth_scale(float scale);
void set_log_level(int lv);
void set_passthrough(bool on);
void set_refuse_unsupported(bool on);
void set_cross_key_reuse(bool on);
void set_pq_chain(bool on);
void set_provider_mode(int mode);
void set_upscale_timing_enabled(bool enabled) noexcept;
void get_upscale_time_ms(float &latest_ms, float &avg_ms) noexcept;

// ---- 共享 D3D12 设备与生命周期 ----
// 由 Dx11FsrBridge.cpp 在 D3D12 代理交换链创建成功后注入共享 native_d12；
// 销毁/回退时经代理销毁回调传 nullptr 复位。未注入或已复位时 is_routed() 为 false，
// 回落 NgxBackend D3D11。
void set_external_d3d12_device(ID3D12Device *device);
// 仅反映外部 D3D12 设备是否挂载：即使 should_release_all() 已锁存，只要外部设备仍在，
// 路由保持 Ngx12（由 ngx12::dispatch 返回 false 让上层 fail-open 到原生 FSR2，绝不回落 D3D11）。
bool is_routed() noexcept;
bool should_release_all() noexcept;

// 每帧入口（由 FfxBackend.cpp 在 BackendKind::Ngx 且 is_routed() 时调用）。
// 2026-12-21（P3/P2）：flip_targets / hudless_target 由 FfxBackend 在 g_mutex 之前预取传入；
// out_* 入口立即置 false，成功由 ngx12 写 true（失配则保持 false → 调用方走原翻转 CS 兜底）。
bool dispatch(const ffx::FrameInput &in, ID3D11DeviceContext *ctx, std::uint64_t instance_key,
              const ngx_dlssg::DlssgFlipTargets *flip_targets = nullptr,
              bool *out_did_flip = nullptr,
              const ngx_dlssg::DlssgHudlessTarget *hudless_target = nullptr,
              bool *out_hudless_written = nullptr,
              bool *out_did_cloth_repair = nullptr);

// 向 NgxDlssG 导出当前共享池 depth/motion 快照（字段布局与 NgxBackend::DlssgPoolSnapshot 一致）。
bool export_dlssg_pool_snapshot(ngx::DlssgPoolSnapshot &out);

#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
// 2026-12-21（P3）：NgxDlssG::prepare_flip_depth_mv_uavs 的池元信息只读快照（g_snap_mutex）。
bool copy_dlssg_pool_meta(std::uint64_t &epoch, std::uint32_t &rw, std::uint32_t &rh) noexcept;
// 2026-12-21（P2-2A）：SDR 直拷路径的独立只读导出（g_mutex 内拷贝 ComPtr 后立即释放锁）。
bool copy_direct_output_srv(Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> &out_srv,
                            std::uint32_t &out_w, std::uint32_t &out_h,
                            DXGI_FORMAT &out_fmt) noexcept;
#endif

// DllMain(DLL_PROCESS_DETACH) 两个分支均调用：仅 try_lock 并 Detach 全部文件级 ComPtr，
// 不阻塞等待锁（满足 loader-lock 纪律）。
void detach_on_process_exit() noexcept;

#endif // DX11FSRBRIDGE_ENABLE_NGX

} // namespace ngx12
