// ============================================================================
// NameplateOverlay.cpp — NPC 名牌超分前分流 + 超分后 Premultiplied Alpha 合成
//
// 实机 4/4 帧取证（nameplate_probe_frame_1..4.txt）确定的分流特征：
//   · RTV[0] == 已知 FSR 输入 color_tex，RTV 仅 1 个，且 DSV != nullptr（保留硬件 ZTest）；
//   · BlendEnable == TRUE，SrcBlend=SRC_ALPHA，DestBlend=INV_SRC_ALPHA，BlendOp=ADD；
//   · DepthStencilState.DepthWriteMask == ZERO；
//   · 实机取证观测到名牌绑定 A8_UNORM 方形字体图集（SRV[0]=1024x1024:fmt65）；当前
//     try_redirect_draw 仅按上述 RTV/DSV/Blend/DSS 状态匹配，不额外查 PS SRV，避免每 draw 增加 COM 开销。
//
// 流程：
//   1) 超分前：把满足上述特征的 DrawCall 改写到同尺寸透明 R16G16B16A16_FLOAT OverlayRT，
//      保留原 DSV 不动；BlendState 换为预乘累积态（Color: SRC_ALPHA/INV_SRC_ALPHA/ADD，
//      Alpha: ONE/INV_SRC_ALPHA/ADD），数学等价于原混合且记录覆盖度。
//   2) 超分后：当 FfxBackend 写完 output_tex（或原生回退完成）时，用全屏三角形把
//      OverlayRT 以 Premultiplied Alpha（ONE/INV_SRC_ALPHA/ADD）叠回 output_tex。
// ============================================================================

#include <Windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "NameplateOverlay.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

namespace nameplate_overlay
{

using Microsoft::WRL::ComPtr;

namespace
{

constexpr std::uint32_t k_fsr_color_table_capacity = 8;
// 2026-12-25（FFX 帧生成独立 UI 通道）：槽位扩至 8，容纳异步双缓冲 target_fg_map + pending + staged 并发占槽。
constexpr std::uint32_t k_overlay_slots = 8;
constexpr std::uint32_t k_rtv_cache_capacity = 64;
constexpr std::uint32_t k_output_rtv_cache_capacity = 8;

struct FsrColorEntry
{
    std::atomic<ID3D11Texture2D *> texture { nullptr };
    std::atomic<std::uint32_t> width { 0 };
    std::atomic<std::uint32_t> height { 0 };
    std::atomic<std::uint32_t> display_width { 0 };
    std::atomic<std::uint32_t> display_height { 0 };
};

struct RtvCacheEntry
{
    ID3D11RenderTargetView *rtv = nullptr;
    std::uint64_t tex_key = 0;
};

struct OutputRtvEntry
{
    ID3D11Texture2D *tex = nullptr;
    UINT width = 0;
    UINT height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11RenderTargetView> rtv;
};

struct OverlaySlot
{
    ID3D11Texture2D *key_color = nullptr; // 非强引用，仅作匹配键
    std::uint32_t render_w = 0;
    std::uint32_t render_h = 0;
    std::uint32_t display_w = 0;
    std::uint32_t display_h = 0;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11ShaderResourceView> srv;
    // 2026-12-18（4K 原生清晰渲染）：display-size 副本 + render-size 遮挡掩膜。
    ComPtr<ID3D11Texture2D> hires_texture;
    ComPtr<ID3D11RenderTargetView> hires_rtv;
    ComPtr<ID3D11ShaderResourceView> hires_srv;
    bool active = false;        // 当前帧已分流写入、尚未被 take_pending_token 摘走
    bool in_flight = false;     // 已被 take_pending_token 摘走、等待超分后合成归还
    bool cleared_this_frame = false;
    bool hires_cleared_this_frame = false;
    bool hires_used = false;    // 本帧 Pass2 是否实际写入 hires_texture
    // 2026-12-30（Issue #45）：本帧配对的像素 jitter 与对应 render 尺寸（分母始终用 render 尺寸）。
    bool jitter_valid = false;
    float jitter_x = 0.0f;
    float jitter_y = 0.0f;
    std::uint32_t jitter_render_w = 0;
    std::uint32_t jitter_render_h = 0;
    std::uint64_t frame_tag = 0;
};

void reset_slot_state_locked(OverlaySlot &slot)
{
    slot.active = false;
    slot.in_flight = false;
    slot.cleared_this_frame = false;
    slot.hires_cleared_this_frame = false;
    slot.hires_used = false;
    slot.key_color = nullptr;
    slot.jitter_valid = false;
    slot.jitter_x = 0.0f;
    slot.jitter_y = 0.0f;
    slot.jitter_render_w = 0;
    slot.jitter_render_h = 0;
}

// ---- 开关/回调（启动期配置）----
std::atomic<bool> g_enabled { false };
std::atomic<bool> g_hires_enabled { true };
std::atomic<bool> g_detached { false };
std::atomic<bool> g_configured { false };
OriginalOmSetRenderTargetsFn g_orig_om_set_rt = nullptr;
OriginalDrawFn g_orig_draw = nullptr;
LogFn g_log_fn = nullptr;
ID3D11Device *g_device = nullptr; // 弱指针，仅地址比较
std::mutex g_ov_mutex;

// ---- FSR 输入颜色纹理登记表（无锁读）----
std::array<FsrColorEntry, k_fsr_color_table_capacity> g_fsr_colors {};
std::atomic<std::uint32_t> g_fsr_color_count { 0 };

// ---- 当前 RTV[0] 绑定归属（热路径原子读）----
std::atomic<std::uint64_t> g_bound_fsr_color { 0 };

// ---- RTV -> Texture 地址缓存（受 g_ov_mutex 保护）----
std::array<RtvCacheEntry, k_rtv_cache_capacity> g_rtv_cache {};
std::uint32_t g_rtv_cache_count = 0;
std::uint32_t g_rtv_cache_cursor = 0;

// ---- Overlay 槽池（受 g_ov_mutex 保护）----
std::array<OverlaySlot, k_overlay_slots> g_slots {};
std::uint64_t g_next_frame_tag = 1;

// ---- 2026-12-24（Perf #20）：无锁 RTV 快缓存 + BlendState 候选追踪 ----
constexpr std::size_t k_fast_non_fsr_rtv_cap = 16;
std::atomic<std::uintptr_t> g_fast_fsr_rtv { 0 };
std::atomic<std::uint64_t> g_fast_fsr_tex { 0 };
std::array<std::atomic<std::uintptr_t>, k_fast_non_fsr_rtv_cap> g_fast_non_fsr_rtvs {};
std::atomic<std::uint32_t> g_fast_non_fsr_cursor { 0 };

constexpr std::size_t k_fast_bs_cap = 16;
struct FastBsSlot
{
    std::atomic<std::uintptr_t> ptr { 0 };
    std::atomic<std::uint8_t> match { 0 };
};
std::array<FastBsSlot, k_fast_bs_cap> g_fast_bs_slots {};
std::atomic<std::uint32_t> g_fast_bs_cursor { 0 };
std::atomic<bool> g_blend_hook_seen { false };
std::atomic<bool> g_blend_is_nameplate_candidate { false };

void clear_fast_rtv_cache()
{
    g_fast_fsr_rtv.store(0, std::memory_order_release);
    g_fast_fsr_tex.store(0, std::memory_order_relaxed);
    for (std::atomic<std::uintptr_t> &slot : g_fast_non_fsr_rtvs)
        slot.store(0, std::memory_order_relaxed);
}

void clear_fast_bs_cache()
{
    g_blend_is_nameplate_candidate.store(false, std::memory_order_relaxed);
    for (FastBsSlot &slot : g_fast_bs_slots)
    {
        slot.ptr.store(0, std::memory_order_release);
        slot.match.store(0, std::memory_order_relaxed);
    }
}

// ---- 输出纹理 RTV 缓存（受 g_ov_mutex 保护）----
std::array<OutputRtvEntry, k_output_rtv_cache_capacity> g_output_rtvs {};
std::uint32_t g_output_rtv_cursor = 0;

// ---- 惰性编译的合成管线对象（受 g_ov_mutex 保护）----
bool g_pipe_compile_attempted = false;
bool g_pipe_ready = false;
ComPtr<ID3D11VertexShader> g_fullscreen_vs;
ComPtr<ID3D11VertexShader> g_fullscreen_yflip_vs;
ComPtr<ID3D11PixelShader> g_composite_ps;
ComPtr<ID3D11PixelShader> g_composite_ps_srgb;
ComPtr<ID3D11PixelShader> g_composite_hires_ps;
ComPtr<ID3D11PixelShader> g_composite_hires_ps_srgb;
ComPtr<ID3D11SamplerState> g_linear_clamp_sampler;
ComPtr<ID3D11BlendState> g_premul_blend;
ComPtr<ID3D11BlendState> g_premul_rgba_blend;
ComPtr<ID3D11BlendState> g_dst_over_blend;
ComPtr<ID3D11BlendState> g_accum_blend;
ComPtr<ID3D11DepthStencilState> g_depth_disabled_dss;
ComPtr<ID3D11RasterizerState> g_no_cull_rs;
ComPtr<ID3D11Buffer> g_jitter_cb;

// ---- 计数 / 日志节流 ----
std::atomic<std::uint64_t> g_redirect_count { 0 };
std::atomic<std::uint64_t> g_composite_count { 0 };
std::atomic<std::uint64_t> g_fg_ui_composite_count { 0 };
bool g_diag_hotkey_prev = false;
bool g_diag_hires_hotkey_prev = false;

void log_line(const std::string &line)
{
    if (g_log_fn != nullptr)
        g_log_fn(line);
}

std::string hex_u64(std::uint64_t value)
{
    char buf[32] {};
    std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(value));
    return std::string(buf);
}

bool is_enabled_fast()
{
    if (g_detached.load(std::memory_order_relaxed))
        return false;
    return g_enabled.load(std::memory_order_relaxed) &&
           g_configured.load(std::memory_order_acquire);
}

bool lookup_fsr_color_ex(std::uint64_t tex_key,
                         std::uint32_t &out_w,
                         std::uint32_t &out_h,
                         std::uint32_t &out_display_w,
                         std::uint32_t &out_display_h);

bool lookup_fsr_color(std::uint64_t tex_key, std::uint32_t &out_w, std::uint32_t &out_h)
{
    std::uint32_t disp_w = 0, disp_h = 0;
    return lookup_fsr_color_ex(tex_key, out_w, out_h, disp_w, disp_h);
}

bool lookup_fsr_color_ex(std::uint64_t tex_key,
                         std::uint32_t &out_w,
                         std::uint32_t &out_h,
                         std::uint32_t &out_display_w,
                         std::uint32_t &out_display_h)
{
    const std::uint32_t count =
        std::min<std::uint32_t>(g_fsr_color_count.load(std::memory_order_acquire),
                                k_fsr_color_table_capacity);
    ID3D11Texture2D *const target = reinterpret_cast<ID3D11Texture2D *>(tex_key);
    for (std::uint32_t i = 0; i < count; ++i)
    {
        if (g_fsr_colors[i].texture.load(std::memory_order_acquire) == target)
        {
            out_w = g_fsr_colors[i].width.load(std::memory_order_relaxed);
            out_h = g_fsr_colors[i].height.load(std::memory_order_relaxed);
            out_display_w = g_fsr_colors[i].display_width.load(std::memory_order_relaxed);
            out_display_h = g_fsr_colors[i].display_height.load(std::memory_order_relaxed);
            return true;
        }
    }
    return false;
}

std::uint64_t resolve_rtv_texture_locked(ID3D11RenderTargetView *rtv)
{
    if (rtv == nullptr)
        return 0;
    for (std::uint32_t i = 0; i < g_rtv_cache_count; ++i)
    {
        if (g_rtv_cache[i].rtv == rtv)
            return g_rtv_cache[i].tex_key;
    }
    ID3D11Resource *res = nullptr;
    rtv->GetResource(&res);
    if (res == nullptr)
        return 0;
    ID3D11Texture2D *tex = nullptr;
    std::uint64_t tex_key = 0;
    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D),
                                      reinterpret_cast<void **>(&tex))) && tex != nullptr)
    {
        tex_key = reinterpret_cast<std::uint64_t>(tex);
        tex->Release();
    }
    res->Release();
    if (tex_key != 0)
    {
        if (g_rtv_cache_count < k_rtv_cache_capacity)
        {
            g_rtv_cache[g_rtv_cache_count++] = RtvCacheEntry { rtv, tex_key };
        }
        else
        {
            g_rtv_cache[g_rtv_cache_cursor] = RtvCacheEntry { rtv, tex_key };
            g_rtv_cache_cursor = (g_rtv_cache_cursor + 1) % k_rtv_cache_capacity;
        }
    }
    return tex_key;
}

