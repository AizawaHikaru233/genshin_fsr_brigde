// NgxDlssGDilate3cTest.cpp —— DLSS-G §43 第三轮 3c 相对显示像素速度自适应宽度 GPU/CPU 对照测试。
//
// 2026-12-29（§43 3c）：
//   1) 直接编译共享头 NgxDlssGDilateHlsl.h 中的 kDilateMvVel3cHlsl，与 NgxDlssG.h 的
//      dilate_mv_vel_3c_cpu 逐像素按位核对 depth 与 mv.x/y（NaN == NaN，要求 0 mismatch）；
//   2) 硬件 D3D11 设备优先，不可用时回退 WARP；不依赖 DX11FSRBRIDGE_ENABLE_NGX / DLSSG；
//   3) R10G10B10A2_TYPELESS(23) 经 R10G10B10A2_UNORM(24) typed 孪生 + CopyResource 初始化；
//   4) 全部 in_mv 输入均经精确 FP16 往返量化再同时喂 GPU 与 CPU 参考，避开 ceil 边界的非精确值；
//   5) 可选 `--report <path>` 输出 legacy / 3a / 3b / 3c 对比汇总 Markdown 报告。

#include "NgxDlssG.h"
#include "NgxDlssGDilateHlsl.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <d3d11.h>
#include <d3d11sdklayers.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

