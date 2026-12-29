#include "NgxShaders.h"

#include <cstddef>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "FbShaderSource.h"
#include "NgxDlssG.h"

using Microsoft::WRL::ComPtr;

namespace
{

// ---- 自写 CS（全局，形状与尺寸无关；只编一次）----
ComPtr<ID3D11ComputeShader> g_depth_cs;
ComPtr<ID3D11ComputeShader> g_motion_cs;
// 合并变体（2026-11-27）：深度提取 + motion 默认解码一次派发。
// 为空（编译/建对象失败）时每帧自动退回上面两条独立 CS —— 它是可选优化，不是必需资源。
ComPtr<ID3D11ComputeShader> g_merged_cs;
// 2026-12-06：无 reactive 写回的可选变体（FbUseReactiveMask=0 时选用）。
// 为空（编译/建对象失败）时退回上面写 reactive 的版本 —— 同样是可选优化，不是必需资源。
ComPtr<ID3D11ComputeShader> g_merged_cs_no_reactive;
ComPtr<ID3D11ComputeShader> g_motion_cs_no_reactive;
// 2026-12-19：ST.2084 PQ ↔ scRGB 线性 FP16（80 nit = 1.0）编解码 CS（可选，失败不锁存后端）。
ComPtr<ID3D11ComputeShader> g_pq_decode_cs;
ComPtr<ID3D11ComputeShader> g_pq_encode_cs;
// 2026-12-19：超采样 AA（>=1.0）Lanczos2 下采样 CS（SDR 通用与 HDR 线性+ST.2084 独立锁存）。
ComPtr<ID3D11ComputeShader> g_downsample_cs;
ComPtr<ID3D11ComputeShader> g_downsample_pq_encode_cs;
// 2026-12-20（优化 B）：合并输入 PQ 解码变体（t3=in_pq / u3=out_lin，同尺寸时与 depth+motion(+reactive) 一次派发）。
// 可选优化：为空时退回 dispatch_merged_cs / 独立派发 + 独立 decode_pq_color_d11。
ComPtr<ID3D11ComputeShader> g_merged_pq_cs;
ComPtr<ID3D11ComputeShader> g_merged_pq_cs_no_reactive;
// 2026-12-21（P3）：WITH_DLSSG_FLIP 融合变体（仅 DLSSG 构型编译）。
ComPtr<ID3D11ComputeShader> g_merged_cs_flip;
ComPtr<ID3D11ComputeShader> g_merged_cs_no_reactive_flip;
ComPtr<ID3D11ComputeShader> g_merged_pq_cs_flip;
ComPtr<ID3D11ComputeShader> g_merged_pq_cs_no_reactive_flip;
// 2026-12-21（P2-2B）：WITH_DLSSG_HUDLESS_FLIP 双 UAV 变体。
ComPtr<ID3D11ComputeShader> g_pq_encode_cs_flip;
ComPtr<ID3D11ComputeShader> g_downsample_cs_flip;
ComPtr<ID3D11ComputeShader> g_downsample_pq_encode_cs_flip;
// ★ 实际生效的选型（编译成功 ∧ 配置关）；init 期定，每帧只读。
bool g_merged_2uav = false;
bool g_merged_pq_2uav = false;
// 2026-12-06：命名按**实际绑定的 UAV 张数**取 —— true ⇒ 只绑 motion 一张（无 reactive 变体），
//   false ⇒ 绑 motion + reactive 两张。此前名字按「两张」取，与真实语义相反，已改正。
bool g_motion_1uav = false;
bool g_shaders_ready = false;
bool g_shader_compile_failed = false;   // 编译输入不变；进程生命周期锁存，不因设备重建清除
bool g_shader_object_failed = false;    // CreateComputeShader 设备对象失败；on_device_lost 后允许新设备重试
// 2026-12-19：PQ 编解码 CS 按需懒编译状态（与必选 CS 解耦，失败绝不锁存后端）。
bool g_pq_compile_failed = false;       // 编译输入不变；进程生命周期锁存，不因设备重建清除
bool g_pq_attempted = false;            // 设备级已尝试标志；on_device_lost / detach 清 false
// 2026-12-19：SDR 与 HDR 下采样 CS 各自独立锁存，互不连坐且不置 g_shader_*_failed。
bool g_downsample_compile_failed = false;
bool g_downsample_attempted = false;
bool g_downsample_pq_compile_failed = false;
bool g_downsample_pq_attempted = false;
// 2026-12-29（§41）：可选变体设备级“已尝试”标志；失败仅锁存自身，绝不置 g_shader_*_failed / g_pq_compile_failed。
bool g_no_reactive_attempted = false;
bool g_merged_pq_2uav_attempted = false;
bool g_merged_pq_3uav_attempted = false;
// 2026-12-25（DLSS SR 静态世界 FP32 运动矢量去量化）：独立 CS/CB 与熔断标志，绝不污染主链状态。
ComPtr<ID3D11ComputeShader> g_dequant_mv_cs;
ComPtr<ID3D11Buffer> g_dequant_mv_cb;
ID3D11Device *g_dequant_mv_device = nullptr;
bool g_dequant_mv_compile_failed = false;
bool g_dequant_mv_attempted = false;
// 2026-12-25（DLSS SR 共享深度 1/4 JFA 前景布料深度补全）：独立状态与熔断标志，绝不污染主链。
ComPtr<ID3D11ComputeShader> g_cloth_seed_cs;
ComPtr<ID3D11ComputeShader> g_cloth_jfa_cs;
ComPtr<ID3D11ComputeShader> g_cloth_apply_cs;
ComPtr<ID3D11ComputeShader> g_cloth_apply_flip_cs;
ComPtr<ID3D11Buffer> g_cloth_cb;
ComPtr<ID3D11Texture2D> g_cloth_jfa_tex[2];
ComPtr<ID3D11ShaderResourceView> g_cloth_jfa_srv[2];
ComPtr<ID3D11UnorderedAccessView> g_cloth_jfa_uav[2];
ComPtr<ID3D11Texture2D> g_cloth_seed_depth_tex;
ComPtr<ID3D11ShaderResourceView> g_cloth_seed_depth_srv;
ComPtr<ID3D11UnorderedAccessView> g_cloth_seed_depth_uav;
ID3D11Device *g_cloth_device = nullptr;
std::uint32_t g_cloth_qw = 0u;
std::uint32_t g_cloth_qh = 0u;
bool g_cloth_compile_failed = false;
#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
bool g_cloth_apply_flip_compile_failed = false;
#endif
bool g_cloth_attempted = false;
bool g_cloth_tex_failed = false;

void reset_cloth_textures() noexcept
{
    for (int i = 0; i < 2; ++i)
    {
        g_cloth_jfa_tex[i].Reset();
        g_cloth_jfa_srv[i].Reset();
        g_cloth_jfa_uav[i].Reset();
    }
    g_cloth_seed_depth_tex.Reset();
    g_cloth_seed_depth_srv.Reset();
    g_cloth_seed_depth_uav.Reset();
    g_cloth_qw = 0u;
    g_cloth_qh = 0u;
    g_cloth_tex_failed = false;
}

void reset_cloth_device_resources() noexcept
{
    g_cloth_seed_cs.Reset();
    g_cloth_jfa_cs.Reset();
    g_cloth_apply_cs.Reset();
    g_cloth_apply_flip_cs.Reset();
    g_cloth_cb.Reset();
    reset_cloth_textures();
    g_cloth_device = nullptr;
    g_cloth_attempted = false;
}

bool ensure_cloth_textures(ID3D11Device *dev, std::uint32_t qw, std::uint32_t qh,
                           ngxshaders::LogErrorFn log_err)
{
    if (dev == nullptr || qw == 0u || qh == 0u)
        return false;
    if (g_cloth_qw == qw && g_cloth_qh == qh &&
        g_cloth_jfa_srv[0] && g_cloth_jfa_uav[0] &&
        g_cloth_jfa_srv[1] && g_cloth_jfa_uav[1] &&
        g_cloth_seed_depth_srv && g_cloth_seed_depth_uav)
        return true;
    if (g_cloth_tex_failed && g_cloth_qw == qw && g_cloth_qh == qh)
        return false;

    reset_cloth_textures();
    g_cloth_qw = qw;
    g_cloth_qh = qh;

    D3D11_TEXTURE2D_DESC td {};
    td.Width = qw;
    td.Height = qh;
    td.MipLevels = 1u;
    td.ArraySize = 1u;
    td.Format = DXGI_FORMAT_R32_UINT;
    td.SampleDesc.Count = 1u;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

    D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
    sd.Format = DXGI_FORMAT_R32_UINT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1u;

    D3D11_UNORDERED_ACCESS_VIEW_DESC ud {};
    ud.Format = DXGI_FORMAT_R32_UINT;
    ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;

    for (int i = 0; i < 2; ++i)
    {
        HRESULT hr = dev->CreateTexture2D(&td, nullptr, g_cloth_jfa_tex[i].ReleaseAndGetAddressOf());
        if (FAILED(hr) || !g_cloth_jfa_tex[i])
        {
            if (log_err != nullptr)
                log_err(L"ngx_core cloth_jfa_tex fail idx=%d q=%ux%u hr=0x%08X",
                        i, qw, qh, static_cast<unsigned>(hr));
            reset_cloth_textures();
            g_cloth_qw = qw;
            g_cloth_qh = qh;
            g_cloth_tex_failed = true;
            return false;
        }
        hr = dev->CreateShaderResourceView(g_cloth_jfa_tex[i].Get(), &sd,
                                           g_cloth_jfa_srv[i].ReleaseAndGetAddressOf());
        if (FAILED(hr) || !g_cloth_jfa_srv[i])
        {
            if (log_err != nullptr)
                log_err(L"ngx_core cloth_jfa_srv fail idx=%d q=%ux%u hr=0x%08X",
                        i, qw, qh, static_cast<unsigned>(hr));
            reset_cloth_textures();
            g_cloth_qw = qw;
            g_cloth_qh = qh;
            g_cloth_tex_failed = true;
            return false;
        }
        hr = dev->CreateUnorderedAccessView(g_cloth_jfa_tex[i].Get(), &ud,
                                            g_cloth_jfa_uav[i].ReleaseAndGetAddressOf());
        if (FAILED(hr) || !g_cloth_jfa_uav[i])
        {
            if (log_err != nullptr)
                log_err(L"ngx_core cloth_jfa_uav fail idx=%d q=%ux%u hr=0x%08X",
                        i, qw, qh, static_cast<unsigned>(hr));
            reset_cloth_textures();
            g_cloth_qw = qw;
            g_cloth_qh = qh;
            g_cloth_tex_failed = true;
            return false;
        }
    }

    td.Format = DXGI_FORMAT_R32_FLOAT;
    sd.Format = DXGI_FORMAT_R32_FLOAT;
    ud.Format = DXGI_FORMAT_R32_FLOAT;
    HRESULT hr = dev->CreateTexture2D(&td, nullptr, g_cloth_seed_depth_tex.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !g_cloth_seed_depth_tex)
    {
        if (log_err != nullptr)
            log_err(L"ngx_core cloth_seed_depth_tex fail q=%ux%u hr=0x%08X",
                    qw, qh, static_cast<unsigned>(hr));
        reset_cloth_textures();
        g_cloth_qw = qw;
        g_cloth_qh = qh;
        g_cloth_tex_failed = true;
        return false;
    }
    hr = dev->CreateShaderResourceView(g_cloth_seed_depth_tex.Get(), &sd,
                                       g_cloth_seed_depth_srv.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !g_cloth_seed_depth_srv)
    {
        if (log_err != nullptr)
            log_err(L"ngx_core cloth_seed_depth_srv fail q=%ux%u hr=0x%08X",
                    qw, qh, static_cast<unsigned>(hr));
        reset_cloth_textures();
        g_cloth_qw = qw;
        g_cloth_qh = qh;
        g_cloth_tex_failed = true;
        return false;
    }
    hr = dev->CreateUnorderedAccessView(g_cloth_seed_depth_tex.Get(), &ud,
                                        g_cloth_seed_depth_uav.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !g_cloth_seed_depth_uav)
    {
        if (log_err != nullptr)
            log_err(L"ngx_core cloth_seed_depth_uav fail q=%ux%u hr=0x%08X",
                    qw, qh, static_cast<unsigned>(hr));
        reset_cloth_textures();
        g_cloth_qw = qw;
        g_cloth_qh = qh;
        g_cloth_tex_failed = true;
        return false;
    }
    return true;
}

enum class CsBuildResult
{
    Ok,
    CompileFailed,
    CreateFailed,
};

// 2026-12-06：11 条 ComputeShader 编译 + CreateComputeShader 收拢到单一辅助函数：
//   - 用 ComPtr<ID3DBlob> 托管 code / err，消除手动 Release 遗漏风险；
//   - 统一保留各阶段的日志格式与不对称后缀口径；
//   - 入口先 out_cs.Reset()，任何失败路径都保证输出参数为空。
CsBuildResult compile_cs(ID3D11Device *dev, ngxshaders::LogErrorFn log_err,
                         const char *hlsl, std::size_t hlsl_len,
                         const char *source_name, const D3D_SHADER_MACRO *macros,
                         const wchar_t *stage_name,
                         const wchar_t *compile_fail_suffix,
                         const wchar_t *create_fail_suffix,
                         ComPtr<ID3D11ComputeShader> &out_cs)
{
    out_cs.Reset();
    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> err;
    // 2026-12-20（照上游 a619fe2）：启用 D3DCOMPILE_OPTIMIZATION_LEVEL3 降低 CS 指令开销。
    const HRESULT hr = D3DCompile(hlsl, hlsl_len, source_name, macros, nullptr,
                                  "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                                  code.ReleaseAndGetAddressOf(),
                                  err.ReleaseAndGetAddressOf());
    // ★ 判 hr 且判 code 非空：失败时 code == nullptr，
    //   紧接着的 code->GetBufferPointer() 是【空指针解引用 ⇒ 崩溃】。
    if (FAILED(hr) || !code)
    {
        if (log_err != nullptr)
        {
            log_err(L"ngx_core compile fail stage=%s hr=0x%08X%s",
                    stage_name, static_cast<unsigned>(hr),
                    compile_fail_suffix ? compile_fail_suffix : L"");
        }
        if (err && err->GetBufferPointer() && err->GetBufferSize() > 0)
            OutputDebugStringA(static_cast<const char *>(err->GetBufferPointer()));
        return CsBuildResult::CompileFailed;
    }

    const HRESULT hr2 = dev != nullptr
        ? dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(),
                                   nullptr, out_cs.ReleaseAndGetAddressOf())
        : E_POINTER;
    if (FAILED(hr2) || !out_cs)
    {
        out_cs.Reset();
        if (log_err != nullptr)
        {
            log_err(L"ngx_core create_cs fail stage=%s hr=0x%08X%s",
                    stage_name, static_cast<unsigned>(hr2),
                    create_fail_suffix ? create_fail_suffix : L"");
        }
        return CsBuildResult::CreateFailed;
    }
    return CsBuildResult::Ok;
}

