// ============================================================================
// BridgeOsd.cpp — 基于 Dear ImGui 的轻量化内置 OSD 叠加层（仿 OptiScaler v10）
//
// 2026-12-25（v2 重构）：
//   · Dear ImGui 核心 + 定制 D3D11 渲染后端（支持 SDR / *_SRGB / HDR10 ST.2084 PQ /
//     FFX 帧生成独立 UI 通道预乘 Alpha），绕过 Bridge 自身 D3D11 钩子零递归；
//   · 独立 ImGuiContext（每次进出保存/恢复 GetCurrentContext），不写 imgui.ini；
//   · 按 Insert 呼出/关闭（WndProc + 进程前台 PID 轮询双路径 + 防抖去重），不吞 Insert
//     以与 OptiScaler 保持同步；
//   · 未注入 OptiScaler 时居中、解除 ClipCursor 并拦截鼠标消息与鼠标 Raw Input（WM_INPUT）
//     防止游戏镜头跟随转动，由 ImGui 绘制光标，Esc 吞键关闭；
//   · 已注入 OptiScaler 时右侧避让、复用 OptiScaler 光标、仅在面板内拦截鼠标；
//   · 3 页精简布局：实时控制（全热改）/ 启动配置（顶部统一标注重启生效）/ 性能监控，
//     保存 INI 仅写入相对基线发生变化的键，保留 UTF-8 中文注释且不动用户其他高级键。
// ============================================================================

#include "BridgeOsd.h"

#include "third_party/imgui/imgui.h"
#include "third_party/imgui/imgui_impl_win32.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace bridge_osd
{

using bridge_osd_logic::EditableConfig;
using bridge_osd_logic::FpsCorner;
using bridge_osd_logic::FpsTracker;
using bridge_osd_logic::IniEdit;
using bridge_osd_logic::Language;
using bridge_osd_logic::Rect;
using bridge_osd_logic::RuntimeSnapshot;
using bridge_osd_logic::build_ini_edits;
using bridge_osd_logic::compute_auto_scale;
using bridge_osd_logic::compute_initial_panel_rect;
using bridge_osd_logic::has_any_changes;
using bridge_osd_logic::has_restart_changes;
using bridge_osd_logic::resolve_fps_corner;
using bridge_osd_logic::should_poll_closed_hotkey;
using bridge_osd_logic::update_ini_text;
using Microsoft::WRL::ComPtr;

namespace
{

constexpr int k_hotkey_vk = VK_INSERT;
constexpr double k_toggle_debounce_ms = 180.0;

// ---- 无锁原子快标志（热路径关闭态零锁早退）----
std::atomic_bool g_enabled_fast { false };
std::atomic_bool g_detached { false };
std::atomic_bool g_menu_visible { false };
std::atomic_bool g_show_fps { false };
std::atomic_bool g_optiscaler_present { false };
std::atomic_bool g_want_capture_mouse { false };
std::atomic_bool g_cursor_unclipped { false };

// 2026-12-27（PCL Ping 握手）：由 NgxDlssG / NgxReflex 注入 statsWindowMessage / Ping 消息与无锁回调；
// 仅在 WndProc 中做原子读并直调，零锁、零分配、零 Streamline/NVAPI 调用。
std::atomic<UINT> g_pcl_ping_msg { 0u };
std::atomic<void (*)() noexcept> g_pcl_ping_cb { nullptr };
// 2027-01-01（PCL Ping 写侧串行化）：仅用于 set_pcl_ping_observer / clear_pcl_ping_observer_if；
// osd_wndproc 与 shutdown_on_detach 保持 100% 无锁，绝不获取此锁。
std::mutex g_pcl_ping_ctl_mutex;

// ---- 受 g_mutex 保护的状态 ----
// 2026-12-25（Fix 0xC000041D）：必须用 recursive_mutex。
// ImGui_ImplWin32_WndProcHandler 在鼠标按下/松开时会调 ::SetCapture / ::ReleaseCapture，
// Windows 会在同线程同步重入 osd_wndproc(WM_CAPTURECHANGED)；非递归 std::mutex 会抛出
// std::system_error(resource_deadlock_would_occur) 并穿透 WndProc 触发 0xC000041D 崩溃。
std::recursive_mutex g_mutex;
std::wstring g_ini_path;
EditableConfig g_cfg {};
EditableConfig g_applied_cfg {}; // 当前已点击「应用」生效的运行期快照
EditableConfig g_saved_cfg {};   // 上次加载或保存到磁盘的基线，用于差异化保存与“未保存”提示
Callbacks g_cb {};
RuntimeSnapshot g_rt {};
Language g_lang = Language::Zh;

HWND g_hwnd = nullptr;
HWND g_imgui_hwnd = nullptr;
std::atomic<WNDPROC> g_orig_wndproc { nullptr };
bool g_subclassed = false;
std::atomic<HWND> g_subclassed_hwnd { nullptr };
std::atomic<std::uint64_t> g_closed_hotkey_last_poll_ms { 0u };

ImGuiContext *g_imgui_ctx = nullptr;
bool g_need_initial_place = true;
bool g_need_fps_place = true;
int g_last_fps_corner_placed = -1;
float g_panel_scale = 1.0f;
float g_font_scale_built = 0.0f;
std::uint32_t g_last_dw = 0;
std::uint32_t g_last_dh = 0;
Rect g_last_panel_rect {};
Rect g_last_fps_rect {};

std::atomic_bool g_hotkey_prev { false };
double g_last_toggle_ms = -1000.0;
std::uint64_t g_qpc_freq = 0;
std::uint64_t g_last_qpc = 0;
FpsTracker g_fps;

std::string g_save_msg;
bool g_save_msg_ok = true;
double g_save_msg_until = 0.0;
std::uint64_t g_save_count = 0;

// ---- 定制 D3D11 ImGui 渲染资源 ----
ID3D11Device *g_device = nullptr;
bool g_pipe_attempted = false;
bool g_pipe_ready = false;
ComPtr<ID3D11VertexShader> g_vs;
ComPtr<ID3D11PixelShader> g_ps;
ComPtr<ID3D11InputLayout> g_il;
ComPtr<ID3D11Buffer> g_vs_cb;
ComPtr<ID3D11Buffer> g_ps_cb;
ComPtr<ID3D11Buffer> g_vb;
ComPtr<ID3D11Buffer> g_ib;
int g_vb_cap = 0;
int g_ib_cap = 0;
ComPtr<ID3D11BlendState> g_blend_sdr;         // SRC_ALPHA / INV_SRC_ALPHA, RGB mask
ComPtr<ID3D11BlendState> g_blend_premul_rgba; // ONE / INV_SRC_ALPHA, RGBA mask (独立 UI 通道)
ComPtr<ID3D11RasterizerState> g_rs;
ComPtr<ID3D11DepthStencilState> g_dss;
ComPtr<ID3D11SamplerState> g_font_sampler;
ComPtr<ID3D11Texture2D> g_font_tex;
ComPtr<ID3D11ShaderResourceView> g_font_srv;
// 2026-12-25（Perf）：缓存后缓冲 RTV，避免 FPS 浮窗开启时每帧 CreateRenderTargetView/Release；
// 交换链 ResizeBuffers 前经 on_swapchain_resize() 释放，不阻塞 Resize。
ID3D11Texture2D *g_cached_rtv_tex = nullptr;
bool g_cached_rtv_srgb = false;
ComPtr<ID3D11RenderTargetView> g_cached_rtv;

double g_last_rt_query_ms = -1000.0;
double g_last_fps_ui_ms = -1000.0;
double g_ui_fps_now = 0.0;
double g_ui_fps_base = 0.0;
double g_ui_fps_avg = 0.0;
double g_ui_fps_1pct = 0.0;
double g_ui_ft_now = 0.0;
double g_ui_ft_avg = 0.0;
float g_ui_up_now = 0.0f;
float g_ui_up_avg = 0.0f;
std::uint32_t g_ui_fg_mult = 1u;

struct VsConstBuffer
{
    float mvp[4][4];
};

struct PsConstBuffer
{
    float is_hdr10_pq;
    float target_is_srgb;
    float premul_out;
    float hdr_white_nits;
};

constexpr const char *k_imgui_vs_hlsl = R"(
cbuffer vertexBuffer : register(b0)
{
    float4x4 ProjectionMatrix;
};
struct VS_INPUT
{
    float2 pos : POSITION;
    float4 col : COLOR0;
    float2 uv  : TEXCOORD0;
};
struct PS_INPUT
{
    float4 pos : SV_POSITION;
    float4 col : COLOR0;
    float2 uv  : TEXCOORD0;
};
PS_INPUT main(VS_INPUT input)
{
    PS_INPUT output;
    output.pos = mul(ProjectionMatrix, float4(input.pos.xy, 0.0f, 1.0f));
    output.col = input.col;
    output.uv  = input.uv;
    return output;
}
)";

// 支持 SDR / *_SRGB 目标 / HDR10 ST.2084 PQ（BT.2020 + 203 nits 白点）/ 独立 UI 预乘 Alpha。
constexpr const char *k_imgui_ps_hlsl = R"(
cbuffer psParams : register(b1)
{
    float g_hdr10_pq;
    float g_target_srgb;
    float g_premul_out;
    float g_white_nits;
};
Texture2D texture0 : register(t0);
SamplerState sampler0 : register(s0);

struct PS_INPUT
{
    float4 pos : SV_POSITION;
    float4 col : COLOR0;
    float2 uv  : TEXCOORD0;
};

float3 srgb_to_linear(float3 c)
{
    float3 lo = c / 12.92f;
    float3 hi = pow(max((c + 0.055f) / 1.055f, 0.0f), 2.4f);
    return lerp(lo, hi, step(0.04045f, c));
}

float3 rec709_to_bt2020(float3 c)
{
    const float3x3 m = float3x3(
        0.6274040f, 0.3292820f, 0.0433136f,
        0.0690970f, 0.9195400f, 0.0113612f,
        0.0163916f, 0.0880132f, 0.8955950f);
    return max(mul(m, c), 0.0f);
}

float3 linear_to_pq(float3 L)
{
    const float m1 = 0.1593017578125f;
    const float m2 = 78.84375f;
    const float c1 = 0.8359375f;
    const float c2 = 18.8515625f;
    const float c3 = 18.6875f;
    float3 Lm1 = pow(max(L, 0.0f), m1);
    return pow(saturate((c1 + c2 * Lm1) / (1.0f + c3 * Lm1)), m2);
}

float4 main(PS_INPUT input) : SV_Target
{
    float4 out_col = input.col * texture0.Sample(sampler0, input.uv);
    float3 rgb = out_col.rgb;
    float a = out_col.a;
    if (g_hdr10_pq > 0.5f)
    {
        float3 lin709 = srgb_to_linear(saturate(rgb));
        float3 lin2020 = rec709_to_bt2020(lin709) * (g_white_nits / 10000.0f);
        rgb = linear_to_pq(lin2020);
    }
    else if (g_target_srgb > 0.5f)
    {
        rgb = srgb_to_linear(saturate(rgb));
    }
    if (g_premul_out > 0.5f)
        return float4(rgb * a, a);
    return float4(rgb, a);
}
)";

// ---- 基础工具 ----

void log_line(const std::string &line)
{
    if (g_cb.log_fn != nullptr)
        g_cb.log_fn(line);
}

double now_ms() noexcept
{
    if (g_qpc_freq == 0)
    {
        LARGE_INTEGER f {};
        QueryPerformanceFrequency(&f);
        g_qpc_freq = static_cast<std::uint64_t>(std::max<LONGLONG>(1, f.QuadPart));
    }
    LARGE_INTEGER c {};
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * 1000.0 / static_cast<double>(g_qpc_freq);
}

const char *tr(const char *zh, const char *en) noexcept
{
    return (g_lang == Language::Zh) ? zh : en;
}

bool is_game_foreground(HWND hwnd) noexcept
{
    const HWND fg = GetForegroundWindow();
    if (fg == nullptr)
        return false;
    if (hwnd != nullptr)
    {
        if (fg == hwnd || fg == GetAncestor(hwnd, GA_ROOT))
            return true;
    }
    DWORD fg_pid = 0;
    GetWindowThreadProcessId(fg, &fg_pid);
    return fg_pid == GetCurrentProcessId();
}

// 2026-12-26（OptiScaler v10.0.1 OptiInput 共存点击修复）：
// OptiScaler 打开菜单时通过 Detours Hook user32!GetAsyncKeyState 与 user32!GetCursorPos
// 屏蔽游戏输入，误将同进程的 BridgeOsd 轮询一并拦死（导致 OptiScaler 窗口存在时整个 Bridge OSD
// 无法点击，仅单独关闭 OptiScaler 后才恢复）。优先走 win32u!NtUserGetAsyncKeyState 与
// GetCursorInfo（不经过 user32 Detours）读取真实键鼠状态，仅用于本 OSD 面板交互。
SHORT read_async_key_state_raw(int vk) noexcept
{
    using PfnNtUserGetAsyncKeyState = SHORT(WINAPI *)(int);
    static const PfnNtUserGetAsyncKeyState pfn = []() -> PfnNtUserGetAsyncKeyState
    {
        HMODULE mod = GetModuleHandleW(L"win32u.dll");
        if (mod == nullptr)
            mod = LoadLibraryW(L"win32u.dll");
        return mod != nullptr
                   ? reinterpret_cast<PfnNtUserGetAsyncKeyState>(
                         GetProcAddress(mod, "NtUserGetAsyncKeyState"))
                   : nullptr;
    }();
    if (pfn != nullptr)
        return pfn(vk);
    return GetAsyncKeyState(vk);
}

bool read_cursor_pos_raw(POINT *pt) noexcept
{
    if (pt == nullptr)
        return false;
    CURSORINFO ci {};
    ci.cbSize = sizeof(ci);
    if (GetCursorInfo(&ci) != FALSE)
    {
        *pt = ci.ptScreenPos;
        return true;
    }
    return GetCursorPos(pt) != FALSE;
}

std::string wide_to_utf8(const std::wstring &w)
{
    if (w.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                        out.data(), n, nullptr, nullptr);
    return out;
}

struct ScopedImGuiContext
{
    ImGuiContext *prev = nullptr;
    explicit ScopedImGuiContext(ImGuiContext *ctx) noexcept
    {
        prev = ImGui::GetCurrentContext();
        ImGui::SetCurrentContext(ctx);
    }
    ~ScopedImGuiContext() noexcept
    {
        ImGui::SetCurrentContext(prev);
    }
};

// ---- D3D11 资源与字体图集 ----

void detach_d3d_on_exit() noexcept
{
    g_pipe_ready = false;
    g_pipe_attempted = false;
    (void)g_vs.Detach();
    (void)g_ps.Detach();
    (void)g_il.Detach();
    (void)g_vs_cb.Detach();
    (void)g_ps_cb.Detach();
    (void)g_vb.Detach();
    (void)g_ib.Detach();
    (void)g_blend_sdr.Detach();
    (void)g_blend_premul_rgba.Detach();
    (void)g_rs.Detach();
    (void)g_dss.Detach();
    (void)g_font_sampler.Detach();
    (void)g_font_tex.Detach();
    (void)g_font_srv.Detach();
    (void)g_cached_rtv.Detach();
    g_cached_rtv_tex = nullptr;
    g_vb_cap = 0;
    g_ib_cap = 0;
    g_device = nullptr;
}

void release_d3d_resources() noexcept
{
    g_pipe_ready = false;
    g_pipe_attempted = false;
    g_vs.Reset();
    g_ps.Reset();
    g_il.Reset();
    g_vs_cb.Reset();
    g_ps_cb.Reset();
    g_vb.Reset();
    g_ib.Reset();
    g_blend_sdr.Reset();
    g_blend_premul_rgba.Reset();
    g_rs.Reset();
    g_dss.Reset();
    g_font_sampler.Reset();
    g_font_tex.Reset();
    g_font_srv.Reset();
    g_cached_rtv.Reset();
    g_cached_rtv_tex = nullptr;
    g_vb_cap = 0;
    g_ib_cap = 0;
    g_device = nullptr;
}

