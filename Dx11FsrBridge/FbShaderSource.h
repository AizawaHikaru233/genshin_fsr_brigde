#pragma once
// 本头只放 HLSL 源码字符串，供 FfxBackend.cpp（native 路径）与 NgxBackend.cpp（ngx 路径）共用。
// 未定义任何变体宏时，预处理展开结果与迁移前逐字节相同；改公式必须两边同时验证。
namespace ffx {

// 深度提取：out_depth[id.xy] = in_depth.Load(int3(id.xy,0)).x * g_depth_scale;   （b0.x）
// 来源：FfxBackend.cpp:458-471（原文逐字节迁出，含 R"( ... )" 两端的空行）
inline constexpr char g_depth_extract_hlsl[] = R"(
cbuffer DepthParams : register(b0)
{
    float g_depth_scale;
    float3 g_pad;
};
Texture2D<float4> in_depth : register(t0);
RWTexture2D<float> out_depth : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    out_depth[id.xy] = in_depth.Load(int3(id.xy, 0)).x * g_depth_scale;
}
)";

// motion 解码：float2 d = c.rg - 0.498039; float2 mv = -sign(d)*(4.0*d*d)*g_flip;
//              out_reactive[id.xy] = c.b;                                        （u1）
// 来源：FfxBackend.cpp:478-511（原文逐字节迁出，含 FFX_MOTION_RAW 变体宏）
inline constexpr char g_motion_decode_d11_hlsl[] = R"(
cbuffer MotionParams : register(b0)
{
    float g_flip; // XeSS/DLSS 定向——motion 方向翻转（XeSS-SR 约定 prev→curr，与 FSR 相反）
    float3 g_pad;
};
Texture2D<float4> in_mv : register(t0);
RWTexture2D<float2> out_mv : register(u0);
#if !defined(FFX_MOTION_NO_REACTIVE)
RWTexture2D<float> out_reactive : register(u1);
#endif
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    float4 c = in_mv.Load(int3(id.xy, 0));
    #if defined(FFX_MOTION_RAW)
    // 不解码变体：把通道按 R16G16 归一化运动矢量直接读出（只做方向翻转）。
    // 用途：验证/绕开"游戏 motion 是 R10G10B10A2 signed-in-unorm 平方编码"这一前提。
    // 历史缺陷：FfxMotionDecode 曾是**空开关**（g_decode_motion 除赋值外无任何读取点，
    // 平方解码无条件执行），日志却打 mv_decode=1，看起来像在生效。
    float2 mv = (c.rg * 2.0 - 1.0) * g_flip;
    #else
    float2 d = c.rg - 0.498039;
    float2 mv = -sign(d) * (4.0 * d * d) * g_flip;
    #endif
    out_mv[id.xy] = mv;
#if !defined(FFX_MOTION_NO_REACTIVE)
    out_reactive[id.xy] = c.b; // motion B 通道（bits 20..29）= reactive 源（历史第 62 轮实证）
#endif
}
)";

// 合并变体（2026-11-27）：深度提取 + motion 默认平方解码在一次派发里完成。
//   t0 = 游戏深度，t1 = 游戏 motion；u0 = 提取后的深度，u1 = 解码 motion，u2 = reactive（可选）。
//   b0 只有一份 cbuffer（原 DepthParams / MotionParams 合并）：x=depth_scale，y=flip。
//   2026-12-04：新增 FFX_MERGED_NO_REACTIVE 宏变体（默认 FbUseReactiveMask=0 时由
//   FfxBackend 选用），省略 u2 声明与整图写回，避免默认配置每帧白写一张 render 尺寸 UAV。
//   2026-12-19（XeSS 拖影与角色边缘抖动兼顾）：新增 FFX_MERGED_STENCIL_REACTIVE 宏变体，
//   额外绑定 t2 stencil（.g = stencil 字节）并改用双阈值速度门控：
//     · 无深度半透明羽翼/披风（(st & 4)==0）：smoothstep(0.0008, 0.0025, length(mv))；
//     · 不透明角色（(st & 4)!=0）：smoothstep(0.0045, 0.0120, length(mv))；
//   两者作为 out_reactive = c.b * mv_gate 输出，静止/待机保留完整时间抗锯齿，高速转动抑制拖影。
//   不定义该宏时产物与改动前逐字一致（NgxBackend 与开启 reactive 的 FbUpscale 非过滤变体共用）。
// 为什么只合并"默认解码"这一种：FfxMotionDecode=0（RAW）与 FfxMotionDeadzone=1
//   是诊断开关，命中时仍走上面两份字符串的两次派发 —— 合并变体只服务于生产默认路径，
//   这样诊断开关的行为与合并前逐位相同，不会被"顺手"改掉。
// ★ 公式同源（三处）：本字符串的 depth_scale 乘法、平方解码 `-sign(d)*(4.0*d*d)*g_flip`
//   与 reactive 取 `c.b`，必须与 g_depth_extract_hlsl / g_motion_decode_d11_hlsl 的对应行
//   逐字一致；改公式必须三处同时改并在两条后端都复测。
inline constexpr char g_depth_motion_merged_hlsl[] = R"(
cbuffer MergedParams : register(b0)
{
    float g_depth_scale;
    float g_flip;
    float2 g_pad;
};
Texture2D<float4> in_depth : register(t0);
Texture2D<float4> in_mv : register(t1);
#if defined(FFX_MERGED_STENCIL_REACTIVE)
Texture2D<uint2> in_stencil : register(t2);
#endif
#if defined(FFX_MERGED_PQ_DECODE)
Texture2D<float4> in_pq : register(t3);
#endif
RWTexture2D<float> out_depth : register(u0);
RWTexture2D<float2> out_mv : register(u1);
#if !defined(FFX_MERGED_NO_REACTIVE)
RWTexture2D<float> out_reactive : register(u2);
#endif
#if defined(FFX_MERGED_PQ_DECODE)
RWTexture2D<float4> out_lin : register(u3);
#endif
#if defined(WITH_DLSSG_FLIP)
// 2026-12-21（P3）：Depth/MV 预处理与 Y 轴翻转融合（与 kFlipDepthMvHlsl 等价）。
RWTexture2D<float>  out_depth_flip : register(u4);
RWTexture2D<float2> out_mv_flip    : register(u5);
#endif
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    float depth_val = in_depth.Load(int3(id.xy, 0)).x * g_depth_scale;
    out_depth[id.xy] = depth_val;
    float4 c = in_mv.Load(int3(id.xy, 0));
    float2 d = c.rg - 0.498039;
    float2 mv = -sign(d) * (4.0 * d * d) * g_flip;
    out_mv[id.xy] = mv;