// 2026-12-19：统一 4 个单 SRV / 单 UAV CS 派发（PQ 解码/编码、SDR 下采样、HDR 下采样+PQ 编码）。
// 2026-12-20（照上游 a619fe2）：派发后改为单次清槽（UAV → SRV → CS），不再保存/恢复
//   prev_cs / prev_srv[0] / prev_uav[0]：① 还原需成对 CSGet* / Release，且 CSGetUnorderedAccessViews
//   是回读型调用；② Release 构建无影子状态；③ 游戏在自己的 CS 派发前会重新绑定全部槽位。
//   调用点：dispatch_pq_decode_cs 前必经 dispatch_depth_motion_and_opt_pq 已清槽（旧 prev_* 恒空）；
//   finalize_output_d11 位于 EvaluateFeature 之后，与 dispatch_depth_cs / dispatch_motion_cs /
//   dispatch_merged_cs 的清槽契约一致。
bool dispatch_1srv_1uav_cs(ID3D11DeviceContext *ctx,
                           ID3D11ComputeShader *cs,
                           ID3D11ShaderResourceView *srv,
                           ID3D11UnorderedAccessView *uav,
                           std::uint32_t w, std::uint32_t h)
{
    if (ctx == nullptr || cs == nullptr || srv == nullptr || uav == nullptr || w == 0 || h == 0)
        return false;

    ctx->CSSetShader(cs, nullptr, 0);
    ID3D11ShaderResourceView *srvs[1] = { srv };
    ctx->CSSetShaderResources(0, 1, srvs);
    ID3D11UnorderedAccessView *uavs[1] = { uav };
    ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
    ctx->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);

    ID3D11UnorderedAccessView *null_uavs[1] = { nullptr };
    ctx->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
    ID3D11ShaderResourceView *null_srvs[1] = { nullptr };
    ctx->CSSetShaderResources(0, 1, null_srvs);
    ctx->CSSetShader(nullptr, nullptr, 0);
    return true;
}

// 2026-12-21（P2-2B）：双 UAV 变体统一派发（u0 = 原输出目标，u1 = 翻转后的 HUDLess）。
// 解绑顺序：UAV(u0,u1) → SRV → CB → CS（u0 维持既有 OM 冲突保护）。
bool dispatch_1srv_2uav_cs(ID3D11DeviceContext *ctx, ID3D11ComputeShader *cs,
                           ID3D11ShaderResourceView *srv,
                           ID3D11UnorderedAccessView *uav0,
                           ID3D11UnorderedAccessView *uav1,
                           std::uint32_t w, std::uint32_t h)
{
    if (ctx == nullptr || cs == nullptr || srv == nullptr || uav0 == nullptr ||
        uav1 == nullptr || w == 0 || h == 0)
        return false;
    ctx->CSSetShader(cs, nullptr, 0);
    ID3D11ShaderResourceView *srvs[1] = { srv };
    ctx->CSSetShaderResources(0, 1, srvs);
    ID3D11UnorderedAccessView *uavs[2] = { uav0, uav1 };
    ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
    ctx->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
    ID3D11UnorderedAccessView *null_uavs[2] = { nullptr, nullptr };
    ctx->CSSetUnorderedAccessViews(0, 2, null_uavs, nullptr);
    ID3D11ShaderResourceView *null_srvs[1] = { nullptr };
    ctx->CSSetShaderResources(0, 1, null_srvs);
    ID3D11Buffer *null_cbs[1] = { nullptr };
    ctx->CSSetConstantBuffers(0, 1, null_cbs);
    ctx->CSSetShader(nullptr, nullptr, 0);
    return true;
}