bool upload_font_atlas_locked(ID3D11Device *device, float scale)
{
    if (device == nullptr || g_imgui_ctx == nullptr)
        return false;

    ImGuiIO &io = ImGui::GetIO();
    io.Fonts->Clear();

    const float px_size = std::clamp(std::round(16.0f * scale), 13.0f, 30.0f);
    ImFontConfig fc {};
    fc.OversampleH = 2;
    fc.OversampleV = 2;
    fc.PixelSnapH = true;

    // 简体常用汉字 + CJK/全角标点 + 本面板全部 UI 用字（补齐 Common 缺失的 帧/叠/拖/牌/蒙/避/浮/「」等），
    // 确保零 '?' 缺字同时保持 <20ms 构建与极小显存占用。
    ImVector<ImWchar> ranges;
    ImFontGlyphRangesBuilder builder;
    builder.AddRanges(io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
    static constexpr ImWchar k_cjk_punct[] = { 0x3000, 0x303F, 0xFF00, 0xFFEF, 0 };
    builder.AddRanges(k_cjk_punct);
    builder.AddText(
        "→×·—（）「」『』【】"
        "超分帧生成后端自动默认跟随推荐旧版驱动内置插件包当前运行中目录来源模型版本"
        "非线性输入限帧不限名牌防拖影分流原生高清蒙版运动矢量强度性能曲线常驻浮窗精简"
        "左上右上左下右下低延迟模式开启关闭透明抖动修复日志等级错误调试追踪"
        "启用停用应用保存到配置文件路径无法读取失败被占用已生效部分需重启游戏"
        "未检测到居中右侧避让共存环境信息显卡色彩管线呼出未应用待确认改动锁"
        "均帧时间其他设置独立通道倍率热切换立即"
        "暂退让匹配手重切跨换挂链归属并仍更需改保上采样紧凑单行锁定不透明度更新间隔毫秒复位"
        "直派发绕过半节拍零残留通接管调整请内细项下卡支持所选或初始化生效"
        "预设覆盖渲染重组标准质量轻量高性能开销通过为"
        "异步计算队列原版目标动态锐化最高兼容稳定探测回退显刷率"
        "减轻区域重影画面清晰且佳取消勾选将显式混合"
        "™使在板跳以免冲突此软件首转移背压待降低实时采终出触发");
    builder.BuildRanges(&ranges);

    wchar_t win_dir[MAX_PATH] {};
    const UINT wlen = GetWindowsDirectoryW(win_dir, MAX_PATH);
    bool font_loaded = false;
    if (wlen > 0 && wlen < MAX_PATH - 32)
    {
        const std::wstring base = std::wstring(win_dir, wlen) + L"\\Fonts\\";
        static const wchar_t *k_candidates[] = {
            L"msyh.ttc",
            L"msyh.ttf",
            L"simhei.ttf",
            L"segoeui.ttf",
        };
        for (const wchar_t *fname : k_candidates)
        {
            const std::wstring full = base + fname;
            if (GetFileAttributesW(full.c_str()) != INVALID_FILE_ATTRIBUTES)
            {
                const std::string utf8_path = wide_to_utf8(full);
                if (!utf8_path.empty() &&
                    io.Fonts->AddFontFromFileTTF(utf8_path.c_str(), px_size, &fc, ranges.Data) != nullptr)
                {
                    font_loaded = true;
                    break;
                }
            }
        }
    }
    if (!font_loaded)
        io.Fonts->AddFontDefault();

    unsigned char *pixels = nullptr;
    int tex_w = 0, tex_h = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &tex_w, &tex_h);
    if (pixels == nullptr || tex_w <= 0 || tex_h <= 0)
        return false;

    g_font_srv.Reset();
    g_font_tex.Reset();

    D3D11_TEXTURE2D_DESC td {};
    td.Width = static_cast<UINT>(tex_w);
    td.Height = static_cast<UINT>(tex_h);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init {};
    init.pSysMem = pixels;
    init.SysMemPitch = static_cast<UINT>(tex_w * 4);

    if (FAILED(device->CreateTexture2D(&td, &init, &g_font_tex)) || !g_font_tex)
        return false;

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd {};
    srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd.Texture2D.MipLevels = 1;
    if (FAILED(device->CreateShaderResourceView(g_font_tex.Get(), &srvd, &g_font_srv)) || !g_font_srv)
        return false;

    io.Fonts->SetTexID(reinterpret_cast<ImTextureID>(g_font_srv.Get()));
    g_font_scale_built = scale;
    return true;
}

void apply_optiscaler_v10_style(float scale) noexcept
{
    ImGuiStyle style {};
    ImGui::StyleColorsDark(&style);

    style.WindowRounding = 2.0f;
    style.ChildRounding = 2.0f;
    style.FrameRounding = 2.0f;
    style.PopupRounding = 2.0f;
    style.ScrollbarRounding = 2.0f;
    style.GrabRounding = 2.0f;
    style.TabRounding = 2.0f;

    style.WindowBorderSize = 1.0f;
    style.ChildBorderSize = 1.0f;
    style.FrameBorderSize = 0.0f;
    style.WindowPadding = ImVec2(10.0f, 10.0f);
    style.FramePadding = ImVec2(7.0f, 4.0f);
    style.ItemSpacing = ImVec2(8.0f, 6.0f);
    style.ItemInnerSpacing = ImVec2(6.0f, 4.0f);
    style.ScrollbarSize = 11.0f;

    // 主菜单恢复 OptiScaler v10 默认暗黑高对比风格；性能浮窗背景在 build_fps_window_locked 中独立控制。
    ImVec4 *c = style.Colors;
    c[ImGuiCol_Text]                 = ImVec4(0.95f, 0.96f, 0.98f, 1.00f);
    c[ImGuiCol_TextDisabled]         = ImVec4(0.62f, 0.66f, 0.72f, 1.00f);
    c[ImGuiCol_WindowBg]             = ImVec4(0.00f, 0.00f, 0.00f, 0.93f); // OptiScaler v10 默认黑底 0.93
    c[ImGuiCol_ChildBg]              = ImVec4(0.06f, 0.07f, 0.09f, 0.86f);
    c[ImGuiCol_PopupBg]              = ImVec4(0.04f, 0.05f, 0.07f, 0.96f);
    c[ImGuiCol_Border]               = ImVec4(1.00f, 1.00f, 1.00f, 0.14f);
    c[ImGuiCol_FrameBg]              = ImVec4(0.12f, 0.14f, 0.18f, 0.92f);
    c[ImGuiCol_FrameBgHovered]       = ImVec4(0.18f, 0.22f, 0.28f, 0.96f);
    c[ImGuiCol_FrameBgActive]        = ImVec4(0.00f, 0.40f, 0.77f, 0.95f); // OptiScaler 强调蓝 #0066C4
    c[ImGuiCol_TitleBg]              = ImVec4(0.04f, 0.05f, 0.07f, 0.98f);
    c[ImGuiCol_TitleBgActive]        = ImVec4(0.06f, 0.08f, 0.11f, 0.98f);
    c[ImGuiCol_TitleBgCollapsed]     = ImVec4(0.04f, 0.05f, 0.07f, 0.85f);
    c[ImGuiCol_ScrollbarBg]          = ImVec4(0.03f, 0.04f, 0.05f, 0.65f);
    c[ImGuiCol_ScrollbarGrab]        = ImVec4(0.24f, 0.28f, 0.34f, 0.90f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.00f, 0.40f, 0.77f, 0.85f);
    c[ImGuiCol_ScrollbarGrabActive]  = ImVec4(0.00f, 0.40f, 0.77f, 1.00f);
    c[ImGuiCol_CheckMark]            = ImVec4(0.24f, 0.68f, 1.00f, 1.00f);
    c[ImGuiCol_SliderGrab]           = ImVec4(0.00f, 0.40f, 0.77f, 1.00f);
    c[ImGuiCol_SliderGrabActive]     = ImVec4(0.16f, 0.56f, 0.94f, 1.00f);
    c[ImGuiCol_Button]               = ImVec4(0.14f, 0.17f, 0.22f, 0.95f);
    c[ImGuiCol_ButtonHovered]        = ImVec4(0.00f, 0.40f, 0.77f, 1.00f);
    c[ImGuiCol_ButtonActive]         = ImVec4(0.00f, 0.31f, 0.62f, 1.00f);
    c[ImGuiCol_Header]               = ImVec4(0.00f, 0.40f, 0.77f, 0.52f);
    c[ImGuiCol_HeaderHovered]        = ImVec4(0.00f, 0.40f, 0.77f, 0.82f);
    c[ImGuiCol_HeaderActive]         = ImVec4(0.00f, 0.40f, 0.77f, 1.00f);
    c[ImGuiCol_Separator]            = ImVec4(1.00f, 1.00f, 1.00f, 0.12f);
    c[ImGuiCol_Tab]                  = ImVec4(0.09f, 0.11f, 0.15f, 0.95f);
    c[ImGuiCol_TabHovered]           = ImVec4(0.00f, 0.40f, 0.77f, 0.85f);
    c[ImGuiCol_TabSelected]          = ImVec4(0.00f, 0.40f, 0.77f, 1.00f);
    c[ImGuiCol_TabDimmed]            = ImVec4(0.07f, 0.09f, 0.12f, 0.90f);
    c[ImGuiCol_TabDimmedSelected]    = ImVec4(0.00f, 0.32f, 0.62f, 1.00f);
    c[ImGuiCol_PlotLines]            = ImVec4(0.00f, 1.00f, 0.00f, 0.95f);
    c[ImGuiCol_PlotLinesHovered]     = ImVec4(0.40f, 1.00f, 0.40f, 1.00f);
    c[ImGuiCol_ResizeGrip]           = ImVec4(0.00f, 0.40f, 0.77f, 0.35f);
    c[ImGuiCol_ResizeGripHovered]    = ImVec4(0.00f, 0.40f, 0.77f, 0.75f);
    c[ImGuiCol_ResizeGripActive]     = ImVec4(0.00f, 0.40f, 0.77f, 1.00f);

    style.ScaleAllSizes(scale);
    ImGui::GetStyle() = style;
}

bool ensure_pipeline_locked(ID3D11Device *device, float scale)
{
    if (device == nullptr)
        return false;
    if (g_device != nullptr && g_device != device)
        release_d3d_resources();
    g_device = device;

    if (g_pipe_attempted)
    {
        if (g_pipe_ready && std::fabs(scale - g_font_scale_built) > 0.12f)
        {
            upload_font_atlas_locked(device, scale);
            apply_optiscaler_v10_style(scale);
        }
        return g_pipe_ready;
    }
    g_pipe_attempted = true;

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    if (FAILED(D3DCompile(k_imgui_vs_hlsl, std::strlen(k_imgui_vs_hlsl), "osd_imgui_vs",
                          nullptr, nullptr, "main", "vs_4_0", 0, 0, &vs_blob, nullptr)) || !vs_blob)
    {
        log_line("bridge_osd pipeline_failed stage=vs");
        return false;
    }
    if (FAILED(D3DCompile(k_imgui_ps_hlsl, std::strlen(k_imgui_ps_hlsl), "osd_imgui_ps",
                          nullptr, nullptr, "main", "ps_4_0", 0, 0, &ps_blob, nullptr)) || !ps_blob)
    {
        log_line("bridge_osd pipeline_failed stage=ps");
        return false;
    }
    if (FAILED(device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                          nullptr, &g_vs)) || !g_vs)
        return false;
    if (FAILED(device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(),
                                         nullptr, &g_ps)) || !g_ps)
        return false;

    const D3D11_INPUT_ELEMENT_DESC elems[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,   0, static_cast<UINT>(offsetof(ImDrawVert, pos)), D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,   0, static_cast<UINT>(offsetof(ImDrawVert, uv)),  D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR",    0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, static_cast<UINT>(offsetof(ImDrawVert, col)), D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    if (FAILED(device->CreateInputLayout(elems, 3, vs_blob->GetBufferPointer(),
                                         vs_blob->GetBufferSize(), &g_il)) || !g_il)
        return false;

    D3D11_BUFFER_DESC cbd {};
    cbd.ByteWidth = sizeof(VsConstBuffer);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&cbd, nullptr, &g_vs_cb)) || !g_vs_cb)
        return false;

    cbd.ByteWidth = sizeof(PsConstBuffer);
    if (FAILED(device->CreateBuffer(&cbd, nullptr, &g_ps_cb)) || !g_ps_cb)
        return false;

    // 常规后缓冲混合：直通 Alpha，写 RGB 不破坏后缓冲 Alpha
    {
        D3D11_BLEND_DESC bd {};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED |
                                                   D3D11_COLOR_WRITE_ENABLE_GREEN |
                                                   D3D11_COLOR_WRITE_ENABLE_BLUE;
        if (FAILED(device->CreateBlendState(&bd, &g_blend_sdr)) || !g_blend_sdr)
            return false;
    }
    // 独立 UI 通道混合：预乘 Alpha，全 RGBA 写出供 FFX FG 合成
    {
        D3D11_BLEND_DESC bd {};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(device->CreateBlendState(&bd, &g_blend_premul_rgba)) || !g_blend_premul_rgba)
            return false;
    }

    D3D11_RASTERIZER_DESC rsd {};
    rsd.FillMode = D3D11_FILL_SOLID;
    rsd.CullMode = D3D11_CULL_NONE;
    rsd.ScissorEnable = TRUE;
    rsd.DepthClipEnable = TRUE;
    if (FAILED(device->CreateRasterizerState(&rsd, &g_rs)) || !g_rs)
        return false;

    D3D11_DEPTH_STENCIL_DESC dsd {};
    dsd.DepthEnable = FALSE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dsd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    if (FAILED(device->CreateDepthStencilState(&dsd, &g_dss)) || !g_dss)
        return false;

    D3D11_SAMPLER_DESC sd {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_ALWAYS;
    if (FAILED(device->CreateSamplerState(&sd, &g_font_sampler)) || !g_font_sampler)
        return false;

    if (!upload_font_atlas_locked(device, scale))
    {
        log_line("bridge_osd pipeline_failed stage=font_atlas");
        return false;
    }
    apply_optiscaler_v10_style(scale);
    g_pipe_ready = true;
    log_line("bridge_osd imgui_pipeline_ready");
    return true;
}

void ensure_imgui_context_locked(HWND hwnd)
{
    if (g_imgui_ctx == nullptr)
    {
        g_imgui_ctx = ImGui::CreateContext();
        ScopedImGuiContext sc(g_imgui_ctx);
        ImGuiIO &io = ImGui::GetIO();
        io.IniFilename = nullptr; // 绝不在游戏目录写出 imgui.ini
        io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    }
    if (hwnd != nullptr && g_imgui_hwnd != hwnd)
    {
        ScopedImGuiContext sc(g_imgui_ctx);
        if (g_imgui_hwnd != nullptr)
            ImGui_ImplWin32_Shutdown();
        ImGui_ImplWin32_Init(hwnd);
        g_imgui_hwnd = hwnd;
    }
}

// ---- 配置热应用与保存 ----

void apply_live_cb_locked()
{
    g_show_fps.store(g_cfg.fb_osd_show_fps, std::memory_order_release);
    if (g_cb.apply_live_config != nullptr)
        g_cb.apply_live_config(g_cfg);
}

// 2026-12-27：抽出待生效热切应用逻辑，供「应用」与「保存到 INI」共用，避免仅保存未应用。
void apply_pending_live_changes_locked(bool &out_yielded, bool &out_need_restart_part)
{
    out_need_restart_part = has_restart_changes(
        g_applied_cfg, g_cfg,
        g_rt.upscale_hot_toggleable, g_rt.fg_hot_toggleable, g_rt.fg_is_streamline,
        g_rt.reflex_boost_hot_toggleable, g_rt.fg_is_xefg);
    apply_live_cb_locked();
    // 2026-12-25：立即刷新运行态，若超分/FG 不匹配导致退让，则自动取消勾选并同步 g_applied_cfg
    // （不改动 g_saved_cfg），避免切回原超分后自动恢复帧生成。
    if (g_cb.query_runtime != nullptr)
        g_cb.query_runtime(g_rt);
    if (bridge_osd_logic::should_auto_disable_fg_on_yield(g_cfg.fb_frame_gen,
                                                          g_rt.fg_paused_by_backend))
    {
        g_cfg.fb_frame_gen = false;
        out_yielded = true;
    }
    else
    {
        out_yielded = false;
    }
    g_applied_cfg = g_cfg;
}

