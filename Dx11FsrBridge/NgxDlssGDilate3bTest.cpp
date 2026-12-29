// NgxDlssGDilate3bTest.cpp —— DLSS-G §43 第二轮 3b 最近边界+多层遮挡膨胀 GPU/CPU 逐像素对照测试。
//
// 2026-12-29（§43 3b）：
//   1) 直接编译共享头 NgxDlssGDilateHlsl.h 中的 kDilateMvNearest3bHlsl，与 NgxDlssG.h 的
//      dilate_mv_nearest_3b_cpu 逐像素核对 depth 与 mv.x/y（要求 0 mismatch）；
//   2) 硬件设备优先，不可用时回退 WARP；不依赖 DX11FSRBRIDGE_ENABLE_NGX / DLSSG；
//   3) R10G10B10A2_TYPELESS(23) 通过 R10G10B10A2_UNORM(24) typed 孪生 + CopyResource 初始化，
//      避免对 TYPELESS 纹理直接 UpdateSubresource；
//   4) 所有 in_mv 输入均经精确 FP16 往返量化再同时喂 GPU 与 CPU 参考，保证逐位 0 mismatch；
//   5) 可选 `--report <path>` 输出 legacy / 3a / 3b 对比汇总 Markdown 报告（无参不依赖 local-only/）。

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
using ngx_dlssg::dilate_raw_motion_srv_format;
using ngx_dlssg::kDilate3aDefaultMinRelJump;
using ngx_dlssg::kDilate3aDefaultSlopeMargin;
using ngx_dlssg::kDilate3bDefaultStaticRelJump;
using ngx_dlssg::kDilateMvNearest3bHlsl;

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

// 精确 IEEE-754 half <-> float 编解码（输入先量化为 FP16 精确可表示值，消除伪 mismatch）。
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

// 2026-12-29（§43 3b-rev2）：偏移 20 启用 static_rel_jump，总长维持 32 B 不变。
struct Dilate3bCbData
{
    int radius;
    float min_rel_jump;
    float slope_margin;
    std::uint32_t dist_wx2;
    std::uint32_t dist_wy2;
    float static_rel_jump;
    std::uint32_t pad1;
    std::uint32_t pad2;
};

static_assert(sizeof(Dilate3bCbData) == 32u, "Dilate3bCbData must be 32 bytes");
static_assert(offsetof(Dilate3bCbData, radius) == 0u, "Dilate3bCbData::radius offset");
static_assert(offsetof(Dilate3bCbData, min_rel_jump) == 4u, "Dilate3bCbData::min_rel_jump offset");
static_assert(offsetof(Dilate3bCbData, slope_margin) == 8u, "Dilate3bCbData::slope_margin offset");
static_assert(offsetof(Dilate3bCbData, dist_wx2) == 12u, "Dilate3bCbData::dist_wx2 offset");
static_assert(offsetof(Dilate3bCbData, dist_wy2) == 16u, "Dilate3bCbData::dist_wy2 offset");
static_assert(offsetof(Dilate3bCbData, static_rel_jump) == 20u,
              "Dilate3bCbData::static_rel_jump offset");

struct Scenario
{
    std::string name;
    std::uint32_t w = 0;
    std::uint32_t h = 0;
    std::uint32_t radius = 1;
    std::uint32_t wx2 = 1u;
    std::uint32_t wy2 = 1u;
    float static_rel_jump = kDilate3bDefaultStaticRelJump;
    DXGI_FORMAT raw_fmt = DXGI_FORMAT_R10G10B10A2_UNORM;
    std::vector<float> depth;
    std::vector<float> mv_x;
    std::vector<float> mv_y;
    std::vector<std::uint32_t> raw_b_q;
    std::vector<float> raw_b_f;

    Scenario(std::string n, std::uint32_t width, std::uint32_t height, std::uint32_t r,
             DXGI_FORMAT fmt = DXGI_FORMAT_R10G10B10A2_UNORM, float bg_d = 0.1f,
             std::uint32_t w2x = 1u, std::uint32_t w2y = 1u,
             float s_rel_jump = kDilate3bDefaultStaticRelJump)
        : name(std::move(n)), w(width), h(height), radius(r), wx2(w2x), wy2(w2y),
          static_rel_jump(s_rel_jump), raw_fmt(fmt),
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
    std::string size_r_fmt;
    std::uint64_t fg_pixels = 0;
    std::uint64_t fg_boundary_pixels = 0;
    std::uint64_t legacy_bg_modified = 0;
    std::uint64_t d3a_bg_modified = 0;
    std::uint64_t d3b_bg_modified = 0;
    std::uint64_t d3a_vs_d3b_diff = 0;
    std::uint64_t occ_3a_pen = 0;
    std::uint64_t occ_3b_pen = 0;
    std::uint64_t gpu_cpu_mismatches = 0;
};

struct GpuRunner
{
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11ComputeShader> cs;
    std::string driver_name;