namespace
{

using Microsoft::WRL::ComPtr;
using ngx_dlssg::compute_dilate_display_dist_weights;
using ngx_dlssg::DilateBoundary3aStats;
using ngx_dlssg::DilateDisplayDistWeights;
using ngx_dlssg::dilate_mv_boundary_3a_cpu;
using ngx_dlssg::dilate_mv_legacy_cpu;
using ngx_dlssg::dilate_mv_nearest_3b_cpu;
using ngx_dlssg::dilate_mv_vel_3c_cpu;
using ngx_dlssg::dilate_raw_motion_srv_format;
using ngx_dlssg::kDilate3aDefaultMinRelJump;
using ngx_dlssg::kDilate3aDefaultSlopeMargin;
using ngx_dlssg::kDilate3bDefaultStaticRelJump;
using ngx_dlssg::kDilate3cCoDepthMaxRelDiff;
using ngx_dlssg::kDilate3cCoDepthMinVelPx;
using ngx_dlssg::kDilate3cCoDepthMinVelSq;
using ngx_dlssg::kDilate3cCoDepthRadius;
using ngx_dlssg::kDilate3cDefaultVelDeadzonePx;
using ngx_dlssg::kDilate3cDefaultVelHalfScale;
using ngx_dlssg::kDilate3cSpecMaxRadius;
using ngx_dlssg::kDilateMvVel3cHlsl;
using ngx_dlssg::kDilateMvVel3cSpecHlsl;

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

float bits_to_f32(std::uint32_t b) noexcept
{
    float v = 0.0f;
    std::memcpy(&v, &b, sizeof(v));
    return v;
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

std::uint32_t pack_r10g10b10a2_b(std::uint32_t b10) noexcept
{
    return (b10 & 0x3FFu) << 20;
}

std::uint64_t pack_r16g16b16a16_b(std::uint16_t b16) noexcept
{
    return static_cast<std::uint64_t>(b16) << 32;
}

// 2026-12-29（§43 3c）：严格 48 B（3 × 16 B 寄存器），与 NgxDlssG.cpp / kDilateMvVel3cHlsl 同步。
struct Dilate3cCbData
{
    int radius;
    float min_rel_jump;
    float slope_margin;
    std::uint32_t dist_wx2;
    std::uint32_t dist_wy2;
    float static_rel_jump;
    float mv_to_disp_x;
    float mv_to_disp_y;
    std::uint32_t display_w;
    std::uint32_t display_h;
    float vel_deadzone_px;
    float vel_half_scale;
};

static_assert(sizeof(Dilate3cCbData) == 48u, "Dilate3cCbData must be 48 bytes");
static_assert(offsetof(Dilate3cCbData, radius) == 0u, "Dilate3cCbData::radius offset");
static_assert(offsetof(Dilate3cCbData, min_rel_jump) == 4u, "Dilate3cCbData::min_rel_jump offset");
static_assert(offsetof(Dilate3cCbData, slope_margin) == 8u, "Dilate3cCbData::slope_margin offset");
static_assert(offsetof(Dilate3cCbData, dist_wx2) == 12u, "Dilate3cCbData::dist_wx2 offset");
static_assert(offsetof(Dilate3cCbData, dist_wy2) == 16u, "Dilate3cCbData::dist_wy2 offset");
static_assert(offsetof(Dilate3cCbData, static_rel_jump) == 20u,
              "Dilate3cCbData::static_rel_jump offset");
static_assert(offsetof(Dilate3cCbData, mv_to_disp_x) == 24u, "Dilate3cCbData::mv_to_disp_x offset");
static_assert(offsetof(Dilate3cCbData, mv_to_disp_y) == 28u, "Dilate3cCbData::mv_to_disp_y offset");
static_assert(offsetof(Dilate3cCbData, display_w) == 32u, "Dilate3cCbData::display_w offset");
static_assert(offsetof(Dilate3cCbData, display_h) == 36u, "Dilate3cCbData::display_h offset");
static_assert(offsetof(Dilate3cCbData, vel_deadzone_px) == 40u,
              "Dilate3cCbData::vel_deadzone_px offset");
static_assert(offsetof(Dilate3cCbData, vel_half_scale) == 44u,
              "Dilate3cCbData::vel_half_scale offset");

struct Scenario
{
    std::string name;
    std::uint32_t w = 0;
    std::uint32_t h = 0;
    std::uint32_t radius = 1;
    std::uint32_t wx2 = 1u;
    std::uint32_t wy2 = 1u;
    float static_rel_jump = kDilate3bDefaultStaticRelJump;
    float mv_to_disp_x = 1.0f;
    float mv_to_disp_y = 1.0f;
    std::uint32_t display_w = 0u;
    std::uint32_t display_h = 0u;
    float vel_deadzone_px = kDilate3cDefaultVelDeadzonePx;
    float vel_half_scale = kDilate3cDefaultVelHalfScale;
    DXGI_FORMAT raw_fmt = DXGI_FORMAT_R10G10B10A2_UNORM;
    std::vector<float> depth;
    std::vector<float> mv_x;
    std::vector<float> mv_y;
    std::vector<std::uint32_t> raw_b_q;
    std::vector<float> raw_b_f;

    Scenario(std::string n, std::uint32_t width, std::uint32_t height, std::uint32_t r,
             DXGI_FORMAT fmt = DXGI_FORMAT_R10G10B10A2_UNORM, float bg_d = 0.1f,
             std::uint32_t disp_w = 0u, std::uint32_t disp_h = 0u,
             float mv2dx = 1.0f, float mv2dy = 1.0f,
             std::uint32_t w2x = 1u, std::uint32_t w2y = 1u,
             float s_rel_jump = kDilate3bDefaultStaticRelJump,
             float deadzone = kDilate3cDefaultVelDeadzonePx,
             float half_scale = kDilate3cDefaultVelHalfScale)
        : name(std::move(n)), w(width), h(height), radius(r), wx2(w2x), wy2(w2y),
          static_rel_jump(s_rel_jump), mv_to_disp_x(mv2dx), mv_to_disp_y(mv2dy),
          display_w(disp_w == 0u ? width : disp_w),
          display_h(disp_h == 0u ? height : disp_h),
          vel_deadzone_px(deadzone), vel_half_scale(half_scale), raw_fmt(fmt),
          depth(static_cast<std::size_t>(width) * height, bg_d),
          mv_x(static_cast<std::size_t>(width) * height, 0.0f),
          mv_y(static_cast<std::size_t>(width) * height, 0.0f),
          raw_b_q(static_cast<std::size_t>(width) * height, 0u),
          raw_b_f(static_cast<std::size_t>(width) * height, 0.0f)
    {
    }

    std::uint32_t max_q() const noexcept
    {
        return raw_fmt == DXGI_FORMAT_R16G16B16A16_UNORM ? 65535u : 1023u;
    }

    void fill_bg_mv(float mx, float my)
    {
        const float qmx = f16_to_f32(f32_to_f16(mx));
        const float qmy = f16_to_f32(f32_to_f16(my));
        std::fill(mv_x.begin(), mv_x.end(), qmx);
        std::fill(mv_y.begin(), mv_y.end(), qmy);
    }

    void set_px(std::uint32_t x, std::uint32_t y, float d, float mx, float my,
                std::uint32_t b_q = 0u)
    {
        const std::size_t idx = static_cast<std::size_t>(y) * w + x;
        const std::size_t raw_idx = static_cast<std::size_t>(h - 1u - y) * w + x;
        const float qmx = f16_to_f32(f32_to_f16(mx));
        const float qmy = f16_to_f32(f32_to_f16(my));
        depth[idx] = d;
        mv_x[idx] = qmx;
        mv_y[idx] = qmy;
        raw_b_q[raw_idx] = b_q;
        raw_b_f[raw_idx] = static_cast<float>(b_q) / static_cast<float>(max_q());
    }

    void set_fg(std::uint32_t x, std::uint32_t y, float d, float mx, float my)
    {
        set_px(x, y, d, mx, my, max_q());
    }
};

struct ReportRow
{
    std::string scenario;
    std::string spec;
    std::uint64_t fg_pixels = 0;
    std::uint64_t legacy_bg_modified = 0;
    std::uint64_t d3a_bg_modified = 0;
    std::uint64_t d3b_bg_modified = 0;
    std::uint64_t d3c_bg_modified = 0;
    std::uint64_t occ_3a_pen = 0;
    std::uint64_t occ_3c_pen = 0;
    std::uint64_t gpu_cpu_mismatches = 0;
};

struct GpuRunner
{
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11ComputeShader> cs;
    ComPtr<ID3D11InfoQueue> info_queue;
    std::string driver_name;
    bool debug_enabled = false;

    bool init()
    {
        const D3D_FEATURE_LEVEL fls[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
        const D3D_DRIVER_TYPE drivers[2] = { D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP };
        const char *names[2] = { "HARDWARE", "WARP" };
        HRESULT hr = E_FAIL;
        bool created = false;
        // 2027-01-01：硬件优先、不可用时回退 WARP；Debug Layer 可用时启用，不可用则自动无调试重试。
        for (int di = 0; di < 2 && !created; ++di)
        {
            for (int try_debug = 1; try_debug >= 0 && !created; --try_debug)
            {
                dev.Reset();
                ctx.Reset();
                const UINT flags = (try_debug != 0) ? D3D11_CREATE_DEVICE_DEBUG : 0u;
                hr = D3D11CreateDevice(nullptr, drivers[di], nullptr, flags,
                                       fls, 2u, D3D11_SDK_VERSION,
                                       dev.GetAddressOf(), &got, ctx.GetAddressOf());
                if (SUCCEEDED(hr) && dev && ctx)
                {
                    created = true;
                    driver_name = names[di];
                    debug_enabled = (try_debug != 0);
                }
            }
        }
        if (!created)
        {
            std::printf("ERROR: D3D11CreateDevice (HARDWARE and WARP) failed hr=0x%08lX\n",
                        static_cast<unsigned long>(hr));
            return false;
        }
        if (debug_enabled)
        {
            (void)dev.As(&info_queue);
            if (info_queue)
                info_queue->ClearStoredMessages();
        }

        ComPtr<ID3DBlob> blob;
        ComPtr<ID3DBlob> err;
        hr = D3DCompile(kDilateMvVel3cHlsl, sizeof(kDilateMvVel3cHlsl) - 1,
                        "ngx_dlssg_dilate_mv_3c", nullptr, nullptr, "main", "cs_5_0",
                        D3DCOMPILE_OPTIMIZATION_LEVEL3, 0u,
                        blob.GetAddressOf(), err.GetAddressOf());
        if (FAILED(hr) || !blob)
        {
            const char *msg = (err && err->GetBufferPointer())
                                  ? static_cast<const char *>(err->GetBufferPointer())
                                  : "(no message)";
            std::printf("ERROR: D3DCompile failed hr=0x%08lX: %s\n",
                        static_cast<unsigned long>(hr), msg);
            return false;
        }
        hr = dev->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(),
                                      nullptr, cs.GetAddressOf());
        if (FAILED(hr) || !cs)
        {
            std::printf("ERROR: CreateComputeShader failed hr=0x%08lX\n",
                        static_cast<unsigned long>(hr));
            return false;
        }
        return true;
    }

    bool run_gpu(const Scenario &sc,
                 std::vector<float> &out_depth,
                 std::vector<float> &out_mv_x,
                 std::vector<float> &out_mv_y) const
    {
        const std::size_t n = static_cast<std::size_t>(sc.w) * sc.h;
        out_depth.assign(n, 0.0f);
        out_mv_x.assign(n, 0.0f);
        out_mv_y.assign(n, 0.0f);

        const DXGI_FORMAT srv_fmt = static_cast<DXGI_FORMAT>(
            dilate_raw_motion_srv_format(static_cast<std::uint32_t>(sc.raw_fmt)));
        if (srv_fmt == DXGI_FORMAT_UNKNOWN)
            return false;

        // 1. in_depth (R32_FLOAT)
        D3D11_TEXTURE2D_DESC td {};
        td.Width = sc.w;
        td.Height = sc.h;
        td.MipLevels = 1u;
        td.ArraySize = 1u;
        td.Format = DXGI_FORMAT_R32_FLOAT;
        td.SampleDesc.Count = 1u;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init_d {};
        init_d.pSysMem = sc.depth.data();
        init_d.SysMemPitch = sc.w * sizeof(float);
        ComPtr<ID3D11Texture2D> in_depth_tex;
        if (FAILED(dev->CreateTexture2D(&td, &init_d, in_depth_tex.GetAddressOf())))
            return false;
        ComPtr<ID3D11ShaderResourceView> in_depth_srv;
        if (FAILED(dev->CreateShaderResourceView(in_depth_tex.Get(), nullptr,
                                                 in_depth_srv.GetAddressOf())))
            return false;

        // 2. in_mv (R16G16_FLOAT)
        std::vector<std::uint16_t> mv_half(n * 2u, 0u);
        for (std::size_t i = 0; i < n; ++i)
        {
            mv_half[i * 2u + 0u] = f32_to_f16(sc.mv_x[i]);
            mv_half[i * 2u + 1u] = f32_to_f16(sc.mv_y[i]);
        }
        td.Format = DXGI_FORMAT_R16G16_FLOAT;
        D3D11_SUBRESOURCE_DATA init_m {};
        init_m.pSysMem = mv_half.data();
        init_m.SysMemPitch = sc.w * sizeof(std::uint16_t) * 2u;
        ComPtr<ID3D11Texture2D> in_mv_tex;
        if (FAILED(dev->CreateTexture2D(&td, &init_m, in_mv_tex.GetAddressOf())))
            return false;
        ComPtr<ID3D11ShaderResourceView> in_mv_srv;
        if (FAILED(dev->CreateShaderResourceView(in_mv_tex.Get(), nullptr,
                                                 in_mv_srv.GetAddressOf())))
            return false;

        // 3. in_motion_raw（TYPELESS(23) 经 UNORM(24) typed 孪生 CopyResource 初始化）
        ComPtr<ID3D11Texture2D> in_raw_tex;
        td.Format = sc.raw_fmt;
        if (sc.raw_fmt == DXGI_FORMAT_R16G16B16A16_UNORM)
        {
            std::vector<std::uint64_t> raw16(n, 0u);
            for (std::size_t i = 0; i < n; ++i)
                raw16[i] = pack_r16g16b16a16_b(static_cast<std::uint16_t>(sc.raw_b_q[i]));
            D3D11_SUBRESOURCE_DATA init_r {};
            init_r.pSysMem = raw16.data();
            init_r.SysMemPitch = sc.w * sizeof(std::uint64_t);
            if (FAILED(dev->CreateTexture2D(&td, &init_r, in_raw_tex.GetAddressOf())))
                return false;
        }
        else
        {
            std::vector<std::uint32_t> raw10(n, 0u);
            for (std::size_t i = 0; i < n; ++i)
                raw10[i] = pack_r10g10b10a2_b(sc.raw_b_q[i]);
            D3D11_SUBRESOURCE_DATA init_r {};
            init_r.pSysMem = raw10.data();
            init_r.SysMemPitch = sc.w * sizeof(std::uint32_t);
            if (sc.raw_fmt == DXGI_FORMAT_R10G10B10A2_TYPELESS)
            {
                D3D11_TEXTURE2D_DESC twin_desc = td;
                twin_desc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
                ComPtr<ID3D11Texture2D> twin_tex;
                if (FAILED(dev->CreateTexture2D(&twin_desc, &init_r, twin_tex.GetAddressOf())))
                    return false;
                if (FAILED(dev->CreateTexture2D(&td, nullptr, in_raw_tex.GetAddressOf())))
                    return false;
                ctx->CopyResource(in_raw_tex.Get(), twin_tex.Get());
            }
            else
            {
                if (FAILED(dev->CreateTexture2D(&td, &init_r, in_raw_tex.GetAddressOf())))
                    return false;
            }
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC srv_d {};
        srv_d.Format = srv_fmt;
        srv_d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srv_d.Texture2D.MipLevels = 1u;
        ComPtr<ID3D11ShaderResourceView> in_raw_srv;
        if (FAILED(dev->CreateShaderResourceView(in_raw_tex.Get(), &srv_d,
                                                 in_raw_srv.GetAddressOf())))
            return false;

        // 4. out_mv (R16G16_FLOAT) & out_depth (R32_FLOAT)
        td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        td.Format = DXGI_FORMAT_R16G16_FLOAT;
        ComPtr<ID3D11Texture2D> out_mv_tex;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, out_mv_tex.GetAddressOf())))
            return false;
        ComPtr<ID3D11UnorderedAccessView> out_mv_uav;
        if (FAILED(dev->CreateUnorderedAccessView(out_mv_tex.Get(), nullptr,
                                                  out_mv_uav.GetAddressOf())))
            return false;

        td.Format = DXGI_FORMAT_R32_FLOAT;
        ComPtr<ID3D11Texture2D> out_depth_tex;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, out_depth_tex.GetAddressOf())))
            return false;
        ComPtr<ID3D11UnorderedAccessView> out_depth_uav;
        if (FAILED(dev->CreateUnorderedAccessView(out_depth_tex.Get(), nullptr,
                                                  out_depth_uav.GetAddressOf())))
            return false;

        // 5. CB (48 B)
        const Dilate3cCbData cb_data {
            static_cast<int>(sc.radius),
            kDilate3aDefaultMinRelJump,
            kDilate3aDefaultSlopeMargin,
            sc.wx2,
            sc.wy2,
            sc.static_rel_jump,
            sc.mv_to_disp_x,
            sc.mv_to_disp_y,
            sc.display_w,
            sc.display_h,
            sc.vel_deadzone_px,
            sc.vel_half_scale
        };
        D3D11_BUFFER_DESC bd {};
        bd.ByteWidth = sizeof(Dilate3cCbData);
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA init_cb {};
        init_cb.pSysMem = &cb_data;
        ComPtr<ID3D11Buffer> cb;
        if (FAILED(dev->CreateBuffer(&bd, &init_cb, cb.GetAddressOf())))
            return false;

        ID3D11Buffer *cb0 = cb.Get();
        ID3D11ShaderResourceView *srvs[3] = {
            in_depth_srv.Get(), in_mv_srv.Get(), in_raw_srv.Get()
        };
        ID3D11UnorderedAccessView *uavs[2] = {
            out_mv_uav.Get(), out_depth_uav.Get()
        };
        UINT keep[2] = { static_cast<UINT>(-1), static_cast<UINT>(-1) };

        ctx->CSSetShader(cs.Get(), nullptr, 0u);
        ctx->CSSetConstantBuffers(0u, 1u, &cb0);
        ctx->CSSetShaderResources(0u, 3u, srvs);
        ctx->CSSetUnorderedAccessViews(0u, 2u, uavs, keep);
        ctx->Dispatch((sc.w + 7u) / 8u, (sc.h + 7u) / 8u, 1u);

        ID3D11UnorderedAccessView *null_uavs[2] = { nullptr, nullptr };
        ctx->CSSetUnorderedAccessViews(0u, 2u, null_uavs, nullptr);
        ID3D11ShaderResourceView *null_srvs[3] = { nullptr, nullptr, nullptr };
        ctx->CSSetShaderResources(0u, 3u, null_srvs);
        ID3D11Buffer *null_cb = nullptr;
        ctx->CSSetConstantBuffers(0u, 1u, &null_cb);

        // 6. Readback staging
        D3D11_TEXTURE2D_DESC sd = td;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0u;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.Format = DXGI_FORMAT_R32_FLOAT;
        ComPtr<ID3D11Texture2D> st_d;
        if (FAILED(dev->CreateTexture2D(&sd, nullptr, st_d.GetAddressOf())))
            return false;
        sd.Format = DXGI_FORMAT_R16G16_FLOAT;
        ComPtr<ID3D11Texture2D> st_m;
        if (FAILED(dev->CreateTexture2D(&sd, nullptr, st_m.GetAddressOf())))
            return false;

        ctx->CopyResource(st_d.Get(), out_depth_tex.Get());
        ctx->CopyResource(st_m.Get(), out_mv_tex.Get());

        D3D11_MAPPED_SUBRESOURCE map_d {};
        if (FAILED(ctx->Map(st_d.Get(), 0u, D3D11_MAP_READ, 0u, &map_d)))
            return false;
        for (std::uint32_t y = 0u; y < sc.h; ++y)
        {
            const std::uint8_t *row =
                static_cast<const std::uint8_t *>(map_d.pData) +
                static_cast<std::size_t>(y) * map_d.RowPitch;
            std::memcpy(out_depth.data() + static_cast<std::size_t>(y) * sc.w,
                        row, sc.w * sizeof(float));
        }
        ctx->Unmap(st_d.Get(), 0u);

        D3D11_MAPPED_SUBRESOURCE map_m {};
        if (FAILED(ctx->Map(st_m.Get(), 0u, D3D11_MAP_READ, 0u, &map_m)))
            return false;
        for (std::uint32_t y = 0u; y < sc.h; ++y)
        {
            const auto *row = reinterpret_cast<const std::uint16_t *>(
                static_cast<const std::uint8_t *>(map_m.pData) +
                static_cast<std::size_t>(y) * map_m.RowPitch);
            for (std::uint32_t x = 0u; x < sc.w; ++x)
            {
                const std::size_t idx = static_cast<std::size_t>(y) * sc.w + x;
                out_mv_x[idx] = f16_to_f32(row[x * 2u + 0u]);
                out_mv_y[idx] = f16_to_f32(row[x * 2u + 1u]);
            }
        }
        ctx->Unmap(st_m.Get(), 0u);
        return true;
    }

    // 2027-01-01（3c 固定半径特化）：原始位读回（depth R32 + mv R16G16 半精度原始位），
    // 输出目标以 -999.0f 哨兵清零后派发，全路径 Unmap 且按 RowPitch 逐行拷贝。
    bool run_gpu_raw(const Scenario &sc, ID3D11ComputeShader *shader,
                     std::vector<std::uint32_t> &out_depth_bits,
                     std::vector<std::uint16_t> &out_mv_half,
                     std::uint64_t &out_sentinel_hits) const
    {
        const std::size_t n = static_cast<std::size_t>(sc.w) * sc.h;
        out_depth_bits.assign(n, 0u);
        out_mv_half.assign(n * 2u, 0u);
        out_sentinel_hits = 0u;
        if (shader == nullptr)
            return false;

        const DXGI_FORMAT srv_fmt = static_cast<DXGI_FORMAT>(
            dilate_raw_motion_srv_format(static_cast<std::uint32_t>(sc.raw_fmt)));
        if (srv_fmt == DXGI_FORMAT_UNKNOWN)
            return false;

        // 1. in_depth (R32_FLOAT)
        D3D11_TEXTURE2D_DESC td {};
        td.Width = sc.w;
        td.Height = sc.h;
        td.MipLevels = 1u;
        td.ArraySize = 1u;
        td.Format = DXGI_FORMAT_R32_FLOAT;
        td.SampleDesc.Count = 1u;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init_d {};
        init_d.pSysMem = sc.depth.data();
        init_d.SysMemPitch = sc.w * sizeof(float);
        ComPtr<ID3D11Texture2D> in_depth_tex;
        if (FAILED(dev->CreateTexture2D(&td, &init_d, in_depth_tex.GetAddressOf())))
            return false;
        ComPtr<ID3D11ShaderResourceView> in_depth_srv;
        if (FAILED(dev->CreateShaderResourceView(in_depth_tex.Get(), nullptr,
                                                 in_depth_srv.GetAddressOf())))
            return false;

        // 2. in_mv (R16G16_FLOAT)
        std::vector<std::uint16_t> mv_half(n * 2u, 0u);
        for (std::size_t i = 0; i < n; ++i)
        {
            mv_half[i * 2u + 0u] = f32_to_f16(sc.mv_x[i]);
            mv_half[i * 2u + 1u] = f32_to_f16(sc.mv_y[i]);
        }
        td.Format = DXGI_FORMAT_R16G16_FLOAT;
        D3D11_SUBRESOURCE_DATA init_m {};
        init_m.pSysMem = mv_half.data();
        init_m.SysMemPitch = sc.w * sizeof(std::uint16_t) * 2u;
        ComPtr<ID3D11Texture2D> in_mv_tex;
        if (FAILED(dev->CreateTexture2D(&td, &init_m, in_mv_tex.GetAddressOf())))
            return false;
        ComPtr<ID3D11ShaderResourceView> in_mv_srv;
        if (FAILED(dev->CreateShaderResourceView(in_mv_tex.Get(), nullptr,
                                                 in_mv_srv.GetAddressOf())))
            return false;

        // 3. in_motion_raw（TYPELESS(23) 经 UNORM(24) typed 孪生 CopyResource 初始化）
        ComPtr<ID3D11Texture2D> in_raw_tex;
        td.Format = sc.raw_fmt;
        if (sc.raw_fmt == DXGI_FORMAT_R16G16B16A16_UNORM)
        {
            std::vector<std::uint64_t> raw16(n, 0u);
            for (std::size_t i = 0; i < n; ++i)
                raw16[i] = pack_r16g16b16a16_b(static_cast<std::uint16_t>(sc.raw_b_q[i]));
            D3D11_SUBRESOURCE_DATA init_r {};
            init_r.pSysMem = raw16.data();
            init_r.SysMemPitch = sc.w * sizeof(std::uint64_t);
            if (FAILED(dev->CreateTexture2D(&td, &init_r, in_raw_tex.GetAddressOf())))
                return false;
        }
        else
        {
            std::vector<std::uint32_t> raw10(n, 0u);
            for (std::size_t i = 0; i < n; ++i)
                raw10[i] = pack_r10g10b10a2_b(sc.raw_b_q[i]);
            D3D11_SUBRESOURCE_DATA init_r {};
            init_r.pSysMem = raw10.data();
            init_r.SysMemPitch = sc.w * sizeof(std::uint32_t);
            if (sc.raw_fmt == DXGI_FORMAT_R10G10B10A2_TYPELESS)
            {
                D3D11_TEXTURE2D_DESC twin_desc = td;
                twin_desc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
                ComPtr<ID3D11Texture2D> twin_tex;
                if (FAILED(dev->CreateTexture2D(&twin_desc, &init_r, twin_tex.GetAddressOf())))
                    return false;
                if (FAILED(dev->CreateTexture2D(&td, nullptr, in_raw_tex.GetAddressOf())))
                    return false;
                ctx->CopyResource(in_raw_tex.Get(), twin_tex.Get());
            }
            else
            {
                if (FAILED(dev->CreateTexture2D(&td, &init_r, in_raw_tex.GetAddressOf())))
                    return false;
            }
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC srv_d {};
        srv_d.Format = srv_fmt;
        srv_d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srv_d.Texture2D.MipLevels = 1u;
        ComPtr<ID3D11ShaderResourceView> in_raw_srv;
        if (FAILED(dev->CreateShaderResourceView(in_raw_tex.Get(), &srv_d,
                                                 in_raw_srv.GetAddressOf())))
            return false;

        // 4. out_mv (R16G16_FLOAT) & out_depth (R32_FLOAT)
        td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        td.Format = DXGI_FORMAT_R16G16_FLOAT;
        ComPtr<ID3D11Texture2D> out_mv_tex;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, out_mv_tex.GetAddressOf())))
            return false;
        ComPtr<ID3D11UnorderedAccessView> out_mv_uav;
        if (FAILED(dev->CreateUnorderedAccessView(out_mv_tex.Get(), nullptr,
                                                  out_mv_uav.GetAddressOf())))
            return false;

        td.Format = DXGI_FORMAT_R32_FLOAT;
        ComPtr<ID3D11Texture2D> out_depth_tex;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, out_depth_tex.GetAddressOf())))
            return false;
        ComPtr<ID3D11UnorderedAccessView> out_depth_uav;
        if (FAILED(dev->CreateUnorderedAccessView(out_depth_tex.Get(), nullptr,
                                                  out_depth_uav.GetAddressOf())))
            return false;

        // 5. CB (48 B)
        const Dilate3cCbData cb_data {
            static_cast<int>(sc.radius),
            kDilate3aDefaultMinRelJump,
            kDilate3aDefaultSlopeMargin,
            sc.wx2,
            sc.wy2,
            sc.static_rel_jump,
            sc.mv_to_disp_x,
            sc.mv_to_disp_y,
            sc.display_w,
            sc.display_h,
            sc.vel_deadzone_px,
            sc.vel_half_scale
        };
        D3D11_BUFFER_DESC bd {};
        bd.ByteWidth = sizeof(Dilate3cCbData);
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA init_cb {};
        init_cb.pSysMem = &cb_data;
        ComPtr<ID3D11Buffer> cb;
        if (FAILED(dev->CreateBuffer(&bd, &init_cb, cb.GetAddressOf())))
            return false;

        const FLOAT sentinel[4] = { -999.0f, -999.0f, -999.0f, -999.0f };
        ctx->ClearUnorderedAccessViewFloat(out_mv_uav.Get(), sentinel);
        ctx->ClearUnorderedAccessViewFloat(out_depth_uav.Get(), sentinel);

        ID3D11Buffer *cb0 = cb.Get();
        ID3D11ShaderResourceView *srvs[3] = {
            in_depth_srv.Get(), in_mv_srv.Get(), in_raw_srv.Get()
        };
        ID3D11UnorderedAccessView *uavs[2] = {
            out_mv_uav.Get(), out_depth_uav.Get()
        };
        UINT keep[2] = { static_cast<UINT>(-1), static_cast<UINT>(-1) };

        ctx->CSSetShader(shader, nullptr, 0u);
        ctx->CSSetConstantBuffers(0u, 1u, &cb0);
        ctx->CSSetShaderResources(0u, 3u, srvs);
        ctx->CSSetUnorderedAccessViews(0u, 2u, uavs, keep);
        ctx->Dispatch((sc.w + 7u) / 8u, (sc.h + 7u) / 8u, 1u);

        ID3D11UnorderedAccessView *null_uavs[2] = { nullptr, nullptr };
        ctx->CSSetUnorderedAccessViews(0u, 2u, null_uavs, nullptr);
        ID3D11ShaderResourceView *null_srvs[3] = { nullptr, nullptr, nullptr };
        ctx->CSSetShaderResources(0u, 3u, null_srvs);
        ID3D11Buffer *null_cb = nullptr;
        ctx->CSSetConstantBuffers(0u, 1u, &null_cb);

        // 6. Readback staging 原始位（按 RowPitch 逐行拷贝，全部成功 Map 路径成对 Unmap）
        D3D11_TEXTURE2D_DESC sd = td;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0u;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.Format = DXGI_FORMAT_R32_FLOAT;
        ComPtr<ID3D11Texture2D> st_d;
        if (FAILED(dev->CreateTexture2D(&sd, nullptr, st_d.GetAddressOf())))
            return false;
        sd.Format = DXGI_FORMAT_R16G16_FLOAT;
        ComPtr<ID3D11Texture2D> st_m;
        if (FAILED(dev->CreateTexture2D(&sd, nullptr, st_m.GetAddressOf())))
            return false;

        ctx->CopyResource(st_d.Get(), out_depth_tex.Get());
        ctx->CopyResource(st_m.Get(), out_mv_tex.Get());

        D3D11_MAPPED_SUBRESOURCE map_d {};
        if (FAILED(ctx->Map(st_d.Get(), 0u, D3D11_MAP_READ, 0u, &map_d)))
            return false;
        for (std::uint32_t y = 0u; y < sc.h; ++y)
        {
            const std::uint8_t *row =
                static_cast<const std::uint8_t *>(map_d.pData) +
                static_cast<std::size_t>(y) * map_d.RowPitch;
            std::memcpy(out_depth_bits.data() + static_cast<std::size_t>(y) * sc.w,
                        row, sc.w * sizeof(std::uint32_t));
        }
        ctx->Unmap(st_d.Get(), 0u);

        D3D11_MAPPED_SUBRESOURCE map_m {};
        if (FAILED(ctx->Map(st_m.Get(), 0u, D3D11_MAP_READ, 0u, &map_m)))
            return false;
        for (std::uint32_t y = 0u; y < sc.h; ++y)
        {
            const std::uint8_t *row =
                static_cast<const std::uint8_t *>(map_m.pData) +
                static_cast<std::size_t>(y) * map_m.RowPitch;
            std::memcpy(out_mv_half.data() + static_cast<std::size_t>(y) * sc.w * 2u,
                        row, sc.w * sizeof(std::uint16_t) * 2u);
        }
        ctx->Unmap(st_m.Get(), 0u);

        const std::uint32_t sentinel_d = f32_bits(-999.0f);
        const std::uint16_t sentinel_h = f32_to_f16(-999.0f);
        for (std::size_t i = 0u; i < n; ++i)
        {
            if (out_depth_bits[i] == sentinel_d ||
                out_mv_half[2u * i] == sentinel_h ||
                out_mv_half[2u * i + 1u] == sentinel_h)
                ++out_sentinel_hits;
        }
        return true;
    }

    bool check_info_queue(std::uint64_t &out_errors, std::uint64_t &out_warnings) const
    {
        out_errors = 0u;
        out_warnings = 0u;
        if (!info_queue)
            return true;
        const UINT64 num = info_queue->GetNumStoredMessagesAllowedByRetrievalFilter();
        for (UINT64 i = 0u; i < num; ++i)
        {
            SIZE_T len = 0u;
            if (FAILED(info_queue->GetMessage(i, nullptr, &len)) || len == 0u)
                continue;
            std::vector<std::uint8_t> buf(len, 0u);
            auto *msg = reinterpret_cast<D3D11_MESSAGE *>(buf.data());
            if (FAILED(info_queue->GetMessage(i, msg, &len)))
                continue;
            if (msg->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION ||
                msg->Severity == D3D11_MESSAGE_SEVERITY_ERROR)
            {
                if (out_errors < 8u)
                    std::printf("D3D11 ERROR [id=%d]: %s\n", static_cast<int>(msg->ID),
                                msg->pDescription ? msg->pDescription : "(null)");
                ++out_errors;
            }
            else if (msg->Severity == D3D11_MESSAGE_SEVERITY_WARNING)
            {
                if (out_warnings < 8u)
                    std::printf("D3D11 WARN  [id=%d]: %s\n", static_cast<int>(msg->ID),
                                msg->pDescription ? msg->pDescription : "(null)");
                ++out_warnings;
            }
        }
        return (out_errors == 0u && out_warnings == 0u);
    }
};