void save_config_to_ini_locked(bool did_apply = false, bool yielded = false,
                               bool need_restart_apply = false)
{
    if (g_ini_path.empty())
    {
        g_save_msg = did_apply
                         ? tr("热切项已生效，但未找到配置文件路径",
                              "Live changes applied, but INI path missing")
                         : tr("未找到配置文件路径", "INI path missing");
        g_save_msg_ok = false;
        g_save_msg_until = now_ms() + 3000.0;
        return;
    }

    const std::vector<IniEdit> edits = build_ini_edits(g_cfg, &g_saved_cfg);
    if (edits.empty())
    {
        if (!did_apply)
        {
            g_save_msg = tr("当前无未保存改动", "No unsaved changes");
        }
        else if (yielded)
        {
            g_save_msg = tr("已切换超分并退让关闭帧生成（INI 无需更新）",
                            "Switched upscaler; FG yielded off (INI unchanged)");
        }
        else if (need_restart_apply)
        {
            g_save_msg = tr("热切项已生效（部分需重启，INI 无需更新）",
                            "Live changes applied (some need restart; INI unchanged)");
        }
        else
        {
            g_save_msg = tr("已应用生效（INI 无需更新）", "Applied (INI unchanged)");
        }
        g_save_msg_ok = true;
        g_save_msg_until = now_ms() + (did_apply ? 2600.0 : 2000.0);
        return;
    }

    HANDLE h = CreateFileW(g_ini_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
    {
        g_save_msg = did_apply
                         ? tr("热切项已生效，但无法读取 Dx11FsrBridge.ini",
                              "Live changes applied, but failed to read INI")
                         : tr("无法读取 Dx11FsrBridge.ini", "Failed to read INI");
        g_save_msg_ok = false;
        g_save_msg_until = now_ms() + 3000.0;
        return;
    }
    LARGE_INTEGER sz {};
    GetFileSizeEx(h, &sz);
    std::string src;
    if (sz.QuadPart > 0 && sz.QuadPart < 4 * 1024 * 1024)
    {
        src.resize(static_cast<std::size_t>(sz.QuadPart));
        DWORD read = 0;
        ReadFile(h, src.data(), static_cast<DWORD>(src.size()), &read, nullptr);
        src.resize(read);
    }
    CloseHandle(h);

    const std::string updated = update_ini_text(src, edits);
    HANDLE out = CreateFileW(g_ini_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                             nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out != INVALID_HANDLE_VALUE)
    {
        DWORD written = 0;
        WriteFile(out, updated.data(), static_cast<DWORD>(updated.size()), &written, nullptr);
        CloseHandle(out);
        const bool had_restart = has_restart_changes(
            g_saved_cfg, g_cfg,
            g_rt.upscale_hot_toggleable, g_rt.fg_hot_toggleable, g_rt.fg_is_streamline,
            g_rt.reflex_boost_hot_toggleable, g_rt.fg_is_xefg);
        g_saved_cfg = g_cfg;
        ++g_save_count;
        if (did_apply)
        {
            if (yielded)
            {
                g_save_msg = tr("已切换并退让关闭帧生成，且已保存到 Dx11FsrBridge.ini",
                                "Switched, FG yielded off, and saved to Dx11FsrBridge.ini");
            }
            else if (had_restart)
            {
                g_save_msg = tr("热切项已生效并保存（部分配置需重启游戏生效）",
                                "Live changes applied & saved (restart required for some)");
            }
            else
            {
                g_save_msg = tr("已应用并保存到 Dx11FsrBridge.ini",
                                "Applied and saved to Dx11FsrBridge.ini");
            }
        }
        else
        {
            g_save_msg = had_restart
                             ? tr("已保存（部分配置需重启游戏生效）", "Saved (restart required for Config tab)")
                             : tr("已保存到 Dx11FsrBridge.ini", "Saved to Dx11FsrBridge.ini");
        }
        g_save_msg_ok = true;
        g_save_msg_until = now_ms() + 3200.0;
        log_line("bridge_osd saved count=" + std::to_string(g_save_count) +
                 " edits=" + std::to_string(edits.size()));
    }
    else
    {
        g_save_msg = did_apply
                         ? tr("热切项已生效，但保存失败（文件被占用）",
                              "Live changes applied, but save failed (file locked)")
                         : tr("保存失败（文件被占用）", "Save failed (file locked)");
        g_save_msg_ok = false;
        g_save_msg_until = now_ms() + 3200.0;
    }
}

void set_menu_visible_locked(bool show)
{
    const bool prev = g_menu_visible.exchange(show, std::memory_order_acq_rel);
    if (prev == show)
        return;
    g_last_toggle_ms = now_ms();
    if (show)
    {
        g_optiscaler_present.store(GetModuleHandleW(L"OptiScaler.dll") != nullptr,
                                   std::memory_order_release);
        if (!g_optiscaler_present.load(std::memory_order_acquire))
        {
            ClipCursor(nullptr);
            g_cursor_unclipped.store(true, std::memory_order_release);
        }
    }
    else
    {
        g_want_capture_mouse.store(false, std::memory_order_release);
        g_cursor_unclipped.store(false, std::memory_order_release);
    }
    log_line(std::string("bridge_osd menu=") + (show ? "open" : "closed"));
}

// ---- WndProc 子类化（与游戏 / OptiScaler 共存）----

bool is_mouse_raw_input(LPARAM lp) noexcept
{
    RAWINPUTHEADER hdr {};
    UINT sz = sizeof(hdr);
    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_HEADER, &hdr, &sz, sizeof(hdr)) == sizeof(hdr))
        return hdr.dwType == RIM_TYPEMOUSE;
    return false;
}

thread_local int g_wndproc_depth = 0;

struct ScopedWndProcDepth
{
    ScopedWndProcDepth() noexcept { ++g_wndproc_depth; }
    ~ScopedWndProcDepth() noexcept { --g_wndproc_depth; }
};

LRESULT CALLBACK osd_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    const WNDPROC orig_wp = g_orig_wndproc.load(std::memory_order_acquire);
    auto call_orig = [&]() -> LRESULT {
        return orig_wp != nullptr ? CallWindowProcW(orig_wp, hwnd, msg, wp, lp)
                                  : DefWindowProcW(hwnd, msg, wp, lp);
    };

    // 2026-12-27（DLSS-G PCL Ping 握手）：必须早于 g_enabled_fast 与重入深度早退，
    // 保证 OSD 关闭或同步重入时仍能捕获 NVIDIA 延迟检测消息；检测后无条件透传。
    if (!g_detached.load(std::memory_order_acquire))
    {
        const UINT ping_msg = g_pcl_ping_msg.load(std::memory_order_acquire);
        if (ping_msg != 0u && msg == ping_msg)
        {
            const auto fn = g_pcl_ping_cb.load(std::memory_order_acquire);
            if (fn != nullptr)
                fn();
        }
    }

    if (!g_enabled_fast.load(std::memory_order_acquire) ||
        g_detached.load(std::memory_order_acquire))
        return call_orig();

    // 2026-12-25（Fix 0xC000041D）：同步重入（例如 SetCapture/ReleaseCapture 触发的
    // WM_CAPTURECHANGED）直接透传，避免重入 ImGui；同时兜底 catch(...) 杜绝 C++ 异常穿透 WndProc。
    if (g_wndproc_depth > 0)
        return call_orig();

    try
    {
        ScopedWndProcDepth depth_guard;

        // 1) Insert 按下边沿：切换开关，绝不吞键（保证与 OptiScaler 同步）
        if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && wp == k_hotkey_vk && ((lp & (1LL << 30)) == 0))
        {
            {
                std::lock_guard lock(g_mutex);
                // 2026-12-28：无论防抖是否放行都同步记录按下态，避免按住越过防抖期后被轮询延迟触发。
                g_hotkey_prev.store(true, std::memory_order_release);
                const double now = now_ms();
                if (now - g_last_toggle_ms >= k_toggle_debounce_ms)
                    set_menu_visible_locked(!g_menu_visible.load(std::memory_order_acquire));
            }
            return call_orig();
        }

        if (!g_menu_visible.load(std::memory_order_acquire))
            return call_orig();

        const bool opti = g_optiscaler_present.load(std::memory_order_acquire);

        // 2) 未注入 OptiScaler 时，Esc 关闭面板并吞掉按键（避免同时呼出游戏派蒙菜单）
        if (!opti && msg == WM_KEYDOWN && wp == VK_ESCAPE && ((lp & (1LL << 30)) == 0))
        {
            std::lock_guard lock(g_mutex);
            set_menu_visible_locked(false);
            return 0;
        }

        // 3) 喂给 ImGui（仅短时持锁，绝不跨 CallWindowProcW 持锁）
        bool inside_panel = g_want_capture_mouse.load(std::memory_order_acquire);
        {
            std::lock_guard lock(g_mutex);
            if (g_imgui_ctx != nullptr)
            {
                ScopedImGuiContext sc(g_imgui_ctx);
                ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
                const ImGuiIO &io = ImGui::GetIO();
                if (io.WantCaptureMouse)
                    inside_panel = true;
            }
        }

        // 4) 已注入 OptiScaler：仅拦截落在我方面板内的鼠标操作，其余全部放行给 OptiScaler / 游戏
        if (opti)
        {
            if (inside_panel)
            {
                switch (msg)
                {
                case WM_LBUTTONDOWN:
                case WM_LBUTTONUP:
                case WM_LBUTTONDBLCLK:
                case WM_RBUTTONDOWN:
                case WM_RBUTTONUP:
                case WM_RBUTTONDBLCLK:
                case WM_MBUTTONDOWN:
                case WM_MBUTTONUP:
                case WM_MOUSEWHEEL:
                case WM_MOUSEHWHEEL:
                    return 0;
                default:
                    break;
                }
            }
            return call_orig();
        }

        // 5) 未注入 OptiScaler：拦截游戏鼠标与鼠标 Raw Input（阻止背后镜头转动），由 ImGui 渲染光标
        switch (msg)
        {
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT)
            {
                SetCursor(nullptr);
                return TRUE;
            }
            break;
        case WM_INPUT:
            if (is_mouse_raw_input(lp))
                return 0;
            break;
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
        case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
        case WM_XBUTTONDOWN:
        case WM_XBUTTONUP:
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
            return 0;
        default:
            break;
        }
    }
    catch (...)
    {
        // 钩子内禁止向外抛异常（§二.3）
    }

    return call_orig();
}

// ---- 帧计时与热键兜底轮询 ----

// 2026-12-28（OSD 关闭态热键轮询修复）：统一 D3D11/D3D12 关闭态的无锁预检，
// 以 GetTickCount64() + 单次 CAS 按约 30 ms 采样 win32u!NtUserGetAsyncKeyState；
// 稳态（down == prev）零锁零原子写，仅在边沿变化时返回 true 交由持锁路径处理。
bool closed_state_hotkey_needs_lock(bool &out_down) noexcept
{
    const std::uint64_t now = GetTickCount64();
    std::uint64_t last = g_closed_hotkey_last_poll_ms.load(std::memory_order_relaxed);
    if (!should_poll_closed_hotkey(now, last))
        return false;
    if (!g_closed_hotkey_last_poll_ms.compare_exchange_strong(
            last, now, std::memory_order_acq_rel, std::memory_order_relaxed))
        return false;
    const bool down = (read_async_key_state_raw(k_hotkey_vk) & 0x8000) != 0;
    const bool prev = g_hotkey_prev.load(std::memory_order_acquire);
    if (down == prev)
        return false;
    out_down = down;
    return true;
}

void poll_hotkey_and_tick_locked(bool prechecked_down = false)
{
    if (!g_enabled_fast.load(std::memory_order_acquire))
        return;

    const bool fg = is_game_foreground(g_hwnd);
    if (!fg)
    {
        if (g_menu_visible.load(std::memory_order_acquire))
            set_menu_visible_locked(false);
        g_hotkey_prev.store(false, std::memory_order_release);
        g_last_qpc = 0;
        return;
    }

    // 轮询兜底：即便某些输入管线未走 WM_KEYDOWN 或被 OptiScaler OptiInput 拦截 user32，Insert 仍可稳定呼出/关闭
    const bool down = prechecked_down || ((read_async_key_state_raw(k_hotkey_vk) & 0x8000) != 0);
    if (down && !g_hotkey_prev.load(std::memory_order_acquire))
    {
        const double now = now_ms();
        if (now - g_last_toggle_ms >= k_toggle_debounce_ms)
            set_menu_visible_locked(!g_menu_visible.load(std::memory_order_acquire));
    }
    g_hotkey_prev.store(down, std::memory_order_release);

    // 帧时间采样（仅菜单或 FPS 浮窗可见时记录，避免后台无用计算）
    if (g_menu_visible.load(std::memory_order_acquire) ||
        g_show_fps.load(std::memory_order_acquire))
    {
        const double now = now_ms();
        const std::uint64_t qpc_us = static_cast<std::uint64_t>(now * 1000.0);
        if (g_last_qpc != 0 && qpc_us > g_last_qpc)
        {
            const double dt_ms = static_cast<double>(qpc_us - g_last_qpc) / 1000.0;
            const std::uint32_t mult =
                (g_cb.query_presented_mult != nullptr) ? g_cb.query_presented_mult() : 1u;
            g_fps.record_ms(dt_ms, mult);
        }
        g_last_qpc = qpc_us;
    }
    else
    {
        g_last_qpc = 0;
    }
}

// ---- ImGui 单页紧凑界面（按当前激活后端条件显示 FFX / NGX 专属项）----

