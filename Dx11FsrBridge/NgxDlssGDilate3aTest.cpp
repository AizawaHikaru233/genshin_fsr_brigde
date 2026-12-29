// NgxDlssGDilate3aTest.cpp —— DLSS-G §43 首轮 3a 边界膨胀 GPU/CPU 逐像素对照测试。
//
// 2026-12-29（§43 3a）：
//   1) 直接编译共享头 NgxDlssGDilateHlsl.h 中的 kDilateMvBoundary3aHlsl，与 NgxDlssG.h 的
//      dilate_mv_boundary_3a_cpu 逐像素核对 depth 与 mv.x/y（要求 0 mismatch）；
//   2) 硬件设备优先，不可用时回退 WARP；不依赖 DX11FSRBRIDGE_ENABLE_NGX / DLSSG；
//   3) R10G10B10A2_TYPELESS(23) 通过 R10G10B10A2_UNORM(24) typed 孪生 + CopyResource 初始化，
//      避免对 TYPELESS 纹理直接 UpdateSubresource；
//   4) 可选 `--report <path>` 输出离线合成场景汇总 Markdown 表（无参时仅打印 stdout）。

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
using ngx_dlssg::DilateBoundary3aStats;
using ngx_dlssg::dilate_mv_boundary_3a_cpu;
using ngx_dlssg::dilate_mv_legacy_cpu;
using ngx_dlssg::dilate_raw_motion_srv_format;
using ngx_dlssg::kDilate3aDefaultMinRelJump;
using ngx_dlssg::kDilate3aDefaultSlopeMargin;
using ngx_dlssg::kDilateMvBoundary3aHlsl;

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

// 精确 IEEE-754 half <-> float 编解码（测试输入使用精确 FP16 可表示值，消除伪 mismatch）。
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

struct Dilate3aCbData
{
    int radius;
    float min_rel_jump;
    float slope_margin;
    int pad0;
};

struct Scenario
{
    std::string name;
    std::uint32_t w = 0;
    std::uint32_t h = 0;
    std::uint32_t radius = 1;
    DXGI_FORMAT raw_fmt = DXGI_FORMAT_R10G10B10A2_UNORM;
    std::vector<float> depth;
    std::vector<float> mv_x;
    std::vector<float> mv_y;
    std::vector<std::uint32_t> raw_b_q; // 10-bit (0..1023) 或 16-bit (0..65535)
    std::vector<float> raw_b_f;           // 精确归一化 float（与 GPU UNORM 采样值一致）

