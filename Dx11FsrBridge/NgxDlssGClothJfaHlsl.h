#pragma once

// NgxDlssGClothJfaHlsl.h —— NgxDlssG 布料深度修复 1/4 分辨率 JFA 共享 HLSL 源码。
//
// 供运行期（NgxDlssG.cpp）与离线 GPU 逐比特等价性测试（NgxDlssGClothJfaTest.cpp）
// 共用同一份源码，避免测试与生产着色器发生漂移。本头零 D3D/Win32 依赖。

namespace ngx_dlssg
{

// Pass 1..K（1/4 分辨率 Jump-Flooding）：3×3 邻域按步长 jfa_step 扩散最近锚点坐标；
// 最大半径 63 格，超界候选直接跳过（避免大坐标平方溢出 uint32）。
// 2026-12-25：改为单通道 R32_UINT（仅扩散坐标）+ [numthreads(32, 4, 1)] 每线程 2 格（组宽 64 列）。
inline constexpr char kClothDepthJfaHlsl[] = R"(
cbuffer ClothDepthParams : register(b0)
{
    uint jfa_step;
    uint max_radius_sq;
    uint pad0;
    uint pad1;
    uint pad2;
    uint pad3;
    uint pad4;
    uint pad5;
};
Texture2D<uint> in_jfa : register(t0);
RWTexture2D<uint> out_jfa : register(u0);
[numthreads(32, 4, 1)]
void main(uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    uint w = 0;
    uint h = 0;
    out_jfa.GetDimensions(w, h);
    uint y = gid.y * 4u + gtid.y;
    if (y >= h)
        return;
    uint x0 = gid.x * 64u + gtid.x;
    for (uint k = 0; k < 2u; ++k)
    {
        uint x = x0 + k * 32u;
        if (x >= w)
            break;
        int2 p = int2(x, y);
        uint best = 0xFFFFFFFFu;
        uint best_dist2 = 0xFFFFFFFFu;
        for (int dy = -1; dy <= 1; ++dy)
        {
            for (int dx = -1; dx <= 1; ++dx)
            {
                int2 q = p + int2(dx, dy) * int(jfa_step);
                if (q.x < 0 || q.y < 0 || q.x >= int(w) || q.y >= int(h))
                    continue;
                uint s = in_jfa.Load(int3(q.x, q.y, 0));
                if (s == 0xFFFFFFFFu)
                    continue;
                int sx = int(s & 0xFFFFu);
                int sy = int(s >> 16u);
                int ddx = sx - p.x;
                int ddy = sy - p.y;
                if (ddx > 63 || ddx < -63 || ddy > 63 || ddy < -63)
                    continue;
                uint d2 = uint(ddx * ddx + ddy * ddy);
                if (d2 < best_dist2)
                {
                    best_dist2 = d2;
                    best = s;
                }
            }
        }
        out_jfa[uint2(x, y)] = best;
    }
}
)";

// 2027-01-01（平移自 FfxBackend Perf #15）：
// JFA 末尾 4 步（8/4/2/1）合并为单次 groupshared LDS 派发（单通道 R32_UINT 仅占 12,064 B LDS，
// 消除 3 次 D3D11 派发与 3 道全流水 UAV 屏障，按原 9 邻域顺序计算逐比特等价）。
inline constexpr char kClothDepthJfa8421Hlsl[] = R"(
Texture2D<uint> in_jfa : register(t0);
RWTexture2D<uint> out_jfa : register(u0);
groupshared uint s_a[2116]; // 46×46 (step=8 halo 15) -> step=4 后复用为 22×22
groupshared uint s_b[900];  // 30×30 (step=4 halo 7)  -> step=2 后复用为 18×18

void jfa_consider(uint s, int px, int py, inout uint best, inout uint best_dist2)
{
    if (s == 0xFFFFFFFFu)
        return;
    int sx = int(s & 0xFFFFu);
    int sy = int(s >> 16u);
    int ddx = sx - px;
    int ddy = sy - py;
    if (ddx > 63 || ddx < -63 || ddy > 63 || ddy < -63)
        return;
    uint d2 = uint(ddx * ddx + ddy * ddy);
    if (d2 < best_dist2)
    {
        best_dist2 = d2;
        best = s;
    }
}

