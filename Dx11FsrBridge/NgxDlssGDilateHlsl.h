#pragma once

// NgxDlssGDilateHlsl.h —— DLSS-G 角色边缘自适应膨胀（§43 首轮 3a · 边界）共享 HLSL 源码。
//
// 2026-12-29（§43 3a）：
//   供运行期（NgxDlssG.cpp）与离线 GPU 逐像素对照测试（NgxDlssGDilate3aTest.cpp）共用同一份
//   源码，避免测试与生产着色器发生漂移。本头仅依赖标准 C++，零 D3D/Win32 依赖。

namespace ngx_dlssg
{

// 2026-12-29（§43 3a）：2D 边界受限最大反向 Z 深度 + 成对 MV 膨胀着色器。
// 为什么用按位有限值检查而非 isnan/isinf：规避 HLSL X3577 并保证 NaN/+Inf/-Inf 与 CPU 参考逐位一致。
// 为什么 r<=8 组内屏障前禁止提前 return：越界线程若提前退出会在 GroupMemoryBarrierWithGroupSync 处死锁。
// 为什么邻域/边界判断严格按真实图像坐标裁剪：防止画面边缘前景像素把越界位置误判为背景边界。
inline constexpr char kDilateMvBoundary3aHlsl[] = R"(
cbuffer DilateMv3aParams : register(b0)
{
    int radius;
    float min_rel_jump;
    float slope_margin;
    int pad0;
};

Texture2D<float> in_depth : register(t0);
Texture2D<float2> in_mv : register(t1);
Texture2D<float4> in_motion_raw : register(t2);
RWTexture2D<float2> out_mv : register(u0);
RWTexture2D<float> out_depth : register(u1);

bool is_finite_f32(float v)
{
    return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

bool load_fg_raw(int x, int y, int ih)
{
    return in_motion_raw.Load(int3(x, ih - 1 - y, 0)).b > 0.5;
}

groupshared float s_depth[26][26];
groupshared uint s_fg[26][26];
groupshared uint s_any_fg;

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID,
          uint3 gid : SV_GroupID,
          uint3 gtid : SV_GroupThreadID,
          uint gidx : SV_GroupIndex)
{
    uint w = 0;
    uint h = 0;
    out_mv.GetDimensions(w, h);
    int iw = int(w);
    int ih = int(h);
    int r = clamp(radius, 1, 16);

    if (r <= 8)
    {
        if (gidx == 0u)
            s_any_fg = 0u;
        GroupMemoryBarrierWithGroupSync();

        int halo = r + 1;
        int span = 8 + 2 * halo;
        int total = span * span;
        int base_x = int(gid.x * 8u) - halo;
        int base_y = int(gid.y * 8u) - halo;

        for (int i = int(gidx); i < total; i += 64)
        {
            int ty = i / span;
            int tx = i - ty * span;
            int gx = base_x + tx;
            int gy = base_y + ty;
            if (gx >= 0 && gx < iw && gy >= 0 && gy < ih)
            {
                float d = in_depth.Load(int3(gx, gy, 0));
                uint fg = load_fg_raw(gx, gy, ih) ? 1u : 0u;
                s_depth[ty][tx] = d;
                s_fg[ty][tx] = fg;
                if (fg != 0u)
                    InterlockedOr(s_any_fg, 1u);
            }
            else
            {
                s_depth[ty][tx] = 0.0;
                s_fg[ty][tx] = 0u;
            }
        }
        GroupMemoryBarrierWithGroupSync();

        if (id.x >= w || id.y >= h)
            return;

        int px = int(id.x);
        int py = int(id.y);
        int lx = int(gtid.x) + halo;
        int ly = int(gtid.y) + halo;
        float d_p = s_depth[ly][lx];

        if (s_any_fg == 0u || s_fg[ly][lx] != 0u)
        {
            out_depth[id.xy] = d_p;
            out_mv[id.xy] = in_mv.Load(int3(px, py, 0));
            return;
        }

        bool p_valid = is_finite_f32(d_p);
        float bg_step_p = 0.0;
        if (p_valid)
        {
            const int2 kOffsets[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
            [unroll]
            for (int oi = 0; oi < 4; ++oi)
            {
                int nbx = px + kOffsets[oi].x;
                int nby = py + kOffsets[oi].y;
                if (nbx < 0 || nbx >= iw || nby < 0 || nby >= ih)
                    continue;
                int nlx = lx + kOffsets[oi].x;
                int nly = ly + kOffsets[oi].y;
                if (s_fg[nly][nlx] != 0u)
                    continue;
                float d_nb = s_depth[nly][nlx];
                if (!is_finite_f32(d_nb))
                    continue;
                float step = abs(d_nb - d_p);
                if (step > bg_step_p)
                    bg_step_p = step;
            }
        }

        bool found = false;
        float best_d = 0.0;
        int2 best_q = int2(px, py);

        for (int dy = -r; dy <= r; ++dy)
        {
            int qy = py + dy;
            if (qy < 0 || qy >= ih)
                continue;
            int qly = ly + dy;
            for (int dx = -r; dx <= r; ++dx)
            {
                if (dx == 0 && dy == 0)
                    continue;
                int qx = px + dx;
                if (qx < 0 || qx >= iw)
                    continue;
                int qlx = lx + dx;
                if (s_fg[qly][qlx] == 0u)
                    continue;
                float d_q = s_depth[qly][qlx];
                if (!is_finite_f32(d_q) || d_q <= 0.0)
                    continue;
                if (p_valid)
                {
                    float jump = d_q - d_p;
                    float dist = sqrt(float(dx * dx + dy * dy));
                    float rel_thresh = max(d_q, 1e-6) * min_rel_jump;
                    float slope_thresh = bg_step_p * dist * slope_margin;
                    if (!(jump > max(rel_thresh, slope_thresh)))
                        continue;
                }

                bool is_boundary = false;
                for (int ny = -1; ny <= 1 && !is_boundary; ++ny)
                {
                    int nby = qy + ny;
                    if (nby < 0 || nby >= ih)
                        continue;
                    for (int nx = -1; nx <= 1; ++nx)
                    {
                        if (nx == 0 && ny == 0)
                            continue;
                        int nbx = qx + nx;
                        if (nbx < 0 || nbx >= iw)
                            continue;
                        if (s_fg[qly + ny][qlx + nx] == 0u)
                        {
                            is_boundary = true;
                            break;
                        }
                    }
                }
                if (!is_boundary)
                    continue;

                if (!found || d_q > best_d)
                {
                    found = true;
                    best_d = d_q;
                    best_q = int2(qx, qy);
                }
            }
        }

        if (found)
        {
            out_depth[id.xy] = best_d;
            out_mv[id.xy] = in_mv.Load(int3(best_q, 0));
        }
        else
        {
            out_depth[id.xy] = d_p;
            out_mv[id.xy] = in_mv.Load(int3(px, py, 0));
        }
    }
    else
    {
        if (id.x >= w || id.y >= h)
            return;

        int px = int(id.x);
        int py = int(id.y);
        float d_p = in_depth.Load(int3(px, py, 0));

        if (load_fg_raw(px, py, ih))
        {
            out_depth[id.xy] = d_p;
            out_mv[id.xy] = in_mv.Load(int3(px, py, 0));
            return;
        }

        bool p_valid = is_finite_f32(d_p);
        float bg_step_p = 0.0;
        if (p_valid)
        {
            const int2 kOffsets[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
            [unroll]
            for (int oi = 0; oi < 4; ++oi)
            {
                int nbx = px + kOffsets[oi].x;
                int nby = py + kOffsets[oi].y;
                if (nbx < 0 || nbx >= iw || nby < 0 || nby >= ih)
                    continue;
                if (load_fg_raw(nbx, nby, ih))
                    continue;
                float d_nb = in_depth.Load(int3(nbx, nby, 0));
                if (!is_finite_f32(d_nb))
                    continue;
                float step = abs(d_nb - d_p);
                if (step > bg_step_p)
                    bg_step_p = step;
            }
        }

        bool found = false;
        float best_d = 0.0;
        int2 best_q = int2(px, py);

        for (int dy = -r; dy <= r; ++dy)
        {
            int qy = py + dy;
            if (qy < 0 || qy >= ih)
                continue;
            for (int dx = -r; dx <= r; ++dx)
            {
                if (dx == 0 && dy == 0)
                    continue;
                int qx = px + dx;
                if (qx < 0 || qx >= iw)
                    continue;
                if (!load_fg_raw(qx, qy, ih))
                    continue;
                float d_q = in_depth.Load(int3(qx, qy, 0));
                if (!is_finite_f32(d_q) || d_q <= 0.0)
                    continue;
                if (p_valid)
                {
                    float jump = d_q - d_p;
                    float dist = sqrt(float(dx * dx + dy * dy));
                    float rel_thresh = max(d_q, 1e-6) * min_rel_jump;
                    float slope_thresh = bg_step_p * dist * slope_margin;
                    if (!(jump > max(rel_thresh, slope_thresh)))
                        continue;
                }

                bool is_boundary = false;
                for (int ny = -1; ny <= 1 && !is_boundary; ++ny)
                {
                    int nby = qy + ny;
                    if (nby < 0 || nby >= ih)
                        continue;
                    for (int nx = -1; nx <= 1; ++nx)
                    {
                        if (nx == 0 && ny == 0)
                            continue;
                        int nbx = qx + nx;
                        if (nbx < 0 || nbx >= iw)
                            continue;
                        if (!load_fg_raw(nbx, nby, ih))
                        {
                            is_boundary = true;
                            break;
                        }
                    }
                }
                if (!is_boundary)
                    continue;

                if (!found || d_q > best_d)
                {
                    found = true;
                    best_d = d_q;
                    best_q = int2(qx, qy);
                }
            }
        }

        if (found)
        {
            out_depth[id.xy] = best_d;
            out_mv[id.xy] = in_mv.Load(int3(best_q, 0));
        }
        else
        {
            out_depth[id.xy] = d_p;
            out_mv[id.xy] = in_mv.Load(int3(px, py, 0));
        }
    }
}
)";

// 2026-12-29（§43 3b）：最近显示像素距离前景边界点 + 多层遮挡阻断膨胀着色器。
// 2026-12-29（§43 3b-rev2）：扩展为双来源轮廓边界（动态前景 B>0.5 ∪ 静态强深度断层）+
// 抗断崖单侧背景梯度 bg_step_p + LDS 深度极值保守早退，补齐静态拱形栏杆/梁柱轮廓保护。
// 为什么与 3a 共存而非覆盖：3a 作为回归基线继续被 NgxDlssGDilate3aTest 逐像素校验。
// 为什么 dist_wx2/dist_wy2 在入口对称钳位到 [1, 4194304]：确保 r<=16 时 uint32 平方距离绝不溢出，
// 且与 CPU 参考 dilate_mv_nearest_3b_cpu 对异常权重输入的归一化行为严格一致。
// 为什么用纯整数 sym_round_div 而非浮点插值：消除 CPU/GPU 舍入差异，确保逐像素 0 mismatch。
// 为什么 static_rel_jump == 0.0 不禁用分支 B：0.0 表示静态相对跳变阈值为 0%；仅非有限或负值回退 0.15。
inline constexpr char kDilateMvNearest3bHlsl[] = R"(
cbuffer DilateMv3bParams : register(b0)
{
    int radius;
    float min_rel_jump;
    float slope_margin;
    uint dist_wx2;
    uint dist_wy2;
    float static_rel_jump;
    uint pad1;
    uint pad2;
};

Texture2D<float> in_depth : register(t0);
Texture2D<float2> in_mv : register(t1);
Texture2D<float4> in_motion_raw : register(t2);
RWTexture2D<float2> out_mv : register(u0);
RWTexture2D<float> out_depth : register(u1);

bool is_finite_f32(float v)
{
    return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

bool load_fg_raw(int x, int y, int ih)
{
    return in_motion_raw.Load(int3(x, ih - 1 - y, 0)).b > 0.5;
}

// 2026-12-29（§43 3b）：对称整数取整。
// 1) 半整数向远离零取整满足奇对称，但在精确半整数点不满足端点互换对称；
// 2) 8 连通步进射线在极端情况下可能穿过 1px 斜向薄墙缝隙。
int sym_round_div(int k, int d, int steps)
{
    if (steps <= 0)
        return 0;
    int abs_d = d >= 0 ? d : -d;
    int mag = (2 * k * abs_d + steps) / (2 * steps);
    return d >= 0 ? mag : -mag;
}

groupshared float s_depth[26][26];
groupshared uint s_fg[26][26];
groupshared uint s_any_fg;
groupshared uint s_min_d_bits;
groupshared uint s_max_d_bits;

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID,
          uint3 gid : SV_GroupID,
          uint3 gtid : SV_GroupThreadID,
          uint gidx : SV_GroupIndex)
{
    uint w = 0;
    uint h = 0;
    out_mv.GetDimensions(w, h);
    int iw = int(w);
    int ih = int(h);
    int r = clamp(radius, 1, 16);
    uint wx2 = clamp(dist_wx2 == 0u ? 1u : dist_wx2, 1u, 4194304u);
    uint wy2 = clamp(dist_wy2 == 0u ? 1u : dist_wy2, 1u, 4194304u);
    // 传入 0.0 不禁用分支 B，而是将静态相对跳变阈值设为 0%；仅非有限或负值回退 0.15。
    float eff_static_rel_jump = (is_finite_f32(static_rel_jump) && static_rel_jump >= 0.0)
                                    ? static_rel_jump
                                    : 0.15;

    if (r <= 8)
    {
        if (gidx == 0u)
        {
            s_any_fg = 0u;
            s_min_d_bits = 0x7F800000u;
            s_max_d_bits = 0u;
        }
        GroupMemoryBarrierWithGroupSync();

        int halo = r + 1;
        int span = 8 + 2 * halo;
        int total = span * span;
        int base_x = int(gid.x * 8u) - halo;
        int base_y = int(gid.y * 8u) - halo;

        for (int i = int(gidx); i < total; i += 64)
        {
            int ty = i / span;
            int tx = i - ty * span;
            int gx = base_x + tx;
            int gy = base_y + ty;
            if (gx >= 0 && gx < iw && gy >= 0 && gy < ih)
            {
                float d = in_depth.Load(int3(gx, gy, 0));
                uint fg = load_fg_raw(gx, gy, ih) ? 1u : 0u;
                s_depth[ty][tx] = d;
                s_fg[ty][tx] = fg;
                // 正有限 IEEE-754 float 位模式单调有序；-0.0 归入 0u；非有限或负值禁用组早退。
                if (fg != 0u || !is_finite_f32(d) || d < 0.0)
                {
                    InterlockedOr(s_any_fg, 1u);
                }
                else
                {
                    uint db = (d <= 0.0) ? 0u : asuint(d);
                    InterlockedMin(s_min_d_bits, db);
                    InterlockedMax(s_max_d_bits, db);
                }
            }
            else
            {
                s_depth[ty][tx] = 0.0;
                s_fg[ty][tx] = 0u;
            }
        }
        GroupMemoryBarrierWithGroupSync();

        if (id.x >= w || id.y >= h)
            return;

        int px = int(id.x);
        int py = int(id.y);
        int lx = int(gtid.x) + halo;
        int ly = int(gtid.y) + halo;
        float d_p = s_depth[ly][lx];

        float tile_min_d = (s_min_d_bits == 0x7F800000u) ? 0.0 : asfloat(s_min_d_bits);
        float tile_max_d = asfloat(s_max_d_bits);
        // 2026-12-29（§43 3b-rev2）：保守系数 0.999 + 严格不等消除 s=0.9 等 IEEE-754 舍入假早退。
        if (s_fg[ly][lx] != 0u ||
            (s_any_fg == 0u &&
             (tile_max_d <= 0.0 || tile_max_d <= tile_min_d ||
              (tile_max_d - tile_min_d) < max(tile_max_d, 1e-6) * (eff_static_rel_jump * 0.999))))
        {
            out_depth[id.xy] = d_p;
            out_mv[id.xy] = in_mv.Load(int3(px, py, 0));
            return;
        }

        // 2026-12-29（§43 3b-rev2）：按 X/Y 轴独立评估单侧背景梯度，排除高出 p 的静态向上断崖，
        // 防止紧贴栏杆的 1px 天空外环与双梁 1px 窄缝被栏杆深度差毒化。
        bool p_valid = is_finite_f32(d_p);
        float bg_step_p = 0.0;
        if (p_valid)
        {
            float step_x = 0.0;
            bool vx0 = false;
            float sx0 = 0.0;
            if (px - 1 >= 0 && s_fg[ly][lx - 1] == 0u)
            {
                float d_nb = s_depth[ly][lx - 1];
                if (is_finite_f32(d_nb) &&
                    !((d_nb - d_p) > max(d_nb, 1e-6) * eff_static_rel_jump))
                {
                    vx0 = true;
                    sx0 = abs(d_nb - d_p);
                }
            }
            bool vx1 = false;
            float sx1 = 0.0;
            if (px + 1 < iw && s_fg[ly][lx + 1] == 0u)
            {
                float d_nb = s_depth[ly][lx + 1];
                if (is_finite_f32(d_nb) &&
                    !((d_nb - d_p) > max(d_nb, 1e-6) * eff_static_rel_jump))
                {
                    vx1 = true;
                    sx1 = abs(d_nb - d_p);
                }
            }
            step_x = (vx0 && vx1) ? min(sx0, sx1) : (vx0 ? sx0 : (vx1 ? sx1 : 0.0));

            float step_y = 0.0;
            bool vy0 = false;
            float sy0 = 0.0;
            if (py - 1 >= 0 && s_fg[ly - 1][lx] == 0u)
            {
                float d_nb = s_depth[ly - 1][lx];
                if (is_finite_f32(d_nb) &&
                    !((d_nb - d_p) > max(d_nb, 1e-6) * eff_static_rel_jump))
                {
                    vy0 = true;
                    sy0 = abs(d_nb - d_p);
                }
            }
            bool vy1 = false;
            float sy1 = 0.0;
            if (py + 1 < ih && s_fg[ly + 1][lx] == 0u)
            {
                float d_nb = s_depth[ly + 1][lx];
                if (is_finite_f32(d_nb) &&
                    !((d_nb - d_p) > max(d_nb, 1e-6) * eff_static_rel_jump))
                {
                    vy1 = true;
                    sy1 = abs(d_nb - d_p);
                }
            }
            step_y = (vy0 && vy1) ? min(sy0, sy1) : (vy0 ? sy0 : (vy1 ? sy1 : 0.0));
            bg_step_p = max(step_x, step_y);
        }

        bool found = false;
        uint best_dist2 = 0u;
        float best_d = 0.0;
        int2 best_q = int2(px, py);

        for (int dy = -r; dy <= r; ++dy)
        {
            int qy = py + dy;
            if (qy < 0 || qy >= ih)
                continue;
            int qly = ly + dy;
            for (int dx = -r; dx <= r; ++dx)
            {
                if (dx == 0 && dy == 0)
                    continue;
                int qx = px + dx;
                if (qx < 0 || qx >= iw)
                    continue;
                int qlx = lx + dx;
                uint cand_dist2 = uint(dx * dx) * wx2 + uint(dy * dy) * wy2;
                if (found && cand_dist2 > best_dist2)
                    continue;
                float d_q = s_depth[qly][qlx];
                if (!is_finite_f32(d_q) || d_q <= 0.0)
                    continue;
                if (found && cand_dist2 == best_dist2 && !(d_q > best_d))
                    continue;

                bool q_is_fg = (s_fg[qly][qlx] != 0u);
                float cand_rel_jump = q_is_fg ? min_rel_jump : eff_static_rel_jump;
                if (p_valid)
                {
                    float jump = d_q - d_p;
                    float dist = sqrt(float(dx * dx + dy * dy));
                    float rel_thresh = max(d_q, 1e-6) * cand_rel_jump;
                    float slope_thresh = bg_step_p * dist * slope_margin;
                    if (!(jump > max(rel_thresh, slope_thresh)))
                        continue;
                }

                bool is_boundary = false;
                if (q_is_fg)
                {
                    for (int ny = -1; ny <= 1 && !is_boundary; ++ny)
                    {
                        int nby = qy + ny;
                        if (nby < 0 || nby >= ih)
                            continue;
                        for (int nx = -1; nx <= 1; ++nx)
                        {
                            if (nx == 0 && ny == 0)
                                continue;
                            int nbx = qx + nx;
                            if (nbx < 0 || nbx >= iw)
                                continue;
                            if (s_fg[qly + ny][qlx + nx] == 0u)
                            {
                                is_boundary = true;
                                break;
                            }
                        }
                    }
                }
                else
                {
                    float static_thresh_q = max(d_q, 1e-6) * eff_static_rel_jump;
                    for (int ny = -1; ny <= 1 && !is_boundary; ++ny)
                    {
                        int nby = qy + ny;
                        if (nby < 0 || nby >= ih)
                            continue;
                        for (int nx = -1; nx <= 1; ++nx)
                        {
                            if (nx == 0 && ny == 0)
                                continue;
                            int nbx = qx + nx;
                            if (nbx < 0 || nbx >= iw)
                                continue;
                            float d_nb = s_depth[qly + ny][qlx + nx];
                            if (is_finite_f32(d_nb) && (d_q - d_nb) > static_thresh_q)
                            {
                                is_boundary = true;
                                break;
                            }
                        }
                    }
                }
                if (!is_boundary)
                    continue;

                bool occluded = false;
                int adx = dx >= 0 ? dx : -dx;
                int ady = dy >= 0 ? dy : -dy;
                int steps = adx > ady ? adx : ady;
                if (steps > 1)
                {
                    for (int k = 1; k < steps; ++k)
                    {
                        int ox = sym_round_div(k, dx, steps);
                        int oy = sym_round_div(k, dy, steps);
                        float d_m = s_depth[ly + oy][lx + ox];
                        if (is_finite_f32(d_m) && (d_m - d_q) > max(d_m, 1e-6) * min_rel_jump)
                        {
                            occluded = true;
                            break;
                        }
                    }
                }
                if (occluded)
                    continue;

                found = true;
                best_dist2 = cand_dist2;
                best_d = d_q;
                best_q = int2(qx, qy);
            }
        }

        if (found)
        {
            out_depth[id.xy] = best_d;
            out_mv[id.xy] = in_mv.Load(int3(best_q, 0));
        }
        else
        {
            out_depth[id.xy] = d_p;
            out_mv[id.xy] = in_mv.Load(int3(px, py, 0));
        }
    }
    else
    {
        if (id.x >= w || id.y >= h)
            return;

        int px = int(id.x);
        int py = int(id.y);
        float d_p = in_depth.Load(int3(px, py, 0));

        if (load_fg_raw(px, py, ih))
        {
            out_depth[id.xy] = d_p;
            out_mv[id.xy] = in_mv.Load(int3(px, py, 0));
            return;
        }

        bool p_valid = is_finite_f32(d_p);
        float bg_step_p = 0.0;
        if (p_valid)
        {
            float step_x = 0.0;
            bool vx0 = false;
            float sx0 = 0.0;
            if (px - 1 >= 0 && !load_fg_raw(px - 1, py, ih))
            {
                float d_nb = in_depth.Load(int3(px - 1, py, 0));
                if (is_finite_f32(d_nb) &&
                    !((d_nb - d_p) > max(d_nb, 1e-6) * eff_static_rel_jump))
                {
                    vx0 = true;
                    sx0 = abs(d_nb - d_p);
                }
            }
            bool vx1 = false;
            float sx1 = 0.0;
            if (px + 1 < iw && !load_fg_raw(px + 1, py, ih))
            {
                float d_nb = in_depth.Load(int3(px + 1, py, 0));
                if (is_finite_f32(d_nb) &&
                    !((d_nb - d_p) > max(d_nb, 1e-6) * eff_static_rel_jump))
                {
                    vx1 = true;
                    sx1 = abs(d_nb - d_p);
                }
            }
            step_x = (vx0 && vx1) ? min(sx0, sx1) : (vx0 ? sx0 : (vx1 ? sx1 : 0.0));

            float step_y = 0.0;
            bool vy0 = false;
            float sy0 = 0.0;
            if (py - 1 >= 0 && !load_fg_raw(px, py - 1, ih))
            {
                float d_nb = in_depth.Load(int3(px, py - 1, 0));
                if (is_finite_f32(d_nb) &&
                    !((d_nb - d_p) > max(d_nb, 1e-6) * eff_static_rel_jump))
                {
                    vy0 = true;
                    sy0 = abs(d_nb - d_p);
                }
            }
            bool vy1 = false;
            float sy1 = 0.0;
            if (py + 1 < ih && !load_fg_raw(px, py + 1, ih))
            {
                float d_nb = in_depth.Load(int3(px, py + 1, 0));
                if (is_finite_f32(d_nb) &&
                    !((d_nb - d_p) > max(d_nb, 1e-6) * eff_static_rel_jump))
                {
                    vy1 = true;
                    sy1 = abs(d_nb - d_p);
                }
            }
            step_y = (vy0 && vy1) ? min(sy0, sy1) : (vy0 ? sy0 : (vy1 ? sy1 : 0.0));
            bg_step_p = max(step_x, step_y);
        }

        bool found = false;
        uint best_dist2 = 0u;
        float best_d = 0.0;
        int2 best_q = int2(px, py);

        for (int dy = -r; dy <= r; ++dy)
        {
            int qy = py + dy;
            if (qy < 0 || qy >= ih)
                continue;
            for (int dx = -r; dx <= r; ++dx)
            {
                if (dx == 0 && dy == 0)
                    continue;
                int qx = px + dx;
                if (qx < 0 || qx >= iw)
                    continue;
                uint cand_dist2 = uint(dx * dx) * wx2 + uint(dy * dy) * wy2;
                if (found && cand_dist2 > best_dist2)
                    continue;
                float d_q = in_depth.Load(int3(qx, qy, 0));
                if (!is_finite_f32(d_q) || d_q <= 0.0)
                    continue;
                if (found && cand_dist2 == best_dist2 && !(d_q > best_d))
                    continue;

                bool q_is_fg = load_fg_raw(qx, qy, ih);
                float cand_rel_jump = q_is_fg ? min_rel_jump : eff_static_rel_jump;
                if (p_valid)
                {
                    float jump = d_q - d_p;
                    float dist = sqrt(float(dx * dx + dy * dy));
                    float rel_thresh = max(d_q, 1e-6) * cand_rel_jump;
                    float slope_thresh = bg_step_p * dist * slope_margin;
                    if (!(jump > max(rel_thresh, slope_thresh)))
                        continue;
                }

                bool is_boundary = false;
                if (q_is_fg)
                {
                    for (int ny = -1; ny <= 1 && !is_boundary; ++ny)
                    {
                        int nby = qy + ny;
                        if (nby < 0 || nby >= ih)
                            continue;
                        for (int nx = -1; nx <= 1; ++nx)
                        {
                            if (nx == 0 && ny == 0)
                                continue;
                            int nbx = qx + nx;
                            if (nbx < 0 || nbx >= iw)
                                continue;
                            if (!load_fg_raw(nbx, nby, ih))
                            {
                                is_boundary = true;
                                break;
                            }
                        }
                    }
                }
                else
                {
                    float static_thresh_q = max(d_q, 1e-6) * eff_static_rel_jump;
                    for (int ny = -1; ny <= 1 && !is_boundary; ++ny)
                    {
                        int nby = qy + ny;
                        if (nby < 0 || nby >= ih)
                            continue;
                        for (int nx = -1; nx <= 1; ++nx)
                        {
                            if (nx == 0 && ny == 0)
                                continue;
                            int nbx = qx + nx;
                            if (nbx < 0 || nbx >= iw)
                                continue;
                            float d_nb = in_depth.Load(int3(nbx, nby, 0));
                            if (is_finite_f32(d_nb) && (d_q - d_nb) > static_thresh_q)
                            {
                                is_boundary = true;
                                break;
                            }
                        }
                    }
                }
                if (!is_boundary)
                    continue;

                bool occluded = false;
                int adx = dx >= 0 ? dx : -dx;
                int ady = dy >= 0 ? dy : -dy;
                int steps = adx > ady ? adx : ady;
                if (steps > 1)
                {
                    for (int k = 1; k < steps; ++k)
                    {
                        int ox = sym_round_div(k, dx, steps);
                        int oy = sym_round_div(k, dy, steps);
                        float d_m = in_depth.Load(int3(px + ox, py + oy, 0));
                        if (is_finite_f32(d_m) && (d_m - d_q) > max(d_m, 1e-6) * min_rel_jump)
                        {
                            occluded = true;
                            break;
                        }
                    }
                }
                if (occluded)
                    continue;

                found = true;
                best_dist2 = cand_dist2;
                best_d = d_q;
                best_q = int2(qx, qy);
            }
        }

        if (found)
        {
            out_depth[id.xy] = best_d;
            out_mv[id.xy] = in_mv.Load(int3(best_q, 0));
        }
        else
        {
            out_depth[id.xy] = d_p;
            out_mv[id.xy] = in_mv.Load(int3(px, py, 0));
        }
    }
}
)";

// 2026-12-29（§43 3c）：相对显示像素速度各向同性自适应宽度门控膨胀着色器。
// 为什么在 3b-rev2 基础上独立新增而非覆盖：保留 kDilateMvBoundary3aHlsl / kDilateMvNearest3bHlsl
// 供 3a/3b 回归测试持续逐像素对照，避免破坏历史基线。
// 为什么 3c 门控仅在扫描结束且 found == true 时执行：保证内层 [-r,+r]^2 循环零新增 in_mv 读取。
// 为什么采用 write_dilate_3c_result 辅助函数：使 r<=8（LDS）与 r>8（直采）双分支对称共用同一门控。
// 为什么缺元数据/非有限值一律 fail-open 保留满半径：宁可保守保护轮廓，绝不因异常元数据撤掉保护。
// 为什么 max_r<=16 && render_dim<=65535 && display_dim<=65535 走整数快路径：消除 1440p->4K 等
// 非 2 的幂比例上的 +1 ULP 浮点 ceil 误抬升，且上界 16*65535+65534 远低于 uint32 上限。
inline constexpr char kDilateMvVel3cHlsl[] = R"(
cbuffer DilateMv3cParams : register(b0)
{
    int radius;
    float min_rel_jump;
    float slope_margin;
    uint dist_wx2;
    uint dist_wy2;
    float static_rel_jump;
    float mv_to_disp_x;
    float mv_to_disp_y;
    uint display_w;
    uint display_h;
    float vel_deadzone_px;
    float vel_half_scale;
};

Texture2D<float> in_depth : register(t0);
Texture2D<float2> in_mv : register(t1);
Texture2D<float4> in_motion_raw : register(t2);
RWTexture2D<float2> out_mv : register(u0);
RWTexture2D<float> out_depth : register(u1);

bool is_finite_f32(float v)
{
    return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

bool load_fg_raw(int x, int y, int ih)
{
    return in_motion_raw.Load(int3(x, ih - 1 - y, 0)).b > 0.5;
}

// 2026-12-29（§43 3b）：对称整数取整。
int sym_round_div(int k, int d, int steps)
{
    if (steps <= 0)
        return 0;
    int abs_d = d >= 0 ? d : -d;
    int mag = (2 * k * abs_d + steps) / (2 * steps);
    return d >= 0 ? mag : -mag;
}

// 2026-12-29（§43 3c）：将显示像素保护宽度换算为单轴输入像素半径。
// 入参口径：调用方通常传入 <=0 或 >=1 的整数显示像素宽度（max(1, ceil(eff_half_scale * v))）；
// 若传入 (0, 1) 或小数宽度，统一按最小 1 显示像素 / ceil 向上取整兜底。
uint compute_dilate_3c_axis_radius(float width_disp_f, uint max_r, uint render_dim, uint display_dim)
{
    if (max_r == 0u)
        return 0u;
    if (render_dim == 0u || display_dim == 0u || !is_finite_f32(width_disp_f))
        return max_r;
    if (width_disp_f <= 0.0)
        return 0u;
    if (!(width_disp_f < 4294967296.0))
        return max_r;

    if (max_r <= 16u && render_dim <= 65535u && display_dim <= 65535u)
    {
        uint max_disp_needed = (max_r * display_dim + render_dim - 1u) / render_dim;
        if (!(width_disp_f < float(max_disp_needed)))
            return max_r;
        uint w_px = (width_disp_f < 1.0) ? 1u : uint(ceil(width_disp_f));
        uint r_axis = (w_px * render_dim + display_dim - 1u) / display_dim;
        return clamp(r_axis, 1u, max_r);
    }

    float max_disp_needed_f = ceil(float(max_r) * float(display_dim) / float(render_dim));
    if (!is_finite_f32(max_disp_needed_f) || !(width_disp_f < max_disp_needed_f))
        return max_r;
    float w_px_f = (width_disp_f < 1.0) ? 1.0 : ceil(width_disp_f);
    float r_axis_f = ceil(w_px_f * float(render_dim) / float(display_dim));
    if (!is_finite_f32(r_axis_f) || r_axis_f <= 1.0)
        return 1u;
    if (!(r_axis_f < 4294967296.0) || !(r_axis_f < float(max_r)))
        return max_r;
    return clamp(uint(r_axis_f), 1u, max_r);
}

// 2026-12-29（§43 3c）：选点后各向同性相对速度门控（LDS 与直采双分支共用，保证行为严格对称）。
// 2027-01-02（CO-VEL3C-V4-FG-CODEPTH）：拆分 eval_dilate_3c_adopt 供双槽前景优先/回退静态共用。
// vel_deadzone_px == 0.0 表示关闭死区；v == 0.0 仍会经过 max(1.0, ceil(0.0)) 保留最小 1 显示像素。
bool eval_dilate_3c_adopt(int px, int py, int2 best_q, float2 mv_p, float2 mv_q,
                          int r, uint w, uint h, float eff_deadzone, float eff_half_scale)
{
    bool scale_valid = is_finite_f32(mv_to_disp_x) && is_finite_f32(mv_to_disp_y) &&
                       abs(mv_to_disp_x) > 0.0 && abs(mv_to_disp_y) > 0.0;
    bool mv_valid = false;
    float v_sq = 0.0;
    if (scale_valid)
    {
        float2 dv = (mv_q - mv_p) * float2(mv_to_disp_x, mv_to_disp_y);
        v_sq = dv.x * dv.x + dv.y * dv.y;
        mv_valid = is_finite_f32(mv_p.x) && is_finite_f32(mv_p.y) &&
                   is_finite_f32(mv_q.x) && is_finite_f32(mv_q.y) &&
                   is_finite_f32(dv.x) && is_finite_f32(dv.y) &&
                   is_finite_f32(v_sq);
    }

    if (!mv_valid)
        return true;

    float v = sqrt(v_sq);
    if (v < eff_deadzone)
        return false;

    float width_disp_f = max(1.0, ceil(eff_half_scale * v));
    uint rx = compute_dilate_3c_axis_radius(width_disp_f, uint(r), w, display_w);
    uint ry = compute_dilate_3c_axis_radius(width_disp_f, uint(r), h, display_h);
    uint adx_q = uint(best_q.x >= px ? (best_q.x - px) : (px - best_q.x));
    uint ady_q = uint(best_q.y >= py ? (best_q.y - py) : (py - best_q.y));
    return (adx_q <= rx && ady_q <= ry);
}

void write_dilate_3c_result(uint2 out_xy, int px, int py, float d_p,
                            bool mv_p_loaded, float2 mv_p,
                            bool found_fg, float best_fg_d, int2 best_fg_q,
                            bool found_st, float best_st_d, int2 best_st_q,
                            int r, uint w, uint h, float eff_deadzone, float eff_half_scale)
{
    if (!mv_p_loaded)
        mv_p = in_mv.Load(int3(px, py, 0));

    if (found_fg)
    {
        float2 mv_q = in_mv.Load(int3(best_fg_q, 0));
        if (eval_dilate_3c_adopt(px, py, best_fg_q, mv_p, mv_q, r, w, h,
                                 eff_deadzone, eff_half_scale))
        {
            out_depth[out_xy] = best_fg_d;
            out_mv[out_xy] = mv_q;
            return;
        }
    }
    if (found_st)
    {
        float2 mv_q = in_mv.Load(int3(best_st_q, 0));
        if (eval_dilate_3c_adopt(px, py, best_st_q, mv_p, mv_q, r, w, h,
                                 eff_deadzone, eff_half_scale))
        {
            out_depth[out_xy] = best_st_d;
            out_mv[out_xy] = mv_q;
            return;
        }
    }

    out_depth[out_xy] = d_p;
    out_mv[out_xy] = mv_p;
}

groupshared float s_depth[26][26];
groupshared uint s_fg[26][26];
groupshared uint s_any_fg;
groupshared uint s_min_d_bits;
groupshared uint s_max_d_bits;

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID,
          uint3 gid : SV_GroupID,
          uint3 gtid : SV_GroupThreadID,
          uint gidx : SV_GroupIndex)
{
    uint w = 0;
    uint h = 0;
    out_mv.GetDimensions(w, h);
    int iw = int(w);
    int ih = int(h);
    int r = clamp(radius, 1, 16);
    uint wx2 = clamp(dist_wx2 == 0u ? 1u : dist_wx2, 1u, 4194304u);
    uint wy2 = clamp(dist_wy2 == 0u ? 1u : dist_wy2, 1u, 4194304u);
    float eff_static_rel_jump = (is_finite_f32(static_rel_jump) && static_rel_jump >= 0.0)
                                    ? static_rel_jump
                                    : 0.15;
    // vel_deadzone_px == 0.0 表示关闭死区（v == 0 仍保留最小 1 显示像素）；仅非有限或负值回退 2.0。
    float eff_deadzone = (is_finite_f32(vel_deadzone_px) && vel_deadzone_px >= 0.0)
                             ? vel_deadzone_px
                             : 2.0;
    float eff_half_scale = (is_finite_f32(vel_half_scale) && vel_half_scale > 0.0)
                               ? vel_half_scale
                               : 0.5;
    bool scale_valid = is_finite_f32(mv_to_disp_x) && is_finite_f32(mv_to_disp_y) &&
                       abs(mv_to_disp_x) > 0.0 && abs(mv_to_disp_y) > 0.0;

    if (r <= 8)
    {
        if (gidx == 0u)
        {
            s_any_fg = 0u;
            s_min_d_bits = 0x7F800000u;
            s_max_d_bits = 0u;
        }
        GroupMemoryBarrierWithGroupSync();

        int halo = r + 1;
        int span = 8 + 2 * halo;
        int total = span * span;
        int base_x = int(gid.x * 8u) - halo;
        int base_y = int(gid.y * 8u) - halo;

        for (int i = int(gidx); i < total; i += 64)
        {
            int ty = i / span;
            int tx = i - ty * span;
            int gx = base_x + tx;
            int gy = base_y + ty;
            if (gx >= 0 && gx < iw && gy >= 0 && gy < ih)
            {
                float d = in_depth.Load(int3(gx, gy, 0));
                uint fg = load_fg_raw(gx, gy, ih) ? 1u : 0u;
                s_depth[ty][tx] = d;
                s_fg[ty][tx] = fg;
                if (fg != 0u || !is_finite_f32(d) || d < 0.0)
                {
                    InterlockedOr(s_any_fg, 1u);
                }
                else
                {
                    uint db = (d <= 0.0) ? 0u : asuint(d);
                    InterlockedMin(s_min_d_bits, db);
                    InterlockedMax(s_max_d_bits, db);
                }
            }
            else
            {
                s_depth[ty][tx] = 0.0;
                s_fg[ty][tx] = 0u;
            }
        }
        GroupMemoryBarrierWithGroupSync();

        if (id.x >= w || id.y >= h)
            return;

        int px = int(id.x);
        int py = int(id.y);
        int lx = int(gtid.x) + halo;
        int ly = int(gtid.y) + halo;
        float d_p = s_depth[ly][lx];

        float tile_min_d = (s_min_d_bits == 0x7F800000u) ? 0.0 : asfloat(s_min_d_bits);
        float tile_max_d = asfloat(s_max_d_bits);
        if (s_fg[ly][lx] != 0u ||
            (s_any_fg == 0u &&
             (tile_max_d <= 0.0 || tile_max_d <= tile_min_d ||
              (tile_max_d - tile_min_d) < max(tile_max_d, 1e-6) * (eff_static_rel_jump * 0.999))))
        {
            out_depth[id.xy] = d_p;
            out_mv[id.xy] = in_mv.Load(int3(px, py, 0));
            return;
        }

        bool p_valid = is_finite_f32(d_p);
        float bg_step_p = 0.0;
        if (p_valid)
        {
            float step_x = 0.0;
            bool vx0 = false;
            float sx0 = 0.0;
            if (px - 1 >= 0 && s_fg[ly][lx - 1] == 0u)
            {
                float d_nb = s_depth[ly][lx - 1];
                if (is_finite_f32(d_nb) &&
                    !((d_nb - d_p) > max(d_nb, 1e-6) * eff_static_rel_jump))
                {
                    vx0 = true;
                    sx0 = abs(d_nb - d_p);
                }
            }
            bool vx1 = false;
            float sx1 = 0.0;
            if (px + 1 < iw && s_fg[ly][lx + 1] == 0u)
            {
                float d_nb = s_depth[ly][lx + 1];
                if (is_finite_f32(d_nb) &&
                    !((d_nb - d_p) > max(d_nb, 1e-6) * eff_static_rel_jump))
                {
                    vx1 = true;
                    sx1 = abs(d_nb - d_p);
                }
            }
            step_x = (vx0 && vx1) ? min(sx0, sx1) : (vx0 ? sx0 : (vx1 ? sx1 : 0.0));

            float step_y = 0.0;
            bool vy0 = false;
            float sy0 = 0.0;
            if (py - 1 >= 0 && s_fg[ly - 1][lx] == 0u)
            {
                float d_nb = s_depth[ly - 1][lx];
                if (is_finite_f32(d_nb) &&
                    !((d_nb - d_p) > max(d_nb, 1e-6) * eff_static_rel_jump))
                {
                    vy0 = true;
                    sy0 = abs(d_nb - d_p);
                }
            }
            bool vy1 = false;
            float sy1 = 0.0;
            if (py + 1 < ih && s_fg[ly + 1][lx] == 0u)
            {
                float d_nb = s_depth[ly + 1][lx];
                if (is_finite_f32(d_nb) &&
                    !((d_nb - d_p) > max(d_nb, 1e-6) * eff_static_rel_jump))
                {
                    vy1 = true;
                    sy1 = abs(d_nb - d_p);
                }
            }
            step_y = (vy0 && vy1) ? min(sy0, sy1) : (vy0 ? sy0 : (vy1 ? sy1 : 0.0));
            bg_step_p = max(step_x, step_y);
        }

        bool found_fg = false;
        uint best_fg_dist2 = 0u;
        float best_fg_d = 0.0;
        int2 best_fg_q = int2(px, py);

        bool found_st = false;
        uint best_st_dist2 = 0u;
        float best_st_d = 0.0;
        int2 best_st_q = int2(px, py);

        bool mv_p_loaded = false;
        float2 mv_p = float2(0.0, 0.0);

        for (int dy = -r; dy <= r; ++dy)
        {
            int qy = py + dy;
            if (qy < 0 || qy >= ih)
                continue;
            int qly = ly + dy;
            for (int dx = -r; dx <= r; ++dx)
            {
                if (dx == 0 && dy == 0)
                    continue;
                int qx = px + dx;
                if (qx < 0 || qx >= iw)
                    continue;
                int qlx = lx + dx;
                uint cand_dist2 = uint(dx * dx) * wx2 + uint(dy * dy) * wy2;
                // 预读剪枝仅允许双槽均已命中时使用较远槽距离，避免误跳过有效静态候选。
                if (found_fg && found_st && cand_dist2 > max(best_fg_dist2, best_st_dist2))
                    continue;
                float d_q = s_depth[qly][qlx];
                if (!is_finite_f32(d_q) || d_q <= 0.0)
                    continue;

                bool q_is_fg = (s_fg[qly][qlx] != 0u);
                if (q_is_fg)
                {
                    if (found_fg &&
                        (cand_dist2 > best_fg_dist2 ||
                         (cand_dist2 == best_fg_dist2 && !(d_q > best_fg_d))))
                        continue;
                }
                else
                {
                    if (found_st &&
                        (cand_dist2 > best_st_dist2 ||
                         (cand_dist2 == best_st_dist2 && !(d_q > best_st_d))))
                        continue;
                }

                float cand_rel_jump = q_is_fg ? min_rel_jump : eff_static_rel_jump;
                bool jump_ok = true;
                if (p_valid)
                {
                    float jump = d_q - d_p;
                    float dist = sqrt(float(dx * dx + dy * dy));
                    float rel_thresh = max(d_q, 1e-6) * cand_rel_jump;
                    float slope_thresh = bg_step_p * dist * slope_margin;
                    jump_ok = (jump > max(rel_thresh, slope_thresh));
                }
                if (!jump_ok)
                {
                    // 2027-01-02（CO-VEL3C-V4-FG-CODEPTH）：严格 d_q > d_p 与乘法 0.25，
                    // 与 NgxDlssG.h 中 kDilate3cCoDepth* 常量严格一致（禁 fdiv）。
                    int adx_cd = dx >= 0 ? dx : -dx;
                    int ady_cd = dy >= 0 ? dy : -dy;
                    bool codepth_ok = false;
                    if (q_is_fg && p_valid && d_p > 0.0 && d_q > d_p &&
                        adx_cd <= 2 && ady_cd <= 2 &&
                        (d_q - d_p) <= max(d_q, 1e-6) * 0.25 &&
                        scale_valid)
                    {
                        if (!mv_p_loaded)
                        {
                            mv_p = in_mv.Load(int3(px, py, 0));
                            mv_p_loaded = true;
                        }
                        float2 mv_q = in_mv.Load(int3(qx, qy, 0));
                        float2 dv = (mv_q - mv_p) * float2(mv_to_disp_x, mv_to_disp_y);
                        float v_sq = dv.x * dv.x + dv.y * dv.y;
                        bool mv_ok = is_finite_f32(mv_p.x) && is_finite_f32(mv_p.y) &&
                                     is_finite_f32(mv_q.x) && is_finite_f32(mv_q.y) &&
                                     is_finite_f32(dv.x) && is_finite_f32(dv.y) &&
                                     is_finite_f32(v_sq);
                        codepth_ok = mv_ok && (v_sq >= 400.0);
                    }
                    if (!codepth_ok)
                        continue;
                }

                bool is_boundary = false;
                if (q_is_fg)
                {
                    for (int ny = -1; ny <= 1 && !is_boundary; ++ny)
                    {
                        int nby = qy + ny;
                        if (nby < 0 || nby >= ih)
                            continue;
                        for (int nx = -1; nx <= 1; ++nx)
                        {
                            if (nx == 0 && ny == 0)
                                continue;
                            int nbx = qx + nx;
                            if (nbx < 0 || nbx >= iw)
                                continue;
                            if (s_fg[qly + ny][qlx + nx] == 0u)
                            {
                                is_boundary = true;
                                break;
                            }
                        }
                    }
                }
                else
                {
                    float static_thresh_q = max(d_q, 1e-6) * eff_static_rel_jump;
                    for (int ny = -1; ny <= 1 && !is_boundary; ++ny)
                    {
                        int nby = qy + ny;
                        if (nby < 0 || nby >= ih)
                            continue;
                        for (int nx = -1; nx <= 1; ++nx)
                        {
                            if (nx == 0 && ny == 0)
                                continue;
                            int nbx = qx + nx;
                            if (nbx < 0 || nbx >= iw)
                                continue;
                            float d_nb = s_depth[qly + ny][qlx + nx];
                            if (is_finite_f32(d_nb) && (d_q - d_nb) > static_thresh_q)
                            {
                                is_boundary = true;
                                break;
                            }
                        }
                    }
                }
                if (!is_boundary)
                    continue;

                bool occluded = false;
                int adx = dx >= 0 ? dx : -dx;
                int ady = dy >= 0 ? dy : -dy;
                int steps = adx > ady ? adx : ady;
                if (steps > 1)
                {
                    for (int k = 1; k < steps; ++k)
                    {
                        int ox = sym_round_div(k, dx, steps);
                        int oy = sym_round_div(k, dy, steps);
                        float d_m = s_depth[ly + oy][lx + ox];
                        if (is_finite_f32(d_m) && (d_m - d_q) > max(d_m, 1e-6) * min_rel_jump)
                        {
                            occluded = true;
                            break;
                        }
                    }
                }
                if (occluded)
                    continue;

                if (q_is_fg)
                {
                    found_fg = true;
                    best_fg_dist2 = cand_dist2;
                    best_fg_d = d_q;
                    best_fg_q = int2(qx, qy);
                }
                else
                {
                    found_st = true;
                    best_st_dist2 = cand_dist2;
                    best_st_d = d_q;
                    best_st_q = int2(qx, qy);
                }
            }
        }

        if (found_fg || found_st)
        {
            write_dilate_3c_result(id.xy, px, py, d_p, mv_p_loaded, mv_p,
                                   found_fg, best_fg_d, best_fg_q,
                                   found_st, best_st_d, best_st_q,
                                   r, w, h, eff_deadzone, eff_half_scale);
        }
        else
        {
            out_depth[id.xy] = d_p;
            out_mv[id.xy] = mv_p_loaded ? mv_p : in_mv.Load(int3(px, py, 0));
        }
    }
    else
    {
        if (id.x >= w || id.y >= h)
            return;

        int px = int(id.x);
        int py = int(id.y);
        float d_p = in_depth.Load(int3(px, py, 0));

        if (load_fg_raw(px, py, ih))
        {
            out_depth[id.xy] = d_p;
            out_mv[id.xy] = in_mv.Load(int3(px, py, 0));
            return;
        }

        bool p_valid = is_finite_f32(d_p);
        float bg_step_p = 0.0;
        if (p_valid)
        {
            float step_x = 0.0;
            bool vx0 = false;
            float sx0 = 0.0;
            if (px - 1 >= 0 && !load_fg_raw(px - 1, py, ih))
            {
                float d_nb = in_depth.Load(int3(px - 1, py, 0));
                if (is_finite_f32(d_nb) &&
                    !((d_nb - d_p) > max(d_nb, 1e-6) * eff_static_rel_jump))
                {
                    vx0 = true;
                    sx0 = abs(d_nb - d_p);
                }
            }
            bool vx1 = false;
            float sx1 = 0.0;
            if (px + 1 < iw && !load_fg_raw(px + 1, py, ih))
            {
                float d_nb = in_depth.Load(int3(px + 1, py, 0));
                if (is_finite_f32(d_nb) &&
                    !((d_nb - d_p) > max(d_nb, 1e-6) * eff_static_rel_jump))
                {
                    vx1 = true;
                    sx1 = abs(d_nb - d_p);
                }
            }
            step_x = (vx0 && vx1) ? min(sx0, sx1) : (vx0 ? sx0 : (vx1 ? sx1 : 0.0));

            float step_y = 0.0;
            bool vy0 = false;
            float sy0 = 0.0;
            if (py - 1 >= 0 && !load_fg_raw(px, py - 1, ih))
            {
                float d_nb = in_depth.Load(int3(px, py - 1, 0));
                if (is_finite_f32(d_nb) &&
                    !((d_nb - d_p) > max(d_nb, 1e-6) * eff_static_rel_jump))
                {
                    vy0 = true;
                    sy0 = abs(d_nb - d_p);
                }
            }
            bool vy1 = false;
            float sy1 = 0.0;
            if (py + 1 < ih && !load_fg_raw(px, py + 1, ih))
            {
                float d_nb = in_depth.Load(int3(px, py + 1, 0));
                if (is_finite_f32(d_nb) &&
                    !((d_nb - d_p) > max(d_nb, 1e-6) * eff_static_rel_jump))
                {
                    vy1 = true;
                    sy1 = abs(d_nb - d_p);
                }
            }
            step_y = (vy0 && vy1) ? min(sy0, sy1) : (vy0 ? sy0 : (vy1 ? sy1 : 0.0));
            bg_step_p = max(step_x, step_y);
        }

        bool found_fg = false;
        uint best_fg_dist2 = 0u;
        float best_fg_d = 0.0;
        int2 best_fg_q = int2(px, py);

        bool found_st = false;
        uint best_st_dist2 = 0u;
        float best_st_d = 0.0;
        int2 best_st_q = int2(px, py);

        bool mv_p_loaded = false;
        float2 mv_p = float2(0.0, 0.0);

        for (int dy = -r; dy <= r; ++dy)
        {
            int qy = py + dy;
            if (qy < 0 || qy >= ih)
                continue;
            for (int dx = -r; dx <= r; ++dx)
            {
                if (dx == 0 && dy == 0)
                    continue;
                int qx = px + dx;
                if (qx < 0 || qx >= iw)
                    continue;
                uint cand_dist2 = uint(dx * dx) * wx2 + uint(dy * dy) * wy2;
                // 预读剪枝仅允许双槽均已命中时使用较远槽距离，避免误跳过有效静态候选。
                if (found_fg && found_st && cand_dist2 > max(best_fg_dist2, best_st_dist2))
                    continue;
                float d_q = in_depth.Load(int3(qx, qy, 0));
                if (!is_finite_f32(d_q) || d_q <= 0.0)
                    continue;

                bool q_is_fg = load_fg_raw(qx, qy, ih);
                if (q_is_fg)
                {
                    if (found_fg &&
                        (cand_dist2 > best_fg_dist2 ||
                         (cand_dist2 == best_fg_dist2 && !(d_q > best_fg_d))))
                        continue;
                }
                else
                {
                    if (found_st &&
                        (cand_dist2 > best_st_dist2 ||
                         (cand_dist2 == best_st_dist2 && !(d_q > best_st_d))))
                        continue;
                }

                float cand_rel_jump = q_is_fg ? min_rel_jump : eff_static_rel_jump;
                bool jump_ok = true;
                if (p_valid)
                {
                    float jump = d_q - d_p;
                    float dist = sqrt(float(dx * dx + dy * dy));
                    float rel_thresh = max(d_q, 1e-6) * cand_rel_jump;
                    float slope_thresh = bg_step_p * dist * slope_margin;
                    jump_ok = (jump > max(rel_thresh, slope_thresh));
                }
                if (!jump_ok)
                {
                    // 2027-01-02（CO-VEL3C-V4-FG-CODEPTH）：严格 d_q > d_p 与乘法 0.25，
                    // 与 NgxDlssG.h 中 kDilate3cCoDepth* 常量严格一致（禁 fdiv）。
                    int adx_cd = dx >= 0 ? dx : -dx;
                    int ady_cd = dy >= 0 ? dy : -dy;
                    bool codepth_ok = false;
                    if (q_is_fg && p_valid && d_p > 0.0 && d_q > d_p &&
                        adx_cd <= 2 && ady_cd <= 2 &&
                        (d_q - d_p) <= max(d_q, 1e-6) * 0.25 &&
                        scale_valid)
                    {
                        if (!mv_p_loaded)
                        {
                            mv_p = in_mv.Load(int3(px, py, 0));
                            mv_p_loaded = true;
                        }
                        float2 mv_q = in_mv.Load(int3(qx, qy, 0));
                        float2 dv = (mv_q - mv_p) * float2(mv_to_disp_x, mv_to_disp_y);
                        float v_sq = dv.x * dv.x + dv.y * dv.y;
                        bool mv_ok = is_finite_f32(mv_p.x) && is_finite_f32(mv_p.y) &&
                                     is_finite_f32(mv_q.x) && is_finite_f32(mv_q.y) &&
                                     is_finite_f32(dv.x) && is_finite_f32(dv.y) &&
                                     is_finite_f32(v_sq);
                        codepth_ok = mv_ok && (v_sq >= 400.0);
                    }
                    if (!codepth_ok)
                        continue;
                }

                bool is_boundary = false;
                if (q_is_fg)
                {
                    for (int ny = -1; ny <= 1 && !is_boundary; ++ny)
                    {
                        int nby = qy + ny;
                        if (nby < 0 || nby >= ih)
                            continue;
                        for (int nx = -1; nx <= 1; ++nx)
                        {
                            if (nx == 0 && ny == 0)
                                continue;
                            int nbx = qx + nx;
                            if (nbx < 0 || nbx >= iw)
                                continue;
                            if (!load_fg_raw(nbx, nby, ih))
                            {
                                is_boundary = true;
                                break;
                            }
                        }
                    }
                }
                else
                {
                    float static_thresh_q = max(d_q, 1e-6) * eff_static_rel_jump;
                    for (int ny = -1; ny <= 1 && !is_boundary; ++ny)
                    {
                        int nby = qy + ny;
                        if (nby < 0 || nby >= ih)
                            continue;
                        for (int nx = -1; nx <= 1; ++nx)
                        {
                            if (nx == 0 && ny == 0)
                                continue;
                            int nbx = qx + nx;
                            if (nbx < 0 || nbx >= iw)
                                continue;
                            float d_nb = in_depth.Load(int3(nbx, nby, 0));
                            if (is_finite_f32(d_nb) && (d_q - d_nb) > static_thresh_q)
                            {
                                is_boundary = true;
                                break;
                            }
                        }
                    }
                }
                if (!is_boundary)
                    continue;

                bool occluded = false;
                int adx = dx >= 0 ? dx : -dx;
                int ady = dy >= 0 ? dy : -dy;
                int steps = adx > ady ? adx : ady;
                if (steps > 1)
                {
                    for (int k = 1; k < steps; ++k)
                    {
                        int ox = sym_round_div(k, dx, steps);
                        int oy = sym_round_div(k, dy, steps);
                        float d_m = in_depth.Load(int3(px + ox, py + oy, 0));
                        if (is_finite_f32(d_m) && (d_m - d_q) > max(d_m, 1e-6) * min_rel_jump)
                        {
                            occluded = true;
                            break;
                        }
                    }
                }
                if (occluded)
                    continue;

                if (q_is_fg)
                {
                    found_fg = true;
                    best_fg_dist2 = cand_dist2;
                    best_fg_d = d_q;
                    best_fg_q = int2(qx, qy);
                }
                else
                {
                    found_st = true;
                    best_st_dist2 = cand_dist2;
                    best_st_d = d_q;
                    best_st_q = int2(qx, qy);
                }
            }
        }

        if (found_fg || found_st)
        {
            write_dilate_3c_result(id.xy, px, py, d_p, mv_p_loaded, mv_p,
                                   found_fg, best_fg_d, best_fg_q,
                                   found_st, best_st_d, best_st_q,
                                   r, w, h, eff_deadzone, eff_half_scale);
        }
        else
        {
            out_depth[id.xy] = d_p;
            out_mv[id.xy] = mv_p_loaded ? mv_p : in_mv.Load(int3(px, py, 0));
        }
    }
}
)";