void help_tooltip(const char *zh, const char *en, bool allow_disabled = false)
{
    ImGuiHoveredFlags flags = ImGuiHoveredFlags_DelayShort;
    if (allow_disabled)
        flags |= ImGuiHoveredFlags_AllowWhenDisabled;
    if (ImGui::IsItemHovered(flags))
    {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.0f);
        ImGui::TextUnformatted(tr(zh, en));
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

void draw_single_page_body()
{
    const bool is_native = g_rt.backend_is_native;
    const bool is_ngx = !is_native;
    // 2026-12-28（下拉框截断）：原版 192 逻辑像素下「Preset B (2 · 开启 UI 重组 · 高质量推荐)」等
    // 长选项被截断，加宽到 278.4（1.45 倍）以容纳最长中文/英文选项。
    const float combo_w = 278.4f * g_panel_scale;
    // 2026-12-28（OSD 子选项按后端解耦）：帧生成后端不再由「超分是否为 NGX」推断，
    // 而是按 FbFrameGenBackend + 实际超分后端判定，DLSS 超分 + FFX FG 组合下仍能调整 FFX FG 子项。
    const bool fg_backend_native =
        bridge_osd_logic::frame_gen_backend_is_native(g_cfg.fb_frame_gen_backend, is_native);
    const bool fg_backend_dlssg =
        bridge_osd_logic::frame_gen_backend_is_dlssg(g_cfg.fb_frame_gen_backend, is_native);

    // 1) 紧凑状态摘要
    {
        std::string fg_str;
        if (g_rt.fg_active)
        {
            fg_str = std::string("FG: ") + (g_rt.fg_label.empty() ? "ON" : g_rt.fg_label) +
                     (g_rt.separate_ui_active ? " + UI" : "");
        }
        else if (g_rt.fg_startup_failed)
        {
            fg_str = tr("FG: 未生效 (不支持/初始化失败)", "FG: Inactive (Unsupported/Init failed)");
        }
        else if (g_rt.fg_paused_by_backend)
        {
            fg_str = tr("FG: 已退让 (超分不匹配)", "FG: Yielded (Backend mismatch)");
        }
        else
        {
            fg_str = "FG: Off";
        }
        char line1[192] {};
        if (g_rt.render_w > 0 && g_rt.display_w > 0)
        {
            const float ratio = static_cast<float>(g_rt.display_w) / static_cast<float>(g_rt.render_w);
            std::snprintf(line1, sizeof(line1), "%ux%u -> %ux%u (%.2fx) | %s",
                          g_rt.render_w, g_rt.render_h, g_rt.display_w, g_rt.display_h, ratio,
                          fg_str.c_str());
        }
        else
        {
            std::snprintf(line1, sizeof(line1), "%ux%u | %s",
                          g_rt.display_w, g_rt.display_h, fg_str.c_str());
        }
        ImGui::TextUnformatted(line1);
        ImGui::TextDisabled("%s: %s | %s",
                            tr("低延迟", "LL"),
                            g_rt.low_latency_label.empty() ? tr("关", "Off") : g_rt.low_latency_label.c_str(),
                            g_rt.gpu_name.empty() ? "-" : g_rt.gpu_name.c_str());
    }

    ImGui::Separator();

    // 2) 超分与帧生成核心控制（修改后点击底部「应用」生效）
    ImGui::TextColored(ImVec4(0.32f, 0.72f, 1.00f, 1.00f), "%s",
                       tr("超分与帧生成（点「应用」生效）", "Upscaling & Frame Gen (Click Apply)"));

    ImGui::Checkbox(g_rt.upscale_hot_toggleable
                        ? tr("启用超分 (FbUpscale)", "Enable Upscale (FbUpscale)")
                        : tr("启用超分 (需重启)", "Enable Upscale (Restart)"),
                    &g_cfg.fb_upscale);
    ImGui::SameLine();
    ImGui::Checkbox(g_rt.fg_hot_toggleable
                        ? tr("启用帧生成 (FbFrameGen)", "Enable FG (FbFrameGen)")
                        : tr("启用帧生成 (需重启)", "Enable FG (Restart)"),
                    &g_cfg.fb_frame_gen);
    help_tooltip("启动期已挂载帧生成交换链时可点击「应用」热启停。",
                 "Hot-toggle FG on Apply when FG swapchain was initialized at startup.");

    // 超分后端热切换（NGX=OFF 构型仅显示 auto / native）
    {
        const char *bk_zh[] = { "自动 (auto)", "FFX / FSR (native)", "NVIDIA DLSS (ngx)" };
        const char *bk_en[] = { "Auto", "FFX / FSR (native)", "NVIDIA DLSS (ngx)" };
        const int bk_count = g_rt.ngx_compiled ? 3 : 2;
        int bk_idx = (g_cfg.fb_upscale_backend >= 0 && g_cfg.fb_upscale_backend < bk_count)
                         ? g_cfg.fb_upscale_backend
                         : 0;
        ImGui::SetNextItemWidth(combo_w);
        if (ImGui::Combo(tr("超分后端", "Upscaler Backend"), &bk_idx,
                         (g_lang == Language::Zh) ? bk_zh : bk_en, bk_count))
        {
            g_cfg.fb_upscale_backend = bk_idx;
        }
        help_tooltip("可热切换 FFX (FSR) / NGX (DLSS)，点击「应用」生效。",
                     "Hot-switch FFX (FSR) / NGX (DLSS). Click Apply to confirm.");
    }

    // 帧生成后端（跨后端需保存重启；即使接入 OptiScaler 仍保留可选）
    {
        const char *fg_bk_zh[] = { "跟随超分 (auto)", "FFX FG (native)", "DLSS-G (ngx)", "XeFG (dlssg-to-xefg)" };
        const char *fg_bk_en[] = { "Follow (auto)", "FFX FG (native)", "DLSS-G (ngx)", "XeFG (dlssg-to-xefg)" };
        const int fg_bk_count = g_rt.dlssg_compiled ? 4 : 2;
        int fg_bk_idx = (g_cfg.fb_frame_gen_backend >= 0 && g_cfg.fb_frame_gen_backend < fg_bk_count)
                            ? g_cfg.fb_frame_gen_backend
                            : 0;
        ImGui::SetNextItemWidth(combo_w);
        if (ImGui::Combo(tr("帧生成后端 (重启)", "FG Backend (Restart)"), &fg_bk_idx,
                         (g_lang == Language::Zh) ? fg_bk_zh : fg_bk_en, fg_bk_count))
        {
            g_cfg.fb_frame_gen_backend = fg_bk_idx;
        }
        help_tooltip("选择 FFX FG、DLSS-G 或原生内置 XeFG 后端（需保存重启）；若当前显卡不支持或缺少运行库，将自动回落到 FFX FSR 帧生成。",
                     "Select FFX FG, DLSS-G, or native XeFG backend (restart required). Auto-falls back to FFX FSR FG if unsupported or DLLs missing.");
        if (g_rt.fg_startup_failed)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.00f, 0.45f, 0.35f, 1.00f));
            ImGui::TextWrapped("%s",
                               tr("帧生成未生效：当前显卡不支持所选帧生成后端，或运行时初始化失败。",
                                  "Frame Gen inactive: selected FG backend is unsupported on this GPU or failed to initialize."));
            ImGui::PopStyleColor();
        }
        else if (g_rt.fg_paused_by_backend)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.78f, 0.24f, 1.00f));
            ImGui::TextWrapped("%s",
                               tr("超分与帧生成后端不匹配，帧生成已退让关闭；切回原超分后需手动重开。",
                                  "Upscaler/FG mismatch; FG yielded off. Re-enable manually after switching back."));
            ImGui::PopStyleColor();
        }
    }

    // 2026-12-28（原生 XeFG 后端）：原生 XeFG 专属控制区与 DLSS-G / FFX FG 控制区互斥显示，避免出现重复倍率下拉框。
    const bool show_xefg_ui =
        g_rt.dlssg_compiled &&
        (g_cfg.fb_frame_gen_backend == bridge_osd_logic::k_frame_gen_backend_xefg);
    if (show_xefg_ui)
    {
        if (g_rt.fg_is_xefg)
        {
            const std::string hdr = g_rt.xefg_mode_label.empty()
                                        ? std::string(tr("XeFG 帧生成 · 运行中", "XeFG Frame Gen · Active"))
                                        : (std::string(tr("XeFG 帧生成 (", "XeFG Frame Gen (")) +
                                           g_rt.xefg_mode_label + ")");
            ImGui::TextColored(ImVec4(0.45f, 0.78f, 1.00f, 1.00f), "%s", hdr.c_str());
        }
        else
        {
            ImGui::TextColored(ImVec4(0.45f, 0.78f, 1.00f, 1.00f), "%s",
                               tr("XeFG 帧生成（保存并重启生效）", "XeFG Frame Gen (Save & Restart)"));
        }
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.80f, 0.42f, 1.00f));
        ImGui::TextWrapped("%s", tr(
            "AMD 显卡使用 XeFG 时请在 Adrenalin 面板关闭 Radeon™ Anti-Lag",
            "AMD GPUs: disable Radeon™ Anti-Lag in Adrenalin when using XeFG"));
        ImGui::PopStyleColor();
        const char *xefg_mode_items[] = { "2x", "3x", "4x", "5x", "6x", "dynamic" };
        ImGui::SetNextItemWidth(combo_w);
        ImGui::Combo(g_rt.fg_is_xefg ? tr("XeFG 倍率", "XeFG Mode")
                                     : tr("XeFG 倍率 (重启)", "XeFG Mode (Restart)"),
                     &g_cfg.xefg_mode, xefg_mode_items, 6);
        help_tooltip("原生 XeFG 激活时点击「应用」立即热切换 2x~6x 与动态倍率。",
                     "Hot-switchable 2x-6x & Dynamic MFG on Apply while native XeFG is active.");
        if (g_cfg.xefg_mode == 5)
        {
            ImGui::SetNextItemWidth(combo_w);
            ImGui::SliderInt(tr("动态目标帧率", "Dynamic Target FPS"),
                             &g_cfg.xefg_dynamic_target_fps, 0, 1000,
                             g_cfg.xefg_dynamic_target_fps < 30 ? tr("自动 (显示器刷新率)", "Auto (Display Hz)") : "%d FPS");
            help_tooltip("仅 dynamic 模式下生效；设为 0 自动匹配当前显示器刷新率（30~1000 FPS 可热切）。",
                         "Active in dynamic mode only; 0 auto-matches display refresh rate (30-1000 FPS hot-switchable).");
        }
        const char *xefg_bk_zh[] = {
            "自动 (推荐)",
            "WMMA (AMD 7000/9000)",
            "DP4a (AMD 6000)",
            "Cuda (Nvidia)",
            "原版 XeFG (Stock)",
        };
        const char *xefg_bk_en[] = {
            "Auto (Recommended)",
            "WMMA (AMD 7000/9000)",
            "DP4a (AMD 6000)",
            "Cuda (Nvidia)",
            "Stock XeFG",
        };
        ImGui::SetNextItemWidth(combo_w);
        ImGui::Combo(tr("XeFG 后端 (重启)", "XeFG Backend (Restart)"),
                     &g_cfg.xefg_backend,
                     (g_lang == Language::Zh) ? xefg_bk_zh : xefg_bk_en, 5);
        help_tooltip("按显卡架构自动选择最优后端：AMD 7000/9000 走 WMMA，AMD 6000 走 DP4a，NVIDIA 走 Cuda（需保存重启）。",
                     "Auto-picks optimal backend: WMMA for AMD RDNA3/4, DP4a for RDNA2, Cuda for NVIDIA (restart required).");
        const char *xefg_model_zh[] = {
            "默认 (18 · 最高质量)",
            "Model 18",
            "Model 17",
        };
        const char *xefg_model_en[] = {
            "Default (18 · Best Quality)",
            "Model 18",
            "Model 17",
        };
        ImGui::SetNextItemWidth(combo_w);
        ImGui::Combo(tr("XeFG 模型 (重启)", "XeFG Model (Restart)"),
                     &g_cfg.xefg_model,
                     (g_lang == Language::Zh) ? xefg_model_zh : xefg_model_en, 3);
        ImGui::Checkbox(tr("异步计算 (重启)", "Async Compute (Restart)"), &g_cfg.xefg_async_compute);
        help_tooltip("在独立异步计算队列上执行 XeFG（AMD/Intel 用 HIGH、NVIDIA 用 NORMAL，默认开启，不兼容时自动静默回退 DIRECT 队列）。",
                     "Run XeFG on a dedicated Async Compute queue (HIGH on AMD/Intel, NORMAL on NVIDIA; auto-falls back to DIRECT if unsupported).");
        ImGui::SameLine();
        ImGui::Checkbox(tr("CleanUI (重启)", "CleanUI (Restart)"), &g_cfg.xefg_clean_ui);
        help_tooltip("开启 dlssg-to-xefg CleanUI 模式，减轻 UI 区域重影（需保存重启）。",
                     "Enable dlssg-to-xefg CleanUI mode to reduce UI ghosting (restart required).");
        ImGui::SameLine();
        ImGui::Checkbox(tr("锐化 (重启)", "Sharp (Restart)"), &g_cfg.xefg_sharp);
        help_tooltip("开启 Sharp blend 混合（默认开启，画面更清晰且性能更佳；取消勾选将显式关闭，需保存重启）。",
                     "Enable Sharp blend (on by default for clarity and performance; uncheck to force off, restart required).");
        if (bridge_osd_logic::xefg_soft_low_latency_visible(g_rt.gpu_vendor_id))
        {
            ImGui::Checkbox(tr("软件低延迟", "Soft Low Latency"), &g_cfg.xefg_soft_low_latency);
            help_tooltip("AMD 等无原生驱动低延迟的 XeFG 路径下，在帧首转移背压等待以降低输入延迟（需 FbLowLatency 开启，点「应用」实时生效）。",
                         "Transfers backpressure wait to frame-start sleep on XeFG GPUs without native low-latency (e.g. AMD; requires FbLowLatency on, live on Apply).");
        }
    }

    // 2026-12-28（显示条件改用纯函数）：原版 `is_ngx || fg_is_streamline` 在超分为 FFX 且 DLSS-G
    // 未运行时仍显示倍率项，与实际帧生成后端不符；现按「帧生成后端为 DLSS-G，或 auto + Streamline 已就绪」判定。
    // 2026-12-28（E2 回归）：显式选 FFX FG 后未重启时 fg_is_streamline 仍为 true，不能再单独作为显示条件，
    // 否则会与下方 FFX FG 子选项同时出现；兜底只对 auto 生效（见 dlssg_mode_combo_visible 注释）。
    // 2026-12-27：Streamline DLSS-G 激活时即便超分回落到 FFX 也应保留倍率下拉框可调；
    // 仅当 OptiScaler 确实接管 FG/DLSS-G 倍率时才置灰锁定该控件。
    if (!show_xefg_ui &&
        bridge_osd_logic::dlssg_mode_combo_visible(fg_backend_dlssg, g_cfg.fb_frame_gen_backend,
                                                   g_rt.fg_is_streamline && !g_rt.fg_is_xefg))
    {
        const bool lock_dlssg_mode = g_rt.optiscaler_present && g_rt.optiscaler_fg_takeover;
        if (lock_dlssg_mode)
            ImGui::BeginDisabled(true);
        // 2026-12-28（倍率下拉错位修复）：只列出运行期探测到的档位；未探测时保持原版 6 项。
        // 用并行的 labels[]/vals[] 而不是单个 items[]：max_gen<5 且支持动态时列表是「2x..(max_gen+1)x + 动态」，
        // 动态项的显示索引不等于其配置值 5，写回必须经 vals[] 转译（见 build_dlssg_mode_combo 注释）。
        const bridge_osd_logic::DlssgModeCombo dlssg_combo =
            bridge_osd_logic::build_dlssg_mode_combo(g_rt.dlssg_max_gen, g_rt.dlssg_dynamic_supported);
        static_assert(bridge_osd_logic::k_dlssg_mode_combo_max_count == 6,
                      "labels buffer must hold every combo entry");
        char dlssg_labels[bridge_osd_logic::k_dlssg_mode_combo_max_count][8] {};
        const char *dlssg_label_ptrs[bridge_osd_logic::k_dlssg_mode_combo_max_count] = {};
        for (int i = 0; i < dlssg_combo.count; ++i)
        {
            const int val = dlssg_combo.vals[static_cast<std::size_t>(i)];
            if (val == bridge_osd_logic::k_dlssg_dynamic_mode_value)
            {
                // 「动态」走 tr() 以便英文界面显示 Dynamic；固定档位 label 为纯 ASCII 无需翻译。
                std::snprintf(dlssg_labels[i], sizeof(dlssg_labels[i]), "%s", tr("动态", "Dynamic"));
            }
            else
            {
                std::snprintf(dlssg_labels[i], sizeof(dlssg_labels[i]), "%dx", val + 2);
            }
            dlssg_label_ptrs[i] = dlssg_labels[i];
        }
        // 显示期：按 vals[] 找当前配置值；未命中（如 INI 写 6x 但硬件仅探测到 4x）只钳制局部显示下标，
        // 严禁改 g_cfg；写回只以 Combo 返回 true（用户交互）为唯一门。
        int dlssg_idx = bridge_osd_logic::dlssg_mode_combo_index_of(dlssg_combo, g_cfg.ngx_dlssg_mode);
        if (dlssg_idx < 0)
            dlssg_idx = std::clamp(g_cfg.ngx_dlssg_mode, 0, dlssg_combo.count - 1);
        const bool dlssg_mode_hot = g_rt.fg_is_streamline && !g_rt.fg_is_xefg;
        ImGui::SetNextItemWidth(combo_w);
        if (ImGui::Combo(dlssg_mode_hot ? tr("DLSS-G 倍率", "DLSS-G Mode")
                                        : tr("DLSS-G 倍率 (重启)", "DLSS-G Mode (Restart)"),
                         &dlssg_idx, dlssg_label_ptrs, dlssg_combo.count) &&
            dlssg_idx >= 0 && dlssg_idx < dlssg_combo.count)
        {
            g_cfg.ngx_dlssg_mode = dlssg_combo.vals[static_cast<std::size_t>(dlssg_idx)];
        }
        help_tooltip("Streamline DLSS-G 激活时可热切；回落 FFX FSR-FG 时固定 2x。",
                     "Hot-switchable while Streamline DLSS-G is active; fixed 2x on FFX FSR-FG fallback.");
        static constexpr int kDlssgPresetVals[4] = { 0, 1, 2, 3 };
        const char *dlssg_preset_zh[4] = {
            "默认 (0 · 跟随驱动)",
            "Preset A (1 · 关闭 UI 重组 · 标准)",
            "Preset B (2 · 开启 UI 重组 · 高质量推荐)",
            "Preset C (3 · FG Lite · 高性能低开销)",
        };
        const char *dlssg_preset_en[4] = {
            "Default (0 · Driver Auto)",
            "Preset A (1 · No UI Recomp · Standard)",
            "Preset B (2 · UI Recomp · Quality)",
            "Preset C (3 · FG Lite · Performance)",
        };
        int dlssg_preset_idx = 0;
        for (int i = 0; i < 4; ++i)
        {
            if (kDlssgPresetVals[i] == g_cfg.ngx_dlssg_render_preset)
                dlssg_preset_idx = i;
        }
        ImGui::SetNextItemWidth(combo_w);
        if (ImGui::Combo(tr("DLSS-G 预设 (重启)", "DLSS-G Preset (Restart)"), &dlssg_preset_idx,
                         (g_lang == Language::Zh) ? dlssg_preset_zh : dlssg_preset_en, 4))
        {
            g_cfg.ngx_dlssg_render_preset = kDlssgPresetVals[dlssg_preset_idx];
        }
        help_tooltip("通过 NVAPI DRS 覆盖 DLSS-G (310.9+) 帧生成渲染预设，需保存到 INI 并重启游戏生效。B 为标准高质量（开启 UI 重组），C 为 FG Lite 高性能轻量模式。",
                     "Overrides DLSS-G (310.9+) frame-gen render preset via NVAPI DRS. Save INI and restart game to apply. B: Quality (UI Recomp); C: FG Lite performance.");
        if (lock_dlssg_mode)
            ImGui::EndDisabled();
        if (g_cfg.ngx_dlssg_mode == 5 &&
            g_cfg.ngx_dlssg_dynamic_target_fps >= 30 &&
            g_cfg.ngx_dlssg_dynamic_target_fps <= 1000)
        {
            ImGui::TextDisabled(
                g_lang == Language::Zh ? "当前动态目标帧率：%d FPS（来自 INI）"
                                       : "Active dynamic target: %d FPS (from INI)",
                g_cfg.ngx_dlssg_dynamic_target_fps);
        }
    }

    // 2026-12-26（OptiScaler 接管提示）+ 2026-12-27：按实际是否接管 FG 区分文案与上方倍率锁态。
    const bool opti_takeover = g_rt.optiscaler_present;
    if (opti_takeover)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.78f, 0.24f, 1.00f));
        if (g_rt.optiscaler_fg_takeover)
        {
            ImGui::TextWrapped("%s",
                               tr("已检测到 OptiScaler：以下模型版本/预设与上方 DLSS-G 倍率/预设已由 OptiScaler 接管（已禁止切换），请在 OptiScaler 菜单内调整。",
                                  "OptiScaler detected: model versions/presets below and DLSS-G mode/preset above are managed by OptiScaler (locked)."));
        }
        else
        {
            ImGui::TextWrapped("%s",
                               tr("已检测到 OptiScaler：以下模型版本与预设已由 OptiScaler 接管（上方 DLSS-G 倍率/预设仍可在本面板调整）。",
                                  "OptiScaler detected: model versions and presets below are managed by OptiScaler (DLSS-G mode/preset above remains editable)."));
        }
        ImGui::PopStyleColor();
        ImGui::BeginDisabled(true);
    }

    // 仅 NGX (DLSS) 激活时显示：DLSS 版本（Bridge/NVIDIA/OptiScaler/驱动枚举）+ DLSS 预设
    if (is_ngx)
    {
        if (!g_rt.ngx_sr_options.empty())
        {
            int sel_idx = 0;
            for (std::size_t i = 0; i < g_rt.ngx_sr_options.size(); ++i)
            {
                const std::string &p = g_rt.ngx_sr_options[i].dll_path;
                const std::size_t sep = p.find_last_of("\\/");
                const std::string dir = (sep != std::string::npos) ? p.substr(0, sep) : std::string();
                if (!g_cfg.ngx_feature_dir.empty() && dir == g_cfg.ngx_feature_dir)
                {
                    sel_idx = static_cast<int>(i);
                    break;
                }
            }
            const auto &cur_opt = g_rt.ngx_sr_options[static_cast<std::size_t>(sel_idx)];
            ImGui::SetNextItemWidth(combo_w);
            if (ImGui::BeginCombo(tr("DLSS 版本 (重启)", "DLSS Version (Restart)"), cur_opt.version.c_str()))
            {
                for (std::size_t i = 0; i < g_rt.ngx_sr_options.size(); ++i)
                {
                    const auto &opt = g_rt.ngx_sr_options[i];
                    const bool selected = (static_cast<int>(i) == sel_idx);
                    const std::string lbl = opt.version + "##ngxsr" + std::to_string(i);
                    if (ImGui::Selectable(lbl.c_str(), selected))
                    {
                        const std::size_t sep = opt.dll_path.find_last_of("\\/");
                        g_cfg.ngx_feature_dir = (sep != std::string::npos)
                                                    ? opt.dll_path.substr(0, sep)
                                                    : opt.dll_path;
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
                    {
                        ImGui::BeginTooltip();
                        ImGui::Text("%s: %s", tr("来源", "Source"), opt.short_src.c_str());
                        ImGui::EndTooltip();
                    }
                    if (selected)
                        ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
            {
                ImGui::BeginTooltip();
                ImGui::Text("%s: %s", tr("来源", "Source"), cur_opt.short_src.c_str());
                ImGui::EndTooltip();
            }
        }

        static constexpr int kPresetVals[4] = { 0, 11, 13, 12 };
        const char *preset_zh[4] = {
            "默认 (0 · 跟随 NGX)",
            "Preset K (11 · 一代 Transformer · 通用推荐)",
            "Preset M (13 · 二代 Transformer · 性能档默认)",
            "Preset L (12 · 二代 Transformer · 超级性能默认)",
        };
        const char *preset_en[4] = {
            "Default (0 · NGX Auto)",
            "Preset K (11 · Transformer v1 · Quality/DLAA)",
            "Preset M (13 · Transformer v2 · Perf)",
            "Preset L (12 · Transformer v2 · Ultra Perf)",
        };
        int cur_idx = 0;
        for (int i = 0; i < 4; ++i)
            if (kPresetVals[i] == g_cfg.ngx_render_preset) cur_idx = i;
        ImGui::SetNextItemWidth(combo_w);
        if (ImGui::Combo(tr("DLSS 预设", "DLSS Preset"), &cur_idx,
                         (g_lang == Language::Zh) ? preset_zh : preset_en, 4))
            g_cfg.ngx_render_preset = kPresetVals[cur_idx];
        help_tooltip("点击「应用」后热重建 DLSS Feature 生效；K 为一代 Transformer（质量/平衡/DLAA 默认），M/L 为 DLSS 4.5 二代 Transformer（性能/超级性能默认）。",
                     "Click Apply to hot-rebuild DLSS feature. K: Transformer v1 (Quality/Balanced/DLAA); M/L: DLSS 4.5 Transformer v2 (Perf/Ultra Perf).");
    }

    // 2026-12-28（OSD 子选项按后端解耦）：原版把 FFX 帧生成版本/直派发/Anti-Lag 2 限帧挂在 is_native 下，
    // 超分切到 DLSS 后这三项一并消失，用户无法在 DLSS 超分 + FFX FG 组合下调整。
    // 现拆为两段：本段仍按「超分为 FFX」显示超分模型版本；下一段按「帧生成后端为 FFX FG」显示。
    // 两段都位于上方 opti_takeover 的 BeginDisabled/EndDisabled 区间内（OptiScaler 接管时保持禁用）。
    if (is_native)
    {
        if (!g_rt.ffx_sr_options.empty())
        {
            const std::string fallback_ver =
                (!g_rt.ffx_matched_version.empty() && g_rt.ffx_matched_version != "?")
                    ? g_rt.ffx_matched_version
                    : g_rt.ffx_sr_options.front().version;
            const std::string active_ver = g_cfg.ffx_version_name.empty()
                                               ? fallback_ver
                                               : g_cfg.ffx_version_name;
            int sel_idx = 0;
            for (std::size_t i = 0; i < g_rt.ffx_sr_options.size(); ++i)
            {
                if (g_rt.ffx_sr_options[i].version == active_ver)
                {
                    sel_idx = static_cast<int>(i);
                    break;
                }
            }
            const auto &cur_opt = g_rt.ffx_sr_options[static_cast<std::size_t>(sel_idx)];
            ImGui::SetNextItemWidth(combo_w);
            if (ImGui::BeginCombo(tr("FFX 模型版本", "FFX Model Version"), cur_opt.version.c_str()))
            {
                for (std::size_t i = 0; i < g_rt.ffx_sr_options.size(); ++i)
                {
                    const auto &opt = g_rt.ffx_sr_options[i];
                    const bool selected = (static_cast<int>(i) == sel_idx);
                    const std::string lbl = opt.version + "##ffxsr" + std::to_string(i);
                    if (ImGui::Selectable(lbl.c_str(), selected))
                    {
                        g_cfg.ffx_version_name = opt.version;
                        g_cfg.ffx_dll_path = opt.dll_path;
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
                    {
                        ImGui::BeginTooltip();
                        ImGui::Text("%s: %s", tr("来源", "Source"), opt.short_src.c_str());
                        ImGui::EndTooltip();
                    }
                    if (selected)
                        ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
            {
                ImGui::BeginTooltip();
                ImGui::Text("%s: %s", tr("来源", "Source"), cur_opt.short_src.c_str());
                ImGui::EndTooltip();
            }
        }

        // 2026-12-28：FFX 非线性输入描述的是超分输入格式，按「超分为 FFX」显示，与其余 FFX FG 子项解耦。
        ImGui::Checkbox(tr("FFX 非线性输入 (FfxNonLinear)", "FFX Non-Linear (FfxNonLinear)"),
                        &g_cfg.ffx_non_linear);
    }

    if (fg_backend_native)
    {
        if (!g_rt.ffx_fg_options.empty())
        {
            const std::string fg_ver_cur = !g_cfg.ffx_fg_version_name.empty()
                                               ? g_cfg.ffx_fg_version_name
                                               : g_rt.ffx_fg_active_version;
            int sel_idx = 0;
            for (std::size_t i = 0; i < g_rt.ffx_fg_options.size(); ++i)
            {
                if (!fg_ver_cur.empty() && g_rt.ffx_fg_options[i].version == fg_ver_cur)
                {
                    sel_idx = static_cast<int>(i);
                    break;
                }
                if (fg_ver_cur.empty() && !g_cfg.ffx_fg_dll_path.empty() &&
                    g_rt.ffx_fg_options[i].dll_path == g_cfg.ffx_fg_dll_path)
                {
                    sel_idx = static_cast<int>(i);
                    break;
                }
            }
            const auto &cur_opt = g_rt.ffx_fg_options[static_cast<std::size_t>(sel_idx)];
            ImGui::SetNextItemWidth(combo_w);
            if (ImGui::BeginCombo(g_rt.fg_hot_toggleable
                                      ? tr("FFX 帧生成版本", "FFX FG Version")
                                      : tr("FFX 帧生成版本 (重启)", "FFX FG Version (Restart)"),
                                  cur_opt.version.c_str()))
            {
                for (std::size_t i = 0; i < g_rt.ffx_fg_options.size(); ++i)
                {
                    const auto &opt = g_rt.ffx_fg_options[i];
                    const bool selected = (static_cast<int>(i) == sel_idx);
                    const std::string lbl = opt.version + "##ffxfg" + std::to_string(i);
                    if (ImGui::Selectable(lbl.c_str(), selected))
                    {
                        g_cfg.ffx_fg_version_name = opt.version;
                        g_cfg.ffx_fg_dll_path = opt.dll_path;
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
                    {
                        ImGui::BeginTooltip();
                        ImGui::Text("%s: %s", tr("来源", "Source"), opt.short_src.c_str());
                        ImGui::EndTooltip();
                    }
                    if (selected)
                        ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
            {
                ImGui::BeginTooltip();
                ImGui::Text("%s: %s", tr("来源", "Source"), cur_opt.short_src.c_str());
                ImGui::EndTooltip();
            }
        }

        ImGui::Checkbox(tr("直派发帧生成 (重启)", "Direct-Dispatch FG (Restart)"),
                        &g_cfg.ffx_fg_direct_dispatch);
        help_tooltip("绕过 FFX 交换链，以 NO_SWAPCHAIN_CONTEXT_NOTIFY 直接派发插帧并做半帧节拍；关闭 FG 时零残留直通。",
                     "Bypass FFX SwapChain with NO_SWAPCHAIN_CONTEXT_NOTIFY direct dispatch + half-frame pacing; zero-residue FG off.");
    }

    // 2026-12-28：Anti-Lag 2 限帧作用于 FFX 交换链整体（超分为 FFX 时即便帧生成走 DLSS-G 也要能调），
    // 故按「超分为 FFX 或帧生成后端为 FFX FG」显示；仍在 opti_takeover 禁用区间内。
    // 2027-01-02：AMD 显卡运行 XeFG 时跳过内置 Anti-Lag 2，改为帧首软件低延迟限帧（方案 4，按最终输出帧率），
    // 保持可调并动态更新控件标题与提示；回落 FFX 后恢复 Anti-Lag 2 限帧语义。
    const bool use_xefg_soft_cap =
        bridge_osd_logic::xefg_uses_soft_max_fps(g_rt.fg_is_xefg, g_rt.gpu_vendor_id);
    if (is_native || fg_backend_native || use_xefg_soft_cap)
    {
        ImGui::SetNextItemWidth(combo_w);
        ImGui::SliderInt(use_xefg_soft_cap
                             ? tr("软件限帧 (XeFG)", "Soft Max FPS (XeFG)")
                             : tr("Anti-Lag 2 限帧", "Anti-Lag 2 Max FPS"),
                         &g_cfg.ffx_antilag2_max_fps, 0, 360,
                         g_cfg.ffx_antilag2_max_fps == 0 ? tr("不限 (0)", "Off (0)") : "%d FPS");
        if (use_xefg_soft_cap)
        {
            help_tooltip(
                "AMD / Intel 显卡运行 XeFG 时采用帧首软件低延迟限帧（按最终输出帧率，0=不限，最低 10 FPS，点「应用」实时生效），不触发驱动 Anti-Lag 冲突。",
                "Uses frame-start soft low-latency FPS cap (final output FPS, 0=unlimited, min 10 FPS, live on Apply) on AMD/Intel XeFG without triggering driver Anti-Lag conflicts.");
        }
    }

    if (opti_takeover)
        ImGui::EndDisabled();

    // 共用实时画面项（紧凑同行排版）
    ImGui::Checkbox(tr("名牌防拖影分流", "Nameplate Split"), &g_cfg.fb_nameplate_split);
    ImGui::SameLine();
    ImGui::BeginDisabled(!g_cfg.fb_nameplate_split);
    ImGui::Checkbox(tr("原生高清", "HiRes"), &g_cfg.fb_nameplate_hires);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::Checkbox(tr("Reactive 蒙版", "Reactive"), &g_cfg.fb_use_reactive_mask);

    ImGui::SetNextItemWidth(combo_w);
    ImGui::SliderFloat(tr("运动矢量强度", "Motion Scale"), &g_cfg.fb_motion_scale, 0.0f, 2.0f, "%.2f");
    ImGui::SameLine();
    if (ImGui::SmallButton("1.0##ms"))
        g_cfg.fb_motion_scale = 1.0f;

    ImGui::Separator();

    // 3) 性能曲线与常驻 FPS 小浮窗（数据按自定义间隔刷新，每类单独换行）
    {
        const double update_ms = static_cast<double>(std::clamp(g_cfg.fb_osd_update_ms, 100, 2000));
        const double now = now_ms();
        if (now - g_last_fps_ui_ms >= update_ms || g_ui_fps_now <= 0.0 ||
            g_fps.last_presented_mult() != g_ui_fg_mult)
        {
            g_last_fps_ui_ms = now;
            g_ui_fps_now = g_fps.fps_instant();
            g_ui_fps_base = g_fps.fps_base_instant();
            g_ui_fps_avg = g_fps.fps_avg();
            g_ui_fps_1pct = g_fps.fps_1pct_low();
            g_ui_fg_mult = g_fps.last_presented_mult();
            g_ui_ft_now = (g_ui_fg_mult > 1u)
                              ? g_fps.frame_ms_effective_latest()
                              : g_fps.frame_ms_latest();
            g_ui_ft_avg = (g_ui_fg_mult > 1u)
                              ? g_fps.frame_ms_effective_avg()
                              : g_fps.frame_ms_avg();
            g_ui_up_now = g_rt.upscale_ms_latest;
            g_ui_up_avg = g_rt.upscale_ms_avg;
        }
        if (g_ui_fg_mult > 1u)
        {
            ImGui::Text("FPS: %.1f (%.1fx%u)  |  %s: %.1f  |  1%%L: %.1f",
                        g_ui_fps_now, g_ui_fps_base, g_ui_fg_mult,
                        tr("均", "Avg"), g_ui_fps_avg, g_ui_fps_1pct);
        }
        else
        {
            ImGui::Text("FPS: %.1f  |  %s: %.1f  |  1%%L: %.1f",
                        g_ui_fps_now, tr("均", "Avg"), g_ui_fps_avg, g_ui_fps_1pct);
        }
        ImGui::Text("%s: %.2f ms  |  %s: %.2f ms",
                    tr("帧时间", "Frame"), g_ui_ft_now, tr("均", "Avg"), g_ui_ft_avg);
        if (g_ui_up_now > 0.0f)
        {
            ImGui::Text("%s: %.2f ms  |  %s: %.2f ms",
                        tr("上采样", "Upscaler"), g_ui_up_now, tr("均", "Avg"), g_ui_up_avg);
        }
        else
        {
            ImGui::Text("%s: -", tr("上采样", "Upscaler"));
        }

        float samples[FpsTracker::kGraphPoints] {};
        g_fps.graph_ms(samples);
        float max_ms = 20.0f;
        for (float v : samples)
            if (v > max_ms) max_ms = v;
        max_ms = std::min(max_ms * 1.15f, 80.0f);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        ImGui::PlotLines("##ft_plot", samples, static_cast<int>(FpsTracker::kGraphPoints), 0,
                         nullptr, 0.0f, max_ms, ImVec2(-1.0f, 40.0f * g_panel_scale));
        ImGui::PopStyleColor();

        ImGui::Checkbox(tr("常驻 FPS 浮窗", "FPS Overlay"), &g_cfg.fb_osd_show_fps);
        ImGui::SameLine();
        ImGui::Checkbox(tr("紧凑单行", "Single-Line"), &g_cfg.fb_osd_fps_compact);
        ImGui::SameLine();
        ImGui::Checkbox(tr("锁定位置", "Lock"), &g_cfg.fb_osd_fps_locked);
        help_tooltip("未锁定时在菜单打开状态下可自由拖动浮窗；锁定后点击鼠标直接穿透。",
                     "Drag overlay freely when unlocked; mouse clicks pass through when locked.");

        const char *corner_zh[] = { "自动", "左上", "右上", "左下", "右下" };
        const char *corner_en[] = { "Auto", "TL", "TR", "BL", "BR" };
        ImGui::SetNextItemWidth(76.0f * g_panel_scale);
        if (ImGui::Combo(tr("默认角位", "Corner"), &g_cfg.fb_osd_fps_corner,
                         (g_lang == Language::Zh) ? corner_zh : corner_en, 5))
            g_need_fps_place = true;
        ImGui::SameLine();
        if (ImGui::SmallButton(tr("复位##fpspos", "Reset##fpspos")))
            g_need_fps_place = true;

        ImGui::SetNextItemWidth(combo_w);
        ImGui::SliderFloat(tr("浮窗透明度", "Overlay Alpha"), &g_cfg.fb_osd_fps_alpha, 0.0f, 1.0f, "%.2f");
        ImGui::SetNextItemWidth(combo_w);
        ImGui::SliderInt(tr("更新间隔 (ms)", "Update (ms)"), &g_cfg.fb_osd_update_ms, 100, 2000, "%d ms");
    }

    ImGui::Spacing();

    // 4) 其他启动配置（可折叠，默认收起）
    if (ImGui::CollapsingHeader(tr("其他配置（低延迟 / 描边 / HDR / 日志）###MoreSec",
                                   "More Settings (Low Latency / Outline / HDR / Log)###MoreSec")))
    {
        const char *ll_zh[] = { "关闭 (off)", "开启 (on)", "Boost (boost)" };
        const char *ll_en[] = { "Off", "On", "Boost" };
        const char *ll_bk_zh[] = { "按显卡自动", "Anti-Lag 2", "Reflex" };
        const char *ll_bk_en[] = { "Auto", "Anti-Lag 2", "Reflex" };
        const char *log_zh[] = { "关闭", "Error", "Info", "Debug", "Trace" };
        const char *log_en[] = { "Off", "Error", "Info", "Debug", "Trace" };

        if (is_native)
            ImGui::Checkbox(tr("FFX 独立 UI 通道 (FfxFrameGenHudless · 重启)",
                               "FFX Separate UI (Restart)"),
                            &g_cfg.ffx_frame_gen_hudless);

        ImGui::SetNextItemWidth(combo_w);
        ImGui::Combo(g_rt.reflex_boost_hot_toggleable
                         ? tr("低延迟模式 (On/Boost 热切)", "Low Latency (On/Boost Live)")
                         : tr("低延迟模式 (重启)", "Low Latency (Restart)"),
                     &g_cfg.fb_low_latency,
                     (g_lang == Language::Zh) ? ll_zh : ll_en, 3);
        ImGui::SetNextItemWidth(combo_w);
        ImGui::Combo(tr("低延迟后端 (重启)", "LL Backend (Restart)"), &g_cfg.fb_low_latency_backend,
                     (g_lang == Language::Zh) ? ll_bk_zh : ll_bk_en, 3);

        ImGui::Checkbox(tr("HDR10 PQ 链 (重启)", "HDR10 PQ (Restart)"), &g_cfg.fb_pq_chain);
        ImGui::SameLine();
        ImGui::Checkbox(tr("透明抖动修复 (重启)", "Transparent Jitter (Restart)"), &g_cfg.fb_transparent_jitter);

        // 2026-12-26：暴露角色描边宽度与 Z 偏移倍率（一次性 VS 修补，需保存到 INI 并重启游戏生效）。
        ImGui::Checkbox(tr("角色描边自适应 (auto · 重启)", "Outline Width Auto (Restart)"),
                        &g_cfg.fb_outline_width_auto);
        help_tooltip("高分辨率下按显示高度/1080 自动补偿角色描边粗细（4K=2.0）；取消勾选可手动调节，需保存到 INI 并重启。",
                     "Auto-scale character outline width by display_height/1080 (2.0 at 4K). Save to INI and restart.");
        if (!g_cfg.fb_outline_width_auto)
        {
            ImGui::SetNextItemWidth(combo_w);
            ImGui::SliderFloat(tr("角色描边宽度 (重启)", "Outline Width (Restart)"),
                               &g_cfg.fb_outline_width_scale, 0.25f, 4.0f, "%.2f");
            ImGui::SameLine();
            if (ImGui::SmallButton("1.0##ow"))
                g_cfg.fb_outline_width_scale = 1.0f;
        }
        ImGui::Checkbox(tr("描边 Z 偏移自适应 (auto · 重启)", "Outline Z-Offset Auto (Restart)"),
                        &g_cfg.fb_outline_z_offset_auto);
        help_tooltip("跟随描边宽度自动补偿 Z 偏移，防止加粗后穿模；取消勾选可手动调节（0.25~8.0），需保存重启。",
                     "Auto-compensate outline Z-offset to prevent clipping when thickened. Save to INI and restart.");
        if (!g_cfg.fb_outline_z_offset_auto)
        {
            ImGui::SetNextItemWidth(combo_w);
            ImGui::SliderFloat(tr("描边 Z 偏移 (重启)", "Outline Z-Offset (Restart)"),
                               &g_cfg.fb_outline_z_offset_scale, 0.25f, 8.0f, "%.2f");
            ImGui::SameLine();
            if (ImGui::SmallButton("1.0##oz"))
                g_cfg.fb_outline_z_offset_scale = 1.0f;
        }

        ImGui::SetNextItemWidth(combo_w);
        ImGui::Combo(tr("日志等级", "Log Level"), &g_cfg.log_level,
                     (g_lang == Language::Zh) ? log_zh : log_en, 5);
    }
}

void build_menu_window_locked(std::uint32_t width, std::uint32_t height)
{
    if (g_need_initial_place)
    {
        const Rect init_r = compute_initial_panel_rect(
            width, height, g_panel_scale,
            g_optiscaler_present.load(std::memory_order_acquire),
            450.0f, 520.0f);
        ImGui::SetNextWindowPos(ImVec2(init_r.x, init_r.y), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(init_r.w, init_r.h), ImGuiCond_Always);
        g_need_initial_place = false;
    }

    ImGui::SetNextWindowSizeConstraints(
        ImVec2(380.0f * g_panel_scale, 340.0f * g_panel_scale),
        ImVec2(static_cast<float>(width) - 24.0f, static_cast<float>(height) - 24.0f));

    std::string title = "Dx11FsrBridge";
    if (!g_rt.bridge_version.empty())
        title += " v" + g_rt.bridge_version;
    title += "###BridgeOsdMain";

    bool open = true;
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;
    if (ImGui::Begin(title.c_str(), &open, flags))
    {
        const ImVec2 wp = ImGui::GetWindowPos();
        const ImVec2 ws = ImGui::GetWindowSize();
        g_last_panel_rect = Rect { wp.x, wp.y, ws.x, ws.y };

        // 顶部摘要条 + 语言切换按钮
        std::string bk = g_rt.backend_label.empty() ? "FFX" : g_rt.backend_label;
        if (g_rt.backend_is_native && !g_rt.version_label.empty())
            bk += " " + g_rt.version_label;
        char badge[160] {};
        std::snprintf(badge, sizeof(badge), "%s | %s | %.0f FPS",
                      bk.c_str(),
                      g_rt.hdr10 ? (g_rt.pq_active ? "HDR10 PQ" : "HDR10") : "SDR",
                      g_fps.fps_instant());
        ImGui::TextColored(ImVec4(0.30f, 0.90f, 0.52f, 1.0f), "%s", badge);
        ImGui::SameLine();
        const float lang_btn_w = 52.0f * g_panel_scale;
        const float avail = ImGui::GetContentRegionAvail().x;
        if (avail > lang_btn_w)
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + avail - lang_btn_w);
        if (ImGui::SmallButton((g_lang == Language::Zh) ? "EN##lang" : "中文##lang"))
            g_lang = (g_lang == Language::Zh) ? Language::En : Language::Zh;

        ImGui::Separator();

        // 中部单页可滚动区域（给底部保存栏留 36*scale 空间）
        const float footer_h = 36.0f * g_panel_scale;
        if (ImGui::BeginChild("##osd_body", ImVec2(0.0f, -footer_h), false))
        {
            draw_single_page_body();
        }
        ImGui::EndChild();

        // 底部固定操作栏：「应用」确认生效 + 「保存到 INI」落盘
        ImGui::Separator();
        const double now = now_ms();
        const bool pending_apply = has_any_changes(g_applied_cfg, g_cfg);
        const bool dirty_save = has_any_changes(g_saved_cfg, g_cfg);
        const bool dirty_restart = has_restart_changes(
            g_saved_cfg, g_cfg,
            g_rt.upscale_hot_toggleable, g_rt.fg_hot_toggleable, g_rt.fg_is_streamline,
            g_rt.reflex_boost_hot_toggleable, g_rt.fg_is_xefg);

        if (now < g_save_msg_until && !g_save_msg.empty())
        {
            ImGui::TextColored(g_save_msg_ok ? ImVec4(0.30f, 0.90f, 0.52f, 1.0f)
                                             : ImVec4(1.00f, 0.42f, 0.42f, 1.0f),
                               "%s", g_save_msg.c_str());
        }
        else if (pending_apply)
        {
            ImGui::TextColored(ImVec4(0.55f, 0.82f, 1.00f, 1.00f), "%s",
                               tr("请点击「应用」使修改生效", "Click Apply to take effect"));
        }
        else if (dirty_restart)
        {
            ImGui::TextColored(ImVec4(0.98f, 0.78f, 0.24f, 1.00f), "%s",
                               tr("含需重启生效项（请保存）", "Restart required (Save)"));
        }
        else if (dirty_save)
        {
            ImGui::TextColored(ImVec4(0.55f, 0.82f, 1.00f, 1.00f), "%s",
                               tr("已生效，尚未保存到 INI", "Applied (not saved)"));
        }
        else
        {
            ImGui::TextDisabled("%s", tr("Insert 呼出/关闭", "Insert to toggle"));
        }

        const float apply_w = 72.0f * g_panel_scale;
        const float save_w = 96.0f * g_panel_scale;
        const float btns_w = apply_w + save_w + ImGui::GetStyle().ItemSpacing.x;
        ImGui::SameLine();
        const float rem = ImGui::GetContentRegionAvail().x;
        if (rem > btns_w)
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + rem - btns_w);

        if (pending_apply)
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.00f, 0.40f, 0.77f, 1.00f));
        if (ImGui::Button(tr("应用", "Apply"), ImVec2(apply_w, 0.0f)))
        {
            bool yielded = false;
            bool need_restart_part = false;
            apply_pending_live_changes_locked(yielded, need_restart_part);
            if (yielded)
            {
                g_save_msg = tr("已切换超分并退让关闭帧生成（切回需手动重开）",
                                "Switched upscaler; FG yielded off");
            }
            else
            {
                g_save_msg = need_restart_part
                                 ? tr("热切项已生效（部分需保存重启）", "Applied (some need restart)")
                                 : tr("已应用生效", "Applied");
            }
            g_save_msg_ok = true;
            g_save_msg_until = now_ms() + 2600.0;
        }
        if (pending_apply)
            ImGui::PopStyleColor();

        ImGui::SameLine();
        if (dirty_save && !pending_apply)
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.00f, 0.40f, 0.77f, 1.00f));
        if (ImGui::Button(tr("保存到 INI", "Save INI"), ImVec2(save_w, 0.0f)))
        {
            const bool had_pending_apply = has_any_changes(g_applied_cfg, g_cfg);
            bool yielded = false;
            bool need_restart_apply = false;
            if (had_pending_apply)
                apply_pending_live_changes_locked(yielded, need_restart_apply);
            save_config_to_ini_locked(had_pending_apply, yielded, need_restart_apply);
        }
        if (dirty_save && !pending_apply)
            ImGui::PopStyleColor();
    }
    ImGui::End();

    if (!open)
        set_menu_visible_locked(false);
}

void build_fps_window_locked(std::uint32_t width, std::uint32_t height, bool menu_open)
{
    const bool compact = g_cfg.fb_osd_fps_compact;
    const bool locked = g_cfg.fb_osd_fps_locked;
    const float bg_alpha = std::clamp(g_cfg.fb_osd_fps_alpha, 0.0f, 1.0f);
    const double update_ms = static_cast<double>(std::clamp(g_cfg.fb_osd_update_ms, 100, 2000));

    // 性能指示栏独立半透明底 + 固定尺寸防文本长度抖动；
    // 未锁定且菜单打开时可自由拖动；锁定后（或菜单关闭时）点击鼠标直接穿透。
    const float fixed_w = compact ? (430.0f * g_panel_scale) : (320.0f * g_panel_scale);
    const float fixed_h = compact ? (34.0f * g_panel_scale) : (148.0f * g_panel_scale);

    const FpsCorner corner = resolve_fps_corner(
        g_cfg.fb_osd_fps_corner, g_optiscaler_present.load(std::memory_order_acquire));
    if (g_need_fps_place || g_last_fps_corner_placed != static_cast<int>(corner))
    {
        const float pad = 12.0f * g_panel_scale;
        float px = pad;
        float py = pad;
        switch (corner)
        {
        case FpsCorner::TopLeft:
            px = pad;
            py = pad;
            break;
        case FpsCorner::TopRight:
            px = std::max(pad, static_cast<float>(width) - fixed_w - pad);
            py = pad;
            break;
        case FpsCorner::BottomLeft:
            px = pad;
            py = std::max(pad, static_cast<float>(height) - fixed_h - pad);
            break;
        case FpsCorner::BottomRight:
            px = std::max(pad, static_cast<float>(width) - fixed_w - pad);
            py = std::max(pad, static_cast<float>(height) - fixed_h - pad);
            break;
        }
        ImGui::SetNextWindowPos(ImVec2(px, py), ImGuiCond_Always);
        g_need_fps_place = false;
        g_last_fps_corner_placed = static_cast<int>(corner);
    }

    ImGui::SetNextWindowSize(ImVec2(fixed_w, fixed_h), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(bg_alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, (!locked && menu_open) ? 1.0f : 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        compact ? ImVec2(8.0f * g_panel_scale, 6.0f * g_panel_scale)
                                : ImVec2(10.0f * g_panel_scale, 8.0f * g_panel_scale));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
        ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
    // 锁定后或菜单关闭时鼠标直接穿透；未锁定且菜单打开时允许自由拖动
    if (locked || !menu_open)
        flags |= ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove;

    if (ImGui::Begin("##BridgeFpsOverlay", nullptr, flags))
    {
        const ImVec2 wp = ImGui::GetWindowPos();
        const ImVec2 ws = ImGui::GetWindowSize();
        g_last_fps_rect = Rect { wp.x, wp.y, ws.x, ws.y };

        const double now = now_ms();
        if (now - g_last_fps_ui_ms >= update_ms || g_ui_fps_now <= 0.0 ||
            g_fps.last_presented_mult() != g_ui_fg_mult)
        {
            g_last_fps_ui_ms = now;
            g_ui_fps_now = g_fps.fps_instant();
            g_ui_fps_base = g_fps.fps_base_instant();
            g_ui_fps_avg = g_fps.fps_avg();
            g_ui_fps_1pct = g_fps.fps_1pct_low();
            g_ui_fg_mult = g_fps.last_presented_mult();
            g_ui_ft_now = (g_ui_fg_mult > 1u)
                              ? g_fps.frame_ms_effective_latest()
                              : g_fps.frame_ms_latest();
            g_ui_ft_avg = (g_ui_fg_mult > 1u)
                              ? g_fps.frame_ms_effective_avg()
                              : g_fps.frame_ms_avg();
            g_ui_up_now = g_rt.upscale_ms_latest;
            g_ui_up_avg = g_rt.upscale_ms_avg;
        }

        auto shadow_line = [](const char *txt, ImVec4 col = ImVec4(1.0f, 1.0f, 1.0f, 1.0f))
        {
            const ImVec2 p = ImGui::GetCursorPos();
            ImGui::SetCursorPos(ImVec2(p.x + 1.0f, p.y + 1.0f));
            ImGui::TextColored(ImVec4(0.0f, 0.0f, 0.0f, 0.88f), "%s", txt);
            ImGui::SetCursorPos(p);
            ImGui::TextColored(col, "%s", txt);
        };

        char line[192] {};
        if (compact)
        {
            // 模式 1：紧凑单行纯文本（无曲线）
            const char *bk_short = g_rt.backend_is_native ? "FFX" : "DLSS";
            char up_part[32] {};
            if (g_ui_up_now > 0.0f)
                std::snprintf(up_part, sizeof(up_part), " | UP %.2fms", g_ui_up_now);
            if (g_ui_fg_mult > 1u)
            {
                std::snprintf(line, sizeof(line), "%.1f FPS (%.1fx%u) | %.2fms%s | %s+FG",
                              g_ui_fps_now, g_ui_fps_base, g_ui_fg_mult,
                              g_ui_ft_now, up_part, bk_short);
            }
            else
            {
                std::snprintf(line, sizeof(line), "%.1f FPS | %.2fms%s | %s",
                              g_ui_fps_now, g_ui_ft_now, up_part, bk_short);
            }
            shadow_line(line, ImVec4(1.00f, 1.00f, 1.00f, 1.00f));
        }
        else
        {
            // 模式 2：详细多行展开（每类单独换行 + 透明底帧时间曲线）
            std::snprintf(line, sizeof(line), "%s%s  |  %ux%u -> %ux%u",
                          g_rt.backend_label.empty() ? "FFX" : g_rt.backend_label.c_str(),
                          g_rt.fg_active ? " + FG" : "",
                          g_rt.render_w, g_rt.render_h, g_rt.display_w, g_rt.display_h);
            shadow_line(line, ImVec4(0.92f, 0.96f, 1.00f, 1.00f));

            if (g_ui_fg_mult > 1u)
            {
                std::snprintf(line, sizeof(line), "FPS: %.1f (%.1fx%u)  |  %s: %.1f  |  1%%L: %.1f",
                              g_ui_fps_now, g_ui_fps_base, g_ui_fg_mult,
                              tr("均", "Avg"), g_ui_fps_avg, g_ui_fps_1pct);
            }
            else
            {
                std::snprintf(line, sizeof(line), "FPS: %.1f  |  %s: %.1f  |  1%%L: %.1f",
                              g_ui_fps_now, tr("均", "Avg"), g_ui_fps_avg, g_ui_fps_1pct);
            }
            shadow_line(line, ImVec4(1.00f, 1.00f, 1.00f, 1.00f));

            std::snprintf(line, sizeof(line), "%s: %.2f ms  |  %s: %.2f ms",
                          tr("帧时间", "Frame"), g_ui_ft_now, tr("均", "Avg"), g_ui_ft_avg);
            shadow_line(line, ImVec4(0.92f, 0.94f, 0.98f, 1.00f));

            if (g_ui_up_now > 0.0f)
            {
                std::snprintf(line, sizeof(line), "%s: %.2f ms  |  %s: %.2f ms",
                              tr("上采样", "Upscaler"), g_ui_up_now, tr("均", "Avg"), g_ui_up_avg);
            }
            else
            {
                std::snprintf(line, sizeof(line), "%s: -", tr("上采样", "Upscaler"));
            }
            shadow_line(line, ImVec4(0.86f, 0.94f, 1.00f, 1.00f));

            float samples[FpsTracker::kGraphPoints] {};
            g_fps.graph_ms(samples);
            float max_ms = 20.0f;
            for (float v : samples)
                if (v > max_ms) max_ms = v;
            ImGui::PlotLines("##fps_mini_plot", samples, static_cast<int>(FpsTracker::kGraphPoints),
                             0, nullptr, 0.0f, std::min(max_ms * 1.15f, 80.0f),
                             ImVec2(-1.0f, 36.0f * g_panel_scale));
        }
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
}

// ---- 定制 DX11 DrawData 渲染（保存/恢复完整 D3D11 状态）----

void render_imgui_draw_data_locked(ID3D11DeviceContext *ctx,
                                   ID3D11RenderTargetView *rtv,
                                   ImDrawData *draw_data,
                                   bool is_hdr10,
                                   bool target_is_srgb,
                                   bool premul_out)
{
    if (ctx == nullptr || rtv == nullptr || draw_data == nullptr)
        return;
    if (draw_data->DisplaySize.x <= 0.0f || draw_data->DisplaySize.y <= 0.0f ||
        draw_data->TotalVtxCount <= 0 || draw_data->TotalIdxCount <= 0)
        return;

    // 扩容 VB / IB
    if (!g_vb || g_vb_cap < draw_data->TotalVtxCount)
    {
        g_vb.Reset();
        g_vb_cap = draw_data->TotalVtxCount + 5000;
        D3D11_BUFFER_DESC bd {};
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.ByteWidth = static_cast<UINT>(g_vb_cap) * sizeof(ImDrawVert);
        bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(g_device->CreateBuffer(&bd, nullptr, &g_vb)) || !g_vb)
            return;
    }
    if (!g_ib || g_ib_cap < draw_data->TotalIdxCount)
    {
        g_ib.Reset();
        g_ib_cap = draw_data->TotalIdxCount + 10000;
        D3D11_BUFFER_DESC bd {};
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.ByteWidth = static_cast<UINT>(g_ib_cap) * sizeof(ImDrawIdx);
        bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(g_device->CreateBuffer(&bd, nullptr, &g_ib)) || !g_ib)
            return;
    }

    // 写入顶点/索引
    D3D11_MAPPED_SUBRESOURCE vtx_map {}, idx_map {};
    if (FAILED(ctx->Map(g_vb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &vtx_map)))
        return;
    if (FAILED(ctx->Map(g_ib.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &idx_map)))
    {
        ctx->Unmap(g_vb.Get(), 0);
        return;
    }
    auto *vtx_dst = static_cast<ImDrawVert *>(vtx_map.pData);
    auto *idx_dst = static_cast<ImDrawIdx *>(idx_map.pData);
    for (int n = 0; n < draw_data->CmdListsCount; ++n)
    {
        const ImDrawList *cmd_list = draw_data->CmdLists[n];
        std::memcpy(vtx_dst, cmd_list->VtxBuffer.Data,
                    static_cast<std::size_t>(cmd_list->VtxBuffer.Size) * sizeof(ImDrawVert));
        std::memcpy(idx_dst, cmd_list->IdxBuffer.Data,
                    static_cast<std::size_t>(cmd_list->IdxBuffer.Size) * sizeof(ImDrawIdx));
        vtx_dst += cmd_list->VtxBuffer.Size;
        idx_dst += cmd_list->IdxBuffer.Size;
    }
    ctx->Unmap(g_vb.Get(), 0);
    ctx->Unmap(g_ib.Get(), 0);

    // 写入 VS 正交矩阵与 PS 色彩空间参数
    {
        D3D11_MAPPED_SUBRESOURCE cb_map {};
        if (SUCCEEDED(ctx->Map(g_vs_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &cb_map)))
        {
            const float L = draw_data->DisplayPos.x;
            const float R = draw_data->DisplayPos.x + draw_data->DisplaySize.x;
            const float T = draw_data->DisplayPos.y;
            const float B = draw_data->DisplayPos.y + draw_data->DisplaySize.y;
            const float mvp[4][4] = {
                { 2.0f / (R - L),    0.0f,              0.0f, 0.0f },
                { 0.0f,              2.0f / (T - B),    0.0f, 0.0f },
                { 0.0f,              0.0f,              0.5f, 0.0f },
                { (R + L) / (L - R), (T + B) / (B - T), 0.5f, 1.0f },
            };
            std::memcpy(cb_map.pData, mvp, sizeof(mvp));
            ctx->Unmap(g_vs_cb.Get(), 0);
        }
    }
    {
        D3D11_MAPPED_SUBRESOURCE cb_map {};
        if (SUCCEEDED(ctx->Map(g_ps_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &cb_map)))
        {
            PsConstBuffer p {};
            p.is_hdr10_pq = is_hdr10 ? 1.0f : 0.0f;
            p.target_is_srgb = target_is_srgb ? 1.0f : 0.0f;
            p.premul_out = premul_out ? 1.0f : 0.0f;
            p.hdr_white_nits = 203.0f;
            std::memcpy(cb_map.pData, &p, sizeof(p));
            ctx->Unmap(g_ps_cb.Get(), 0);
        }
    }

    // 保存完整 D3D11 状态
    struct StateBackup
    {
        UINT scissor_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        UINT vp_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        D3D11_RECT scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] {};
        D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] {};
        ID3D11RasterizerState *rs = nullptr;
        ID3D11BlendState *blend = nullptr;
        FLOAT blend_factor[4] {};
        UINT sample_mask = 0;
        UINT stencil_ref = 0;
        ID3D11DepthStencilState *dss = nullptr;
        ID3D11ShaderResourceView *ps_srv = nullptr;
        ID3D11SamplerState *ps_samp = nullptr;
        ID3D11Buffer *ps_cb1 = nullptr;
        ID3D11PixelShader *ps = nullptr;
        ID3D11VertexShader *vs = nullptr;
        ID3D11GeometryShader *gs = nullptr;
        ID3D11HullShader *hs = nullptr;
        ID3D11DomainShader *ds = nullptr;
        ID3D11Buffer *vs_cb0 = nullptr;
        D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
        ID3D11Buffer *ib = nullptr;
        ID3D11Buffer *vb = nullptr;
        DXGI_FORMAT ib_fmt = DXGI_FORMAT_UNKNOWN;
        UINT ib_off = 0, vb_stride = 0, vb_off = 0;
        ID3D11InputLayout *il = nullptr;
        ID3D11RenderTargetView *rtvs[4] {};
        ID3D11DepthStencilView *dsv = nullptr;
    } old {};

    ctx->RSGetScissorRects(&old.scissor_count, old.scissors);
    ctx->RSGetViewports(&old.vp_count, old.vps);
    ctx->RSGetState(&old.rs);
    ctx->OMGetBlendState(&old.blend, old.blend_factor, &old.sample_mask);
    ctx->OMGetDepthStencilState(&old.dss, &old.stencil_ref);
    ctx->OMGetRenderTargets(4, old.rtvs, &old.dsv);
    ctx->PSGetShaderResources(0, 1, &old.ps_srv);
    ctx->PSGetSamplers(0, 1, &old.ps_samp);
    ctx->PSGetConstantBuffers(1, 1, &old.ps_cb1);
    ctx->PSGetShader(&old.ps, nullptr, nullptr);
    ctx->VSGetShader(&old.vs, nullptr, nullptr);
    ctx->VSGetConstantBuffers(0, 1, &old.vs_cb0);
    ctx->GSGetShader(&old.gs, nullptr, nullptr);
    ctx->HSGetShader(&old.hs, nullptr, nullptr);
    ctx->DSGetShader(&old.ds, nullptr, nullptr);
    ctx->IAGetPrimitiveTopology(&old.topo);
    ctx->IAGetIndexBuffer(&old.ib, &old.ib_fmt, &old.ib_off);
    ctx->IAGetVertexBuffers(0, 1, &old.vb, &old.vb_stride, &old.vb_off);
    ctx->IAGetInputLayout(&old.il);

    // 绑定 ImGui 管线
    D3D11_VIEWPORT vp {};
    vp.Width = draw_data->DisplaySize.x;
    vp.Height = draw_data->DisplaySize.y;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    ctx->RSSetViewports(1, &vp);

    const UINT stride = sizeof(ImDrawVert);
    const UINT offset = 0;
    ID3D11Buffer *vb_ptr = g_vb.Get();
    ctx->IASetInputLayout(g_il.Get());
    ctx->IASetVertexBuffers(0, 1, &vb_ptr, &stride, &offset);
    ctx->IASetIndexBuffer(g_ib.Get(),
                          sizeof(ImDrawIdx) == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT, 0);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    ID3D11Buffer *vs_cb_ptr = g_vs_cb.Get();
    ID3D11Buffer *ps_cb_ptr = g_ps_cb.Get();
    ID3D11SamplerState *samp_ptr = g_font_sampler.Get();
    ctx->VSSetShader(g_vs.Get(), nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, &vs_cb_ptr);
    ctx->PSSetShader(g_ps.Get(), nullptr, 0);
    ctx->PSSetConstantBuffers(1, 1, &ps_cb_ptr);
    ctx->PSSetSamplers(0, 1, &samp_ptr);
    ctx->GSSetShader(nullptr, nullptr, 0);
    ctx->HSSetShader(nullptr, nullptr, 0);
    ctx->DSSetShader(nullptr, nullptr, 0);

    const float blend_f[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    ctx->OMSetBlendState(premul_out ? g_blend_premul_rgba.Get() : g_blend_sdr.Get(),
                         blend_f, 0xFFFFFFFFu);
    ctx->OMSetDepthStencilState(g_dss.Get(), 0);
    ctx->RSSetState(g_rs.Get());

    ID3D11RenderTargetView *target = rtv;
    if (g_cb.orig_om_set_rt != nullptr)
        g_cb.orig_om_set_rt(ctx, 1, &target, nullptr);
    else
        ctx->OMSetRenderTargets(1, &target, nullptr);

    int vtx_offset = 0;
    int idx_offset = 0;
    const ImVec2 clip_off = draw_data->DisplayPos;
    for (int n = 0; n < draw_data->CmdListsCount; ++n)
    {
        const ImDrawList *cmd_list = draw_data->CmdLists[n];
        for (int cmd_i = 0; cmd_i < cmd_list->CmdBuffer.Size; ++cmd_i)
        {
            const ImDrawCmd *pcmd = &cmd_list->CmdBuffer[cmd_i];
            if (pcmd->UserCallback != nullptr)
            {
                if (pcmd->UserCallback != ImDrawCallback_ResetRenderState)
                    pcmd->UserCallback(cmd_list, pcmd);
                continue;
            }
            const D3D11_RECT r = {
                static_cast<LONG>(pcmd->ClipRect.x - clip_off.x),
                static_cast<LONG>(pcmd->ClipRect.y - clip_off.y),
                static_cast<LONG>(pcmd->ClipRect.z - clip_off.x),
                static_cast<LONG>(pcmd->ClipRect.w - clip_off.y),
            };
            if (r.right <= r.left || r.bottom <= r.top)
                continue;
            ctx->RSSetScissorRects(1, &r);

            ID3D11ShaderResourceView *srv = reinterpret_cast<ID3D11ShaderResourceView *>(pcmd->GetTexID());
            ctx->PSSetShaderResources(0, 1, &srv);

            if (g_cb.orig_draw_indexed != nullptr)
                g_cb.orig_draw_indexed(ctx, pcmd->ElemCount,
                                       pcmd->IdxOffset + static_cast<UINT>(idx_offset),
                                       static_cast<INT>(pcmd->VtxOffset) + vtx_offset);
            else
                ctx->DrawIndexed(pcmd->ElemCount,
                                 pcmd->IdxOffset + static_cast<UINT>(idx_offset),
                                 static_cast<INT>(pcmd->VtxOffset) + vtx_offset);
        }
        idx_offset += cmd_list->IdxBuffer.Size;
        vtx_offset += cmd_list->VtxBuffer.Size;
    }

    // 还原完整 D3D11 状态并释放引用
    if (g_cb.orig_om_set_rt != nullptr)
        g_cb.orig_om_set_rt(ctx, 4, old.rtvs, old.dsv);
    else
        ctx->OMSetRenderTargets(4, old.rtvs, old.dsv);
    for (ID3D11RenderTargetView *r : old.rtvs)
        if (r != nullptr) r->Release();
    if (old.dsv != nullptr) old.dsv->Release();

    ctx->RSSetScissorRects(old.scissor_count, old.scissors);
    ctx->RSSetViewports(old.vp_count, old.vps);
    ctx->RSSetState(old.rs); if (old.rs) old.rs->Release();
    ctx->OMSetBlendState(old.blend, old.blend_factor, old.sample_mask); if (old.blend) old.blend->Release();
    ctx->OMSetDepthStencilState(old.dss, old.stencil_ref); if (old.dss) old.dss->Release();
    ctx->PSSetShaderResources(0, 1, &old.ps_srv); if (old.ps_srv) old.ps_srv->Release();
    ctx->PSSetSamplers(0, 1, &old.ps_samp); if (old.ps_samp) old.ps_samp->Release();
    ctx->PSSetConstantBuffers(1, 1, &old.ps_cb1); if (old.ps_cb1) old.ps_cb1->Release();
    ctx->PSSetShader(old.ps, nullptr, 0); if (old.ps) old.ps->Release();
    ctx->VSSetShader(old.vs, nullptr, 0); if (old.vs) old.vs->Release();
    ctx->VSSetConstantBuffers(0, 1, &old.vs_cb0); if (old.vs_cb0) old.vs_cb0->Release();
    ctx->GSSetShader(old.gs, nullptr, 0); if (old.gs) old.gs->Release();
    ctx->HSSetShader(old.hs, nullptr, 0); if (old.hs) old.hs->Release();
    ctx->DSSetShader(old.ds, nullptr, 0); if (old.ds) old.ds->Release();
    ctx->IASetPrimitiveTopology(old.topo);
    ctx->IASetIndexBuffer(old.ib, old.ib_fmt, old.ib_off); if (old.ib) old.ib->Release();
    ctx->IASetVertexBuffers(0, 1, &old.vb, &old.vb_stride, &old.vb_off); if (old.vb) old.vb->Release();
    ctx->IASetInputLayout(old.il); if (old.il) old.il->Release();
}

void render_on_target_impl(ID3D11DeviceContext *ctx,
                           ID3D11RenderTargetView *explicit_rtv,
                           ID3D11Texture2D *target_tex,
                           std::uint32_t width,
                           std::uint32_t height,
                           bool is_hdr10,
                           bool target_is_srgb,
                           bool premul_out,
                           bool already_polled) noexcept
{
    if (!g_enabled_fast.load(std::memory_order_acquire) ||
        g_detached.load(std::memory_order_acquire))
        return;

    // 2026-12-28（热路径关闭态时间节流）：OSD 与 FPS 浮窗均关闭时，大多数帧仅读 GetTickCount64() + 原子值早退；
    // 约每 30 ms 无锁采样一次 NtUserGetAsyncKeyState（绕过 OptiScaler 钩子），仅边沿变化时加锁
    // （WM_KEYDOWN 仍 0 ms 响应），消除每帧 g_mutex + GetForegroundWindow + 系统调用开销。
    bool prechecked_down = false;
    if (!g_menu_visible.load(std::memory_order_acquire) &&
        !g_show_fps.load(std::memory_order_acquire))
    {
        if (already_polled)
            return;
        if (!closed_state_hotkey_needs_lock(prechecked_down))
            return;
    }

    std::lock_guard lock(g_mutex);
    if (!already_polled)
        poll_hotkey_and_tick_locked(prechecked_down);

    const bool menu_open = g_menu_visible.load(std::memory_order_acquire);
    const bool fps_open = g_show_fps.load(std::memory_order_acquire);
    if (!menu_open && !fps_open)
        return;
    if (ctx == nullptr || width == 0 || height == 0)
        return;

    ID3D11Device *device = nullptr;
    ctx->GetDevice(&device);
    if (device == nullptr)
        return;

    // 刷新分辨率与缩放
    if (width != g_last_dw || height != g_last_dh)
    {
        g_last_dw = width;
        g_last_dh = height;
        g_panel_scale = compute_auto_scale(width, height);
        g_need_initial_place = true;
        g_need_fps_place = true;
    }

    ensure_imgui_context_locked(g_hwnd);
    if (g_imgui_ctx == nullptr)
    {
        device->Release();
        return;
    }
    ScopedImGuiContext sc(g_imgui_ctx);

    if (!ensure_pipeline_locked(device, g_panel_scale))
    {
        device->Release();
        return;
    }

    // 准备目标 RTV（若未传 explicit_rtv，复用缓存 RTV，仅纹理或 sRGB 标志变化时重建，ResizeBuffers 前释放）
    ID3D11RenderTargetView *rtv = explicit_rtv;
    if (rtv == nullptr && target_tex != nullptr)
    {
        if (g_cached_rtv && g_cached_rtv_tex == target_tex && g_cached_rtv_srgb == target_is_srgb)
        {
            rtv = g_cached_rtv.Get();
        }
        else
        {
            g_cached_rtv.Reset();
            g_cached_rtv_tex = nullptr;
            D3D11_TEXTURE2D_DESC td {};
            target_tex->GetDesc(&td);
            D3D11_RENDER_TARGET_VIEW_DESC rtd {};
            rtd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            switch (td.Format)
            {
            case DXGI_FORMAT_R8G8B8A8_TYPELESS:
                rtd.Format = target_is_srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
                break;
            case DXGI_FORMAT_B8G8R8A8_TYPELESS:
                rtd.Format = target_is_srgb ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM;
                break;
            case DXGI_FORMAT_R10G10B10A2_TYPELESS:
                rtd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
                break;
            default:
                rtd.Format = td.Format;
                break;
            }
            if (SUCCEEDED(device->CreateRenderTargetView(target_tex, &rtd, &g_cached_rtv)) && g_cached_rtv)
            {
                g_cached_rtv_tex = target_tex;
                g_cached_rtv_srgb = target_is_srgb;
                rtv = g_cached_rtv.Get();
            }
        }
    }
    device->Release();
    if (rtv == nullptr)
        return;

    // 2026-12-25（Perf）：按 4 Hz（每 250 ms）刷新运行期快照，消除 FPS 浮窗开启时每帧
    // 3 次 GetModuleHandleW + g_state_mutex + vector/string 堆分配开销。
    const double now_rt = now_ms();
    if (g_cb.query_runtime != nullptr && (now_rt - g_last_rt_query_ms >= 250.0 || g_rt.display_w == 0))
    {
        g_last_rt_query_ms = now_rt;
        g_cb.query_runtime(g_rt);
        const bool opti_now = g_rt.optiscaler_present || (GetModuleHandleW(L"OptiScaler.dll") != nullptr);
        g_optiscaler_present.store(opti_now, std::memory_order_release);
    }
    const bool opti = g_optiscaler_present.load(std::memory_order_acquire);

    // 未注入 OptiScaler 且菜单打开时持续解除 ClipCursor（防止游戏每帧重新锁死光标）
    if (menu_open && !opti)
        ClipCursor(nullptr);

    ImGuiIO &io = ImGui::GetIO();
    // 仅菜单打开时需要 Win32 键鼠轮询；仅 FPS 浮窗可见时跳过 ImGui_ImplWin32_NewFrame 系统调用。
    if (menu_open && g_imgui_hwnd != nullptr)
    {
        ImGui_ImplWin32_NewFrame();
    }
    else
    {
        const double dt = g_fps.frame_ms_latest();
        io.DeltaTime = (dt > 0.1 && dt < 1000.0) ? static_cast<float>(dt / 1000.0) : (1.0f / 60.0f);
    }
    io.DisplaySize = ImVec2(static_cast<float>(width), static_cast<float>(height));
    io.MouseDrawCursor = (menu_open && !opti);

    // 2026-12-25（Fix OptiScaler 共存无法点击）：
    // OptiScaler 在首次 Present 后安装顶层 WndProc，打开菜单时会吞掉所有 WM_LBUTTONDOWN/UP/MOUSEMOVE，
    // 导致下层的 osd_wndproc 收不到鼠标点击。改由每帧直接通过 GetCursorPos + GetAsyncKeyState
    // 同步坐标与面板内鼠标按键给 ImGui，彻底绕过顶层 WndProc 吞消息，同时不干扰 OptiScaler 面板操作。
    if (menu_open && g_hwnd != nullptr)
    {
        POINT pt {};
        RECT cr {};
        if (read_cursor_pos_raw(&pt) && ScreenToClient(g_hwnd, &pt) && GetClientRect(g_hwnd, &cr))
        {
            const float cw = static_cast<float>(std::max<LONG>(1, cr.right - cr.left));
            const float ch = static_cast<float>(std::max<LONG>(1, cr.bottom - cr.top));
            const float mx = static_cast<float>(pt.x) * (static_cast<float>(width) / cw);
            const float my = static_cast<float>(pt.y) * (static_cast<float>(height) / ch);
            io.AddMousePosEvent(mx, my);

            if (opti)
            {
                static bool s_opti_drag_active = false;
                const bool ldown = (read_async_key_state_raw(VK_LBUTTON) & 0x8000) != 0;
                const bool rdown = (read_async_key_state_raw(VK_RBUTTON) & 0x8000) != 0;
                const bool mdown = (read_async_key_state_raw(VK_MBUTTON) & 0x8000) != 0;
                const bool popup_open = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
                const bool in_fps_rect = fps_open && !g_cfg.fb_osd_fps_locked &&
                                         g_last_fps_rect.contains(mx, my);
                const bool in_our_rect = g_last_panel_rect.contains(mx, my) || in_fps_rect;
                if (!ldown)
                    s_opti_drag_active = false;
                else if (in_our_rect || popup_open)
                    s_opti_drag_active = true;

                const bool allow_input = in_our_rect || popup_open || s_opti_drag_active;
                io.AddMouseButtonEvent(0, allow_input && ldown);
                io.AddMouseButtonEvent(1, allow_input && rdown);
                io.AddMouseButtonEvent(2, allow_input && mdown);
            }
        }
    }

    ImGui::NewFrame();
    if (menu_open)
        build_menu_window_locked(width, height);
    if (fps_open)
        build_fps_window_locked(width, height, menu_open);
    ImGui::Render();

    // 更新无锁命中标志供 WndProc（已注入 OptiScaler 时仅拦截面板与未锁定浮窗内鼠标）
    const bool in_fps_hit = fps_open && !g_cfg.fb_osd_fps_locked &&
                            g_last_fps_rect.contains(io.MousePos.x, io.MousePos.y);
    const bool in_panel = menu_open &&
                          (io.WantCaptureMouse ||
                           g_last_panel_rect.contains(io.MousePos.x, io.MousePos.y) ||
                           in_fps_hit);
    g_want_capture_mouse.store(in_panel, std::memory_order_release);

    render_imgui_draw_data_locked(ctx, rtv, ImGui::GetDrawData(),
                                  is_hdr10, target_is_srgb, premul_out);
}

} // namespace

