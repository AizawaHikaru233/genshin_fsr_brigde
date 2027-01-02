// NgxTransOutlineMvTest.cpp —— CO-TRANS-OUTLINE-MV-01 半透明描边 MV 源头修复离线单测与 D3D11 逐位对照。
//
// 2027-01-02（CO-TRANS-OUTLINE-MV-01）：
//   1) should_run_trans_outline_mv_repair 全 128 项真值表；
//   2) repair_trans_outline_mv_cpu 边界/快退/r=1,r=2/决胜序/拒绝不透明/[-0.05,0.25]/零负 NaN Inf；
//   3) repair_trans_outline_mv_cpu -> dilate_mv_vel_3c_cpu 串联（证明 m_outl 外背景像素被采纳）；
//   4) 真实 D3D11 GPU/CPU 逐位对齐（打印实际 D3D_FEATURE_LEVEL 与纹理初始化路径）：
//      - 非对称 Y-flip（t2/t3 底向上 vs t0/t1/u0 顶向下）；
//      - R10G10B10A2_TYPELESS (23) 与 R16G16B16A16_UNORM (11) 原始 motion；
//      - R32G8X24_TYPELESS (DSV|SRV，优先 STAGING+CopyResource，失败回退 VS/PS SV_Depth)；
//      - R24G8_TYPELESS (DSV|SRV 零 epsilon 相等不误触发，优先 STAGING+CopyResource，失败回退 ClearDSV)。

#include "NgxDepthSrvFmt.h"
#include "NgxDlssG.h"
#include "NgxDlssGDilateHlsl.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace
{

using Microsoft::WRL::ComPtr;
using ngx_dlssg::dilate_mv_vel_3c_cpu;
using ngx_dlssg::dilate_raw_motion_srv_format;
using ngx_dlssg::kRepairTransOutlineMvHlsl;
using ngx_dlssg::repair_trans_outline_mv_cpu;
using ngx_dlssg::should_run_trans_outline_mv_repair;
using ngx_dlssg::TransOutlineMvRepairStats;

int g_checks = 0;
int g_failures = 0;

void check(bool cond, const char *what, int line)
{
    ++g_checks;
    if (!cond)
    {
        ++g_failures;
        std::printf("FAIL [L%d]: %s\n", line, what);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

std::uint32_t f32_bits(float v) noexcept
{
    std::uint32_t b = 0u;
    std::memcpy(&b, &v, sizeof(b));
    return b;
}

bool f32_bits_equal_or_nan(float a, float b) noexcept
{
    if (std::isnan(a) && std::isnan(b))
        return true;
    return f32_bits(a) == f32_bits(b);
}

std::uint16_t f32_to_f16(float v) noexcept
{
    const std::uint32_t bits = f32_bits(v);
    const std::uint32_t sign = (bits >> 16) & 0x8000u;
    const int exp = static_cast<int>((bits >> 23) & 0xFFu) - 127 + 15;
    std::uint32_t mant = bits & 0x007FFFFFu;
    if (exp <= 0)
    {
        if (exp < -10)
            return static_cast<std::uint16_t>(sign);
        mant |= 0x00800000u;
        const int shift = 14 - exp;
        return static_cast<std::uint16_t>(sign | (mant >> shift));
    }
    if (exp >= 31)
        return static_cast<std::uint16_t>(sign | 0x7C00u | (mant ? 0x0200u : 0u));
    return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp) << 10) | (mant >> 13));
}

float f16_to_f32(std::uint16_t h) noexcept
{
    const std::uint32_t sign = (static_cast<std::uint32_t>(h) & 0x8000u) << 16;
    const std::uint32_t exp = (static_cast<std::uint32_t>(h) >> 10) & 0x1Fu;
    std::uint32_t mant = static_cast<std::uint32_t>(h) & 0x03FFu;
    std::uint32_t out = 0u;
    if (exp == 0u)
    {
        if (mant == 0u)
        {
            out = sign;
        }
        else
        {
            int e = -14;
            while ((mant & 0x0400u) == 0u)
            {
                mant <<= 1;
                --e;
            }
            mant &= 0x03FFu;
            out = sign | (static_cast<std::uint32_t>(e + 127) << 23) | (mant << 13);
        }
    }
    else if (exp == 31u)
    {
        out = sign | 0x7F800000u | (mant << 13);
    }
    else
    {
        out = sign | ((exp - 15u + 127u) << 23) | (mant << 13);
    }
    float f = 0.0f;
    std::memcpy(&f, &out, sizeof(f));
    return f;
}

float quant_f16(float v) noexcept
{
    return f16_to_f32(f32_to_f16(v));
}

std::uint32_t pack_r10g10b10a2_b(std::uint32_t b10) noexcept
{
    return (b10 & 0x3FFu) << 20;
}

std::uint64_t pack_r16g16b16a16_b(std::uint16_t b16) noexcept
{
    return static_cast<std::uint64_t>(b16) << 32;
}

const char *feature_level_name(D3D_FEATURE_LEVEL fl) noexcept
{
    switch (fl)
    {
    case D3D_FEATURE_LEVEL_11_1: return "11_1";
    case D3D_FEATURE_LEVEL_11_0: return "11_0";
    case D3D_FEATURE_LEVEL_10_1: return "10_1";
    case D3D_FEATURE_LEVEL_10_0: return "10_0";
    default: return "other";
    }
}

void test_truth_table()
{
    for (int mask = 0; mask < 128; ++mask)
    {
        const bool enabled = (mask & (1 << 0)) != 0;
        const bool xefg = (mask & (1 << 1)) != 0;
        const bool live_active = (mask & (1 << 2)) != 0;
        const bool has_frozen = (mask & (1 << 3)) != 0;
        const bool differs = (mask & (1 << 4)) != 0;
        const bool accepted = (mask & (1 << 5)) != 0;
        const bool flip_ok = (mask & (1 << 6)) != 0;
        const bool expected = enabled && !xefg && live_active && has_frozen &&
                              differs && accepted && flip_ok;
        const bool got = should_run_trans_outline_mv_repair(
            enabled, xefg, live_active, has_frozen, differs, accepted, flip_ok);
        CHECK(got == expected);
    }
    CHECK(!should_run_trans_outline_mv_repair(false, false, true, true, true, true, true));
}

struct CpuScene
{
    std::uint32_t w = 0u;
    std::uint32_t h = 0u;
    std::vector<float> live_d;
    std::vector<float> frozen_raw_d; // 底向上
    std::vector<float> raw_b;        // 底向上
    std::vector<float> mv_x;
    std::vector<float> mv_y;

