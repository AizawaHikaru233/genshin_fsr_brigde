// MvPrecisionUpgradeTest.cpp —— MvPrecisionUpgrade.h 的零依赖单测。
//
// 为什么要有它：候选判据、视图重映射与无锁登记表（含 ABA 防护）在真实 GPU 上出错
// 只表现为「黑屏 / 错图 / 升格失效 / 退出期崩溃」，无 GPU 单测里必须由穷举断言钉死。
// 本 target 只 include `MvPrecisionUpgrade.h`（零 D3D / Win32 / Detours 依赖），
// 在任意构型（含 Release 发布构建）默认编译运行。

#include "MvPrecisionUpgrade.h"

#include <cstdio>

using namespace mv_precision;

namespace
{
int g_checks = 0;
int g_failures = 0;

void check(bool cond, const char *what, int line)
{
    ++g_checks;
    if (!cond)
    {
        ++g_failures;
        std::printf("FAIL [line %d] %s\n", line, what);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)
#define CHECK_EQ(a, b) check((a) == (b), #a " == " #b, __LINE__)
} // namespace

// ---- is_upgrade_candidate：精确匹配 fmt=23, bind=0x28, misc=0 的大尺寸默认纹理 ----
static void test_is_upgrade_candidate()
{
    const TextureCandidateDesc base {
        3840u, 2160u, 1u, 1u, 23u, 1u, 0u, 0x28u, 0u, 0u
    };
    CHECK(is_upgrade_candidate(base));

    // 常见合法分辨率（含边界 640x360、1080p）
    {
        TextureCandidateDesc d = base;
        d.width = 640u;
        d.height = 360u;
        CHECK(is_upgrade_candidate(d));
    }
    {
        TextureCandidateDesc d = base;
        d.width = 1920u;
        d.height = 1080u;
        CHECK(is_upgrade_candidate(d));
    }

    // 拒绝：小于最小尺寸
    {
        TextureCandidateDesc d = base;
        d.width = 639u;
        CHECK(!is_upgrade_candidate(d));
    }
    {
        TextureCandidateDesc d = base;
        d.height = 359u;
        CHECK(!is_upgrade_candidate(d));
    }

    // 拒绝：非目标格式
    for (std::uint32_t fmt : { 24u, 27u, 28u, 10u, 11u, 0u })
    {
        TextureCandidateDesc d = base;
        d.format = fmt;
        CHECK(!is_upgrade_candidate(d));
    }

    // 拒绝：bind 非精确 0x28（output 池 0xA8、纯 RT 0x20、含 UAV 0x88）
    for (std::uint32_t bind : { 0x20u, 0x08u, 0xA8u, 0x88u, 0x00u })
    {
        TextureCandidateDesc d = base;
        d.bind_flags = bind;
        CHECK(!is_upgrade_candidate(d));
    }

    // 拒绝：misc / usage / cpu / mip / array / msaa 任一不符
    {
        TextureCandidateDesc d = base;
        d.misc_flags = 0x802u;
        CHECK(!is_upgrade_candidate(d));
    }
    {
        TextureCandidateDesc d = base;
        d.usage = 2u;
        CHECK(!is_upgrade_candidate(d));
    }
    {
        TextureCandidateDesc d = base;
        d.cpu_access_flags = 0x10000u;
        CHECK(!is_upgrade_candidate(d));
    }
    {
        TextureCandidateDesc d = base;
        d.mip_levels = 2u;
        CHECK(!is_upgrade_candidate(d));
    }
    {
        TextureCandidateDesc d = base;
        d.array_size = 2u;
        CHECK(!is_upgrade_candidate(d));
    }
    {
        TextureCandidateDesc d = base;
        d.sample_count = 4u;
        CHECK(!is_upgrade_candidate(d));
    }
}

// ---- decide_view_remap：23/24 重映射为 11，0/11 透传，其余记异常 ----
static void test_decide_view_remap()
{
    CHECK(decide_view_remap(23u) == ViewRemapAction::RemapToR16Unorm);
    CHECK(decide_view_remap(24u) == ViewRemapAction::RemapToR16Unorm);
    CHECK(decide_view_remap(0u) == ViewRemapAction::PassThrough);
    CHECK(decide_view_remap(11u) == ViewRemapAction::PassThrough);
    CHECK(decide_view_remap(25u) == ViewRemapAction::UnexpectedFormat);
    CHECK(decide_view_remap(28u) == ViewRemapAction::UnexpectedFormat);
    CHECK(decide_view_remap(10u) == ViewRemapAction::UnexpectedFormat);
}

// ---- 格式辅助函数 ----
static void test_format_helpers()
{
    CHECK_EQ(resolved_r10_or_r16_srv_format(11u), 11u);
    CHECK_EQ(resolved_r10_or_r16_srv_format(23u), 24u);
    CHECK_EQ(resolved_r10_or_r16_srv_format(24u), 24u);
    CHECK_EQ(resolved_r10_or_r16_srv_format(0u), 24u);

    CHECK(is_pq_input_color_format(23u));
    CHECK(is_pq_input_color_format(24u));
    CHECK(is_pq_input_color_format(11u));
    CHECK(!is_pq_input_color_format(28u));
    CHECK(!is_pq_input_color_format(10u));

    CHECK(is_upgraded_motion_format(11u));
    CHECK(!is_upgraded_motion_format(23u));
    CHECK(!is_upgraded_motion_format(24u));
}

// ---- Tracker：无锁登记表、幂等、ABA 防护、兜底清理、满表保护 ----
static void test_tracker()
{
    Tracker t;
    std::size_t slot = 999u;

    // 0 指针拒绝
    CHECK(!t.insert(0u, slot));
    CHECK(!t.contains(0u));
    CHECK_EQ(t.count_live(), 0u);

    // 基本登记与查询
    CHECK(t.insert(0x1000u, slot));
    CHECK_EQ(slot, 0u);
    CHECK(t.contains(0x1000u));
    CHECK(!t.contains(0x2000u));
    CHECK_EQ(t.count_live(), 1u);

    // 重复登记幂等，不占新槽
    std::size_t dup_slot = 999u;
    CHECK(t.insert(0x1000u, dup_slot));
    CHECK_EQ(dup_slot, 0u);
    CHECK_EQ(t.count_live(), 1u);

    // ABA 防护：用错误 expected_ptr 清理不得删除当前占位
    CHECK(!t.erase_slot(0u, 0x9999u));
    CHECK(t.contains(0x1000u));
    CHECK_EQ(t.count_live(), 1u);

    // 正确 expected_ptr 清理成功
    CHECK(t.erase_slot(0u, 0x1000u));
    CHECK(!t.contains(0x1000u));
    CHECK_EQ(t.count_live(), 0u);

    // 槽位复用 + erase_ptr 兜底清理
    CHECK(t.insert(0x3000u, slot));
    CHECK_EQ(slot, 0u);
    t.erase_ptr(0x3000u);
    CHECK(!t.contains(0x3000u));
    CHECK_EQ(t.count_live(), 0u);

    // 满表保护：写满 256 槽后第 257 个返回 false 且不越界
    for (std::size_t i = 0; i < kTrackerSlots; ++i)
    {
        std::size_t s = 0u;
        CHECK(t.insert(0x10000u + i, s));
        CHECK_EQ(s, i);
    }
    CHECK_EQ(t.count_live(), kTrackerSlots);
    std::size_t overflow_slot = 0u;
    CHECK(!t.insert(0xDEADBEEFu, overflow_slot));
    CHECK_EQ(t.count_live(), kTrackerSlots);

    // 释放中间槽后可再次登记
    CHECK(t.erase_slot(42u, 0x10000u + 42u));
    CHECK_EQ(t.count_live(), kTrackerSlots - 1u);
    CHECK(t.insert(0xBEEFu, overflow_slot));
    CHECK_EQ(overflow_slot, 42u);
    CHECK_EQ(t.count_live(), kTrackerSlots);
}

int main()
{
    test_is_upgrade_candidate();
    test_decide_view_remap();
    test_format_helpers();
    test_tracker();
    std::printf("MvPrecisionUpgradeTest: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