#if defined(WITH_DLSSG_FLIP)
    uint fw = 0, fh = 0;
    out_depth_flip.GetDimensions(fw, fh);
    if (id.x < fw && id.y < fh)
    {
        uint2 flip_xy = uint2(id.x, fh - 1u - id.y);
        out_depth_flip[flip_xy] = depth_val;
        out_mv_flip[flip_xy]    = float2(mv.x, -mv.y);
    }
#endif
#if !defined(FFX_MERGED_NO_REACTIVE)
#if defined(FFX_MERGED_STENCIL_REACTIVE)
    // 2026-12-19（XeSS 双阈值速度门控 reactive）：
    //   · 无深度半透明羽翼/披风（(st & 4)==0）：18 帧实测静止 p99<=0.00066、转动 p10>=0.0032
    //     ⇒ smoothstep(0.0008, 0.0025, mv_mag)，静止零抖动、运动去残影；
    //   · 不透明角色（(st & 4)!=0）：18 帧实测静止待机 p99<=0.00404、高速转动 p50>=0.0158
    //     ⇒ smoothstep(0.0045, 0.0120, mv_mag)，静止/慢走保边缘抗锯齿、高速旋转消腿部拖影。
    uint st = in_stencil.Load(int3(id.xy, 0)).g;
    float mv_mag = length(mv);
    float mv_gate = ((st & 4u) == 0u)
        ? smoothstep(0.0008, 0.0025, mv_mag)
        : smoothstep(0.0045, 0.0120, mv_mag);
    out_reactive[id.xy] = c.b * mv_gate;
#else
    out_reactive[id.xy] = c.b; // motion B 通道（bits 20..29）= reactive 源（历史第 62 轮实证）
#endif
#endif
#if defined(FFX_MERGED_PQ_DECODE)
    // 2026-12-19（优化 A）：与 g_pq_decode_d11_hlsl 逐字同公式的 ST.2084 PQ → scRGB 线性 FP16 解码，
    // 供同尺寸（render==color）合并输入路径一次派发写完 u3 = out_lin。
    float4 pq_c = in_pq.Load(int3(id.xy, 0));
    float3 pq_p = pow(max(pq_c.rgb, 0.0), 1.0 / (2523.0 / 32.0));
    float3 pq_num = max(pq_p - (3424.0 / 4096.0), 0.0);
    float3 pq_den = max((2413.0 / 128.0) - (2392.0 / 128.0) * pq_p, 1e-6);
    float3 pq_lin = (10000.0 / 80.0) * pow(pq_num / pq_den, 1.0 / (2610.0 / 16384.0));
    out_lin[id.xy] = float4(min(pq_lin, 65504.0), pq_c.a);
#endif
}
)";