    CpuScene(std::uint32_t width, std::uint32_t height, float bg_d = 0.01f,
             float bg_mx = -150.0f, float bg_my = 0.0f)
        : w(width), h(height),
          live_d(static_cast<std::size_t>(width) * height, bg_d),
          frozen_raw_d(static_cast<std::size_t>(width) * height, bg_d),
          raw_b(static_cast<std::size_t>(width) * height, 0.0f),
          mv_x(static_cast<std::size_t>(width) * height, quant_f16(bg_mx)),
          mv_y(static_cast<std::size_t>(width) * height, quant_f16(bg_my))
    {
    }

    void set_px(std::uint32_t x, std::uint32_t y, float lz, float fz,
                float mx, float my, float fg_b)
    {
        const std::size_t idx = static_cast<std::size_t>(y) * w + x;
        const std::size_t raw_idx = static_cast<std::size_t>(h - 1u - y) * w + x;
        live_d[idx] = lz;
        frozen_raw_d[raw_idx] = fz;
        raw_b[raw_idx] = fg_b;
        mv_x[idx] = quant_f16(mx);
        mv_y[idx] = quant_f16(my);
    }

    std::size_t idx(std::uint32_t x, std::uint32_t y) const noexcept
    {
        return static_cast<std::size_t>(y) * w + x;
    }
};

