#pragma once
// ============================================================================
// NameplateOverlay — NPC 名牌拖影全后端根治：超分前分流到透明 OverlayRT（保留原 DSV）
//                  + 超分后 Premultiplied Alpha 合成到超分输出纹理
//
// 背景（2026-12-18）：
//   NPC 世界空间名牌（UGUI UI.Text）画在 FSR 输入 ColorRT 里，自身无 MV、不写深度，
//   在雪地等高对比背景下会被 FSR4 / DLSS 的解遮挡失效与历史重投影烙出残影；
//   实机 4/4 帧取证（nameplate_probe_frame_1..4.txt）确认：
//     · 唯一写入 FSR color_tex 的半透明 DrawCall 固定为 seq=N-4：
//       cnt=120, PS=0xccc735233e5fa9a1, VS=0x1a431919ae9d87f0,
//       Blend=SRC_ALPHA/INV_SRC_ALPHA/ADD (alpha: SRC_ALPHA/INV_SRC_ALPHA/ADD),
//       DSS=GREATER_EQUAL/WRITE_ZERO, DSV=fmt20,
//       SRV[0]=1024x1024:fmt65 (A8_UNORM 字体图集), SRV[1]=480x270:fmt26, SRV[2]=480x270:fmt60；
//   本模块在 D3D11 绘制层把该名牌从 ColorRT 摘到一张同尺寸透明 OverlayRT（保留原 DSV 以完整保留
//   柱子/墙体遮挡），待超分输出写完后（FSR4 同步/异步、DLSS NGX、原生回退）以 Premultiplied Alpha
//   叠回超分输出纹理，从物理上切断拖影源，全后端一次根除。
//
// 线程/热路径约定：
//   · bound_fsr_color() 只做单次 relaxed atomic 读（绝大多数 DrawCall 零 COM、零锁）；
//   · 重入安全：内部 OMSetRenderTargets / Draw 一律调用桥传入的原始未挂钩函数指针；
//   · 生命周期：DLL_PROCESS_DETACH 只调 shutdown_on_detach()（仅写原子标志，不取阻塞锁、
//     不释放 D3D COM，符合 loader-lock 纪律）。
// ============================================================================

#include <cstddef>
#include <cstdint>
#include <string>

struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
struct ID3D11DepthStencilView;
struct ID3D11Texture2D;
struct ID3D11BlendState;

namespace nameplate_overlay
{

using OriginalOmSetRenderTargetsFn = void(STDMETHODCALLTYPE *)(
    ID3D11DeviceContext *,
    UINT,
    ID3D11RenderTargetView *const *,
    ID3D11DepthStencilView *);
using OriginalDrawFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT);
using LogFn = void (*)(const std::string &line);

void configure(bool enabled,
               OriginalOmSetRenderTargetsFn orig_om_set_rt,
               OriginalDrawFn orig_draw,
               LogFn log_fn);
void set_enabled(bool enabled);
bool enabled();
// 2026-12-18（display 原生清晰模式）：默认 true；置 false 退回 render-size OverlayRT 双线性放大（A/B 对比用）。
void set_hires_enabled(bool enabled);
bool hires_enabled();

// 仅停用标志，无阻塞锁、不释放 D3D COM（DLL_PROCESS_DETACH 安全）。
void shutdown_on_detach();

// 在 try_fb_upscale_draw 识别到 color_tex 时登记（4 槽环形表，支持多机位/双缓冲）。
void note_fsr_color_texture(ID3D11Texture2D *color_tex,
                            std::uint32_t render_w,
                            std::uint32_t render_h,
                            std::uint32_t display_w,
                            std::uint32_t display_h);

// 在 hooked_om_set_render_targets / hooked_om_set_render_targets_and_uavs 调用：
// 用 16 槽 rtv_ptr -> tex_ptr 缓存（命中时 0 COM 调用；首见时 1 次 GetResource + Release），
// 更新原子变量 g_bound_fsr_color（若 rtvs[0] 对应已知 fsr_color_tex 则存其指针，否则清 0）。
void on_om_set_render_targets(UINT count, ID3D11RenderTargetView *const *rtvs,
                              ID3D11DepthStencilView *dsv);

// 2026-12-24（Perf #20）：在 hooked_om_set_blend_state 调用，维护无锁 BlendState 候选标志，
// 让非 SRC_ALPHA/INV_SRC_ALPHA 绘制在 bound_fsr_color() 处零 COM 早退。
void on_om_set_blend_state(ID3D11BlendState *blend_state);