// ---- 对外接口 ----

void configure(bool enabled,
               const std::wstring &ini_path,
               const EditableConfig &initial_cfg,
               const Callbacks &cb)
{
    std::lock_guard lock(g_mutex);
    g_ini_path = ini_path;
    g_cfg = initial_cfg;
    g_applied_cfg = initial_cfg;
    g_saved_cfg = initial_cfg;
    g_cb = cb;
    g_show_fps.store(initial_cfg.fb_osd_show_fps, std::memory_order_release);
    g_enabled_fast.store(enabled && !g_detached.load(std::memory_order_acquire),
                         std::memory_order_release);
    g_optiscaler_present.store(GetModuleHandleW(L"OptiScaler.dll") != nullptr,
                               std::memory_order_release);
}

bool enabled() noexcept
{
    return g_enabled_fast.load(std::memory_order_acquire);
}

bool should_render() noexcept
{
    return g_enabled_fast.load(std::memory_order_acquire) &&
           (g_menu_visible.load(std::memory_order_acquire) ||
            g_show_fps.load(std::memory_order_acquire));
}

void on_hwnd_seen(HWND hwnd) noexcept
{
    if (hwnd == nullptr || g_detached.load(std::memory_order_acquire))
        return;
    // 2026-12-26（热路径零锁早退）：已挂接同一 HWND 时无锁直接返回，避免纯 D3D11 Present 每帧抢 g_mutex。
    if (g_subclassed_hwnd.load(std::memory_order_acquire) == hwnd)
        return;
    std::lock_guard lock(g_mutex);
    if (g_hwnd == hwnd && g_subclassed)
    {
        g_subclassed_hwnd.store(hwnd, std::memory_order_release);
        return;
    }
    if (g_subclassed && g_hwnd != nullptr)
    {
        const WNDPROC prev = g_orig_wndproc.exchange(nullptr, std::memory_order_acq_rel);
        if (prev != nullptr)
            SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(prev));
        g_subclassed = false;
        g_subclassed_hwnd.store(nullptr, std::memory_order_release);
    }
    g_hwnd = hwnd;
    // 先预置当前 WndProc，避免 SetWindowLongPtrW 生效瞬间窗口线程进入 osd_wndproc 读到空指针。
    const WNDPROC pre = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(hwnd, GWLP_WNDPROC));
    if (pre != nullptr && pre != &osd_wndproc)
        g_orig_wndproc.store(pre, std::memory_order_release);
    const WNDPROC orig = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&osd_wndproc)));
    if (orig != nullptr && orig != &osd_wndproc)
    {
        g_orig_wndproc.store(orig, std::memory_order_release);
        g_subclassed = true;
        g_subclassed_hwnd.store(hwnd, std::memory_order_release);
        log_line("bridge_osd wndproc_installed");
    }
}