const char *fmt_name(DXGI_FORMAT fmt) noexcept
{
    switch (fmt)
    {
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return "R10A2_TYPELESS(23)";
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10A2_UNORM(24)";
    case DXGI_FORMAT_R16G16B16A16_UNORM: return "R16_UNORM(11)";
    default: return "UNKNOWN";
    }
}

bool f32_eq_nan_aware(float a, float b) noexcept
{
    if (std::isnan(a) && std::isnan(b))
        return true;
    return f32_bits(a) == f32_bits(b);
}

std::uint64_t count_mismatches(const std::vector<float> &gd, const std::vector<float> &gmx,
                               const std::vector<float> &gmy, const std::vector<float> &cd,
                               const std::vector<float> &cmx, const std::vector<float> &cmy,
                               const char *label)
{
    std::uint64_t mm = 0u;
    for (std::size_t i = 0; i < cd.size(); ++i)
    {
        const bool d_eq = f32_eq_nan_aware(gd[i], cd[i]);
        const bool mx_eq = f32_eq_nan_aware(gmx[i], cmx[i]);
        const bool my_eq = f32_eq_nan_aware(gmy[i], cmy[i]);
        if (!d_eq || !mx_eq || !my_eq)
        {
            if (mm < 4u)
            {
                std::printf("  MISMATCH [%s] idx=%zu d=(gpu=%.6g/0x%08X cpu=%.6g/0x%08X) "
                            "mv=(%.4g,%.4g vs %.4g,%.4g)\n",
                            label, i, gd[i], f32_bits(gd[i]), cd[i], f32_bits(cd[i]),
                            gmx[i], gmy[i], cmx[i], cmy[i]);
            }
            ++mm;
        }
    }
    return mm;
}