// 2026-12-29（§41）：按需懒编无 reactive 的可选变体；失败仅置设备级已尝试标志，绝不污染主链。
void ensure_no_reactive_variants(ID3D11Device *dev, ngxshaders::LogErrorFn log_err)
{
    if (g_no_reactive_attempted || dev == nullptr)
        return;
    g_no_reactive_attempted = true;

    const D3D_SHADER_MACRO merged_2uav_macros[] = { { "FFX_MERGED_NO_REACTIVE", "1" }, { nullptr, nullptr } };
    (void)compile_cs(
        dev, log_err,
        ffx::g_depth_motion_merged_hlsl, sizeof(ffx::g_depth_motion_merged_hlsl) - 1,
        "ngx_depth_motion_merged_2uav", merged_2uav_macros, L"merged_2uav",
        L" (保留写 reactive 版本)", L"", g_merged_cs_no_reactive);

    const D3D_SHADER_MACRO motion_1uav_macros[] = { { "FFX_MOTION_NO_REACTIVE", "1" }, { nullptr, nullptr } };
    (void)compile_cs(
        dev, log_err,
        ffx::g_motion_decode_d11_hlsl, sizeof(ffx::g_motion_decode_d11_hlsl) - 1,
        "ngx_motion_decode_1uav", motion_1uav_macros, L"motion_1uav",
        L" (保留写 reactive 版本)", L"", g_motion_cs_no_reactive);

#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    const D3D_SHADER_MACRO merged_2uav_flip_macros[] = {
        { "FFX_MERGED_NO_REACTIVE", "1" }, { "WITH_DLSSG_FLIP", "1" }, { nullptr, nullptr }
    };
    (void)compile_cs(dev, log_err, ffx::g_depth_motion_merged_hlsl,
                     sizeof(ffx::g_depth_motion_merged_hlsl) - 1,
                     "ngx_depth_motion_merged_2uav_flip", merged_2uav_flip_macros,
                     L"merged_2uav_flip", L" (保留原变体)", L"",
                     g_merged_cs_no_reactive_flip);
#endif
}

// 2026-12-29（§41）：按 use_reactive 懒编对应 2-UAV 或 3-UAV 合并 PQ 变体；失败绝不置 g_pq_compile_failed。
void ensure_merged_pq_variant(ID3D11Device *dev, bool use_reactive, ngxshaders::LogErrorFn log_err)
{
    if (dev == nullptr)
        return;
    if (!use_reactive)
    {
        if (!g_merged_pq_2uav_attempted)
        {
            g_merged_pq_2uav_attempted = true;
            const D3D_SHADER_MACRO merged_pq_2uav_macros[] = {
                { "FFX_MERGED_NO_REACTIVE", "1" }, { "FFX_MERGED_PQ_DECODE", "1" }, { nullptr, nullptr }
            };
            (void)compile_cs(
                dev, log_err,
                ffx::g_depth_motion_merged_hlsl, sizeof(ffx::g_depth_motion_merged_hlsl) - 1,
                "ngx_depth_motion_merged_2uav_pq", merged_pq_2uav_macros, L"merged_2uav_pq",
                L" (退回独立 pq_decode)", L"", g_merged_pq_cs_no_reactive);
#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
            const D3D_SHADER_MACRO merged_pq_2uav_flip_macros[] = {
                { "FFX_MERGED_NO_REACTIVE", "1" }, { "FFX_MERGED_PQ_DECODE", "1" },
                { "WITH_DLSSG_FLIP", "1" }, { nullptr, nullptr }
            };
            (void)compile_cs(dev, log_err, ffx::g_depth_motion_merged_hlsl,
                             sizeof(ffx::g_depth_motion_merged_hlsl) - 1,
                             "ngx_depth_motion_merged_2uav_pq_flip", merged_pq_2uav_flip_macros,
                             L"merged_2uav_pq_flip", L" (保留原变体)", L"",
                             g_merged_pq_cs_no_reactive_flip);
#endif
        }
    }
    else
    {
        if (!g_merged_pq_3uav_attempted)
        {
            g_merged_pq_3uav_attempted = true;
            const D3D_SHADER_MACRO merged_pq_3uav_macros[] = {
                { "FFX_MERGED_PQ_DECODE", "1" }, { nullptr, nullptr }
            };
            (void)compile_cs(
                dev, log_err,
                ffx::g_depth_motion_merged_hlsl, sizeof(ffx::g_depth_motion_merged_hlsl) - 1,
                "ngx_depth_motion_merged_3uav_pq", merged_pq_3uav_macros, L"merged_3uav_pq",
                L" (退回独立 pq_decode)", L"", g_merged_pq_cs);
#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
            const D3D_SHADER_MACRO merged_pq_3uav_flip_macros[] = {
                { "FFX_MERGED_PQ_DECODE", "1" }, { "WITH_DLSSG_FLIP", "1" }, { nullptr, nullptr }
            };
            (void)compile_cs(dev, log_err, ffx::g_depth_motion_merged_hlsl,
                             sizeof(ffx::g_depth_motion_merged_hlsl) - 1,
                             "ngx_depth_motion_merged_3uav_pq_flip", merged_pq_3uav_flip_macros,
                             L"merged_3uav_pq_flip", L" (保留原变体)", L"", g_merged_pq_cs_flip);
#endif
        }
    }
    g_merged_pq_2uav = (!use_reactive) && (g_merged_pq_cs_no_reactive.Get() != nullptr);
}

} // namespace