// 2027-01-01（DLSS-G 3c 固定半径特化）：
//   仅支持宏 DILATE_FIXED_R ∈ [1,8] 的固定半径特化 CS；语义逐位对齐 kDilateMvVel3cHlsl 的 r<=8 路径
//   （RTX 4070 SUPER 离线三档分辨率 × 6 场景 26 项全净收益、逐位 0 diff）。
//   为什么独立新增而不改原 kDilateMvVel3cHlsl：原版保留作 r>8 直采、特化失败 fail-open 回退与历史基线；
//   不采用动态半径改写（快退场景会回退 +7.88%）、不加入 tile 速度包围盒早退（平移/密集场景会回退）且不强制 [unroll]。
// 2027-01-02（零语义性能优化）：
//   合入 5 项严格逐位等价优化（不含负收益的相对偏移移位打包）：
//   1) s_any_cand 存 2-bit 候选类型掩码（bit0=前景，bit1=静态），未用槽置 0u、已用槽置 0xFFFFFFFFu，
//      统一外层与预读剪枝条件为 max(best_fg_dist2, best_st_dist2)；
//   2) write_dilate_3c_result 用 [loop] 2 次迭代合并双份内联 eval_dilate_3c_adopt 以降低寄存器压力；
//   3) 早退后才使用的 wx2/wy2/scale_valid 下沉至早退之后，eff_deadzone/eff_half_scale 下沉至写回函数内；
//   4) 移除搜索循环内 mv_p_loaded/mv_p 寄存器，仅在罕见共深度分支及写回/回退处局部读取中心 MV；
//   5) !has_fg_cand 纯静态 tile 走无前景/无共深度分支的极简静态搜索循环（保持未打包 int2 best_st_q 与精确并列规则）。
//   离线 D3D11 基准（r=6）：dcl_temps 24 -> 19，字节码 26,732 -> 26,664 B，全场景逐位 0 diff。
inline constexpr char kDilateMvVel3cSpecHlsl[] = R"(
cbuffer DilateMv3cParams : register(b0)
{
    int radius;
    float min_rel_jump;
    float slope_margin;
    uint dist_wx2;
    uint dist_wy2;
    float static_rel_jump;
    float mv_to_disp_x;
    float mv_to_disp_y;
    uint display_w;
    uint display_h;
    float vel_deadzone_px;
    float vel_half_scale;
};