void set_pcl_ping_observer(UINT msg, void (*cb)() noexcept) noexcept
{
    // 2027-01-01（PCL Ping 写侧串行化）：与 clear_pcl_ping_observer_if 串行化 NgxDlssG / NgxReflex 的注册与清理；
    // 热路径 osd_wndproc 与卸载路径 shutdown_on_detach 保持无锁原子读，绝不获取此锁。
    std::lock_guard ctl_lock(g_pcl_ping_ctl_mutex);
    // 2026-12-27（DLSS-G PCL Ping 握手）：发布顺序保证 WndProc 在看到非零 msg 时不会读到旧 cb；
    // 清零时先清 msg 再清 cb，避免与窗口线程并发时调用正在失效的观察者。
    if (msg == 0u || cb == nullptr)
    {
        g_pcl_ping_msg.store(0u, std::memory_order_release);
        g_pcl_ping_cb.store(nullptr, std::memory_order_release);
        return;
    }
    g_pcl_ping_msg.store(0u, std::memory_order_release);
    g_pcl_ping_cb.store(cb, std::memory_order_release);
    g_pcl_ping_msg.store(msg, std::memory_order_release);
}

void clear_pcl_ping_observer_if(void (*expected_cb)() noexcept) noexcept
{
    // 2027-01-01（PCL Ping 握手隔离）：仅当当前 observer 仍属于调用方时才清零，
    // 避免 NgxDlssG 与 NgxReflex 互相误清对方的 WndProc 观察者；先清 msg 再清 cb 保持既有发布顺序。
    std::lock_guard ctl_lock(g_pcl_ping_ctl_mutex);
    if (expected_cb != nullptr &&
        g_pcl_ping_cb.load(std::memory_order_acquire) == expected_cb)
    {
        g_pcl_ping_msg.store(0u, std::memory_order_release);
        g_pcl_ping_cb.store(nullptr, std::memory_order_release);
    }
}