    Scenario(std::string n, std::uint32_t width, std::uint32_t height, std::uint32_t r,
             DXGI_FORMAT fmt = DXGI_FORMAT_R10G10B10A2_UNORM, float bg_d = 0.1f)
        : name(std::move(n)), w(width), h(height), radius(r), raw_fmt(fmt),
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
    std::uint64_t slope_or_near_mismod = 0;
    std::uint64_t thin_or_sprite_missed = 0;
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
        hr = D3DCompile(kDilateMvBoundary3aHlsl, sizeof(kDilateMvBoundary3aHlsl) - 1,
                        "ngx_dlssg_dilate_mv_3a", nullptr, nullptr, "main", "cs_5_0",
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

        // 3. in_motion_raw（TYPELESS(23) 严禁直接 UpdateSubresource，改由 UNORM(24) typed 孪生 CopyResource）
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

        // 5. CB
        const Dilate3aCbData cb_data {
            static_cast<int>(sc.radius),
            kDilate3aDefaultMinRelJump,
            kDilate3aDefaultSlopeMargin,
            0
        };
        D3D11_BUFFER_DESC bd {};
        bd.ByteWidth = sizeof(Dilate3aCbData);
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

ReportRow eval_scenario(const GpuRunner &gpu, const Scenario &sc,
                        std::uint64_t slope_or_near_mismod = 0u,
                        std::uint64_t thin_or_sprite_missed = 0u)
{
    const std::size_t n = static_cast<std::size_t>(sc.w) * sc.h;
    std::vector<float> cd(n, 0.0f), cmx(n, 0.0f), cmy(n, 0.0f);
    std::vector<float> gd, gmx, gmy;

    const DilateBoundary3aStats st = dilate_mv_boundary_3a_cpu(
        sc.depth.data(), sc.mv_x.data(), sc.mv_y.data(), sc.raw_b_f.data(),
        sc.w, sc.h, sc.radius, cd.data(), cmx.data(), cmy.data());
    const std::uint64_t legacy_mod = dilate_mv_legacy_cpu(
        sc.depth.data(), sc.raw_b_f.data(), sc.w, sc.h, sc.radius);

    const bool gpu_ok = gpu.run_gpu(sc, gd, gmx, gmy);
    CHECK(gpu_ok);
    const std::uint64_t mm = gpu_ok ? count_mismatches(gd, gmx, gmy, cd, cmx, cmy, sc.name.c_str())
                                    : n;
    CHECK(mm == 0u);

    ReportRow row;
    row.scenario = sc.name;
    row.size_r_fmt = std::to_string(sc.w) + "x" + std::to_string(sc.h) + " r=" +
                     std::to_string(sc.radius) + " " + fmt_name(sc.raw_fmt);
    row.fg_pixels = st.fg_pixels;
    row.fg_boundary_pixels = st.fg_boundary_pixels;
    row.legacy_bg_modified = legacy_mod;
    row.d3a_bg_modified = st.bg_modified_pixels;
    row.slope_or_near_mismod = slope_or_near_mismod;
    row.thin_or_sprite_missed = thin_or_sprite_missed;
    row.gpu_cpu_mismatches = mm;

    std::printf("[%-26s] %-38s fg=%llu bnd=%llu legacy_bg=%llu 3a_bg=%llu mm=%llu\n",
                row.scenario.c_str(), row.size_r_fmt.c_str(),
                static_cast<unsigned long long>(row.fg_pixels),
                static_cast<unsigned long long>(row.fg_boundary_pixels),
                static_cast<unsigned long long>(row.legacy_bg_modified),
                static_cast<unsigned long long>(row.d3a_bg_modified),
                static_cast<unsigned long long>(row.gpu_cpu_mismatches));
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
    ofs << "# DLSS-G 角色边缘自适应膨胀 · 首轮 `3a · 边界` 离线对照报告\n\n";
    ofs << "- 生成工具：`NgxDlssGDilate3aTest.exe`\n";
    ofs << "- D3D11 设备：`" << driver_name << "`\n";
    ofs << "- 共享着色器：`Dx11FsrBridge/NgxDlssGDilateHlsl.h` (`kDilateMvBoundary3aHlsl`)\n";
    ofs << "- 参数默认：`min_rel_jump=" << kDilate3aDefaultMinRelJump
        << "`, `slope_margin=" << kDilate3aDefaultSlopeMargin << "`\n";
    ofs << "- 验收：`checks=" << g_checks << ", failures=" << g_failures << "`\n\n";
    ofs << "| 场景 | 尺寸 / 半径 / 格式 | 前景像素 | 前景边界像素 | 旧算法改写背景 | 3a 改写背景 | 斜面/近物误改 | 发丝/小精灵漏选 | GPU vs CPU 失配 |\n";
    ofs << "|---|---|---:|---:|---:|---:|---:|---:|---:|\n";
    for (const ReportRow &r : rows)
    {
        ofs << "| " << r.scenario
            << " | `" << r.size_r_fmt << "`"
            << " | " << r.fg_pixels
            << " | " << r.fg_boundary_pixels
            << " | " << r.legacy_bg_modified
            << " | " << r.d3a_bg_modified
            << " | " << r.slope_or_near_mismod
            << " | " << r.thin_or_sprite_missed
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
            std::printf("Usage: NgxDlssGDilate3aTest [--report <path>]\n");
            return 1;
        }
    }

    GpuRunner gpu;
    if (!gpu.init())
        return 1;
    std::printf("NgxDlssGDilate3aTest using D3D11 driver: %s\n", gpu.driver_name.c_str());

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
        const ReportRow row = eval_scenario(gpu, sc_no_fg, 0u, 0u);
        CHECK(row.legacy_bg_modified > 0u);
        CHECK(row.d3a_bg_modified == 0u);
        ReportRow fixed = row;
        fixed.slope_or_near_mismod = row.d3a_bg_modified;
        rows.push_back(fixed);

        Scenario sc_fg("continuous_slope_with_fg", 96u, 64u, 9u,
                       DXGI_FORMAT_R16G16B16A16_UNORM, 0.2f);
        for (std::uint32_t y = 0u; y < 64u; ++y)
            for (std::uint32_t x = 0u; x < 96u; ++x)
                sc_fg.depth[static_cast<std::size_t>(y) * 96u + x] =
                    0.2f + 0.002f * static_cast<float>(x);
        for (std::uint32_t y = 24u; y < 40u; ++y)
            for (std::uint32_t x = 40u; x < 56u; ++x)
                sc_fg.set_fg(x, y, 0.2f + 0.002f * static_cast<float>(x), 1.0f, 0.0f);
        const ReportRow row2 = eval_scenario(gpu, sc_fg, 0u, 0u);
        CHECK(row2.d3a_bg_modified == 0u);
        ReportRow fixed2 = row2;
        fixed2.slope_or_near_mismod = row2.d3a_bg_modified;
        rows.push_back(fixed2);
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
        std::vector<float> cd(64u * 64u), cmx(64u * 64u), cmy(64u * 64u);
        (void)dilate_mv_boundary_3a_cpu(sc.depth.data(), sc.mv_x.data(), sc.mv_y.data(),
                                        sc.raw_b_f.data(), sc.w, sc.h, sc.radius,
                                        cd.data(), cmx.data(), cmy.data());
        std::uint64_t mismod = 0u;
        for (std::uint32_t y = 16u; y < 48u; ++y)
            for (std::uint32_t x = 16u; x < 26u; ++x)
                if (f32_bits(cd[y * 64u + x]) != f32_bits(0.85f))
                    ++mismod;
        CHECK(mismod == 0u);
        rows.push_back(eval_scenario(gpu, sc, mismod, 0u));
    }

