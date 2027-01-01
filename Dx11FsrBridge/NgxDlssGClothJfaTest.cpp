// NgxDlssGClothJfaTest.cpp —— 布料深度修复 1/4 分辨率 JFA 单步链 vs 8/4/2/1 LDS 融合版 GPU 逐比特等价性测试。
//
// 直接编译共享头 NgxDlssGClothJfaHlsl.h 中的生产着色器 kClothDepthJfaHlsl 与 kClothDepthJfa8421Hlsl，
// 用同一份 R32_UINT 种子输入纹理分别跑原单步链与融合链（含预建 IMMUTABLE 步长 CB），
// 逐像素按位核对输出 R32_UINT 坐标纹理，要求全用例 mismatch == 0：
//   1) 5 步（16,8,4,2,1）与 6 步（32,16,8,4,2,1）；
//   2) 非 16 倍数宽高（481x271、17x19、1x1）及标准 1/4 分辨率（320x200、960x540）；
//   3) 跨 16x16 线程组边界（含 halo ±15 与底右边缘）；
//   4) 等距种子 tie-breaking（轴向/对角/跨边界对称等距种子）；
//   5) 空种子（全图 0xFFFFFFFFu）。
// 硬件 D3D11 优先，不可用时回退 WARP；不依赖 DX11FSRBRIDGE_ENABLE_NGX / DLSSG 宏。