DXGI_FORMAT rtv_format_for_texture(const D3D11_TEXTURE2D_DESC &desc)
{
    switch (desc.Format)
    {
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UINT:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        default:
            return desc.Format;
    }
}

void reset_device_dependent_locked()
{
    clear_fast_rtv_cache();
    clear_fast_bs_cache();
    for (OverlaySlot &slot : g_slots)
    {
        slot = OverlaySlot {};
    }
    for (OutputRtvEntry &entry : g_output_rtvs)
    {
        entry = OutputRtvEntry {};
    }
    g_output_rtv_cursor = 0;
    g_pipe_compile_attempted = false;
    g_pipe_ready = false;
    g_fullscreen_vs.Reset();
    g_fullscreen_yflip_vs.Reset();
    g_composite_ps.Reset();
    g_composite_ps_srgb.Reset();
    g_composite_hires_ps.Reset();
    g_composite_hires_ps_srgb.Reset();
    g_linear_clamp_sampler.Reset();
    g_premul_blend.Reset();
    g_premul_rgba_blend.Reset();
    g_dst_over_blend.Reset();
    g_accum_blend.Reset();
    g_depth_disabled_dss.Reset();
    g_no_cull_rs.Reset();
    g_jitter_cb.Reset();
}

bool ensure_pipeline_locked(ID3D11Device *device)
{
    if (g_pipe_compile_attempted)
        return g_pipe_ready;
    g_pipe_compile_attempted = true;
    if (device == nullptr)
        return false;

    static const char *k_vs =
        "cbuffer JitterCB : register(b0)\n"
        "{\n"
        "    float2 g_jitter_uv;\n"
        "    float2 g_jitter_pad;\n"
        "};\n"
        "struct VSOut\n"
        "{\n"
        "    float4 pos : SV_Position;\n"
        "    float2 uv  : TEXCOORD0;\n"
        "};\n"
        "VSOut main(uint id : SV_VertexID)\n"
        "{\n"
        "    VSOut o;\n"
        "    float2 uv = float2((id << 1) & 2, id & 2);\n"
        "    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);\n"
        "    o.uv = uv + g_jitter_uv;\n"
        "    return o;\n"
        "}\n";
    // 2026-12-25（FFX 帧生成独立 UI）：目标独立 UI RT 为正立（顶向下），底向上的 OverlayRT 需垂直翻转采样。
    // 2026-12-30（Issue #45）：先垂直翻到倒立 OverlayRT，再加同号 g_jitter_uv 偏移。
    static const char *k_vs_yflip =
        "cbuffer JitterCB : register(b0)\n"
        "{\n"
        "    float2 g_jitter_uv;\n"
        "    float2 g_jitter_pad;\n"
        "};\n"
        "struct VSOut\n"
        "{\n"
        "    float4 pos : SV_Position;\n"
        "    float2 uv  : TEXCOORD0;\n"
        "};\n"
        "VSOut main(uint id : SV_VertexID)\n"
        "{\n"
        "    VSOut o;\n"
        "    float2 uv = float2((id << 1) & 2, id & 2);\n"
        "    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);\n"
        "    o.uv = float2(uv.x, 1.0 - uv.y) + g_jitter_uv;\n"
        "    return o;\n"
        "}\n";
    static const char *k_ps =
        "Texture2D<float4> g_overlay : register(t0);\n"
        "SamplerState g_linear : register(s0);\n"
        "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target\n"
        "{\n"
        "    return g_overlay.Sample(g_linear, uv);\n"
        "}\n";
    // 2026-12-25（FFX 帧生成独立 UI）：*_SRGB 目标反预乘 → sRGB 转线性 → 乘回覆盖度，
    // 避免硬件 _SRGB 混合对已 sRGB 编码预乘色二次提亮。
    static const char *k_ps_srgb =
        "Texture2D<float4> g_overlay : register(t0);\n"
        "SamplerState g_linear : register(s0);\n"
        "float3 srgb_to_linear(float3 c)\n"
        "{\n"
        "    float3 lo = c / 12.92;\n"
        "    float3 mid = pow(max((c + 0.055) / 1.055, 0.0), 2.4);\n"
        "    return lerp(mid, lo, step(c, 0.04045));\n"
        "}\n"
        "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target\n"
        "{\n"
        "    float4 o = g_overlay.Sample(g_linear, uv);\n"
        "    float a = saturate(o.a);\n"
        "    float3 c = (a > 1e-5) ? saturate(o.rgb / a) : float3(0.0, 0.0, 0.0);\n"
        "    return float4(srgb_to_linear(c) * a, a);\n"
        "}\n";
    // 2026-12-18（4K 原生清晰渲染）：t0 = display-size 原生名牌，t1 = render-size 硬件遮挡掩膜（alpha=可视度）。
    // 用 GatherAlpha 取 2x2 邻域最大 alpha 再 smoothstep 得到亚像素级平滑/锐利边缘，
    // 避免 render-size 双线性放大的发虚，同时完整保留原版硬件 ZTest 柱子/角色遮挡。
    static const char *k_ps_hires =
        "Texture2D<float4> g_hires : register(t0);\n"
        "Texture2D<float4> g_mask  : register(t1);\n"
        "SamplerState g_linear : register(s0);\n"
        "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target\n"
        "{\n"
        "    float4 hires = g_hires.Sample(g_linear, uv);\n"
        "    float4 ma = g_mask.GatherAlpha(g_linear, uv);\n"
        "    float m_max = max(max(ma.x, ma.y), max(ma.z, ma.w));\n"
        "    float vis = smoothstep(0.002, 0.04, m_max);\n"
        "    return hires * vis;\n"
        "}\n";
    static const char *k_ps_hires_srgb =
        "Texture2D<float4> g_hires : register(t0);\n"
        "Texture2D<float4> g_mask  : register(t1);\n"
        "SamplerState g_linear : register(s0);\n"
        "float3 srgb_to_linear(float3 c)\n"
        "{\n"
        "    float3 lo = c / 12.92;\n"
        "    float3 mid = pow(max((c + 0.055) / 1.055, 0.0), 2.4);\n"
        "    return lerp(mid, lo, step(c, 0.04045));\n"
        "}\n"
        "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target\n"
        "{\n"
        "    float4 hires = g_hires.Sample(g_linear, uv);\n"
        "    float4 ma = g_mask.GatherAlpha(g_linear, uv);\n"
        "    float m_max = max(max(ma.x, ma.y), max(ma.z, ma.w));\n"
        "    float vis = smoothstep(0.002, 0.04, m_max);\n"
        "    float ha = saturate(hires.a);\n"
        "    float a = ha * vis;\n"
        "    float3 c = (ha > 1e-5) ? saturate(hires.rgb / ha) : float3(0.0, 0.0, 0.0);\n"
        "    return float4(srgb_to_linear(c) * a, a);\n"
        "}\n";

    ComPtr<ID3DBlob> vs_blob;
    ComPtr<ID3DBlob> ps_blob;
    HRESULT hr = D3DCompile(k_vs, std::strlen(k_vs), "nameplate_overlay_vs",
                            nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs_blob, nullptr);
    if (FAILED(hr) || !vs_blob)
    {
        log_line("nameplate_overlay_pipeline_failed stage=vs hr=" +
                 std::to_string(static_cast<long>(hr)));
        return false;
    }
    hr = D3DCompile(k_ps, std::strlen(k_ps), "nameplate_overlay_ps",
                    nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps_blob, nullptr);
    if (FAILED(hr) || !ps_blob)
    {
        log_line("nameplate_overlay_pipeline_failed stage=ps hr=" +
                 std::to_string(static_cast<long>(hr)));
        return false;
    }
    hr = device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                    nullptr, &g_fullscreen_vs);
    if (FAILED(hr) || !g_fullscreen_vs)
    {
        log_line("nameplate_overlay_pipeline_failed stage=create_vs hr=" +
                 std::to_string(static_cast<long>(hr)));
        return false;
    }
    hr = device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(),
                                   nullptr, &g_composite_ps);
    if (FAILED(hr) || !g_composite_ps)
    {
        log_line("nameplate_overlay_pipeline_failed stage=create_ps hr=" +
                 std::to_string(static_cast<long>(hr)));
        return false;
    }
    ComPtr<ID3DBlob> vs_yflip_blob;
    hr = D3DCompile(k_vs_yflip, std::strlen(k_vs_yflip), "nameplate_overlay_vs_yflip",
                    nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs_yflip_blob, nullptr);
    if (FAILED(hr) || !vs_yflip_blob)
    {
        log_line("nameplate_overlay_pipeline_failed stage=vs_yflip hr=" +
                 std::to_string(static_cast<long>(hr)));
        return false;
    }
    hr = device->CreateVertexShader(vs_yflip_blob->GetBufferPointer(), vs_yflip_blob->GetBufferSize(),
                                    nullptr, &g_fullscreen_yflip_vs);
    if (FAILED(hr) || !g_fullscreen_yflip_vs)
    {
        log_line("nameplate_overlay_pipeline_failed stage=create_vs_yflip hr=" +
                 std::to_string(static_cast<long>(hr)));
        return false;
    }
    ComPtr<ID3DBlob> ps_srgb_blob;
    hr = D3DCompile(k_ps_srgb, std::strlen(k_ps_srgb), "nameplate_overlay_ps_srgb",
                    nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps_srgb_blob, nullptr);
    if (FAILED(hr) || !ps_srgb_blob)
    {
        log_line("nameplate_overlay_pipeline_failed stage=ps_srgb hr=" +
                 std::to_string(static_cast<long>(hr)));
        return false;
    }
    hr = device->CreatePixelShader(ps_srgb_blob->GetBufferPointer(), ps_srgb_blob->GetBufferSize(),
                                   nullptr, &g_composite_ps_srgb);
    if (FAILED(hr) || !g_composite_ps_srgb)
    {
        log_line("nameplate_overlay_pipeline_failed stage=create_ps_srgb hr=" +
                 std::to_string(static_cast<long>(hr)));
        return false;
    }
    ComPtr<ID3DBlob> hires_ps_blob;
    hr = D3DCompile(k_ps_hires, std::strlen(k_ps_hires), "nameplate_overlay_hires_ps",
                    nullptr, nullptr, "main", "ps_5_0", 0, 0, &hires_ps_blob, nullptr);
    if (FAILED(hr) || !hires_ps_blob)
    {
        log_line("nameplate_overlay_pipeline_failed stage=hires_ps hr=" +
                 std::to_string(static_cast<long>(hr)));
        return false;
    }
    hr = device->CreatePixelShader(hires_ps_blob->GetBufferPointer(), hires_ps_blob->GetBufferSize(),
                                   nullptr, &g_composite_hires_ps);
    if (FAILED(hr) || !g_composite_hires_ps)
    {
        log_line("nameplate_overlay_pipeline_failed stage=create_hires_ps hr=" +
                 std::to_string(static_cast<long>(hr)));
        return false;
    }
    ComPtr<ID3DBlob> hires_srgb_blob;
    hr = D3DCompile(k_ps_hires_srgb, std::strlen(k_ps_hires_srgb), "nameplate_overlay_hires_ps_srgb",
                    nullptr, nullptr, "main", "ps_5_0", 0, 0, &hires_srgb_blob, nullptr);
    if (FAILED(hr) || !hires_srgb_blob)
    {
        log_line("nameplate_overlay_pipeline_failed stage=hires_ps_srgb hr=" +
                 std::to_string(static_cast<long>(hr)));
        return false;
    }
    hr = device->CreatePixelShader(hires_srgb_blob->GetBufferPointer(), hires_srgb_blob->GetBufferSize(),
                                   nullptr, &g_composite_hires_ps_srgb);
    if (FAILED(hr) || !g_composite_hires_ps_srgb)
    {
        log_line("nameplate_overlay_pipeline_failed stage=create_hires_ps_srgb hr=" +
                 std::to_string(static_cast<long>(hr)));
        return false;
    }

    D3D11_SAMPLER_DESC sd {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MinLOD = 0.0f;
    sd.MaxLOD = 0.0f;
    if (FAILED(device->CreateSamplerState(&sd, &g_linear_clamp_sampler)))
    {
        log_line("nameplate_overlay_pipeline_failed stage=sampler");
        return false;
    }

    // 合成混合态：Premultiplied Alpha 叠回 output_tex（OverlayRT 已按
    // SRC_ALPHA/INV_SRC_ALPHA + Alpha ONE/INV_SRC_ALPHA 累积，这里用 ONE/INV_SRC_ALPHA 还原）。
    D3D11_BLEND_DESC bd {};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = 0x07;
    if (FAILED(device->CreateBlendState(&bd, &g_premul_blend)))
    {
        log_line("nameplate_overlay_pipeline_failed stage=premul_blend");
        return false;
    }

    // 2026-12-25（FFX 帧生成独立 UI）：RGBA 同步预乘覆盖，用于写入空的 SDR 独立 UI RT（后续 2D UI over 覆盖）。
    D3D11_BLEND_DESC pr {};
    pr.RenderTarget[0].BlendEnable = TRUE;
    pr.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    pr.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    pr.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    pr.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    pr.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    pr.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    pr.RenderTarget[0].RenderTargetWriteMask = 0x0F;
    if (FAILED(device->CreateBlendState(&pr, &g_premul_rgba_blend)))
    {
        log_line("nameplate_overlay_pipeline_failed stage=premul_rgba_blend");
        return false;
    }

    // 2026-12-25（FFX 帧生成独立 UI）：DstOver 垫入已有 2D UI 预乘层的 HDR10 独立 UI RT（2D UI 压住名牌）。
    D3D11_BLEND_DESC do_bs {};
    do_bs.RenderTarget[0].BlendEnable = TRUE;
    do_bs.RenderTarget[0].SrcBlend = D3D11_BLEND_INV_DEST_ALPHA;
    do_bs.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
    do_bs.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    do_bs.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_INV_DEST_ALPHA;
    do_bs.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    do_bs.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    do_bs.RenderTarget[0].RenderTargetWriteMask = 0x0F;
    if (FAILED(device->CreateBlendState(&do_bs, &g_dst_over_blend)))
    {
        log_line("nameplate_overlay_pipeline_failed stage=dst_over_blend");
        return false;
    }

    // 分流累积态：把 ColorRT 上的 SRC_ALPHA 混合改写为「记录预乘颜色 + 累积覆盖度」。
    D3D11_BLEND_DESC acc {};
    acc.RenderTarget[0].BlendEnable = TRUE;
    acc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    acc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    acc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    acc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    acc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    acc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    acc.RenderTarget[0].RenderTargetWriteMask = 0x0F;
    if (FAILED(device->CreateBlendState(&acc, &g_accum_blend)))
    {
        log_line("nameplate_overlay_pipeline_failed stage=accum_blend");
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dsd {};
    dsd.DepthEnable = FALSE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    dsd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    dsd.StencilEnable = FALSE;
    if (FAILED(device->CreateDepthStencilState(&dsd, &g_depth_disabled_dss)))
    {
        log_line("nameplate_overlay_pipeline_failed stage=dss");
        return false;
    }

    D3D11_RASTERIZER_DESC rd {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    rd.ScissorEnable = FALSE;
    if (FAILED(device->CreateRasterizerState(&rd, &g_no_cull_rs)))
    {
        log_line("nameplate_overlay_pipeline_failed stage=rs");
        return false;
    }

    D3D11_BUFFER_DESC cbd {};
    cbd.ByteWidth = 16;
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = 0;
    if (FAILED(device->CreateBuffer(&cbd, nullptr, g_jitter_cb.GetAddressOf())) || !g_jitter_cb)
    {
        log_line("nameplate_overlay_pipeline_failed stage=jitter_cb");
        return false;
    }

    g_pipe_ready = true;
    return true;
}

ComPtr<ID3D11RenderTargetView> get_or_create_output_rtv_locked(ID3D11Device *device,
                                                              ID3D11Texture2D *output_tex)
{
    if (device == nullptr || output_tex == nullptr)
        return nullptr;
    D3D11_TEXTURE2D_DESC desc {};
    output_tex->GetDesc(&desc);
    for (std::uint32_t i = 0; i < k_output_rtv_cache_capacity; ++i)
    {
        OutputRtvEntry &entry = g_output_rtvs[i];
        if (entry.tex == output_tex && entry.width == desc.Width &&
            entry.height == desc.Height && entry.format == desc.Format && entry.rtv)
        {
            return entry.rtv;
        }
    }
    D3D11_RENDER_TARGET_VIEW_DESC rtv_desc {};
    rtv_desc.Format = rtv_format_for_texture(desc);
    rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11RenderTargetView> rtv;
    const HRESULT hr = device->CreateRenderTargetView(output_tex, &rtv_desc, &rtv);
    if (FAILED(hr) || !rtv)
    {
        log_line("nameplate_overlay_rtv_failed fmt=" +
                 std::to_string(static_cast<int>(desc.Format)) +
                 " hr=" + std::to_string(static_cast<long>(hr)));
        return nullptr;
    }
    OutputRtvEntry &slot = g_output_rtvs[g_output_rtv_cursor];
    slot.tex = output_tex;
    slot.width = desc.Width;
    slot.height = desc.Height;
    slot.format = desc.Format;
    slot.rtv = rtv;
    g_output_rtv_cursor = (g_output_rtv_cursor + 1) % k_output_rtv_cache_capacity;
    return rtv;
}

struct SlotAcquire
{
    std::uint32_t index = 0;
    ID3D11RenderTargetView *rtv = nullptr;
    ID3D11ShaderResourceView *srv = nullptr;
    std::uint32_t display_w = 0;
    std::uint32_t display_h = 0;
    ID3D11RenderTargetView *hires_rtv = nullptr;
    ID3D11ShaderResourceView *hires_srv = nullptr;
    bool need_clear = false;
    bool hires_need_clear = false;
};

SlotAcquire acquire_slot_locked(ID3D11Device *device,
                                std::uint64_t color_key,
                                std::uint32_t width,
                                std::uint32_t height,
                                std::uint32_t display_w,
                                std::uint32_t display_h)
{
    SlotAcquire out {};
    const ID3D11Texture2D *key_ptr = reinterpret_cast<ID3D11Texture2D *>(color_key);

    // 1) 同 color_key 的活跃槽（同帧多笔名牌 draw 共用同一 OverlayRT）
    std::uint32_t chosen = k_overlay_slots;
    for (std::uint32_t i = 0; i < k_overlay_slots; ++i)
    {
        if (g_slots[i].active && !g_slots[i].in_flight &&
            g_slots[i].key_color == key_ptr &&
            g_slots[i].render_w == width && g_slots[i].render_h == height)
        {
            chosen = i;
            break;
        }
    }
    // 2) 同尺寸的空闲槽（保留已建纹理，避免每帧重建）
    if (chosen == k_overlay_slots)
    {
        for (std::uint32_t i = 0; i < k_overlay_slots; ++i)
        {
            if (!g_slots[i].active && !g_slots[i].in_flight &&
                g_slots[i].texture &&
                g_slots[i].render_w == width && g_slots[i].render_h == height)
            {
                chosen = i;
                break;
            }
        }
    }
    // 3) 彻底空闲槽
    if (chosen == k_overlay_slots)
    {
        for (std::uint32_t i = 0; i < k_overlay_slots; ++i)
        {
            if (!g_slots[i].active && !g_slots[i].in_flight && !g_slots[i].texture)
            {
                chosen = i;
                break;
            }
        }
    }
    // 4) 淘汰最老的未 in_flight 槽
    if (chosen == k_overlay_slots)
    {
        std::uint32_t oldest = k_overlay_slots;
        for (std::uint32_t i = 0; i < k_overlay_slots; ++i)
        {
            if (g_slots[i].in_flight)
                continue;
            if (oldest == k_overlay_slots || g_slots[i].frame_tag < g_slots[oldest].frame_tag)
                oldest = i;
        }
        if (oldest == k_overlay_slots)
            return out; // 4 槽全在异步合成途中：本帧放弃分流（fail-open）
        chosen = oldest;
        g_slots[chosen] = OverlaySlot {};
    }

    OverlaySlot &slot = g_slots[chosen];
    const bool size_match = (slot.render_w == width && slot.render_h == height);
    if (!size_match || !slot.texture || !slot.rtv || !slot.srv)
    {
        slot = OverlaySlot {};
        D3D11_TEXTURE2D_DESC td {};
        td.Width = width;
        td.Height = height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &slot.texture)) || !slot.texture)
        {
            slot = OverlaySlot {};
            return out;
        }
        if (FAILED(device->CreateRenderTargetView(slot.texture.Get(), nullptr, &slot.rtv)) || !slot.rtv)
        {
            slot = OverlaySlot {};
            return out;
        }
        if (FAILED(device->CreateShaderResourceView(slot.texture.Get(), nullptr, &slot.srv)) || !slot.srv)
        {
            slot = OverlaySlot {};
            return out;
        }
        slot.render_w = width;
        slot.render_h = height;
    }
    // 2026-12-18（4K 原生清晰渲染）：按需建 display-size 副本（仅当 hires 开启且 display > render）。
    const bool want_hires = g_hires_enabled.load(std::memory_order_relaxed) &&
                            display_w > 0 && display_h > 0 &&
                            (display_w > width || display_h > height);
    if (want_hires)
    {
        const bool hires_size_match = (slot.display_w == display_w && slot.display_h == display_h);
        if (!hires_size_match || !slot.hires_texture || !slot.hires_rtv || !slot.hires_srv)
        {
            slot.hires_texture.Reset();
            slot.hires_rtv.Reset();
            slot.hires_srv.Reset();
            D3D11_TEXTURE2D_DESC td {};
            td.Width = display_w;
            td.Height = display_h;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            if (SUCCEEDED(device->CreateTexture2D(&td, nullptr, &slot.hires_texture)) &&
                slot.hires_texture &&
                SUCCEEDED(device->CreateRenderTargetView(slot.hires_texture.Get(), nullptr, &slot.hires_rtv)) &&
                slot.hires_rtv &&
                SUCCEEDED(device->CreateShaderResourceView(slot.hires_texture.Get(), nullptr, &slot.hires_srv)) &&
                slot.hires_srv)
            {
                slot.display_w = display_w;
                slot.display_h = display_h;
            }
            else
            {
                slot.hires_texture.Reset();
                slot.hires_rtv.Reset();
                slot.hires_srv.Reset();
                slot.display_w = 0;
                slot.display_h = 0;
            }
        }
    }
    slot.key_color = const_cast<ID3D11Texture2D *>(key_ptr);
    slot.active = true;
    slot.in_flight = false;
    slot.frame_tag = g_next_frame_tag++;
    out.index = chosen;
    out.rtv = slot.rtv.Get();
    out.srv = slot.srv.Get();
    out.display_w = display_w;
    out.display_h = display_h;
    out.hires_rtv = want_hires ? slot.hires_rtv.Get() : nullptr;
    out.hires_srv = want_hires ? slot.hires_srv.Get() : nullptr;
    out.need_clear = !slot.cleared_this_frame;
    if (out.need_clear)
    {
        // 2026-12-30（Issue #45）：新帧首次占用槽位时清除残留 jitter；put_back 复用时不进此分支。
        slot.jitter_valid = false;
        slot.jitter_x = 0.0f;
        slot.jitter_y = 0.0f;
        slot.jitter_render_w = 0;
        slot.jitter_render_h = 0;
    }
    slot.cleared_this_frame = true;
    out.hires_need_clear = (out.hires_rtv != nullptr) && !slot.hires_cleared_this_frame;
    if (out.hires_rtv != nullptr)
        slot.hires_cleared_this_frame = true;
    return out;
}

} // namespace