void render_on_target(ID3D11DeviceContext *ctx,
                      ID3D11RenderTargetView *explicit_rtv,
                      ID3D11Texture2D *target_tex,
                      std::uint32_t width,
                      std::uint32_t height,
                      bool is_hdr10,
                      bool target_is_srgb,
                      bool premul_out) noexcept
{
    try
    {
        render_on_target_impl(ctx, explicit_rtv, target_tex, width, height,
                              is_hdr10, target_is_srgb, premul_out, false);
    }
    catch (...)
    {
    }
}

void render_on_swapchain(IDXGISwapChain *swapchain, bool is_hdr10) noexcept
{
    if (!g_enabled_fast.load(std::memory_order_acquire) ||
        g_detached.load(std::memory_order_acquire) ||
        swapchain == nullptr)
        return;

    // 2026-12-28（纯 D3D11 关闭态约 30 ms 无锁预检）：菜单与 FPS 浮窗均关闭时，
    // 按时间门控采样 NtUserGetAsyncKeyState（绕过 OptiScaler 钩子，WM_KEYDOWN 仍实时响应）；
    // 稳态零锁零原子写，仅在按键边沿变化时取 g_mutex 交由 poll_hotkey_and_tick_locked 处理。
    if (!should_render())
    {
        bool prechecked_down = false;
        if (!closed_state_hotkey_needs_lock(prechecked_down))
            return;
        std::lock_guard lock(g_mutex);
        poll_hotkey_and_tick_locked(prechecked_down);
        if (!should_render())
            return;
    }
    else
    {
        std::lock_guard lock(g_mutex);
        poll_hotkey_and_tick_locked();
        if (!should_render())
            return;
    }

    ComPtr<ID3D11Texture2D> bb;
    if (FAILED(swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                    reinterpret_cast<void **>(bb.GetAddressOf()))) || !bb)
        return;
    ComPtr<ID3D11Device> dev;
    bb->GetDevice(&dev);
    if (!dev)
        return;
    ComPtr<ID3D11DeviceContext> ctx;
    dev->GetImmediateContext(&ctx);
    if (!ctx)
        return;

    D3D11_TEXTURE2D_DESC td {};
    bb->GetDesc(&td);
    const bool srgb = !is_hdr10 && (td.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                                    td.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
    render_on_target_impl(ctx.Get(), nullptr, bb.Get(), td.Width, td.Height,
                          is_hdr10, srgb, false, true);
}