// ST.2084 PQ 解码（HDR10 PQ 码值 → scRGB 线性 HDR FP16，80 nit = 1.0）：
// 输入 t0 = 游戏 R10G10B10A2（值解释为 PQ 码值 0..1），输出 u0 = R16G16B16A16_FLOAT。
// 为什么要走 PQ→FP16 线性链：FSR4 在 Linear 模式下保留了拖影、XeSS/DLSS 无 NonLinear 专有开关，
// 而把 PQ 码精确解码成线性 HDR FP16 再喂给超分器可统一三端（真卡离线验证 ghost 0.033→0.021，零色偏）。
inline constexpr char g_pq_decode_d11_hlsl[] = R"(
Texture2D<float4> in_pq : register(t0);
RWTexture2D<float4> out_lin : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    float4 c = in_pq.Load(int3(id.xy, 0));
    float3 p = pow(max(c.rgb, 0.0), 1.0 / (2523.0 / 32.0));
    float3 num = max(p - (3424.0 / 4096.0), 0.0);
    float3 den = max((2413.0 / 128.0) - (2392.0 / 128.0) * p, 1e-6);
    float3 lin = (10000.0 / 80.0) * pow(num / den, 1.0 / (2610.0 / 16384.0));
    out_lin[id.xy] = float4(min(lin, 65504.0), c.a);
}
)";

// ST.2084 PQ 编码（scRGB 线性 HDR FP16，80 nit = 1.0 → HDR10 PQ 码值）：
// 输入 t0 = R16G16B16A16_FLOAT（超分器纯线性输出），输出 u0 = R10G10B10A2（游戏输出纹理）。
inline constexpr char g_pq_encode_d11_hlsl[] = R"(
Texture2D<float4> in_lin : register(t0);
RWTexture2D<float4> out_pq : register(u0);
#if defined(WITH_DLSSG_HUDLESS_FLIP)
// 2026-12-21（P2-2B）：HDR/PQ 编码 CS 双 UAV 变体（u1 = 翻转后的 HUDLess）。
RWTexture2D<float4> out_hudless_flip : register(u1);
#endif
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    float4 c = in_lin.Load(int3(id.xy, 0));
    float3 y = clamp(max(c.rgb, 0.0) * (80.0 / 10000.0), 0.0, 1.0);
    float3 ym = pow(y, 2610.0 / 16384.0);
    float3 v = ((3424.0 / 4096.0) + (2413.0 / 128.0) * ym) / (1.0 + (2392.0 / 128.0) * ym);
    float3 pq = saturate(pow(max(v, 0.0), 2523.0 / 32.0));
    float4 out_val = float4(pq, c.a);
    out_pq[id.xy] = out_val;
#if defined(WITH_DLSSG_HUDLESS_FLIP)
    uint hw = 0, hh = 0;
    out_hudless_flip.GetDimensions(hw, hh);
    if (id.x < hw && id.y < hh)
        out_hudless_flip[uint2(id.x, hh - 1u - id.y)] = out_val;
#endif
}
)";

// 超采样（render > display）下采样 + PQ 编码：
// 输入 t0 = R16G16B16A16_FLOAT（超分器 1:1 线性输出，尺寸 render），输出 u0 = R10G10B10A2（display）。
// 采用 Lanczos2 可分离核（在像素中心映射下做 2D 权重合成后按 wsum 归一化），
// 直接在 FP16 线性空间下采样后再做与 g_pq_encode_d11_hlsl 完全一致的 ST.2084 编码。
inline constexpr char g_downsample_pq_encode_d11_hlsl[] = R"(
Texture2D<float4> in_lin : register(t0);
RWTexture2D<float4> out_pq : register(u0);
#if defined(WITH_DLSSG_HUDLESS_FLIP)
// 2026-12-21（P2-2B）：下采样 + PQ 编码 CS 双 UAV 变体（u1 = 翻转后的 HUDLess）。
RWTexture2D<float4> out_hudless_flip : register(u1);
#endif
float lanczos2(float x)
{
    float ax = abs(x);
    if (ax < 1e-5)
        return 1.0;
    if (ax >= 2.0)
        return 0.0;
    float px = 3.14159265359 * ax;
    return (sin(px) / px) * (sin(0.5 * px) / (0.5 * px));
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint src_w = 0, src_h = 0, dst_w = 0, dst_h = 0;
    in_lin.GetDimensions(src_w, src_h);
    out_pq.GetDimensions(dst_w, dst_h);
    if (id.x >= dst_w || id.y >= dst_h || src_w == 0 || src_h == 0)
        return;
    float sx = (float)src_w / (float)dst_w;
    float sy = (float)src_h / (float)dst_h;
    float scale_x = max(sx, 1.0);
    float scale_y = max(sy, 1.0);
    float cx = ((float)id.x + 0.5) * sx - 0.5;
    float cy = ((float)id.y + 0.5) * sy - 0.5;
    int rx = min(4, (int)ceil(2.0 * scale_x));
    int ry = min(4, (int)ceil(2.0 * scale_y));
    int ix0 = (int)floor(cx);
    int iy0 = (int)floor(cy);
    float wx[10];
    int ix_arr[10];
    int nx = 0;
    [loop]
    for (int dx = -rx; dx <= rx + 1; ++dx)
    {
        ix_arr[nx] = clamp(ix0 + dx, 0, (int)src_w - 1);
        wx[nx] = lanczos2(((float)(ix0 + dx) - cx) / scale_x);
        ++nx;
    }
    float3 sum = float3(0.0, 0.0, 0.0);
    float alpha_sum = 0.0;
    float wsum = 0.0;
    [loop]
    for (int dy = -ry; dy <= ry + 1; ++dy)
    {
        float wy = lanczos2(((float)(iy0 + dy) - cy) / scale_y);
        if (wy == 0.0)
            continue;
        int iy = clamp(iy0 + dy, 0, (int)src_h - 1);
        [loop]
        for (int xi = 0; xi < nx; ++xi)
        {
            float w = wx[xi] * wy;
            if (w == 0.0)
                continue;
            float4 s = in_lin.Load(int3(ix_arr[xi], iy, 0));
            sum += max(s.rgb, 0.0) * w;
            alpha_sum += s.a * w;
            wsum += w;
        }
    }
    float3 rgb;
    float alpha;
    if (wsum > 1e-6)
    {
        rgb = sum / wsum;
        alpha = alpha_sum / wsum;
    }
    else
    {
        int fx = clamp((int)round(cx), 0, (int)src_w - 1);
        int fy = clamp((int)round(cy), 0, (int)src_h - 1);
        float4 fb = in_lin.Load(int3(fx, fy, 0));
        rgb = fb.rgb;
        alpha = fb.a;
    }
    float3 y = clamp(max(rgb, 0.0) * (80.0 / 10000.0), 0.0, 1.0);
    float3 ym = pow(y, 2610.0 / 16384.0);
    float3 v = ((3424.0 / 4096.0) + (2413.0 / 128.0) * ym) / (1.0 + (2392.0 / 128.0) * ym);
    float3 pq = saturate(pow(max(v, 0.0), 2523.0 / 32.0));
    float4 out_val = float4(pq, saturate(alpha));
    out_pq[id.xy] = out_val;
#if defined(WITH_DLSSG_HUDLESS_FLIP)
    uint hw = 0, hh = 0;
    out_hudless_flip.GetDimensions(hw, hh);
    if (id.x < hw && id.y < hh)
        out_hudless_flip[uint2(id.x, hh - 1u - id.y)] = out_val;
#endif
}
)";