void configure(bool enabled,
               OriginalOmSetRenderTargetsFn orig_om_set_rt,
               OriginalDrawFn orig_draw,
               LogFn log_fn)
{
    std::lock_guard lock(g_ov_mutex);
    g_orig_om_set_rt = orig_om_set_rt;
    g_orig_draw = orig_draw;
    g_log_fn = log_fn;
    g_enabled.store(enabled, std::memory_order_relaxed);
    g_configured.store(true, std::memory_order_release);
}

void set_enabled(bool enabled)
{
    g_enabled.store(enabled, std::memory_order_relaxed);
}

void set_hires_enabled(bool enabled)
{
    g_hires_enabled.store(enabled, std::memory_order_relaxed);
}

bool hires_enabled()
{
    return g_hires_enabled.load(std::memory_order_relaxed);
}

bool enabled()
{
    return is_enabled_fast();
}

void shutdown_on_detach()
{
    g_detached.store(true, std::memory_order_relaxed);
    g_enabled.store(false, std::memory_order_relaxed);
    g_bound_fsr_color.store(0, std::memory_order_relaxed);
    g_fast_fsr_rtv.store(0, std::memory_order_release);
    g_blend_is_nameplate_candidate.store(false, std::memory_order_relaxed);
    // 2026-12-24（Fix #10B）：loader-lock 安全，仅 Detach 全局 D3D11 ComPtr（零 Release / 零锁）。
    for (OverlaySlot &s : g_slots)
    {
        (void)s.texture.Detach();
        (void)s.rtv.Detach();
        (void)s.srv.Detach();
        (void)s.hires_texture.Detach();
        (void)s.hires_rtv.Detach();
        (void)s.hires_srv.Detach();
    }
    for (OutputRtvEntry &e : g_output_rtvs)
        (void)e.rtv.Detach();
    (void)g_fullscreen_vs.Detach();
    (void)g_fullscreen_yflip_vs.Detach();
    (void)g_composite_ps.Detach();
    (void)g_composite_ps_srgb.Detach();
    (void)g_composite_hires_ps.Detach();
    (void)g_composite_hires_ps_srgb.Detach();
    (void)g_linear_clamp_sampler.Detach();
    (void)g_premul_blend.Detach();
    (void)g_premul_rgba_blend.Detach();
    (void)g_dst_over_blend.Detach();
    (void)g_accum_blend.Detach();
    (void)g_depth_disabled_dss.Detach();
    (void)g_no_cull_rs.Detach();
    (void)g_jitter_cb.Detach();
}