namespace ngxshaders
{

bool ensure_shaders(ID3D11Device *dev, bool use_reactive, LogErrorFn log_err)
{
    if (g_shaders_ready)
    {
        // 2026-12-29（§41）：支持运行期热切 —— 仅在首次热关时懒编无 reactive 变体，选型变化时才打日志。
        if (!use_reactive)
            ensure_no_reactive_variants(dev, log_err);
        const bool next_merged_2uav = (!use_reactive) && (g_merged_cs_no_reactive.Get() != nullptr);
        const bool next_motion_1uav = (!use_reactive) && (g_motion_cs_no_reactive.Get() != nullptr);
        if (next_merged_2uav != g_merged_2uav || next_motion_1uav != g_motion_1uav)
        {
            g_merged_2uav = next_merged_2uav;
            g_motion_1uav = next_motion_1uav;
            if (log_err != nullptr)
            {
                log_err(L"ngx_core reactive_variant merged_2uav=%d motion_2uav=%d use_reactive=%d",
                        g_merged_2uav ? 1 : 0, g_motion_1uav ? 1 : 0, use_reactive ? 1 : 0);
            }
        }
        return true;
    }
    if (g_shader_compile_failed || g_shader_object_failed)
        return false;

    // 1) 深度提取（必选）：ffx::g_depth_extract_hlsl（从 FbShaderSource.h 来）
    const CsBuildResult depth_rc = compile_cs(
        dev, log_err,
        ffx::g_depth_extract_hlsl, sizeof(ffx::g_depth_extract_hlsl) - 1,
        "ngx_depth_extract", nullptr, L"depth", L"", L"", g_depth_cs);
    if (depth_rc != CsBuildResult::Ok)
    {
        if (depth_rc == CsBuildResult::CompileFailed)
            g_shader_compile_failed = true;
        else
            g_shader_object_failed = true;
        return false;
    }

    // 2) motion 解码（必选）：**只编默认变体**（FFX_MOTION_RAW / FFX_MOTION_DEADZONE 都不定义）
    const D3D_SHADER_MACRO motion_macros[] = { { nullptr, nullptr } };   // 空宏表
    const CsBuildResult motion_rc = compile_cs(
        dev, log_err,
        ffx::g_motion_decode_d11_hlsl, sizeof(ffx::g_motion_decode_d11_hlsl) - 1,
        "ngx_motion_decode", motion_macros, L"motion", L"", L"", g_motion_cs);
    if (motion_rc != CsBuildResult::Ok)
    {
        // 2026-12-06：第 2 阶段失败会触发 g_release_all，此后不再进入 shutdown_all()；
        //   必须原子回滚第 1 阶段已创建的 g_depth_cs，避免在全局放手期间泄漏设备级 shader 对象。
        g_depth_cs.Reset();
        if (motion_rc == CsBuildResult::CompileFailed)
            g_shader_compile_failed = true;
        else
            g_shader_object_failed = true;
        return false;
    }

    // 3) 合并变体（2026-11-27，可选）：深度提取 + motion 默认解码，一次派发写完三张 UAV。
    // ★ 失败**不锁存、不返回 false**：上面两条独立 CS 都还在，缺它只是每帧退回两次派发。
    //   若把它算进 g_shader_compile_failed / g_shader_object_failed，等于用一个可选优化
    //   把整个 NGX 后端判死 —— 动作强度超过证据强度。
    (void)compile_cs(
        dev, log_err,
        ffx::g_depth_motion_merged_hlsl, sizeof(ffx::g_depth_motion_merged_hlsl) - 1,
        "ngx_depth_motion_merged", nullptr, L"merged",
        L" (退回两次派发)", L" (退回两次派发)", g_merged_cs);

    // 4/5) 可选变体（2026-12-06；2026-12-29 §41 改为可热切懒编）：无 reactive 写回。
    // ★ 失败不锁存、不返回 false：与上面合并 CS 同属可选优化。
#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    // 2026-12-21（P3）：WITH_DLSSG_FLIP 融合变体（depth/motion + 翻转，u4/u5）。可选，失败不锁存。
    {
        const D3D_SHADER_MACRO merged_flip_macros[] = { { "WITH_DLSSG_FLIP", "1" }, { nullptr, nullptr } };
        (void)compile_cs(dev, log_err, ffx::g_depth_motion_merged_hlsl,
                         sizeof(ffx::g_depth_motion_merged_hlsl) - 1,
                         "ngx_depth_motion_merged_flip", merged_flip_macros, L"merged_flip",
                         L" (保留原变体)", L"", g_merged_cs_flip);
    }
#endif
    if (!use_reactive)
        ensure_no_reactive_variants(dev, log_err);

    // ★ 选型：打的是**实际生效**值（编译失败则 false ⇒ 走写 reactive 的版本）。
    g_merged_2uav = (!use_reactive) && (g_merged_cs_no_reactive.Get() != nullptr);
    g_motion_1uav = (!use_reactive) && (g_motion_cs_no_reactive.Get() != nullptr);
    // ★ 必须 log_ngx_error：NgxLogLevel 默认 1=error，info 级在默认配置不可见，
    //   而本行是实机唯一的选型取证入口（与兄弟 ngx_core 快照行同级）。
    // ★ 日志字段名 motion_2uav= 是既有对外口径，保留不改（改它会破坏历史日志比对与验收判据）；
    //   它现在承载的是 g_motion_1uav 的值，含义见该变量声明处的注释。
    if (log_err != nullptr)
    {
        log_err(L"ngx_core reactive_variant merged_2uav=%d motion_2uav=%d use_reactive=%d",
                g_merged_2uav ? 1 : 0, g_motion_1uav ? 1 : 0, use_reactive ? 1 : 0);
    }

    g_shaders_ready = true;
    return true;
}

bool ensure_pq_shaders(ID3D11Device *dev, bool use_reactive, LogErrorFn log_err)
{
    if (pq_available())
    {
        // 2026-12-29（§41）：支持运行期热切时按需懒编另一侧（2-UAV / 3-UAV）合并 PQ 变体。
        ensure_merged_pq_variant(dev, use_reactive, log_err);
        return true;
    }
    if (g_pq_compile_failed || g_pq_attempted)
        return false;
    if (dev == nullptr)
        return false;
    g_pq_attempted = true;

    // 6/7) 可选 PQ 编解码 CS（2026-12-19）：从 ensure_shaders 拆出并由 want_pq_linear_chain
    //   在 HDR10 + R10G10B10A2 门控命中时懒编译，确保建池前即可决定是否启用 PQ 线性链，
    //   避免首帧先建 0xA 非 PQ feature 再重建 0x4B；任一失败即成对重置，不置 g_shader_*_failed。
    const CsBuildResult pq_dec_rc = compile_cs(
        dev, log_err,
        ffx::g_pq_decode_d11_hlsl, sizeof(ffx::g_pq_decode_d11_hlsl) - 1,
        "ngx_pq_decode", nullptr, L"pq_decode",
        L" (回落直拷路径)", L" (回落直拷路径)", g_pq_decode_cs);
    if (pq_dec_rc != CsBuildResult::Ok)
    {
        g_pq_decode_cs.Reset();
        g_pq_encode_cs.Reset();
        if (pq_dec_rc == CsBuildResult::CompileFailed)
            g_pq_compile_failed = true;
        return false;
    }

    const CsBuildResult pq_enc_rc = compile_cs(
        dev, log_err,
        ffx::g_pq_encode_d11_hlsl, sizeof(ffx::g_pq_encode_d11_hlsl) - 1,
        "ngx_pq_encode", nullptr, L"pq_encode",
        L" (回落直拷路径)", L" (回落直拷路径)", g_pq_encode_cs);
    if (pq_enc_rc != CsBuildResult::Ok)
    {
        g_pq_decode_cs.Reset();
        g_pq_encode_cs.Reset();
        if (pq_enc_rc == CsBuildResult::CompileFailed)
            g_pq_compile_failed = true;
        return false;
    }

    // 2026-12-20（优化 B）：可选合并 PQ 解码变体（2026-12-29 §41 改为可热切懒编，失败不置 g_pq_compile_failed）。
#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    // 2026-12-21（P2-2B）：PQ 编码 CS 的 HUDLess 双 UAV 变体（与 use_reactive 无关，保持原位）。
    {
        const D3D_SHADER_MACRO pq_enc_flip_macros[] = {
            { "WITH_DLSSG_HUDLESS_FLIP", "1" }, { nullptr, nullptr }
        };
        (void)compile_cs(dev, log_err, ffx::g_pq_encode_d11_hlsl,
                         sizeof(ffx::g_pq_encode_d11_hlsl) - 1,
                         "ngx_pq_encode_flip", pq_enc_flip_macros, L"pq_encode_flip",
                         L" (保留原变体)", L"", g_pq_encode_cs_flip);
    }
#endif
    ensure_merged_pq_variant(dev, use_reactive, log_err);
    return true;
}

bool ensure_downsample_shaders(ID3D11Device *dev, bool pq_linear, LogErrorFn log_err)
{
    ComPtr<ID3D11ComputeShader> &target_cs = pq_linear ? g_downsample_pq_encode_cs : g_downsample_cs;
    bool &compile_failed = pq_linear ? g_downsample_pq_compile_failed : g_downsample_compile_failed;
    bool &attempted = pq_linear ? g_downsample_pq_attempted : g_downsample_attempted;

    if (target_cs != nullptr)
        return true;
    if (compile_failed || attempted)
        return false;
    if (dev == nullptr)
        return false;
    attempted = true;

    // 8/9) 可选 Lanczos2 下采样 CS（2026-12-19）：SDR 与 HDR+PQ 各自独立懒编译/锁存，
    //   绝不置 g_shader_*_failed，确保下采样失败只回落本档位原生而不拖死整个 NGX 后端。
    const char *hlsl = pq_linear ? ffx::g_downsample_pq_encode_d11_hlsl : ffx::g_downsample_d11_hlsl;
    const std::size_t hlsl_len = pq_linear
        ? (sizeof(ffx::g_downsample_pq_encode_d11_hlsl) - 1)
        : (sizeof(ffx::g_downsample_d11_hlsl) - 1);
    const char *src_name = pq_linear ? "ngx_downsample_pq_encode" : "ngx_downsample";
    const wchar_t *stage_name = pq_linear ? L"downsample_pq_encode" : L"downsample";
    const CsBuildResult rc = compile_cs(
        dev, log_err, hlsl, hlsl_len, src_name, nullptr, stage_name,
        L" (回落原生路径)", L" (回落原生路径)", target_cs);
    if (rc != CsBuildResult::Ok)
    {
        target_cs.Reset();
        if (rc == CsBuildResult::CompileFailed)
            compile_failed = true;
        return false;
    }
#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    // 2026-12-21（P2-2B）：下采样 CS 的 HUDLess 双 UAV 变体（可选，失败不锁存）。
    {
        const D3D_SHADER_MACRO flip_macros[] = {
            { "WITH_DLSSG_HUDLESS_FLIP", "1" }, { nullptr, nullptr }
        };
        ComPtr<ID3D11ComputeShader> &flip_cs =
            pq_linear ? g_downsample_pq_encode_cs_flip : g_downsample_cs_flip;
        (void)compile_cs(dev, log_err, hlsl, hlsl_len,
                         pq_linear ? "ngx_downsample_pq_encode_flip" : "ngx_downsample_flip",
                         flip_macros,
                         pq_linear ? L"downsample_pq_encode_flip" : L"downsample_flip",
                         L" (保留原变体)", L"", flip_cs);
    }
#endif
    return true;
}

bool ensure_dequant_mv_shader(ID3D11Device *dev, LogErrorFn log_err)
{
    if (dev == nullptr)
        return false;
    // 2026-12-28（Issue #38）：跟踪所属设备，设备切换时先清理旧资源与 attempted，
    // 避免新设备被旧设备的 attempted=true 永久挡住。
    if (g_dequant_mv_device != nullptr && g_dequant_mv_device != dev)
    {
        g_dequant_mv_cs.Reset();
        g_dequant_mv_cb.Reset();
        g_dequant_mv_attempted = false;
        g_dequant_mv_device = nullptr;
    }
    if (g_dequant_mv_device == dev && g_dequant_mv_cs != nullptr && g_dequant_mv_cb != nullptr)
        return true;
    if (g_dequant_mv_compile_failed || g_dequant_mv_attempted)
        return false;
    g_dequant_mv_attempted = true;
    g_dequant_mv_device = dev;

    // 2026-12-28（Issue #38）：RWTexture2D<float2> 原地读写需设备支持 TypedUAVLoadAdditionalFormats
    // 且 DXGI_FORMAT_R16G16_FLOAT 支持 UAV_TYPED_LOAD；属于设备能力探测，失败绝不置进程级 compile_failed。
    D3D11_FEATURE_DATA_D3D11_OPTIONS2 opt2 {};
    const HRESULT opt_hr =
        dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS2, &opt2, sizeof(opt2));
    if (FAILED(opt_hr) || opt2.TypedUAVLoadAdditionalFormats == FALSE)
    {
        if (log_err != nullptr)
            log_err(L"ngx_core dequant_upscale_mv_unsupported step=options2 hr=0x%08X typed_uav_load=%d (跳过 SR MV 去量化)",
                    static_cast<unsigned>(opt_hr), opt2.TypedUAVLoadAdditionalFormats ? 1 : 0);
        return false;
    }
    D3D11_FEATURE_DATA_FORMAT_SUPPORT2 fmt2 {};
    fmt2.InFormat = DXGI_FORMAT_R16G16_FLOAT;
    const HRESULT fmt_hr =
        dev->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &fmt2, sizeof(fmt2));
    if (FAILED(fmt_hr) || (fmt2.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD) == 0u)
    {
        if (log_err != nullptr)
            log_err(L"ngx_core dequant_upscale_mv_unsupported step=format_support2 hr=0x%08X out=0x%08X (跳过 SR MV 去量化)",
                    static_cast<unsigned>(fmt_hr), static_cast<unsigned>(fmt2.OutFormatSupport2));
        return false;
    }

    const CsBuildResult rc = compile_cs(
        dev, log_err,
        ffx::g_dequant_upscale_mv_hlsl, sizeof(ffx::g_dequant_upscale_mv_hlsl) - 1,
        "ngx_dequant_upscale_mv", nullptr, L"dequant_upscale_mv",
        L" (跳过 SR MV 去量化)", L" (跳过 SR MV 去量化)", g_dequant_mv_cs);
    if (rc != CsBuildResult::Ok)
    {
        g_dequant_mv_cs.Reset();
        g_dequant_mv_cb.Reset();
        if (rc == CsBuildResult::CompileFailed)
            g_dequant_mv_compile_failed = true;
        return false;
    }

    D3D11_BUFFER_DESC bd {};
    bd.ByteWidth = 64u;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = 0u;
    const HRESULT hr = dev->CreateBuffer(&bd, nullptr, g_dequant_mv_cb.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !g_dequant_mv_cb)
    {
        g_dequant_mv_cs.Reset();
        g_dequant_mv_cb.Reset();
        if (log_err != nullptr)
            log_err(L"ngx_core create_cb fail stage=dequant_upscale_mv hr=0x%08X (跳过 SR MV 去量化)",
                    static_cast<unsigned>(hr));
        return false;
    }
    return true;
}