#include "NgxDlssG.h"
#include "NgxDlssGClothJfaHlsl.h"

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
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace
{

using Microsoft::WRL::ComPtr;
using ngx_dlssg::compute_cloth_depth_repair_params;
using ngx_dlssg::compute_cloth_jfa_dispatch_groups;
using ngx_dlssg::kClothDepthJfa8421Hlsl;
using ngx_dlssg::kClothDepthJfaHlsl;

constexpr std::uint32_t kEmptySeed = 0xFFFFFFFFu;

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

inline std::uint32_t pack_seed(std::uint32_t x, std::uint32_t y) noexcept
{
    return (y << 16u) | (x & 0xFFFFu);
}

struct GpuRunner
{
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11ComputeShader> cs_single;
    ComPtr<ID3D11ComputeShader> cs_fused;
    ComPtr<ID3D11Buffer> step_cbs[6]; // IMMUTABLE 步长 CB：1, 2, 4, 8, 16, 32
    ComPtr<ID3D11Buffer> dynamic_cb;  // 默认路径对照 CB
    bool is_warp = false;

    bool init()
    {
        const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL got {};
        HRESULT hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0u,
            levels, 2u, D3D11_SDK_VERSION,
            dev.GetAddressOf(), &got, ctx.GetAddressOf());
        if (FAILED(hr))
        {
            hr = D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0u,
                levels, 2u, D3D11_SDK_VERSION,
                dev.GetAddressOf(), &got, ctx.GetAddressOf());
            if (FAILED(hr))
            {
                std::printf("ERROR: D3D11CreateDevice failed (hr=0x%08X)\n", static_cast<unsigned>(hr));
                return false;
            }
            is_warp = true;
        }

        auto compile_cs = [&](const char *src, const char *name, ComPtr<ID3D11ComputeShader> &out_cs) -> bool
        {
            ComPtr<ID3DBlob> blob;
            ComPtr<ID3DBlob> err;
            const HRESULT chr = D3DCompile(
                src, std::strlen(src), name, nullptr, nullptr,
                "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0u,
                blob.GetAddressOf(), err.GetAddressOf());
            if (FAILED(chr) || !blob)
            {
                std::printf("ERROR: D3DCompile(%s) failed: %s\n",
                            name, err ? static_cast<const char *>(err->GetBufferPointer()) : "(no msg)");
                return false;
            }
            return SUCCEEDED(dev->CreateComputeShader(
                blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, out_cs.GetAddressOf()));
        };

        if (!compile_cs(kClothDepthJfaHlsl, "kClothDepthJfaHlsl", cs_single))
            return false;
        if (!compile_cs(kClothDepthJfa8421Hlsl, "kClothDepthJfa8421Hlsl", cs_fused))
            return false;

        // 预建 6 个 IMMUTABLE 步长常量缓冲（与 NgxDlssG.cpp 布局完全一致）
        for (int i = 0; i < 6; ++i)
        {
            std::uint32_t init_data[8] = { 1u << i, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
            D3D11_BUFFER_DESC cbd {};
            cbd.ByteWidth = 32u;
            cbd.Usage = D3D11_USAGE_IMMUTABLE;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            D3D11_SUBRESOURCE_DATA init {};
            init.pSysMem = init_data;
            if (FAILED(dev->CreateBuffer(&cbd, &init, step_cbs[i].GetAddressOf())))
                return false;
        }

        D3D11_BUFFER_DESC dyn_desc {};
        dyn_desc.ByteWidth = 32u;
        dyn_desc.Usage = D3D11_USAGE_DEFAULT;
        dyn_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(dev->CreateBuffer(&dyn_desc, nullptr, dynamic_cb.GetAddressOf())))
            return false;

        return true;
    }

    bool run_chain(
        std::uint32_t w,
        std::uint32_t h,
        const std::vector<std::uint32_t> &seed_in,
        const std::vector<std::uint32_t> &steps,
        bool use_fused_8421,
        bool use_immutable_cb,
        std::vector<std::uint32_t> &out_u32) const
    {
        if (seed_in.size() != static_cast<std::size_t>(w) * h)
            return false;

        D3D11_TEXTURE2D_DESC td {};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1u;
        td.ArraySize = 1u;
        td.Format = DXGI_FORMAT_R32_UINT;
        td.SampleDesc.Count = 1u;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

        D3D11_SUBRESOURCE_DATA init0 {};
        init0.pSysMem = seed_in.data();
        init0.SysMemPitch = w * sizeof(std::uint32_t);

        ComPtr<ID3D11Texture2D> tex[2];
        ComPtr<ID3D11ShaderResourceView> srv[2];
        ComPtr<ID3D11UnorderedAccessView> uav[2];
        if (FAILED(dev->CreateTexture2D(&td, &init0, tex[0].GetAddressOf())))
            return false;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, tex[1].GetAddressOf())))
            return false;

        D3D11_SHADER_RESOURCE_VIEW_DESC srvd {};
        srvd.Format = DXGI_FORMAT_R32_UINT;
        srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvd.Texture2D.MipLevels = 1u;
        D3D11_UNORDERED_ACCESS_VIEW_DESC uavd {};
        uavd.Format = DXGI_FORMAT_R32_UINT;
        uavd.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        for (int i = 0; i < 2; ++i)
        {
            if (FAILED(dev->CreateShaderResourceView(tex[i].Get(), &srvd, srv[i].GetAddressOf())))
                return false;
            if (FAILED(dev->CreateUnorderedAccessView(tex[i].Get(), &uavd, uav[i].GetAddressOf())))
                return false;
        }

        const bool can_fuse = use_fused_8421 && steps.size() >= 4u &&
            steps[steps.size() - 4u] == 8u &&
            steps[steps.size() - 3u] == 4u &&
            steps[steps.size() - 2u] == 2u &&
            steps[steps.size() - 1u] == 1u;
        const std::size_t single_count = can_fuse ? (steps.size() - 4u) : steps.size();
        const auto single_groups = compute_cloth_jfa_dispatch_groups(w, h);
        ID3D11ShaderResourceView *null_srv = nullptr;
        ID3D11UnorderedAccessView *null_uav = nullptr;

        std::uint32_t cur_idx = 0u;
        if (single_count > 0u)
        {
            ctx->CSSetShader(cs_single.Get(), nullptr, 0u);
            for (std::size_t i = 0; i < single_count; ++i)
            {
                const std::uint32_t src = cur_idx;
                const std::uint32_t dst = cur_idx ^ 1u;
                const std::uint32_t step = steps[i];
                ID3D11Buffer *cb = nullptr;
                if (use_immutable_cb)
                {
                    for (int k = 0; k < 6; ++k)
                    {
                        if (step == (1u << k))
                        {
                            cb = step_cbs[k].Get();
                            break;
                        }
                    }
                }
                if (!cb)
                {
                    std::uint32_t cb_data[8] = { step, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
                    ctx->UpdateSubresource(dynamic_cb.Get(), 0u, nullptr, cb_data, 0u, 0u);
                    cb = dynamic_cb.Get();
                }
                ID3D11ShaderResourceView *s = srv[src].Get();
                ID3D11UnorderedAccessView *u = uav[dst].Get();
                ctx->CSSetConstantBuffers(0u, 1u, &cb);
                ctx->CSSetShaderResources(0u, 1u, &s);
                ctx->CSSetUnorderedAccessViews(0u, 1u, &u, nullptr);
                ctx->Dispatch(single_groups.gx, single_groups.gy, 1u);
                ctx->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
                ctx->CSSetShaderResources(0u, 1u, &null_srv);
                cur_idx = dst;
            }
        }

        if (can_fuse)
        {
            const std::uint32_t src = cur_idx;
            const std::uint32_t dst = cur_idx ^ 1u;
            ID3D11ShaderResourceView *s = srv[src].Get();
            ID3D11UnorderedAccessView *u = uav[dst].Get();
            ctx->CSSetShader(cs_fused.Get(), nullptr, 0u);
            ctx->CSSetShaderResources(0u, 1u, &s);
            ctx->CSSetUnorderedAccessViews(0u, 1u, &u, nullptr);
            ctx->Dispatch((w + 15u) / 16u, (h + 15u) / 16u, 1u);
            ctx->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
            ctx->CSSetShaderResources(0u, 1u, &null_srv);
            cur_idx = dst;
        }

        D3D11_TEXTURE2D_DESC sd = td;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0u;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        if (FAILED(dev->CreateTexture2D(&sd, nullptr, staging.GetAddressOf())))
            return false;
        ctx->CopyResource(staging.Get(), tex[cur_idx].Get());

        D3D11_MAPPED_SUBRESOURCE mapped {};
        if (FAILED(ctx->Map(staging.Get(), 0u, D3D11_MAP_READ, 0u, &mapped)))
            return false;
        out_u32.resize(static_cast<std::size_t>(w) * h);
        for (std::uint32_t y = 0; y < h; ++y)
        {
            const auto *row = reinterpret_cast<const std::uint32_t *>(
                static_cast<const std::uint8_t *>(mapped.pData) + static_cast<std::size_t>(y) * mapped.RowPitch);
            std::memcpy(out_u32.data() + static_cast<std::size_t>(y) * w, row, w * sizeof(std::uint32_t));
        }
        ctx->Unmap(staging.Get(), 0u);
        return true;
    }
};