void test_cpu_unit_cases()
{
    // 1. 空指针与零尺寸安全返回。
    {
        float dummy = 0.0f;
        const TransOutlineMvRepairStats s0 = repair_trans_outline_mv_cpu(
            nullptr, &dummy, &dummy, &dummy, &dummy, 1u, 1u, &dummy, &dummy);
        CHECK(s0.candidate_pixels == 0u && s0.repaired_pixels == 0u && s0.skipped_pixels == 0u);
        const TransOutlineMvRepairStats s1 = repair_trans_outline_mv_cpu(
            &dummy, &dummy, &dummy, &dummy, &dummy, 0u, 4u, &dummy, &dummy);
        CHECK(s1.candidate_pixels == 0u && s1.repaired_pixels == 0u && s1.skipped_pixels == 0u);
    }

    // 2. 快退路径：fg_p==1、d_p==fz_p、d_p<fz_p 均保持原 MV。
    {
        CpuScene sc(7u, 7u, 0.01f, -10.0f, 1.0f);
        sc.set_px(3u, 3u, 0.02f, 0.01f, -10.0f, 1.0f, 1.0f); // fg_p
        sc.set_px(2u, 3u, 0.02f, 0.02f, -20.0f, 2.0f, 0.0f); // equal
        sc.set_px(4u, 3u, 0.005f, 0.01f, -30.0f, 3.0f, 0.0f); // d_p < fz_p
        sc.set_px(3u, 2u, 0.021f, 0.01f, -90.0f, 9.0f, 1.0f); // valid cloth donor
        std::vector<float> ox(sc.live_d.size()), oy(sc.live_d.size());
        const TransOutlineMvRepairStats st = repair_trans_outline_mv_cpu(
            sc.live_d.data(), sc.mv_x.data(), sc.mv_y.data(), sc.raw_b.data(),
            sc.frozen_raw_d.data(), sc.w, sc.h, ox.data(), oy.data());
        CHECK(st.candidate_pixels == 0u && st.repaired_pixels == 0u);
        CHECK(ox[sc.idx(3u, 3u)] == quant_f16(-10.0f));
        CHECK(ox[sc.idx(2u, 3u)] == quant_f16(-20.0f));
        CHECK(ox[sc.idx(4u, 3u)] == quant_f16(-30.0f));
    }

    // 3. r=1 命中、r=2 命中、dx=3 忽略；非对称 Y-flip。
    {
        CpuScene sc(11u, 9u, 0.01f, -5.0f, 0.0f);
        // p1=(1,1) r=1 donor=(2,1)
        sc.set_px(1u, 1u, 0.020f, 0.010f, -5.0f, 0.0f, 0.0f);
        sc.set_px(2u, 1u, 0.0205f, 0.010f, -40.0f, 2.0f, 1.0f);
        // p2=(1,6) r=2 donor=(3,6)
        sc.set_px(1u, 6u, 0.020f, 0.010f, -5.0f, 0.0f, 0.0f);
        sc.set_px(3u, 6u, 0.0205f, 0.010f, -50.0f, 3.0f, 1.0f);
        // p3=(6,6) 距 (3,6) 与 (9,6) 均为 |dx|=3 -> 均在 r=2 之外
        sc.set_px(6u, 6u, 0.020f, 0.010f, -5.0f, 0.0f, 0.0f);
        sc.set_px(9u, 6u, 0.0205f, 0.010f, -60.0f, 4.0f, 1.0f);
        std::vector<float> ox(sc.live_d.size()), oy(sc.live_d.size());
        const TransOutlineMvRepairStats st = repair_trans_outline_mv_cpu(
            sc.live_d.data(), sc.mv_x.data(), sc.mv_y.data(), sc.raw_b.data(),
            sc.frozen_raw_d.data(), sc.w, sc.h, ox.data(), oy.data());
        CHECK(st.repaired_pixels == 2u);
        CHECK(ox[sc.idx(1u, 1u)] == quant_f16(-40.0f) && oy[sc.idx(1u, 1u)] == quant_f16(2.0f));
        CHECK(ox[sc.idx(1u, 6u)] == quant_f16(-50.0f) && oy[sc.idx(1u, 6u)] == quant_f16(3.0f));
        CHECK(ox[sc.idx(6u, 6u)] == quant_f16(-5.0f) && oy[sc.idx(6u, 6u)] == 0.0f);
    }

    // 4. 决胜序：min dist2 -> max d_q -> min qy -> min qx。
    {
        CpuScene sc(7u, 7u, 0.01f, 0.0f, 0.0f);
        sc.set_px(3u, 3u, 0.020f, 0.010f, 0.0f, 0.0f, 0.0f);
        // dist2=2 但 d_q 更高；dist2=1 应胜出。
        sc.set_px(4u, 4u, 0.024f, 0.010f, 11.0f, 0.0f, 1.0f);
        // 两个 dist2=1：d_q=0.021 vs 0.022，0.022 胜出。
        sc.set_px(3u, 2u, 0.021f, 0.010f, 22.0f, 0.0f, 1.0f);
        sc.set_px(2u, 3u, 0.022f, 0.010f, 33.0f, 0.0f, 1.0f);
        // 等距等深：(3,2) 与 (2,3) 的另一组在 (3,5) 验证 min qy / min qx。
        sc.set_px(3u, 5u, 0.020f, 0.010f, 0.0f, 0.0f, 0.0f);
        sc.set_px(4u, 5u, 0.021f, 0.010f, 44.0f, 0.0f, 1.0f);
        sc.set_px(2u, 5u, 0.021f, 0.010f, 55.0f, 0.0f, 1.0f);
        std::vector<float> ox(sc.live_d.size()), oy(sc.live_d.size());
        (void)repair_trans_outline_mv_cpu(
            sc.live_d.data(), sc.mv_x.data(), sc.mv_y.data(), sc.raw_b.data(),
            sc.frozen_raw_d.data(), sc.w, sc.h, ox.data(), oy.data());
        CHECK(ox[sc.idx(3u, 3u)] == quant_f16(33.0f));
        CHECK(ox[sc.idx(3u, 5u)] == quant_f16(55.0f)); // 同 qy=5，min qx=2 胜出

        // 等距等深、不同 qy 且较小 qy 对应较大 qx：
        // p=(2,4)，q1=(3,4) 与 q2=(2,5) 均为 dist2=1、d_q=0.021，应由 min qy=4 的 q1 胜出。
        CpuScene sc_qy(7u, 7u, 0.01f, 0.0f, 0.0f);
        sc_qy.set_px(2u, 4u, 0.020f, 0.010f, 0.0f, 0.0f, 0.0f);
        sc_qy.set_px(3u, 4u, 0.021f, 0.010f, 66.0f, 0.0f, 1.0f);
        sc_qy.set_px(2u, 5u, 0.021f, 0.010f, 77.0f, 0.0f, 1.0f);
        std::vector<float> oqy_x(sc_qy.live_d.size()), oqy_y(sc_qy.live_d.size());
        (void)repair_trans_outline_mv_cpu(
            sc_qy.live_d.data(), sc_qy.mv_x.data(), sc_qy.mv_y.data(), sc_qy.raw_b.data(),
            sc_qy.frozen_raw_d.data(), sc_qy.w, sc_qy.h, oqy_x.data(), oqy_y.data());
        CHECK(oqy_x[sc_qy.idx(2u, 4u)] == quant_f16(66.0f));
    }

    // 5. 拒绝 q_lz == q_fz 不透明前景，[-0.05, 0.25] 相对差界限。
    {
        CpuScene sc(9u, 5u, 0.01f, -1.0f, 0.0f);
        // 不透明 q_lz == q_fz
        sc.set_px(1u, 2u, 0.020f, 0.010f, -1.0f, 0.0f, 0.0f);
        sc.set_px(2u, 2u, 0.021f, 0.021f, -99.0f, 0.0f, 1.0f);
        // rel = (0.019 - 0.020)/0.019 = -0.0526 < -0.05 -> 拒绝
        sc.set_px(4u, 2u, 0.020f, 0.010f, -1.0f, 0.0f, 0.0f);
        sc.set_px(5u, 2u, 0.019f, 0.010f, -88.0f, 0.0f, 1.0f);
        // rel = (0.027 - 0.020)/0.027 = 0.2593 > 0.25 -> 拒绝
        sc.set_px(7u, 2u, 0.020f, 0.010f, -1.0f, 0.0f, 0.0f);
        sc.set_px(8u, 2u, 0.027f, 0.010f, -77.0f, 0.0f, 1.0f);
        std::vector<float> ox(sc.live_d.size()), oy(sc.live_d.size());
        const TransOutlineMvRepairStats st = repair_trans_outline_mv_cpu(
            sc.live_d.data(), sc.mv_x.data(), sc.mv_y.data(), sc.raw_b.data(),
            sc.frozen_raw_d.data(), sc.w, sc.h, ox.data(), oy.data());
        CHECK(st.candidate_pixels == 3u && st.repaired_pixels == 0u);
        CHECK(ox[sc.idx(1u, 2u)] == quant_f16(-1.0f));
        CHECK(ox[sc.idx(4u, 2u)] == quant_f16(-1.0f));
        CHECK(ox[sc.idx(7u, 2u)] == quant_f16(-1.0f));

        // 边界内：rel = -0.04 及 rel = +0.24 均应接受。
        CpuScene sc_ok(7u, 5u, 0.01f, -1.0f, 0.0f);
        sc_ok.set_px(1u, 2u, 0.020f, 0.010f, -1.0f, 0.0f, 0.0f);
        sc_ok.set_px(2u, 2u, 0.020f / 1.04f, 0.010f, -31.0f, 0.0f, 1.0f); // rel = -0.04
        sc_ok.set_px(4u, 2u, 0.020f, 0.010f, -1.0f, 0.0f, 0.0f);
        sc_ok.set_px(5u, 2u, 0.020f / 0.76f, 0.010f, -41.0f, 0.0f, 1.0f); // rel = +0.24
        std::vector<float> ox2(sc_ok.live_d.size()), oy2(sc_ok.live_d.size());
        const TransOutlineMvRepairStats st2 = repair_trans_outline_mv_cpu(
            sc_ok.live_d.data(), sc_ok.mv_x.data(), sc_ok.mv_y.data(), sc_ok.raw_b.data(),
            sc_ok.frozen_raw_d.data(), sc_ok.w, sc_ok.h, ox2.data(), oy2.data());
        CHECK(st2.repaired_pixels == 2u);
        CHECK(ox2[sc_ok.idx(1u, 2u)] == quant_f16(-31.0f));
        CHECK(ox2[sc_ok.idx(4u, 2u)] == quant_f16(-41.0f));
    }

    // 6. 零 / 负 / NaN / +Inf / -Inf 深度守卫（p 与 q 两侧均拒绝；fz==0 && d>0 合法）。
    {
        const float qnan = std::numeric_limits<float>::quiet_NaN();
        const float pinf = std::numeric_limits<float>::infinity();
        const float ninf = -std::numeric_limits<float>::infinity();
        const float bad_vals[5] = { 0.0f, -0.01f, qnan, pinf, ninf };
        for (float bad : bad_vals)
        {
            CpuScene sc(5u, 3u, 0.0f, -2.0f, 0.0f);
            // p 侧坏 d_p
            sc.set_px(1u, 1u, bad, 0.0f, -2.0f, 0.0f, 0.0f);
            sc.set_px(2u, 1u, 0.02f, 0.0f, -55.0f, 0.0f, 1.0f);
            // p 侧坏 fz_p（跳过 0.0f，因 fz>=0 合法）
            sc.set_px(3u, 1u, 0.02f, bad, -2.0f, 0.0f, 0.0f);
            std::vector<float> ox(sc.live_d.size()), oy(sc.live_d.size());
            (void)repair_trans_outline_mv_cpu(
                sc.live_d.data(), sc.mv_x.data(), sc.mv_y.data(), sc.raw_b.data(),
                sc.frozen_raw_d.data(), sc.w, sc.h, ox.data(), oy.data());
            CHECK(ox[sc.idx(1u, 1u)] == quant_f16(-2.0f));
            if (bad == 0.0f)
                CHECK(ox[sc.idx(3u, 1u)] == quant_f16(-55.0f));
            else
                CHECK(ox[sc.idx(3u, 1u)] == quant_f16(-2.0f));

            // q 侧坏 d_q / fz_q
            CpuScene scq(5u, 3u, 0.01f, -2.0f, 0.0f);
            scq.set_px(1u, 1u, 0.02f, 0.01f, -2.0f, 0.0f, 0.0f);
            scq.set_px(0u, 1u, bad, 0.0f, -77.0f, 0.0f, 1.0f);
            scq.set_px(2u, 1u, 0.02f, bad, -88.0f, 0.0f, 1.0f);
            std::vector<float> oxq(scq.live_d.size()), oyq(scq.live_d.size());
            (void)repair_trans_outline_mv_cpu(
                scq.live_d.data(), scq.mv_x.data(), scq.mv_y.data(), scq.raw_b.data(),
                scq.frozen_raw_d.data(), scq.w, scq.h, oxq.data(), oyq.data());
            if (bad == 0.0f)
                CHECK(oxq[scq.idx(1u, 1u)] == quant_f16(-88.0f));
            else
                CHECK(oxq[scq.idx(1u, 1u)] == quant_f16(-2.0f));
        }
    }
}