void note_fsr_color_texture(ID3D11Texture2D *color_tex,
                            std::uint32_t render_w,
                            std::uint32_t render_h,
                            std::uint32_t display_w,
                            std::uint32_t display_h)
{
    if (color_tex == nullptr || render_w == 0 || render_h == 0)
        return;
    const std::uint32_t count =
        std::min<std::uint32_t>(g_fsr_color_count.load(std::memory_order_acquire),
                                k_fsr_color_table_capacity);
    for (std::uint32_t i = 0; i < count; ++i)
    {
        if (g_fsr_colors[i].texture.load(std::memory_order_acquire) == color_tex)
        {
            g_fsr_colors[i].width.store(render_w, std::memory_order_relaxed);
            g_fsr_colors[i].height.store(render_h, std::memory_order_relaxed);
            g_fsr_colors[i].display_width.store(display_w, std::memory_order_relaxed);
            g_fsr_colors[i].display_height.store(display_h, std::memory_order_relaxed);
            return;
        }
    }
    clear_fast_rtv_cache();
    const std::uint32_t slot =
        g_fsr_color_count.fetch_add(1, std::memory_order_acq_rel) % k_fsr_color_table_capacity;
    g_fsr_colors[slot].texture.store(color_tex, std::memory_order_release);
    g_fsr_colors[slot].width.store(render_w, std::memory_order_relaxed);
    g_fsr_colors[slot].height.store(render_h, std::memory_order_relaxed);
    g_fsr_colors[slot].display_width.store(display_w, std::memory_order_relaxed);
    g_fsr_colors[slot].display_height.store(display_h, std::memory_order_relaxed);
}