void on_swapchain_resize() noexcept
{
    if (g_detached.load(std::memory_order_acquire))
        return;
    std::lock_guard lock(g_mutex);
    g_cached_rtv.Reset();
    g_cached_rtv_tex = nullptr;
}

void shutdown_on_detach(bool process_exiting) noexcept
{
    // 2026-12-27（DLSS-G PCL Ping 握手）：退出/卸载顶部无条件清零（纯原子操作，loader-lock 安全）。
    g_pcl_ping_msg.store(0u, std::memory_order_release);
    g_pcl_ping_cb.store(nullptr, std::memory_order_release);
    g_detached.store(true, std::memory_order_release);
    g_enabled_fast.store(false, std::memory_order_release);
    g_menu_visible.store(false, std::memory_order_release);
    g_show_fps.store(false, std::memory_order_release);

    if (process_exiting)
    {
        // loader-lock 安全：绝不调 Release / ImGui::DestroyContext / SetWindowLongPtr
        detach_d3d_on_exit();
        return;
    }

    std::lock_guard lock(g_mutex);
    if (g_subclassed && g_hwnd != nullptr)
    {
        const WNDPROC prev = g_orig_wndproc.exchange(nullptr, std::memory_order_acq_rel);
        if (prev != nullptr)
            SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(prev));
        g_subclassed = false;
        g_subclassed_hwnd.store(nullptr, std::memory_order_release);
    }
    release_d3d_resources();
    if (g_imgui_ctx != nullptr)
    {
        ScopedImGuiContext sc(g_imgui_ctx);
        if (g_imgui_hwnd != nullptr)
        {
            ImGui_ImplWin32_Shutdown();
            g_imgui_hwnd = nullptr;
        }
        ImGui::DestroyContext(g_imgui_ctx);
        g_imgui_ctx = nullptr;
    }
}

} // namespace bridge_osd