bool dispatch_dequant_upscale_mv_cs(ID3D11DeviceContext *ctx,
                                    ID3D11Device *dev,
                                    ID3D11ShaderResourceView *depth_srv,
                                    ID3D11ShaderResourceView *motion_raw_srv,
                                    ID3D11UnorderedAccessView *motion_uav,
                                    const float clip_to_prev_clip[16],
                                    std::uint32_t rw, std::uint32_t rh,
                                    LogErrorFn log_err)
{
    if (ctx == nullptr || dev == nullptr || depth_srv == nullptr || motion_raw_srv == nullptr ||
        motion_uav == nullptr || clip_to_prev_clip == nullptr || rw == 0u || rh == 0u)
        return false;
    if (!ensure_dequant_mv_shader(dev, log_err))
        return false;

    ctx->UpdateSubresource(g_dequant_mv_cb.Get(), 0u, nullptr, clip_to_prev_clip, 0u, 0u);
    ctx->CSSetShader(g_dequant_mv_cs.Get(), nullptr, 0u);
    ID3D11ShaderResourceView *srvs[2] = { depth_srv, motion_raw_srv };
    ctx->CSSetShaderResources(0u, 2u, srvs);
    ID3D11Buffer *cbs[1] = { g_dequant_mv_cb.Get() };
    ctx->CSSetConstantBuffers(0u, 1u, cbs);
    ID3D11UnorderedAccessView *uavs[1] = { motion_uav };
    ctx->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);

    ctx->Dispatch(((rw - 1u) / 128u) + 1u, ((rh - 1u) / 8u) + 1u, 1u);

    // 对称解绑顺序：u0 -> t0..t1 -> b0 -> CS。
    ID3D11UnorderedAccessView *null_uavs[1] = { nullptr };
    ctx->CSSetUnorderedAccessViews(0u, 1u, null_uavs, nullptr);
    ID3D11ShaderResourceView *null_srvs[2] = { nullptr, nullptr };
    ctx->CSSetShaderResources(0u, 2u, null_srvs);
    ID3D11Buffer *null_cbs[1] = { nullptr };
    ctx->CSSetConstantBuffers(0u, 1u, null_cbs);
    ctx->CSSetShader(nullptr, nullptr, 0u);
    return true;
}

bool ensure_cloth_depth_shaders(ID3D11Device *dev, LogErrorFn log_err)
{
    if (dev == nullptr)
        return false;
    if (g_cloth_device != nullptr && g_cloth_device != dev)
        reset_cloth_device_resources();
    if (g_cloth_device == dev && g_cloth_seed_cs && g_cloth_jfa_cs &&
        g_cloth_apply_cs && g_cloth_cb)
        return true;
    if (g_cloth_compile_failed || g_cloth_attempted)
        return false;
    g_cloth_attempted = true;
    g_cloth_device = dev;

    const CsBuildResult seed_rc = compile_cs(
        dev, log_err,
        ffx::g_ngx_cloth_depth_seed_hlsl, sizeof(ffx::g_ngx_cloth_depth_seed_hlsl) - 1,
        "ngx_cloth_depth_seed", nullptr, L"cloth_depth_seed",
        L" (跳过 SR 布料深度补全)", L" (跳过 SR 布料深度补全)", g_cloth_seed_cs);
    if (seed_rc != CsBuildResult::Ok)
    {
        reset_cloth_device_resources();
        g_cloth_attempted = true;
        g_cloth_device = dev;
        if (seed_rc == CsBuildResult::CompileFailed)
            g_cloth_compile_failed = true;
        return false;
    }

    const CsBuildResult jfa_rc = compile_cs(
        dev, log_err,
        ffx::g_ngx_cloth_depth_jfa_hlsl, sizeof(ffx::g_ngx_cloth_depth_jfa_hlsl) - 1,
        "ngx_cloth_depth_jfa", nullptr, L"cloth_depth_jfa",
        L" (跳过 SR 布料深度补全)", L" (跳过 SR 布料深度补全)", g_cloth_jfa_cs);
    if (jfa_rc != CsBuildResult::Ok)
    {
        reset_cloth_device_resources();
        g_cloth_attempted = true;
        g_cloth_device = dev;
        if (jfa_rc == CsBuildResult::CompileFailed)
            g_cloth_compile_failed = true;
        return false;
    }

    const CsBuildResult apply_rc = compile_cs(
        dev, log_err,
        ffx::g_ngx_cloth_depth_apply_hlsl, sizeof(ffx::g_ngx_cloth_depth_apply_hlsl) - 1,
        "ngx_cloth_depth_apply", nullptr, L"cloth_depth_apply",
        L" (跳过 SR 布料深度补全)", L" (跳过 SR 布料深度补全)", g_cloth_apply_cs);
    if (apply_rc != CsBuildResult::Ok)
    {
        reset_cloth_device_resources();
        g_cloth_attempted = true;
        g_cloth_device = dev;
        if (apply_rc == CsBuildResult::CompileFailed)
            g_cloth_compile_failed = true;
        return false;
    }

    D3D11_BUFFER_DESC bd {};
    bd.ByteWidth = 32u;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = 0u;
    const HRESULT hr = dev->CreateBuffer(&bd, nullptr, g_cloth_cb.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !g_cloth_cb)
    {
        if (log_err != nullptr)
            log_err(L"ngx_core create_cb fail stage=cloth_depth hr=0x%08X (跳过 SR 布料深度补全)",
                    static_cast<unsigned>(hr));
        reset_cloth_device_resources();
        g_cloth_attempted = true;
        g_cloth_device = dev;
        return false;
    }

#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    // 双 UAV Apply 属于可选融合变体：失败仅锁存自身，不影响核心 3 条布料深度 CS。
    if (!g_cloth_apply_flip_compile_failed)
    {
        const D3D_SHADER_MACRO flip_macros[] = {
            { "WITH_FLIP_DEPTH", "1" }, { nullptr, nullptr }
        };
        const CsBuildResult flip_rc = compile_cs(
            dev, log_err,
            ffx::g_ngx_cloth_depth_apply_hlsl, sizeof(ffx::g_ngx_cloth_depth_apply_hlsl) - 1,
            "ngx_cloth_depth_apply_flip", flip_macros, L"cloth_depth_apply_flip",
            L" (保留单 UAV 补全)", L" (保留单 UAV 补全)", g_cloth_apply_flip_cs);
        if (flip_rc == CsBuildResult::CompileFailed)
            g_cloth_apply_flip_compile_failed = true;
    }
#endif
    return true;
}