// 超采样（render > display）下采样（SDR / 非 PQ）：
// 输入 t0 = 超分器 1:1 输出（尺寸 render，typed 格式），输出 u0 = display 尺寸输出纹理。
// 核与 g_downsample_pq_encode_d11_hlsl 完全一致，仅跳过 PQ 编码。
inline constexpr char g_downsample_d11_hlsl[] = R"(
Texture2D<float4> in_tex : register(t0);
RWTexture2D<float4> out_tex : register(u0);
#if defined(WITH_DLSSG_HUDLESS_FLIP)
// 2026-12-21（P2-2B）：SDR 下采样 CS 双 UAV 变体（u1 = 翻转后的 HUDLess）。
RWTexture2D<float4> out_hudless_flip : register(u1);
#endif
float lanczos2(float x)
{
    float ax = abs(x);
    if (ax < 1e-5)
        return 1.0;
    if (ax >= 2.0)
        return 0.0;
    float px = 3.14159265359 * ax;
    return (sin(px) / px) * (sin(0.5 * px) / (0.5 * px));
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint src_w = 0, src_h = 0, dst_w = 0, dst_h = 0;
    in_tex.GetDimensions(src_w, src_h);
    out_tex.GetDimensions(dst_w, dst_h);
    if (id.x >= dst_w || id.y >= dst_h || src_w == 0 || src_h == 0)
        return;
    float sx = (float)src_w / (float)dst_w;
    float sy = (float)src_h / (float)dst_h;
    float scale_x = max(sx, 1.0);
    float scale_y = max(sy, 1.0);
    float cx = ((float)id.x + 0.5) * sx - 0.5;
    float cy = ((float)id.y + 0.5) * sy - 0.5;
    int rx = min(4, (int)ceil(2.0 * scale_x));
    int ry = min(4, (int)ceil(2.0 * scale_y));
    int ix0 = (int)floor(cx);
    int iy0 = (int)floor(cy);
    float wx[10];
    int ix_arr[10];
    int nx = 0;
    [loop]
    for (int dx = -rx; dx <= rx + 1; ++dx)
    {
        ix_arr[nx] = clamp(ix0 + dx, 0, (int)src_w - 1);
        wx[nx] = lanczos2(((float)(ix0 + dx) - cx) / scale_x);
        ++nx;
    }
    float3 sum = float3(0.0, 0.0, 0.0);
    float alpha_sum = 0.0;
    float wsum = 0.0;
    [loop]
    for (int dy = -ry; dy <= ry + 1; ++dy)
    {
        float wy = lanczos2(((float)(iy0 + dy) - cy) / scale_y);
        if (wy == 0.0)
            continue;
        int iy = clamp(iy0 + dy, 0, (int)src_h - 1);
        [loop]
        for (int xi = 0; xi < nx; ++xi)
        {
            float w = wx[xi] * wy;
            if (w == 0.0)
                continue;
            float4 s = in_tex.Load(int3(ix_arr[xi], iy, 0));
            sum += max(s.rgb, 0.0) * w;
            alpha_sum += s.a * w;
            wsum += w;
        }
    }
    float3 rgb;
    float alpha;
    if (wsum > 1e-6)
    {
        rgb = sum / wsum;
        alpha = alpha_sum / wsum;
    }
    else
    {
        int fx = clamp((int)round(cx), 0, (int)src_w - 1);
        int fy = clamp((int)round(cy), 0, (int)src_h - 1);
        float4 fb = in_tex.Load(int3(fx, fy, 0));
        rgb = fb.rgb;
        alpha = fb.a;
    }
    float4 out_val = float4(max(rgb, 0.0), saturate(alpha));
    out_tex[id.xy] = out_val;
#if defined(WITH_DLSSG_HUDLESS_FLIP)
    uint hw = 0, hh = 0;
    out_hudless_flip.GetDimensions(hw, hh);
    if (id.x < hw && id.y < hh)
        out_hudless_flip[uint2(id.x, hh - 1u - id.y)] = out_val;
#endif
}
)";