struct CompareResult
{
    std::size_t total_pixels = 0u;
    std::size_t non_empty_ref = 0u;
    std::size_t mismatch_count = 0u;
    std::uint32_t first_mx = 0u;
    std::uint32_t first_my = 0u;
    std::uint32_t first_ref = 0u;
    std::uint32_t first_got = 0u;
};

CompareResult compare_case(
    const GpuRunner &gpu,
    const char *name,
    std::uint32_t w,
    std::uint32_t h,
    const std::vector<std::uint32_t> &seed_in,
    const std::vector<std::uint32_t> &steps,
    std::vector<std::uint32_t> *out_fused = nullptr)
{
    std::vector<std::uint32_t> ref_out;
    std::vector<std::uint32_t> fused_out;
    // 参考链走原单步 + dynamic CB；融合链走预建 IMMUTABLE CB + jfa_8421，同时覆盖 CB 与 LDS 融合
    CHECK(gpu.run_chain(w, h, seed_in, steps, false, false, ref_out));
    CHECK(gpu.run_chain(w, h, seed_in, steps, true, true, fused_out));

    CompareResult res {};
    res.total_pixels = static_cast<std::size_t>(w) * h;
    for (std::uint32_t y = 0; y < h; ++y)
    {
        for (std::uint32_t x = 0; x < w; ++x)
        {
            const std::size_t idx = static_cast<std::size_t>(y) * w + x;
            const std::uint32_t r = ref_out[idx];
            const std::uint32_t g = fused_out[idx];
            if (r != kEmptySeed)
                ++res.non_empty_ref;
            if (r != g)
            {
                if (res.mismatch_count == 0u)
                {
                    res.first_mx = x;
                    res.first_my = y;
                    res.first_ref = r;
                    res.first_got = g;
                }
                ++res.mismatch_count;
            }
        }
    }

    std::printf("[%-30s] %ux%u steps=%zu total=%zu non_empty=%zu mismatch=%zu",
                name, w, h, steps.size(), res.total_pixels, res.non_empty_ref, res.mismatch_count);
    if (res.mismatch_count > 0u)
    {
        std::printf(" first=(%u,%u) ref=0x%08X got=0x%08X",
                    res.first_mx, res.first_my, res.first_ref, res.first_got);
    }
    std::printf("\n");
    CHECK(res.mismatch_count == 0u);
    if (out_fused)
        *out_fused = std::move(fused_out);
    return res;
}