ReportRow eval_scenario(const GpuRunner &gpu, const Scenario &sc,
                        std::vector<float> *out_3a_d = nullptr,
                        std::vector<float> *out_3c_d = nullptr,
                        std::vector<float> *out_3c_mx = nullptr,
                        std::vector<float> *out_3c_my = nullptr,
                        std::uint64_t occ_3a_pen = 0u,
                        std::uint64_t occ_3c_pen = 0u)
{
    const std::size_t n = static_cast<std::size_t>(sc.w) * sc.h;
    std::vector<float> ad(n, 0.0f), amx(n, 0.0f), amy(n, 0.0f);
    std::vector<float> bd(n, 0.0f), bmx(n, 0.0f), bmy(n, 0.0f);
    std::vector<float> cd(n, 0.0f), cmx(n, 0.0f), cmy(n, 0.0f);
    std::vector<float> gd, gmx, gmy;

    const DilateBoundary3aStats st_a = dilate_mv_boundary_3a_cpu(
        sc.depth.data(), sc.mv_x.data(), sc.mv_y.data(), sc.raw_b_f.data(),
        sc.w, sc.h, sc.radius, ad.data(), amx.data(), amy.data());
    const DilateBoundary3aStats st_b = dilate_mv_nearest_3b_cpu(
        sc.depth.data(), sc.mv_x.data(), sc.mv_y.data(), sc.raw_b_f.data(),
        sc.w, sc.h, sc.radius, bd.data(), bmx.data(), bmy.data(),
        kDilate3aDefaultMinRelJump, kDilate3aDefaultSlopeMargin,
        sc.wx2, sc.wy2, sc.static_rel_jump);
    const DilateBoundary3aStats st_c = dilate_mv_vel_3c_cpu(
        sc.depth.data(), sc.mv_x.data(), sc.mv_y.data(), sc.raw_b_f.data(),
        sc.w, sc.h, sc.radius, cd.data(), cmx.data(), cmy.data(),
        kDilate3aDefaultMinRelJump, kDilate3aDefaultSlopeMargin,
        sc.wx2, sc.wy2, sc.static_rel_jump,
        sc.mv_to_disp_x, sc.mv_to_disp_y,
        sc.display_w, sc.display_h,
        sc.vel_deadzone_px, sc.vel_half_scale);
    const std::uint64_t legacy_mod = dilate_mv_legacy_cpu(
        sc.depth.data(), sc.raw_b_f.data(), sc.w, sc.h, sc.radius);

    const bool gpu_ok = gpu.run_gpu(sc, gd, gmx, gmy);
    CHECK(gpu_ok);
    const std::uint64_t mm = gpu_ok ? count_mismatches(gd, gmx, gmy, cd, cmx, cmy, sc.name.c_str())
                                    : n;
    CHECK(mm == 0u);

    ReportRow row;
    row.scenario = sc.name;
    row.spec = std::to_string(sc.w) + "x" + std::to_string(sc.h) + "->" +
               std::to_string(sc.display_w) + "x" + std::to_string(sc.display_h) +
               " r=" + std::to_string(sc.radius) + " " + fmt_name(sc.raw_fmt);
    row.fg_pixels = st_c.fg_pixels;
    row.legacy_bg_modified = legacy_mod;
    row.d3a_bg_modified = st_a.bg_modified_pixels;
    row.d3b_bg_modified = st_b.bg_modified_pixels;
    row.d3c_bg_modified = st_c.bg_modified_pixels;
    row.occ_3a_pen = occ_3a_pen;
    row.occ_3c_pen = occ_3c_pen;
    row.gpu_cpu_mismatches = mm;

    std::printf("[%-32s] %-46s leg=%llu 3a=%llu 3b=%llu 3c=%llu pen=(%llu/%llu) mm=%llu\n",
                row.scenario.c_str(), row.spec.c_str(),
                static_cast<unsigned long long>(row.legacy_bg_modified),
                static_cast<unsigned long long>(row.d3a_bg_modified),
                static_cast<unsigned long long>(row.d3b_bg_modified),
                static_cast<unsigned long long>(row.d3c_bg_modified),
                static_cast<unsigned long long>(row.occ_3a_pen),
                static_cast<unsigned long long>(row.occ_3c_pen),
                static_cast<unsigned long long>(row.gpu_cpu_mismatches));

    if (out_3a_d != nullptr)
        *out_3a_d = std::move(ad);
    if (out_3c_d != nullptr)
        *out_3c_d = std::move(cd);
    if (out_3c_mx != nullptr)
        *out_3c_mx = std::move(cmx);
    if (out_3c_my != nullptr)
        *out_3c_my = std::move(cmy);
    return row;
}

std::uint64_t expected_rect_border(std::uint32_t rw, std::uint32_t rh, std::uint32_t r)
{
    return static_cast<std::uint64_t>(rw + 2u * r) * (rh + 2u * r) -
           static_cast<std::uint64_t>(rw) * rh;
}

std::uint64_t expected_rect_border_xy(std::uint32_t rw, std::uint32_t rh,
                                      std::uint32_t rx, std::uint32_t ry)
{
    return static_cast<std::uint64_t>(rw + 2u * rx) * (rh + 2u * ry) -
           static_cast<std::uint64_t>(rw) * rh;
}

void write_report(const std::string &path, const std::string &driver_name,
                  const std::vector<ReportRow> &rows)
{
    std::ofstream ofs(path, std::ios::out | std::ios::trunc);
    if (!ofs)
    {
        std::printf("ERROR: failed to open report path: %s\n", path.c_str());
        ++g_failures;
        return;
    }
    ofs << "# DLSS-G 角色边缘自适应膨胀 · 第三轮 `3c · 宽度` 离线对照报告\n\n";
    ofs << "- 生成工具：`NgxDlssGDilate3cTest.exe`\n";
    ofs << "- D3D11 设备：`" << driver_name << "`\n";
    ofs << "- 共享着色器：`Dx11FsrBridge/NgxDlssGDilateHlsl.h` (`kDilateMvVel3cHlsl`)\n";
    ofs << "- 参数默认：`min_rel_jump=" << kDilate3aDefaultMinRelJump
        << "`, `slope_margin=" << kDilate3aDefaultSlopeMargin
        << "`, `static_rel_jump=" << kDilate3bDefaultStaticRelJump
        << "`, `vel_deadzone_px=" << kDilate3cDefaultVelDeadzonePx
        << "`, `vel_half_scale=" << kDilate3cDefaultVelHalfScale << "`\n";
    ofs << "- 验收：`checks=" << g_checks << ", failures=" << g_failures << "`\n\n";
    ofs << "| 场景 | 输入→显示 / 半径 / 格式 | 前景像素 | legacy 改写 | 3a 改写 | 3b 改写 | 3c 改写 | 穿透(3a/3c) | GPU vs CPU 失配 |\n";
    ofs << "|---|---|---:|---:|---:|---:|---:|---:|---:|\n";
    for (const ReportRow &r : rows)
    {
        ofs << "| " << r.scenario
            << " | `" << r.spec << "`"
            << " | " << r.fg_pixels
            << " | " << r.legacy_bg_modified
            << " | " << r.d3a_bg_modified
            << " | " << r.d3b_bg_modified
            << " | " << r.d3c_bg_modified
            << " | " << r.occ_3a_pen << " / " << r.occ_3c_pen
            << " | " << r.gpu_cpu_mismatches
            << " |\n";
    }
    std::printf("Report written to: %s\n", path.c_str());
}

void build_rect(Scenario &sc, std::uint32_t x0, std::uint32_t y0,
                std::uint32_t rw, std::uint32_t rh, float mx, float my)
{
    for (std::uint32_t y = y0; y < y0 + rh; ++y)
    {
        for (std::uint32_t x = x0; x < x0 + rw; ++x)
        {
            const bool edge = (x == x0 || x == x0 + rw - 1u || y == y0 || y == y0 + rh - 1u);
            sc.set_fg(x, y, edge ? 0.6f : 0.9f, mx, my);
        }
    }
}

// ---- 2027-01-01（DLSS-G 3c 固定半径特化）：DILATE_FIXED_R=1..8 GPU 逐位/CPU 对照测试辅助 ----

bool compile_spec_shader(ID3D11Device *dev, std::uint32_t r,
                         ComPtr<ID3D11ComputeShader> &out)
{
    char r_str[4] {};
    std::snprintf(r_str, sizeof(r_str), "%u", r);
    D3D_SHADER_MACRO macros[2] = {
        { "DILATE_FIXED_R", r_str },
        { nullptr, nullptr }
    };
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> err;
    const HRESULT hr = D3DCompile(kDilateMvVel3cSpecHlsl,
                                  sizeof(kDilateMvVel3cSpecHlsl) - 1,
                                  "ngx_dlssg_dilate_mv_3c_spec", macros, nullptr,
                                  "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0u,
                                  blob.GetAddressOf(), err.GetAddressOf());
    if (FAILED(hr) || !blob)
    {
        const char *msg = (err && err->GetBufferPointer())
                              ? static_cast<const char *>(err->GetBufferPointer())
                              : "(no message)";
        std::printf("ERROR: spec D3DCompile r=%u failed hr=0x%08lX: %s\n",
                    r, static_cast<unsigned long>(hr), msg);
        return false;
    }
    if (FAILED(dev->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(),
                                        nullptr, out.ReleaseAndGetAddressOf())) || !out)
    {
        out.Reset();
        return false;
    }
    return true;
}

struct SpecVerifyStats
{
    std::uint64_t changed = 0u;
    std::uint64_t depth_diff = 0u;
    std::uint64_t mv_diff = 0u;
    std::uint64_t cpu_mismatch = 0u;
    std::uint64_t sentinel_old = 0u;
    std::uint64_t sentinel_spec = 0u;
};

struct SpecRunOutputs
{
    std::vector<std::uint32_t> depth_bits;
    std::vector<std::uint16_t> mv_half;
    SpecVerifyStats stats;
};

bool verify_spec_scene(const GpuRunner &gpu, ID3D11ComputeShader *spec_cs,
                       const Scenario &sc, std::uint32_t fixed_r,
                       std::uint64_t min_changed, SpecRunOutputs *out = nullptr)
{
    CHECK(sc.radius == fixed_r);
    const std::size_t n = static_cast<std::size_t>(sc.w) * sc.h;
    std::vector<std::uint32_t> old_d;
    std::vector<std::uint32_t> sp_d;
    std::vector<std::uint16_t> old_m;
    std::vector<std::uint16_t> sp_m;
    std::uint64_t old_sent = 0u;
    std::uint64_t sp_sent = 0u;

    const bool old_ok = gpu.run_gpu_raw(sc, gpu.cs.Get(), old_d, old_m, old_sent);
    CHECK(old_ok);
    const bool sp_ok = gpu.run_gpu_raw(sc, spec_cs, sp_d, sp_m, sp_sent);
    CHECK(sp_ok);
    if (!old_ok || !sp_ok)
        return false;

    SpecVerifyStats st {};
    st.sentinel_old = old_sent;
    st.sentinel_spec = sp_sent;
    CHECK(old_sent == 0u);
    CHECK(sp_sent == 0u);

    // 1) 对原 kDilateMvVel3cHlsl GPU 输出做严格逐位比较（depth R32 + mv R16G16 原始位，0 diff）。
    for (std::size_t i = 0u; i < n; ++i)
    {
        if (old_d[i] != sp_d[i])
        {
            if (st.depth_diff < 4u)
                std::printf("  SPEC_DEPTH_DIFF [%s] idx=%zu old=0x%08X spec=0x%08X\n",
                            sc.name.c_str(), i, old_d[i], sp_d[i]);
            ++st.depth_diff;
        }
        if (old_m[2u * i] != sp_m[2u * i] || old_m[2u * i + 1u] != sp_m[2u * i + 1u])
        {
            if (st.mv_diff < 4u)
                std::printf("  SPEC_MV_DIFF [%s] idx=%zu old=(0x%04X,0x%04X) spec=(0x%04X,0x%04X)\n",
                            sc.name.c_str(), i, old_m[2u * i], old_m[2u * i + 1u],
                            sp_m[2u * i], sp_m[2u * i + 1u]);
            ++st.mv_diff;
        }
    }
    CHECK(st.depth_diff == 0u);
    CHECK(st.mv_diff == 0u);

    // 2) 对 dilate_mv_vel_3c_cpu 逐像素 0 mismatch（NaN 语义等价的按位比较）。
    std::vector<float> cd(n, 0.0f);
    std::vector<float> cmx(n, 0.0f);
    std::vector<float> cmy(n, 0.0f);
    (void)dilate_mv_vel_3c_cpu(
        sc.depth.data(), sc.mv_x.data(), sc.mv_y.data(), sc.raw_b_f.data(),
        sc.w, sc.h, sc.radius, cd.data(), cmx.data(), cmy.data(),
        kDilate3aDefaultMinRelJump, kDilate3aDefaultSlopeMargin,
        sc.wx2, sc.wy2, sc.static_rel_jump,
        sc.mv_to_disp_x, sc.mv_to_disp_y,
        sc.display_w, sc.display_h,
        sc.vel_deadzone_px, sc.vel_half_scale);
    for (std::size_t i = 0u; i < n; ++i)
    {
        const float gd = bits_to_f32(sp_d[i]);
        const float gmx = f16_to_f32(sp_m[2u * i]);
        const float gmy = f16_to_f32(sp_m[2u * i + 1u]);
        if (!f32_eq_nan_aware(gd, cd[i]) ||
            !f32_eq_nan_aware(gmx, cmx[i]) ||
            !f32_eq_nan_aware(gmy, cmy[i]))
        {
            if (st.cpu_mismatch < 4u)
                std::printf("  SPEC_CPU_MISMATCH [%s] idx=%zu gpu_d=0x%08X/%.6g "
                            "cpu_d=0x%08X/%.6g gpu_mv=%.4g,%.4g cpu_mv=%.4g,%.4g\n",
                            sc.name.c_str(), i, sp_d[i], gd, f32_bits(cd[i]), cd[i],
                            gmx, gmy, cmx[i], cmy[i]);
            ++st.cpu_mismatch;
        }
    }
    CHECK(st.cpu_mismatch == 0u);

    // 3) 与输入比较统计改写像素数（原始位差异）。
    for (std::size_t i = 0u; i < n; ++i)
    {
        const std::uint32_t in_d = f32_bits(sc.depth[i]);
        const std::uint16_t in_mx = f32_to_f16(sc.mv_x[i]);
        const std::uint16_t in_my = f32_to_f16(sc.mv_y[i]);
        if (sp_d[i] != in_d || sp_m[2u * i] != in_mx || sp_m[2u * i + 1u] != in_my)
            ++st.changed;
    }
    CHECK(st.changed >= min_changed);

    std::printf("[spec r=%u %-34s %-14s] changed=%llu depth_diff=%llu mv_diff=%llu "
                "cpu_mm=%llu sent=%llu\n",
                fixed_r, sc.name.c_str(), fmt_name(sc.raw_fmt),
                static_cast<unsigned long long>(st.changed),
                static_cast<unsigned long long>(st.depth_diff),
                static_cast<unsigned long long>(st.mv_diff),
                static_cast<unsigned long long>(st.cpu_mismatch),
                static_cast<unsigned long long>(st.sentinel_spec));

    if (out != nullptr)
    {
        out->depth_bits = std::move(sp_d);
        out->mv_half = std::move(sp_m);
        out->stats = st;
    }
    return st.depth_diff == 0u && st.mv_diff == 0u && st.cpu_mismatch == 0u &&
           st.sentinel_old == 0u && st.sentinel_spec == 0u && st.changed >= min_changed;
}