// 2026-12-24（对齐上游 7df0f6912086）：无深度半透明丝带/裙摆前景深度补全（Seed / JFA / Apply）。
// 三个 shader 直接在 D3D11 底向上空间就地修补 r.tex_depth_share（R32_FLOAT），无需 Y 翻转。
// Pass 0（1/4 分辨率）：4×4 块内取不透明角色锚点（reactiveB>0.5 且 (stencil&4)!=0）的最大 reverse-Z 前景深度，
// 打包为 uint2(坐标, asuint(depth))；无锚点写 (0xFFFFFFFF, 0)。
inline constexpr char kD11ClothDepthSeedHlsl[] = R"(
Texture2D<float> in_depth : register(t0);
Texture2D<uint2> in_stencil : register(t1);
Texture2D<float4> in_motion_raw : register(t2);
RWTexture2D<uint2> out_seed : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint fw = 0;
    uint fh = 0;
    in_depth.GetDimensions(fw, fh);
    uint qw = 0;
    uint qh = 0;
    out_seed.GetDimensions(qw, qh);
    if (id.x >= qw || id.y >= qh)
        return;
    bool found = false;
    float best_d = 0.0f;
    for (uint dy = 0; dy < 4u; ++dy)
    {
        for (uint dx = 0; dx < 4u; ++dx)
        {
            uint px = id.x * 4u + dx;
            uint py = id.y * 4u + dy;
            if (px >= fw || py >= fh)
                continue;
            float4 mv = in_motion_raw.Load(int3(px, py, 0));
            if (!(mv.b > 0.5f))
                continue;
            uint st = in_stencil.Load(int3(px, py, 0)).g;
            if ((st & 4u) == 0u)
                continue;
            float d = in_depth.Load(int3(px, py, 0));
            if (isnan(d) || isinf(d) || !(d > 0.0f))
                continue;
            if (!found || d > best_d)
            {
                best_d = d;
                found = true;
            }
        }
    }
    if (found)
        out_seed[id.xy] = uint2((id.x & 0xFFFFu) | ((id.y & 0xFFFFu) << 16u), asuint(best_d));
    else
        out_seed[id.xy] = uint2(0xFFFFFFFFu, 0u);
}
)";

// Pass 1..K（1/4 分辨率 Jump-Flooding）：3×3 邻域按步长 jfa_step 扩散最近锚点种子；
// 最大半径 63 格，超界候选直接跳过（避免大坐标平方溢出 uint32）。
inline constexpr char kD11ClothDepthJfaHlsl[] = R"(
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
Texture2D<uint2> in_jfa : register(t0);
RWTexture2D<uint2> out_jfa : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint w = 0;
    uint h = 0;
    out_jfa.GetDimensions(w, h);
    if (id.x >= w || id.y >= h)
        return;
    int2 p = int2(id.xy);
    uint2 best = uint2(0xFFFFFFFFu, 0u);
    uint best_dist2 = 0xFFFFFFFFu;
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            int2 q = p + int2(dx, dy) * int(jfa_step);
            if (q.x < 0 || q.y < 0 || q.x >= int(w) || q.y >= int(h))
                continue;
            uint2 s = in_jfa.Load(int3(q.x, q.y, 0));
            if (s.x == 0xFFFFFFFFu)
                continue;
            int sx = int(s.x & 0xFFFFu);
            int sy = int(s.x >> 16u);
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
    out_jfa[id.xy] = best;
}
)";

// 2026-12-24（Perf #15）：将 JFA 末尾 4 步（step=8, 4, 2, 1）合并为单次 16×16 线程组 LDS 派发，
// 消除 3 次 D3D11 派发与 3 道全流水 UAV 屏障（s_a[46×46] + s_b[30×30] = 24,128 B ≤ 32 KB CS 5.0 LDS）。
// 按原 9 邻域顺序逐像素计算，越界像素置 (0xFFFFFFFF, 0) 与原多遍语义逐比特等价（含距离 < 比较的平局顺序）。
inline constexpr char kD11ClothDepthJfa8421Hlsl[] = R"(
Texture2D<uint2> in_jfa : register(t0);
RWTexture2D<uint2> out_jfa : register(u0);
groupshared uint2 s_a[2116]; // 46×46 (step=8 halo 15) -> step=4 后复用为 22×22
groupshared uint2 s_b[900];  // 30×30 (step=4 halo 7)  -> step=2 后复用为 18×18