    // 4. 1px 细发丝 & 3x3 小精灵
    {
        Scenario hair("thin_hair_1px_r3", 48u, 48u, 3u, DXGI_FORMAT_R10G10B10A2_UNORM, 0.1f);
        for (std::uint32_t y = 12u; y < 36u; ++y)
            hair.set_fg(24u, y, 0.7f, -1.0f, 0.5f);
        const ReportRow row_h = eval_scenario(gpu, hair);
        const std::uint64_t want_h = expected_rect_border(1u, 24u, 3u);
        CHECK(row_h.d3a_bg_modified == want_h);
        ReportRow fixed_h = row_h;
        fixed_h.thin_or_sprite_missed = want_h > row_h.d3a_bg_modified
                                            ? (want_h - row_h.d3a_bg_modified)
                                            : 0u;
        rows.push_back(fixed_h);

        Scenario sprite("small_sprite_3x3_r8", 48u, 48u, 8u,
                        DXGI_FORMAT_R16G16B16A16_UNORM, 0.1f);
        for (std::uint32_t y = 20u; y < 23u; ++y)
            for (std::uint32_t x = 20u; x < 23u; ++x)
                sprite.set_fg(x, y, 0.75f, 0.5f, -0.25f);
        const ReportRow row_s = eval_scenario(gpu, sprite);
        const std::uint64_t want_s = expected_rect_border(3u, 3u, 8u);
        CHECK(row_s.d3a_bg_modified == want_s);
        ReportRow fixed_s = row_s;
        fixed_s.thin_or_sprite_missed = want_s > row_s.d3a_bg_modified
                                            ? (want_s - row_s.d3a_bg_modified)
                                            : 0u;
        rows.push_back(fixed_s);
    }