std::vector<std::uint32_t> make_mixed_seeds(std::uint32_t w, std::uint32_t h, std::uint32_t salt)
{
    std::vector<std::uint32_t> buf(static_cast<std::size_t>(w) * h, kEmptySeed);
    auto set_seed = [&](std::uint32_t x, std::uint32_t y)
    {
        if (x < w && y < h)
            buf[static_cast<std::size_t>(y) * w + x] = pack_seed(x, y);
    };

    // 确定性伪随机稀疏/中密种子（兼顾短距与 >63 格空洞裁剪）
    std::uint32_t rng = 0x9E3779B9u ^ salt;
    auto next_u32 = [&]() -> std::uint32_t
    {
        rng ^= rng << 13u;
        rng ^= rng >> 17u;
        rng ^= rng << 5u;
        return rng;
    };
    for (std::uint32_t y = 0; y < h; ++y)
    {
        for (std::uint32_t x = 0; x < w; ++x)
        {
            // 左上象限留一块 >70x70 稀疏区以测 63 格裁剪与远距传播
            if (x >= 20u && x < 160u && y >= 20u && y < 160u)
                continue;
            if ((next_u32() % 293u) == 0u)
                set_seed(x, y);
        }
    }
    // 刻意在稀疏区边界与非对齐边缘放置锚点
    set_seed(0u, 0u);
    set_seed(w - 1u, 0u);
    set_seed(0u, h - 1u);
    set_seed(w - 1u, h - 1u);
    set_seed(20u, 20u);
    set_seed(159u, 159u);
    return buf;
}

std::vector<std::uint32_t> make_tile_boundary_seeds(std::uint32_t w, std::uint32_t h)
{
    std::vector<std::uint32_t> buf(static_cast<std::size_t>(w) * h, kEmptySeed);
    auto set_seed = [&](std::uint32_t x, std::uint32_t y)
    {
        if (x < w && y < h)
            buf[static_cast<std::size_t>(y) * w + x] = pack_seed(x, y);
    };

    // 紧贴 16x16 线程组边界（15/16, 31/32, 47/48, 63/64...）及 halo 边缘（+15/-15）
    const std::uint32_t xs[] = { 0u, 1u, 14u, 15u, 16u, 17u, 31u, 32u, 47u, 48u, 63u, 64u, 127u, 128u, 255u, 256u, 464u, 465u, 479u, 480u };
    const std::uint32_t ys[] = { 0u, 1u, 15u, 16u, 31u, 32u, 47u, 48u, 127u, 128u, 255u, 256u, 269u, 270u };
    for (std::uint32_t iy = 0; iy < sizeof(ys) / sizeof(ys[0]); ++iy)
    {
        for (std::uint32_t ix = 0; ix < sizeof(xs) / sizeof(xs[0]); ++ix)
        {
            if (((ix + iy) % 3u) == 0u)
                set_seed(xs[ix], ys[iy]);
        }
    }
    return buf;
}