void jfa_consider(uint2 s, int px, int py, inout uint2 best, inout uint best_dist2)
{
    if (s.x == 0xFFFFFFFFu)
        return;
    int sx = int(s.x & 0xFFFFu);
    int sy = int(s.x >> 16u);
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
            s_a[idx] = uint2(0xFFFFFFFFu, 0u);
    }
    GroupMemoryBarrierWithGroupSync();

    // Step 8: 46×46 (s_a) -> 30×30 (s_b)
    for (uint idx = gidx; idx < 900u; idx += 256u)
    {
        int ux = int(idx % 30u);
        int uy = int(idx / 30u);
        int px = gx - 7 + ux;
        int py = gy - 7 + uy;
        uint2 best = uint2(0xFFFFFFFFu, 0u);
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
        uint2 best = uint2(0xFFFFFFFFu, 0u);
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
        uint2 best = uint2(0xFFFFFFFFu, 0u);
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
    uint2 best = uint2(0xFFFFFFFFu, 0u);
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

// Final Pass（全分辨率）：仅 reactiveB>0.5 且 (stencil&4)==0 的无深度像素查 JFA，
// 若种子有效、在最大半径内且前景深度更近（reverse-Z 更大），原地写回深度。
inline constexpr char kD11ClothDepthApplyHlsl[] = R"(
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
Texture2D<uint2> in_stencil : register(t0);
Texture2D<float4> in_motion_raw : register(t1);
Texture2D<uint2> in_jfa : register(t2);
RWTexture2D<float> io_depth : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint w = 0;
    uint h = 0;
    io_depth.GetDimensions(w, h);
    if (id.x >= w || id.y >= h)
        return;
    float4 mv = in_motion_raw.Load(int3(id.x, id.y, 0));
    if (!(mv.b > 0.5f))
        return;
    uint st = in_stencil.Load(int3(id.x, id.y, 0)).g;
    if ((st & 4u) != 0u)
        return;
    uint2 s = in_jfa.Load(int3(id.x >> 2u, id.y >> 2u, 0));
    if (s.x == 0xFFFFFFFFu)
        return;
    int qx = int(id.x >> 2u);
    int qy = int(id.y >> 2u);
    int sx = int(s.x & 0xFFFFu);
    int sy = int(s.x >> 16u);
    int ddx = qx - sx;
    int ddy = qy - sy;
    if (ddx > 63 || ddx < -63 || ddy > 63 || ddy < -63)
        return;
    uint d2 = uint(ddx * ddx + ddy * ddy);
    if (d2 > max_radius_sq)
        return;
    float seed_d = asfloat(s.y);
    if (isnan(seed_d) || isinf(seed_d) || !(seed_d > 0.0f))
        return;
    float cur = io_depth[id.xy];
    if (isnan(cur) || isinf(cur) || seed_d > cur)
        io_depth[id.xy] = seed_d;
}
)";

// 2026-12-25（DLSS SR 静态世界 FP32 运动矢量去量化）：
// [32,8,1] 每线程沿 x 隔 32 列处理 4 像素（tile 128×8），行常量外提，
// 仅在 NgxSrMvDequant=1、非角色掩码像素（t1 raw_src.b <= 0.5）、10-bit 真实量化步长门控
// q1_cam_px 驱动的 cam_gate > 0 且权重 w_cam > 0 时原地写回共享 MV 纹理。
inline constexpr char g_dequant_upscale_mv_hlsl[] = R"HLSL(
cbuffer DequantUpscaleMvParams : register(b0)
{
    float4 clip_to_prev_clip[4];
};
Texture2D<float> in_depth : register(t0);
Texture2D<float4> in_motion_raw : register(t1);
RWTexture2D<float2> io_mv : register(u0);