    // 5. 同速平移（深度跳变仍保成对同源，且前景内部 0 改写）
    {
        Scenario sc("same_speed_pan_r6", 80u, 80u, 6u, DXGI_FORMAT_R10G10B10A2_UNORM, 0.1f);
        for (std::size_t i = 0; i < 80u * 80u; ++i)
        {
            sc.mv_x[i] = 2.0f;
            sc.mv_y[i] = -1.0f;
        }
        for (std::uint32_t y = 25u; y < 55u; ++y)
            for (std::uint32_t x = 25u; x < 55u; ++x)
                sc.set_fg(x, y, 0.65f, 2.0f, -1.0f);
        const ReportRow row = eval_scenario(gpu, sc);
        CHECK(row.d3a_bg_modified == expected_rect_border(30u, 30u, 6u));
        rows.push_back(row);
    }

    // 6. 奇数尺寸 137x103 + 四角 + 并列深度 + NaN/+Inf/-Inf + Y 翻转不对称
    {
        Scenario sc("odd_137x103_edge_nan_y", 137u, 103u, 9u,
                    DXGI_FORMAT_R10G10B10A2_TYPELESS, 0.1f);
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

        // 顶部偏左并列深度 + 非有限深度（同时验证 Y 翻转不对称）
        sc.set_fg(40u, 15u, 0.7f, 1.5f, 0.25f);
        sc.set_fg(42u, 15u, 0.7f, -2.5f, 0.75f);
        sc.depth[15u * 137u + 41u] = std::numeric_limits<float>::quiet_NaN();
        sc.depth[16u * 137u + 41u] = std::numeric_limits<float>::infinity();
        sc.depth[17u * 137u + 41u] = -std::numeric_limits<float>::infinity();
        sc.set_fg(41u, 14u, std::numeric_limits<float>::quiet_NaN(), 9.0f, 9.0f);
        sc.set_fg(43u, 14u, std::numeric_limits<float>::infinity(), 8.0f, 8.0f);
        sc.set_fg(44u, 14u, -std::numeric_limits<float>::infinity(), 7.0f, 7.0f);

        rows.push_back(eval_scenario(gpu, sc));
    }

    // 7. B 通道阈值边界（10-bit 511/1023 vs 512/1023；16-bit 32767/65535 vs 32768/65535）
    {
        Scenario b10("b_thresh_10bit_r3", 32u, 32u, 3u,
                     DXGI_FORMAT_R10G10B10A2_UNORM, 0.1f);
        b10.set_px(10u, 10u, 0.8f, 1.0f, 0.0f, 511u); // <= 0.5 -> 非前景
        b10.set_px(22u, 22u, 0.8f, 2.0f, 0.0f, 512u); // >  0.5 -> 前景
        const ReportRow row10 = eval_scenario(gpu, b10);
        CHECK(row10.fg_pixels == 1u);
        CHECK(row10.d3a_bg_modified == expected_rect_border(1u, 1u, 3u));
        rows.push_back(row10);

        Scenario b16("b_thresh_16bit_r3", 32u, 32u, 3u,
                     DXGI_FORMAT_R16G16B16A16_UNORM, 0.1f);
        b16.set_px(10u, 10u, 0.8f, 1.0f, 0.0f, 32767u); // <= 0.5 -> 非前景
        b16.set_px(22u, 22u, 0.8f, 2.0f, 0.0f, 32768u); // >  0.5 -> 前景
        const ReportRow row16 = eval_scenario(gpu, b16);
        CHECK(row16.fg_pixels == 1u);
        CHECK(row16.d3a_bg_modified == expected_rect_border(1u, 1u, 3u));
        rows.push_back(row16);
    }

    if (!report_path.empty())
        write_report(report_path, gpu.driver_name, rows);

    std::printf("=== NgxDlssGDilate3aTest: %d checks, %d failures ===\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