    bool init()
    {
        const D3D_FEATURE_LEVEL fls[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0u,
                                       fls, 2u, D3D11_SDK_VERSION,
                                       dev.GetAddressOf(), &got, ctx.GetAddressOf());
        if (SUCCEEDED(hr) && dev && ctx)
        {
            driver_name = "HARDWARE";
        }
        else
        {
            dev.Reset();
            ctx.Reset();
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0u,
                                   fls, 2u, D3D11_SDK_VERSION,
                                   dev.GetAddressOf(), &got, ctx.GetAddressOf());
            if (FAILED(hr) || !dev || !ctx)
            {
                std::printf("ERROR: D3D11CreateDevice (HARDWARE and WARP) failed hr=0x%08lX\n",
                            static_cast<unsigned long>(hr));
                return false;
            }
            driver_name = "WARP";
        }

        ComPtr<ID3DBlob> blob;
        ComPtr<ID3DBlob> err;
        hr = D3DCompile(kDilateMvNearest3bHlsl, sizeof(kDilateMvNearest3bHlsl) - 1,
                        "ngx_dlssg_dilate_mv_3b", nullptr, nullptr, "main", "cs_5_0",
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

        // 5. CB (32 B)
        const Dilate3bCbData cb_data {
            static_cast<int>(sc.radius),
            kDilate3aDefaultMinRelJump,
            kDilate3aDefaultSlopeMargin,
            sc.wx2,
            sc.wy2,
            sc.static_rel_jump,
            0u,
            0u
        };
        D3D11_BUFFER_DESC bd {};
        bd.ByteWidth = sizeof(Dilate3bCbData);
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

std::uint64_t count_mismatches(const std::vector<float> &gd, const std::vector<float> &gmx,
                               const std::vector<float> &gmy, const std::vector<float> &cd,
                               const std::vector<float> &cmx, const std::vector<float> &cmy,
                               const char *label)
{
    std::uint64_t mm = 0u;
    for (std::size_t i = 0; i < cd.size(); ++i)
    {
        const bool d_nan = std::isnan(gd[i]) && std::isnan(cd[i]);
        const bool d_eq = d_nan || (f32_bits(gd[i]) == f32_bits(cd[i]));
        const bool mx_eq = (f32_bits(gmx[i]) == f32_bits(cmx[i]));
        const bool my_eq = (f32_bits(gmy[i]) == f32_bits(cmy[i]));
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

std::uint64_t count_diff(const std::vector<float> &ad, const std::vector<float> &amx,
                         const std::vector<float> &amy, const std::vector<float> &bd,
                         const std::vector<float> &bmx, const std::vector<float> &bmy)
{
    std::uint64_t diff = 0u;
    for (std::size_t i = 0; i < ad.size(); ++i)
    {
        const bool d_nan = std::isnan(ad[i]) && std::isnan(bd[i]);
        const bool d_eq = d_nan || (f32_bits(ad[i]) == f32_bits(bd[i]));
        if (!d_eq || f32_bits(amx[i]) != f32_bits(bmx[i]) ||
            f32_bits(amy[i]) != f32_bits(bmy[i]))
            ++diff;
    }
    return diff;
}

ReportRow eval_scenario(const GpuRunner &gpu, const Scenario &sc,
                        std::vector<float> *out_3a_d = nullptr,
                        std::vector<float> *out_3b_d = nullptr,
                        std::vector<float> *out_3b_mx = nullptr,
                        std::vector<float> *out_3b_my = nullptr,
                        std::uint64_t occ_3a_pen = 0u,
                        std::uint64_t occ_3b_pen = 0u)
{
    const std::size_t n = static_cast<std::size_t>(sc.w) * sc.h;
    std::vector<float> ad(n, 0.0f), amx(n, 0.0f), amy(n, 0.0f);
    std::vector<float> bd(n, 0.0f), bmx(n, 0.0f), bmy(n, 0.0f);
    std::vector<float> gd, gmx, gmy;

    const DilateBoundary3aStats st_a = dilate_mv_boundary_3a_cpu(
        sc.depth.data(), sc.mv_x.data(), sc.mv_y.data(), sc.raw_b_f.data(),
        sc.w, sc.h, sc.radius, ad.data(), amx.data(), amy.data());
    const DilateBoundary3aStats st_b = dilate_mv_nearest_3b_cpu(
        sc.depth.data(), sc.mv_x.data(), sc.mv_y.data(), sc.raw_b_f.data(),
        sc.w, sc.h, sc.radius, bd.data(), bmx.data(), bmy.data(),
        kDilate3aDefaultMinRelJump, kDilate3aDefaultSlopeMargin,
        sc.wx2, sc.wy2, sc.static_rel_jump);
    const std::uint64_t legacy_mod = dilate_mv_legacy_cpu(
        sc.depth.data(), sc.raw_b_f.data(), sc.w, sc.h, sc.radius);

    const bool gpu_ok = gpu.run_gpu(sc, gd, gmx, gmy);
    CHECK(gpu_ok);
    const std::uint64_t mm = gpu_ok ? count_mismatches(gd, gmx, gmy, bd, bmx, bmy, sc.name.c_str())
                                    : n;
    CHECK(mm == 0u);

    ReportRow row;
    row.scenario = sc.name;
    row.size_r_fmt = std::to_string(sc.w) + "x" + std::to_string(sc.h) + " r=" +
                     std::to_string(sc.radius) + " w=(" + std::to_string(sc.wx2) + "," +
                     std::to_string(sc.wy2) + ") " + fmt_name(sc.raw_fmt);
    row.fg_pixels = st_b.fg_pixels;
    row.fg_boundary_pixels = st_b.fg_boundary_pixels;
    row.legacy_bg_modified = legacy_mod;
    row.d3a_bg_modified = st_a.bg_modified_pixels;
    row.d3b_bg_modified = st_b.bg_modified_pixels;
    row.d3a_vs_d3b_diff = count_diff(ad, amx, amy, bd, bmx, bmy);
    row.occ_3a_pen = occ_3a_pen;
    row.occ_3b_pen = occ_3b_pen;
    row.gpu_cpu_mismatches = mm;

    std::printf("[%-30s] %-46s leg=%llu 3a=%llu 3b=%llu diff=%llu pen=(%llu/%llu) mm=%llu\n",
                row.scenario.c_str(), row.size_r_fmt.c_str(),
                static_cast<unsigned long long>(row.legacy_bg_modified),
                static_cast<unsigned long long>(row.d3a_bg_modified),
                static_cast<unsigned long long>(row.d3b_bg_modified),
                static_cast<unsigned long long>(row.d3a_vs_d3b_diff),
                static_cast<unsigned long long>(row.occ_3a_pen),
                static_cast<unsigned long long>(row.occ_3b_pen),
                static_cast<unsigned long long>(row.gpu_cpu_mismatches));

    if (out_3a_d != nullptr)
        *out_3a_d = std::move(ad);
    if (out_3b_d != nullptr)
        *out_3b_d = std::move(bd);
    if (out_3b_mx != nullptr)
        *out_3b_mx = std::move(bmx);
    if (out_3b_my != nullptr)
        *out_3b_my = std::move(bmy);
    return row;
}

std::uint64_t expected_rect_border(std::uint32_t rw, std::uint32_t rh, std::uint32_t r)
{
    return static_cast<std::uint64_t>(rw + 2u * r) * (rh + 2u * r) -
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
    ofs << "# DLSS-G 角色边缘自适应膨胀 · 第二轮 `3b-rev2 · 双来源轮廓` 离线对照报告\n\n";
    ofs << "- 生成工具：`NgxDlssGDilate3bTest.exe`\n";
    ofs << "- D3D11 设备：`" << driver_name << "`\n";
    ofs << "- 共享着色器：`Dx11FsrBridge/NgxDlssGDilateHlsl.h` (`kDilateMvNearest3bHlsl`)\n";
    ofs << "- 参数默认：`min_rel_jump=" << kDilate3aDefaultMinRelJump
        << "`, `slope_margin=" << kDilate3aDefaultSlopeMargin
        << "`, `static_rel_jump=" << kDilate3bDefaultStaticRelJump << "`\n";
    ofs << "- 验收：`checks=" << g_checks << ", failures=" << g_failures << "`\n\n";
    ofs << "| 场景 | 尺寸 / 半径 / 权重 / 格式 | 前景像素 | 边界像素 | legacy 改写 | 3a 改写 | 3b 改写 | 3a↔3b 差异 | 穿透(3a/3b) | GPU vs CPU 失配 |\n";
    ofs << "|---|---|---:|---:|---:|---:|---:|---:|---:|---:|\n";
    for (const ReportRow &r : rows)
    {
        ofs << "| " << r.scenario
            << " | `" << r.size_r_fmt << "`"
            << " | " << r.fg_pixels
            << " | " << r.fg_boundary_pixels
            << " | " << r.legacy_bg_modified
            << " | " << r.d3a_bg_modified
            << " | " << r.d3b_bg_modified
            << " | " << r.d3a_vs_d3b_diff
            << " | " << r.occ_3a_pen << " / " << r.occ_3b_pen
            << " | " << r.gpu_cpu_mismatches
            << " |\n";
    }
    std::printf("Report written to: %s\n", path.c_str());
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
            std::printf("Usage: NgxDlssGDilate3bTest [--report <path>]\n");
            return 1;
        }
    }

    GpuRunner gpu;
    if (!gpu.init())
        return 1;
    std::printf("NgxDlssGDilate3bTest using D3D11 driver: %s\n", gpu.driver_name.c_str());

    std::vector<ReportRow> rows;

    // 1. 240x240 矩形（r=1, 3, 6, 8, 9）+ 3 种原始 MV 格式覆盖
    {
        const std::uint32_t radii[] = { 1u, 3u, 6u, 8u, 9u };
        const DXGI_FORMAT fmts[] = {
            DXGI_FORMAT_R10G10B10A2_UNORM,
            DXGI_FORMAT_R10G10B10A2_TYPELESS,
            DXGI_FORMAT_R16G16B16A16_UNORM,
            DXGI_FORMAT_R10G10B10A2_UNORM,
            DXGI_FORMAT_R10G10B10A2_TYPELESS,
        };
        for (std::size_t k = 0; k < 5u; ++k)
        {
            Scenario sc("rect_240x240", 240u, 240u, radii[k], fmts[k], 0.1f);
            for (std::uint32_t y = 50u; y < 190u; ++y)
            {
                for (std::uint32_t x = 80u; x < 160u; ++x)
                {
                    const bool edge = (x == 80u || x == 159u || y == 50u || y == 189u);
                    sc.set_fg(x, y, edge ? 0.6f : 0.9f, edge ? 1.5f : -3.0f,
                              edge ? -0.5f : 2.0f);
                }
            }
            const ReportRow row = eval_scenario(gpu, sc);
            const std::uint64_t want = expected_rect_border(80u, 140u, radii[k]);
            CHECK(row.legacy_bg_modified == want);
            CHECK(row.d3a_bg_modified == want);
            CHECK(row.d3b_bg_modified == want);
            rows.push_back(row);
        }
    }

    // 2. 连续斜面（无前景 & 局部贴合前景）
    {
        Scenario sc_no_fg("continuous_slope_no_fg", 96u, 64u, 6u,
                          DXGI_FORMAT_R10G10B10A2_UNORM, 0.2f);
        for (std::uint32_t y = 0u; y < 64u; ++y)
            for (std::uint32_t x = 0u; x < 96u; ++x)
                sc_no_fg.depth[static_cast<std::size_t>(y) * 96u + x] =
                    0.2f + 0.002f * static_cast<float>(x);
        const ReportRow row = eval_scenario(gpu, sc_no_fg);
        CHECK(row.legacy_bg_modified > 0u);
        CHECK(row.d3b_bg_modified == 0u);
        rows.push_back(row);

        Scenario sc_fg("continuous_slope_with_fg", 96u, 64u, 9u,
                       DXGI_FORMAT_R16G16B16A16_UNORM, 0.2f);
        for (std::uint32_t y = 0u; y < 64u; ++y)
            for (std::uint32_t x = 0u; x < 96u; ++x)
                sc_fg.depth[static_cast<std::size_t>(y) * 96u + x] =
                    0.2f + 0.002f * static_cast<float>(x);
        for (std::uint32_t y = 24u; y < 40u; ++y)
            for (std::uint32_t x = 40u; x < 56u; ++x)
                sc_fg.set_fg(x, y, 0.2f + 0.002f * static_cast<float>(x), 1.0f, 0.0f);
        const ReportRow row2 = eval_scenario(gpu, sc_fg);
        CHECK(row2.d3b_bg_modified == 0u);
        rows.push_back(row2);
    }

    // 3. 近处柱子遮挡（d_p > d_q）
    {
        Scenario sc("near_occluder_r6", 64u, 64u, 6u,
                    DXGI_FORMAT_R10G10B10A2_TYPELESS, 0.1f);
        for (std::uint32_t y = 16u; y < 48u; ++y)
            for (std::uint32_t x = 16u; x < 26u; ++x)
                sc.set_px(x, y, 0.85f, 0.0f, 0.0f, 0u);
        for (std::uint32_t y = 16u; y < 48u; ++y)
            for (std::uint32_t x = 26u; x < 44u; ++x)
                sc.set_fg(x, y, 0.55f, 2.0f, -1.0f);
        std::vector<float> bd;
        const ReportRow row = eval_scenario(gpu, sc, nullptr, &bd);
        std::uint64_t mismod = 0u;
        for (std::uint32_t y = 16u; y < 48u; ++y)
            for (std::uint32_t x = 16u; x < 26u; ++x)
                if (f32_bits(bd[y * 64u + x]) != f32_bits(0.85f))
                    ++mismod;
        CHECK(mismod == 0u);
        rows.push_back(row);
    }

    // 4. 手臂与身体交叠：左侧背景更靠近手臂边界，3a 误借躯干高 Z，3b 选最近手臂
    {
        Scenario sc("arm_body_overlap_r6", 64u, 64u, 6u,
                    DXGI_FORMAT_R10G10B10A2_UNORM, 0.1f);
        for (std::uint32_t y = 20u; y < 44u; ++y)
            for (std::uint32_t x = 24u; x < 27u; ++x)
                sc.set_fg(x, y, 0.5f, 1.0f, -2.0f); // 手臂边缘较远 Z=0.5
        for (std::uint32_t y = 16u; y < 48u; ++y)
            for (std::uint32_t x = 29u; x < 44u; ++x)
                sc.set_fg(x, y, 0.85f, -3.0f, 0.5f); // 躯干较近 Z=0.85
        std::vector<float> ad, bd, bmx, bmy;
        const ReportRow row = eval_scenario(gpu, sc, &ad, &bd, &bmx, &bmy);
        const std::size_t probe_idx = 32u * 64u + 23u;
        CHECK(f32_bits(ad[probe_idx]) == f32_bits(0.85f));
        CHECK(f32_bits(bd[probe_idx]) == f32_bits(0.5f));
        CHECK(f32_bits(bmx[probe_idx]) == f32_bits(1.0f));
        CHECK(f32_bits(bmy[probe_idx]) == f32_bits(-2.0f));
        rows.push_back(row);
    }

    // 5. 裙摆与腿交叉：斜向裙摆边缘紧邻背景像素，腿部稍远但反向 Z 更高
    {
        Scenario sc("skirt_leg_cross_r6", 64u, 64u, 6u,
                    DXGI_FORMAT_R10G10B10A2_TYPELESS, 0.1f);
        for (std::uint32_t y = 18u; y < 46u; ++y)
            for (std::uint32_t x = 30u; x < 40u; ++x)
                sc.set_fg(x, y, 0.8f, 0.5f, 1.5f); // 腿（较高 Z，距 probe_x=25 为 5<=6）
        for (std::uint32_t y = 18u; y < 46u; ++y)
        {
            const std::uint32_t sx = 24u + (y - 18u) / 6u;
            sc.set_fg(sx, y, 0.55f, -2.5f, -0.5f); // 裙摆边
        }
        std::vector<float> ad, bd, bmx, bmy;
        const ReportRow row = eval_scenario(gpu, sc, &ad, &bd, &bmx, &bmy);
        const std::size_t probe_idx = 30u * 64u + 25u;
        CHECK(f32_bits(ad[probe_idx]) == f32_bits(0.8f));
        CHECK(f32_bits(bd[probe_idx]) == f32_bits(0.55f));
        CHECK(f32_bits(bmx[probe_idx]) == f32_bits(-2.5f));
        rows.push_back(row);
    }

    // 6. 1px 细发丝邻近更近躯干：背景紧贴发丝应借发丝而非远处高 Z 躯干
    {
        Scenario sc("hair_near_torso_r6", 64u, 64u, 6u,
                    DXGI_FORMAT_R16G16B16A16_UNORM, 0.1f);
        for (std::uint32_t y = 12u; y < 48u; ++y)
            sc.set_fg(24u, y, 0.52f, -1.5f, 0.75f); // 1px 细发丝
        for (std::uint32_t y = 12u; y < 48u; ++y)
            for (std::uint32_t x = 28u; x < 44u; ++x)
                sc.set_fg(x, y, 0.88f, 2.0f, -0.25f); // 躯干高 Z
        std::vector<float> ad, bd, bmx, bmy;
        const ReportRow row = eval_scenario(gpu, sc, &ad, &bd, &bmx, &bmy);
        const std::size_t probe_idx = 30u * 64u + 23u;
        CHECK(f32_bits(ad[probe_idx]) == f32_bits(0.88f));
        CHECK(f32_bits(bd[probe_idx]) == f32_bits(0.52f));
        CHECK(f32_bits(bmx[probe_idx]) == f32_bits(-1.5f));
        CHECK(f32_bits(bmy[probe_idx]) == f32_bits(0.75f));
        rows.push_back(row);
    }

    // 7. 3x3 小精灵（验证不漏选）
    {
        Scenario sprite("small_sprite_3x3_r8", 48u, 48u, 8u,
                        DXGI_FORMAT_R16G16B16A16_UNORM, 0.1f);
        for (std::uint32_t y = 20u; y < 23u; ++y)
            for (std::uint32_t x = 20u; x < 23u; ++x)
                sprite.set_fg(x, y, 0.75f, 0.5f, -0.25f);
        const ReportRow row_s = eval_scenario(gpu, sprite);
        const std::uint64_t want_s = expected_rect_border(3u, 3u, 8u);
        CHECK(row_s.d3b_bg_modified == want_s);
        rows.push_back(row_s);
    }

    // 8. 多层近柱遮挡后方角色（r=6 与 r=9，明确断言 3a 穿透数 > 0 且 3b 穿透数 == 0）
    for (const std::uint32_t rad : { 6u, 9u })
    {
        const std::string label = rad == 6u ? "multilayer_pillar_r6" : "multilayer_pillar_r9";
        Scenario sc(label, 64u, 64u, rad,
                    rad == 6u ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R10G10B10A2_TYPELESS,
                    0.1f);
        // 近景静态柱：x=[28, 30), y=[12, 52)，深度 0.92 高于后方角色 0.62
        for (std::uint32_t y = 12u; y < 52u; ++y)
            for (std::uint32_t x = 28u; x < 30u; ++x)
                sc.set_px(x, y, 0.92f, 0.0f, 0.0f, 0u);
        // 柱后角色：x=[31, 44), y=[16, 48)
        for (std::uint32_t y = 16u; y < 48u; ++y)
            for (std::uint32_t x = 31u; x < 44u; ++x)
                sc.set_fg(x, y, 0.62f, 4.0f, -1.0f);

        std::vector<float> ad(64u * 64u), amx(64u * 64u), amy(64u * 64u);
        std::vector<float> bd(64u * 64u), bmx(64u * 64u), bmy(64u * 64u);
        (void)dilate_mv_boundary_3a_cpu(sc.depth.data(), sc.mv_x.data(), sc.mv_y.data(),
                                        sc.raw_b_f.data(), sc.w, sc.h, sc.radius,
                                        ad.data(), amx.data(), amy.data());
        (void)dilate_mv_nearest_3b_cpu(sc.depth.data(), sc.mv_x.data(), sc.mv_y.data(),
                                       sc.raw_b_f.data(), sc.w, sc.h, sc.radius,
                                       bd.data(), bmx.data(), bmy.data(),
                                       kDilate3aDefaultMinRelJump, kDilate3aDefaultSlopeMargin,
                                       sc.wx2, sc.wy2);

        // 统计柱左侧受阻区域 (x in [31-r, 27], y in [20, 44)) 穿透借用后方角色像素数
        std::uint64_t pen_3a = 0u;
        std::uint64_t pen_3b = 0u;
        const std::uint32_t x_start = 31u - rad;
        for (std::uint32_t y = 20u; y < 44u; ++y)
        {
            for (std::uint32_t x = x_start; x < 28u; ++x)
            {
                const std::size_t idx = static_cast<std::size_t>(y) * 64u + x;
                if (f32_bits(ad[idx]) == f32_bits(0.62f))
                    ++pen_3a;
                if (f32_bits(bd[idx]) == f32_bits(0.62f))
                    ++pen_3b;
            }
        }
        CHECK(pen_3a > 0u);
        CHECK(pen_3b == 0u);
        rows.push_back(eval_scenario(gpu, sc, nullptr, nullptr, nullptr, nullptr, pen_3a, pen_3b));
    }

    // 9. 非等比显示缩放 1920x1080 -> 2560x1080 (wx2=16, wy2=9)，覆盖 r=6 与 r=9
    {
        const DilateDisplayDistWeights w =
            compute_dilate_display_dist_weights(1920u, 1080u, 2560u, 1080u);
        CHECK(w.wx2 == 16u && w.wy2 == 9u);

        for (const std::uint32_t rad : { 6u, 9u })
        {
            const std::string label = rad == 6u ? "aniso_1920to2560_r6" : "aniso_1920to2560_r9";
            Scenario sc(label, 64u, 64u, rad, DXGI_FORMAT_R10G10B10A2_UNORM, 0.1f, w.wx2, w.wy2);
            // 测试点 (32, 32)：
            //   A: (32, 35) dy=+3 -> dist2 = 9*9 = 81（显示上更近，Z=0.5）
            //   B: (35, 32) dx=+3 -> dist2 = 9*16 = 144（渲染像素等距但显示更远，Z=0.9）
            sc.set_fg(32u, 35u, 0.5f, 1.0f, 0.5f);
            sc.set_fg(35u, 32u, 0.9f, -2.0f, 0.25f);
            // 等距破平局点 (16, 16)：
            //   C: (19, 16) dx=+3 -> dist2 = 9*16 = 144 (Z=0.55)
            //   D: (16, 20) dy=+4 -> dist2 = 16*9 = 144 (Z=0.82，应胜出)
            sc.set_fg(19u, 16u, 0.55f, 2.0f, 0.0f);
            sc.set_fg(16u, 20u, 0.82f, -3.5f, 1.25f);

            std::vector<float> ad, bd, bmx, bmy;
            const ReportRow row = eval_scenario(gpu, sc, &ad, &bd, &bmx, &bmy);
            const std::size_t p_strict = 32u * 64u + 32u;
            const std::size_t p_tie = 16u * 64u + 16u;
            CHECK(f32_bits(ad[p_strict]) == f32_bits(0.9f));
            CHECK(f32_bits(bd[p_strict]) == f32_bits(0.5f));
            CHECK(f32_bits(bmx[p_strict]) == f32_bits(1.0f));
            CHECK(f32_bits(bd[p_tie]) == f32_bits(0.82f));
            CHECK(f32_bits(bmx[p_tie]) == f32_bits(-3.5f));
            CHECK(f32_bits(bmy[p_tie]) == f32_bits(1.25f));
            rows.push_back(row);
        }
    }

    // 10. 毕达哥拉斯等距 (3, 4)/(5, 0) 破平局 + 同距同深行优先破平局
    {
        Scenario sc("pythagorean_and_row_tie_r6", 64u, 64u, 6u,
                    DXGI_FORMAT_R10G10B10A2_UNORM, 0.1f);
        // (20, 20): (+3,+4) dist2=25 Z=0.6 vs (+5,0) dist2=25 Z=0.88
        sc.set_fg(23u, 24u, 0.6f, 1.0f, 0.0f);
        sc.set_fg(25u, 20u, 0.88f, -4.0f, 2.0f);
        // (44, 44): 同距(dist=2) 同深(0.7)，dy=-2 最先扫到
        sc.set_fg(44u, 42u, 0.7f, 1.25f, 0.0f);
        sc.set_fg(42u, 44u, 0.7f, 2.25f, 0.0f);
        sc.set_fg(46u, 44u, 0.7f, 3.25f, 0.0f);
        sc.set_fg(44u, 46u, 0.7f, 4.25f, 0.0f);

        std::vector<float> bd, bmx, bmy;
        const ReportRow row = eval_scenario(gpu, sc, nullptr, &bd, &bmx, &bmy);
        const std::size_t p_py = 20u * 64u + 20u;
        const std::size_t p_rm = 44u * 64u + 44u;
        CHECK(f32_bits(bd[p_py]) == f32_bits(0.88f));
        CHECK(f32_bits(bmx[p_py]) == f32_bits(-4.0f));
        CHECK(f32_bits(bmy[p_py]) == f32_bits(2.0f));
        CHECK(f32_bits(bd[p_rm]) == f32_bits(0.7f));
        CHECK(f32_bits(bmx[p_rm]) == f32_bits(1.25f));
        rows.push_back(row);
    }

    // 11. 奇数尺寸 137x103：r=8（LDS 越界线程）与 r=9（直采分支）+ 四角 + NaN/+Inf/-Inf + Y 翻转
    for (const std::uint32_t rad : { 8u, 9u })
    {
        const std::string label =
            rad == 8u ? "odd_137x103_r8_edge_nan_y" : "odd_137x103_r9_edge_nan_y";
        Scenario sc(label, 137u, 103u, rad, DXGI_FORMAT_R10G10B10A2_TYPELESS, 0.1f);
        auto place_corner = [&](std::uint32_t x0, std::uint32_t y0,
                                std::uint32_t ox, std::uint32_t oy)
        {
            for (std::uint32_t dy = 0u; dy < 2u; ++dy)
            {
                for (std::uint32_t dx = 0u; dx < 2u; ++dx)
                {
                    const std::uint32_t x = x0 + dx;
                    const std::uint32_t y = y0 + dy;
                    const bool outer = (x == ox && y == oy);
                    sc.set_fg(x, y, outer ? 0.95f : 0.6f, outer ? 4.0f : 1.0f, 0.0f);
                }
            }
        };
        place_corner(0u, 0u, 0u, 0u);
        place_corner(135u, 0u, 136u, 0u);
        place_corner(0u, 101u, 0u, 102u);
        place_corner(135u, 101u, 136u, 102u);

        sc.set_fg(40u, 15u, 0.7f, 1.5f, 0.25f);
        sc.set_fg(42u, 15u, 0.7f, -2.5f, 0.75f);
        sc.depth[15u * 137u + 41u] = std::numeric_limits<float>::quiet_NaN();
        sc.depth[16u * 137u + 41u] = std::numeric_limits<float>::infinity();
        sc.depth[17u * 137u + 41u] = -std::numeric_limits<float>::infinity();
        sc.set_fg(41u, 14u, std::numeric_limits<float>::quiet_NaN(), 9.0f, 9.0f);
        sc.set_fg(43u, 14u, std::numeric_limits<float>::infinity(), 8.0f, 8.0f);
        sc.set_fg(44u, 14u, -std::numeric_limits<float>::infinity(), 7.0f, 7.0f);
        // 加入中间静物遮挡像素验证奇偶尺寸下遮挡检查亦零失配
        sc.set_px(60u, 50u, 0.93f, 0.0f, 0.0f, 0u);
        sc.set_fg(63u, 50u, 0.65f, 3.0f, -1.0f);

        rows.push_back(eval_scenario(gpu, sc));
    }

    // 12. B 通道阈值边界（10-bit 511/1023 vs 512/1023；16-bit 32767/65535 vs 32768/65535）
    // 2026-12-29（§43 3b-rev2）：改用 0.105f vs 0.1f（相对跳变 4.76% 严格介于 0.02 与 0.15 之间），
    // 同时精确验证 B > 0.5 阈值边界与静态 0.15 阈值隔离。
    {
        Scenario b10("b_thresh_10bit_r3", 32u, 32u, 3u,
                     DXGI_FORMAT_R10G10B10A2_UNORM, 0.1f);
        b10.set_px(10u, 10u, 0.105f, 1.0f, 0.0f, 511u);
        b10.set_px(22u, 22u, 0.105f, 2.0f, 0.0f, 512u);
        const ReportRow row10 = eval_scenario(gpu, b10);
        CHECK(row10.fg_pixels == 1u);
        CHECK(row10.d3b_bg_modified == expected_rect_border(1u, 1u, 3u));
        rows.push_back(row10);

        Scenario b16("b_thresh_16bit_r3", 32u, 32u, 3u,
                     DXGI_FORMAT_R16G16B16A16_UNORM, 0.1f);
        b16.set_px(10u, 10u, 0.105f, 1.0f, 0.0f, 32767u);
        b16.set_px(22u, 22u, 0.105f, 2.0f, 0.0f, 32768u);
        const ReportRow row16 = eval_scenario(gpu, b16);
        CHECK(row16.fg_pixels == 1u);
        CHECK(row16.d3b_bg_modified == expected_rect_border(1u, 1u, 3u));
        rows.push_back(row16);
    }

    // 13. 2026-12-29（§43 3b-rev2）：静态拱形栏杆对远景天空（r=6 与 r=9）
    for (const std::uint32_t rad : { 6u, 9u })
    {
        const std::string label =
            rad == 6u ? "static_arch_railing_sky_r6" : "static_arch_railing_sky_r9";
        Scenario sc(label, 96u, 64u, rad, DXGI_FORMAT_R10G10B10A2_UNORM, 0.001f);
        std::vector<std::uint8_t> is_rail(96u * 64u, 0u);
        // 弯曲静态拱形栏杆（B=0, d=0.15f），模拟双侧拱顶与立柱轮廓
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
                {
                    sc.set_px(x, y, 0.15f, -1.25f, 0.5f, 0u);
                    is_rail[y * 96u + x] = 1u;
                }
            }
        }
        std::vector<float> ad, bd, bmx, bmy;
        const ReportRow row = eval_scenario(gpu, sc, &ad, &bd, &bmx, &bmy);
        CHECK(row.d3a_bg_modified == 0u);
        std::uint64_t ring1_missing = 0u;
        std::uint64_t rail_mismod = 0u;
        for (std::uint32_t y = 0u; y < 64u; ++y)
        {
            for (std::uint32_t x = 0u; x < 96u; ++x)
            {
                const std::size_t idx = static_cast<std::size_t>(y) * 96u + x;
                if (is_rail[idx])
                {
                    if (f32_bits(bd[idx]) != f32_bits(0.15f) ||
                        f32_bits(bmx[idx]) != f32_bits(-1.25f) ||
                        f32_bits(bmy[idx]) != f32_bits(0.5f))
                        ++rail_mismod;
                }
                else
                {
                    bool adj_rail = false;
                    for (int ny = -1; ny <= 1 && !adj_rail; ++ny)
                    {
                        for (int nx = -1; nx <= 1; ++nx)
                        {
                            if (nx == 0 && ny == 0)
                                continue;
                            const int nbx = static_cast<int>(x) + nx;
                            const int nby = static_cast<int>(y) + ny;
                            if (nbx >= 0 && nbx < 96 && nby >= 0 && nby < 64 &&
                                is_rail[static_cast<std::size_t>(nby) * 96u +
                                        static_cast<std::size_t>(nbx)])
                            {
                                adj_rail = true;
                                break;
                            }
                        }
                    }
                    if (adj_rail &&
                        (f32_bits(bd[idx]) != f32_bits(0.15f) ||
                         f32_bits(bmx[idx]) != f32_bits(-1.25f) ||
                         f32_bits(bmy[idx]) != f32_bits(0.5f)))
                        ++ring1_missing;
                }
            }
        }
        CHECK(rail_mismod == 0u);
        CHECK(ring1_missing == 0u);
        CHECK(row.d3b_bg_modified > 0u);
        rows.push_back(row);
    }

