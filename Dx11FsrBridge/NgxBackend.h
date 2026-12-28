// NgxBackend.h —— D3D11 NGX（DLSS Super Resolution）后端
// 与 FfxBackend 完全解耦：不共享全局、不共享 D3D12 设备、不共享已编译 CS。
//
// 【编号】本文件里的 `SDS §x.x`（设计文档章节）、`T-n`（实施任务）、
//   `E0`–`E3`（证据强度：E0 推断 / E1 探针实测 / E2 实机实测 / E3 外部确证）、
//   `D-n`（设计审核发现）均来自本后端的设计基线文档，该文档**不随仓库分发**。
//   含义见 NgxBackend.cpp 文件头的图例；判断可信度看注释旁的具体证据，不要只看编号。
#pragma once
#include <d3d11.h>
#include <cstdint>
#include <string>
#include <vector>
#include <wrl/client.h>
#include "FfxBackend.h"   // ffx::FrameInput / ffx::BackendKind

namespace ngx {

// ---- 配置（由 Dx11FsrBridge.cpp 的 ini 读取点调用，全部幂等，只存值）----
// ★ BackendKind / set_backend() / backend() 归 ffx12（FfxBackend.h），不在这里。
//   理由：分流点在 ffx::dispatch() 体内，该 TU 没有 using ngx::…（第七轮 BLK-4）。
void set_application_id(unsigned long long id);             // NgxApplicationId，默认 1337
void set_feature_dirs(const std::vector<std::wstring> &d);  // NgxFeatureDirs；空 = 自动探测
// FbHdr 两态。mode: 1 = 强制 HDR / 0 = 强制 SDR（默认 0）。
// 2026-12-01（两态化）：原「auto 四级探测链」已整段删除 —— auto / 空 / 无法识别一律由解析层
//   映射成 0 并置 config_warn 的 hdr_mode_invalid 位，原始串随配置快照打印。
//   删除理由（实测证据）：auto 依赖的三级探测（swapchain color space / Windows 显示配置 API /
//   swapchain buffer 格式）在 OptiScaler 存在的机器上读数不可靠，NgxHdr=auto 会出现
//   「同一场景有时 IsHDR=1 有时 =0」的抖动；两态化把选择权完全交回用户，默认 0 与发布 ini 一致。
//   2026-12-19：set_swapchain_hdr 写入的 g_swapchain_hdr_state 现由 want_pq_linear_chain 读取
//   以门控 HDR10（G2084）PQ 线性链；set_swapchain_format 写入点保留（契约 §1.2/§1.3，不得删）。
void set_hdr_mode(int mode, const wchar_t *raw = nullptr, bool invalid = false);  // FbHdr = 1 / 0；auto 等非法值回退 0
void set_swapchain_hdr(bool hdr);            // 由 Dx11FsrBridge 的 SetColorSpace1 hook 调用
// T-8 M4-b：swapchain 后缓冲格式（DXGI_SWAP_CHAIN_DESC::BufferDesc.Format）。
// ★ 为什么需要它：DXGI **没有** GetColorSpace（IDXGISwapChain3 只有
//   CheckColorSpaceSupport / SetColorSpace1），无法主动读回"当前" color space。
//   若游戏从不调用 SetColorSpace1，上面的 set_swapchain_hdr 永远不会被调到 ⇒
//   只能靠 install_swapchain_hooks() 主动读 BufferDesc.Format 补上这一级。
//   2026-11-21（层级修正）：此处原写「作为第二来源」—— 在四级判据里它是 **③**（② 是
//   系统级显示配置探测，与 SetColorSpace1 是否被调用无关）。2026-12-01（两态化）：四级判据已删，
//   本函数降为纯粹的格式记录点，见本文件 set_hdr_mode 的说明。
//   DXGI_FORMAT_UNKNOWN(0) 表示"未知/不参与判定"。
void set_swapchain_format(DXGI_FORMAT f);    // 由 install_swapchain_hooks() 主动调用

// 供 Dx11FsrBridge 的 is_hdr10_color_space 判断「G10 + FP16」组合。
// 返回 0 = 未知（DXGI_FORMAT_UNKNOWN），否则是当前 swapchain 后缓冲格式。
DXGI_FORMAT swapchain_format();
void set_render_preset(int v);                              // NgxRenderPreset，默认 0（跟随 NGX）
void set_upscale_timing_enabled(bool enabled) noexcept;     // OSD/FPS 浮窗超分 GPU 耗时开关
void get_upscale_time_ms(float &latest_ms, float &avg_ms) noexcept;
void set_frame_time_delta(bool on);                         // NgxSetFrameTimeDelta，默认 true
void set_use_reactive_mask(bool on);                        // NgxUseReactiveMask，默认 false
void set_cloth_depth_repair(bool on);                       // NgxClothDepthRepair，默认 false
void set_sr_mv_dequant(bool on);                            // NgxSrMvDequant，默认 false
// NgxDepthScale，默认 1.0。深度提取 CS 的值域归一化倍数（b0.x）。
// ★ 2026-11-17（PR A / A3）：此前 NGX 路径把该系数**硬编码为 1.0**，而 shader
//   本体支持相乘（FbShaderSource.h 的 `* g_depth_scale`），FFX 侧也有
//   set_depth_scale() —— 只有 NGX 分支没用上。原神是 reverse-z 且原始值域约
//   [0, 0.03]，不放大则前后景在数值上几乎不可分，时间累积会把背景当同一平面。
// ⚠️ 默认 1.0 = 与改动前**逐字节等价**，不改变现有行为；是否要非 1.0 需实机 A/B
//   （关/开各跑一次，看 dlss_depth_extract_skipped 与画面拖影）。
void set_depth_scale(float scale);
void set_log_level(int lv);                                 // NgxLogLevel 0..3，默认 1
void set_passthrough(bool on);                              // NgxPassthrough，默认 false
// NgxRefuseUnsupported（#11 阶段 B；默认 false / ini 里 0）——
//   初始化**之前**按 GetFeatureRequirements 的答案拒绝「GPU 架构不支持 / OS 版本过低」的能力：
//   这一局不创建超分实例，按既有 fail-open 交回原生上采样。
// ★ 判定全在 NgxFeatureGate.h 的纯函数里（本 TU 不做位比较），本头只导出「存值」这一个入口。
// ★ 默认 false ⇒ 与引入本键之前**行为等价**（键=0 时多两次 bool 判断与短路）：普通 bool，写于 load_config()、
//   只在持 ffx::g_mutex 的 ensure_init 调用栈内被读（形态纪律见 NgxBackend.cpp 的全局状态块）。
void set_refuse_unsupported(bool on);
// NgxCrossKeyReuse，默认 true（ini 里 1）。语义：instance_key 变了，但建池/建 feature 真正
//   依赖的「render/display 尺寸 + color/output 格式」全等时，**复用**现有资源池与 feature，
//   不销毁重建。false（ini 里 0）⇒ 每次 key 变化都走原来的 destroy + create，与引入该键之前
//   逐字节同一条路径。
// ★ 为什么需要它：destroy_instance() 里的 g_release(feature) 实测 ~502ms（E2），
//   而进出角色界面这类 key 切换的尺寸/格式并不变，销毁重建纯属浪费 ⇒ ~500ms 卡顿 + 短暂黑屏。
void set_cross_key_reuse(bool on);

// NgxZeroCopy（默认 false / ini 里 0）。
// 语义：让 NGX 的 Color 参数直接指向游戏的 in.color（render 尺寸、SRV 位）、Output 参数直接
//   指向游戏的 in.output_target（display 尺寸、UAV 位），从而省掉每帧两次整纹理 CopyResource
//   （实机实测中位合计 64.7 µs/帧 = 153 fps 下的 0.99%；输入 13.3 µs @1080p、输出 51.4 µs @4K）。
// ★ 只在 FbUpscaleBackend=ngx 且未 passthrough 时才可能生效：判据里读的是**解析后的**后端
//   （ffx::backend()），不是 ini 原文；键=1 但后端=native 时一律退回拷贝。
// ★ 默认 0 的理由：零拷贝把「游戏的纹理能不能直接喂 NGX」这个**未实机验证过**的前提
//   （格式/绑定/尺寸/OM 状态全部满足才算）压进了每帧路径，而失败形态是静默错图而不是报错。
//   ⇒ 先以"默认关、实机 A/B 后再决定默认值"的方式交付；关闭时行为与引入该键之前逐字节一致。
// ★ 任一条判据不成立即**该方向**退回池纹理 + 拷贝（两个方向独立），不会让 NGX 失效。
void set_zero_copy(bool on);
bool zero_copy_requested();   // 返回判据读到的**同一个值**（口径单一，同 cross_key_reuse）

// 2026-12-19：FbPqChain（默认 true / ini 里 1）—— 真实 HDR10 交换链下启用 GPU ST.2084 PQ↔FP16
// scRGB（80 nit = 1.0）线性链，并为 DLSS 开启 IsHDR | AutoExposure；SDR 会话自动旁路。
void set_pq_chain(bool on);
bool pq_chain_requested();

// 2026-11-10（B154）：NGX 实现来源（NgxProvider 键），默认 auto。
//   auto     = 先真 NGX（注册表 FullPath → _nvngx.dll），失败再找外部实现（默认）；
//   nvidia   = 只走真 NGX（与 v1 逐条相同：失败即确定性失败，不重试、不换来源）；
//   external = 只走外部实现：先 LoadLibraryW("_nvngx.dll")（OptiScaler 的 LoadLibrary
//              钩子会返回它自己），再枚举已加载模块，找导出 NVSDK_NGX_D3D11_Init_Ext 的那个。
// ★ 外部实现只在"注册表不存在 / 装载失败"这条路上改变结果：真 NGX 一旦拿到，行为不变。
// ★ auto 的 external 失败是**可重试**的（12 × 5 s 窗口），用尽才按 provider_missing 收尾 ——
//   外部实现何时加载不由本 DLL 决定。
void set_provider_mode(int mode);                           // NgxProvider（0=auto 1=nvidia 2=external）

// ---- 查询 ----
// 语义 = NgxBackend.cpp 里 active() 的实际判据：已初始化 **且** available **且** 未全局放手。
// 2026-11-24（T3b）：本行原写「已成功初始化且 available==1」，漏了 !g_release_all ——
//   注释与代码不符，按 AGENTS.md §二.2 修正（不是本次改动引入的错，但同一函数族必须一起说清）。
// ★ 本函数**不**看守卫粘滞位（ngxguard::ngx_guard_tripped()）：「初始化好了且没被全局放手」
//   与「NGX 参数袋已不可信」是两件不同的事实（AGENTS.md §五.1），合并会让 active() 变成
//   半个 should_release_all()；且 active() 全仓 0 个调用者，早退判据统一走 should_release_all()
//   （SDS §0.1 第 3 条：active() 的代码一行不动）。
bool active();
bool passthrough();
// 当前是否允许跨 key 复用（返回下游消费者读到的**同一个值**，见 NgxCrossKeyReuse）。
bool cross_key_reuse();

// ---- 每帧（唯一入口；初始化在内部懒完成）----
// 返回 true  = NGX 已完成超分并把结果写入 in.output_target（调用方应 return true）。
// 返回 false = 本帧未处理，调用方走原生放行（fail-open，D9）。
//
// ★ 没有公开的 init()。首次调用时内部执行：
//     ID3D11Device *dev = nullptr;
//     ctx->GetDevice(&dev);
//     if (dev == nullptr) return false;
//     const bool ok = ensure_init(dev);   // 幂等；只在首次成功时 AddRef 存 g_device
//     dev->Release();                     // ★ 必须成对，否则每帧泄漏一个引用计数
bool dispatch(const ffx::FrameInput &in, ID3D11DeviceContext *ctx,
              std::uint64_t instance_key);

// ---- fail-open 信号（D9 两道拦截共用）----
// 只读**两个** std::atomic<bool>（g_release_all + ngxguard 的守卫粘滞位）；不碰容器、不取任何锁。
// 进程内一旦为 true 不再回落（粘滞位同样单向、不可恢复）。语义是"全局放手 **或** 参数袋不可用"，
// 不是"任一实例"：任一实例/任一次厂商崩溃都要让全局放行原生上采样。
// 2026-11-24（T3b / 决策：粘滞位独立、不置 g_release_all）：语义由"全局放手"扩展为上面这句，故本注释同步改 ——
//   否则就是"注释撒谎"。扩展**不**碰 g_release_all 本身（那会永久静默 release_all reason=… 归因行）。
bool should_release_all();

// 2026-12-06（M-5b）：由 DllMain(DLL_PROCESS_DETACH, reserved != nullptr) 调用。
//   进程终止期间 OS 持有 Loader Lock 且其它线程已被强停，MSVC CRT 随后运行的静态析构若对
//   文件级 ComPtr 调 IUnknown::Release() 可能与驱动/运行时死锁或访问已卸载模块。
//   本函数无锁、零 COM 调用，仅 .Detach() 全部文件级 ComPtr 交由 OS 回收；
//   动态 FreeLibrary（reserved == nullptr）不调用本函数，静态析构照常释放。
void detach_on_process_exit() noexcept;

// ---- 2026-12-20（Stage B，NGX DLSS-G Phase 1）----
// 无条件声明：NGX OFF 构型下 NgxBackend.cpp 不编译，调用点由 DX11FSRBRIDGE_ENABLE_NGX 宏门控。
void set_dlssg_shared_input(bool on);
bool dlssg_shared_input_enabled();
using PreOverlayNotifyFn = void (*)(void *context, void *output_target);
void set_dlssg_pre_overlay_notify(PreOverlayNotifyFn fn);
void notify_post_dispatch_pre_overlay(ID3D11DeviceContext *context, ID3D11Texture2D *output_target);
// 字段顺序/类型与 NgxDlssG.cpp::PoolSnapshotLocal 逐字段一致（由 static_assert 钉住镜像布局）。
struct DlssgPoolSnapshot
{
    Microsoft::WRL::ComPtr<ID3D11Texture2D> depth;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> motion;
    std::uint32_t render_w = 0;
    std::uint32_t render_h = 0;
    std::uint32_t display_w = 0;
    std::uint32_t display_h = 0;
    std::uint32_t output_format = 0;
    std::uint64_t pool_epoch = 0;
    bool pool_valid = false;
    bool pool_share_failed = false;
};
bool export_pool_snapshot(DlssgPoolSnapshot &out);

// 2026-12-27（消除非 OptiScaler 场景的中帧 Q0<->Q1 拆分）：
// 仅在同步 dispatch_fused() 调用栈期间借用的裸指针，不持有引用、不跨帧保存。
struct DispatchFusionArgs
{
    ID3D11Device *flip_dev = nullptr;
    std::uint64_t flip_epoch = 0;
    std::uint32_t flip_w = 0;
    std::uint32_t flip_h = 0;
    ID3D11UnorderedAccessView *flip_depth_uav = nullptr;
    ID3D11UnorderedAccessView *flip_mv_uav = nullptr;
    ID3D11Device *hudless_dev = nullptr;
    std::uint64_t hudless_epoch = 0;
    std::uint32_t hudless_w = 0;
    std::uint32_t hudless_h = 0;
    std::uint32_t hudless_fmt = 0;
    ID3D11UnorderedAccessView *hudless_uav = nullptr;
    bool did_flip = false;
    bool hudless_written = false;
    bool did_cloth_repair = false;
};
bool dispatch_fused(const ffx::FrameInput &in, ID3D11DeviceContext *ctx,
                    std::uint64_t instance_key, DispatchFusionArgs *fusion);
bool copy_dlssg_pool_meta(std::uint64_t &out_epoch, std::uint32_t &out_rw,
                          std::uint32_t &out_rh) noexcept;

} // namespace ngx