void on_om_set_blend_state(ID3D11BlendState *blend_state)
{
    if (!is_enabled_fast())
        return;
    g_blend_hook_seen.store(true, std::memory_order_release);
    if (blend_state == nullptr)
    {
        g_blend_is_nameplate_candidate.store(false, std::memory_order_relaxed);
        return;
    }
    const std::uintptr_t ptr = reinterpret_cast<std::uintptr_t>(blend_state);
    for (const FastBsSlot &slot : g_fast_bs_slots)
    {
        if (slot.ptr.load(std::memory_order_acquire) == ptr)
        {
            g_blend_is_nameplate_candidate.store(
                slot.match.load(std::memory_order_relaxed) != 0, std::memory_order_relaxed);
            return;
        }
    }
    D3D11_BLEND_DESC bd {};
    blend_state->GetDesc(&bd);
    const D3D11_RENDER_TARGET_BLEND_DESC &rtb = bd.RenderTarget[0];
    const bool match = (rtb.BlendEnable != FALSE &&
                        rtb.SrcBlend == D3D11_BLEND_SRC_ALPHA &&
                        rtb.DestBlend == D3D11_BLEND_INV_SRC_ALPHA &&
                        rtb.BlendOp == D3D11_BLEND_OP_ADD);
    FastBsSlot &dst =
        g_fast_bs_slots[g_fast_bs_cursor.fetch_add(1, std::memory_order_relaxed) % k_fast_bs_cap];
    dst.ptr.store(0, std::memory_order_release);
    dst.match.store(match ? 1u : 0u, std::memory_order_relaxed);
    dst.ptr.store(ptr, std::memory_order_release);
    g_blend_is_nameplate_candidate.store(match, std::memory_order_relaxed);
}

void on_om_set_render_targets(UINT count, ID3D11RenderTargetView *const *rtvs,
                              ID3D11DepthStencilView *dsv)
{
    if (!is_enabled_fast())
        return;
    if (count == static_cast<UINT>(-1))
        return;
    // 2026-12-20：先无锁快速排除 MRT / 空 DSV（无深度后处理/阴影图等），
    // 避免每次非 FSR 绑定也取 g_ov_mutex 并污染 g_bound_fsr_color。
    if (count != 1 || dsv == nullptr || rtvs == nullptr || rtvs[0] == nullptr ||
        g_fsr_color_count.load(std::memory_order_acquire) == 0)
    {
        g_bound_fsr_color.store(0, std::memory_order_relaxed);
        return;
    }
    const std::uintptr_t rtv_bits = reinterpret_cast<std::uintptr_t>(rtvs[0]);
    if (rtv_bits == g_fast_fsr_rtv.load(std::memory_order_acquire))
    {
        g_bound_fsr_color.store(g_fast_fsr_tex.load(std::memory_order_relaxed),
                                std::memory_order_relaxed);
        return;
    }
    for (const std::atomic<std::uintptr_t> &slot : g_fast_non_fsr_rtvs)
    {
        if (slot.load(std::memory_order_relaxed) == rtv_bits)
        {
            g_bound_fsr_color.store(0, std::memory_order_relaxed);
            return;
        }
    }
    std::lock_guard lock(g_ov_mutex);
    const std::uint64_t tex_key = resolve_rtv_texture_locked(rtvs[0]);
    std::uint32_t w = 0, h = 0;
    if (tex_key != 0 && lookup_fsr_color(tex_key, w, h))
    {
        g_fast_fsr_tex.store(tex_key, std::memory_order_relaxed);
        g_fast_fsr_rtv.store(rtv_bits, std::memory_order_release);
        g_bound_fsr_color.store(tex_key, std::memory_order_relaxed);
    }
    else
    {
        if (tex_key != 0)
        {
            const std::uint32_t idx =
                g_fast_non_fsr_cursor.fetch_add(1, std::memory_order_relaxed) %
                static_cast<std::uint32_t>(k_fast_non_fsr_rtv_cap);
            g_fast_non_fsr_rtvs[idx].store(rtv_bits, std::memory_order_relaxed);
        }
        g_bound_fsr_color.store(0, std::memory_order_relaxed);
    }
}

std::uint64_t bound_fsr_color()
{
    if (!is_enabled_fast())
        return 0;
    const std::uint64_t color = g_bound_fsr_color.load(std::memory_order_relaxed);
    if (color == 0)
        return 0;
    if (g_blend_hook_seen.load(std::memory_order_acquire) &&
        !g_blend_is_nameplate_candidate.load(std::memory_order_relaxed))
        return 0;
    return color;
}