Texture2D<float> in_depth : register(t0);
Texture2D<float2> in_mv : register(t1);
Texture2D<float4> in_motion_raw : register(t2);
RWTexture2D<float2> out_mv : register(u0);
RWTexture2D<float> out_depth : register(u1);

bool is_finite_f32(float v)
{
    return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

bool load_fg_raw(int x, int y, int ih)
{
    return in_motion_raw.Load(int3(x, ih - 1 - y, 0)).b > 0.5;
}

// 2026-12-29（§43 3b）：对称整数取整。
int sym_round_div(int k, int d, int steps)
{
    if (steps <= 0)
        return 0;
    int abs_d = d >= 0 ? d : -d;
    int mag = (2 * k * abs_d + steps) / (2 * steps);
    return d >= 0 ? mag : -mag;
}

// 2026-12-29（§43 3c）：将显示像素保护宽度换算为单轴输入像素半径。
// 入参口径：调用方通常传入 <=0 或 >=1 的整数显示像素宽度（max(1, ceil(eff_half_scale * v))）；
// 若传入 (0, 1) 或小数宽度，统一按最小 1 显示像素 / ceil 向上取整兜底。
uint compute_dilate_3c_axis_radius(float width_disp_f, uint max_r, uint render_dim, uint display_dim)
{
    if (max_r == 0u)
        return 0u;
    if (render_dim == 0u || display_dim == 0u || !is_finite_f32(width_disp_f))
        return max_r;
    if (width_disp_f <= 0.0)
        return 0u;
    if (!(width_disp_f < 4294967296.0))
        return max_r;

    if (max_r <= 16u && render_dim <= 65535u && display_dim <= 65535u)
    {
        uint max_disp_needed = (max_r * display_dim + render_dim - 1u) / render_dim;
        if (!(width_disp_f < float(max_disp_needed)))
            return max_r;
        uint w_px = (width_disp_f < 1.0) ? 1u : uint(ceil(width_disp_f));
        uint r_axis = (w_px * render_dim + display_dim - 1u) / display_dim;
        return clamp(r_axis, 1u, max_r);
    }

    float max_disp_needed_f = ceil(float(max_r) * float(display_dim) / float(render_dim));
    if (!is_finite_f32(max_disp_needed_f) || !(width_disp_f < max_disp_needed_f))
        return max_r;
    float w_px_f = (width_disp_f < 1.0) ? 1.0 : ceil(width_disp_f);
    float r_axis_f = ceil(w_px_f * float(render_dim) / float(display_dim));
    if (!is_finite_f32(r_axis_f) || r_axis_f <= 1.0)
        return 1u;
    if (!(r_axis_f < 4294967296.0) || !(r_axis_f < float(max_r)))
        return max_r;
    return clamp(uint(r_axis_f), 1u, max_r);
}

// 2026-12-29（§43 3c）：选点后各向同性相对速度门控（LDS 与直采双分支共用，保证行为严格对称）。
// 2027-01-02（CO-VEL3C-V4-FG-CODEPTH）：拆分 eval_dilate_3c_adopt 供双槽前景优先/回退静态共用。
// vel_deadzone_px == 0.0 表示关闭死区；v == 0.0 仍会经过 max(1.0, ceil(0.0)) 保留最小 1 显示像素。
bool eval_dilate_3c_adopt(int px, int py, int2 best_q, float2 mv_p, float2 mv_q,
                          int r, uint w, uint h, float eff_deadzone, float eff_half_scale)
{
    bool scale_valid = is_finite_f32(mv_to_disp_x) && is_finite_f32(mv_to_disp_y) &&
                       abs(mv_to_disp_x) > 0.0 && abs(mv_to_disp_y) > 0.0;
    bool mv_valid = false;
    float v_sq = 0.0;
    if (scale_valid)
    {
        float2 dv = (mv_q - mv_p) * float2(mv_to_disp_x, mv_to_disp_y);
        v_sq = dv.x * dv.x + dv.y * dv.y;
        mv_valid = is_finite_f32(mv_p.x) && is_finite_f32(mv_p.y) &&
                   is_finite_f32(mv_q.x) && is_finite_f32(mv_q.y) &&
                   is_finite_f32(dv.x) && is_finite_f32(dv.y) &&
                   is_finite_f32(v_sq);
    }

    if (!mv_valid)
        return true;

    float v = sqrt(v_sq);
    if (v < eff_deadzone)
        return false;

    float width_disp_f = max(1.0, ceil(eff_half_scale * v));
    uint rx = compute_dilate_3c_axis_radius(width_disp_f, uint(r), w, display_w);
    uint ry = compute_dilate_3c_axis_radius(width_disp_f, uint(r), h, display_h);
    uint adx_q = uint(best_q.x >= px ? (best_q.x - px) : (px - best_q.x));
    uint ady_q = uint(best_q.y >= py ? (best_q.y - py) : (py - best_q.y));
    return (adx_q <= rx && ady_q <= ry);
}

void write_dilate_3c_result(uint2 out_xy, int px, int py, float d_p,
                            bool found_fg, float best_fg_d, int2 best_fg_q,
                            bool found_st, float best_st_d, int2 best_st_q,
                            int r, uint w, uint h)
{
    float2 mv_p = in_mv.Load(int3(px, py, 0));
    // vel_deadzone_px == 0.0 表示关闭死区（v == 0 仍保留最小 1 显示像素）；仅非有限或负值回退 2.0。
    float eff_deadzone = (is_finite_f32(vel_deadzone_px) && vel_deadzone_px >= 0.0)
                             ? vel_deadzone_px
                             : 2.0;
    float eff_half_scale = (is_finite_f32(vel_half_scale) && vel_half_scale > 0.0)
                               ? vel_half_scale
                               : 0.5;
    [loop]
    for (int slot = 0; slot < 2; ++slot)
    {
        bool slot_found = (slot == 0) ? found_fg : found_st;
        if (!slot_found)
            continue;
        int2 slot_q = (slot == 0) ? best_fg_q : best_st_q;
        float slot_d = (slot == 0) ? best_fg_d : best_st_d;
        float2 mv_q = in_mv.Load(int3(slot_q, 0));
        if (eval_dilate_3c_adopt(px, py, slot_q, mv_p, mv_q, r, w, h,
                                 eff_deadzone, eff_half_scale))
        {
            out_depth[out_xy] = slot_d;
            out_mv[out_xy] = mv_q;
            return;
        }
    }
    out_depth[out_xy] = d_p;
    out_mv[out_xy] = mv_p;
}

#ifndef DILATE_FIXED_R
#error "DILATE_FIXED_R must be in 1..8"
#endif
#if DILATE_FIXED_R < 1 || DILATE_FIXED_R > 8
#error "DILATE_FIXED_R must be in 1..8"
#endif
#ifdef DILATE_SPAN
#undef DILATE_SPAN
#endif
#define DILATE_SPAN (10 + 2 * DILATE_FIXED_R)

groupshared float s_depth[DILATE_SPAN][DILATE_SPAN];
groupshared uint s_fg[DILATE_SPAN][DILATE_SPAN];
groupshared uint s_any_fg;
groupshared uint s_min_d_bits;
groupshared uint s_max_d_bits;
groupshared uint s_any_core_bg;
groupshared uint s_any_cand;
groupshared uint s_cand_row[DILATE_SPAN];

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID,
          uint3 gid : SV_GroupID,
          uint3 gtid : SV_GroupThreadID,
          uint gidx : SV_GroupIndex)
{
    uint w = 0;
    uint h = 0;
    out_mv.GetDimensions(w, h);
    int iw = int(w);
    int ih = int(h);
    const int r = DILATE_FIXED_R;
    const int halo = DILATE_FIXED_R + 1;
    const int span = DILATE_SPAN;

    float eff_static_rel_jump = (is_finite_f32(static_rel_jump) && static_rel_jump >= 0.0)
                                    ? static_rel_jump
                                    : 0.15;

    if (gidx == 0u)
    {
        s_any_fg = 0u;
        s_min_d_bits = 0x7F800000u;
        s_max_d_bits = 0u;
        s_any_core_bg = 0u;
        s_any_cand = 0u;
    }
    if (gidx < uint(DILATE_SPAN))
    {
        s_cand_row[gidx] = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    int total = span * span;
    int base_x = int(gid.x * 8u) - halo;
    int base_y = int(gid.y * 8u) - halo;

    uint l_any_fg = 0u;
    uint l_min_d_bits = 0x7F800000u;
    uint l_max_d_bits = 0u;
    uint l_core_bg = 0u;

    for (int i = int(gidx); i < total; i += 64)
    {
        int ty = i / span;
        int tx = i - ty * span;
        int gx = base_x + tx;
        int gy = base_y + ty;
        if (gx >= 0 && gx < iw && gy >= 0 && gy < ih)
        {
            float d = in_depth.Load(int3(gx, gy, 0));
            uint fg = load_fg_raw(gx, gy, ih) ? 1u : 0u;
            s_depth[ty][tx] = d;
            s_fg[ty][tx] = fg;
            if (fg != 0u || !is_finite_f32(d) || d < 0.0)
            {
                l_any_fg = 1u;
            }
            else
            {
                uint db = (d <= 0.0) ? 0u : asuint(d);
                l_min_d_bits = min(l_min_d_bits, db);
                l_max_d_bits = max(l_max_d_bits, db);
            }
            if (fg == 0u && tx >= halo && tx < halo + 8 && ty >= halo && ty < halo + 8)
            {
                l_core_bg = 1u;
            }
        }
        else
        {
            s_depth[ty][tx] = 0.0;
            s_fg[ty][tx] = 0u;
        }
    }
    if (l_any_fg != 0u)
    {
        InterlockedOr(s_any_fg, 1u);
    }
    else if (l_min_d_bits != 0x7F800000u)
    {
        InterlockedMin(s_min_d_bits, l_min_d_bits);
        InterlockedMax(s_max_d_bits, l_max_d_bits);
    }
    if (l_core_bg != 0u)
    {
        InterlockedOr(s_any_core_bg, 1u);
    }
    GroupMemoryBarrierWithGroupSync();

    bool inside = id.x < w && id.y < h;
    int px = int(id.x);
    int py = int(id.y);
    int lx = int(gtid.x) + halo;
    int ly = int(gtid.y) + halo;
    float d_p = s_depth[ly][lx];

    float tile_min_d = (s_min_d_bits == 0x7F800000u) ? 0.0 : asfloat(s_min_d_bits);
    float tile_max_d = asfloat(s_max_d_bits);
    bool skip = s_any_core_bg == 0u ||
                (s_any_fg == 0u &&
                 (tile_max_d <= 0.0 || tile_max_d <= tile_min_d ||
                  (tile_max_d - tile_min_d) < max(tile_max_d, 1e-6) * (eff_static_rel_jump * 0.999)));

    if (!skip)
    {
        int side = span - 2;
        uint l_cand_kind = 0u;
        for (int j = int(gidx); j < side * side; j += 64)
        {
            int qly = j / side + 1;
            int qlx = j % side + 1;
            int qx = base_x + qlx;
            int qy = base_y + qly;
            if (qx < 0 || qy < 0 || qx >= iw || qy >= ih)
                continue;
            float d_q = s_depth[qly][qlx];
            if (!is_finite_f32(d_q) || d_q <= 0.0)
                continue;
            bool q_is_fg = s_fg[qly][qlx] != 0u;
            bool is_boundary = false;
            if (q_is_fg)
            {
                for (int ny = -1; ny <= 1 && !is_boundary; ++ny)
                {
                    int nby = qy + ny;
                    if (nby < 0 || nby >= ih)
                        continue;
                    for (int nx = -1; nx <= 1; ++nx)
                    {
                        if (nx == 0 && ny == 0)
                            continue;
                        int nbx = qx + nx;
                        if (nbx < 0 || nbx >= iw)
                            continue;
                        if (s_fg[qly + ny][qlx + nx] == 0u)
                        {
                            is_boundary = true;
                            break;
                        }
                    }
                }
            }
            else
            {
                float static_thresh_q = max(d_q, 1e-6) * eff_static_rel_jump;
                for (int ny = -1; ny <= 1 && !is_boundary; ++ny)
                {
                    int nby = qy + ny;
                    if (nby < 0 || nby >= ih)
                        continue;
                    for (int nx = -1; nx <= 1; ++nx)
                    {
                        if (nx == 0 && ny == 0)
                            continue;
                        int nbx = qx + nx;
                        if (nbx < 0 || nbx >= iw)
                            continue;
                        float d_nb = s_depth[qly + ny][qlx + nx];
                        if (is_finite_f32(d_nb) && (d_q - d_nb) > static_thresh_q)
                        {
                            is_boundary = true;
                            break;
                        }
                    }
                }
            }
            if (is_boundary)
            {
                InterlockedOr(s_cand_row[qly], 1u << qlx);
                l_cand_kind |= q_is_fg ? 1u : 2u;
            }
        }
        if (l_cand_kind != 0u)
        {
            InterlockedOr(s_any_cand, l_cand_kind);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (!inside)
        return;
    skip = skip || s_any_cand == 0u;
    if (skip || s_fg[ly][lx] != 0u)
    {
        out_depth[id.xy] = d_p;
        out_mv[id.xy] = in_mv.Load(int3(px, py, 0));
        return;
    }

    bool p_valid = is_finite_f32(d_p);
    float bg_step_p = 0.0;
    if (p_valid)
    {
        float step_x = 0.0;
        bool vx0 = false;
        float sx0 = 0.0;
        if (px - 1 >= 0 && s_fg[ly][lx - 1] == 0u)
        {
            float d_nb = s_depth[ly][lx - 1];
            if (is_finite_f32(d_nb) &&
                !((d_nb - d_p) > max(d_nb, 1e-6) * eff_static_rel_jump))
            {
                vx0 = true;
                sx0 = abs(d_nb - d_p);
            }
        }
        bool vx1 = false;
        float sx1 = 0.0;
        if (px + 1 < iw && s_fg[ly][lx + 1] == 0u)
        {
            float d_nb = s_depth[ly][lx + 1];
            if (is_finite_f32(d_nb) &&
                !((d_nb - d_p) > max(d_nb, 1e-6) * eff_static_rel_jump))
            {
                vx1 = true;
                sx1 = abs(d_nb - d_p);
            }
        }
        step_x = (vx0 && vx1) ? min(sx0, sx1) : (vx0 ? sx0 : (vx1 ? sx1 : 0.0));

        float step_y = 0.0;
        bool vy0 = false;
        float sy0 = 0.0;
        if (py - 1 >= 0 && s_fg[ly - 1][lx] == 0u)
        {
            float d_nb = s_depth[ly - 1][lx];
            if (is_finite_f32(d_nb) &&
                !((d_nb - d_p) > max(d_nb, 1e-6) * eff_static_rel_jump))
            {
                vy0 = true;
                sy0 = abs(d_nb - d_p);
            }
        }
        bool vy1 = false;
        float sy1 = 0.0;
        if (py + 1 < ih && s_fg[ly + 1][lx] == 0u)
        {
            float d_nb = s_depth[ly + 1][lx];
            if (is_finite_f32(d_nb) &&
                !((d_nb - d_p) > max(d_nb, 1e-6) * eff_static_rel_jump))
            {
                vy1 = true;
                sy1 = abs(d_nb - d_p);
            }
        }
        step_y = (vy0 && vy1) ? min(sy0, sy1) : (vy0 ? sy0 : (vy1 ? sy1 : 0.0));
        bg_step_p = max(step_x, step_y);
    }

    bool has_fg_cand = (s_any_cand & 1u) != 0u;
    bool has_st_cand = (s_any_cand & 2u) != 0u;
    uint best_fg_dist2 = has_fg_cand ? 0xFFFFFFFFu : 0u;
    float best_fg_d = 0.0;
    int2 best_fg_q = int2(px, py);

    uint best_st_dist2 = has_st_cand ? 0xFFFFFFFFu : 0u;
    float best_st_d = 0.0;
    int2 best_st_q = int2(px, py);

    uint wx2 = clamp(dist_wx2 == 0u ? 1u : dist_wx2, 1u, 4194304u);
    uint wy2 = clamp(dist_wy2 == 0u ? 1u : dist_wy2, 1u, 4194304u);
    bool scale_valid = is_finite_f32(mv_to_disp_x) && is_finite_f32(mv_to_disp_y) &&
                       abs(mv_to_disp_x) > 0.0 && abs(mv_to_disp_y) > 0.0;

    if (!has_fg_cand)
    {
        for (int ad = 0; ad <= r; ++ad)
        {
            if (uint(ad * ad) * wy2 > best_st_dist2)
                break;
            for (int sign_idx = 0; sign_idx <= (ad != 0 ? 1 : 0); ++sign_idx)
            {
                int dy = sign_idx == 0 ? -ad : ad;
                int qy = py + dy;
                if (qy < 0 || qy >= ih)
                    continue;
                int qly = ly + dy;
                uint row = (s_cand_row[qly] >> (lx - r)) & ((1u << (2 * r + 1)) - 1u);
                if (dy == 0)
                    row &= ~(1u << r);
                while (row != 0u)
                {
                    int dx = int(firstbitlow(row)) - r;
                    row &= row - 1u;
                    int qx = px + dx;
                    if (qx < 0 || qx >= iw)
                        continue;
                    uint cand_dist2 = uint(dx * dx) * wx2 + uint(dy * dy) * wy2;
                    if (cand_dist2 > best_st_dist2)
                        continue;
                    int qlx = lx + dx;
                    float d_q = s_depth[qly][qlx];
                    if (!is_finite_f32(d_q) || d_q <= 0.0)
                        continue;
                    if (cand_dist2 == best_st_dist2 &&
                        (d_q < best_st_d ||
                         (d_q == best_st_d &&
                          (qy > best_st_q.y || (qy == best_st_q.y && qx >= best_st_q.x)))))
                        continue;
                    if (p_valid)
                    {
                        float jump = d_q - d_p;
                        float dist = sqrt(float(dx * dx + dy * dy));
                        float rel_thresh = max(d_q, 1e-6) * eff_static_rel_jump;
                        float slope_thresh = bg_step_p * dist * slope_margin;
                        if (!(jump > max(rel_thresh, slope_thresh)))
                            continue;
                    }
                    bool occluded = false;
                    int adx = dx >= 0 ? dx : -dx;
                    int ady = dy >= 0 ? dy : -dy;
                    int steps = adx > ady ? adx : ady;
                    if (steps > 1)
                    {
                        for (int k = 1; k < steps; ++k)
                        {
                            int ox = sym_round_div(k, dx, steps);
                            int oy = sym_round_div(k, dy, steps);
                            float d_m = s_depth[ly + oy][lx + ox];
                            if (is_finite_f32(d_m) && (d_m - d_q) > max(d_m, 1e-6) * min_rel_jump)
                            {
                                occluded = true;
                                break;
                            }
                        }
                    }
                    if (occluded)
                        continue;
                    best_st_dist2 = cand_dist2;
                    best_st_d = d_q;
                    best_st_q = int2(qx, qy);
                }
            }
        }
    }
    else
    {
        for (int ad = 0; ad <= r; ++ad)
        {
            // 未用槽置 0u、已用槽置 0xFFFFFFFFu；max 覆盖双槽均命中或唯一可用槽已命中的剪枝。
            if (uint(ad * ad) * wy2 > max(best_fg_dist2, best_st_dist2))
                break;
            for (int sign_idx = 0; sign_idx <= (ad != 0 ? 1 : 0); ++sign_idx)
            {
                int dy = sign_idx == 0 ? -ad : ad;
                int qy = py + dy;
                if (qy < 0 || qy >= ih)
                    continue;
                int qly = ly + dy;
                uint row = (s_cand_row[qly] >> (lx - r)) & ((1u << (2 * r + 1)) - 1u);
                if (dy == 0)
                    row &= ~(1u << r);
                while (row != 0u)
                {
                    int dx = int(firstbitlow(row)) - r;
                    row &= row - 1u;
                    int qx = px + dx;
                    if (qx < 0 || qx >= iw)
                        continue;
                    int qlx = lx + dx;
                    uint cand_dist2 = uint(dx * dx) * wx2 + uint(dy * dy) * wy2;
                    if (cand_dist2 > max(best_fg_dist2, best_st_dist2))
                        continue;
                    float d_q = s_depth[qly][qlx];
                    if (!is_finite_f32(d_q) || d_q <= 0.0)
                        continue;

                    bool q_is_fg = has_fg_cand && (s_fg[qly][qlx] != 0u);
                    if (q_is_fg)
                    {
                        if (cand_dist2 > best_fg_dist2 ||
                            (cand_dist2 == best_fg_dist2 &&
                             (d_q < best_fg_d ||
                              (d_q == best_fg_d &&
                               (qy > best_fg_q.y || (qy == best_fg_q.y && qx >= best_fg_q.x))))))
                            continue;
                    }
                    else
                    {
                        if (cand_dist2 > best_st_dist2 ||
                            (cand_dist2 == best_st_dist2 &&
                             (d_q < best_st_d ||
                              (d_q == best_st_d &&
                               (qy > best_st_q.y || (qy == best_st_q.y && qx >= best_st_q.x))))))
                            continue;
                    }

                    float cand_rel_jump = q_is_fg ? min_rel_jump : eff_static_rel_jump;
                    bool jump_ok = true;
                    if (p_valid)
                    {
                        float jump = d_q - d_p;
                        float dist = sqrt(float(dx * dx + dy * dy));
                        float rel_thresh = max(d_q, 1e-6) * cand_rel_jump;
                        float slope_thresh = bg_step_p * dist * slope_margin;
                        jump_ok = (jump > max(rel_thresh, slope_thresh));
                    }
                    if (!jump_ok)
                    {
                        // 严格 d_q > d_p 与乘法 0.25，与 NgxDlssG.h 中 kDilate3cCoDepth* 常量严格一致（禁 fdiv）。
                        int adx_cd = dx >= 0 ? dx : -dx;
                        int ady_cd = dy >= 0 ? dy : -dy;
                        bool codepth_ok = false;
                        if (q_is_fg && p_valid && d_p > 0.0 && d_q > d_p &&
                            adx_cd <= 2 && ady_cd <= 2 &&
                            (d_q - d_p) <= max(d_q, 1e-6) * 0.25 &&
                            scale_valid)
                        {
                            float2 mv_p_cd = in_mv.Load(int3(px, py, 0));
                            float2 mv_q = in_mv.Load(int3(qx, qy, 0));
                            float2 dv = (mv_q - mv_p_cd) * float2(mv_to_disp_x, mv_to_disp_y);
                            float v_sq = dv.x * dv.x + dv.y * dv.y;
                            bool mv_ok = is_finite_f32(mv_p_cd.x) && is_finite_f32(mv_p_cd.y) &&
                                         is_finite_f32(mv_q.x) && is_finite_f32(mv_q.y) &&
                                         is_finite_f32(dv.x) && is_finite_f32(dv.y) &&
                                         is_finite_f32(v_sq);
                            codepth_ok = mv_ok && (v_sq >= 400.0);
                        }
                        if (!codepth_ok)
                            continue;
                    }

                    bool occluded = false;
                    int adx = dx >= 0 ? dx : -dx;
                    int ady = dy >= 0 ? dy : -dy;
                    int steps = adx > ady ? adx : ady;
                    if (steps > 1)
                    {
                        for (int k = 1; k < steps; ++k)
                        {
                            int ox = sym_round_div(k, dx, steps);
                            int oy = sym_round_div(k, dy, steps);
                            float d_m = s_depth[ly + oy][lx + ox];
                            if (is_finite_f32(d_m) && (d_m - d_q) > max(d_m, 1e-6) * min_rel_jump)
                            {
                                occluded = true;
                                break;
                            }
                        }
                    }
                    if (occluded)
                        continue;

                    if (q_is_fg)
                    {
                        best_fg_dist2 = cand_dist2;
                        best_fg_d = d_q;
                        best_fg_q = int2(qx, qy);
                    }
                    else
                    {
                        best_st_dist2 = cand_dist2;
                        best_st_d = d_q;
                        best_st_q = int2(qx, qy);
                    }
                }
            }
        }
    }

    bool found_fg = has_fg_cand && (best_fg_dist2 != 0xFFFFFFFFu);
    bool found_st = has_st_cand && (best_st_dist2 != 0xFFFFFFFFu);
    if (found_fg || found_st)
    {
        write_dilate_3c_result(id.xy, px, py, d_p,
                               found_fg, best_fg_d, best_fg_q,
                               found_st, best_st_d, best_st_q,
                               r, w, h);
    }
    else
    {
        out_depth[id.xy] = d_p;
        out_mv[id.xy] = in_mv.Load(int3(px, py, 0));
    }
}
)";

// 2027-01-02（CO-TRANS-OUTLINE-MV-01）：半透明布料/飘带反面描边 MV 源头单 pass 修复着色器。
// 零常量缓冲，固定 r=2、rel ∈ [-0.05, 0.25]；仅当像素 p 满足 !fg_p && d_p > fz_p 且
// 邻域像素 q 满足 fg_q && d_q > fz_q 时才借用 q 的 MV，绝不从不透明像素或非正深度借值。
// 为什么 t2/t3 均按 ih - 1 - y 采样：raw_motion 与 frozen_depth 为原始底向上坐标，
// 而 t0/t1/u0 为已翻转顶向下坐标，需严格对齐以免上下镜像误判。
inline constexpr char kRepairTransOutlineMvHlsl[] = R"(
Texture2D<float> in_live_depth : register(t0);
Texture2D<float2> in_mv : register(t1);
Texture2D<float4> in_motion_raw : register(t2);
Texture2D<float> in_frozen_depth : register(t3);
RWTexture2D<float2> out_mv : register(u0);

bool is_finite_f32(float v)
{
    return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint w = 0;
    uint h = 0;
    out_mv.GetDimensions(w, h);
    if (id.x >= w || id.y >= h)
        return;

    int iw = int(w);
    int ih = int(h);
    int px = int(id.x);
    int py = int(id.y);
    int raw_py = ih - 1 - py;

    float2 mv_p = in_mv.Load(int3(px, py, 0));
    float d_p = in_live_depth.Load(int3(px, py, 0));
    float fz_p = in_frozen_depth.Load(int3(px, raw_py, 0));
    bool fg_p = in_motion_raw.Load(int3(px, raw_py, 0)).b > 0.5;

    if (fg_p || !is_finite_f32(d_p) || !is_finite_f32(fz_p) ||
        !(d_p > 0.0) || !(fz_p >= 0.0) || !(d_p > fz_p))
    {
        out_mv[id.xy] = mv_p;
        return;
    }

    bool found = false;
    uint best_dist2 = 0u;
    float best_d = 0.0;
    int2 best_q = int2(px, py);

    for (int dy = -2; dy <= 2; ++dy)
    {
        int qy = py + dy;
        if (qy < 0 || qy >= ih)
            continue;
        int raw_qy = ih - 1 - qy;
        for (int dx = -2; dx <= 2; ++dx)
        {
            if (dx == 0 && dy == 0)
                continue;
            int qx = px + dx;
            if (qx < 0 || qx >= iw)
                continue;
            if (!(in_motion_raw.Load(int3(qx, raw_qy, 0)).b > 0.5))
                continue;

            float d_q = in_live_depth.Load(int3(qx, qy, 0));
            float fz_q = in_frozen_depth.Load(int3(qx, raw_qy, 0));
            if (!is_finite_f32(d_q) || !is_finite_f32(fz_q) ||
                !(d_q > 0.0) || !(fz_q >= 0.0) || !(d_q > fz_q))
                continue;

            float rel = (d_q - d_p) / max(d_q, 1e-6);
            if (!(rel >= -0.05 && rel <= 0.25))
                continue;

            uint cand_dist2 = uint(dx * dx + dy * dy);
            if (!found ||
                cand_dist2 < best_dist2 ||
                (cand_dist2 == best_dist2 &&
                 (d_q > best_d ||
                  (d_q == best_d &&
                   (qy < best_q.y || (qy == best_q.y && qx < best_q.x))))))
            {
                found = true;
                best_dist2 = cand_dist2;
                best_d = d_q;
                best_q = int2(qx, qy);
            }
        }
    }

    out_mv[id.xy] = found ? in_mv.Load(int3(best_q, 0)) : mv_p;
}
)";

} // namespace ngx_dlssg
