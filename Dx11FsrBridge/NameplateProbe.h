#pragma once
// ============================================================================
// FbNameplateProbe — 诊断探针：单帧 FSR 输入 ColorRT 写入抓录 + 可选 PS 跳过验证
//
// 背景（2026-12-18）：
//   NPC 名字（UGUI UI.Text 世界空间名牌）在雪地等高对比背景下有长拖影；
//   FSR4 可用 FfxNonLinear=1 部分缓解（收紧钳制盒），DLSS 无解。
//   根本原因是名牌在超分输入 ColorRT 内、自身无 MV 且不写深度，解遮挡检测把
//   残影烙进背景历史。物理级全后端根治方案是：
//     ① 超分前：拦截往 ColorRT 画世界空间名牌的 DrawCall，保持 DSV 不变（保留硬件 ZTest），
//        仅把 RTV 临时切到透明 OverlayRT（RGBA16F）；
//     ② 超分后：把 OverlayRT 以 Premultiplied Alpha 叠回 OutputRT。
//
//   在做任何功能代码前，必须先拿到实机 D3D11 现场事实：
//     A. 名牌是否直接画在 FSR 输入 ColorRT 上？
//     B. 它的 PS/VS Hash、索引数、SRV（字体图集）、BlendState、DepthStencilState 是什么？
//     C. 它在 ColorRT 写入序列里的位置（是否紧贴 FSR2 之前）？
//     D. 按 PS Hash 跳过绘制时，名牌是否消失且场景/角色/特效/对话气泡无损？
//
// 启用条件：仅 `DX11FSRBRIDGE_ENABLE_DIAGNOSTICS` 构型由 CMake 加入编译。
// 本模块自身不挂钩，所有调用点都在 Dx11FsrBridge.cpp 的 `#if DX11FSRBRIDGE_ENABLE_DIAGNOSTICS` 内。
//
// 热路径约定（AGENTS.md §二.5）：
//   · is_capturing() / is_skip_active() 只做单次 atomic::load(relaxed)，零锁零 COM；
//   · 只在热键触发的单帧录制期间才读取 D3D11 状态。
//
// ini 键（全部可选，不写默认即可用 F7）：
//   [Dx11FsrBridge]
//   FbNameplateProbeHotkey     = 118（VK_F7；0=禁用热键）
//   FbNameplateProbeSkipHotkey = 119（VK_F8；0=禁用热键）
//   FbNameplateProbeSkipPsHash = 0（十六进制 PS Hash，如 0x1234；0=禁用跳过开关）
// ============================================================================

#include <cstddef>
#include <cstdint>
#include <string>

struct ID3D11DeviceContext;
struct ID3D11PixelShader;
struct ID3D11VertexShader;
struct ID3D11Texture2D;

namespace nameplate_probe
{

struct ShaderLookupInfo
{
    std::uint64_t hash = 0;
    std::size_t size = 0;
};

using PsLookupFn = ShaderLookupInfo (*)(ID3D11PixelShader *ps);
using VsLookupFn = ShaderLookupInfo (*)(ID3D11VertexShader *vs);
using LogFn = void (*)(const std::string &line);

enum class DrawApi : std::uint8_t
{
    DrawIndexed = 0,
    Draw = 1,
    DrawIndexedInstanced = 2,
    DrawInstanced = 3,
};

const char *draw_api_name(DrawApi api);

// 读取 ini 键并保存回调与输出目录。幂等（每次 load_config 可重调）。
void configure(const wchar_t *ini_path,
               const wchar_t *output_dir,
               PsLookupFn ps_lookup,
               VsLookupFn vs_lookup,
               LogFn log_fn);

// 进程卸载清理（仅释放内部状态且不取阻塞锁，可在 DLL_PROCESS_DETACH 调用）。
void shutdown();

// —— 热路径快判（单次 relaxed atomic 读） ——
bool is_capturing();
bool is_skip_active();

// 当前绑定 PS 是否命中 FbNameplateProbeSkipPsHash（仅在 is_skip_active() 为真时由调用方询问）。
bool should_skip_draw(ID3D11DeviceContext *context);

// 在 Draw* 执行之前调用（仅 is_capturing() 为真时进入）。
void record_draw(ID3D11DeviceContext *context,
                 DrawApi api,
                 std::uint32_t count,
                 std::uint32_t instance_count,
                 std::uint32_t start_loc,
                 std::int32_t base_vertex);

// 在 try_fb_upscale_draw 每次 dispatch 之前调用（与 fb_input_dump::on_dispatch 紧邻）：
// 1) 轮询热键上升沿（F7 启动单帧录制 / F8 切换 PS 跳过）；
// 2) 若录制中且已跨过启动后的一次 dispatch，立即结束录制并按 color_tex 标记归属，
//    落盘 `<output_dir>\nameplate_probe_frame_<N>.txt`；
// 3) 若记录缓冲满（> k_max_draws_per_frame），也在本函数收尾落盘。
void on_fsr_dispatch(ID3D11Texture2D *color_tex,
                     ID3D11Texture2D *depth_tex,
                     ID3D11Texture2D *motion_tex,
                     ID3D11Texture2D *output_tex,
                     std::uint32_t render_w,
                     std::uint32_t render_h,
                     std::uint32_t display_w,
                     std::uint32_t display_h,
                     std::uint64_t frame_index);

} // namespace nameplate_probe
