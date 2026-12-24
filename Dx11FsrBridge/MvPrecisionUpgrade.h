// MvPrecisionUpgrade.h —— 路线 A 生产化：16-bit 运动矢量 / 颜色 RT 池精度升格纯逻辑层。
//
// 为什么要有这个模块：
//   原神的速度着色器写入的 `fmt=23/R10G10B10A2_TYPELESS, bind=0x28(SRV|RT), misc=0` 纹理池
//   同时承担 motion 与 color 角色。实测证明（路线 A Step 1/Step 2）当该池在创建期升格为
//   `DXGI_FORMAT_R16G16B16A16_UNORM (11)` 后，游戏着色器原生输出真 16-bit 精度（角色与世界
//   均 64 倍细于 10-bit，off10_pct=98.8%~99.2%，mean_err10=0.331~0.346），无需额外 GPU 通道，
//   且 DLSS-G 可跳过 10-bit 去量化。
//
// 本头文件只放纯判定与无锁登记表（仅依赖标准 C++ 头，零 D3D/Win32/Detours 依赖），
// 以便在任意构型（含 Release 发布构建）由 MvPrecisionUpgradeTest 直接编译回归。

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace mv_precision
{

// DXGI 格式号与绑定位（避免纯头引入 d3d11.h；数值与 dxgiformat.h / d3d11.h 一致）。
inline constexpr std::uint32_t kFmtR10G10B10A2Typeless = 23u;
inline constexpr std::uint32_t kFmtR10G10B10A2Unorm    = 24u;
inline constexpr std::uint32_t kFmtR16G16B16A16Unorm   = 11u;
inline constexpr std::uint32_t kBindSrvRt              = 0x28u; // D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET
inline constexpr std::uint32_t kUsageDefault           = 0u;    // D3D11_USAGE_DEFAULT
inline constexpr std::uint32_t kMinWidth               = 640u;
inline constexpr std::uint32_t kMinHeight              = 360u;
inline constexpr std::size_t kTrackerSlots             = 256u;

// 纹理创建描述子（与 D3D11_TEXTURE2D_DESC 一一对应的纯值拷贝，便于单测构造）。
struct TextureCandidateDesc
{
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t mip_levels = 1;
    std::uint32_t array_size = 1;
    std::uint32_t format = 0;
    std::uint32_t sample_count = 1;
    std::uint32_t usage = 0;
    std::uint32_t bind_flags = 0;
    std::uint32_t cpu_access_flags = 0;
    std::uint32_t misc_flags = 0;
};

// 候选判据：精确匹配已实测的 motion/color 共享池形态。
// 为什么要全字段精确匹配（而不是只看 Format）：
//   - `bind=0xA8` 是 output 池（带 UAV），`misc=0x802` 是桥共享纹理，都不能升格；
//   - 已带 CPU 访问 / 多 mip / 数组 / MSAA / 小尺寸的诊断或中间纹理也不升格，避免影响未知路径。
inline constexpr bool is_upgrade_candidate(const TextureCandidateDesc &d) noexcept
{
    return d.format == kFmtR10G10B10A2Typeless &&
           d.bind_flags == kBindSrvRt &&
           d.misc_flags == 0u &&
           d.usage == kUsageDefault &&
           d.cpu_access_flags == 0u &&
           d.mip_levels == 1u &&
           d.array_size == 1u &&
           d.sample_count == 1u &&
           d.width >= kMinWidth &&
           d.height >= kMinHeight;
}

// 升格纹理上的视图描述符格式重映射动作。
enum class ViewRemapAction
{
    PassThrough,      // 已是 11 或未指定格式（desc==nullptr/UNKNOWN），原样透传
    RemapToR16Unorm,  // 请求 23/24（R10G10B10A2），必须改为 11（R16G16B16A16_UNORM）
    UnexpectedFormat, // 非预期格式族（如 _UINT）：记录告警后透传，不静默猜测
};

inline constexpr ViewRemapAction decide_view_remap(std::uint32_t requested_fmt) noexcept
{
    if (requested_fmt == kFmtR10G10B10A2Typeless || requested_fmt == kFmtR10G10B10A2Unorm)
        return ViewRemapAction::RemapToR16Unorm;
    if (requested_fmt == 0u || requested_fmt == kFmtR16G16B16A16Unorm)
        return ViewRemapAction::PassThrough;
    return ViewRemapAction::UnexpectedFormat;
}

// 后端正向读取输入纹理时的 SRV 格式：升格后的 11 用 11，其余沿用 24（R10G10B10A2_UNORM）。
inline constexpr std::uint32_t resolved_r10_or_r16_srv_format(std::uint32_t tex_fmt) noexcept
{
    return (tex_fmt == kFmtR16G16B16A16Unorm) ? kFmtR16G16B16A16Unorm : kFmtR10G10B10A2Unorm;
}

// PQ 线性链是否接受该输入颜色格式：23/24 为原生 10-bit，11 为升格后的 16-bit 颜色池。
inline constexpr bool is_pq_input_color_format(std::uint32_t tex_fmt) noexcept
{
    return tex_fmt == kFmtR10G10B10A2Typeless ||
           tex_fmt == kFmtR10G10B10A2Unorm ||
           tex_fmt == kFmtR16G16B16A16Unorm;
}

// 运动矢量输入是否已是真 16-bit（用于跳过 10-bit 平方解码/去量化通道）。
inline constexpr bool is_upgraded_motion_format(std::uint32_t tex_fmt) noexcept
{
    return tex_fmt == kFmtR16G16B16A16Unorm;
}

// 无锁升格纹理登记表。
//
// 为什么不用 std::mutex + unordered_set：
//   1) CreateSRV/UAV/RTV 是每帧热路径调用，无锁扫描 256 槽（实际在用量仅 ~8 张）零锁竞争；
//   2) 纹理销毁回调（IUnknown::Release）可能在任意线程甚至 DLL 退出期触发，禁止在回调内取锁、
//      打日志或访问可能已析构的容器；CAS 清理单槽是异步信号安全的纯原子操作。
class Tracker
{
public:
    // 登记 ptr；已在表中时幂等返回 true（out_slot 给出已有槽号）。
    bool insert(std::uint64_t ptr, std::size_t &out_slot) noexcept
    {
        if (ptr == 0u)
            return false;
        const std::size_t hw = m_high_water.load(std::memory_order_acquire);
        for (std::size_t i = 0; i < hw; ++i)
        {
            if (m_slots[i].load(std::memory_order_acquire) == ptr)
            {
                out_slot = i;
                return true;
            }
        }
        for (std::size_t i = 0; i < kTrackerSlots; ++i)
        {
            std::uint64_t expected = 0u;
            if (m_slots[i].compare_exchange_strong(expected, ptr, std::memory_order_acq_rel,
                                                    std::memory_order_relaxed))
            {
                std::size_t cur = m_high_water.load(std::memory_order_relaxed);
                while (cur < i + 1u &&
                       !m_high_water.compare_exchange_weak(cur, i + 1u, std::memory_order_release,
                                                           std::memory_order_relaxed))
                {
                }
                out_slot = i;
                return true;
            }
        }
        return false;
    }

    // 查询 ptr 是否处于升格表（热路径；只读 acquire 扫描高水位前缀）。
    bool contains(std::uint64_t ptr) const noexcept
    {
        if (ptr == 0u)
            return false;
        const std::size_t hw = m_high_water.load(std::memory_order_acquire);
        for (std::size_t i = 0; i < hw; ++i)
        {
            if (m_slots[i].load(std::memory_order_acquire) == ptr)
                return true;
        }
        return false;
    }

    // 按槽号 + 期望指针 CAS 清空：防止旧令牌析构时误删同槽新占用的不同纹理（ABA 防护）。
    bool erase_slot(std::size_t slot, std::uint64_t expected_ptr) noexcept
    {
        if (slot >= kTrackerSlots || expected_ptr == 0u)
            return false;
        std::uint64_t expected = expected_ptr;
        return m_slots[slot].compare_exchange_strong(expected, 0u, std::memory_order_release,
                                                     std::memory_order_relaxed);
    }

    // 兜底按指针清空（例如 SetPrivateDataInterface 失败未挂令牌时）。
    void erase_ptr(std::uint64_t ptr) noexcept
    {
        if (ptr == 0u)
            return;
        const std::size_t hw = m_high_water.load(std::memory_order_acquire);
        for (std::size_t i = 0; i < hw; ++i)
        {
            std::uint64_t expected = ptr;
            (void)m_slots[i].compare_exchange_strong(expected, 0u, std::memory_order_release,
                                                     std::memory_order_relaxed);
        }
    }

    // 当前有效登记数（供单测与诊断）。
    std::size_t count_live() const noexcept
    {
        std::size_t live = 0;
        const std::size_t hw = m_high_water.load(std::memory_order_acquire);
        for (std::size_t i = 0; i < hw; ++i)
        {
            if (m_slots[i].load(std::memory_order_acquire) != 0u)
                ++live;
        }
        return live;
    }

private:
    std::array<std::atomic<std::uint64_t>, kTrackerSlots> m_slots {};
    std::atomic<std::size_t> m_high_water { 0u };
};

} // namespace mv_precision