bool dispatch_cloth_depth_repair_cs(ID3D11DeviceContext *ctx,
                                    ID3D11Device *dev,
                                    ID3D11ShaderResourceView *depth_srv,
                                    ID3D11ShaderResourceView *stencil_srv,
                                    ID3D11ShaderResourceView *motion_raw_srv,
                                    ID3D11UnorderedAccessView *depth_uav,
                                    std::uint32_t rw, std::uint32_t rh,
                                    ID3D11UnorderedAccessView *out_depth_flip,
                                    bool *out_wrote_flip,
                                    LogErrorFn log_err)
{
    if (out_wrote_flip != nullptr)
        *out_wrote_flip = false;
    if (ctx == nullptr || dev == nullptr || depth_srv == nullptr || stencil_srv == nullptr ||
        motion_raw_srv == nullptr || depth_uav == nullptr)
        return false;
    if (rw == 0u || rh == 0u || rw > 65535u || rh > 65535u)
        return false;

    const ngx_dlssg::ClothDepthRepairParams params =
        ngx_dlssg::compute_cloth_depth_repair_params(rw, rh);
    if (!params.valid)
        return false;
    const ngx_dlssg::ClothApplyDispatchGroups seed_groups =
        ngx_dlssg::compute_cloth_seed_dispatch_groups(params.quarter_w, params.quarter_h);
    const ngx_dlssg::ClothApplyDispatchGroups jfa_groups =
        ngx_dlssg::compute_cloth_jfa_dispatch_groups(params.quarter_w, params.quarter_h);
    const ngx_dlssg::ClothApplyDispatchGroups apply_groups =
        ngx_dlssg::compute_cloth_apply_dispatch_groups(rw, rh);
    if (!seed_groups.valid || !jfa_groups.valid || !apply_groups.valid)
        return false;

    if (!ensure_cloth_depth_shaders(dev, log_err))
        return false;
    if (!ensure_cloth_textures(dev, params.quarter_w, params.quarter_h, log_err))
        return false;

    ID3D11Buffer *cb0 = g_cloth_cb.Get();
    ID3D11Buffer *null_cb = nullptr;
    ID3D11UnorderedAccessView *null_uav = nullptr;
    ID3D11UnorderedAccessView *null_uavs2[2] = { nullptr, nullptr };
    ID3D11ShaderResourceView *null_srvs[4] = { nullptr, nullptr, nullptr, nullptr };
    UINT keep2[2] = { static_cast<UINT>(-1), static_cast<UINT>(-1) };

    // Pass 0（Seed）：t0..t2 读 bottom-up depth/stencil/motion_raw，u0..u1 写 1/4 分辨率种子；
    // 结束后立即解绑 u0..u1 -> t0..t2，确保 Final Pass 绑定 depth_uav 时无 SRV/UAV 冲突。
    {
        ID3D11ShaderResourceView *srvs[3] = { depth_srv, stencil_srv, motion_raw_srv };
        ID3D11UnorderedAccessView *uavs[2] = { g_cloth_jfa_uav[0].Get(),
                                               g_cloth_seed_depth_uav.Get() };
        ctx->CSSetShader(g_cloth_seed_cs.Get(), nullptr, 0u);
        ctx->CSSetShaderResources(0u, 3u, srvs);
        ctx->CSSetUnorderedAccessViews(0u, 2u, uavs, keep2);
        ctx->Dispatch(seed_groups.gx, seed_groups.gy, 1u);
        ctx->CSSetUnorderedAccessViews(0u, 2u, null_uavs2, nullptr);
        ctx->CSSetShaderResources(0u, 3u, null_srvs);
    }

    // Pass 1..K（JFA）：仅扩散 R32_UINT 坐标。
    std::uint32_t cb_data[8] = { 0u, params.max_radius_cells_sq, 0u, 0u, 0u, 0u, 0u, 0u };
    for (std::uint32_t i = 0u; i < params.jfa_step_count; ++i)
    {
        const std::uint32_t src = i & 1u;
        const std::uint32_t dst = src ^ 1u;
        cb_data[0] = params.jfa_steps[i];
        ctx->UpdateSubresource(cb0, 0u, nullptr, cb_data, 0u, 0u);
        ID3D11ShaderResourceView *srvs[1] = { g_cloth_jfa_srv[src].Get() };
        ID3D11UnorderedAccessView *uavs[1] = { g_cloth_jfa_uav[dst].Get() };
        ctx->CSSetShader(g_cloth_jfa_cs.Get(), nullptr, 0u);
        ctx->CSSetConstantBuffers(0u, 1u, &cb0);
        ctx->CSSetShaderResources(0u, 1u, srvs);
        ctx->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
        ctx->Dispatch(jfa_groups.gx, jfa_groups.gy, 1u);
        ctx->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
        ctx->CSSetShaderResources(0u, 1u, null_srvs);
    }

    // Final Pass（Apply）：无条件上传 {0, max_radius_cells_sq, 0..0}，避免 jfa_step_count==0 漏上传。
    cb_data[0] = 0u;
    ctx->UpdateSubresource(cb0, 0u, nullptr, cb_data, 0u, 0u);
    const std::uint32_t final_idx = params.jfa_step_count & 1u;
    bool use_flip = false;
#if defined(DX11FSRBRIDGE_ENABLE_DLSSG)
    use_flip = (out_depth_flip != nullptr && g_cloth_apply_flip_cs != nullptr);
#else
    (void)out_depth_flip;
#endif

    ID3D11ShaderResourceView *apply_srvs[4] = {
        stencil_srv, motion_raw_srv,
        g_cloth_jfa_srv[final_idx].Get(),
        g_cloth_seed_depth_srv.Get()
    };
    ctx->CSSetConstantBuffers(0u, 1u, &cb0);
    ctx->CSSetShaderResources(0u, 4u, apply_srvs);
    if (use_flip)
    {
        ID3D11UnorderedAccessView *uavs2[2] = { depth_uav, out_depth_flip };
        ctx->CSSetShader(g_cloth_apply_flip_cs.Get(), nullptr, 0u);
        ctx->CSSetUnorderedAccessViews(0u, 2u, uavs2, keep2);
        ctx->Dispatch(apply_groups.gx, apply_groups.gy, 1u);
        ctx->CSSetUnorderedAccessViews(0u, 2u, null_uavs2, nullptr);
    }
    else
    {
        ID3D11UnorderedAccessView *uavs1[1] = { depth_uav };
        ctx->CSSetShader(g_cloth_apply_cs.Get(), nullptr, 0u);
        ctx->CSSetUnorderedAccessViews(0u, 1u, uavs1, nullptr);
        ctx->Dispatch(apply_groups.gx, apply_groups.gy, 1u);
        ctx->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
    }
    ctx->CSSetShaderResources(0u, 4u, null_srvs);
    ctx->CSSetConstantBuffers(0u, 1u, &null_cb);
    ctx->CSSetShader(nullptr, nullptr, 0u);

    if (out_wrote_flip != nullptr)
        *out_wrote_flip = use_flip;
    return true;
}

bool merged_available() noexcept
{
    return g_merged_2uav ? (g_merged_cs_no_reactive != nullptr) : (g_merged_cs != nullptr);
}

bool merged_pq_available() noexcept
{
    return g_merged_pq_2uav ? (g_merged_pq_cs_no_reactive != nullptr)
                            : (g_merged_pq_cs != nullptr);
}

bool merged_pq_is_2uav() noexcept
{
    return g_merged_pq_2uav;
}

bool merged_is_2uav() noexcept
{
    return g_merged_2uav;
}

bool motion_is_1uav() noexcept
{
    return g_motion_1uav;
}

bool pq_available() noexcept
{
    return g_pq_decode_cs != nullptr && g_pq_encode_cs != nullptr;
}

bool downsample_available() noexcept
{
    return g_downsample_cs != nullptr;
}

bool downsample_pq_available() noexcept
{
    return g_downsample_pq_encode_cs != nullptr;
}

void on_device_lost() noexcept
{
    // ★★ g_shader_compile_failed **必须保留**：D3DCompile 的输入（HLSL 字符串 + 编译器 +
    //    宏表）是进程级常量，同一份输入重编必然同样失败。清了它 = 每帧重跑毫秒级 D3DCompile。
    //    而 g_shader_object_failed 是**设备级**的（CreateComputeShader 失败），新设备上允许重试 ⇒ 清。
    g_depth_cs.Reset();
    g_motion_cs.Reset();
    g_merged_cs.Reset();
    g_merged_cs_no_reactive.Reset();
    g_merged_pq_cs.Reset();
    g_merged_pq_cs_no_reactive.Reset();
    g_merged_cs_flip.Reset();
    g_merged_cs_no_reactive_flip.Reset();
    g_merged_pq_cs_flip.Reset();
    g_merged_pq_cs_no_reactive_flip.Reset();
    g_pq_encode_cs_flip.Reset();
    g_downsample_cs_flip.Reset();
    g_downsample_pq_encode_cs_flip.Reset();
    g_motion_cs_no_reactive.Reset();
    g_pq_decode_cs.Reset();
    g_pq_encode_cs.Reset();
    g_downsample_cs.Reset();
    g_downsample_pq_encode_cs.Reset();
    g_dequant_mv_cs.Reset();
    g_dequant_mv_cb.Reset();
    g_dequant_mv_device = nullptr;
    g_merged_2uav = false;
    g_merged_pq_2uav = false;
    g_motion_1uav = false;
    g_shaders_ready = false;
    g_shader_object_failed = false;
    g_pq_attempted = false;               // 保留 g_pq_compile_failed（编译输入进程级不变）
    g_no_reactive_attempted = false;
    g_merged_pq_2uav_attempted = false;
    g_merged_pq_3uav_attempted = false;
    g_downsample_attempted = false;       // 保留 g_downsample_compile_failed
    g_downsample_pq_attempted = false;    // 保留 g_downsample_pq_compile_failed
    g_dequant_mv_attempted = false;       // 保留 g_dequant_mv_compile_failed
    reset_cloth_device_resources();       // 保留进程级 g_cloth_*_compile_failed
}

void detach_on_process_exit() noexcept
{
    (void)g_depth_cs.Detach();
    (void)g_motion_cs.Detach();
    (void)g_merged_cs.Detach();
    (void)g_merged_cs_no_reactive.Detach();
    (void)g_merged_pq_cs.Detach();
    (void)g_merged_pq_cs_no_reactive.Detach();
    (void)g_merged_cs_flip.Detach();
    (void)g_merged_cs_no_reactive_flip.Detach();
    (void)g_merged_pq_cs_flip.Detach();
    (void)g_merged_pq_cs_no_reactive_flip.Detach();
    (void)g_pq_encode_cs_flip.Detach();
    (void)g_downsample_cs_flip.Detach();
    (void)g_downsample_pq_encode_cs_flip.Detach();
    (void)g_motion_cs_no_reactive.Detach();
    (void)g_pq_decode_cs.Detach();
    (void)g_pq_encode_cs.Detach();
    (void)g_downsample_cs.Detach();
    (void)g_downsample_pq_encode_cs.Detach();
    (void)g_dequant_mv_cs.Detach();
    (void)g_dequant_mv_cb.Detach();
    g_dequant_mv_device = nullptr;
    (void)g_cloth_seed_cs.Detach();
    (void)g_cloth_jfa_cs.Detach();
    (void)g_cloth_apply_cs.Detach();
    (void)g_cloth_apply_flip_cs.Detach();
    (void)g_cloth_cb.Detach();
    for (int i = 0; i < 2; ++i)
    {
        (void)g_cloth_jfa_tex[i].Detach();
        (void)g_cloth_jfa_srv[i].Detach();
        (void)g_cloth_jfa_uav[i].Detach();
    }
    (void)g_cloth_seed_depth_tex.Detach();
    (void)g_cloth_seed_depth_srv.Detach();
    (void)g_cloth_seed_depth_uav.Detach();
    g_cloth_device = nullptr;
    g_cloth_qw = 0u;
    g_cloth_qh = 0u;
    g_cloth_attempted = false;
    g_cloth_tex_failed = false;
    g_merged_2uav = false;
    g_merged_pq_2uav = false;
    g_motion_1uav = false;
    g_shaders_ready = false;
    g_pq_attempted = false;
    g_no_reactive_attempted = false;
    g_merged_pq_2uav_attempted = false;
    g_merged_pq_3uav_attempted = false;
    g_downsample_attempted = false;
    g_downsample_pq_attempted = false;
    g_dequant_mv_attempted = false;
}