bool try_redirect_draw(ID3D11DeviceContext *context,
                       std::uint64_t bound_color_key,
                       void (*execute_draw)(void *user),
                       void *user)
{
    if (!is_enabled_fast() || context == nullptr || execute_draw == nullptr ||
        bound_color_key == 0 || g_orig_om_set_rt == nullptr || g_orig_draw == nullptr)
    {
        return false;
    }

    ID3D11BlendState *orig_blend = nullptr;
    FLOAT orig_blend_factor[4] {};
    UINT orig_sample_mask = 0;
    ID3D11DepthStencilState *orig_dss = nullptr;
    UINT orig_stencil_ref = 0;
    ID3D11RenderTargetView *cur_rtvs[4] = { nullptr, nullptr, nullptr, nullptr };
    ID3D11DepthStencilView *cur_dsv = nullptr;

    bool redirect_ok = false;
    bool need_clear = false;
    ID3D11RenderTargetView *overlay_rtv = nullptr;
    ID3D11RenderTargetView *hires_rtv = nullptr;
    bool hires_need_clear = false;
    std::uint32_t cached_rw = 0, cached_rh = 0, cached_dw = 0, cached_dh = 0;

    do
    {
        // 2026-12-20：先查 Blend / DSS（2 次 GetDesc，无 AddRef 泄漏风险外的复杂查询），
        // 不满足即早退，不执行 OMGetRenderTargets(4) + GetResource + QueryInterface。
        context->OMGetBlendState(&orig_blend, orig_blend_factor, &orig_sample_mask);
        if (orig_blend == nullptr)
            break;
        D3D11_BLEND_DESC bd {};
        orig_blend->GetDesc(&bd);
        const D3D11_RENDER_TARGET_BLEND_DESC &rtb = bd.RenderTarget[0];
        if (!rtb.BlendEnable ||
            rtb.SrcBlend != D3D11_BLEND_SRC_ALPHA ||
            rtb.DestBlend != D3D11_BLEND_INV_SRC_ALPHA ||
            rtb.BlendOp != D3D11_BLEND_OP_ADD)
            break;

        context->OMGetDepthStencilState(&orig_dss, &orig_stencil_ref);
        if (orig_dss == nullptr)
            break;
        D3D11_DEPTH_STENCIL_DESC dsd {};
        orig_dss->GetDesc(&dsd);
        if (dsd.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO)
            break;

        context->OMGetRenderTargets(4, cur_rtvs, &cur_dsv);
        if (cur_rtvs[0] == nullptr || cur_dsv == nullptr)
            break;
        if (cur_rtvs[1] != nullptr || cur_rtvs[2] != nullptr || cur_rtvs[3] != nullptr)
            break;

        // RTV 地址复用防呆校验：虽然 on_om_set_render_targets 维护了 bound_fsr_color，
        // 但 RTV 对象可能被销毁并在同地址重建为另一个纹理，这里复核一次实际底层纹理指针。
        {
            ID3D11Resource *res = nullptr;
            cur_rtvs[0]->GetResource(&res);
            std::uint64_t actual_tex_key = 0;
            if (res != nullptr)
            {
                ID3D11Texture2D *tex = nullptr;
                if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D),
                                                  reinterpret_cast<void **>(&tex))) && tex != nullptr)
                {
                    actual_tex_key = reinterpret_cast<std::uint64_t>(tex);
                    tex->Release();
                }
                res->Release();
            }
            if (actual_tex_key != bound_color_key)
            {
                // 缓存已过期：把 g_bound_fsr_color 与快缓存清 0（本帧后续不再走此快路），fail-open。
                g_bound_fsr_color.store(0, std::memory_order_relaxed);
                g_fast_fsr_rtv.store(0, std::memory_order_release);
                break;
            }
        }

        ID3D11Device *device = nullptr;
        context->GetDevice(&device);
        if (device == nullptr)
            break;

        {
            std::lock_guard lock(g_ov_mutex);
            if (g_device != nullptr && g_device != device)
                reset_device_dependent_locked();
            g_device = device;

            if (!ensure_pipeline_locked(device))
            {
                device->Release();
                break;
            }
            if (!lookup_fsr_color_ex(bound_color_key, cached_rw, cached_rh, cached_dw, cached_dh) ||
                !g_accum_blend)
            {
                device->Release();
                break;
            }
            SlotAcquire acquired = acquire_slot_locked(device, bound_color_key, cached_rw, cached_rh,
                                                       cached_dw, cached_dh);
            if (acquired.rtv != nullptr && acquired.index < k_overlay_slots)
                g_slots[acquired.index].hires_used = (acquired.hires_rtv != nullptr);
            device->Release();
            if (acquired.rtv == nullptr)
                break;
            overlay_rtv = acquired.rtv;
            overlay_rtv->AddRef();
            need_clear = acquired.need_clear;
            if (acquired.hires_rtv != nullptr)
            {
                hires_rtv = acquired.hires_rtv;
                hires_rtv->AddRef();
                hires_need_clear = acquired.hires_need_clear;
            }
            redirect_ok = true;
        }
    } while (false);

    if (!redirect_ok)
    {
        if (orig_blend != nullptr)
            orig_blend->Release();
        if (orig_dss != nullptr)
            orig_dss->Release();
        for (std::size_t i = 0; i < 4; ++i)
        {
            if (cur_rtvs[i] != nullptr)
                cur_rtvs[i]->Release();
        }
        if (cur_dsv != nullptr)
            cur_dsv->Release();
        return false;
    }

    if (need_clear)
    {
        const FLOAT clear_color[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        context->ClearRenderTargetView(overlay_rtv, clear_color);
    }
    if (hires_rtv != nullptr && hires_need_clear)
    {
        const FLOAT clear_color[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        context->ClearRenderTargetView(hires_rtv, clear_color);
    }

    // Pass 1（render-size 硬件遮挡掩膜）：替换 RTV[0] 为 OverlayRT，保留原 DSV + 原 DSS + 原 RS + 原 Viewport，
    // 得到经原版硬件 Depth/Stencil 遮挡剔除后的 render-size 预乘 alpha 掩膜。
    g_orig_om_set_rt(context, 1, &overlay_rtv, cur_dsv);
    context->OMSetBlendState(g_accum_blend.Get(), nullptr, 0xFFFFFFFFu);

    execute_draw(user);

    // Pass 2（display-size 原生锐利渲染）：将同一 draw 按动态缩放视口重绘到 hires_rtv，
    // 关闭深度/模板测试与背面剔除（遮挡与裁剪由 Pass 1 掩膜在合成阶段决定），
    // 随后再按原状态还原，确保合成输出既 display 原生清晰又不破硬件遮挡。
    if (hires_rtv != nullptr)
    {
        // 2026-12-20：复用上方 orig_dss/orig_stencil_ref 与 cached_rw/rh/dw/dh，不再重复查询
        // OMGetDepthStencilState 与 lookup_fsr_color_ex。
        ID3D11RasterizerState *hires_saved_rs = nullptr;
        context->RSGetState(&hires_saved_rs);
        UINT hires_vp_count = 1;
        D3D11_VIEWPORT hires_saved_vp {};
        context->RSGetViewports(&hires_vp_count, &hires_saved_vp);

        // 查找对应 display 尺寸（沿用已登记值，与 mask 的 render 尺寸成等比）
        const float scale_x = (cached_rw > 0) ? (static_cast<float>(cached_dw) / static_cast<float>(cached_rw)) : 1.0f;
        const float scale_y = (cached_rh > 0) ? (static_cast<float>(cached_dh) / static_cast<float>(cached_rh)) : 1.0f;
        D3D11_VIEWPORT hires_vp = hires_saved_vp;
        if (hires_vp_count == 0)
        {
            hires_vp = D3D11_VIEWPORT { 0.0f, 0.0f, static_cast<FLOAT>(cached_dw), static_cast<FLOAT>(cached_dh), 0.0f, 1.0f };
        }
        else
        {
            hires_vp.TopLeftX *= scale_x;
            hires_vp.TopLeftY *= scale_y;
            hires_vp.Width *= scale_x;
            hires_vp.Height *= scale_y;
        }

        g_orig_om_set_rt(context, 1, &hires_rtv, nullptr);
        context->OMSetDepthStencilState(g_depth_disabled_dss.Get(), 0);
        context->RSSetState(g_no_cull_rs.Get());
        context->RSSetViewports(1, &hires_vp);
        context->OMSetBlendState(g_accum_blend.Get(), nullptr, 0xFFFFFFFFu);

        execute_draw(user);

        if (hires_vp_count != 0)
            context->RSSetViewports(1, &hires_saved_vp);
        else
            context->RSSetViewports(0, nullptr);
        context->RSSetState(hires_saved_rs);
        context->OMSetDepthStencilState(orig_dss, orig_stencil_ref);
        if (hires_saved_rs != nullptr)
            hires_saved_rs->Release();
    }

    // 还原原 RTV[0] + 原 BlendState
    g_orig_om_set_rt(context, 1, cur_rtvs, cur_dsv);
    context->OMSetBlendState(orig_blend, orig_blend_factor, orig_sample_mask);

    if (orig_dss != nullptr)
        orig_dss->Release();
    if (orig_blend != nullptr)
        orig_blend->Release();
    if (hires_rtv != nullptr)
        hires_rtv->Release();
    if (overlay_rtv != nullptr)
        overlay_rtv->Release();
    for (std::size_t i = 0; i < 4; ++i)
    {
        if (cur_rtvs[i] != nullptr)
            cur_rtvs[i]->Release();
    }
    if (cur_dsv != nullptr)
        cur_dsv->Release();

    const std::uint64_t count = g_redirect_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count <= 8 || (count % 1024) == 0)
    {
        log_line("nameplate_overlay_redirect count=" + std::to_string(count) +
                 " color=" + hex_u64(bound_color_key));
    }
    return true;
}