Scenario make_spec_extreme_67x37(const std::string &name, DXGI_FORMAT fmt, std::uint32_t r)
{
    Scenario sc(name, 67u, 37u, r, fmt, 0.0f, 67u, 37u, 67.0f, 37.0f);
    const float neg_zero = bits_to_f32(0x80000000u);
    const float pos_zero = 0.0f;
    const float nan_v = bits_to_f32(0x7FC00000u);
    const float pinf_v = bits_to_f32(0x7F800000u);
    const float ninf_v = bits_to_f32(0xFF800000u);
    const std::uint32_t th_hi = (fmt == DXGI_FORMAT_R16G16B16A16_UNORM) ? 32768u : 512u;
    const std::uint32_t th_lo = th_hi - 1u;
    const float inv_w = 1.0f / static_cast<float>(sc.w);

    // 全图 ±0.0 交替（无前景），覆盖 -0/+0 与正深度跨线程混合。
    for (std::uint32_t y = 0u; y < sc.h; ++y)
    {
        for (std::uint32_t x = 0u; x < sc.w; ++x)
            sc.set_px(x, y, ((x + y) & 1u) ? neg_zero : pos_zero, 0.0f, 0.0f, 0u);
    }

    sc.set_px(18u, 1u, 0.5f, 8.0f * inv_w, 0.0f, 0u);
    sc.set_px(19u, 1u, 0.5f, 8.0f * inv_w, 0.0f, 0u);
    sc.set_px(18u, 2u, 0.5f, 8.0f * inv_w, 0.0f, 0u);

    sc.set_px(34u, 2u, -0.25f, 0.0f, 0.0f, 0u);
    sc.set_px(35u, 2u, 0.7f, 12.0f * inv_w, 0.0f, th_hi);
    sc.set_px(36u, 2u, 0.7f, 12.0f * inv_w, 0.0f, th_lo);

    sc.set_px(10u, 18u, nan_v, 0.0f, 0.0f, 0u);
    sc.set_px(11u, 18u, 0.6f, 10.0f * inv_w, 0.0f, th_hi);
    sc.set_px(26u, 18u, pinf_v, 0.0f, 0.0f, 0u);
    sc.set_px(27u, 18u, 0.8f, 10.0f * inv_w, 0.0f, th_hi);
    sc.set_px(42u, 18u, ninf_v, 0.0f, 0.0f, 0u);
    sc.set_px(43u, 18u, 0.4f, 10.0f * inv_w, 0.0f, th_hi);

    // ±Inf / NaN MV 前景（触发 3c fail-open 满半径保护，覆盖原始位一致）。
    sc.set_fg(32u, 28u, 0.78f, std::numeric_limits<float>::quiet_NaN(), 0.0f);
    sc.set_fg(46u, 28u, 0.82f, std::numeric_limits<float>::infinity(), 0.0f);
    sc.set_fg(56u, 28u, 0.74f, 0.0f, -std::numeric_limits<float>::infinity());

    // 右下纯越界线程相邻区域（67x37 非 8 倍数：最后 group 覆盖到 71x39）。
    sc.set_px(64u, 34u, neg_zero, 0.0f, 0.0f, 0u);
    sc.set_px(65u, 35u, pos_zero, 0.0f, 0.0f, 0u);
    sc.set_px(66u, 36u, 0.6f, 10.0f * inv_w, 0.0f, 0u);
    return sc;
}

Scenario make_spec_static_neighbors(const std::string &name, DXGI_FORMAT fmt, std::uint32_t r)
{
    Scenario sc(name, 67u, 37u, r, fmt, 0.8f, 67u, 37u, 67.0f, 37.0f);
    const float neg_fin = -0.25f;
    const float nan_v = bits_to_f32(0x7FC00000u);
    const float pinf_v = bits_to_f32(0x7F800000u);
    const float ninf_v = bits_to_f32(0xFF800000u);
    // Region 1: 负有限邻居 (-0.25f) 触发静态边界，使 NaN 核心采纳边界点。
    sc.set_px(16u, 16u, nan_v, 0.0f, 0.0f, 0u);
    sc.set_px(17u, 16u, 0.8f, 4.0f / 67.0f, 0.0f, 0u);
    sc.set_px(17u, 17u, neg_fin, 0.0f, 0.0f, 0u);
    // Region 2: 邻居全为 -Inf/+Inf/NaN，不触发静态边界，+Inf 核心保持原值。
    sc.set_px(40u, 16u, pinf_v, 0.0f, 0.0f, 0u);
    sc.set_px(41u, 16u, 0.8f, 4.0f / 67.0f, 0.0f, 0u);
    sc.set_px(41u, 17u, ninf_v, 0.0f, 0.0f, 0u);
    sc.set_px(42u, 17u, pinf_v, 0.0f, 0.0f, 0u);
    sc.set_px(40u, 17u, nan_v, 0.0f, 0.0f, 0u);
    return sc;
}

Scenario make_spec_reverse_tie(const std::string &name, DXGI_FORMAT fmt, std::uint32_t r)
{
    Scenario sc(name, 67u, 37u, r, fmt, 0.5f, 67u, 37u, 67.0f, 37.0f);
    sc.set_fg(15u, 15u, 0.9f, 0.25f, 0.0f);
    sc.set_fg(16u, 16u, 0.9f, -0.25f, 0.0f);
    return sc;
}

Scenario make_spec_boundary_67x37(const std::string &name, DXGI_FORMAT fmt, std::uint32_t r,
                                  float dx, float dy, float base,
                                  float deadzone, bool zero_scale)
{
    Scenario sc(name, 67u, 37u, r, fmt, 0.5f, 2048u, 2048u,
                zero_scale ? 0.0f : 2048.0f, 2048.0f, 1u, 1u,
                kDilate3bDefaultStaticRelJump, deadzone, kDilate3cDefaultVelHalfScale);
    if (base != 0.0f)
        sc.fill_bg_mv(base, 0.0f);
    sc.set_px(16u, 16u, 0.9f, base + dx / 2048.0f, dy / 2048.0f, 0u);
    return sc;
}

Scenario make_spec_aniso_weight(const std::string &name, DXGI_FORMAT fmt, std::uint32_t r)
{
    // 非 16:9 160x90 -> 240x90 (wx2=9, wy2=4)：p=(40,40) 同时有右侧 A=(41,40) d=0.8
    // 与下侧 B=(40,41) d=0.7；各向异性下 B 距离^2=1*wy2=4 < A 距离^2=1*wx2=9，必选 B；
    // 若权重退化为 1,1 则二者距离^2 均为 1，A 因 d 更大(0.8>0.7)胜出，可检出权重错误。
    Scenario sc(name, 160u, 90u, r, fmt, 0.1f, 240u, 90u, 240.0f, 90.0f, 9u, 4u,
                kDilate3bDefaultStaticRelJump, kDilate3cDefaultVelDeadzonePx,
                kDilate3cDefaultVelHalfScale);
    sc.set_fg(41u, 40u, 0.8f, 0.05f, 0.0f);
    sc.set_fg(40u, 41u, 0.7f, -0.05f, 0.0f);
    return sc;
}

Scenario make_spec_aniso_rect(const std::string &name, DXGI_FORMAT fmt, std::uint32_t r)
{
    Scenario sc(name, 160u, 90u, r, fmt, 0.1f, 240u, 90u, 240.0f, 90.0f, 9u, 4u,
                kDilate3bDefaultStaticRelJump, kDilate3cDefaultVelDeadzonePx,
                kDilate3cDefaultVelHalfScale);
    build_rect(sc, 60u, 30u, 40u, 30u, 256.0f, 0.0f);
    return sc;
}

void test_spec_compile_failures()
{
    auto try_compile = [](const char *def_r, const char *name) -> HRESULT
    {
        ComPtr<ID3DBlob> blob;
        ComPtr<ID3DBlob> err;
        D3D_SHADER_MACRO macros[2] = {};
        const D3D_SHADER_MACRO *pm = nullptr;
        if (def_r != nullptr)
        {
            macros[0].Name = "DILATE_FIXED_R";
            macros[0].Definition = def_r;
            macros[1].Name = nullptr;
            macros[1].Definition = nullptr;
            pm = macros;
        }
        return D3DCompile(kDilateMvVel3cSpecHlsl, sizeof(kDilateMvVel3cSpecHlsl) - 1,
                          name, pm, nullptr, "main", "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0u,
                          blob.GetAddressOf(), err.GetAddressOf());
    };
    CHECK(FAILED(try_compile(nullptr, "spec_neg_undef")));
    CHECK(FAILED(try_compile("0", "spec_neg_0")));
    CHECK(FAILED(try_compile("9", "spec_neg_9")));
}