    // 14. 静态 5% 细小台阶（0.20f vs 0.21f，4.76% < 15%）：断言 3b 改写 0
    {
        Scenario sc("static_small_step_no_dilate_r6", 64u, 64u, 6u,
                    DXGI_FORMAT_R10G10B10A2_UNORM, 0.20f);
        for (std::uint32_t y = 16u; y < 48u; ++y)
            for (std::uint32_t x = 20u; x < 44u; ++x)
                sc.set_px(x, y, 0.21f, 1.5f, -0.5f, 0u);
        const ReportRow row = eval_scenario(gpu, sc);
        CHECK(row.d3a_bg_modified == 0u);
        CHECK(row.d3b_bg_modified == 0u);
        rows.push_back(row);
    }

    // 15. 双道静态栏杆夹 1px 天空窄缝：抗断崖 bg_step_p 不毒化窄缝
    {
        Scenario sc("static_narrow_gap_1px_r6", 64u, 48u, 6u,
                    DXGI_FORMAT_R10G10B10A2_TYPELESS, 0.001f);
        for (std::uint32_t x = 16u; x < 48u; ++x)
        {
            sc.set_px(x, 22u, 0.15f, -1.5f, 0.25f, 0u);
            sc.set_px(x, 24u, 0.15f, 1.5f, -0.25f, 0u);
        }
        std::vector<float> bd, bmx, bmy;
        const ReportRow row = eval_scenario(gpu, sc, nullptr, &bd, &bmx, &bmy);
        CHECK(row.d3a_bg_modified == 0u);
        std::uint64_t gap_unprotected = 0u;
        for (std::uint32_t x = 16u; x < 48u; ++x)
        {
            const std::size_t idx = 23u * 64u + x;
            if (f32_bits(bd[idx]) != f32_bits(0.15f))
                ++gap_unprotected;
        }
        CHECK(gap_unprotected == 0u);
        rows.push_back(row);
    }

    // 16. LDS 早退边界校验（s=0.9f IEEE-754 舍入边界，r=8 走 LDS 路径）
    // float32 下 3.0f - 0.3f = 2.7f > 3.0f * 0.9f (2.6999998f)，严格检验 LDS 早退不假跳过。
    {
        Scenario sc("lds_early_exit_s09_boundary_r8", 32u, 32u, 8u,
                    DXGI_FORMAT_R10G10B10A2_UNORM, 0.3f, 1u, 1u, 0.9f);
        sc.set_px(16u, 16u, 3.0f, -2.0f, 1.0f, 0u);
        const ReportRow row = eval_scenario(gpu, sc);
        CHECK(row.d3b_bg_modified > 0u);
        rows.push_back(row);
    }

    if (!report_path.empty())
        write_report(report_path, gpu.driver_name, rows);

    std::printf("=== NgxDlssGDilate3bTest: %d checks, %d failures ===\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