// 热路径快判：单次 relaxed atomic 读，非 0 表示当前 RTV[0] 绑定着已知 fsr_color_tex。
std::uint64_t bound_fsr_color();

// 当 bound_fsr_color() != 0 且 count != 3 时由 hooked_draw_indexed / hooked_draw 调用：
// 1) 复核 OMGetRenderTargets(rtv_count==1, rtv0==bound_color_key, dsv!=nullptr)；
// 2) 复核 OMGetBlendState(BlendEnable==TRUE, SrcBlend==SRC_ALPHA, DestBlend==INV_SRC_ALPHA, BlendOp==ADD)；
// 3) 复核 OMGetDepthStencilState(DepthWriteMask==ZERO)；
// 4) 命中后，取得/懒建/首写清零本帧对应 bound_color_key 的 OverlaySlot（4 槽 R16G16B16A16_FLOAT 池）；
// 5) 通过 orig_om_set_rt 将 RTV[0] 临时换为 slot.rtv（保持原 DSV 不动！），并换用 Premultiplied Alpha
//    累积态 BlendState（Src=SRC_ALPHA, Dst=INV_SRC_ALPHA, Op=ADD; SrcA=ONE, DstA=INV_SRC_ALPHA, OpA=ADD;
//    Mask=0x0F；对应 dst.rgb += src.rgb*src.a + dst.rgb*(1-src.a)，dst.a += src.a + dst.a*(1-src.a)）；
// 6) 调用 execute_draw()（由调用方回调原 g_original_draw_indexed / g_original_draw）；
// 7) 还原原 RTV[0]（含原 DSV）、原 BlendState（含原 BlendFactor / SampleMask），返回 true。
//    任一校验不通过或创建失败则 fail-open 返回 false（调用方照常执行原 draw）。
bool try_redirect_draw(ID3D11DeviceContext *context,
                       std::uint64_t bound_color_key,
                       void (*execute_draw)(void *user),
                       void *user);

// 在 try_fb_upscale_draw 准备 dispatch 时调用：
// 摘取当前 color_tex 对应的本帧待合成槽位 token（1..4；若本帧无名牌写入返回 0）。
std::uint32_t take_pending_token(ID3D11Texture2D *color_tex);

// dispatch 失败或走原生回退时把 token 放回，供原生回退路径合成使用。
void put_back_token(ID3D11Texture2D *color_tex, std::uint32_t token);

// 2026-12-30（Issue #45）：绑定本帧 render-size 像素 jitter 到已摘取的 in_flight 槽位。
void set_token_jitter(std::uint32_t token,
                      float jitter_x,
                      float jitter_y,
                      std::uint32_t render_w,
                      std::uint32_t render_h);

// 在 FfxBackend（同步/异步 finish_instance/NGX）写完 output_tex 后，或原生回退 draw 结束后调用：
// 若 token != 0 且有效：完整保存并还原 D3D11 管线状态，把 OverlayRT 以 Premultiplied Alpha 合成到
// output_tex，最后归还槽位（释放引用）。
void composite_and_release(ID3D11DeviceContext *context, ID3D11Texture2D *output_tex, std::uint32_t token);

// FFX 帧生成独立 UI 模式（RegisterUiResourceDX12 / HDR10 MRT 独立 UI / SDR 离屏 UI 重定向）：
// 把 OverlayRT 直接叠入代理的独立 UI RTV（正立布局：底向上的 OverlayRT 需 y_flip）。
//   target_is_srgb：目标 RTV 为 *_SRGB 时做反预乘→srgb_to_linear→乘回，避免硬件二次提亮；
//   dst_over：HDR10 目标已有 2D UI 预乘层时用 DstOver 垫在 2D UI 下方，否则用 SrcOver 写到空目标。
// 完成后归还槽位（释放引用）。
void composite_to_ui_rtv_and_release(ID3D11DeviceContext *context,
                                     ID3D11RenderTargetView *ui_rtv,
                                     std::uint32_t ui_width,
                                     std::uint32_t ui_height,
                                     bool target_is_srgb,
                                     bool y_flip,
                                     bool dst_over,
                                     std::uint32_t token);

// 异常/丢弃 pending 时归还槽位，不泄漏。
void discard_token(std::uint32_t token);

// 诊断热键 F9（VK_F9=120）在诊断构建下实时切换开关，便于实机秒级 A/B 对比。
void poll_diag_toggle_hotkey();

} // namespace nameplate_overlay