void verify_spec_r_suite(const GpuRunner &gpu, std::uint32_t r,
                         ID3D11ComputeShader *spec_cs)
{
    const DXGI_FORMAT fmts[2] = {
        DXGI_FORMAT_R16G16B16A16_UNORM,
        DXGI_FORMAT_R10G10B10A2_TYPELESS
    };
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float pinf = std::numeric_limits<float>::infinity();
    const float ninf = -pinf;

    struct BoundaryCase
    {
        const char *name;
        float dx;
        float dy;
        int adopt;
        float base;
        float deadzone;
        bool zero_scale;
    };
    const BoundaryCase bcs[] = {
        { "below", 1.9990234375f, 0.0f, 0, 0.0f, kDilate3cDefaultVelDeadzonePx, false },
        { "equal", 2.0f, 0.0f, 1, 0.0f, kDilate3cDefaultVelDeadzonePx, false },
        { "above", 2.001953125f, 0.0f, 1, 0.0f, kDilate3cDefaultVelDeadzonePx, false },
        { "diag_below", 1.4140625f, -1.4140625f, 0, 0.0f, kDilate3cDefaultVelDeadzonePx, false },
        { "diag_above", 1.4150390625f, -1.4150390625f, 1, 0.0f, kDilate3cDefaultVelDeadzonePx, false },
        { "adjacent_half", 2.0f, 0.0f, 1, 1.0f, kDilate3cDefaultVelDeadzonePx, false },
        { "negative_offset", -2.0f, 0.0f, 1, -1.0f, kDilate3cDefaultVelDeadzonePx, false },
        { "halo_fast", 16.0f, 0.0f, 1, 0.0f, kDilate3cDefaultVelDeadzonePx, false },
        { "zero_deadzone", 0.0f, 0.0f, 1, 0.0f, 0.0f, false },
        { "zero_scale", 0.0f, 0.0f, 1, 0.0f, kDilate3cDefaultVelDeadzonePx, true },
        { "nan_mv", qnan, 0.0f, 1, 0.0f, kDilate3cDefaultVelDeadzonePx, false },
        { "pinf_mv", 0.0f, pinf, 1, 0.0f, kDilate3cDefaultVelDeadzonePx, false },
        { "ninf_mv", ninf, 0.0f, 1, 0.0f, kDilate3cDefaultVelDeadzonePx, false }
    };

    const std::string rtag = std::to_string(r);
    for (DXGI_FORMAT fmt : fmts)
    {
        // 1) 67x37 极端边界（±0/正混合、负深度、NaN/±Inf 深度与 MV、越界线程）
        {
            Scenario sc = make_spec_extreme_67x37("spec_extreme_67x37_r" + rtag, fmt, r);
            CHECK(verify_spec_scene(gpu, spec_cs, sc, r, 1u));
        }

        // 2) 静态负有限/±Inf/NaN 邻居边界
        {
            Scenario sc = make_spec_static_neighbors("spec_static_nb_r" + rtag, fmt, r);
            SpecRunOutputs out;
            CHECK(verify_spec_scene(gpu, spec_cs, sc, r, 1u, &out));
            const std::size_t idx_nan = 16u * 67u + 16u;
            const std::size_t idx_inf = 16u * 67u + 40u;
            CHECK(out.depth_bits.size() == 67u * 37u);
            if (out.depth_bits.size() == 67u * 37u)
            {
                CHECK(out.depth_bits[idx_nan] == f32_bits(0.8f));
                CHECK(out.depth_bits[idx_inf] == f32_bits(bits_to_f32(0x7F800000u)));
            }
        }

        // 3) reverse_tie 平局显式次序 (cand_dist2 ASC, d_q DESC, qy ASC, qx ASC)
        {
            Scenario sc = make_spec_reverse_tie("spec_reverse_tie_r" + rtag, fmt, r);
            SpecRunOutputs out;
            CHECK(verify_spec_scene(gpu, spec_cs, sc, r, 1u, &out));
            const std::size_t idx = 16u * 67u + 15u;
            CHECK(out.depth_bits.size() == 67u * 37u);
            if (out.depth_bits.size() == 67u * 37u)
            {
                CHECK(out.depth_bits[idx] == f32_bits(0.9f));
                CHECK(out.mv_half[idx * 2u] == f32_to_f16(0.25f));
            }
        }

        // 4) 13 个 67x37 速度/死区/零缩放/NaN±Inf MV 边界用例
        for (const BoundaryCase &bc : bcs)
        {
            const std::string name = std::string("spec_") + bc.name + "_r" + rtag;
            Scenario sc = make_spec_boundary_67x37(name, fmt, r, bc.dx, bc.dy, bc.base,
                                                   bc.deadzone, bc.zero_scale);
            SpecRunOutputs out;
            CHECK(verify_spec_scene(gpu, spec_cs, sc, r, bc.adopt ? 1u : 0u, &out));
            const std::size_t idx = 16u * 67u + 15u;
            CHECK(out.depth_bits.size() == 67u * 37u);
            if (out.depth_bits.size() != 67u * 37u)
                continue;
            if (bc.adopt)
            {
                CHECK(out.depth_bits[idx] == f32_bits(0.9f));
                if (std::strcmp(bc.name, "nan_mv") != 0)
                {
                    CHECK(out.mv_half[idx * 2u] == f32_to_f16(bc.base + bc.dx / 2048.0f));
                    CHECK(out.mv_half[idx * 2u + 1u] == f32_to_f16(bc.dy / 2048.0f));
                }
            }
            else
            {
                CHECK(out.depth_bits[idx] == f32_bits(0.5f));
                CHECK(out.mv_half[idx * 2u] == f32_to_f16(bc.base));
                CHECK(out.mv_half[idx * 2u + 1u] == f32_to_f16(0.0f));
            }
        }

        // 5) 非 16:9 各向异性权重（单步权重方向断言 + 矩形全半径改写面积）
        {
            Scenario sc = make_spec_aniso_weight("spec_aniso_weight_r" + rtag, fmt, r);
            SpecRunOutputs out;
            CHECK(verify_spec_scene(gpu, spec_cs, sc, r, 1u, &out));
            const std::size_t idx = 40u * 160u + 40u;
            CHECK(out.depth_bits.size() == 160u * 90u);
            if (out.depth_bits.size() == 160u * 90u)
            {
                CHECK(out.depth_bits[idx] == f32_bits(0.7f));
                CHECK(out.mv_half[idx * 2u] == f32_to_f16(-0.05f));
            }
        }
        {
            Scenario sc = make_spec_aniso_rect("spec_aniso_rect_r" + rtag, fmt, r);
            SpecRunOutputs out;
            CHECK(verify_spec_scene(gpu, spec_cs, sc, r, 1u, &out));
            CHECK(out.stats.changed == expected_rect_border_xy(40u, 30u, r, r));
        }
    }
}