std::vector<std::uint32_t> make_equidistant_seeds(std::uint32_t w, std::uint32_t h)
{
    std::vector<std::uint32_t> buf(static_cast<std::size_t>(w) * h, kEmptySeed);
    auto set_seed = [&](int x, int y)
    {
        if (x >= 0 && y >= 0 && x < static_cast<int>(w) && y < static_cast<int>(h))
            buf[static_cast<std::size_t>(y) * w + static_cast<std::size_t>(x)] =
                pack_seed(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y));
    };

    // 多组等距对称点群（覆盖轴向、对角、3-4-5 勾股等距，且中心点刻意跨 16x16 线程组边界）
    const int centers[][2] = {
        { 16, 16 },   // 精确落在 tile 边界
        { 31, 32 },   // 跨 tile 边界相邻点
        { 120, 96 },  // tile 内
        { 240, 135 }, // 画面中部
        { 464, 256 }, // 靠近非 16 倍数右底边界
    };
    const int offsets[][2] = {
        { -3, 0 }, { 3, 0 }, { 0, -3 }, { 0, 3 },         // d2 = 9
        { -4, -4 }, { 4, -4 }, { -4, 4 }, { 4, 4 },       // d2 = 32
        { -5, 0 }, { 5, 0 }, { -3, -4 }, { 3, -4 },       // d2 = 25 (轴向 vs 3-4-5 对角等距)
        { -8, -8 }, { 8, -8 }, { -8, 8 }, { 8, 8 },       // d2 = 128 (跨 step=8 边界)
        { -15, 0 }, { 15, 0 }, { 0, -15 }, { 0, 15 },     // d2 = 225 (精确 halo=15)
    };
    for (const auto &c : centers)
    {
        for (const auto &o : offsets)
            set_seed(c[0] + o[0], c[1] + o[1]);
    }
    return buf;
}

} // namespace