[numthreads(16, 16, 1)]
void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID, uint gidx : SV_GroupIndex)
{
    uint w = 0;
    uint h = 0;
    out_jfa.GetDimensions(w, h);
    int iw = int(w);
    int ih = int(h);
    int gx = int(gid.x) * 16;
    int gy = int(gid.y) * 16;

    // 载入 46×46（halo=15）到 s_a
    for (uint idx = gidx; idx < 2116u; idx += 256u)
    {
        int lx = int(idx % 46u);
        int ly = int(idx / 46u);
        int px = gx - 15 + lx;
        int py = gy - 15 + ly;
        if (px >= 0 && py >= 0 && px < iw && py < ih)
            s_a[idx] = in_jfa.Load(int3(px, py, 0));
        else
            s_a[idx] = 0xFFFFFFFFu;
    }
    GroupMemoryBarrierWithGroupSync();

    // Step 8: 46×46 (s_a) -> 30×30 (s_b)
    for (uint idx = gidx; idx < 900u; idx += 256u)
    {
        int ux = int(idx % 30u);
        int uy = int(idx / 30u);
        int px = gx - 7 + ux;
        int py = gy - 7 + uy;
        uint best = 0xFFFFFFFFu;
        if (px >= 0 && py >= 0 && px < iw && py < ih)
        {
            uint best_dist2 = 0xFFFFFFFFu;
            int cx = ux + 8;
            int cy = uy + 8;
            [unroll]
            for (int dy = -1; dy <= 1; ++dy)
            {
                [unroll]
                for (int dx = -1; dx <= 1; ++dx)
                {
                    jfa_consider(s_a[(cy + dy * 8) * 46 + (cx + dx * 8)], px, py, best, best_dist2);
                }
            }
        }
        s_b[idx] = best;
    }
    GroupMemoryBarrierWithGroupSync();

    // Step 4: 30×30 (s_b) -> 22×22 (s_a)
    for (uint idx = gidx; idx < 484u; idx += 256u)
    {
        int ux = int(idx % 22u);
        int uy = int(idx / 22u);
        int px = gx - 3 + ux;
        int py = gy - 3 + uy;
        uint best = 0xFFFFFFFFu;
        if (px >= 0 && py >= 0 && px < iw && py < ih)
        {
            uint best_dist2 = 0xFFFFFFFFu;
            int cx = ux + 4;
            int cy = uy + 4;
            [unroll]
            for (int dy = -1; dy <= 1; ++dy)
            {
                [unroll]
                for (int dx = -1; dx <= 1; ++dx)
                {
                    jfa_consider(s_b[(cy + dy * 4) * 30 + (cx + dx * 4)], px, py, best, best_dist2);
                }
            }
        }
        s_a[idx] = best;
    }
    GroupMemoryBarrierWithGroupSync();

    // Step 2: 22×22 (s_a) -> 18×18 (s_b)
    for (uint idx = gidx; idx < 324u; idx += 256u)
    {
        int ux = int(idx % 18u);
        int uy = int(idx / 18u);
        int px = gx - 1 + ux;
        int py = gy - 1 + uy;
        uint best = 0xFFFFFFFFu;
        if (px >= 0 && py >= 0 && px < iw && py < ih)
        {
            uint best_dist2 = 0xFFFFFFFFu;
            int cx = ux + 2;
            int cy = uy + 2;
            [unroll]
            for (int dy = -1; dy <= 1; ++dy)
            {
                [unroll]
                for (int dx = -1; dx <= 1; ++dx)
                {
                    jfa_consider(s_a[(cy + dy * 2) * 22 + (cx + dx * 2)], px, py, best, best_dist2);
                }
            }
        }
        s_b[idx] = best;
    }
    GroupMemoryBarrierWithGroupSync();

    // Step 1: 18×18 (s_b) -> 16×16 (out_jfa)
    int px = gx + int(gtid.x);
    int py = gy + int(gtid.y);
    if (px >= iw || py >= ih)
        return;
    uint best = 0xFFFFFFFFu;
    uint best_dist2 = 0xFFFFFFFFu;
    int cx = int(gtid.x) + 1;
    int cy = int(gtid.y) + 1;
    [unroll]
    for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx)
        {
            jfa_consider(s_b[(cy + dy) * 18 + (cx + dx)], px, py, best, best_dist2);
        }
    }
    out_jfa[uint2(px, py)] = best;
}
)";

} // namespace ngx_dlssg