void test_composition_with_vel3c()
{
    // 2027-01-02（CO-VEL3C-V4-FG-CODEPTH）：拆分高速（dv=110 >= 20）与低速（dv=11 < 20）两段：
    //   x=0..4 背景 d=0.010
    //   x=5    m_outl（fg=0, live_z=0.020, frozen_z=0.010, 原始携带背景 mv）
    //   x=6..9 布料（fg=1, live_z=0.0202, frozen_z=0.010, mv=(-40, 0)）
    // 1) 高速段（bg=-150, cloth=-40, dv=110 >= 20）：V4 同层高速前景挽救无需 repair 即可
    //    直接挽救 m_outl 像素 x=5 与外背景 x=4（均等于 -40）。
    {
        CpuScene sc(12u, 7u, 0.010f, -150.0f, 0.0f);
        for (std::uint32_t y = 1u; y <= 5u; ++y)
        {
            sc.set_px(5u, y, 0.0200f, 0.010f, -150.0f, 0.0f, 0.0f);
            for (std::uint32_t x = 6u; x <= 9u; ++x)
                sc.set_px(x, y, 0.0202f, 0.010f, -40.0f, 0.0f, 1.0f);
        }

        const std::size_t n = sc.live_d.size();
        std::vector<float> base_d(n), base_mx(n), base_my(n);
        (void)dilate_mv_vel_3c_cpu(sc.live_d.data(), sc.mv_x.data(), sc.mv_y.data(), sc.raw_b.data(),
                                   sc.w, sc.h, 6u, base_d.data(), base_mx.data(), base_my.data(),
                                   0.02f, 0.5f, 1u, 1u, 0.15f, 1.0f, 1.0f, sc.w, sc.h, 2.0f, 0.5f);

        CHECK(base_mx[sc.idx(5u, 3u)] == quant_f16(-40.0f));
        CHECK(base_mx[sc.idx(4u, 3u)] == quant_f16(-40.0f));
    }

    // 2) 低速段（bg=-51, cloth=-40, dv=11 < 20）：未达 codepth 20px 门限，
    //    仅 m_outl 像素 x=5 未被挽救（base_mx[5,3] == -51），而 x=4 对 q2=(6,y) 已满足
    //    jump_ok 且 width=6（base_mx[4,3] == -40）；经 repair 后 x=5 修复且 comp x=3..5 均为 -40。
    {
        CpuScene sc(12u, 7u, 0.010f, -51.0f, 0.0f);
        for (std::uint32_t y = 1u; y <= 5u; ++y)
        {
            sc.set_px(5u, y, 0.0200f, 0.010f, -51.0f, 0.0f, 0.0f);
            for (std::uint32_t x = 6u; x <= 9u; ++x)
                sc.set_px(x, y, 0.0202f, 0.010f, -40.0f, 0.0f, 1.0f);
        }

        const std::size_t n = sc.live_d.size();
        std::vector<float> base_d(n), base_mx(n), base_my(n);
        (void)dilate_mv_vel_3c_cpu(sc.live_d.data(), sc.mv_x.data(), sc.mv_y.data(), sc.raw_b.data(),
                                   sc.w, sc.h, 6u, base_d.data(), base_mx.data(), base_my.data(),
                                   0.02f, 0.5f, 1u, 1u, 0.15f, 1.0f, 1.0f, sc.w, sc.h, 2.0f, 0.5f);

        std::vector<float> rep_mx(n), rep_my(n);
        const TransOutlineMvRepairStats rst = repair_trans_outline_mv_cpu(
            sc.live_d.data(), sc.mv_x.data(), sc.mv_y.data(), sc.raw_b.data(),
            sc.frozen_raw_d.data(), sc.w, sc.h, rep_mx.data(), rep_my.data());
        std::vector<float> comp_d(n), comp_mx(n), comp_my(n);
        (void)dilate_mv_vel_3c_cpu(sc.live_d.data(), rep_mx.data(), rep_my.data(), sc.raw_b.data(),
                                   sc.w, sc.h, 6u, comp_d.data(), comp_mx.data(), comp_my.data(),
                                   0.02f, 0.5f, 1u, 1u, 0.15f, 1.0f, 1.0f, sc.w, sc.h, 2.0f, 0.5f);

        CHECK(rst.repaired_pixels == 5u);
        CHECK(base_mx[sc.idx(5u, 3u)] == quant_f16(-51.0f));
        CHECK(base_mx[sc.idx(4u, 3u)] == quant_f16(-40.0f));
        CHECK(rep_mx[sc.idx(5u, 3u)] == quant_f16(-40.0f));
        CHECK(comp_mx[sc.idx(5u, 3u)] == quant_f16(-40.0f));
        CHECK(comp_mx[sc.idx(4u, 3u)] == quant_f16(-40.0f));
        CHECK(comp_mx[sc.idx(3u, 3u)] == quant_f16(-40.0f));
    }
}

bool create_d3d11_device(ComPtr<ID3D11Device> &dev, ComPtr<ID3D11DeviceContext> &ctx,
                         const char *&driver_kind, D3D_FEATURE_LEVEL &out_fl)
{
    const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    UINT flags = D3D11_CREATE_DEVICE_SINGLETHREADED;
    if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                    fls, 2u, D3D11_SDK_VERSION,
                                    dev.GetAddressOf(), &out_fl, ctx.GetAddressOf())))
    {
        driver_kind = "hardware";
        return true;
    }
    if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags,
                                    fls, 2u, D3D11_SDK_VERSION,
                                    dev.GetAddressOf(), &out_fl, ctx.GetAddressOf())))
    {
        driver_kind = "warp";
        return true;
    }
    return false;
}