[numthreads(32, 8, 1)]
void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID)
{
    uint w = 0u, h = 0u;
    io_mv.GetDimensions(w, h);
    uint dw = 0u, dh = 0u;
    in_depth.GetDimensions(dw, dh);
    uint mw = 0u, mh = 0u;
    in_motion_raw.GetDimensions(mw, mh);
    if (w == 0u || h == 0u || dw != w || dh != h || mw != w || mh != h)
        return;

    uint y = gid.y * 8u + gtid.y;
    if (y >= h)
        return;

    float wf = float(w);
    float hf = float(h);
    uint y_top = h - 1u - y;
    float uv_y = (float(y_top) + 0.5) / hf;
    float cur_ndc_y = 1.0 - uv_y * 2.0;
    float4 prev_clip_y_row = cur_ndc_y * clip_to_prev_clip[1] + clip_to_prev_clip[3];

    for (uint k = 0u; k < 4u; ++k)
    {
        uint px = gid.x * 128u + gtid.x + k * 32u;
        if (px >= w)
            break;

        uint2 dst = uint2(px, y);
        float z_ndc = in_depth.Load(int3(dst, 0));
        float2 raw_mv = io_mv[dst];
        if (isnan(z_ndc) || isinf(z_ndc) || any(isnan(raw_mv)) || any(isinf(raw_mv)))
            continue;
        // 2026-12-28（Issue #38）：跳过原神角色/动态掩码（b > 0.5）及 NaN，避免把人物面部/发丝钳回背景。
        float4 raw_src = in_motion_raw.Load(int3(dst, 0));
        if (!(raw_src.b <= 0.5f))
            continue;

        float uv_x = (float(px) + 0.5) / wf;
        float cur_ndc_x = uv_x * 2.0 - 1.0;
        float4 prev_clip = cur_ndc_x * clip_to_prev_clip[0] + z_ndc * clip_to_prev_clip[2] + prev_clip_y_row;
        if (!(prev_clip.w > 1e-5f) || isnan(prev_clip.w) || isinf(prev_clip.w))
            continue;
        if (any(isnan(prev_clip.xy)) || any(isinf(prev_clip.xy)))
            continue;

        float2 prev_ndc = prev_clip.xy / prev_clip.w;
        float2 prev_uv = float2(prev_ndc.x * 0.5 + 0.5, 0.5 - prev_ndc.y * 0.5);
        float2 cam_mv = prev_uv - float2(uv_x, uv_y);
        if (any(isnan(cam_mv)) || any(isinf(cam_mv)))
            continue;

        // 2026-12-28（Issue #38）：仅由 cam_mv 派生的 10-bit 平方编码 1 LSB 像素步长门控，
        // 严禁混入 abs(game_mv)，防止低速镜头或静止镜头下的高速动态物体误触发。
        float2 d_cam = 0.5 * sqrt(abs(cam_mv));
        float2 q1_cam = 8.0 * max(d_cam, float2(1.0 / 1023.0, 1.0 / 1023.0)) / 1023.0;
        float2 q1_cam_px = q1_cam * float2(wf, hf);
        float cam_gate = smoothstep(0.45, 0.90, max(q1_cam_px.x, q1_cam_px.y));
        if (!(cam_gate > 0.0))
            continue;

        float2 game_mv = float2(raw_mv.x, -raw_mv.y);
        float2 d_est = 0.5 * sqrt(max(abs(cam_mv), abs(game_mv)));
        float2 q1 = 8.0 * max(d_est, float2(1.0 / 1023.0, 1.0 / 1023.0)) / 1023.0;
        float2 err = abs(game_mv - cam_mv);
        float2 lo = 1.0 * q1 + float2(0.35 / wf, 0.35 / hf);
        float2 hi = 1.75 * q1 + float2(0.75 / wf, 0.75 / hf);
        float2 t = saturate((err - lo) / max(hi - lo, float2(1e-7, 1e-7)));
        float tb = max(t.x, t.y);
        float blend = tb * tb * (3.0 - 2.0 * tb);
        float w_cam = (1.0 - blend) * cam_gate;
        if (w_cam > 0.0)
        {
            float2 deq_mv = lerp(game_mv, cam_mv, w_cam);
            io_mv[dst] = float2(deq_mv.x, -deq_mv.y);
        }
    }
}
)HLSL";