// 每帧派发之前调用一次；值与上次相同则跳过上传。
// 2026-11-28：本函数填的这份 cb 只服务 **depth CS 与合并 CS** ——
//   两者的 b0 布局都是「x = depth_scale、y = flip」（DepthParams 读 x，MergedParams 读 x/y）。
//   独立 motion CS 只声明了 g_flip ⇒ 读 b0.x，改用 upload_motion_cb() 写自己的 motion_cb。
//   ★ 不要为了「省一份缓冲」把 flip 挪到 b0.x：depth CS 的 DepthParams 读的就是 b0.x。
// ★ 缓存初值是 quiet_NaN()（不是 0.0f）⇒ 保证首帧必上传一次。
void upload_cb(ID3D11DeviceContext *ctx, ID3D11Buffer *cb,
               float &cached_depth, float &cached_flip,
               float depth_scale, float flip)
{
    if (ctx == nullptr || cb == nullptr)
        return;
    if (cached_depth == depth_scale && cached_flip == flip)
        return;
    const float vals[4] = { depth_scale, flip, 0.0f, 0.0f };   // 16 B，正好 b0
    ctx->UpdateSubresource(cb, 0, nullptr, vals, 0, 0);
    cached_depth = depth_scale;
    cached_flip  = flip;
}

// 独立 motion CS 的 b0：MotionParams 只有 g_flip 一个实参 ⇒ 读 b0.x。
void upload_motion_cb(ID3D11DeviceContext *ctx, ID3D11Buffer *motion_cb,
                      float &cached_flip, float flip)
{
    if (ctx == nullptr || motion_cb == nullptr)
        return;
    if (cached_flip == flip)
        return;
    const float vals[4] = { flip, 0.0f, 0.0f, 0.0f };   // 16 B，正好 b0（b0.x = g_flip）
    ctx->UpdateSubresource(motion_cb, 0, nullptr, vals, 0, 0);
    cached_flip = flip;
}

// ============================================================================
// 为什么两个 CS **用完置空**而不是「还原原值」：
//   ① 还原必须每帧成对调用 8 次 Get* + 8 次 Release（其中 CSGetUnorderedAccessViews
//      在 D3D11 上是回读型调用，且没有 pUAVInitialCounts 出参，append/consume UAV
//      的初始计数会被静默丢弃）；
//   ② Release 构建里不装 hooked_cs_set_*，没有可用的影子状态；
//   ③ 置空对游戏安全：游戏在自己的 CS 派发前会重新绑定全部槽位。
// ============================================================================

// 深度提取 CS（1 SRV / 1 CB / 1 UAV）
void dispatch_depth_cs(ID3D11DeviceContext *ctx,
                       ID3D11ShaderResourceView *depth_src_srv,
                       ID3D11Buffer *cb,
                       ID3D11UnorderedAccessView *depth_uav,
                       std::uint32_t rw, std::uint32_t rh)
{
    if (ctx == nullptr)
        return;
    // ---- 绑定 ----
    ctx->CSSetShader(g_depth_cs.Get(), nullptr, 0);
    ID3D11ShaderResourceView *srvs[1] = { depth_src_srv };
    ctx->CSSetShaderResources(0, 1, srvs);
    ID3D11Buffer *cbs[1] = { cb };
    ctx->CSSetConstantBuffers(0, 1, cbs);
    ID3D11UnorderedAccessView *uavs[1] = { depth_uav };
    ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);

    // ---- 派发 ----
    ctx->Dispatch((rw + 7u) / 8u, (rh + 7u) / 8u, 1u);

    // ---- 解绑（成对）----
    ID3D11UnorderedAccessView *null_uavs[1] = { nullptr };
    ctx->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
    ID3D11ShaderResourceView *null_srvs[1] = { nullptr };
    ctx->CSSetShaderResources(0, 1, null_srvs);
    ID3D11Buffer *null_cbs[1] = { nullptr };
    ctx->CSSetConstantBuffers(0, 1, null_cbs);
    ctx->CSSetShader(nullptr, nullptr, 0);
}

// motion 解码 CS（1 SRV / 1 CB / 2 UAV）
// b0 绑的是 motion_cb（b0.x = flip），不是共享的 inst.cb。
void dispatch_motion_cs(ID3D11DeviceContext *ctx,
                        ID3D11ShaderResourceView *motion_src_srv,
                        ID3D11Buffer *motion_cb,
                        ID3D11UnorderedAccessView *motion_uav,
                        ID3D11UnorderedAccessView *reactive_uav,
                        std::uint32_t rw, std::uint32_t rh)
{
    if (ctx == nullptr)
        return;
    // 2026-12-06：可选变体选型 —— 关 reactive 时用无 reactive 写回的 CS（下面只绑 1 张 UAV）。
    if (g_motion_1uav)
    {
        ctx->CSSetShader(g_motion_cs_no_reactive.Get(), nullptr, 0);
    }
    else
    {
        ctx->CSSetShader(g_motion_cs.Get(), nullptr, 0);
    }
    ID3D11ShaderResourceView *msrvs[1] = { motion_src_srv };
    ctx->CSSetShaderResources(0, 1, msrvs);
    ID3D11Buffer *mcbs[1] = { motion_cb };
    ctx->CSSetConstantBuffers(0, 1, mcbs);
    // ★ 槽序不可换：u0 = 解码 motion（R16G16），u1 = reactive（R8，motion B 通道）
    if (g_motion_1uav)
    {
        ID3D11UnorderedAccessView *muavs1[1] = { motion_uav };
        ctx->CSSetUnorderedAccessViews(0, 1, muavs1, nullptr);
    }
    else
    {
        ID3D11UnorderedAccessView *muavs2[2] = { motion_uav, reactive_uav };
        ctx->CSSetUnorderedAccessViews(0, 2, muavs2, nullptr);
    }

    ctx->Dispatch((rw + 7u) / 8u, (rh + 7u) / 8u, 1u);

    if (g_motion_1uav)
    {
        ID3D11UnorderedAccessView *null_uavs1[1] = { nullptr };
        ctx->CSSetUnorderedAccessViews(0, 1, null_uavs1, nullptr);
    }
    else
    {
        ID3D11UnorderedAccessView *null_uavs2[2] = { nullptr, nullptr };
        ctx->CSSetUnorderedAccessViews(0, 2, null_uavs2, nullptr);
    }
    ID3D11ShaderResourceView *mn_srvs[1] = { nullptr };
    ctx->CSSetShaderResources(0, 1, mn_srvs);
    ID3D11Buffer *mn_cbs[1] = { nullptr };
    ctx->CSSetConstantBuffers(0, 1, mn_cbs);
    ctx->CSSetShader(nullptr, nullptr, 0);
}

// 合并 CS（2026-11-27）：深度提取 + motion 默认解码一次派发（1 CS / 2 SRV / 1 CB / 3 UAV）。
// 2026-12-21（P3）：可选 WITH_DLSSG_FLIP 变体：u4=out_depth_flip、u5=out_mv_flip。
bool dispatch_merged_cs(ID3D11DeviceContext *ctx,
                        ID3D11ShaderResourceView *depth_src_srv,
                        ID3D11ShaderResourceView *motion_src_srv,
                        ID3D11Buffer *cb,
                        ID3D11UnorderedAccessView *depth_uav,
                        ID3D11UnorderedAccessView *motion_uav,
                        ID3D11UnorderedAccessView *reactive_uav,
                        std::uint32_t rw, std::uint32_t rh,
                        ID3D11UnorderedAccessView *out_depth_flip,
                        ID3D11UnorderedAccessView *out_mv_flip)
{
    if (ctx == nullptr)
        return false;
    const bool with_flip = out_depth_flip != nullptr && out_mv_flip != nullptr;
    ID3D11ComputeShader *cs = nullptr;
    if (with_flip)
    {
        cs = g_merged_2uav ? g_merged_cs_no_reactive_flip.Get() : g_merged_cs_flip.Get();
        if (cs == nullptr)
            return false;
    }
    else
    {
        cs = g_merged_2uav ? g_merged_cs_no_reactive.Get() : g_merged_cs.Get();
        if (cs == nullptr)
            return false;
    }
    ctx->CSSetShader(cs, nullptr, 0);
    // ★ 槽序不可换：t0 = 游戏深度（格式三分支），t1 = 游戏 motion（固定 R10G10B10A2_UNORM）
    ID3D11ShaderResourceView *srvs[2] = { depth_src_srv, motion_src_srv };
    ctx->CSSetShaderResources(0, 2, srvs);
    // ★ b0 = {depth_scale, flip}：upload_cb 一次写两个值，合并变体按 x/y 各取所需
    ID3D11Buffer *cbs[1] = { cb };
    ctx->CSSetConstantBuffers(0, 1, cbs);
    // ★ 槽序不可换：u0 = 提取深度（R32），u1 = 解码 motion（R16G16），u2 = reactive（R8）
    if (with_flip)
    {
        ID3D11UnorderedAccessView *uavs6[6] = {
            depth_uav, motion_uav, g_merged_2uav ? nullptr : reactive_uav,
            nullptr, out_depth_flip, out_mv_flip
        };
        ctx->CSSetUnorderedAccessViews(0, 6, uavs6, nullptr);
    }
    else if (g_merged_2uav)
    {
        ID3D11UnorderedAccessView *uavs2[2] = { depth_uav, motion_uav };
        ctx->CSSetUnorderedAccessViews(0, 2, uavs2, nullptr);
    }
    else
    {
        ID3D11UnorderedAccessView *uavs3[3] = { depth_uav, motion_uav, reactive_uav };
        ctx->CSSetUnorderedAccessViews(0, 3, uavs3, nullptr);
    }

    ctx->Dispatch((rw + 7u) / 8u, (rh + 7u) / 8u, 1u);

    // ---- 解绑（成对；CB 与上面两条独立 CS 同口径，同样解绑 b0）----
    if (with_flip)
    {
        ID3D11UnorderedAccessView *null_uavs6[6] = {
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr
        };
        ctx->CSSetUnorderedAccessViews(0, 6, null_uavs6, nullptr);
    }
    else if (g_merged_2uav)
    {
        ID3D11UnorderedAccessView *null_uavs2[2] = { nullptr, nullptr };
        ctx->CSSetUnorderedAccessViews(0, 2, null_uavs2, nullptr);
    }
    else
    {
        ID3D11UnorderedAccessView *null_uavs3[3] = { nullptr, nullptr, nullptr };
        ctx->CSSetUnorderedAccessViews(0, 3, null_uavs3, nullptr);
    }
    ID3D11ShaderResourceView *null_srvs[2] = { nullptr, nullptr };
    ctx->CSSetShaderResources(0, 2, null_srvs);
    ID3D11Buffer *null_cbs[1] = { nullptr };
    ctx->CSSetConstantBuffers(0, 1, null_cbs);
    ctx->CSSetShader(nullptr, nullptr, 0);
    return true;
}