bool compile_shader(ID3D11Device *dev, const char *src, std::size_t len,
                    const char *entry, const char *profile, ComPtr<ID3DBlob> &out_blob)
{
    ComPtr<ID3DBlob> err;
    const HRESULT hr = D3DCompile(src, len, "NgxTransOutlineMvTest", nullptr, nullptr,
                                  entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0u,
                                  out_blob.GetAddressOf(), err.GetAddressOf());
    if (FAILED(hr) || !out_blob)
    {
        if (err)
            std::printf("SHADER ERR (%s): %s\n", profile,
                        static_cast<const char *>(err->GetBufferPointer()));
        return false;
    }
    (void)dev;
    return true;
}

// 初始化 R32G8X24_TYPELESS / R24G8_TYPELESS DSV|SRV 纹理。
// 优先尝试 CPU_ACCESS_WRITE STAGING + CopyResource；若驱动/格式拒绝，
// 对均匀值场景用 ClearDepthStencilView(D3D11_CLEAR_DEPTH) 回退；
// 对 R32G8X24_TYPELESS 非均匀深度场景用最小 VS/PS SV_Depth 绘制逐像素写入。
bool create_frozen_depth_dsv_srv(ID3D11Device *dev, ID3D11DeviceContext *ctx,
                                 DXGI_FORMAT tex_fmt, std::uint32_t w, std::uint32_t h,
                                 const std::vector<float> &raw_depths_bottom_up,
                                 bool uniform_clear_only,
                                 ComPtr<ID3D11Texture2D> &out_tex,
                                 ComPtr<ID3D11ShaderResourceView> &out_srv,
                                 std::string &out_init_path)
{
    bool mapped = false;
    const DXGI_FORMAT srv_fmt = ngx_depth_srv::depth_srv_format(tex_fmt, &mapped);
    if (!mapped)
        return false;

    D3D11_TEXTURE2D_DESC td {};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1u;
    td.ArraySize = 1u;
    td.Format = tex_fmt;
    td.SampleDesc.Count = 1u;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, out_tex.GetAddressOf())) || !out_tex)
        return false;

    const DXGI_FORMAT dsv_fmt =
        (tex_fmt == DXGI_FORMAT_R32G8X24_TYPELESS)
            ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT
            : DXGI_FORMAT_D24_UNORM_S8_UINT;

    // 路径 1：尝试 STAGING + CPU_ACCESS_WRITE + CopyResource。
    bool initialized = false;
    {
        D3D11_TEXTURE2D_DESC sd = td;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0u;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ComPtr<ID3D11Texture2D> staging;
        if (SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, staging.GetAddressOf())) && staging)
        {
            D3D11_MAPPED_SUBRESOURCE msr {};
            if (SUCCEEDED(ctx->Map(staging.Get(), 0u, D3D11_MAP_WRITE, 0u, &msr)))
            {
                if (tex_fmt == DXGI_FORMAT_R32G8X24_TYPELESS)
                {
                    for (std::uint32_t y = 0u; y < h; ++y)
                    {
                        std::uint8_t *row =
                            static_cast<std::uint8_t *>(msr.pData) + y * msr.RowPitch;
                        for (std::uint32_t x = 0u; x < w; ++x)
                        {
                            const float d = raw_depths_bottom_up[static_cast<std::size_t>(y) * w + x];
                            std::uint32_t zero = 0u;
                            std::memcpy(row + x * 8u, &d, 4u);
                            std::memcpy(row + x * 8u + 4u, &zero, 4u);
                        }
                    }
                    ctx->Unmap(staging.Get(), 0u);
                    ctx->CopyResource(out_tex.Get(), staging.Get());
                    initialized = true;
                    out_init_path = "staging+CopyResource";
                }
                else if (tex_fmt == DXGI_FORMAT_R24G8_TYPELESS)
                {
                    for (std::uint32_t y = 0u; y < h; ++y)
                    {
                        std::uint32_t *row = reinterpret_cast<std::uint32_t *>(
                            static_cast<std::uint8_t *>(msr.pData) + y * msr.RowPitch);
                        for (std::uint32_t x = 0u; x < w; ++x)
                        {
                            const float d = raw_depths_bottom_up[static_cast<std::size_t>(y) * w + x];
                            const float clamped = std::clamp(d, 0.0f, 1.0f);
                            const std::uint32_t u24 =
                                static_cast<std::uint32_t>(std::lround(static_cast<double>(clamped) * 16777215.0)) &
                                0x00FFFFFFu;
                            row[x] = u24;
                        }
                    }
                    ctx->Unmap(staging.Get(), 0u);
                    ctx->CopyResource(out_tex.Get(), staging.Get());
                    initialized = true;
                    out_init_path = "staging+CopyResource";
                }
                else
                {
                    ctx->Unmap(staging.Get(), 0u);
                }
            }
        }
    }

    // 路径 2：ClearDepthStencilView 回退（均匀深度或 R24G8 相等用例）。
    if (!initialized && uniform_clear_only)
    {
        D3D11_DEPTH_STENCIL_VIEW_DESC dsvd {};
        dsvd.Format = dsv_fmt;
        dsvd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11DepthStencilView> dsv;
        if (FAILED(dev->CreateDepthStencilView(out_tex.Get(), &dsvd, dsv.GetAddressOf())) || !dsv)
            return false;
        ctx->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL,
                                   raw_depths_bottom_up[0], 0u);
        initialized = true;
        out_init_path = "ClearDepthStencilView";
    }

    // 路径 3：若 STAGING 被拒绝且需逐像素不同深度，用 VS/PS SV_Depth 写入 DSV。
    if (!initialized)
    {
        static constexpr char kFillDepthVs[] = R"(
            float4 main(uint vid : SV_VertexID) : SV_Position
            {
                float2 p = float2((vid == 2) ? 3.0 : -1.0, (vid == 1) ? 3.0 : -1.0);
                return float4(p, 0.0, 1.0);
            }
        )";
        static constexpr char kFillDepthPs[] = R"(
            Texture2D<float> src_d : register(t0);
            float main(float4 pos : SV_Position) : SV_Depth
            {
                return src_d.Load(int3(int(pos.x), int(pos.y), 0));
            }
        )";
        ComPtr<ID3DBlob> vsb, psb;
        if (!compile_shader(dev, kFillDepthVs, sizeof(kFillDepthVs) - 1, "main", "vs_5_0", vsb) ||
            !compile_shader(dev, kFillDepthPs, sizeof(kFillDepthPs) - 1, "main", "ps_5_0", psb))
            return false;
        ComPtr<ID3D11VertexShader> vs;
        ComPtr<ID3D11PixelShader> ps;
        if (FAILED(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, vs.GetAddressOf())) ||
            FAILED(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, ps.GetAddressOf())))
            return false;
        D3D11_TEXTURE2D_DESC sd {};
        sd.Width = w;
        sd.Height = h;
        sd.MipLevels = 1u;
        sd.ArraySize = 1u;
        sd.Format = DXGI_FORMAT_R32_FLOAT;
        sd.SampleDesc.Count = 1u;
        sd.Usage = D3D11_USAGE_DEFAULT;
        sd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init_s { raw_depths_bottom_up.data(), w * sizeof(float), 0u };
        ComPtr<ID3D11Texture2D> src_tex;
        ComPtr<ID3D11ShaderResourceView> src_srv;
        if (FAILED(dev->CreateTexture2D(&sd, &init_s, src_tex.GetAddressOf())) ||
            FAILED(dev->CreateShaderResourceView(src_tex.Get(), nullptr, src_srv.GetAddressOf())))
            return false;
        D3D11_DEPTH_STENCIL_VIEW_DESC dsvd {};
        dsvd.Format = dsv_fmt;
        dsvd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11DepthStencilView> dsv;
        if (FAILED(dev->CreateDepthStencilView(out_tex.Get(), &dsvd, dsv.GetAddressOf())))
            return false;
        D3D11_DEPTH_STENCIL_DESC dsd {};
        dsd.DepthEnable = TRUE;
        dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        dsd.DepthFunc = D3D11_COMPARISON_ALWAYS;
        ComPtr<ID3D11DepthStencilState> dss;
        if (FAILED(dev->CreateDepthStencilState(&dsd, dss.GetAddressOf())))
            return false;
        D3D11_RASTERIZER_DESC rd {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        ComPtr<ID3D11RasterizerState> rs;
        if (FAILED(dev->CreateRasterizerState(&rd, rs.GetAddressOf())))
            return false;
        D3D11_VIEWPORT vp { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f };
        ctx->ClearState();
        ctx->RSSetViewports(1u, &vp);
        ctx->RSSetState(rs.Get());
        ctx->OMSetDepthStencilState(dss.Get(), 0u);
        ctx->OMSetRenderTargets(0u, nullptr, dsv.Get());
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs.Get(), nullptr, 0u);
        ctx->PSSetShader(ps.Get(), nullptr, 0u);
        ID3D11ShaderResourceView *s0 = src_srv.Get();
        ctx->PSSetShaderResources(0u, 1u, &s0);
        ctx->Draw(3u, 0u);
        ctx->ClearState();
        initialized = true;
        out_init_path = "SV_Depth_draw_fallback";
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd {};
    srvd.Format = srv_fmt;
    srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd.Texture2D.MipLevels = 1u;
    return SUCCEEDED(dev->CreateShaderResourceView(out_tex.Get(), &srvd, out_srv.GetAddressOf())) &&
           static_cast<bool>(out_srv);
}