// 2026-12-25（DLSS SR 共享深度 1/4 JFA 前景布料深度补全）：
// SR 共享深度（depth_d11 / inst.depth）与游戏原始 depth / stencil / motion_raw 全部为 bottom-up，
// 因此 Seed 与 Apply 的 u0 均不做 Y 翻转；仅可选 WITH_FLIP_DEPTH 分支的 u1（top-down）写 h - 1 - y。
// Pass 0（1/4 分辨率）：[32,4,1] 每 4 线程协作一个 4×4 块，经 512 B LDS 归约最大 reverse-Z 锚点；
// 保留 isnan/isinf/!(d > 0.0f) 与 best_d = 0.0f; if (d > best_d)，避免 LEVEL3 下漏入 quiet-NaN。
inline constexpr char g_ngx_cloth_depth_seed_hlsl[] = R"HLSL(
Texture2D<float> in_depth : register(t0);
Texture2D<uint2> in_stencil : register(t1);
Texture2D<float4> in_motion_raw : register(t2);
RWTexture2D<uint> out_seed_coord : register(u0);
RWTexture2D<float> out_seed_depth : register(u1);
groupshared float s_best[4][32];
[numthreads(32, 4, 1)]
void main(uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    uint fw = 0u;
    uint fh = 0u;
    in_depth.GetDimensions(fw, fh);
    uint qw = 0u;
    uint qh = 0u;
    out_seed_coord.GetDimensions(qw, qh);
    uint lane = gtid.x & 3u;
    uint cx = gid.x * 8u + (gtid.x >> 2u);
    uint cy = gid.y * 4u + gtid.y;
    uint px = cx * 4u + lane;
    float best_d = 0.0f;
    if (px < fw && cy < qh)
    {
        for (uint dy = 0u; dy < 4u; ++dy)
        {
            uint py = cy * 4u + dy;
            if (py >= fh)
                break;
            float4 mv = in_motion_raw.Load(int3(px, py, 0));
            if (!(mv.b > 0.5f))
                continue;
            uint st = in_stencil.Load(int3(px, py, 0)).g;
            if ((st & 4u) == 0u)
                continue;
            float d = in_depth.Load(int3(px, py, 0));
            if (isnan(d) || isinf(d) || !(d > 0.0f))
                continue;
            if (d > best_d)
                best_d = d;
        }
    }
    s_best[gtid.y][gtid.x] = best_d;
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0u && cx < qw && cy < qh)
    {
        uint base = gtid.x;
        float m = max(max(s_best[gtid.y][base + 0u], s_best[gtid.y][base + 1u]),
                      max(s_best[gtid.y][base + 2u], s_best[gtid.y][base + 3u]));
        if (m > 0.0f)
        {
            out_seed_coord[uint2(cx, cy)] = (cx & 0xFFFFu) | ((cy & 0xFFFFu) << 16u);
            out_seed_depth[uint2(cx, cy)] = m;
        }
        else
        {
            out_seed_coord[uint2(cx, cy)] = 0xFFFFFFFFu;
            out_seed_depth[uint2(cx, cy)] = 0.0f;
        }
    }
}
)HLSL";

// Pass 1..K（1/4 分辨率 Jump-Flooding）：单通道 R32_UINT 坐标扩散，[32,4,1] 每线程 2 格（组宽 64 列）；
// 与 NgxDlssG.cpp 的 kClothDepthJfaHlsl 逐项等价，±63 格保护避免距离平方溢出 uint32。
inline constexpr char g_ngx_cloth_depth_jfa_hlsl[] = R"HLSL(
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
    uint w = 0u;
    uint h = 0u;
    out_jfa.GetDimensions(w, h);
    uint y = gid.y * 4u + gtid.y;
    if (y >= h)
        return;
    uint x0 = gid.x * 64u + gtid.x;
    for (uint k = 0u; k < 2u; ++k)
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
)HLSL";

// Final Pass（全分辨率）：[32,8,1] 每线程沿 x 隔 32 列处理 4 像素（组宽 128 列）；
// u0 原地写回 bottom-up 共享深度，定义 WITH_FLIP_DEPTH 时同步写出 u1 top-down 翻转深度。
inline constexpr char g_ngx_cloth_depth_apply_hlsl[] = R"HLSL(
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
Texture2D<uint2> in_stencil : register(t0);
Texture2D<float4> in_motion_raw : register(t1);
Texture2D<uint> in_jfa_coord : register(t2);
Texture2D<float> in_seed_depth : register(t3);
RWTexture2D<float> io_depth : register(u0);
#ifdef WITH_FLIP_DEPTH
RWTexture2D<float> io_depth_flip : register(u1);
#endif
[numthreads(32, 8, 1)]
void main(uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    uint w = 0u;
    uint h = 0u;
    io_depth.GetDimensions(w, h);
    uint y = gid.y * 8u + gtid.y;
    if (y >= h)
        return;
    uint x = gid.x * 128u + gtid.x;
    for (uint k = 0u; k < 4u; ++k)
    {
        uint px = x + k * 32u;
        if (px >= w)
            break;
        float4 mv = in_motion_raw.Load(int3(px, y, 0));
        if (!(mv.b > 0.5f))
            continue;
        uint st = in_stencil.Load(int3(px, y, 0)).g;
        if ((st & 4u) != 0u)
            continue;
        uint s = in_jfa_coord.Load(int3(px >> 2u, y >> 2u, 0));
        if (s == 0xFFFFFFFFu)
            continue;
        int qx = int(px >> 2u);
        int qy = int(y >> 2u);
        int sx = int(s & 0xFFFFu);
        int sy = int(s >> 16u);
        int ddx = qx - sx;
        int ddy = qy - sy;
        if (ddx > 63 || ddx < -63 || ddy > 63 || ddy < -63)
            continue;
        uint d2 = uint(ddx * ddx + ddy * ddy);
        if (d2 > max_radius_sq)
            continue;
        float seed_d = in_seed_depth.Load(int3(sx, sy, 0));
        if (isnan(seed_d) || isinf(seed_d) || !(seed_d > 0.0f))
            continue;
        uint2 dst = uint2(px, y);
        float cur = io_depth[dst];
        if (isnan(cur) || isinf(cur) || seed_d > cur)
        {
            io_depth[dst] = seed_d;
#ifdef WITH_FLIP_DEPTH
            io_depth_flip[uint2(px, h - 1u - y)] = seed_d;
#endif
        }
    }
}
)HLSL";

} // namespace ffx