// 2026-12-20（优化 B）：合并 PQ 解码 CS（depth + motion (+ reactive?) + PQ 解码一次派发）。
// 槽位与 FbShaderSource.h 的 FFX_MERGED_PQ_DECODE 变体一致：
//   t0=depth, t1=motion, t2=nullptr（Ngx 不用 stencil）, t3=in_pq；b0=cb（{depth_scale, flip}）；
//   u0=depth, u1=motion, u2=reactive（仅 3-UAV 变体；2-UAV 变体填 nullptr）, u3=out_lin。
bool dispatch_merged_pq_cs(ID3D11DeviceContext *ctx,
                           ID3D11ShaderResourceView *depth_src_srv,
                           ID3D11ShaderResourceView *motion_src_srv,
                           ID3D11ShaderResourceView *color_src_srv,
                           ID3D11Buffer *cb,
                           ID3D11UnorderedAccessView *depth_uav,
                           ID3D11UnorderedAccessView *motion_uav,
                           ID3D11UnorderedAccessView *reactive_uav,
                           ID3D11UnorderedAccessView *color_uav,
                           std::uint32_t rw, std::uint32_t rh,
                           ID3D11UnorderedAccessView *out_depth_flip,
                           ID3D11UnorderedAccessView *out_mv_flip)
{
    if (ctx == nullptr || depth_src_srv == nullptr || motion_src_srv == nullptr ||
        color_src_srv == nullptr || cb == nullptr || depth_uav == nullptr ||
        motion_uav == nullptr || color_uav == nullptr || rw == 0 || rh == 0)
        return false;
    const bool with_flip = out_depth_flip != nullptr && out_mv_flip != nullptr;
    ID3D11ComputeShader *cs = nullptr;
    if (with_flip)
    {
        cs = g_merged_pq_2uav ? g_merged_pq_cs_no_reactive_flip.Get()
                              : g_merged_pq_cs_flip.Get();
        if (cs == nullptr)
            return false;
    }
    else
    {
        cs = g_merged_pq_2uav ? g_merged_pq_cs_no_reactive.Get()
                              : g_merged_pq_cs.Get();
    }
    if (cs == nullptr)
        return false;
    // 3-UAV 变体的 u2 = out_reactive 必绑；缺 reactive UAV 时拒绝派发，由调用方回退。
    if (!g_merged_pq_2uav && reactive_uav == nullptr)
        return false;

    ctx->CSSetShader(cs, nullptr, 0);
    ID3D11ShaderResourceView *srvs[4] = { depth_src_srv, motion_src_srv, nullptr, color_src_srv };
    ctx->CSSetShaderResources(0, 4, srvs);
    ID3D11Buffer *cbs[1] = { cb };
    ctx->CSSetConstantBuffers(0, 1, cbs);
    if (with_flip)
    {
        ID3D11UnorderedAccessView *uavs6[6] = {
            depth_uav, motion_uav, g_merged_pq_2uav ? nullptr : reactive_uav,
            color_uav, out_depth_flip, out_mv_flip
        };
        ctx->CSSetUnorderedAccessViews(0, 6, uavs6, nullptr);
    }
    else
    {
        ID3D11UnorderedAccessView *uavs[4] = { depth_uav, motion_uav,
                                               g_merged_pq_2uav ? nullptr : reactive_uav, color_uav };
        ctx->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
    }

    ctx->Dispatch((rw + 7u) / 8u, (rh + 7u) / 8u, 1u);

    // 解绑顺序：UAV → SRV → CB → CS（与 NgxShaders.cpp 既有约定一致）。
    if (with_flip)
    {
        ID3D11UnorderedAccessView *null_uavs6[6] = {
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr
        };
        ctx->CSSetUnorderedAccessViews(0, 6, null_uavs6, nullptr);
    }
    else
    {
        ID3D11UnorderedAccessView *null_uavs[4] = { nullptr, nullptr, nullptr, nullptr };
        ctx->CSSetUnorderedAccessViews(0, 4, null_uavs, nullptr);
    }
    ID3D11ShaderResourceView *null_srvs[4] = { nullptr, nullptr, nullptr, nullptr };
    ctx->CSSetShaderResources(0, 4, null_srvs);
    ID3D11Buffer *null_cbs[1] = { nullptr };
    ctx->CSSetConstantBuffers(0, 1, null_cbs);
    ctx->CSSetShader(nullptr, nullptr, 0);
    return true;
}

// 2026-12-19：ST.2084 PQ 解码 CS（1 SRV / 1 UAV）。
bool dispatch_pq_decode_cs(ID3D11DeviceContext *ctx,
                           ID3D11ShaderResourceView *color_src_srv,
                           ID3D11UnorderedAccessView *color_uav,
                           std::uint32_t rw, std::uint32_t rh)
{
    return dispatch_1srv_1uav_cs(ctx, g_pq_decode_cs.Get(), color_src_srv, color_uav, rw, rh);
}

// 2026-12-19：ST.2084 PQ 编码 CS（1 SRV / 1 UAV）；2026-12-21（P2-2B）可选双 UAV 融合变体。
bool dispatch_pq_encode_cs(ID3D11DeviceContext *ctx,
                           ID3D11ShaderResourceView *output_srv,
                           ID3D11UnorderedAccessView *output_pq_uav,
                           std::uint32_t dw, std::uint32_t dh,
                           ID3D11UnorderedAccessView *hudless_flip_uav)
{
    if (hudless_flip_uav == nullptr)
        return dispatch_1srv_1uav_cs(ctx, g_pq_encode_cs.Get(), output_srv, output_pq_uav, dw, dh);
    return dispatch_1srv_2uav_cs(ctx, g_pq_encode_cs_flip.Get(), output_srv, output_pq_uav,
                                 hudless_flip_uav, dw, dh);
}

// 2026-12-19：SDR Lanczos2 超采样下采样 CS（1 SRV / 1 UAV；按目标 display 尺寸 dw×dh 派发）。
bool dispatch_downsample_cs(ID3D11DeviceContext *ctx,
                            ID3D11ShaderResourceView *output_srv,
                            ID3D11UnorderedAccessView *output_dst_uav,
                            std::uint32_t dw, std::uint32_t dh,
                            ID3D11UnorderedAccessView *hudless_flip_uav)
{
    if (hudless_flip_uav == nullptr)
        return dispatch_1srv_1uav_cs(ctx, g_downsample_cs.Get(), output_srv, output_dst_uav, dw, dh);
    return dispatch_1srv_2uav_cs(ctx, g_downsample_cs_flip.Get(), output_srv, output_dst_uav,
                                 hudless_flip_uav, dw, dh);
}

// 2026-12-19：HDR 线性 FP16 Lanczos2 下采样 + ST.2084 PQ 编码 CS（1 SRV / 1 UAV）。
bool dispatch_downsample_pq_encode_cs(ID3D11DeviceContext *ctx,
                                      ID3D11ShaderResourceView *output_srv,
                                      ID3D11UnorderedAccessView *output_pq_uav,
                                      std::uint32_t dw, std::uint32_t dh,
                                      ID3D11UnorderedAccessView *hudless_flip_uav)
{
    if (hudless_flip_uav == nullptr)
        return dispatch_1srv_1uav_cs(ctx, g_downsample_pq_encode_cs.Get(), output_srv,
                                     output_pq_uav, dw, dh);
    return dispatch_1srv_2uav_cs(ctx, g_downsample_pq_encode_cs_flip.Get(), output_srv,
                                 output_pq_uav, hudless_flip_uav, dw, dh);
}

} // namespace ngxshaders