// 2027-01-02（CO-VEL3C-V4-FG-CODEPTH）：V4 双槽前景优先 + 同层高速前景挽救全对抗与三端逐位对照。
void test_v4_fg_codepth_suite(const GpuRunner &gpu,
                              std::vector<ReportRow> &rows)
{
    std::printf("---- V4 FG-PRIORITY & CO-DEPTH SUITE ----\n");
    ComPtr<ID3D11ComputeShader> spec_r6;
    const bool has_spec_r6 = compile_spec_shader(gpu.dev.Get(), 6u, spec_r6);
    CHECK(has_spec_r6);
    if (!has_spec_r6)
        return;

    auto check_case = [&](const Scenario &sc,
                          std::uint32_t px, std::uint32_t py,
                          float want_d, float want_mx, float want_my,
                          bool check_spec, std::uint64_t spec_min_changed)
    {
        std::vector<float> cd, cmx, cmy;
        const ReportRow row = eval_scenario(gpu, sc, nullptr, &cd, &cmx, &cmy);
        const std::size_t idx = static_cast<std::size_t>(py) * sc.w + px;
        CHECK(f32_bits(cd[idx]) == f32_bits(want_d));
        CHECK(f32_bits(cmx[idx]) == f32_bits(f16_to_f32(f32_to_f16(want_mx))));
        CHECK(f32_bits(cmy[idx]) == f32_bits(f16_to_f32(f32_to_f16(want_my))));
        rows.push_back(row);
        if (check_spec)
        {
            SpecRunOutputs out;
            CHECK(verify_spec_scene(gpu, spec_r6.Get(), sc, 6u, spec_min_changed, &out));
            if (out.depth_bits.size() == static_cast<std::size_t>(sc.w) * sc.h)
            {
                CHECK(out.depth_bits[idx] == f32_bits(want_d));
                CHECK(out.mv_half[idx * 2u] == f32_to_f16(want_mx));
                CHECK(out.mv_half[idx * 2u + 1u] == f32_to_f16(want_my));
            }
        }
    };

    const std::uint32_t px = 16u;
    const std::uint32_t py = 16u;

    // 1. poison_m_outl（r=6 与 r=9）：模拟 session-05 (1021,511) 毒饵早停，
    //    p=(16,16) 必须越过距 1px 的漏修 m_outl=(17,16) 采纳真正前景 (18,16)。
    for (const std::uint32_t rad : { 6u, 9u })
    {
        Scenario sc(rad == 6u ? "poison_m_outl_r6" : "poison_m_outl_r9",
                    40u, 40u, rad, DXGI_FORMAT_R10G10B10A2_TYPELESS,
                    0.01f, 40u, 40u, 1.0f, 1.0f);
        sc.fill_bg_mv(-150.0f, 0.0f);
        sc.set_px(17u, 16u, 0.0465f, -150.0f, 0.0f, 0u);
        sc.set_fg(18u, 16u, 0.0504f, 4.0f, 0.0f);
        check_case(sc, px, py, 0.0504f, 4.0f, 0.0f, rad == 6u, 1u);
    }

    // 2. codepth_slow_dv19：!jump_ok 且 dv=19 < 20，不触发 codepth。
    {
        Scenario sc("codepth_slow_dv19", 40u, 40u, 6u, DXGI_FORMAT_R10G10B10A2_UNORM,
                    0.50f, 40u, 40u, 1.0f, 1.0f);
        sc.set_fg(17u, 16u, 0.505f, 19.0f, 0.0f);
        check_case(sc, px, py, 0.50f, 0.0f, 0.0f, true, 0u);
    }

    // 3. codepth_r3_bound：dx=3 > kDilate3cCoDepthRadius(2)，p=(16,16) 不被挽救。
    {
        Scenario sc("codepth_r3_bound", 40u, 40u, 6u, DXGI_FORMAT_R10G10B10A2_UNORM,
                    0.50f, 40u, 40u, 1.0f, 1.0f);
        sc.set_fg(19u, 16u, 0.505f, 40.0f, 0.0f);
        check_case(sc, px, py, 0.50f, 0.0f, 0.0f, true, 1u);
    }

    // 4. codepth_nearer_bg_no_overwrite：p 比前景更近（d_p=0.55 > d_q=0.50），绝不覆盖。
    {
        Scenario sc("codepth_nearer_bg_no_overwrite", 40u, 40u, 6u, DXGI_FORMAT_R10G10B10A2_UNORM,
                    0.55f, 40u, 40u, 1.0f, 1.0f);
        sc.set_fg(17u, 16u, 0.50f, 40.0f, 0.0f);
        check_case(sc, px, py, 0.55f, 0.0f, 0.0f, true, 0u);
    }

    // 5. codepth_equal_depth：d_q == d_p（严格 > 不满足），不触发 codepth。
    {
        Scenario sc("codepth_equal_depth", 40u, 40u, 6u, DXGI_FORMAT_R10G10B10A2_UNORM,
                    0.50f, 40u, 40u, 1.0f, 1.0f);
        sc.set_fg(17u, 16u, 0.50f, 40.0f, 0.0f);
        check_case(sc, px, py, 0.50f, 0.0f, 0.0f, true, 0u);
    }

    // 6. codepth_rel_over_25pct：利用 y 轴邻点抬高 bg_step_p 使 jump_ok==false，
    //    (1.0 - 0.7) = 0.30 > 1.0 * 0.25 -> codepth 拒绝。
    {
        Scenario sc("codepth_rel_over_25pct", 40u, 40u, 6u, DXGI_FORMAT_R10G10B10A2_UNORM,
                    0.70f, 40u, 40u, 1.0f, 1.0f);
        sc.set_px(16u, 15u, 0.82f, 0.0f, 0.0f, 0u);
        sc.set_px(16u, 17u, 0.82f, 0.0f, 0.0f, 0u);
        sc.set_fg(18u, 16u, 1.00f, 40.0f, 0.0f);
        check_case(sc, px, py, 0.70f, 0.0f, 0.0f, true, 1u);
    }

    // 7. codepth_rel_exact_25pct（0.3/0.4 与 0.75/1.0）：同样压制 jump_ok，精确 25% 应挽救。
    {
        Scenario sc_a("codepth_rel_exact_25pct_0p3_0p4", 40u, 40u, 6u, DXGI_FORMAT_R10G10B10A2_UNORM,
                      0.30f, 40u, 40u, 1.0f, 1.0f);
        sc_a.set_px(16u, 15u, 0.35f, 0.0f, 0.0f, 0u);
        sc_a.set_px(16u, 17u, 0.35f, 0.0f, 0.0f, 0u);
        sc_a.set_fg(18u, 16u, 0.40f, 40.0f, 0.0f);
        check_case(sc_a, px, py, 0.40f, 40.0f, 0.0f, true, 1u);

        Scenario sc_b("codepth_rel_exact_25pct_0p75_1p0", 40u, 40u, 6u, DXGI_FORMAT_R10G10B10A2_UNORM,
                      0.75f, 40u, 40u, 1.0f, 1.0f);
        sc_b.set_px(16u, 15u, 0.88f, 0.0f, 0.0f, 0u);
        sc_b.set_px(16u, 17u, 0.88f, 0.0f, 0.0f, 0u);
        sc_b.set_fg(18u, 16u, 1.00f, 40.0f, 0.0f);
        check_case(sc_b, px, py, 1.00f, 40.0f, 0.0f, true, 1u);
    }

    // 8. codepth_scale_zero_no_bypass：mvec_scale==0 时 codepth 不旁路 scale_valid；
    //    前景 MV 放在 y 轴（scale_y=1.0），删掉 scale_valid 后 v_sq=1600>=400 会立即变红。
    {
        Scenario sc("codepth_scale_zero_no_bypass", 40u, 40u, 6u, DXGI_FORMAT_R10G10B10A2_UNORM,
                    0.50f, 40u, 40u, 0.0f, 1.0f);
        sc.set_fg(17u, 16u, 0.505f, 0.0f, 40.0f);
        check_case(sc, px, py, 0.50f, 0.0f, 0.0f, true, 0u);
    }

    // 9. codepth_nan_mv_no_bypass 与 codepth_inf_mv_no_bypass：非有限 MV 不通过 codepth 旁路。
    {
        Scenario sc("codepth_nan_mv_no_bypass", 40u, 40u, 6u, DXGI_FORMAT_R10G10B10A2_UNORM,
                    0.50f, 40u, 40u, 1.0f, 1.0f);
        sc.set_fg(17u, 16u, 0.505f, std::numeric_limits<float>::quiet_NaN(), 0.0f);
        check_case(sc, px, py, 0.50f, 0.0f, 0.0f, true, 0u);

        Scenario sc_inf("codepth_inf_mv_no_bypass", 40u, 40u, 6u, DXGI_FORMAT_R10G10B10A2_UNORM,
                        0.50f, 40u, 40u, 1.0f, 1.0f);
        sc_inf.set_fg(17u, 16u, 0.505f, std::numeric_limits<float>::infinity(), 0.0f);
        check_case(sc_inf, px, py, 0.50f, 0.0f, 0.0f, true, 0u);
    }

    // 10. codepth_dp_zero_huge_slope：d_p==0.0、d_nb=1.4e-7、d_q=1.4e-7 时
    //     slope_thresh=2.8e-7 > jump=1.4e-7 且 rel<=0.25、d_q>d_p 全真，仅 d_p>0.0 拦截。
    {
        Scenario sc("codepth_dp_zero_huge_slope", 40u, 40u, 6u, DXGI_FORMAT_R10G10B10A2_UNORM,
                    0.0f, 40u, 40u, 1.0f, 1.0f);
        sc.set_px(16u, 15u, 1.4e-7f, 0.0f, 0.0f, 0u);
        sc.set_px(16u, 17u, 1.4e-7f, 0.0f, 0.0f, 0u);
        sc.set_fg(17u, 16u, 1.4e-7f, 40.0f, 0.0f);
        check_case(sc, px, py, 0.0f, 0.0f, 0.0f, true, 0u);
    }

    // 11. codepth_occluded_by_pillar：中点近柱 d=0.92 阻断 dx=2 的高速同层前景挽救。
    {
        Scenario sc("codepth_occluded_by_pillar", 40u, 40u, 6u, DXGI_FORMAT_R10G10B10A2_UNORM,
                    0.50f, 40u, 40u, 1.0f, 1.0f);
        sc.set_px(17u, 16u, 0.92f, 0.0f, 0.0f, 0u);
        sc.set_fg(18u, 16u, 0.505f, 40.0f, 0.0f);
        check_case(sc, px, py, 0.50f, 0.0f, 0.0f, true, 1u);
    }

    // 12. codepth_dz_over_20_fallback_st：deadzone=25 > 20，codepth 命中的 fg(dv=22) 被拒收并回退 st(dv=30)。
    {
        Scenario sc("codepth_dz_over_20_fallback_st", 40u, 40u, 6u, DXGI_FORMAT_R10G10B10A2_UNORM,
                    0.50f, 40u, 40u, 1.0f, 1.0f, 1u, 1u,
                    kDilate3bDefaultStaticRelJump, 25.0f, kDilate3cDefaultVelHalfScale);
        sc.set_fg(17u, 16u, 0.505f, 22.0f, 0.0f);
        sc.set_px(14u, 16u, 0.80f, 30.0f, 0.0f, 0u);
        check_case(sc, px, py, 0.80f, 30.0f, 0.0f, true, 1u);
    }

    // 13. codepth_rx_under_2_fallback_st：4x 上采样 + half_scale=0.05 使 dv=20 时 rx=1 < 2，
    //     codepth 命中的 dx=2 前景被 eval_dilate_3c_adopt 拒收，正确回退 dx=-1 静态候选。
    {
        Scenario sc("codepth_rx_under_2_fallback_st", 40u, 40u, 6u, DXGI_FORMAT_R10G10B10A2_UNORM,
                    0.50f, 160u, 160u, 1.0f, 1.0f, 1u, 1u,
                    kDilate3bDefaultStaticRelJump, kDilate3cDefaultVelDeadzonePx, 0.05f);
        sc.set_fg(18u, 16u, 0.505f, 20.0f, 0.0f);
        sc.set_px(15u, 16u, 0.80f, 20.0f, 0.0f, 0u);
        check_case(sc, px, py, 0.80f, 20.0f, 0.0f, true, 1u);
    }

    // 14. fg_near_slow_fallback_far_st：近处慢速 fg(ad=1, dv=1 拒收) 不得提前终止
    //     spec 外层 ad 循环，必须继续找到较远快速 st(ad=3, dv=12) 并回退采纳。
    {
        Scenario sc("fg_near_slow_fallback_far_st", 40u, 40u, 6u, DXGI_FORMAT_R10G10B10A2_UNORM,
                    0.10f, 40u, 40u, 1.0f, 1.0f);
        sc.set_fg(16u, 15u, 0.60f, 1.0f, 0.0f);
        sc.set_px(16u, 19u, 0.80f, 12.0f, 0.0f, 0u);
        check_case(sc, px, py, 0.80f, 12.0f, 0.0f, true, 1u);
    }

    // 15. st_near_fg_far_fast：对称验证近处 st(ad=1) 不得提前终止 spec 外层 ad 循环，
    //     必须继续扫描并采纳远处高速 fg(ad=3, dv=24 >= 20, jump_ok)。
    {
        Scenario sc("st_near_fg_far_fast", 40u, 40u, 6u, DXGI_FORMAT_R10G10B10A2_UNORM,
                    0.10f, 40u, 40u, 1.0f, 1.0f);
        sc.set_px(16u, 15u, 0.80f, 12.0f, 0.0f, 0u);
        sc.set_fg(16u, 19u, 0.60f, 24.0f, 0.0f);
        check_case(sc, px, py, 0.60f, 24.0f, 0.0f, true, 1u);
    }

    // 额外校验：r=9 直采分支覆盖双槽回退与 codepth 拒绝路径。
    {
        Scenario sc("fg_far_slow_fallback_st_r9", 40u, 40u, 9u, DXGI_FORMAT_R10G10B10A2_TYPELESS,
                    0.10f, 40u, 40u, 1.0f, 1.0f);
        sc.set_fg(16u, 15u, 0.60f, 1.0f, 0.0f);
        sc.set_px(16u, 19u, 0.80f, 12.0f, 0.0f, 0u);
        check_case(sc, px, py, 0.80f, 12.0f, 0.0f, false, 0u);
    }

    // 额外校验：常量与头定义一致性。
    CHECK(kDilate3cCoDepthRadius == 2);
    CHECK(kDilate3cCoDepthMaxRelDiff == 0.25f);
    CHECK(kDilate3cCoDepthMinVelPx == 20.0f);
    CHECK(kDilate3cCoDepthMinVelSq == 400.0f);
}

} // namespace