int main()
{
    GpuRunner gpu;
    if (!gpu.init())
        return 1;
    std::printf("NgxDlssGClothJfaTest device=%s\n", gpu.is_warp ? "WARP" : "HARDWARE");

    const std::vector<std::uint32_t> steps5 = { 16u, 8u, 4u, 2u, 1u };
    const std::vector<std::uint32_t> steps6 = { 32u, 16u, 8u, 4u, 2u, 1u };

    // 确认 5 步 / 6 步序列与生产 compute_cloth_depth_repair_params 一致
    {
        const auto p1080 = compute_cloth_depth_repair_params(1280u, 800u);
        CHECK(p1080.jfa_step_count == 5u && p1080.jfa_steps[0] == 16u && p1080.jfa_steps[4] == 1u);
        const auto p4k = compute_cloth_depth_repair_params(3840u, 2160u);
        CHECK(p4k.jfa_step_count == 6u && p4k.jfa_steps[0] == 32u && p4k.jfa_steps[5] == 1u);
    }

    // 1. 非 16 倍数宽高 481x271：5 步与 6 步混合种子
    {
        const auto mixed = make_mixed_seeds(481u, 271u, 0x12345678u);
        const auto r5 = compare_case(gpu, "481x271_mixed_5step", 481u, 271u, mixed, steps5);
        CHECK(r5.non_empty_ref > 50000u);
        const auto r6 = compare_case(gpu, "481x271_mixed_6step", 481u, 271u, mixed, steps6);
        CHECK(r6.non_empty_ref >= r5.non_empty_ref);
    }

    // 2. 跨 16x16 线程组边界专项（481x271，5 步 & 6 步）
    {
        const auto boundary = make_tile_boundary_seeds(481u, 271u);
        const auto b5 = compare_case(gpu, "481x271_boundary_5step", 481u, 271u, boundary, steps5);
        CHECK(b5.non_empty_ref > 10000u);
        const auto b6 = compare_case(gpu, "481x271_boundary_6step", 481u, 271u, boundary, steps6);
        CHECK(b6.non_empty_ref >= b5.non_empty_ref);
    }

    // 3. 等距种子 tie-breaking 专项（481x271 与 65x65，5 步 & 6 步）
    {
        const auto eq481 = make_equidistant_seeds(481u, 271u);
        std::vector<std::uint32_t> fused5;
        const auto e5 = compare_case(gpu, "481x271_equidistant_5step", 481u, 271u, eq481, steps5, &fused5);
        CHECK(e5.non_empty_ref > 10000u);
        // 核验 (16,16) 处最近 4 个等距点 (-3,0)/(3,0)/(0,-3)/(0,3) 均满足 d2=9，
        // 输出必须有效且距离平方 == 9，且两链完全逐比特相同（上方已断言 mismatch==0）
        const std::uint32_t c_val = fused5[16u * 481u + 16u];
        CHECK(c_val != kEmptySeed);
        const int csx = static_cast<int>(c_val & 0xFFFFu);
        const int csy = static_cast<int>(c_val >> 16u);
        CHECK((csx - 16) * (csx - 16) + (csy - 16) * (csy - 16) == 9);

        compare_case(gpu, "481x271_equidistant_6step", 481u, 271u, eq481, steps6);

        // 精简对称十字（65x65 仅放 4 个严格等距种子，中心 (32,32) 恰好在 tile 边界）
        std::vector<std::uint32_t> cross65(65u * 65u, kEmptySeed);
        cross65[32u * 65u + 24u] = pack_seed(24u, 32u); // (-8, 0)
        cross65[32u * 65u + 40u] = pack_seed(40u, 32u); // (+8, 0)
        cross65[24u * 65u + 32u] = pack_seed(32u, 24u); // (0, -8)
        cross65[40u * 65u + 32u] = pack_seed(32u, 40u); // (0, +8)
        std::vector<std::uint32_t> cross_out;
        compare_case(gpu, "65x65_tie_cross_5step", 65u, 65u, cross65, steps5, &cross_out);
        // dy=-1..1, dx=-1..1 严格 '<' 下，(0,-8) 先于 (-8,0)/(+8,0)/(0,+8) 胜出
        CHECK(cross_out[32u * 65u + 32u] == pack_seed(32u, 24u));
        compare_case(gpu, "65x65_tie_cross_6step", 65u, 65u, cross65, steps6, &cross_out);
        CHECK(cross_out[32u * 65u + 32u] == pack_seed(32u, 24u));
    }

    // 4. 空种子专项（481x271，5 步 & 6 步）
    {
        const std::vector<std::uint32_t> empty(481u * 271u, kEmptySeed);
        const auto z5 = compare_case(gpu, "481x271_empty_5step", 481u, 271u, empty, steps5);
        CHECK(z5.non_empty_ref == 0u);
        const auto z6 = compare_case(gpu, "481x271_empty_6step", 481u, 271u, empty, steps6);
        CHECK(z6.non_empty_ref == 0u);
    }

    // 5. 极小/奇数尺寸与真实 1/4 分辨率回归（1x1、17x19、320x200 5步、960x540 6步）
    {
        std::vector<std::uint32_t> one_seed = { pack_seed(0u, 0u) };
        compare_case(gpu, "1x1_seed_5step", 1u, 1u, one_seed, steps5);
        compare_case(gpu, "1x1_seed_6step", 1u, 1u, one_seed, steps6);

        const auto odd = make_mixed_seeds(17u, 19u, 0xCAFEBABEu);
        compare_case(gpu, "17x19_odd_5step", 17u, 19u, odd, steps5);
        compare_case(gpu, "17x19_odd_6step", 17u, 19u, odd, steps6);

        const auto q800 = make_mixed_seeds(320u, 200u, 0x00800320u);
        compare_case(gpu, "320x200_quarter_5step", 320u, 200u, q800, steps5);

        const auto q4k = make_mixed_seeds(960u, 540u, 0x00409600u);
        compare_case(gpu, "960x540_quarter_6step", 960u, 540u, q4k, steps6);
    }

    std::printf("NgxDlssGClothJfaTest: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