std::uint32_t take_pending_token(ID3D11Texture2D *color_tex)
{
    if (!is_enabled_fast() || color_tex == nullptr)
        return 0;
    std::lock_guard lock(g_ov_mutex);
    for (std::uint32_t i = 0; i < k_overlay_slots; ++i)
    {
        OverlaySlot &slot = g_slots[i];
        if (slot.active && !slot.in_flight && slot.key_color == color_tex &&
            slot.rtv && slot.srv)
        {
            slot.active = false;
            slot.in_flight = true;
            slot.cleared_this_frame = false;
            slot.hires_cleared_this_frame = false;
            slot.key_color = nullptr;
            return i + 1;
        }
    }
    return 0;
}

void put_back_token(ID3D11Texture2D *color_tex, std::uint32_t token)
{
    if (token == 0 || token > k_overlay_slots || color_tex == nullptr)
        return;
    std::lock_guard lock(g_ov_mutex);
    const std::uint32_t idx = token - 1;
    OverlaySlot &slot = g_slots[idx];
    if (slot.in_flight && slot.rtv && slot.srv)
    {
        slot.key_color = color_tex;
        slot.active = true;
        slot.in_flight = false;
        slot.cleared_this_frame = true; // 已经画过，不再清零
        slot.hires_cleared_this_frame = true;
        // 2026-12-31（Issue #45）：刻意保留 jitter_valid、jitter_x/y 与 jitter_render_w/h，供回退路径合成复用。
    }
}

void set_token_jitter(std::uint32_t token,
                      float jitter_x,
                      float jitter_y,
                      std::uint32_t render_w,
                      std::uint32_t render_h)
{
    if (token == 0 || token > k_overlay_slots)
        return;
    std::lock_guard lock(g_ov_mutex);
    OverlaySlot &slot = g_slots[token - 1];
    if (!slot.in_flight)
        return;
    slot.jitter_x = jitter_x;
    slot.jitter_y = jitter_y;
    slot.jitter_render_w = render_w;
    slot.jitter_render_h = render_h;
    slot.jitter_valid = true;
}