bool run_gpu_parity_case(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11ComputeShader *cs,
                         const char *label, const CpuScene &sc,
                         DXGI_FORMAT raw_fmt, DXGI_FORMAT frozen_fmt,
                         bool uniform_frozen_clear,
                         TransOutlineMvRepairStats *out_cpu_stats = nullptr)
{
    if (out_cpu_stats != nullptr)
        *out_cpu_stats = {};
    const std::size_t n = static_cast<std::size_t>(sc.w) * sc.h;

    // t0: in_live_depth (R32_FLOAT, top-down)
    D3D11_TEXTURE2D_DESC td {};
    td.Width = sc.w;
    td.Height = sc.h;
    td.MipLevels = 1u;
    td.ArraySize = 1u;
    td.SampleDesc.Count = 1u;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.Format = DXGI_FORMAT_R32_FLOAT;
    D3D11_SUBRESOURCE_DATA init_d { sc.live_d.data(), sc.w * sizeof(float), 0u };
    ComPtr<ID3D11Texture2D> live_tex;
    ComPtr<ID3D11ShaderResourceView> live_srv;
    HRESULT hr = dev->CreateTexture2D(&td, &init_d, live_tex.GetAddressOf());
    CHECK(SUCCEEDED(hr));
    if (FAILED(hr) || !live_tex)
        return false;
    hr = dev->CreateShaderResourceView(live_tex.Get(), nullptr, live_srv.GetAddressOf());
    CHECK(SUCCEEDED(hr));
    if (FAILED(hr) || !live_srv)
        return false;

    // t1: in_mv (R16G16_FLOAT, top-down)
    std::vector<std::uint16_t> mv_half(n * 2u, 0u);
    for (std::size_t i = 0; i < n; ++i)
    {
        mv_half[i * 2u + 0u] = f32_to_f16(sc.mv_x[i]);
        mv_half[i * 2u + 1u] = f32_to_f16(sc.mv_y[i]);
    }
    td.Format = DXGI_FORMAT_R16G16_FLOAT;
    D3D11_SUBRESOURCE_DATA init_m { mv_half.data(), sc.w * 4u, 0u };
    ComPtr<ID3D11Texture2D> mv_tex;
    ComPtr<ID3D11ShaderResourceView> mv_srv;
    hr = dev->CreateTexture2D(&td, &init_m, mv_tex.GetAddressOf());
    CHECK(SUCCEEDED(hr));
    if (FAILED(hr) || !mv_tex)
        return false;
    hr = dev->CreateShaderResourceView(mv_tex.Get(), nullptr, mv_srv.GetAddressOf());
    CHECK(SUCCEEDED(hr));
    if (FAILED(hr) || !mv_srv)
        return false;

    // t2: in_motion_raw (R10G10B10A2_TYPELESS(23) 或 R16G16B16A16_UNORM(11), bottom-up)
    const DXGI_FORMAT raw_srv_fmt =
        static_cast<DXGI_FORMAT>(dilate_raw_motion_srv_format(static_cast<std::uint32_t>(raw_fmt)));
    CHECK(raw_srv_fmt != DXGI_FORMAT_UNKNOWN);
    if (raw_srv_fmt == DXGI_FORMAT_UNKNOWN)
        return false;
    ComPtr<ID3D11Texture2D> raw_tex;
    td.Format = raw_fmt;
    if (raw_fmt == DXGI_FORMAT_R16G16B16A16_UNORM)
    {
        std::vector<std::uint64_t> raw16(n, 0u);
        for (std::size_t i = 0; i < n; ++i)
            raw16[i] = pack_r16g16b16a16_b(sc.raw_b[i] > 0.5f ? 65535u : 0u);
        D3D11_SUBRESOURCE_DATA init_r { raw16.data(), sc.w * 8u, 0u };
        hr = dev->CreateTexture2D(&td, &init_r, raw_tex.GetAddressOf());
        CHECK(SUCCEEDED(hr));
        if (FAILED(hr) || !raw_tex)
            return false;
    }
    else
    {
        std::vector<std::uint32_t> raw10(n, 0u);
        for (std::size_t i = 0; i < n; ++i)
            raw10[i] = pack_r10g10b10a2_b(sc.raw_b[i] > 0.5f ? 1023u : 0u);
        D3D11_SUBRESOURCE_DATA init_r { raw10.data(), sc.w * 4u, 0u };
        D3D11_TEXTURE2D_DESC twin = td;
        twin.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        ComPtr<ID3D11Texture2D> twin_tex;
        hr = dev->CreateTexture2D(&twin, &init_r, twin_tex.GetAddressOf());
        CHECK(SUCCEEDED(hr));
        if (FAILED(hr) || !twin_tex)
            return false;
        hr = dev->CreateTexture2D(&td, nullptr, raw_tex.GetAddressOf());
        CHECK(SUCCEEDED(hr));
        if (FAILED(hr) || !raw_tex)
            return false;
        ctx->CopyResource(raw_tex.Get(), twin_tex.Get());
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC rsrv_d {};
    rsrv_d.Format = raw_srv_fmt;
    rsrv_d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    rsrv_d.Texture2D.MipLevels = 1u;
    ComPtr<ID3D11ShaderResourceView> raw_srv;
    hr = dev->CreateShaderResourceView(raw_tex.Get(), &rsrv_d, raw_srv.GetAddressOf());
    CHECK(SUCCEEDED(hr));
    if (FAILED(hr) || !raw_srv)
        return false;

    // t3: in_frozen_depth (DSV|SRV TYPELESS, bottom-up)
    ComPtr<ID3D11Texture2D> frozen_tex;
    ComPtr<ID3D11ShaderResourceView> frozen_srv;
    std::string frozen_init_path;
    const bool f_ok = create_frozen_depth_dsv_srv(
        dev, ctx, frozen_fmt, sc.w, sc.h, sc.frozen_raw_d, uniform_frozen_clear,
        frozen_tex, frozen_srv, frozen_init_path);
    std::printf("  [GPU case %s] frozen_fmt=%u raw_fmt=%u init_path=%s\n",
                label, static_cast<unsigned>(frozen_fmt),
                static_cast<unsigned>(raw_fmt),
                f_ok ? frozen_init_path.c_str() : "FAILED");
    CHECK(f_ok);
    if (!f_ok)
        return false;

    // u0: out_mv (R16G16_FLOAT)
    td.Format = DXGI_FORMAT_R16G16_FLOAT;
    td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    ComPtr<ID3D11Texture2D> out_tex;
    ComPtr<ID3D11UnorderedAccessView> out_uav;
    hr = dev->CreateTexture2D(&td, nullptr, out_tex.GetAddressOf());
    CHECK(SUCCEEDED(hr));
    if (FAILED(hr) || !out_tex)
        return false;
    hr = dev->CreateUnorderedAccessView(out_tex.Get(), nullptr, out_uav.GetAddressOf());
    CHECK(SUCCEEDED(hr));
    if (FAILED(hr) || !out_uav)
        return false;

    ID3D11ShaderResourceView *srvs[4] = {
        live_srv.Get(), mv_srv.Get(), raw_srv.Get(), frozen_srv.Get()
    };
    ID3D11UnorderedAccessView *uav0 = out_uav.Get();
    UINT keep = static_cast<UINT>(-1);
    ctx->CSSetShader(cs, nullptr, 0u);
    ctx->CSSetShaderResources(0u, 4u, srvs);
    ctx->CSSetUnorderedAccessViews(0u, 1u, &uav0, &keep);
    ctx->Dispatch((sc.w + 7u) / 8u, (sc.h + 7u) / 8u, 1u);

    ID3D11UnorderedAccessView *null_uav = nullptr;
    ctx->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
    ID3D11ShaderResourceView *null_srvs[4] = { nullptr, nullptr, nullptr, nullptr };
    ctx->CSSetShaderResources(0u, 4u, null_srvs);

    // Readback
    D3D11_TEXTURE2D_DESC stgd = td;
    stgd.Usage = D3D11_USAGE_STAGING;
    stgd.BindFlags = 0u;
    stgd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> stg;
    hr = dev->CreateTexture2D(&stgd, nullptr, stg.GetAddressOf());
    CHECK(SUCCEEDED(hr));
    if (FAILED(hr) || !stg)
        return false;
    ctx->CopyResource(stg.Get(), out_tex.Get());
    D3D11_MAPPED_SUBRESOURCE msr {};
    const HRESULT map_hr = ctx->Map(stg.Get(), 0u, D3D11_MAP_READ, 0u, &msr);
    CHECK(SUCCEEDED(map_hr));
    if (FAILED(map_hr))
        return false;
    CHECK(msr.pData != nullptr);
    if (msr.pData == nullptr)
    {
        ctx->Unmap(stg.Get(), 0u);
        return false;
    }

    std::vector<float> ref_x(n), ref_y(n);
    const TransOutlineMvRepairStats cpu_stats = repair_trans_outline_mv_cpu(
        sc.live_d.data(), sc.mv_x.data(), sc.mv_y.data(), sc.raw_b.data(),
        sc.frozen_raw_d.data(), sc.w, sc.h, ref_x.data(), ref_y.data());
    if (out_cpu_stats != nullptr)
        *out_cpu_stats = cpu_stats;

    std::uint32_t mismatches = 0u;
    for (std::uint32_t y = 0u; y < sc.h; ++y)
    {
        const std::uint16_t *row = reinterpret_cast<const std::uint16_t *>(
            static_cast<const std::uint8_t *>(msr.pData) + y * msr.RowPitch);
        for (std::uint32_t x = 0u; x < sc.w; ++x)
        {
            const std::size_t idx = static_cast<std::size_t>(y) * sc.w + x;
            const float gpu_x = f16_to_f32(row[x * 2u + 0u]);
            const float gpu_y = f16_to_f32(row[x * 2u + 1u]);
            if (!f32_bits_equal_or_nan(gpu_x, ref_x[idx]) ||
                !f32_bits_equal_or_nan(gpu_y, ref_y[idx]))
            {
                if (mismatches < 8u)
                {
                    std::printf("  MISMATCH %s (%u,%u): gpu=(%.6f,%.6f) cpu=(%.6f,%.6f)\n",
                                label, x, y, gpu_x, gpu_y, ref_x[idx], ref_y[idx]);
                }
                ++mismatches;
            }
        }
    }
    ctx->Unmap(stg.Get(), 0u);
    CHECK(mismatches == 0u);
    return mismatches == 0u;
}

void test_gpu_parity()
{
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    const char *driver_kind = "none";
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    const bool dev_ok = create_d3d11_device(dev, ctx, driver_kind, fl);
    CHECK(dev_ok);
    if (!dev_ok)
        return;
    std::printf("D3D11 device: %s feature_level=%s\n", driver_kind, feature_level_name(fl));

    ComPtr<ID3DBlob> cs_blob;
    const bool comp_ok = compile_shader(dev.Get(), kRepairTransOutlineMvHlsl,
                                        sizeof(kRepairTransOutlineMvHlsl) - 1,
                                        "main", "cs_5_0", cs_blob);
    CHECK(comp_ok);
    if (!comp_ok)
        return;
    ComPtr<ID3D11ComputeShader> cs;
    CHECK(SUCCEEDED(dev->CreateComputeShader(cs_blob->GetBufferPointer(),
                                             cs_blob->GetBufferSize(),
                                             nullptr, cs.GetAddressOf())));

    // 场景 A：非对称 Y-flip + R10G10B10A2_TYPELESS(23) + R32G8X24_TYPELESS(DSV|SRV)。
    // 故意把修复像素放在上半部 y=2，并在下半部 y=10 放干扰项以捕获 Y-flip 错误。
    {
        CpuScene sc(16u, 13u, 0.010f, -150.0f, 1.0f);
        // 上半部（y=2）：有效描边 + 布料 donor（r=1）+ 另一处 r=2 donor。
        sc.set_px(4u, 2u, 0.0200f, 0.010f, -150.0f, 1.0f, 0.0f);
        sc.set_px(5u, 2u, 0.0204f, 0.010f, -42.0f, 3.0f, 1.0f);
        sc.set_px(10u, 2u, 0.0200f, 0.010f, -150.0f, 1.0f, 0.0f);
        sc.set_px(12u, 2u, 0.0210f, 0.010f, -64.0f, -2.0f, 1.0f);
        // 下半部镜像位置（y=10）：raw_b 故意设为 0（与 y=2 的 1 相反），捕获仅漏掉 t2 Y-flip 的缺陷；
        // 且放置不透明像素（q_lz == q_fz）与更远深度，绝不能误触发或泄漏。
        sc.set_px(4u, 10u, 0.0200f, 0.0200f, -150.0f, 1.0f, 0.0f);
        sc.set_px(5u, 10u, 0.0250f, 0.0250f, -999.0f, 9.0f, 0.0f);
        sc.set_px(10u, 10u, 0.0050f, 0.010f, -150.0f, 1.0f, 0.0f);
        sc.set_px(12u, 10u, 0.0210f, 0.010f, -888.0f, 8.0f, 0.0f);
        // 顶部 y=0/y=1 验证边界与零/负/+Inf/NaN 深度守卫（live_d 侧，避免 SV_Depth 回退钳制）。
        sc.set_px(0u, 0u, 0.0f, 0.010f, -7.0f, 0.0f, 0.0f);
        sc.set_px(1u, 0u, -0.01f, 0.010f, -7.0f, 0.0f, 0.0f);
        sc.set_px(15u, 0u, std::numeric_limits<float>::infinity(), 0.010f, -7.0f, 0.0f, 0.0f);
        sc.set_px(2u, 1u, std::numeric_limits<float>::quiet_NaN(), 0.010f, -7.0f, 0.0f, 0.0f);
        sc.set_px(3u, 1u, 0.0200f, 0.010f, -60.0f, 0.0f, 1.0f);
        TransOutlineMvRepairStats cpu_stats {};
        (void)run_gpu_parity_case(dev.Get(), ctx.Get(), cs.Get(),
                                  "asym_r10_typeless_r32s8", sc,
                                  DXGI_FORMAT_R10G10B10A2_TYPELESS,
                                  DXGI_FORMAT_R32G8X24_TYPELESS,
                                  false, &cpu_stats);
        CHECK(cpu_stats.repaired_pixels > 0u);
    }

    // 场景 B：非对称 Y-flip + R16G16B16A16_UNORM(11) + R32G8X24_TYPELESS(DSV|SRV)。
    {
        CpuScene sc(16u, 13u, 0.010f, -120.0f, -1.0f);
        sc.set_px(6u, 3u, 0.0200f, 0.010f, -120.0f, -1.0f, 0.0f);
        sc.set_px(7u, 3u, 0.0202f, 0.010f, -35.0f, 2.0f, 1.0f);
        sc.set_px(8u, 3u, 0.0202f, 0.0202f, -500.0f, 0.0f, 1.0f); // 不透明
        // 独立不透明 donor：(12,3) 的 r=2 邻域内仅有不透明 (13,3)（d_q == fz_q），直接保护 HLSL 的 d_q > fz_q。
        sc.set_px(12u, 3u, 0.0200f, 0.010f, -120.0f, -1.0f, 0.0f);
        sc.set_px(13u, 3u, 0.0202f, 0.0202f, -500.0f, 0.0f, 1.0f);
        // 镜像 y=9：raw_b(7,9) 故意设为 0（与 y=3 的 1 相反），捕获仅漏掉 t2 Y-flip 的缺陷。
        sc.set_px(6u, 9u, 0.0100f, 0.0100f, -120.0f, -1.0f, 0.0f);
        sc.set_px(7u, 9u, 0.0202f, 0.0100f, -700.0f, 0.0f, 0.0f);
        TransOutlineMvRepairStats cpu_stats {};
        (void)run_gpu_parity_case(dev.Get(), ctx.Get(), cs.Get(),
                                  "asym_r16_unorm_r32s8", sc,
                                  DXGI_FORMAT_R16G16B16A16_UNORM,
                                  DXGI_FORMAT_R32G8X24_TYPELESS,
                                  false, &cpu_stats);
        CHECK(cpu_stats.repaired_pixels > 0u);
    }

    // 场景 C：R24G8_TYPELESS (DSV|SRV) 零 epsilon 相等不误触发（1.0f 在 D24_UNORM 与 FP32 均精确可表）。
    {
        const float exact_d = 1.0f;
        CpuScene sc(12u, 9u, exact_d, -80.0f, 0.0f);
        // 邻接布料但 live_z == frozen_z == 1.0f，严格零 epsilon 相等绝不触发修复。
        sc.set_px(5u, 4u, exact_d, exact_d, -80.0f, 0.0f, 0.0f);
        sc.set_px(6u, 4u, exact_d, exact_d, -10.0f, 0.0f, 1.0f);
        // 确认 CPU 参考同样 0 修复。
        std::vector<float> rx(sc.live_d.size()), ry(sc.live_d.size());
        const TransOutlineMvRepairStats st = repair_trans_outline_mv_cpu(
            sc.live_d.data(), sc.mv_x.data(), sc.mv_y.data(), sc.raw_b.data(),
            sc.frozen_raw_d.data(), sc.w, sc.h, rx.data(), ry.data());
        CHECK(st.candidate_pixels == 0u && st.repaired_pixels == 0u);
        (void)run_gpu_parity_case(dev.Get(), ctx.Get(), cs.Get(),
                                  "r24g8_zero_eps_equal", sc,
                                  DXGI_FORMAT_R10G10B10A2_TYPELESS,
                                  DXGI_FORMAT_R24G8_TYPELESS,
                                  true);
    }
}

} // namespace

int main()
{
    test_truth_table();
    test_cpu_unit_cases();
    test_composition_with_vel3c();
    test_gpu_parity();

    std::printf("=== %d checks, %d failures ===\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