int main(int argc, char **argv)
{
    std::string report_path;
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--report") == 0 && i + 1 < argc)
        {
            report_path = argv[++i];
        }
        else
        {
            std::printf("Usage: NgxDlssGDilate3cTest [--report <path>]\n");
            return 1;
        }
    }

    GpuRunner gpu;
    if (!gpu.init())
        return 1;
    std::printf("NgxDlssGDilate3cTest using D3D11 driver: %s\n", gpu.driver_name.c_str());
    std::printf("D3D11 Debug Layer: %s\n", gpu.debug_enabled ? "enabled" : "unavailable");

    std::vector<ReportRow> rows;

    // 1. 240x240 几何模拟：4K->4K r=6（v=0, 1.9, 4, 8, 97.9）+ 3 种原始 MV 格式
    {
        struct Case4k
        {
            const char *name;
            float vx;
            std::uint32_t want_r;
            DXGI_FORMAT fmt;
        };
        const Case4k cases[] = {
            { "geom_4k_r6_v0", 0.0f, 0u, DXGI_FORMAT_R10G10B10A2_UNORM },
            { "geom_4k_r6_v1p9", 1.9f, 0u, DXGI_FORMAT_R10G10B10A2_TYPELESS },
            { "geom_4k_r6_v4", 4.0f, 2u, DXGI_FORMAT_R16G16B16A16_UNORM },
            { "geom_4k_r6_v8", 8.0f, 4u, DXGI_FORMAT_R10G10B10A2_UNORM },
            { "geom_4k_r6_v97p9", 97.9f, 6u, DXGI_FORMAT_R10G10B10A2_TYPELESS },
        };
        for (const Case4k &c : cases)
        {
            Scenario sc(c.name, 240u, 240u, 6u, c.fmt, 0.1f, 240u, 240u, 1.0f, 1.0f);
            build_rect(sc, 80u, 50u, 80u, 140u, c.vx, 0.0f);
            const ReportRow row = eval_scenario(gpu, sc);
            const std::uint64_t want_full = expected_rect_border(80u, 140u, 6u);
            const std::uint64_t want_3c = c.want_r == 0u ? 0u : expected_rect_border(80u, 140u, c.want_r);
            CHECK(row.d3b_bg_modified == want_full);
            CHECK(row.d3c_bg_modified == want_3c);
            rows.push_back(row);
        }
    }

    // 2. 240x240 几何模拟：1080p->4K r=3（v=4 -> 1, v=8 -> 2, v=12 -> 3）
    {
        struct Case1080
        {
            const char *name;
            float vx;
            std::uint32_t want_r;
            DXGI_FORMAT fmt;
        };
        const Case1080 cases[] = {
            { "geom_1080to4k_r3_v4", 4.0f, 1u, DXGI_FORMAT_R10G10B10A2_UNORM },
            { "geom_1080to4k_r3_v8", 8.0f, 2u, DXGI_FORMAT_R10G10B10A2_TYPELESS },
            { "geom_1080to4k_r3_v12", 12.0f, 3u, DXGI_FORMAT_R16G16B16A16_UNORM },
        };
        for (const Case1080 &c : cases)
        {
            Scenario sc(c.name, 240u, 240u, 3u, c.fmt, 0.1f, 480u, 480u, 1.0f, 1.0f);
            build_rect(sc, 80u, 50u, 80u, 140u, c.vx, 0.0f);
            const ReportRow row = eval_scenario(gpu, sc);
            const std::uint64_t want_3c = expected_rect_border(80u, 140u, c.want_r);
            CHECK(row.d3c_bg_modified == want_3c);
            rows.push_back(row);
        }
    }

    // 3. 240x240 几何模拟：1440p->4K r=4（v=6 -> width=3 -> rx=ry=2）
    {
        Scenario sc("geom_1440to4k_r4_v6", 240u, 240u, 4u,
                    DXGI_FORMAT_R10G10B10A2_UNORM, 0.1f, 360u, 360u, 1.0f, 1.0f);
        build_rect(sc, 80u, 50u, 80u, 140u, 6.0f, 0.0f);
        const ReportRow row = eval_scenario(gpu, sc);
        CHECK(row.d3c_bg_modified == expected_rect_border(80u, 140u, 2u));
        rows.push_back(row);
    }

    // 4. 同向同速平移（100 px/帧 -> 3c 改写 0）
    {
        Scenario sc("same_vel_pan_100px_r6", 96u, 96u, 6u,
                    DXGI_FORMAT_R10G10B10A2_TYPELESS, 0.1f, 96u, 96u, 1.0f, 1.0f);
        sc.fill_bg_mv(100.0f, 0.0f);
        build_rect(sc, 32u, 24u, 32u, 48u, 100.0f, 0.0f);
        const ReportRow row = eval_scenario(gpu, sc);
        CHECK(row.d3b_bg_modified > 0u);
        CHECK(row.d3c_bg_modified == 0u);
        rows.push_back(row);
    }

    // 5. 静态拱形栏杆：静止 0 vs 高速 dv=12 全保护
    {
        auto make_arch = [&](const char *name, float vx, float vy, DXGI_FORMAT fmt)
        {
            Scenario sc(name, 96u, 64u, 6u, fmt, 0.001f, 96u, 64u, 1.0f, 1.0f);
            for (std::uint32_t y = 12u; y < 56u; ++y)
            {
                for (std::uint32_t x = 16u; x < 80u; ++x)
                {
                    const float fx = static_cast<float>(x) - 47.5f;
                    const float fy = static_cast<float>(y) - 52.0f;
                    const float dist = std::sqrt(fx * fx + fy * fy);
                    const bool on_arch = (dist >= 28.0f && dist <= 32.0f && y <= 50u);
                    const bool on_rail_l = (x >= 16u && x <= 19u && y >= 32u && y <= 54u);
                    const bool on_rail_r = (x >= 76u && x <= 79u && y >= 32u && y <= 54u);
                    if (on_arch || on_rail_l || on_rail_r)
                        sc.set_px(x, y, 0.15f, vx, vy, 0u);
                }
            }
            return sc;
        };

        const Scenario sc_still = make_arch("static_arch_still_r6", 0.0f, 0.0f,
                                            DXGI_FORMAT_R10G10B10A2_UNORM);
        const ReportRow row_still = eval_scenario(gpu, sc_still);
        CHECK(row_still.d3a_bg_modified == 0u);
        CHECK(row_still.d3b_bg_modified > 0u);
        CHECK(row_still.d3c_bg_modified == 0u);
        rows.push_back(row_still);

        const Scenario sc_fast = make_arch("static_arch_fast_dv12_r6", -12.0f, 0.0f,
                                           DXGI_FORMAT_R10G10B10A2_UNORM);
        const ReportRow row_fast = eval_scenario(gpu, sc_fast);
        CHECK(row_fast.d3a_bg_modified == 0u);
        CHECK(row_fast.d3c_bg_modified == row_fast.d3b_bg_modified);
        CHECK(row_fast.d3c_bg_modified == 1696u);
        rows.push_back(row_fast);
    }

    // 6. 多层近柱遮挡后方角色（r=6 与 r=9，断言 pen_3a > 0 && pen_3c == 0）
    for (const std::uint32_t rad : { 6u, 9u })
    {
        const std::string label = rad == 6u ? "multilayer_pillar_r6" : "multilayer_pillar_r9";
        Scenario sc(label, 64u, 64u, rad,
                    rad == 6u ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R10G10B10A2_TYPELESS,
                    0.1f, 64u, 64u, 1.0f, 1.0f);
        for (std::uint32_t y = 12u; y < 52u; ++y)
            for (std::uint32_t x = 28u; x < 30u; ++x)
                sc.set_px(x, y, 0.92f, 0.0f, 0.0f, 0u);
        for (std::uint32_t y = 16u; y < 48u; ++y)
            for (std::uint32_t x = 31u; x < 44u; ++x)
                sc.set_fg(x, y, 0.62f, 16.0f, 0.0f);

        std::vector<float> ad, cd;
        std::uint64_t pen_3a = 0u;
        std::uint64_t pen_3c = 0u;
        ReportRow row = eval_scenario(gpu, sc, &ad, &cd);
        const std::uint32_t x_start = 31u - rad;
        for (std::uint32_t y = 20u; y < 44u; ++y)
        {
            for (std::uint32_t x = x_start; x < 28u; ++x)
            {
                const std::size_t idx = static_cast<std::size_t>(y) * 64u + x;
                if (f32_bits(ad[idx]) == f32_bits(0.62f))
                    ++pen_3a;
                if (f32_bits(cd[idx]) == f32_bits(0.62f))
                    ++pen_3c;
            }
        }
        CHECK(pen_3a > 0u);
        CHECK(pen_3c == 0u);
        row.occ_3a_pen = pen_3a;
        row.occ_3c_pen = pen_3c;
        rows.push_back(row);
    }

    // 7. 手臂 / 裙摆 / 细发丝交叠：慢速缩窄、高速满保护
    {
        auto make_overlap = [&](const char *name, float arm_vx, float torso_vx, DXGI_FORMAT fmt)
        {
            Scenario sc(name, 64u, 64u, 6u, fmt, 0.1f, 64u, 64u, 1.0f, 1.0f);
            for (std::uint32_t y = 20u; y < 44u; ++y)
                for (std::uint32_t x = 24u; x < 27u; ++x)
                    sc.set_fg(x, y, 0.5f, arm_vx, 0.0f);
            for (std::uint32_t y = 16u; y < 48u; ++y)
                for (std::uint32_t x = 29u; x < 44u; ++x)
                    sc.set_fg(x, y, 0.85f, torso_vx, 0.0f);
            // 1px 细发丝
            for (std::uint32_t y = 12u; y < 48u; ++y)
                sc.set_fg(18u, y, 0.52f, arm_vx, 0.0f);
            return sc;
        };

        const Scenario sc_slow = make_overlap("overlap_hair_arm_slow_v4", 4.0f, 4.0f,
                                              DXGI_FORMAT_R16G16B16A16_UNORM);
        const ReportRow row_slow = eval_scenario(gpu, sc_slow);
        CHECK(row_slow.d3c_bg_modified > 0u);
        CHECK(row_slow.d3c_bg_modified < row_slow.d3b_bg_modified);
        rows.push_back(row_slow);

        const Scenario sc_fast = make_overlap("overlap_hair_arm_fast_v12", 12.0f, 12.0f,
                                              DXGI_FORMAT_R16G16B16A16_UNORM);
        const ReportRow row_fast = eval_scenario(gpu, sc_fast);
        CHECK(row_fast.d3c_bg_modified == row_fast.d3b_bg_modified);
        rows.push_back(row_fast);
    }

    // 8. 连续斜坡与 5% 静态小台阶（断言 3c 改写 0）
    {
        Scenario sc_slope("continuous_slope_fast_r6", 96u, 64u, 6u,
                          DXGI_FORMAT_R10G10B10A2_UNORM, 0.2f, 96u, 64u, 1.0f, 1.0f);
        for (std::uint32_t y = 0u; y < 64u; ++y)
            for (std::uint32_t x = 0u; x < 96u; ++x)
                sc_slope.set_px(x, y, 0.2f + 0.002f * static_cast<float>(x), 12.0f, 0.0f, 0u);
        const ReportRow row_slope = eval_scenario(gpu, sc_slope);
        CHECK(row_slope.d3c_bg_modified == 0u);
        rows.push_back(row_slope);

        Scenario sc_step("static_small_step_5pct_r6", 64u, 64u, 6u,
                         DXGI_FORMAT_R10G10B10A2_UNORM, 0.20f, 64u, 64u, 1.0f, 1.0f);
        for (std::uint32_t y = 16u; y < 48u; ++y)
            for (std::uint32_t x = 20u; x < 44u; ++x)
                sc_step.set_px(x, y, 0.21f, 16.0f, 0.0f, 0u);
        const ReportRow row_step = eval_scenario(gpu, sc_step);
        CHECK(row_step.d3c_bg_modified == 0u);
        rows.push_back(row_step);
    }

    // 9. 非等比缩放 1920x1080 -> 2560x1080 (wx2=16, wy2=9) r=6 与 r=9（v=8 -> width=4 -> rx=3, ry=4）
    {
        const DilateDisplayDistWeights wts =
            compute_dilate_display_dist_weights(1920u, 1080u, 2560u, 1080u);
        CHECK(wts.wx2 == 16u && wts.wy2 == 9u);

        for (const std::uint32_t rad : { 6u, 9u })
        {
            const std::string label = rad == 6u ? "aniso_1920to2560_r6_v8" : "aniso_1920to2560_r9_v8";
            // 48x48 -> 64x48 与 1920x1080 -> 2560x1080 同比例 (3/4, 1/1)
            Scenario sc(label, 48u, 48u, rad, DXGI_FORMAT_R10G10B10A2_UNORM, 0.1f,
                        64u, 48u, 1.0f, 1.0f, wts.wx2, wts.wy2);
            build_rect(sc, 20u, 16u, 8u, 16u, 8.0f, 0.0f);
            const ReportRow row = eval_scenario(gpu, sc);
            CHECK(row.d3c_bg_modified == expected_rect_border_xy(8u, 16u, 3u, 4u));
            rows.push_back(row);
        }
    }

    // 10. mvec_scale=0 fail-open 回退满半径
    {
        Scenario sc("fail_open_mvscale_zero_r6", 64u, 64u, 6u,
                    DXGI_FORMAT_R10G10B10A2_UNORM, 0.1f, 64u, 64u, 0.0f, 1.0f);
        build_rect(sc, 20u, 16u, 24u, 32u, 0.0f, 0.0f);
        const ReportRow row = eval_scenario(gpu, sc);
        CHECK(row.d3c_bg_modified == row.d3b_bg_modified);
        CHECK(row.d3c_bg_modified == expected_rect_border(24u, 32u, 6u));
        rows.push_back(row);
    }

    // 11. 奇数尺寸 137x103：r=8（LDS 越界）与 r=9（直采），含 NaN/Inf 深度与 NaN MV fail-open
    for (const std::uint32_t rad : { 8u, 9u })
    {
        const std::string label =
            rad == 8u ? "odd_137x103_r8_nan_mv" : "odd_137x103_r9_nan_mv";
        Scenario sc(label, 137u, 103u, rad, DXGI_FORMAT_R10G10B10A2_TYPELESS,
                    0.1f, 137u, 103u, 1.0f, 1.0f);
        auto place_corner = [&](std::uint32_t x0, std::uint32_t y0, float vx)
        {
            for (std::uint32_t dy = 0u; dy < 2u; ++dy)
                for (std::uint32_t dx = 0u; dx < 2u; ++dx)
                    sc.set_fg(x0 + dx, y0 + dy, 0.85f, vx, 0.0f);
        };
        place_corner(0u, 0u, 4.0f);
        place_corner(135u, 0u, 12.0f);
        place_corner(0u, 101u, 0.0f);
        place_corner(135u, 101u, 8.0f);

        // NaN MV 前景像素（触发 3c fail-open 保留满半径）
        sc.set_fg(68u, 50u, 0.78f, std::numeric_limits<float>::quiet_NaN(), 0.0f);
        // 混合 NaN/Inf 深度与前景遮挡
        sc.depth[15u * 137u + 41u] = std::numeric_limits<float>::quiet_NaN();
        sc.depth[16u * 137u + 41u] = std::numeric_limits<float>::infinity();
        sc.set_fg(40u, 15u, 0.7f, 6.0f, 0.0f);
        sc.set_px(90u, 50u, 0.93f, 0.0f, 0.0f, 0u);
        sc.set_fg(93u, 50u, 0.65f, 16.0f, 0.0f);

        std::vector<float> cd;
        const ReportRow row = eval_scenario(gpu, sc, nullptr, &cd);
        // 校验 NaN MV 前景在 (68,50) 的 fail-open 扩展确实达到满半径 rad
        CHECK(f32_bits(cd[50u * 137u + (68u - rad)]) == f32_bits(0.78f));
        CHECK(f32_bits(cd[50u * 137u + (68u + rad)]) == f32_bits(0.78f));
        rows.push_back(row);
    }

    // 12. 2027-01-02（CO-VEL3C-V4-FG-CODEPTH）：V4 双槽前景优先与同层高速前景挽救全对抗测试。
    test_v4_fg_codepth_suite(gpu, rows);

    // 13. 2027-01-01（DLSS-G 3c 固定半径特化）：DILATE_FIXED_R=1..8 专项编译、逐位对照与负例。
    std::printf("---- SPEC DILATE_FIXED_R=1..8 ----\n");
    test_spec_compile_failures();
    for (std::uint32_t r = 1u; r <= kDilate3cSpecMaxRadius; ++r)
    {
        ComPtr<ID3D11ComputeShader> spec_cs;
        const bool compiled = compile_spec_shader(gpu.dev.Get(), r, spec_cs);
        CHECK(compiled);
        if (!compiled)
            continue;
        verify_spec_r_suite(gpu, r, spec_cs.Get());
    }
    CHECK(SUCCEEDED(gpu.dev->GetDeviceRemovedReason()));

    std::uint64_t iq_errors = 0u;
    std::uint64_t iq_warnings = 0u;
    const bool iq_ok = gpu.check_info_queue(iq_errors, iq_warnings);
    if (gpu.info_queue)
    {
        std::printf("InfoQueue: errors=%llu warnings=%llu\n",
                    static_cast<unsigned long long>(iq_errors),
                    static_cast<unsigned long long>(iq_warnings));
        CHECK(iq_ok);
        CHECK(iq_errors == 0u);
        CHECK(iq_warnings == 0u);
    }
    else
    {
        std::printf("InfoQueue: unavailable (debug layer disabled)\n");
    }

    if (!report_path.empty())
        write_report(report_path, gpu.driver_name, rows);

    std::printf("=== NgxDlssGDilate3cTest: %d checks, %d failures ===\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