static void composite_to_rtv_impl(ID3D11DeviceContext *context,
                                  ID3D11Texture2D *output_tex,
                                  ID3D11RenderTargetView *explicit_rtv,
                                  std::uint32_t target_w,
                                  std::uint32_t target_h,
                                  bool target_is_srgb,
                                  bool y_flip,
                                  bool dst_over,
                                  std::uint32_t token)
{
    if (token == 0 || token > k_overlay_slots || context == nullptr)
        return;
    if (output_tex == nullptr && explicit_rtv == nullptr)
        return;

    const std::uint32_t slot_index = token - 1;
    ComPtr<ID3D11ShaderResourceView> overlay_srv;
    ComPtr<ID3D11ShaderResourceView> hires_srv;
    std::uint32_t render_w = 0, render_h = 0;
    std::uint32_t display_w = 0, display_h = 0;
    bool slot_jitter_valid = false;
    float slot_jx = 0.0f;
    float slot_jy = 0.0f;
    std::uint32_t slot_jrw = 0;
    std::uint32_t slot_jrh = 0;
    ComPtr<ID3D11Buffer> jitter_cb;
    bool use_hires = false;
    ID3D11Device *device = nullptr;
    ComPtr<ID3D11RenderTargetView> out_rtv;

    {
        std::lock_guard lock(g_ov_mutex);
        if (!is_enabled_fast())
        {
            reset_slot_state_locked(g_slots[slot_index]);
            return;
        }
        OverlaySlot &slot = g_slots[slot_index];
        overlay_srv = slot.srv;
        hires_srv = slot.hires_srv;
        use_hires = slot.hires_used && hires_srv != nullptr;
        render_w = slot.render_w;
        render_h = slot.render_h;
        display_w = slot.display_w;
        display_h = slot.display_h;
        slot_jitter_valid = slot.jitter_valid;
        slot_jx = slot.jitter_x;
        slot_jy = slot.jitter_y;
        slot_jrw = slot.jitter_render_w;
        slot_jrh = slot.jitter_render_h;
        // 先检查设备一致性再归还槽位
        context->GetDevice(&device);
        if (device == nullptr)
        {
            reset_slot_state_locked(slot);
            return;
        }
        if (g_device != nullptr && g_device != device)
            reset_device_dependent_locked();
        g_device = device;
        const bool ready = ensure_pipeline_locked(device) && g_pipe_ready;
        if (ready)
            jitter_cb = g_jitter_cb;
        if (!ready || !overlay_srv || !jitter_cb || (use_hires && !g_composite_hires_ps) ||
            (target_is_srgb && !g_composite_ps_srgb) ||
            (use_hires && target_is_srgb && !g_composite_hires_ps_srgb))
        {
            reset_slot_state_locked(slot);
            device->Release();
            return;
        }
        // 只复位状态字段，保留已分配的 texture/rtv/srv/hires 供下帧零分配复用。
        reset_slot_state_locked(slot);
        if (output_tex != nullptr)
            out_rtv = get_or_create_output_rtv_locked(device, output_tex);
    }
    device->Release();

    ID3D11RenderTargetView *target_rtv = explicit_rtv != nullptr ? explicit_rtv : out_rtv.Get();
    if (target_rtv == nullptr)
        return;

    // 2026-12-30（Issue #45）：仅在 VS cbuffer b0 施加反抖动 UV 偏移。
    const std::uint32_t jrw = (slot_jrw > 0) ? slot_jrw : render_w;
    const std::uint32_t jrh = (slot_jrh > 0) ? slot_jrh : render_h;
    float du = 0.0f;
    float dv = 0.0f;
    bool unjit_applied = false;
    // 2026-12-30（Issue #45）：实机 E2（4K 2x + HiRes，5 态符号对照）确认 +jitter/render_size 唯一完全静止。
    // 2026-12-31（Issue #45）：仅当本槽位已通过 set_token_jitter 绑定有效 jitter 时才施加反偏移。
    if (slot_jitter_valid && jrw > 0 && jrh > 0 &&
        std::isfinite(slot_jx) && std::isfinite(slot_jy))
    {
        du = slot_jx / static_cast<float>(jrw);
        dv = slot_jy / static_cast<float>(jrh);
        unjit_applied = true;
    }
    const float cb_data[4] = { du, dv, 0.0f, 0.0f };

    // 保存完整 D3D11 管线状态
    ID3D11RenderTargetView *saved_rtvs[4] = { nullptr, nullptr, nullptr, nullptr };
    ID3D11DepthStencilView *saved_dsv = nullptr;
    context->OMGetRenderTargets(4, saved_rtvs, &saved_dsv);

    ID3D11BlendState *saved_blend = nullptr;
    FLOAT saved_blend_factor[4] {};
    UINT saved_sample_mask = 0;
    context->OMGetBlendState(&saved_blend, saved_blend_factor, &saved_sample_mask);

    ID3D11DepthStencilState *saved_dss = nullptr;
    UINT saved_stencil_ref = 0;
    context->OMGetDepthStencilState(&saved_dss, &saved_stencil_ref);

    ID3D11RasterizerState *saved_rs = nullptr;
    context->RSGetState(&saved_rs);

    UINT vp_count = 1;
    D3D11_VIEWPORT saved_vp {};
    context->RSGetViewports(&vp_count, &saved_vp);

    ID3D11VertexShader *saved_vs = nullptr;
    context->VSGetShader(&saved_vs, nullptr, nullptr);
    ID3D11Buffer *saved_vs_cb0 = nullptr;
    context->VSGetConstantBuffers(0, 1, &saved_vs_cb0);
    ID3D11PixelShader *saved_ps = nullptr;
    context->PSGetShader(&saved_ps, nullptr, nullptr);
    ID3D11GeometryShader *saved_gs = nullptr;
    context->GSGetShader(&saved_gs, nullptr, nullptr);
    ID3D11HullShader *saved_hs = nullptr;
    context->HSGetShader(&saved_hs, nullptr, nullptr);
    ID3D11DomainShader *saved_ds = nullptr;
    context->DSGetShader(&saved_ds, nullptr, nullptr);

    ID3D11ShaderResourceView *saved_srvs[2] = { nullptr, nullptr };
    context->PSGetShaderResources(0, 2, saved_srvs);
    ID3D11SamplerState *saved_samp0 = nullptr;
    context->PSGetSamplers(0, 1, &saved_samp0);
    ID3D11InputLayout *saved_il = nullptr;
    context->IAGetInputLayout(&saved_il);
    D3D11_PRIMITIVE_TOPOLOGY saved_topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    context->IAGetPrimitiveTopology(&saved_topology);

    D3D11_VIEWPORT out_vp {};
    if (explicit_rtv != nullptr && target_w > 0 && target_h > 0)
    {
        out_vp.Width = static_cast<FLOAT>(target_w);
        out_vp.Height = static_cast<FLOAT>(target_h);
    }
    else
    {
        D3D11_TEXTURE2D_DESC out_desc {};
        output_tex->GetDesc(&out_desc);
        out_vp.Width = static_cast<FLOAT>(out_desc.Width);
        out_vp.Height = static_cast<FLOAT>(out_desc.Height);
    }
    out_vp.MinDepth = 0.0f;
    out_vp.MaxDepth = 1.0f;

    ID3D11ShaderResourceView *overlay_view = overlay_srv.Get();
    ID3D11ShaderResourceView *hires_view = hires_srv.Get();
    ID3D11SamplerState *sampler = g_linear_clamp_sampler.Get();
    g_orig_om_set_rt(context, 1, &target_rtv, nullptr);
    context->RSSetViewports(1, &out_vp);
    context->RSSetState(g_no_cull_rs.Get());
    context->OMSetDepthStencilState(g_depth_disabled_dss.Get(), 0);
    ID3D11BlendState *blend = nullptr;
    if (explicit_rtv != nullptr)
        blend = dst_over ? g_dst_over_blend.Get() : g_premul_rgba_blend.Get();
    else
        blend = g_premul_blend.Get();
    context->OMSetBlendState(blend, nullptr, 0xFFFFFFFFu);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->GSSetShader(nullptr, nullptr, 0);
    context->HSSetShader(nullptr, nullptr, 0);
    context->DSSetShader(nullptr, nullptr, 0);
    context->VSSetShader((y_flip ? g_fullscreen_yflip_vs.Get() : g_fullscreen_vs.Get()), nullptr, 0);
    context->UpdateSubresource(jitter_cb.Get(), 0, nullptr, cb_data, 0, 0);
    ID3D11Buffer *vs_cb0 = jitter_cb.Get();
    context->VSSetConstantBuffers(0, 1, &vs_cb0);
    if (use_hires)
    {
        ID3D11ShaderResourceView *bound_srvs[2] = { hires_view, overlay_view };
        context->PSSetShader(
            (target_is_srgb ? g_composite_hires_ps_srgb.Get() : g_composite_hires_ps.Get()),
            nullptr, 0);
        context->PSSetShaderResources(0, 2, bound_srvs);
    }
    else
    {
        context->PSSetShader(
            (target_is_srgb ? g_composite_ps_srgb.Get() : g_composite_ps.Get()),
            nullptr, 0);
        context->PSSetShaderResources(0, 1, &overlay_view);
    }
    context->PSSetSamplers(0, 1, &sampler);

    g_orig_draw(context, 3, 0);

    context->PSSetSamplers(0, 1, &saved_samp0);
    context->PSSetShaderResources(0, 2, saved_srvs);
    context->PSSetShader(saved_ps, nullptr, 0);
    context->VSSetConstantBuffers(0, 1, &saved_vs_cb0);
    context->VSSetShader(saved_vs, nullptr, 0);
    context->DSSetShader(saved_ds, nullptr, 0);
    context->HSSetShader(saved_hs, nullptr, 0);
    context->GSSetShader(saved_gs, nullptr, 0);
    context->IASetPrimitiveTopology(saved_topology);
    context->IASetInputLayout(saved_il);
    context->OMSetBlendState(saved_blend, saved_blend_factor, saved_sample_mask);
    context->OMSetDepthStencilState(saved_dss, saved_stencil_ref);
    context->RSSetState(saved_rs);
    context->RSSetViewports(vp_count, &saved_vp);
    g_orig_om_set_rt(context, 4, saved_rtvs, saved_dsv);

    if (saved_il) saved_il->Release();
    if (saved_samp0) saved_samp0->Release();
    if (saved_srvs[0]) saved_srvs[0]->Release();
    if (saved_srvs[1]) saved_srvs[1]->Release();
    if (saved_ds) saved_ds->Release();
    if (saved_hs) saved_hs->Release();
    if (saved_gs) saved_gs->Release();
    if (saved_ps) saved_ps->Release();
    if (saved_vs_cb0) saved_vs_cb0->Release();
    if (saved_vs) saved_vs->Release();
    if (saved_rs) saved_rs->Release();
    if (saved_dss) saved_dss->Release();
    if (saved_blend) saved_blend->Release();
    for (std::size_t i = 0; i < 4; ++i)
    {
        if (saved_rtvs[i]) saved_rtvs[i]->Release();
    }
    if (saved_dsv) saved_dsv->Release();

    if (explicit_rtv != nullptr)
    {
        const std::uint64_t count = g_fg_ui_composite_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count <= 8 || (count % 1024) == 0)
        {
            log_line("nameplate_overlay_fg_ui count=" + std::to_string(count) +
                     " hires=" + (use_hires ? "1" : "0") +
                     " dst_over=" + (dst_over ? "1" : "0") +
                     " srgb=" + (target_is_srgb ? "1" : "0") +
                     " yflip=" + (y_flip ? "1" : "0") +
                     " size=" + std::to_string(target_w > 0 ? target_w : static_cast<std::uint32_t>(out_vp.Width)) +
                     "x" + std::to_string(target_h > 0 ? target_h : static_cast<std::uint32_t>(out_vp.Height)) +
                     " token=" + std::to_string(token) +
                     " unjit=" + std::string(unjit_applied ? "1" : "0"));
        }
    }
    else
    {
        const std::uint64_t count = g_composite_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count <= 8 || (count % 1024) == 0)
        {
            log_line("nameplate_overlay_active count=" + std::to_string(count) +
                     " output=" + hex_u64(reinterpret_cast<std::uint64_t>(output_tex)) +
                     " render=" + std::to_string(render_w) + "x" + std::to_string(render_h) +
                     " display=" + std::to_string(display_w) + "x" + std::to_string(display_h) +
                     " hires=" + (use_hires ? "1" : "0") +
                     " token=" + std::to_string(token) +
                     " unjit=" + std::string(unjit_applied ? "1" : "0"));
        }
    }
}

void composite_and_release(ID3D11DeviceContext *context, ID3D11Texture2D *output_tex, std::uint32_t token)
{
    if (token == 0 || token > k_overlay_slots || context == nullptr || output_tex == nullptr)
        return;
    composite_to_rtv_impl(context, output_tex, nullptr, 0, 0, false, false, false, token);
}

void composite_to_ui_rtv_and_release(ID3D11DeviceContext *context,
                                     ID3D11RenderTargetView *ui_rtv,
                                     std::uint32_t ui_width,
                                     std::uint32_t ui_height,
                                     bool target_is_srgb,
                                     bool y_flip,
                                     bool dst_over,
                                     std::uint32_t token)
{
    if (token == 0 || token > k_overlay_slots || context == nullptr || ui_rtv == nullptr)
        return;
    composite_to_rtv_impl(context, nullptr, ui_rtv, ui_width, ui_height,
                          target_is_srgb, y_flip, dst_over, token);
}

void discard_token(std::uint32_t token)
{
    if (token == 0 || token > k_overlay_slots)
        return;
    std::lock_guard lock(g_ov_mutex);
    // 只复位状态字段，保留已分配的 texture/rtv/srv/hires 供下帧零分配复用。
    reset_slot_state_locked(g_slots[token - 1]);
}

void poll_diag_toggle_hotkey()
{
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    if (!g_configured.load(std::memory_order_acquire))
        return;
    const bool down = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    if (down && !g_diag_hotkey_prev)
    {
        const bool now = !g_enabled.load(std::memory_order_relaxed);
        g_enabled.store(now, std::memory_order_relaxed);
        log_line(std::string("nameplate_overlay_toggle active=") + (now ? "1" : "0"));
    }
    g_diag_hotkey_prev = down;

    // 2026-12-18（display 原生 vs render-size 双线性 A/B）：F10 实时切换 hires 清晰渲染模式。
    const bool hires_down = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
    if (hires_down && !g_diag_hires_hotkey_prev)
    {
        const bool now = !g_hires_enabled.load(std::memory_order_relaxed);
        g_hires_enabled.store(now, std::memory_order_relaxed);
        log_line(std::string("nameplate_overlay_hires_toggle active=") + (now ? "1" : "0"));
    }
    g_diag_hires_hotkey_prev = hires_down;
#endif
}

} // namespace nameplate_overlay
