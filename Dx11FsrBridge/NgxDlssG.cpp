#include "NgxDlssG.h"

#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>
#include <winver.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <dxgi1_5.h>
#include <wrl/client.h>
#include <detours.h>

// 2026-12-20（Stage B）：Streamline 头仅由本 TU（且仅 NGX+DLSSG=ON 构型）引入；
// 不链接任何 Streamline .lib，全部 API 在运行期动态绑定。
#include "sl.h"
#include "sl_consts.h"
#include "sl_core_types.h"
#include "sl_dlss_g.h"
#include "sl_pcl.h"
#include "sl_reflex.h"
#include "sl_result.h"

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <vector>

#include "BridgeLogger.h"
#include "XeFg/XeFgNative.h"
#include "MvPrecisionUpgrade.h"
#include "Ngx12Backend.h"
#include "NgxBackend.h"
#include "NgxDepthSrvFmt.h"
#include "NgxDlssGClothJfaHlsl.h"
#include "NgxDlssGDilateHlsl.h"
// 2026-12-20（Stage B）：on_upscale_submit(const void *input, ...) 由桥主文件传入
// &sdk_in（类型为 ffx::FrameInput）。FfxBackend.h 是既有头，仅用于读取 POD 字段
// （jitter / 尺寸 / motion scale / 相机参数 / reset）。
#include "FfxBackend.h"

namespace ngx_dlssg
{
namespace
{

using Microsoft::WRL::ComPtr;

// ============================================================================
// 常量与本地镜像类型
// ============================================================================

constexpr std::uint32_t kDefaultNgxAppId = 231313132u;
constexpr std::uint32_t kDxgiFormatR16G16Float = 34u; // DXGI_FORMAT_R16G16_FLOAT
constexpr std::uint32_t kDxgiFormatR32Float = 41u;    // DXGI_FORMAT_R32_FLOAT
constexpr std::uint32_t kDxgiFormatR8Unorm = 61u;     // DXGI_FORMAT_R8_UNORM

// 2026-12-20（Stage B，回调解耦）：与 ngx::DlssgPoolSnapshot 字段顺序/类型逐项一致。
// 为什么不 include NgxBackend.h：本模块运行期 API 不依赖其他模块新增符号，而 PoolExportFn
// 仅以 void* 传出快照；布局一致使 export_pool_snapshot 可直接把本对象当 DlssgPoolSnapshot
// 赋值（ComPtr 的引用计数在本地析构时正确释放）。
struct PoolSnapshotLocal
{
    ComPtr<ID3D11Texture2D> depth;
    ComPtr<ID3D11Texture2D> motion;
    std::uint32_t render_w = 0;
    std::uint32_t render_h = 0;
    std::uint32_t display_w = 0;
    std::uint32_t display_h = 0;
    std::uint32_t output_format = 0;
    std::uint64_t pool_epoch = 0;
    bool pool_valid = false;
    bool pool_share_failed = false;

    // 2026-12-21（P6）：退出期只剥离引用（不新增数据成员，保持 static_assert 布局不变）。
    void detach_all() noexcept
    {
        (void)depth.Detach();
        (void)motion.Detach();
    }
};

// 2026-12-20（复审 INFO-1）：用编译期断言钉住镜像布局，防止与 NgxBackend.h::DlssgPoolSnapshot
// （字段顺序：depth, motion, render_w, render_h, display_w, display_h, output_format,
// pool_epoch, pool_valid, pool_share_failed）发生 ABI 漂移。
static_assert(std::is_standard_layout_v<PoolSnapshotLocal>,
              "PoolSnapshotLocal must be standard layout");
static_assert(sizeof(ComPtr<ID3D11Texture2D>) == sizeof(void *) &&
                  alignof(ComPtr<ID3D11Texture2D>) == alignof(void *),
              "ComPtr<ID3D11Texture2D> must be pointer-sized");
static_assert(offsetof(PoolSnapshotLocal, depth) == 0, "depth offset mismatch");
static_assert(offsetof(PoolSnapshotLocal, motion) == sizeof(void *),
              "motion offset mismatch");
static_assert(offsetof(PoolSnapshotLocal, render_w) == 2 * sizeof(void *),
              "render_w offset mismatch");
static_assert(offsetof(PoolSnapshotLocal, output_format) ==
                  2 * sizeof(void *) + 4 * sizeof(std::uint32_t),
              "output_format offset mismatch");
static_assert(offsetof(PoolSnapshotLocal, pool_epoch) ==
                  ((offsetof(PoolSnapshotLocal, output_format) + sizeof(std::uint32_t) +
                    alignof(std::uint64_t) - 1) /
                   alignof(std::uint64_t)) *
                      alignof(std::uint64_t),
              "pool_epoch offset mismatch");
static_assert(offsetof(PoolSnapshotLocal, pool_valid) ==
                  offsetof(PoolSnapshotLocal, pool_epoch) + sizeof(std::uint64_t),
              "pool_valid offset mismatch");
static_assert(offsetof(PoolSnapshotLocal, pool_share_failed) ==
                  offsetof(PoolSnapshotLocal, pool_valid) + 1,
              "pool_share_failed offset mismatch");
static_assert(sizeof(PoolSnapshotLocal) ==
                  ((offsetof(PoolSnapshotLocal, pool_share_failed) + 2 + alignof(PoolSnapshotLocal) - 1) /
                   alignof(PoolSnapshotLocal)) *
                      alignof(PoolSnapshotLocal),
              "PoolSnapshotLocal size mismatch");

struct SwapchainDescSnapshot
{
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t format = 0;
    std::uint32_t buffers = 0;
};

// 2026-12-20（复审 MAJOR-1）：init_streamline_swapchain 刚从真实交换链（slUpgradeInterface +
// proxy_factory->CreateSwapChainForHwnd 创建的 IDXGISwapChain4）读出的描述。D3D12SwapChainProxy
// 的 GetDesc1 为游戏伪装返回 m_game_desc1（pre-sanitize 格式/BufferCount），不能用于 DLSS-G
// 选项；此暂存由 on_swapchain_created 消费（受 g_control_mutex 保护）。
struct PendingRealSwapchainDesc
{
    bool valid = false;
    SwapchainDescSnapshot desc;
};

// 最近一次成功提交的 DLSS-G 帧尺寸/格式（仅用于 on_present_post 的 slDLSSGGetState 查询）。
struct FrameDimsCache
{
    std::uint32_t render_w = 0;
    std::uint32_t render_h = 0;
    std::uint32_t display_w = 0;
    std::uint32_t display_h = 0;
    std::uint32_t hudless_fmt = 0;
    std::uint32_t uialpha_fmt = 0;
    std::uint64_t pool_epoch = 0;
};

struct SharedD12CacheEntry
{
    ComPtr<ID3D12Resource> resource;
    void *d11_texture = nullptr;
    std::uint64_t epoch = 0;
    std::uint32_t w = 0;
    std::uint32_t h = 0;
    std::uint32_t fmt = 0;
    std::uint64_t gen = 0;
};

struct RetiredResource
{
    ComPtr<ID3D12Resource> resource;
    std::uint64_t retire_fence_val = 0;
};

// 2026-12-20（DLSS-G Y 轴翻转）：output_target 源 SRV 小 LRU（仅 g_pre_overlay_mutex 保护）。
// 保存强引用使旧纹理地址不会被新纹理复用，从而保证指针比对安全。
struct OutSrvCacheEntry
{
    void *ptr = nullptr;
    std::uint32_t fmt = 0;
    std::uint32_t w = 0;
    std::uint32_t h = 0;
    std::uint64_t stamp = 0;
    ComPtr<ID3D11ShaderResourceView> srv;
};
constexpr std::size_t kOutSrvCacheSlots = 4;

// ============================================================================
// 函数指针表（运行期动态绑定）
// ============================================================================

struct SlCoreFns
{
    using PfnInit = sl::Result (*)(const sl::Preferences &, std::uint64_t);
    using PfnShutdown = sl::Result (*)();
    using PfnIsFeatureSupported = sl::Result (*)(sl::Feature, const sl::AdapterInfo &);
    using PfnGetFeatureFunction = sl::Result (*)(sl::Feature, const char *, void *&);
    using PfnSetD3DDevice = sl::Result (*)(void *);
    using PfnUpgradeInterface = sl::Result (*)(void **);
    using PfnGetNativeInterface = sl::Result (*)(void *, void **);
    using PfnGetNewFrameToken = sl::Result (*)(sl::FrameToken *&, const std::uint32_t *);
    using PfnSetTagForFrame = sl::Result (*)(const sl::FrameToken &, const sl::ViewportHandle &,
                                             const sl::ResourceTag *, std::uint32_t,
                                             sl::CommandBuffer *);
    using PfnSetConstants = sl::Result (*)(const sl::Constants &, const sl::FrameToken &,
                                           const sl::ViewportHandle &);
    using PfnFreeResources = sl::Result (*)(sl::Feature, const sl::ViewportHandle &);

    HMODULE module = nullptr;
    PfnInit init = nullptr;
    PfnShutdown shutdown = nullptr;
    PfnIsFeatureSupported is_feature_supported = nullptr;
    PfnGetFeatureFunction get_feature_function = nullptr;
    PfnSetD3DDevice set_d3d_device = nullptr;
    PfnUpgradeInterface upgrade_interface = nullptr;
    PfnGetNativeInterface get_native_interface = nullptr;
    PfnGetNewFrameToken get_new_frame_token = nullptr;
    PfnSetTagForFrame set_tag_for_frame = nullptr;
    PfnSetConstants set_constants = nullptr;
    PfnFreeResources free_resources = nullptr;
};

struct SlFeatureFns
{
    using PfnDLSSGSetOptions = sl::Result (*)(const sl::ViewportHandle &,
                                              const sl::DLSSGOptions &);
    using PfnDLSSGGetState = sl::Result (*)(const sl::ViewportHandle &, sl::DLSSGState &,
                                            const sl::DLSSGOptions *);
    using PfnReflexSetOptions = sl::Result (*)(const sl::ReflexOptions &);
    using PfnReflexSleep = sl::Result (*)(const sl::FrameToken &);
    using PfnPCLSetMarker = sl::Result (*)(sl::PCLMarker, const sl::FrameToken &);
    // 2026-12-27（DLSS-G PCL Ping 握手）：sl_pcl.h 中二者均非线程安全，仅在初始化路径调用。
    using PfnPCLGetState = sl::Result (*)(sl::PCLState &);
    using PfnPCLSetOptions = sl::Result (*)(const sl::PCLOptions &);

    PfnDLSSGSetOptions dlssg_set_options = nullptr;
    PfnDLSSGGetState dlssg_get_state = nullptr;
    PfnReflexSetOptions reflex_set_options = nullptr;
    PfnReflexSleep reflex_sleep = nullptr;
    PfnPCLSetMarker pcl_set_marker = nullptr;
    PfnPCLGetState pcl_get_state = nullptr;
    PfnPCLSetOptions pcl_set_options = nullptr;
};

// ============================================================================
// 全局状态
// ============================================================================

std::atomic<bool> g_active { false };
std::atomic<bool> g_disabled { false };
std::atomic<bool> g_exiting { false };
std::atomic<bool> g_pool_share_failed { false };
// 2026-12-27（DLSS-G Phase 0）：缓存 slDLSSGGetState().bIsVsyncSupportAvailable == eFalse，
// 并按帧记录本帧 DLSS-G 是否实际处于激活提交态，供 Present 侧按需钳制 sync_interval=0。
std::atomic<bool> g_vsync_unsupported_for_fg { false };
std::atomic<bool> g_cur_frame_fg_active { false };
// 2026-12-27（DLSS-G 审计 Batch C）：记录 Present 后查询输入完成围栏时读到的
// numFramesActuallyPresented，避免同帧 on_present_post 二次 slDLSSGGetState 读到 0。
std::atomic<std::uint32_t> g_frame_queried_presented { 0u };

// 2026-12-27（DLSS-G 帧生成渲染预设；审计 Batch B 加固）：默认 0 不挂载任何 NVAPI 钩子；
// 非 0（1=A / 2=B / 3=C）时在 slInit 前直接 Detour 挂钩 NvAPI_DRS_GetSetting(0x73BF8338)
// 覆写 0x10E41DF1，不再挂钩 nvapi_QueryInterface 或向外派发本 DLL 函数指针。
std::atomic<int> g_dlssg_render_preset { 0 };
std::mutex g_nvapi_drs_hook_mutex;
using PfnNvApiQueryInterface = void *(__cdecl *)(unsigned int id);
using PfnNvApiDrsGetSetting = int(__cdecl *)(void *hSession, void *hProfile,
                                             std::uint32_t setting_id, void *pSetting);
constexpr int kNvApiOk = 0;
constexpr int kNvApiSettingNotFound = -160;
bool g_nvapi_drs_hook_attached = false;
PfnNvApiDrsGetSetting g_orig_nvapi_drs_get_setting = nullptr;
HMODULE g_nvapi_mod = nullptr;
std::atomic<std::uint32_t> g_nvapi_drs_in_flight { 0u };
std::atomic<bool> g_nvapi_drs_hook_active { false };
std::atomic<bool> g_nvapi_drs_override_logged { false };
// 2026-12-25（OSD 超分后端热切协同）：
// g_user_fg_enabled 与 g_mfg_config.mode != Off 同步，g_upscaler_paused 表示当前超分后端非 NGX；
// 热路径仅读原子，避免持锁判据。
std::atomic<bool> g_user_fg_enabled { false };
std::atomic<bool> g_upscaler_paused { false };
// 2026-12-25（Reflex Boost 热切）：分离目标值与驱动已生效值，仅 eOk 时更新后者。
std::atomic<bool> g_reflex_boost { false };
std::atomic<bool> g_applied_reflex_boost { false };
std::atomic<bool> g_reflex_opts_dirty { false };
// 2026-12-31（N 卡 DLSS-G 后台/失焦挂起）：窗口失焦/最小化期间门控 DLSS-G 提交的唯一原子状态；
// 由代理回调设置，on_swapchain_created 在 g_control_mutex 内复位，on_destroy 不改。
std::atomic<bool> g_background_suspend { false };
// 2026-12-26（DLSS-G 专属深度+运动矢量同步膨胀）：单原子打包状态
// 0 = Off；0x80000000u = Auto（默认）；1..16 = Manual 像素半径。
constexpr std::uint32_t kDilateMvAutoPacked = 0x80000000u;
std::atomic<std::uint32_t> g_dilate_mv_packed { kDilateMvAutoPacked };
// 2027-01-02（CO-TRANS-OUTLINE-MV-01）：半透明布料描边 MV 源头修复开关（仅原生 DLSS-G，默认 0=关）。
std::atomic<bool> g_trans_outline_mv_repair { false };
// 2026-12-25（OSD/FPS 浮窗 FG 呈现帧率检测）：缓存最近一次有效 3D FG 呈现倍率（钳制到 [1, 6]），
// 热路径仅做一次无锁原子读，不在 Present 上增加 slDLSSGGetState 调用。
std::atomic<std::uint32_t> g_last_presented_frames { 1u };
// 2026-12-27（DLSS-G PCL Ping 握手）：WndProc 收到 statsWindowMessage 后仅置 pending 原子位，
// 由持有 g_pcl_mutex（且不持 g_control_mutex）的渲染/呈现线程安全发射 ePCLatencyPing。
std::atomic<std::uint32_t> g_pcl_ping_msg { 0u };
std::atomic<bool> g_pcl_ping_pending { false };
std::atomic<std::uint64_t> g_pcl_ping_rx_count { 0u };

// 2026-12-20（Stage B，双锁无嵌套纪律）：
//   - g_pre_overlay_mutex 是叶子锁：只保护纯内存 HUDLess 缓存，持有期间不调 PoolExportFn、
//     不取 g_control_mutex、不调 D3D/Streamline API；
//   - g_control_mutex 保护状态机 / g_cur_token / 句柄缓存 / g_retired；不持锁调 slReflexSleep，
//     不持锁释放 to_destroy。
std::mutex g_pre_overlay_mutex;
// 2026-12-27（精准 Render 线程 PCL/Reflex 边界）：g_pcl_mutex 为专用 PCL 叶子锁，
// 唯一允许锁序：g_pcl_mutex -> g_control_mutex。绝不持 g_pcl_mutex 调
// slGetNewFrameToken / slReflexSleep / slDLSSGGetState / slSetConstants /
// slSetTagForFrame / slDLSSGSetOptions 或获取 g_uialpha_mutex；
// detach_on_process_exit() 绝不触碰 g_pcl_mutex（loader-lock 安全）。
std::mutex g_pcl_mutex;
std::mutex g_control_mutex;
// 2026-12-20（DLSS-G Y 轴翻转）：g_flip_mutex 也是叶子锁（保护翻转 CS / 翻转后共享纹理 UAV / 源 SRV
// 以及 2026-12-22 新增的去量化 CS / 常量缓冲 / 翻转深度 SRV 缓存），
// 持有期间绝不调 D3DCompile、COM Create* / Release、UpdateSubresource、CSSet* 或 Dispatch，
// 且不与 g_control_mutex / g_pre_overlay_mutex 嵌套。
std::mutex g_flip_mutex;
// 2026-12-20（DLSS-G Preset B UIAlpha）：g_uialpha_mutex 同样严格作为叶子锁，
// 持有期间绝不取 g_control_mutex / g_pre_overlay_mutex / g_flip_mutex，也不做 COM Release。
std::mutex g_uialpha_mutex;
std::atomic<bool> g_ui_capture_armed { false };
std::atomic<std::uint32_t> g_uialpha_opt_fail_streak { 0 };
std::atomic<bool> g_uialpha_sticky_disabled { false };

std::atomic<PoolExportFn> g_pool_exporter { nullptr };
std::atomic<void *> g_pool_exporter_user { nullptr };
std::atomic<GetCompletedFenceFn> g_completed_fence_getter { nullptr };
std::atomic<void *> g_completed_fence_user { nullptr };
std::atomic<void (*)()> g_on_activated_callback { nullptr };
std::atomic<PrecheckInput (*)()> g_conflict_probe { nullptr };
std::atomic<void (*)(int, const char *)> g_log_callback { nullptr };

std::atomic<bool> g_precheck_done { false };
std::atomic<bool> g_precheck_allow { false };

// HUDLess 缓存（仅由 g_pre_overlay_mutex 保护；仅 XeFG 启用 [1] 槽 Ping-Pong）
ComPtr<ID3D11Texture2D> g_hudless_d11[kInputBankCount];
ComPtr<ID3D11UnorderedAccessView> g_hudless_uav[kInputBankCount];
ID3D11Device *g_hudless_device = nullptr;
std::uint64_t g_hudless_epoch[kInputBankCount] {};
std::uint64_t g_hudless_generation[kInputBankCount] {};
bool g_hudless_valid[kInputBankCount] {};
std::uint32_t g_hudless_w[kInputBankCount] {};
std::uint32_t g_hudless_h[kInputBankCount] {};
std::uint32_t g_hudless_fmt[kInputBankCount] {};
const void *g_hudless_src_output_ptr[kInputBankCount] {};
OutSrvCacheEntry g_out_srv_cache[kOutSrvCacheSlots];
std::uint64_t g_out_srv_clock = 0;
std::uint64_t g_out_srv_generation = 0;
std::uint64_t g_out_srv_epoch = 0;

// 2026-12-21（P6）：同帧池快照暂存（仅 g_pre_overlay_mutex 保护）。
struct StagedPoolSnap
{
    PoolSnapshotLocal snap;
    bool valid = false;
    std::uint64_t epoch = 0;
    void *exporter_user = nullptr;
};
StagedPoolSnap g_staged_snap;

void release_or_detach_snap(PoolSnapshotLocal &s, bool leak_only) noexcept
{
    if (leak_only || g_exiting.load(std::memory_order_acquire))
        s.detach_all();
    // 非退出期由局部对象析构在锁外正常 Release()
}

void clear_staged_snap(bool leak_only) noexcept
{
    PoolSnapshotLocal stale;
    {
        std::lock_guard<std::mutex> lock(g_pre_overlay_mutex);
        stale = std::move(g_staged_snap.snap);
        g_staged_snap.snap = PoolSnapshotLocal {};
        g_staged_snap.valid = false;
        g_staged_snap.epoch = 0;
        g_staged_snap.exporter_user = nullptr;
    }
    release_or_detach_snap(stale, leak_only);
}

// 2026-12-21（P2-2A）：copy_direct_output_srv 的调用方局部 out_srv：退出期只 Detach()。
struct DirectOutSrvHolder
{
    ComPtr<ID3D11ShaderResourceView> srv;
    ID3D11ShaderResourceView *Get() const noexcept { return srv.Get(); }
    explicit operator bool() const noexcept { return srv != nullptr; }
    ~DirectOutSrvHolder()
    {
        if (g_exiting.load(std::memory_order_acquire))
            (void)srv.Detach();
    }
};

// 2026-12-21（P6）：on_post_dispatch_pre_overlay 的最后一步：把用尽的 snap 暂存入槽。
void stage_pool_snapshot(PoolSnapshotLocal &snap, void *exporter_user) noexcept
{
    PoolSnapshotLocal to_stage = std::move(snap);
    PoolSnapshotLocal evicted;
    bool rejected = false;
    {
        std::lock_guard<std::mutex> lock(g_pre_overlay_mutex);
        if (g_exiting.load(std::memory_order_acquire))
        {
            rejected = true;
        }
        else
        {
            evicted = std::move(g_staged_snap.snap);
            g_staged_snap.snap = std::move(to_stage);
            g_staged_snap.epoch = g_staged_snap.snap.pool_epoch;
            g_staged_snap.exporter_user = exporter_user;
            g_staged_snap.valid = true;
        }
    }
    if (rejected)
        release_or_detach_snap(to_stage, true);
    else
        release_or_detach_snap(evicted, false);
}

// DLSS-G Preset B UIAlpha 缓存与逐帧状态（仅由 g_uialpha_mutex 保护）
ID3D11Device *g_uialpha_device = nullptr;
ComPtr<ID3D11ComputeShader> g_uialpha_cs;
bool g_uialpha_hlsl_compile_failed = false;
bool g_uialpha_cs_dev_failed = false;
ComPtr<ID3D11Texture2D> g_uialpha_d11;
ComPtr<ID3D11UnorderedAccessView> g_uialpha_uav;
std::uint64_t g_uialpha_epoch = 0;
std::uint32_t g_uialpha_w = 0;
std::uint32_t g_uialpha_h = 0;
std::uint64_t g_uialpha_generation = 0;
UiExpectedOutputs g_uialpha_expected_outputs {};
std::uint64_t g_uialpha_expected_epoch = 0;
std::uint32_t g_uialpha_expected_w = 0;
std::uint32_t g_uialpha_expected_h = 0;

// 2026-12-24（重叠期 passthrough 输出备选）：调用方必须已持叶子锁 g_uialpha_mutex；
// 清空主/备选输出并同步清零 epoch/尺寸元组，避免残留状态在后续 Present 误匹配旧地址。
void clear_uialpha_expected_outputs_locked() noexcept
{
    g_uialpha_expected_outputs.clear_all();
    g_uialpha_expected_epoch = 0;
    g_uialpha_expected_w = 0;
    g_uialpha_expected_h = 0;
}

bool g_uialpha_frame_ready = false;

// 2026-12-21（SDR 交换链清后缓冲 Alpha + 影子 BlendState 捕获 2D UIAlpha）：
// 原始 D3D11 虚表函数指针（由 install_context_hooks 在 clone_and_patch_vtable 前注入），
// 内部调用清 Alpha / 切换影子 BlendState / OmBindGuard 绝不重入挂钩。
std::atomic<OrigDrawFn> g_orig_draw_fn { nullptr };
std::atomic<OrigOmSetBlendStateFn> g_orig_om_set_blend_state_fn { nullptr };
std::atomic<OrigOmSetRenderTargetsFn> g_orig_om_set_render_targets_fn { nullptr };

// SDR UIAlpha 热路径快查原子（无锁 1 次 load 早退）。
std::atomic<bool> g_sdr_ui_blit_armed { false };
std::atomic<bool> g_sdr_ui_phase_active { false };
std::atomic<bool> g_sdr_ui_bb_bound { false };
std::atomic<bool> g_sdr_ui_extract_skip { false };

// 2026-12-26（SDR RTV 16 槽指针缓存，对齐 D3D12SwapChainProxy）：
// 仅单渲染线程 immediate context 访问 g_sdr_rtv_bb_cache（多设备风险同 g_sdr_ui_bb_bound）；
// 残余 ABA 边界：若非 BB RTV 复用为同一 backbuffer_tex 的新 BB RTV（假阴性）或相反（假阳性），
// 会短暂失配直至后缓冲指针变化或下次生命周期重置。
SdrRtvBbCache g_sdr_rtv_bb_cache {};
std::atomic<bool> g_sdr_rtv_cache_clear_req { false };

// SDR 独立提取 CS 与清 Alpha 管线状态（均由叶子锁 g_uialpha_mutex 保护）。
ComPtr<ID3D11ComputeShader> g_sdr_uialpha_cs;
bool g_sdr_uialpha_hlsl_compile_failed = false;
bool g_sdr_uialpha_cs_dev_failed = false;

ComPtr<ID3D11VertexShader> g_sdr_clear_vs;
ComPtr<ID3D11PixelShader> g_sdr_clear_ps;
ComPtr<ID3D11BlendState> g_sdr_clear_bs;
ComPtr<ID3D11DepthStencilState> g_sdr_clear_dss;
ComPtr<ID3D11RasterizerState> g_sdr_clear_rs;
bool g_sdr_clear_hlsl_compile_failed = false;
bool g_sdr_clear_dev_failed = false;

// 32 槽影子 BlendState LRU 缓存：按 (device, D3D11_BLEND_DESC 逐字段值) 匹配，禁止 memcmp。
struct SdrShadowBlendEntry
{
    bool valid = false;
    ID3D11Device *device = nullptr;
    D3D11_BLEND_DESC desc {};
    std::uint64_t last_use = 0;
    ComPtr<ID3D11BlendState> shadow;
};
constexpr std::size_t kSdrShadowBlendSlots = 32;
SdrShadowBlendEntry g_sdr_shadow_cache[kSdrShadowBlendSlots];
std::uint64_t g_sdr_shadow_clock = 0;
std::uint64_t g_sdr_shadow_gen = 0;

// 后缓冲 SRV 缓存（持强引用防指针复用 ABA；reset_sdr_uialpha_state 时释放以免钉住旧后缓冲）。
struct SdrBbSrvCacheEntry
{
    ID3D11Device *device = nullptr;
    void *tex_ptr = nullptr;
    std::uint32_t srv_fmt = 0;
    std::uint32_t w = 0;
    std::uint32_t h = 0;
    ComPtr<ID3D11ShaderResourceView> srv;
};
SdrBbSrvCacheEntry g_sdr_bb_srv;
std::uint64_t g_sdr_bb_srv_gen = 0;

// 帧内逻辑原 BlendState（无论当前是否绑定后缓冲均持续更新，供 RT 切回/帧末/重置时恢复）。
ComPtr<ID3D11BlendState> g_sdr_active_orig_bs;
float g_sdr_active_bf[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
std::uint32_t g_sdr_active_mask = 0xFFFFFFFFu;
bool g_sdr_active_need_shadow = false;
bool g_sdr_shadow_bound = false;

struct SdrDetachedResources
{
    ComPtr<ID3D11ComputeShader> ui_cs;
    ComPtr<ID3D11ComputeShader> sdr_ui_cs;
    ComPtr<ID3D11VertexShader> clear_vs;
    ComPtr<ID3D11PixelShader> clear_ps;
    ComPtr<ID3D11BlendState> clear_bs;
    ComPtr<ID3D11DepthStencilState> clear_dss;
    ComPtr<ID3D11RasterizerState> clear_rs;
    ComPtr<ID3D11Texture2D> ui_tex;
    ComPtr<ID3D11UnorderedAccessView> ui_uav;
    ComPtr<ID3D11ShaderResourceView> bb_srv;
    ComPtr<ID3D11BlendState> active_orig_bs;
    ComPtr<ID3D11BlendState> shadows[kSdrShadowBlendSlots];

    void detach_all_no_release() noexcept
    {
        (void)ui_cs.Detach();
        (void)sdr_ui_cs.Detach();
        (void)clear_vs.Detach();
        (void)clear_ps.Detach();
        (void)clear_bs.Detach();
        (void)clear_dss.Detach();
        (void)clear_rs.Detach();
        (void)ui_tex.Detach();
        (void)ui_uav.Detach();
        (void)bb_srv.Detach();
        (void)active_orig_bs.Detach();
        for (auto &s : shadows)
            (void)s.Detach();
    }

    ~SdrDetachedResources() noexcept
    {
        if (g_exiting.load(std::memory_order_acquire))
            detach_all_no_release();
    }
};

void reset_uialpha_device_locked(ID3D11Device *new_dev, SdrDetachedResources &detached) noexcept
{
    detached.ui_cs.Attach(g_uialpha_cs.Detach());
    detached.sdr_ui_cs.Attach(g_sdr_uialpha_cs.Detach());
    detached.clear_vs.Attach(g_sdr_clear_vs.Detach());
    detached.clear_ps.Attach(g_sdr_clear_ps.Detach());
    detached.clear_bs.Attach(g_sdr_clear_bs.Detach());
    detached.clear_dss.Attach(g_sdr_clear_dss.Detach());
    detached.clear_rs.Attach(g_sdr_clear_rs.Detach());
    detached.ui_tex.Attach(g_uialpha_d11.Detach());
    detached.ui_uav.Attach(g_uialpha_uav.Detach());
    detached.bb_srv.Attach(g_sdr_bb_srv.srv.Detach());
    g_sdr_bb_srv.device = nullptr;
    g_sdr_bb_srv.tex_ptr = nullptr;
    g_sdr_bb_srv.srv_fmt = 0;
    g_sdr_bb_srv.w = 0;
    g_sdr_bb_srv.h = 0;
    ++g_sdr_bb_srv_gen;
    for (std::size_t i = 0; i < kSdrShadowBlendSlots; ++i)
    {
        detached.shadows[i].Attach(g_sdr_shadow_cache[i].shadow.Detach());
        g_sdr_shadow_cache[i].valid = false;
        g_sdr_shadow_cache[i].device = nullptr;
        g_sdr_shadow_cache[i].desc = D3D11_BLEND_DESC {};
        g_sdr_shadow_cache[i].last_use = 0;
    }
    g_uialpha_device = new_dev;
    g_uialpha_cs_dev_failed = false;
    g_sdr_uialpha_cs_dev_failed = false;
    g_sdr_clear_dev_failed = false;
    g_uialpha_epoch = 0;
    g_uialpha_w = 0;
    g_uialpha_h = 0;
    // 2026-12-24：设备重建时同步清空主/备选输出与 epoch/尺寸元组。
    clear_uialpha_expected_outputs_locked();
    g_uialpha_frame_ready = false;
    ++g_uialpha_generation;
    ++g_sdr_shadow_gen;
    // 2026-12-26：勿在锁内直接调 clear()，由渲染线程消费清空请求以保持单线程访问前提。
    g_sdr_rtv_cache_clear_req.store(true, std::memory_order_release);
}

bool sdr_blend_desc_equal(const D3D11_BLEND_DESC &a, const D3D11_BLEND_DESC &b) noexcept
{
    if ((a.AlphaToCoverageEnable != FALSE) != (b.AlphaToCoverageEnable != FALSE))
        return false;
    if ((a.IndependentBlendEnable != FALSE) != (b.IndependentBlendEnable != FALSE))
        return false;
    const D3D11_RENDER_TARGET_BLEND_DESC &ra = a.RenderTarget[0];
    const D3D11_RENDER_TARGET_BLEND_DESC &rb = b.RenderTarget[0];
    return (ra.BlendEnable != FALSE) == (rb.BlendEnable != FALSE) &&
           ra.SrcBlend == rb.SrcBlend &&
           ra.DestBlend == rb.DestBlend &&
           ra.BlendOp == rb.BlendOp &&
           ra.SrcBlendAlpha == rb.SrcBlendAlpha &&
           ra.DestBlendAlpha == rb.DestBlendAlpha &&
           ra.BlendOpAlpha == rb.BlendOpAlpha &&
           ra.RenderTargetWriteMask == rb.RenderTargetWriteMask;
}

SdrBlendDesc to_sdr_blend_desc(const D3D11_BLEND_DESC &d) noexcept
{
    SdrBlendDesc out {};
    const D3D11_RENDER_TARGET_BLEND_DESC &rt = d.RenderTarget[0];
    out.blend_enable = (rt.BlendEnable != FALSE);
    out.independent_blend = (d.IndependentBlendEnable != FALSE);
    out.alpha_to_coverage = (d.AlphaToCoverageEnable != FALSE);
    out.src_blend = static_cast<std::uint32_t>(rt.SrcBlend);
    out.dest_blend = static_cast<std::uint32_t>(rt.DestBlend);
    out.blend_op = static_cast<std::uint32_t>(rt.BlendOp);
    out.src_blend_alpha = static_cast<std::uint32_t>(rt.SrcBlendAlpha);
    out.dest_blend_alpha = static_cast<std::uint32_t>(rt.DestBlendAlpha);
    out.blend_op_alpha = static_cast<std::uint32_t>(rt.BlendOpAlpha);
    out.write_mask = static_cast<std::uint32_t>(rt.RenderTargetWriteMask);
    return out;
}

// DLSS-G 输入 Y 轴翻转缓存（仅由 g_flip_mutex 保护）
ID3D11Device *g_flip_device = nullptr;
ComPtr<ID3D11ComputeShader> g_flip_depth_mv_cs;
ComPtr<ID3D11ComputeShader> g_flip_hudless_cs;
bool g_flip_hlsl_compile_failed = false;
bool g_flip_cs_dev_failed = false;
ComPtr<ID3D11Texture2D> g_flipped_depth_d11[kInputBankCount];
ComPtr<ID3D11Texture2D> g_flipped_motion_d11[kInputBankCount];
ComPtr<ID3D11UnorderedAccessView> g_flipped_depth_uav[kInputBankCount];
ComPtr<ID3D11UnorderedAccessView> g_flipped_motion_uav[kInputBankCount];
std::uint64_t g_flipped_epoch[kInputBankCount] {};
std::uint64_t g_flipped_generation[kInputBankCount] {};
std::uint32_t g_flipped_w[kInputBankCount] {};
std::uint32_t g_flipped_h[kInputBankCount] {};
ComPtr<ID3D11ShaderResourceView> g_src_depth_srv;
ComPtr<ID3D11ShaderResourceView> g_src_motion_srv;
void *g_src_depth_ptr = nullptr;
void *g_src_motion_ptr = nullptr;
std::uint64_t g_src_srv_epoch = 0;
std::uint32_t g_src_srv_w = 0;
std::uint32_t g_src_srv_h = 0;

// 2026-12-22（DLSS-G 静态世界 FP32 运动矢量去量化）：
// 复用的既有 g_flip_mutex 保护（不新增锁，锁纪律同上）。
// g_flipped_depth_srv_tex 持强引用，避免旧纹理地址被新纹理复用造成 ABA 身份误判。
ComPtr<ID3D11ComputeShader> g_dequant_mv_cs;
ComPtr<ID3D11Buffer> g_dequant_mv_cb;
ComPtr<ID3D11ShaderResourceView> g_flipped_depth_srv[kInputBankCount];
ComPtr<ID3D11Texture2D> g_flipped_depth_srv_tex[kInputBankCount];
bool g_dequant_hlsl_compile_failed = false; // 编译失败永久锁存
bool g_dequant_dev_failed = false;          // 设备级失败，切设备/失效时复位

// 2026-12-26（DLSS-G 专属深度+运动矢量同步膨胀，可分离 H+V 两遍）：复用 g_flip_mutex 保护，锁纪律同 g_dequant_*。
ComPtr<ID3D11ComputeShader> g_dilate_mv_h_cs;
ComPtr<ID3D11ComputeShader> g_dilate_mv_v_cs;
ComPtr<ID3D11Buffer> g_dilate_mv_cb;
ComPtr<ID3D11ShaderResourceView> g_flipped_motion_srv[kInputBankCount];
ComPtr<ID3D11Texture2D> g_flipped_motion_srv_tex[kInputBankCount];
ComPtr<ID3D11Texture2D> g_dilate_depth_scratch_d11;
ComPtr<ID3D11ShaderResourceView> g_dilate_depth_scratch_srv;
ComPtr<ID3D11UnorderedAccessView> g_dilate_depth_scratch_uav;
ComPtr<ID3D11Texture2D> g_dilate_scratch_d11;
ComPtr<ID3D11ShaderResourceView> g_dilate_scratch_srv;
ComPtr<ID3D11UnorderedAccessView> g_dilate_scratch_uav;
std::uint32_t g_dilate_scratch_w = 0;
std::uint32_t g_dilate_scratch_h = 0;
bool g_dilate_hlsl_compile_failed = false;
bool g_dilate_dev_failed = false;

// 2026-12-29（§43 3a）：角色边缘自适应膨胀独立状态（与旧两遍及布料补深度完全隔离）。
struct DilateRawSrvSlot
{
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    DXGI_FORMAT srv_fmt = DXGI_FORMAT_UNKNOWN;
    std::uint64_t tick = 0;
};
ComPtr<ID3D11ComputeShader> g_dilate_mv_3a_cs;
ComPtr<ID3D11Buffer> g_dilate_mv_3a_cb;
DilateRawSrvSlot g_dilate_raw_motion_srvs[4];
std::uint64_t g_dilate_raw_tick = 0;
bool g_dilate_3a_hlsl_compile_failed = false; // 进程级，不因设备切换复位
bool g_dilate_3a_dev_failed = false;          // 设备级，随设备切换/缓存失效复位
// 2027-01-01（DLSS-G 3c 固定半径特化）：r=1..8 八槽缓存与逐槽熔断，全受既有 g_flip_mutex 保护（不新增锁）。
// 证据：RTX 4070 SUPER 离线三档分辨率（4K/1440p/1080p）× 6 场景 26 项全净收益、逐位 0 diff。
ComPtr<ID3D11ComputeShader> g_dilate_mv_3c_spec_cs[kDilate3cSpecMaxRadius];
bool g_dilate_3c_spec_compile_failed[kDilate3cSpecMaxRadius] {}; // 进程级，不因设备切换复位
bool g_dilate_3c_spec_dev_failed[kDilate3cSpecMaxRadius] {};     // 设备级，随设备切换/缓存失效复位

// 2027-01-02（CO-TRANS-OUTLINE-MV-01）：半透明描边 MV 源头修复独立状态（与旧两遍/3c/布料完全隔离）。
struct TransOutlineFrozenSrvSlot
{
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    DXGI_FORMAT srv_fmt = DXGI_FORMAT_UNKNOWN;
    std::uint64_t tick = 0;
};
ComPtr<ID3D11ComputeShader> g_trans_outline_mv_cs;
TransOutlineFrozenSrvSlot g_trans_outline_frozen_depth_srvs[4];
std::uint64_t g_trans_outline_frozen_tick = 0;
bool g_trans_outline_mv_hlsl_compile_failed = false; // 进程级，不因设备切换复位
bool g_trans_outline_mv_dev_failed = false;          // 设备级，随设备切换/缓存失效复位

// 2026-12-23（DLSS-G 无深度半透明布料/丝带前景深度补全，方向 A）：
// 复用的既有 g_flip_mutex 保护（不新增锁，锁纪律同上）。
struct ClothRawSrvSlot
{
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    DXGI_FORMAT srv_fmt = DXGI_FORMAT_UNKNOWN;
    std::uint64_t tick = 0;
};
ComPtr<ID3D11ComputeShader> g_cloth_seed_cs;
ComPtr<ID3D11ComputeShader> g_cloth_jfa_cs;
ComPtr<ID3D11ComputeShader> g_cloth_jfa_8421_cs;
ComPtr<ID3D11ComputeShader> g_cloth_apply_cs;
ComPtr<ID3D11Buffer> g_cloth_cb;
ComPtr<ID3D11Buffer> g_cloth_jfa_step_cbs[6]; // 预建 IMMUTABLE CB：步长 1, 2, 4, 8, 16, 32
bool g_cloth_hlsl_compile_failed = false; // 编译失败永久锁存
bool g_cloth_dev_failed = false;          // 设备级失败，切设备/失效时复位
bool g_cloth_jfa_8421_compile_failed = false; // 可选 LDS 融合编译失败永久锁存（回退逐拍 JFA）
bool g_cloth_jfa_8421_dev_failed = false;     // 设备级失败，切设备/失效时复位
bool g_cloth_jfa_step_cbs_dev_failed = false; // IMMUTABLE 步长 CB 设备级失败熔断（回退动态 local_cb）
// 2026-12-25（DLSS-G 融合 cloth_apply + dequant_mv）：独立缓存与熔断，
// 与基础布料（g_cloth_*）和独立去量化（g_dequant_*）彻底解耦。
ComPtr<ID3D11ComputeShader> g_cloth_apply_dequant_cs;
ComPtr<ID3D11Buffer> g_cloth_apply_dequant_cb;
bool g_cloth_apply_dequant_compile_failed = false; // 编译失败永久锁存
bool g_cloth_apply_dequant_dev_failed = false;     // 设备级失败，切设备/失效时复位
// 2026-12-25（拆分 R32_UINT 坐标与 R32_FLOAT 种子深度）：
// JFA ping-pong 仅存单通道 R32_UINT 种子坐标；种子深度独立为只读 R32_FLOAT 纹理，
// 降低 JFA 迭代访存带宽并减少 1/4 分辨率总显存占用（4K 下三张合计 6.22 MB，旧双 R32G32_UINT 为 8.30 MB）。
ComPtr<ID3D11Texture2D> g_cloth_jfa_tex[2];
ComPtr<ID3D11ShaderResourceView> g_cloth_jfa_srv[2];
ComPtr<ID3D11UnorderedAccessView> g_cloth_jfa_uav[2];
ComPtr<ID3D11Texture2D> g_cloth_seed_depth_tex;
ComPtr<ID3D11ShaderResourceView> g_cloth_seed_depth_srv;
ComPtr<ID3D11UnorderedAccessView> g_cloth_seed_depth_uav;
std::uint32_t g_cloth_jfa_qw = 0;
std::uint32_t g_cloth_jfa_qh = 0;
std::uint64_t g_cloth_jfa_epoch = 0;
ClothRawSrvSlot g_cloth_stencil_srvs[4];
ClothRawSrvSlot g_cloth_motion_srvs[4];
std::uint64_t g_cloth_raw_tick = 0;

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
void log_msg(int level, const std::string &msg) noexcept; // 定义见本文件日志区
// 2026-12-21（P0）：三个翻转 CS 的 GPU 时间戳（各 4 槽 × 3 query = 36 个 ID3D11Query）。
struct FlipTsSlot
{
    ComPtr<ID3D11Query> disjoint;
    ComPtr<ID3D11Query> t0;
    ComPtr<ID3D11Query> t1;
    bool in_flight = false;
};

struct FlipTsRing
{
    FlipTsSlot slots[4];
    std::uint32_t next = 0;
    ID3D11Device *device = nullptr;
    bool device_failed = false;
    double last_us = -1.0;
    double window_sum_us = 0.0;
    std::uint32_t window_count = 0;
    std::uint64_t total_count = 0;
};

std::mutex g_flip_ts_mutex;
FlipTsRing g_flip_ts_dm;
FlipTsRing g_flip_ts_hudless;
FlipTsRing g_flip_ts_ui;

std::atomic<std::uint64_t> g_dlssg_prof_frame_count { 0 };
double g_dlssg_prof_set_options_us = 0.0;
std::uint32_t g_dlssg_prof_set_options_n = 0;
double g_dlssg_prof_get_state_us = 0.0;
std::uint32_t g_dlssg_prof_get_state_n = 0;

// 2026-12-21（复审）：CPU µs 累加器统一归 g_flip_ts_mutex 保护（与翻转时间戳共用一把叶子锁）。
void record_dlssg_prof_set_options(double us) noexcept
{
    std::lock_guard<std::mutex> lock(g_flip_ts_mutex);
    g_dlssg_prof_set_options_us += us;
    ++g_dlssg_prof_set_options_n;
}

void record_dlssg_prof_get_state(double us) noexcept
{
    std::lock_guard<std::mutex> lock(g_flip_ts_mutex);
    g_dlssg_prof_get_state_us += us;
    ++g_dlssg_prof_get_state_n;
}

std::uint64_t diag_qpc_now() noexcept
{
    LARGE_INTEGER c {};
    QueryPerformanceCounter(&c);
    return static_cast<std::uint64_t>(c.QuadPart);
}

double diag_qpc_delta_us(std::uint64_t a, std::uint64_t b) noexcept
{
    static const std::uint64_t freq = []() -> std::uint64_t
    {
        LARGE_INTEGER f {};
        QueryPerformanceFrequency(&f);
        return static_cast<std::uint64_t>(f.QuadPart);
    }();
    if (freq == 0 || b < a)
        return 0.0;
    return static_cast<double>(b - a) * 1000000.0 / static_cast<double>(freq);
}

// 退出期只 Detach（loader-lock 纪律）；非退出期由局部数组析构在锁外正常 Release。
void release_flip_ts_array(ComPtr<ID3D11Query> (&arr)[12]) noexcept
{
    if (g_exiting.load(std::memory_order_acquire))
    {
        for (ComPtr<ID3D11Query> &q : arr)
            (void)q.Detach();
    }
}

void reset_flip_ts_ring(FlipTsRing &ring) noexcept
{
    ComPtr<ID3D11Query> old[12];
    {
        std::lock_guard<std::mutex> lock(g_flip_ts_mutex);
        for (int i = 0; i < 4; ++i)
        {
            old[i * 3 + 0].Attach(ring.slots[i].disjoint.Detach());
            old[i * 3 + 1].Attach(ring.slots[i].t0.Detach());
            old[i * 3 + 2].Attach(ring.slots[i].t1.Detach());
            ring.slots[i].in_flight = false;
        }
        ring.next = 0;
        ring.device = nullptr;
        ring.device_failed = false;
        ring.last_us = -1.0;
        ring.window_sum_us = 0.0;
        ring.window_count = 0;
        ring.total_count = 0;
    }
    release_flip_ts_array(old);
}

// 2026-12-21（P0）：Begin(disjoint) → End(t0) → Dispatch → End(t1) → End(disjoint)。
// 仅当目标槽 !in_flight 时才开始；CreateQuery 失败置当前设备熔断，设备变更/重置复位。
struct FlipTsScope
{
    FlipTsRing *ring = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    ID3D11Device *dev = nullptr;
    std::size_t index = 0;
    bool active = false;
    ComPtr<ID3D11Query> qd;
    ComPtr<ID3D11Query> q0;
    ComPtr<ID3D11Query> q1;
    ComPtr<ID3D11Query> retired[12];

    // 2026-12-21（复审）：只在短临界区内取/还局部 ComPtr，D3D API 全部在锁外调用。
    FlipTsScope(FlipTsRing &r, ID3D11Device *d, ID3D11DeviceContext *c)
        : ring(&r), ctx(c), dev(d)
    {
        if (d == nullptr || c == nullptr || g_exiting.load(std::memory_order_acquire))
            return;
        bool was_inflight = false;
        bool need_create = false;
        {
            std::lock_guard<std::mutex> lock(g_flip_ts_mutex);
            if (g_exiting.load(std::memory_order_acquire))
                return;
            if (ring->device != d)
            {
                for (int i = 0; i < 4; ++i)
                {
                    retired[i * 3 + 0].Attach(ring->slots[i].disjoint.Detach());
                    retired[i * 3 + 1].Attach(ring->slots[i].t0.Detach());
                    retired[i * 3 + 2].Attach(ring->slots[i].t1.Detach());
                    ring->slots[i].in_flight = false;
                }
                ring->next = 0;
                ring->device = d;
                ring->device_failed = false;
                ring->last_us = -1.0;
                ring->window_sum_us = 0.0;
                ring->window_count = 0;
            }
            if (ring->device_failed)
                return;
            index = ring->next;
            ring->next = (ring->next + 1u) % 4u;
            FlipTsSlot &s = ring->slots[index];
            was_inflight = s.in_flight;
            qd = s.disjoint;
            q0 = s.t0;
            q1 = s.t1;
            need_create = (!s.disjoint || !s.t0 || !s.t1);
        }

        if (was_inflight)
        {
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj {};
            UINT64 t0 = 0;
            UINT64 t1 = 0;
            const HRESULT hd = ctx->GetData(qd.Get(), &dj, sizeof(dj),
                                            D3D11_ASYNC_GETDATA_DONOTFLUSH);
            const HRESULT h0 = ctx->GetData(q0.Get(), &t0, sizeof(t0),
                                            D3D11_ASYNC_GETDATA_DONOTFLUSH);
            const HRESULT h1 = ctx->GetData(q1.Get(), &t1, sizeof(t1),
                                            D3D11_ASYNC_GETDATA_DONOTFLUSH);
            bool still_inflight = false;
            {
                std::lock_guard<std::mutex> lock(g_flip_ts_mutex);
                if (g_exiting.load(std::memory_order_acquire) || ring->device != d)
                    return;
                FlipTsSlot &s = ring->slots[index];
                if (FAILED(hd) || FAILED(h0) || FAILED(h1))
                {
                    // 设备移除 / E_FAIL：立即清 in_flight，防止槽位永久卡死。
                    s.in_flight = false;
                }
                else if (hd == S_OK && h0 == S_OK && h1 == S_OK)
                {
                    s.in_flight = false;
                    if (!dj.Disjoint && dj.Frequency > 0 && t1 >= t0)
                    {
                        const double us = static_cast<double>(t1 - t0) * 1000000.0 /
                                          static_cast<double>(dj.Frequency);
                        ring->last_us = us;
                        ring->window_sum_us += us;
                        ++ring->window_count;
                        ++ring->total_count;
                    }
                }
                else
                {
                    still_inflight = true;
                }
            }
            if (still_inflight)
                return;
        }
        if (need_create)
        {
            ComPtr<ID3D11Query> newd;
            ComPtr<ID3D11Query> new0;
            ComPtr<ID3D11Query> new1;
            D3D11_QUERY_DESC qdesc {};
            qdesc.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
            HRESULT hr = dev->CreateQuery(&qdesc, newd.GetAddressOf());
            if (SUCCEEDED(hr) && newd)
            {
                qdesc.Query = D3D11_QUERY_TIMESTAMP;
                hr = dev->CreateQuery(&qdesc, new0.GetAddressOf());
            }
            if (SUCCEEDED(hr) && new0)
                hr = dev->CreateQuery(&qdesc, new1.GetAddressOf());
            if (FAILED(hr) || !newd || !new0 || !new1)
            {
                {
                    std::lock_guard<std::mutex> lock(g_flip_ts_mutex);
                    if (ring->device == d)
                        ring->device_failed = true;
                }
                if (g_exiting.load(std::memory_order_acquire))
                {
                    (void)newd.Detach();
                    (void)new0.Detach();
                    (void)new1.Detach();
                }
                return;
            }
            // 2026-12-21（逐行复核）：旧 s.* 与局部 qd/q0/q1 的引用先 Detach() 移出叶子锁，
            // 锁外按 g_exiting 释放或 Detach()；锁内不得再触发任何旧 COM 对象 Release()。
            ComPtr<ID3D11Query> oldq[12];
            bool committed = false;
            {
                std::lock_guard<std::mutex> lock(g_flip_ts_mutex);
                if (!g_exiting.load(std::memory_order_acquire) && ring->device == d)
                {
                    FlipTsSlot &s = ring->slots[index];
                    oldq[0].Attach(s.disjoint.Detach());
                    oldq[1].Attach(s.t0.Detach());
                    oldq[2].Attach(s.t1.Detach());
                    oldq[3].Attach(qd.Detach());
                    oldq[4].Attach(q0.Detach());
                    oldq[5].Attach(q1.Detach());
                    s.disjoint.Attach(newd.Detach());
                    s.t0.Attach(new0.Detach());
                    s.t1.Attach(new1.Detach());
                    qd = s.disjoint;
                    q0 = s.t0;
                    q1 = s.t1;
                    committed = true;
                }
            }
            release_flip_ts_array(oldq);
            if (!committed)
            {
                if (g_exiting.load(std::memory_order_acquire))
                {
                    (void)newd.Detach();
                    (void)new0.Detach();
                    (void)new1.Detach();
                }
                return;
            }
        }
        {
            std::lock_guard<std::mutex> lock(g_flip_ts_mutex);
            if (g_exiting.load(std::memory_order_acquire) || ring->device != d ||
                ring->device_failed)
                return;
        }
        ctx->Begin(qd.Get());
        ctx->End(q0.Get());
        active = true;
    }

    void end() noexcept
    {
        if (!active)
            return;
        ctx->End(q1.Get());
        ctx->End(qd.Get());
        {
            std::lock_guard<std::mutex> lock(g_flip_ts_mutex);
            if (!g_exiting.load(std::memory_order_acquire) && ring->device == dev &&
                qd.Get() != nullptr && ring->slots[index].disjoint.Get() == qd.Get())
                ring->slots[index].in_flight = true;
        }
        active = false;
    }

    ~FlipTsScope()
    {
        end();
        if (g_exiting.load(std::memory_order_acquire))
        {
            (void)qd.Detach();
            (void)q0.Detach();
            (void)q1.Detach();
            for (ComPtr<ID3D11Query> &q : retired)
                (void)q.Detach();
        }
    }
};
struct FlipTsWindow
{
    double avg_us = -1.0;
    std::uint32_t n = 0;
};

std::string fmt_prof_us(double v)
{
    if (v < 0.0)
        return "-1";
    char buf[64] {};
    std::snprintf(buf, sizeof(buf), "%.1f", v);
    return std::string(buf);
}

void log_dlssg_prof_window() noexcept
{
    FlipTsWindow dm {};
    FlipTsWindow hud {};
    FlipTsWindow ui {};
    double set_avg = -1.0;
    double get_avg = -1.0;
    std::uint32_t set_n = 0;
    std::uint32_t get_n = 0;
    {
        std::lock_guard<std::mutex> lock(g_flip_ts_mutex);
        auto take = [](FlipTsRing &ring) -> FlipTsWindow
        {
            FlipTsWindow w;
            if (ring.window_count > 0)
            {
                w.avg_us = ring.window_sum_us / static_cast<double>(ring.window_count);
                w.n = ring.window_count;
            }
            ring.window_sum_us = 0.0;
            ring.window_count = 0;
            return w;
        };
        dm = take(g_flip_ts_dm);
        hud = take(g_flip_ts_hudless);
        ui = take(g_flip_ts_ui);
        set_n = g_dlssg_prof_set_options_n;
        if (set_n > 0)
            set_avg = g_dlssg_prof_set_options_us / static_cast<double>(set_n);
        get_n = g_dlssg_prof_get_state_n;
        if (get_n > 0)
            get_avg = g_dlssg_prof_get_state_us / static_cast<double>(get_n);
        g_dlssg_prof_set_options_us = 0.0;
        g_dlssg_prof_set_options_n = 0;
        g_dlssg_prof_get_state_us = 0.0;
        g_dlssg_prof_get_state_n = 0;
    }
    log_msg(3, "ngx_dlssg_prof n=" +
                   std::to_string(g_dlssg_prof_frame_count.load(std::memory_order_relaxed)) +
                   " flip_dm_us=" + fmt_prof_us(dm.avg_us) +
                   " flip_dm_n=" + std::to_string(dm.n) +
                   " flip_hudless_us=" + fmt_prof_us(hud.avg_us) +
                   " flip_hudless_n=" + std::to_string(hud.n) +
                   " flip_ui_us=" + fmt_prof_us(ui.avg_us) +
                   " flip_ui_n=" + std::to_string(ui.n) +
                   " set_options_us=" + fmt_prof_us(set_avg) +
                   " set_options_n=" + std::to_string(set_n) +
                   " get_state_us=" + fmt_prof_us(get_avg) +
                   " get_state_n=" + std::to_string(get_n));
}
#endif


// 控制状态（仅由 g_control_mutex 保护）
FrameStateMachine g_frame_sm;
sl::FrameToken *g_cur_token = nullptr;
// 2026-12-27（下一帧 token 预热）：受 g_control_mutex 保护的单调 ABA epoch 与预热 token。
std::uint64_t g_prime_epoch = 0;
sl::FrameToken *g_primed_token = nullptr;
std::atomic<bool> g_render_submit_pending { false };
std::atomic<DWORD> g_present_thread_id { 0 };
ComPtr<ID3D11Device> g_d3d11_device;
ComPtr<ID3D12Device> g_native_d12;
void *g_proxy_swapchain = nullptr;
SwapchainDescSnapshot g_swapchain_desc;
PendingRealSwapchainDesc g_pending_real_sc_desc;
FrameDimsCache g_last_dims;
std::uint64_t g_last_v_post = 0;
SharedD12CacheEntry g_d12_depth[kInputBankCount];
SharedD12CacheEntry g_d12_motion[kInputBankCount];
SharedD12CacheEntry g_d12_hudless[kInputBankCount];
SharedD12CacheEntry g_d12_uialpha;
bool g_uialpha_tagged_prev = false;
std::vector<RetiredResource> g_retired;

// 2026-12-21（P5）：slDLSSGSetOptions 脏检查缓存、单调 epoch 与 UIAlpha Preset A 回退锁存。
DlssgOptionsKey g_last_submitted_opts {};
std::uint64_t g_opts_epoch = 0;
UiAlphaFallbackLatch g_uialpha_preset_a_latch {};
// 2026-12-21（P4）：slDLSSGGetState 采样门控（仅 g_control_mutex 保护）。
StateSampleGate g_state_sample_gate;
// 2026-12-25（OSD/FPS 浮窗 FG 呈现帧率检测）：仅在采样键变化首帧未达目标倍率时武装，
// 随后最多额外复查 6 帧以捕捉驱动异步生效的呈现倍率；受 g_control_mutex 保护。
// 2026-12-27：固定倍率 2x->4x 等切换后可能先回报旧倍率，故上限与注释统一为 6 帧。
std::uint8_t g_presented_warmup_probes = 0u;
// 2026-12-22（官方状态跃迁单帧 reset 与能力日志）：仅受 g_control_mutex 保护，
// 与 invalidate_dlssg_opts_locked 解耦，保证选项失效/UIAlpha 回退不误触发 reset。
TemporalResetTracker g_temporal_reset;
// 2026-12-22（DLSS-G 真实相机矩阵）：受既有 g_control_mutex 保护，与 g_temporal_reset 同 epoch 守卫。
CameraHistoryTracker g_camera_history;
bool g_caps_logged_this_swapchain = false;
// 2026-12-23（官方 MFG 3x..6x 与 Dynamic MFG）：受 g_control_mutex 保护。
// g_mfg_config 启动期写入一次，跨交换链保留；g_mfg_caps 每交换链重建复位。
MfgConfig g_mfg_config {};
MfgCapabilities g_mfg_caps {};
bool g_mfg_adjust_logged_this_swapchain = false;
// 与 g_mfg_caps.probed 分离：探测失败只置 attempted，避免 resolve_effective_mfg 误判为
// 已探测并打印假的 mfg_clamped / mfg_fallback 日志。
bool g_mfg_probe_attempted_this_swapchain = false;
// 无锁日志限频计数器；on_swapchain_created 复位以便每次交换链重建都能记录 reason=first。
std::atomic<std::uint32_t> g_temporal_reset_log_count { 0 };
// 2026-12-21（P2/P3）：本帧 ngx12 融合结果（由 FfxBackend 在 dispatch 后 note_dispatch_fusion 写入）。
std::atomic<bool> g_did_flip_this_frame { false };
std::atomic<bool> g_hudless_written_this_frame { false };
// 2026-12-25（DLSS SR 共享深度 1/4 JFA 前景布料深度补全）：本帧 SR 已共享修补且覆盖 DLSS-G 所需视图时置 true。
std::atomic<bool> g_did_cloth_repair_this_frame { false };
// 2026-12-27（DLSS-G 审计 Batch B）：与 g_frame_sm.in_frame && g_frame_sm.is_3d_frame 同步，
// 供热路径无锁阻断同帧二次 ffx::dispatch() 覆写已打 eValidUntilPresent tag 的共享 UAV。
std::atomic<bool> g_frame_3d_accepted { false };

void clear_all_fusion_flags() noexcept
{
    g_did_flip_this_frame.store(false, std::memory_order_release);
    g_hudless_written_this_frame.store(false, std::memory_order_release);
    g_did_cloth_repair_this_frame.store(false, std::memory_order_release);
}

void reset_state_sample_gate_locked() noexcept
{
    g_state_sample_gate.reset();
    g_presented_warmup_probes = 0u;
}

// 2026-12-27：调用方必须持有 g_control_mutex；递增 epoch 以使跨锁预热（ABA）失效。
void clear_primed_state_locked() noexcept
{
    ++g_prime_epoch;
    g_primed_token = nullptr;
    g_render_submit_pending.store(false, std::memory_order_release);
    g_pcl_ping_pending.store(false, std::memory_order_release);
    g_frame_sm.clear_primed_flags();
}

// 调用前提：仅持 g_control_mutex；严禁在持有任何叶子锁时调用。
void invalidate_dlssg_opts_locked() noexcept
{
    g_last_submitted_opts.valid = false;
    ++g_opts_epoch;
    g_uialpha_preset_a_latch.active = false;
    reset_state_sample_gate_locked();
}

// Streamline 加载/初始化状态（仅 init 路径，受 std::call_once 同步）
std::once_flag g_sl_init_once;
SlCoreFns g_core;
SlFeatureFns g_feature_fns;
std::atomic<bool> g_sl_loaded { false };
std::atomic<bool> g_sl_shutdown_done { false };
std::atomic<bool> g_sl_features_ready { false };
std::atomic<void *> g_sl_d3d_device { nullptr };
std::atomic<bool> g_xefg_native_mode { false };
// 2026-12-30（XeFG 双缓冲共享输入 Ping-Pong）：
// 仅 XeFG 模式在 3D 帧 Present 后翻转 0<->1；非 XeFG 经 select_input_bank 恒取 0。
// g_hudless_ready_this_frame 标记本帧是否真实写入当前槽 HUDLess；
// 2027-01-02（CO-H4-2-HUDLESS-FRESH-01）：原生 DLSS-G 与 XeFG 统一要求本帧新鲜，杜绝误读上一帧残留。
std::atomic<std::uint32_t> g_input_bank_idx { 0u };
std::atomic<bool> g_hudless_ready_this_frame { false };

inline std::uint32_t current_input_bank() noexcept
{
    return select_input_bank(g_xefg_native_mode.load(std::memory_order_acquire),
                             g_input_bank_idx.load(std::memory_order_acquire));
}
std::wstring g_streamline_dir;
// 2026-12-20：额外 Streamline 插件搜索目录（load_config 注入）。
// g_plugin_dir_storage / g_plugin_dir_ptrs 在 init_streamline_once 内构造并持久保留（slInit 期间有效）。
std::vector<std::wstring> g_extra_plugin_dirs;
std::vector<std::wstring> g_plugin_dir_storage;
std::vector<const wchar_t *> g_plugin_dir_ptrs;

// ============================================================================
// 日志（热路径零字符串拼接：调用点先做条件门控；低频事件才构造消息）
// ============================================================================

// level: 1=error, 2=warn, 3=info, 4=debug（与 blog::Level 语义对齐）。
void log_msg(int level, const std::string &msg) noexcept
{
    const auto cb = g_log_callback.load(std::memory_order_acquire);
    if (cb != nullptr)
    {
        cb(level, msg.c_str());
        return;
    }
    if (level <= 1)
        LOG_ERROR(blog::cat::fg, msg);
    else if (level == 2)
        LOG_WARN(blog::cat::fg, msg);
    else
        LOG_INFO(blog::cat::fg, msg);
}

#define NGX_DLSSG_LOG_ONCE(lvl, tag, expr) \
    do \
    { \
        static std::atomic<bool> s_once_##tag { false }; \
        if (!s_once_##tag.exchange(true, std::memory_order_relaxed)) \
            log_msg((lvl), (expr)); \
    } while (0)

void sl_api_error_callback(const sl::APIError &e)
{
    static std::atomic<std::uint32_t> s_api_err_count { 0 };
    const std::uint32_t n = s_api_err_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n > 4u && (n % 512u) != 0u)
        return;
    char buf[96] {};
    std::snprintf(buf, sizeof(buf), "ngx_dlssg api_error hr=0x%08lX",
                  static_cast<unsigned long>(e.hres));
    log_msg(2, std::string(buf));
}

void sl_log_message_callback(sl::LogType type, const char *msg)
{
    if (msg == nullptr)
        return;
    if (type != sl::LogType::eWarn && type != sl::LogType::eError)
        return;
    static std::atomic<std::uint32_t> s_sl_log_count { 0 };
    const std::uint32_t n = s_sl_log_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n > 16u && (n % 256u) != 0u)
        return;
    const std::string prefix = (type == sl::LogType::eError) ? "ngx_dlssg sl_err " : "ngx_dlssg sl_warn ";
    log_msg(type == sl::LogType::eError ? 1 : 2, prefix + msg);
}

// ============================================================================
// SEH 包装（2026-12-20 Stage B）
// 为什么每个 Streamline DLL 调用都必须单独包一层 noinline + POD：
//   Release 构建不加 /EHsc（见 Dx11FsrBridge/CMakeLists.txt），且 MSVC 不允许把 __try 与
//   需要 C++ 析构展开的局部对象放在同一函数（C2712）。因此包装体内不得出现 ComPtr /
//   std::string / LOG_*，只接收/返回 POD 状态码，日志与锁状态全由调用方在包装外处理
//   （口径与 NgxReflex.cpp 的 SEH 包装一致）。
// ============================================================================

__declspec(noinline) static sl::Result se_sl_init(
    SlCoreFns::PfnInit fn, const sl::Preferences *prefs, std::uint64_t version) noexcept
{
    if (fn == nullptr || prefs == nullptr)
        return sl::Result::eErrorMissingInputParameter;
    __try
    {
        return fn(*prefs, version);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return sl::Result::eErrorExceptionHandler;
    }
}

__declspec(noinline) static sl::Result se_sl_shutdown(
    SlCoreFns::PfnShutdown fn) noexcept
{
    if (fn == nullptr)
        return sl::Result::eErrorMissingInputParameter;
    __try
    {
        return fn();
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return sl::Result::eErrorExceptionHandler;
    }
}

__declspec(noinline) static sl::Result se_sl_is_feature_supported(
    SlCoreFns::PfnIsFeatureSupported fn, sl::Feature feature,
    const sl::AdapterInfo *adapter) noexcept
{
    if (fn == nullptr || adapter == nullptr)
        return sl::Result::eErrorMissingInputParameter;
    __try
    {
        return fn(feature, *adapter);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return sl::Result::eErrorExceptionHandler;
    }
}

__declspec(noinline) static sl::Result se_sl_get_feature_function(
    SlCoreFns::PfnGetFeatureFunction fn, sl::Feature feature, const char *name,
    void **out_fn) noexcept
{
    if (out_fn != nullptr)
        *out_fn = nullptr;
    if (fn == nullptr || name == nullptr || out_fn == nullptr)
        return sl::Result::eErrorMissingInputParameter;
    __try
    {
        return fn(feature, name, *out_fn);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *out_fn = nullptr;
        return sl::Result::eErrorExceptionHandler;
    }
}

__declspec(noinline) static sl::Result se_sl_set_d3d_device(
    SlCoreFns::PfnSetD3DDevice fn, void *device) noexcept
{
    if (fn == nullptr || device == nullptr)
        return sl::Result::eErrorMissingInputParameter;
    __try
    {
        return fn(device);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return sl::Result::eErrorExceptionHandler;
    }
}

__declspec(noinline) static sl::Result se_sl_upgrade_interface(
    SlCoreFns::PfnUpgradeInterface fn, void **iface) noexcept
{
    if (fn == nullptr || iface == nullptr)
        return sl::Result::eErrorMissingInputParameter;
    __try
    {
        return fn(iface);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return sl::Result::eErrorExceptionHandler;
    }
}

__declspec(noinline) static sl::Result se_sl_get_native_interface(
    SlCoreFns::PfnGetNativeInterface fn, void *proxy, void **native) noexcept
{
    if (native != nullptr)
        *native = nullptr;
    if (fn == nullptr || proxy == nullptr || native == nullptr)
        return sl::Result::eErrorMissingInputParameter;
    __try
    {
        return fn(proxy, native);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *native = nullptr;
        return sl::Result::eErrorExceptionHandler;
    }
}

__declspec(noinline) static sl::Result se_sl_get_new_frame_token(
    SlCoreFns::PfnGetNewFrameToken fn, sl::FrameToken **out_token,
    const std::uint32_t *frame_index) noexcept
{
    if (out_token != nullptr)
        *out_token = nullptr;
    if (fn == nullptr || out_token == nullptr)
        return sl::Result::eErrorMissingInputParameter;
    __try
    {
        return fn(*out_token, frame_index);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *out_token = nullptr;
        return sl::Result::eErrorExceptionHandler;
    }
}

__declspec(noinline) static sl::Result se_sl_set_constants(
    SlCoreFns::PfnSetConstants fn, const sl::Constants *values, const sl::FrameToken *frame,
    const sl::ViewportHandle *vp) noexcept
{
    if (fn == nullptr || values == nullptr || frame == nullptr || vp == nullptr)
        return sl::Result::eErrorMissingInputParameter;
    __try
    {
        return fn(*values, *frame, *vp);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return sl::Result::eErrorExceptionHandler;
    }
}

__declspec(noinline) static sl::Result se_sl_set_tag_for_frame(
    SlCoreFns::PfnSetTagForFrame fn, const sl::FrameToken *frame,
    const sl::ViewportHandle *vp, const sl::ResourceTag *tags,
    std::uint32_t num_tags) noexcept
{
    if (fn == nullptr || frame == nullptr || vp == nullptr ||
        (tags == nullptr && num_tags != 0))
        return sl::Result::eErrorMissingInputParameter;
    __try
    {
        return fn(*frame, *vp, tags, num_tags, nullptr);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return sl::Result::eErrorExceptionHandler;
    }
}

__declspec(noinline) static sl::Result se_sl_free_resources(
    SlCoreFns::PfnFreeResources fn, sl::Feature feature,
    const sl::ViewportHandle *vp) noexcept
{
    if (fn == nullptr || vp == nullptr)
        return sl::Result::eErrorMissingInputParameter;
    __try
    {
        return fn(feature, *vp);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return sl::Result::eErrorExceptionHandler;
    }
}

__declspec(noinline) static sl::Result se_sl_dlssg_set_options(
    SlFeatureFns::PfnDLSSGSetOptions fn, const sl::ViewportHandle *vp,
    const sl::DLSSGOptions *opts) noexcept
{
    if (fn == nullptr || vp == nullptr || opts == nullptr)
        return sl::Result::eErrorMissingInputParameter;
    __try
    {
        return fn(*vp, *opts);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return sl::Result::eErrorExceptionHandler;
    }
}

__declspec(noinline) static sl::Result se_sl_dlssg_get_state(
    SlFeatureFns::PfnDLSSGGetState fn, const sl::ViewportHandle *vp,
    sl::DLSSGState *state, const sl::DLSSGOptions *opts) noexcept
{
    if (fn == nullptr || vp == nullptr || state == nullptr)
        return sl::Result::eErrorMissingInputParameter;
    __try
    {
        return fn(*vp, *state, opts);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return sl::Result::eErrorExceptionHandler;
    }
}

__declspec(noinline) static sl::Result se_sl_reflex_set_options(
    SlFeatureFns::PfnReflexSetOptions fn, const sl::ReflexOptions *opts) noexcept
{
    if (fn == nullptr || opts == nullptr)
        return sl::Result::eErrorMissingInputParameter;
    __try
    {
        return fn(*opts);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return sl::Result::eErrorExceptionHandler;
    }
}

bool apply_sl_reflex_options(bool boost, const char *log_tag) noexcept
{
    if (g_feature_fns.reflex_set_options == nullptr)
        return false;
    sl::ReflexOptions ropt {};
    ropt.mode = boost ? sl::ReflexMode::eLowLatencyWithBoost : sl::ReflexMode::eLowLatency;
    ropt.frameLimitUs = 0;
    ropt.useMarkersToOptimize = false;
    const sl::Result rr = se_sl_reflex_set_options(g_feature_fns.reflex_set_options, &ropt);
    if (rr == sl::Result::eOk)
    {
        g_applied_reflex_boost.store(boost, std::memory_order_release);
        log_msg(3, std::string("ngx_dlssg ") + log_tag +
                       (boost ? " mode=boost res=0" : " mode=on res=0"));
        return true;
    }
    log_msg(2, std::string("ngx_dlssg ") + log_tag + "_failed res=" +
                   std::to_string(static_cast<int>(rr)));
    return false;
}

__declspec(noinline) static sl::Result se_sl_reflex_sleep(
    SlFeatureFns::PfnReflexSleep fn, const sl::FrameToken *frame) noexcept
{
    if (fn == nullptr || frame == nullptr)
        return sl::Result::eErrorMissingInputParameter;
    __try
    {
        return fn(*frame);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return sl::Result::eErrorExceptionHandler;
    }
}

__declspec(noinline) static sl::Result se_sl_pcl_set_marker(
    SlFeatureFns::PfnPCLSetMarker fn, sl::PCLMarker marker,
    const sl::FrameToken *frame) noexcept
{
    if (fn == nullptr || frame == nullptr)
        return sl::Result::eErrorMissingInputParameter;
    __try
    {
        return fn(marker, *frame);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return sl::Result::eErrorExceptionHandler;
    }
}

__declspec(noinline) static sl::Result se_sl_pcl_get_state(
    SlFeatureFns::PfnPCLGetState fn, sl::PCLState *state) noexcept
{
    if (fn == nullptr || state == nullptr)
        return sl::Result::eErrorMissingInputParameter;
    __try
    {
        return fn(*state);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return sl::Result::eErrorExceptionHandler;
    }
}

__declspec(noinline) static sl::Result se_sl_pcl_set_options(
    SlFeatureFns::PfnPCLSetOptions fn, const sl::PCLOptions *opts) noexcept
{
    if (fn == nullptr || opts == nullptr)
        return sl::Result::eErrorMissingInputParameter;
    __try
    {
        return fn(*opts);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return sl::Result::eErrorExceptionHandler;
    }
}

// 2026-12-27（DLSS-G PCL Ping 握手）：slPCLSetOptions / slPCLGetState 非线程安全，
// 仅在 init_streamline_swapchain() 初始化路径调用；低频路径不用 LOG_ONCE 以反映换设备重绑变化。
void configure_sl_pcl_ping() noexcept
{
    g_pcl_ping_msg.store(0u, std::memory_order_release);
    g_pcl_ping_pending.store(false, std::memory_order_release);
    if (g_feature_fns.pcl_set_options == nullptr || g_feature_fns.pcl_get_state == nullptr)
    {
        log_msg(2, "ngx_dlssg pcl_ping_unavailable reason=fn_missing");
        return;
    }
    sl::PCLOptions opt {};
    opt.virtualKey = sl::PCLHotKey::eUsePingMessage;
    opt.idThread = 0u;
    const sl::Result r_opt = se_sl_pcl_set_options(g_feature_fns.pcl_set_options, &opt);
    if (r_opt != sl::Result::eOk)
    {
        log_msg(2, "ngx_dlssg pcl_ping_unavailable step=set_options res=" +
                       std::to_string(static_cast<int>(r_opt)) + " msg=0");
        return;
    }
    sl::PCLState state {};
    state.statsWindowMessage = 0u;
    const sl::Result r_st = se_sl_pcl_get_state(g_feature_fns.pcl_get_state, &state);
    if (r_st != sl::Result::eOk || !is_valid_pcl_ping_message(state.statsWindowMessage))
    {
        log_msg(2, "ngx_dlssg pcl_ping_unavailable step=get_state res=" +
                       std::to_string(static_cast<int>(r_st)) +
                       " msg=" + std::to_string(state.statsWindowMessage));
        return;
    }
    g_pcl_ping_msg.store(state.statsWindowMessage, std::memory_order_release);
    log_msg(3, "ngx_dlssg pcl_ping_ready msg=" + std::to_string(state.statsWindowMessage));
}

// 2026-12-27（DLSS-G PCL Ping 握手）：调用前提为已持有 g_pcl_mutex 且未持有 g_control_mutex。
void emit_pending_pcl_ping_under_pcl_mutex(sl::FrameToken *ft) noexcept
{
    if (ft == nullptr || g_feature_fns.pcl_set_marker == nullptr)
        return;
    if (!g_pcl_ping_pending.exchange(false, std::memory_order_acq_rel))
        return;
    const sl::Result r = se_sl_pcl_set_marker(
        g_feature_fns.pcl_set_marker, sl::PCLMarker::ePCLatencyPing, ft);
    const std::uint64_t rx = g_pcl_ping_rx_count.load(std::memory_order_relaxed);
    NGX_DLSSG_LOG_ONCE(r == sl::Result::eOk ? 3 : 2, dlssg_pcl_ping_emitted,
                       std::string("ngx_dlssg pcl_ping_emitted res=") +
                           std::to_string(static_cast<int>(r)) +
                           " rx=" + std::to_string(rx));
}

// 升级后的 D3D12 代理设备/工厂属于 Streamline 外部代码，COM 调用同样做 SEH 保护。
__declspec(noinline) static HRESULT se_d12_create_command_queue(
    ID3D12Device *dev, const D3D12_COMMAND_QUEUE_DESC *desc,
    ID3D12CommandQueue **out_queue) noexcept
{
    if (out_queue != nullptr)
        *out_queue = nullptr;
    if (dev == nullptr || desc == nullptr || out_queue == nullptr)
        return E_INVALIDARG;
    __try
    {
        return dev->CreateCommandQueue(desc, __uuidof(ID3D12CommandQueue),
                                       reinterpret_cast<void **>(out_queue));
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *out_queue = nullptr;
        return E_FAIL;
    }
}

__declspec(noinline) static HRESULT se_factory_create_swapchain_for_hwnd(
    IDXGIFactory2 *factory, IUnknown *queue, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1 *desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fs_desc, IDXGIOutput *restrict_out,
    IDXGISwapChain1 **out_sc) noexcept
{
    if (out_sc != nullptr)
        *out_sc = nullptr;
    if (factory == nullptr || queue == nullptr || desc == nullptr || out_sc == nullptr)
        return E_INVALIDARG;
    __try
    {
        return factory->CreateSwapChainForHwnd(queue, hwnd, desc, fs_desc, restrict_out,
                                               out_sc);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *out_sc = nullptr;
        return E_FAIL;
    }
}

// 2026-12-20（复审 MAJOR-1）：从真实交换链（Streamline 代理/原交换链）读取描述，SEH 保护。
__declspec(noinline) static HRESULT se_swapchain4_get_desc1(
    IDXGISwapChain4 *sc, DXGI_SWAP_CHAIN_DESC1 *out_desc) noexcept
{
    if (sc == nullptr || out_desc == nullptr)
        return E_INVALIDARG;
    __try
    {
        return sc->GetDesc1(out_desc);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return E_FAIL;
    }
}

// ============================================================================
// 运行期路径与 DLL 校验
// ============================================================================

bool get_module_dir(std::wstring &out_dir)
{
    HMODULE mod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&get_module_dir), &mod) == FALSE ||
        mod == nullptr)
        return false;
    wchar_t path[MAX_PATH * 4] {};
    const DWORD len = GetModuleFileNameW(mod, path, static_cast<DWORD>(sizeof(path) / sizeof(path[0])));
    if (len == 0 || len >= static_cast<DWORD>(sizeof(path) / sizeof(path[0])))
        return false;
    const std::wstring full(path, len);
    const std::size_t slash = full.find_last_of(L"\\/");
    if (slash == std::wstring::npos)
        return false;
    out_dir = full.substr(0, slash);
    return true;
}

// 定位 Streamline 候选目录（尾部带反斜杠，便于直接拼文件名，去重）：
// 1) <BridgeDir>\..\NVIDIA\Streamline\（既有主路径，优先级最高）；
// 2) <BridgeDir>\..\OptiScaler\Streamline\（随包 payload\OptiScaler\Streamline）；
// 3) 已加载 OptiScaler.dll 所在目录的 \Streamline\ 与自身目录；
// 4) <BridgeDir>\Streamline\。
// 2026-12-21：OptiScaler 随包把 Streamline 2.14.16 放在 payload\OptiScaler\Streamline，
// 且 nvngx_dlssg.dll 在同父目录 payload\OptiScaler；不再假设只有 <BridgeDir>\..\NVIDIA\Streamline。
bool get_loaded_optiscaler_dir(std::wstring &out_dir)
{
    HMODULE mod = GetModuleHandleW(L"OptiScaler.dll");
    if (mod == nullptr)
        return false;
    wchar_t path[MAX_PATH * 4] {};
    const DWORD len = GetModuleFileNameW(mod, path, static_cast<DWORD>(sizeof(path) / sizeof(path[0])));
    if (len == 0 || len >= static_cast<DWORD>(sizeof(path) / sizeof(path[0])))
        return false;
    const std::wstring full(path, len);
    const std::size_t slash = full.find_last_of(L"\\/");
    if (slash == std::wstring::npos)
        return false;
    out_dir = full.substr(0, slash);
    return true;
}

std::vector<std::wstring> collect_streamline_candidates()
{
    std::vector<std::wstring> out;
    auto add_dir = [&out](const std::wstring &raw)
    {
        if (raw.empty())
            return;
        std::wstring norm = raw;
        for (wchar_t &ch : norm)
        {
            if (ch == L'/')
                ch = L'\\';
        }
        while (norm.size() > 3u && norm.back() == L'\\')
            norm.pop_back();
        if (norm.empty())
            return;
        const std::wstring with_sep = norm + L"\\";
        for (const std::wstring &e : out)
        {
            if (_wcsicmp(e.c_str(), with_sep.c_str()) == 0)
                return;
        }
        out.push_back(with_sep);
    };

    std::wstring bridge_dir;
    if (get_module_dir(bridge_dir))
    {
        add_dir(bridge_dir + L"\\..\\NVIDIA\\Streamline");
        add_dir(bridge_dir + L"\\..\\OptiScaler\\Streamline");
    }
    std::wstring optiscaler_dir;
    if (get_loaded_optiscaler_dir(optiscaler_dir))
    {
        add_dir(optiscaler_dir + L"\\Streamline");
        add_dir(optiscaler_dir);
    }
    if (!bridge_dir.empty())
        add_dir(bridge_dir + L"\\Streamline");
    return out;
}

bool resolve_streamline_dir(std::wstring &out_dir)
{
    std::wstring bridge_dir;
    if (!get_module_dir(bridge_dir))
        return false;
    out_dir = bridge_dir;
    out_dir += L"\\..\\NVIDIA\\Streamline\\";
    return true;
}

bool file_exists(const std::wstring &path)
{
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool has_dlssg_runtime(const std::wstring &cand_dir, const std::wstring &optiscaler_dir)
{
    if (file_exists(cand_dir + L"nvngx_dlssg.dll"))
        return true;
    if (file_exists(cand_dir + L"..\\nvngx_dlssg.dll"))
        return true;
    if (!optiscaler_dir.empty() && file_exists(optiscaler_dir + L"\\nvngx_dlssg.dll"))
        return true;
    std::wstring bridge_dir;
    if (get_module_dir(bridge_dir) &&
        file_exists(bridge_dir + L"\\..\\NVIDIA\\DLSS\\nvngx_dlssg.dll"))
        return true;
    std::vector<std::wstring> extra;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        extra = g_extra_plugin_dirs;
    }
    for (const std::wstring &d : extra)
    {
        std::wstring norm = d;
        for (wchar_t &ch : norm)
        {
            if (ch == L'/')
                ch = L'\\';
        }
        while (norm.size() > 3u && norm.back() == L'\\')
            norm.pop_back();
        if (!norm.empty() && file_exists(norm + L"\\nvngx_dlssg.dll"))
            return true;
    }
    return false;
}

bool check_runtime_files(std::wstring &out_dir)
{
    static const wchar_t *const kStreamlineDlls[] = {
        L"sl.interposer.dll",
        L"sl.common.dll",
        L"sl.dlss_g.dll",
        L"sl.reflex.dll",
        L"sl.pcl.dll",
    };
    std::wstring optiscaler_dir;
    (void)get_loaded_optiscaler_dir(optiscaler_dir);
    const std::vector<std::wstring> candidates = collect_streamline_candidates();
    for (const std::wstring &cand : candidates)
    {
        bool all_streamline = true;
        for (const wchar_t *name : kStreamlineDlls)
        {
            if (!file_exists(cand + name))
            {
                all_streamline = false;
                break;
            }
        }
        if (!all_streamline)
            continue;
        // 2026-12-26（OptiScaler 转接兼容）：当 OptiScaler.dll 已加载时，非 DLSS-G 显卡可能仅携带
        // Streamline 运行时并由 OptiScaler 拦截转接至 FSR FG / OptiFG，无需强求 nvngx_dlssg.dll 存在。
        if (optiscaler_dir.empty() && !has_dlssg_runtime(cand, optiscaler_dir))
            continue;
        out_dir = cand;
        return true;
    }
    return false;
}

// 校验 sl.interposer.dll FileVersion 前缀 2.14.16.（Stage A E1：Streamline v2.14.16）。
bool check_interposer_version(const std::wstring &dir)
{
    const std::wstring path = dir + L"sl.interposer.dll";
    DWORD handle = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &handle);
    if (size == 0)
        return false;
    std::vector<std::uint8_t> buffer(size);
    if (GetFileVersionInfoW(path.c_str(), handle, size, buffer.data()) == FALSE)
        return false;
    VS_FIXEDFILEINFO *info = nullptr;
    UINT info_len = 0;
    if (VerQueryValueW(buffer.data(), L"\\", reinterpret_cast<void **>(&info), &info_len) == FALSE ||
        info == nullptr || info_len < sizeof(VS_FIXEDFILEINFO) || info->dwSignature != 0xFEEF04BDu)
        return false;
    const unsigned major = info->dwFileVersionMS >> 16;
    const unsigned minor = info->dwFileVersionMS & 0xFFFFu;
    const unsigned build = info->dwFileVersionLS >> 16;
    return major == 2u && minor == 14u && build == 16u;
}

// ============================================================================
// Streamline 动态加载与 slInit（仅一次）
// ============================================================================

template <typename T>
T get_proc(HMODULE mod, const char *name)
{
    return reinterpret_cast<T>(GetProcAddress(mod, name));
}

bool path_is_pure_ascii(const std::wstring &s) noexcept
{
    for (const wchar_t ch : s)
    {
        if (ch >= 0x80)
            return false;
    }
    return !s.empty();
}

// 2026-12-26（OptiScaler v10.0.1 StreamlineHooks 中文路径兼容）：
// OptiScaler 的 StreamlineHooks::hookInterposer 使用 GetModuleFileNameA 读取 sl.interposer.dll
// 路径后按 CP_UTF8 转宽字符再调 GetFileVersionInfoW；当路径含中文（GBK 字节）时转换失败，
// 导致其把 Streamline 版本误判为 0.0.0（< 2），进而跳过全部 SL v2 Hook（含 slGetFeatureFunction /
// dummy_slDLSSGSetOptions），使 OptiScaler 的 DLSSG via Streamline 无法感知 Bridge 的帧生成开关。
// sl.interposer.dll 仅依赖系统 DLL 与 VC++ 运行库，插件目录仍由 sl::Preferences::pathsToPlugins
// 宽字符传入，故在检测到 OptiScaler.dll 且路径含非 ASCII 时，将 sl.interposer.dll 暂存到纯 ASCII
// 路径加载（同大小+同时间戳直接复用，失败则静默回落原路径）。
bool stage_ascii_interposer_for_optiscaler(const std::wstring &src_path,
                                           std::wstring &out_path)
{
    if (GetModuleHandleW(L"OptiScaler.dll") == nullptr || path_is_pure_ascii(src_path))
        return false;

    std::vector<std::wstring> roots;
    wchar_t temp_buf[MAX_PATH * 2] {};
    const DWORD temp_len = GetTempPathW(static_cast<DWORD>(std::size(temp_buf)), temp_buf);
    if (temp_len > 0 && temp_len < std::size(temp_buf))
    {
        std::wstring t(temp_buf, temp_len);
        while (t.size() > 3u && (t.back() == L'\\' || t.back() == L'/'))
            t.pop_back();
        if (path_is_pure_ascii(t))
            roots.push_back(std::move(t));
    }
    roots.emplace_back(L"C:\\Users\\Public");

    WIN32_FILE_ATTRIBUTE_DATA src_attr {};
    const bool has_src_attr =
        (GetFileAttributesExW(src_path.c_str(), GetFileExInfoStandard, &src_attr) != FALSE);

    for (const std::wstring &root : roots)
    {
        const std::wstring stage_dir = root + L"\\Dx11FsrBridge_sl";
        if (CreateDirectoryW(stage_dir.c_str(), nullptr) == FALSE &&
            GetLastError() != ERROR_ALREADY_EXISTS)
        {
            continue;
        }
        const std::wstring dst = stage_dir + L"\\sl.interposer.dll";
        bool up_to_date = false;
        if (has_src_attr)
        {
            WIN32_FILE_ATTRIBUTE_DATA dst_attr {};
            if (GetFileAttributesExW(dst.c_str(), GetFileExInfoStandard, &dst_attr) != FALSE &&
                dst_attr.nFileSizeHigh == src_attr.nFileSizeHigh &&
                dst_attr.nFileSizeLow == src_attr.nFileSizeLow &&
                dst_attr.ftLastWriteTime.dwHighDateTime ==
                    src_attr.ftLastWriteTime.dwHighDateTime &&
                dst_attr.ftLastWriteTime.dwLowDateTime ==
                    src_attr.ftLastWriteTime.dwLowDateTime)
            {
                up_to_date = true;
            }
        }
        if (up_to_date || CopyFileW(src_path.c_str(), dst.c_str(), FALSE) != FALSE)
        {
            out_path = dst;
            return true;
        }
    }
    return false;
}

// 2026-12-27（DLSS-G 帧生成渲染预设）：SEH 保护 NVAPI DRS 结构体覆写，避免跨 DLL 异常崩溃。
__declspec(noinline) static bool se_apply_drs_preset_override(
    std::uint32_t setting_id, void *pSetting, int desired_preset) noexcept
{
    __try
    {
        return apply_drs_dlssg_preset_override(
            setting_id, static_cast<NvDrsSettingV1 *>(pSetting), desired_preset);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// 2026-12-27（DLSS-G 审计 Batch B）：SEH 保护 nvapi_QueryInterface 调用，防止异常穿透 DLL 边界。
__declspec(noinline) static void *se_nvapi_query_interface(
    PfnNvApiQueryInterface qi, unsigned int id) noexcept
{
    if (qi == nullptr)
        return nullptr;
    __try
    {
        return qi(id);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return nullptr;
    }
}

int __cdecl hooked_nvapi_drs_get_setting(void *hSession, void *hProfile,
                                         std::uint32_t setting_id, void *pSetting)
{
    struct InFlightGuard
    {
        InFlightGuard() noexcept
        {
            g_nvapi_drs_in_flight.fetch_add(1u, std::memory_order_acq_rel);
        }
        ~InFlightGuard() noexcept
        {
            g_nvapi_drs_in_flight.fetch_sub(1u, std::memory_order_release);
        }
    } guard;

    const PfnNvApiDrsGetSetting orig = g_orig_nvapi_drs_get_setting;
    if (orig == nullptr)
        return -1;
    const int orig_res = orig(hSession, hProfile, setting_id, pSetting);
    if (!g_nvapi_drs_hook_active.load(std::memory_order_acquire))
        return orig_res;
    if (orig_res != kNvApiOk && orig_res != kNvApiSettingNotFound)
        return orig_res;
    const int preset = g_dlssg_render_preset.load(std::memory_order_acquire);
    if (setting_id == kDrsIdDlssFgRenderPreset && preset >= 1 && preset <= kDlssgRenderPresetMax &&
        pSetting != nullptr)
    {
        if (se_apply_drs_preset_override(setting_id, pSetting, preset))
        {
            if (!g_nvapi_drs_override_logged.exchange(true, std::memory_order_acq_rel))
            {
                log_msg(2, std::string("ngx_dlssg drs_preset_override id=0x10E41DF1 preset=") +
                               std::to_string(preset) + "(" + render_preset_label(preset) +
                               ") orig_res=" + std::to_string(orig_res));
            }
            return kNvApiOk;
        }
    }
    return orig_res;
}

void install_nvapi_drs_preset_hook() noexcept
{
    const int preset = g_dlssg_render_preset.load(std::memory_order_acquire);
    if (preset == 0)
        return;
    HMODULE mod_to_free = nullptr;
    const char *skip_reason = nullptr;
    LONG fail_status = NO_ERROR;
    bool installed_ok = false;
    {
        std::lock_guard<std::mutex> lock(g_nvapi_drs_hook_mutex);
        if (g_nvapi_drs_hook_attached)
            return;
        // 统一持有 nvapi64.dll 的 1 个自有引用计数，防止挂钩期间模块被卸载。
        HMODULE mod = nullptr;
        if (!GetModuleHandleExW(0, L"nvapi64.dll", &mod) || mod == nullptr)
            mod = LoadLibraryW(L"nvapi64.dll");
        if (mod == nullptr)
        {
            skip_reason = "nvapi64_missing";
        }
        else
        {
            FARPROC proc = GetProcAddress(mod, "nvapi_QueryInterface");
            if (proc == nullptr)
            {
                mod_to_free = mod;
                skip_reason = "qi_missing";
            }
            else
            {
                void *drs_fn = se_nvapi_query_interface(
                    reinterpret_cast<PfnNvApiQueryInterface>(proc), kNvApiIdDrsGetSetting);
                if (drs_fn == nullptr)
                {
                    mod_to_free = mod;
                    skip_reason = "drs_get_setting_missing";
                }
                else
                {
                    // 2026-12-27（审计 Batch B）：直接 Detour NvAPI_DRS_GetSetting，
                    // 必须在 DetourTransactionBegin() 前赋值 g_orig_nvapi_drs_get_setting。
                    g_orig_nvapi_drs_get_setting = reinterpret_cast<PfnNvApiDrsGetSetting>(drs_fn);
                    LONG status = DetourTransactionBegin();
                    if (status == NO_ERROR)
                        status = DetourUpdateThread(GetCurrentThread());
                    if (status == NO_ERROR)
                    {
                        status = DetourAttach(
                            reinterpret_cast<PVOID *>(&g_orig_nvapi_drs_get_setting),
                            reinterpret_cast<PVOID>(&hooked_nvapi_drs_get_setting));
                    }
                    if (status == NO_ERROR)
                        status = DetourTransactionCommit();
                    else
                        (void)DetourTransactionAbort();

                    if (status == NO_ERROR)
                    {
                        g_nvapi_mod = mod;
                        g_nvapi_drs_hook_attached = true;
                        g_nvapi_drs_hook_active.store(true, std::memory_order_release);
                        installed_ok = true;
                    }
                    else
                    {
                        g_orig_nvapi_drs_get_setting = nullptr;
                        mod_to_free = mod;
                        fail_status = status;
                    }
                }
            }
        }
    }
    if (mod_to_free != nullptr)
        FreeLibrary(mod_to_free);
    if (installed_ok)
    {
        log_msg(2, std::string("ngx_dlssg drs_preset_hook installed=1 preset=") +
                       std::to_string(preset) + "(" + render_preset_label(preset) + ")");
    }
    else if (skip_reason != nullptr)
    {
        log_msg(2, std::string("ngx_dlssg drs_preset_hook skipped reason=") + skip_reason);
    }
    else
    {
        log_msg(2, "ngx_dlssg drs_preset_hook install_failed status=" +
                       std::to_string(fail_status));
    }
}

void uninstall_nvapi_drs_preset_hook(bool process_exiting) noexcept
{
    g_nvapi_drs_hook_active.store(false, std::memory_order_release);
    if (process_exiting)
        return;
    HMODULE mod_to_free = nullptr;
    bool need_pin_self = false;
    {
        // 2026-12-27（审计 Batch B）：阻塞加锁，避免 try_to_lock 静默跳过 DetourDetach。
        std::lock_guard<std::mutex> lock(g_nvapi_drs_hook_mutex);
        if (!g_nvapi_drs_hook_attached || g_orig_nvapi_drs_get_setting == nullptr)
            return;
        LONG status = DetourTransactionBegin();
        if (status == NO_ERROR)
            status = DetourUpdateThread(GetCurrentThread());
        if (status == NO_ERROR)
        {
            status = DetourDetach(reinterpret_cast<PVOID *>(&g_orig_nvapi_drs_get_setting),
                                  reinterpret_cast<PVOID>(&hooked_nvapi_drs_get_setting));
        }
        if (status == NO_ERROR)
            status = DetourTransactionCommit();
        else
            (void)DetourTransactionAbort();
        if (status == NO_ERROR)
        {
            // DetourDetach 已把 g_orig_nvapi_drs_get_setting 恢复为真实目标地址，绝不清零。
            g_nvapi_drs_hook_attached = false;
            mod_to_free = g_nvapi_mod;
            g_nvapi_mod = nullptr;
        }
        else
        {
            need_pin_self = true;
        }
    }
    if (mod_to_free != nullptr)
    {
        bool drained = false;
        for (int i = 0; i < 20; ++i)
        {
            if (g_nvapi_drs_in_flight.load(std::memory_order_acquire) == 0u)
            {
                drained = true;
                break;
            }
            Sleep(1);
        }
        if (drained)
        {
            FreeLibrary(mod_to_free);
        }
        else
        {
            // 有界等待后仍有在途调用：放弃释放 nvapi64.dll 并钉住本 DLL 防卸载后跳入未映射代码。
            need_pin_self = true;
        }
    }
    if (need_pin_self)
    {
        HMODULE self_pin = nullptr;
        (void)GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&hooked_nvapi_drs_get_setting), &self_pin);
    }
}

void init_streamline_once()
{
    if (g_xefg_native_mode.load(std::memory_order_acquire))
    {
        std::wstring xefg_dir;
        std::wstring xefg_xess;
        if (!xefg_native::check_runtime_files(xefg_dir, xefg_xess))
        {
            log_msg(1, "ngx_dlssg xefg_init_failed step=runtime_files");
            return;
        }
        g_core = SlCoreFns {};
        g_core.module = nullptr;
        g_core.init = &xefg_native::sl_init;
        g_core.shutdown = &xefg_native::sl_shutdown;
        g_core.is_feature_supported = &xefg_native::sl_is_feature_supported;
        g_core.get_feature_function = &xefg_native::sl_get_feature_function;
        g_core.set_d3d_device = &xefg_native::sl_set_d3d_device;
        g_core.upgrade_interface = &xefg_native::sl_upgrade_interface;
        g_core.get_native_interface = &xefg_native::sl_get_native_interface;
        g_core.get_new_frame_token = &xefg_native::sl_get_new_frame_token;
        g_core.set_tag_for_frame = &xefg_native::sl_set_tag_for_frame;
        g_core.set_constants = &xefg_native::sl_set_constants;
        g_core.free_resources = &xefg_native::sl_free_resources;

        static constexpr sl::Feature kXeFeats[3] = {
            sl::kFeatureDLSS_G,
            sl::kFeatureReflex,
            sl::kFeaturePCL,
        };
        sl::Preferences prefs {};
        prefs.showConsole = false;
        prefs.logLevel = sl::LogLevel::eDefault;
        prefs.featuresToLoad = kXeFeats;
        prefs.numFeaturesToLoad = 3;
        prefs.applicationId = kDefaultNgxAppId;
        prefs.renderAPI = sl::RenderAPI::eD3D12;

        const sl::Result res = se_sl_init(g_core.init, &prefs, sl::kSDKVersion);
        if (res != sl::Result::eOk)
        {
            log_msg(1, "ngx_dlssg xefg_init_failed step=slInit res=" +
                           std::to_string(static_cast<int>(res)));
            g_core = SlCoreFns {};
            return;
        }
        g_sl_loaded.store(true, std::memory_order_release);
        log_msg(3, "ngx_dlssg xefg_native_init ok");
        return;
    }

    std::wstring dir;
    if (!check_runtime_files(dir))
    {
        log_msg(1, "ngx_dlssg init_failed step=runtime_files");
        return;
    }
    // 2026-12-21：流式日志用 ASCII 目录名，避免 wide->char 截断丢中文路径。
    const std::string dir_ascii = [](const std::wstring &ws) -> std::string
    {
        std::string out;
        out.reserve(ws.size());
        for (const wchar_t ch : ws)
            out.push_back(ch < 0x80 ? static_cast<char>(ch) : '?');
        return out;
    }(dir);
    log_msg(3, "ngx_dlssg streamline_dir=" + dir_ascii);

    std::wstring interposer = dir + L"sl.interposer.dll";
    std::wstring staged_interposer;
    if (stage_ascii_interposer_for_optiscaler(interposer, staged_interposer))
    {
        interposer = staged_interposer;
        std::string staged_ascii;
        staged_ascii.reserve(interposer.size());
        for (const wchar_t ch : interposer)
            staged_ascii.push_back(ch < 0x80 ? static_cast<char>(ch) : '?');
        log_msg(3, "ngx_dlssg interposer_ascii_stage path=" + staged_ascii);
    }
    HMODULE mod = LoadLibraryExW(interposer.c_str(), nullptr,
                                 LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                                     LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (mod == nullptr)
        mod = LoadLibraryW(interposer.c_str());
    if (mod == nullptr)
    {
        log_msg(1, "ngx_dlssg init_failed step=load_interposer gle=" +
                       std::to_string(GetLastError()));
        return;
    }

    g_core.module = mod;
    g_core.init = get_proc<SlCoreFns::PfnInit>(mod, "slInit");
    g_core.shutdown = get_proc<SlCoreFns::PfnShutdown>(mod, "slShutdown");
    g_core.is_feature_supported =
        get_proc<SlCoreFns::PfnIsFeatureSupported>(mod, "slIsFeatureSupported");
    g_core.get_feature_function =
        get_proc<SlCoreFns::PfnGetFeatureFunction>(mod, "slGetFeatureFunction");
    g_core.set_d3d_device = get_proc<SlCoreFns::PfnSetD3DDevice>(mod, "slSetD3DDevice");
    g_core.upgrade_interface =
        get_proc<SlCoreFns::PfnUpgradeInterface>(mod, "slUpgradeInterface");
    g_core.get_native_interface =
        get_proc<SlCoreFns::PfnGetNativeInterface>(mod, "slGetNativeInterface");
    g_core.get_new_frame_token =
        get_proc<SlCoreFns::PfnGetNewFrameToken>(mod, "slGetNewFrameToken");
    g_core.set_tag_for_frame =
        get_proc<SlCoreFns::PfnSetTagForFrame>(mod, "slSetTagForFrame");
    g_core.set_constants = get_proc<SlCoreFns::PfnSetConstants>(mod, "slSetConstants");
    g_core.free_resources =
        get_proc<SlCoreFns::PfnFreeResources>(mod, "slFreeResources");

    if (g_core.init == nullptr || g_core.shutdown == nullptr ||
        g_core.is_feature_supported == nullptr || g_core.get_feature_function == nullptr ||
        g_core.set_d3d_device == nullptr || g_core.upgrade_interface == nullptr ||
        g_core.get_native_interface == nullptr || g_core.get_new_frame_token == nullptr ||
        g_core.set_tag_for_frame == nullptr || g_core.set_constants == nullptr ||
        g_core.free_resources == nullptr)
    {
        log_msg(1, "ngx_dlssg init_failed step=core_symbols");
        FreeLibrary(mod);
        g_core = SlCoreFns {};
        return;
    }

    // 2026-12-20：Streamline 插件路径需同时包含 Streamline 与 DLSS 目录，
    // 否则 slInit 找不到 nvngx_dlss.dll（会回落驱动旧版 310.2.1）或 nvngx_dlssg.dll；
    // 同时追加用户配置的 NgxFeatureDirs。
    g_streamline_dir = dir;
    if (!g_streamline_dir.empty() &&
        (g_streamline_dir.back() == L'\\' || g_streamline_dir.back() == L'/'))
    {
        g_streamline_dir.pop_back();
    }
    g_plugin_dir_storage.clear();
    g_plugin_dir_ptrs.clear();
    auto append_dir = [](const std::wstring &raw, bool require_exists)
    {
        if (raw.empty())
            return;
        wchar_t full[MAX_PATH * 2] {};
        const DWORD n = GetFullPathNameW(
            raw.c_str(), static_cast<DWORD>(sizeof(full) / sizeof(full[0])), full, nullptr);
        std::wstring norm = (n > 0 && n < sizeof(full) / sizeof(full[0])) ? std::wstring(full, n) : raw;
        while (norm.size() > 3u && (norm.back() == L'\\' || norm.back() == L'/'))
            norm.pop_back();
        if (norm.empty())
            return;
        if (require_exists)
        {
            const DWORD attr = GetFileAttributesW(norm.c_str());
            if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) == 0)
                return;
        }
        for (const std::wstring &e : g_plugin_dir_storage)
        {
            if (_wcsicmp(e.c_str(), norm.c_str()) == 0)
                return;
        }
        g_plugin_dir_storage.push_back(std::move(norm));
    };
    append_dir(g_streamline_dir, false);
    {
        std::vector<std::wstring> extra;
        {
            std::lock_guard<std::mutex> lock(g_control_mutex);
            extra = g_extra_plugin_dirs;
        }
        for (const std::wstring &d : extra)
            append_dir(d, true);
    }
    append_dir(g_streamline_dir + L"\\..", true);
    {
        std::wstring optiscaler_dir;
        if (get_loaded_optiscaler_dir(optiscaler_dir))
            append_dir(optiscaler_dir, true);
    }
    append_dir(g_streamline_dir + L"\\..\\DLSS", true);
    append_dir(g_streamline_dir + L"\\..\\..\\OptiScaler\\Optiscaler", true);
    g_plugin_dir_ptrs.reserve(g_plugin_dir_storage.size());
    for (const std::wstring &d : g_plugin_dir_storage)
        g_plugin_dir_ptrs.push_back(d.c_str());

    // 2026-12-20（Stage B）：featuresToLoad 是 sl::Feature 数组指针 + numFeaturesToLoad，
    // 不是按位 OR 掩码。
    static constexpr sl::Feature kFeats[3] = {
        sl::kFeatureDLSS_G,
        sl::kFeatureReflex,
        sl::kFeaturePCL,
    };

    sl::Preferences prefs {};
    prefs.showConsole = false;
    prefs.logLevel = sl::LogLevel::eDefault;
    prefs.pathsToPlugins = g_plugin_dir_ptrs.empty() ? nullptr : g_plugin_dir_ptrs.data();
    prefs.numPathsToPlugins = static_cast<std::uint32_t>(g_plugin_dir_ptrs.size());
    prefs.pathToLogsAndData = nullptr; // 不写游戏 cwd / 不落盘
    prefs.logMessageCallback = &sl_log_message_callback;
    // 不设 eAllowOTA / eLoadDownloadedPlugins：只加载随包内置的 v2.14.16 运行时。
    prefs.flags = sl::PreferenceFlags::eUseManualHooking |
                  sl::PreferenceFlags::eDisableCLStateTracking |
                  sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    prefs.featuresToLoad = kFeats;
    prefs.numFeaturesToLoad = 3;
    prefs.applicationId = kDefaultNgxAppId;
    prefs.renderAPI = sl::RenderAPI::eD3D12;

    // 2026-12-27（DLSS-G 帧生成渲染预设）：若用户显式选择 A/B/C，必须在 slInit 加载 nvngx_dlssg.dll 前
    // 挂好 NVAPI DRS 钩子（nvngx_dlssg.dll 仅在加载后首次读 DRS 键 0x10E41DF1）。
    install_nvapi_drs_preset_hook();

    const sl::Result res = se_sl_init(g_core.init, &prefs, sl::kSDKVersion);
    if (res != sl::Result::eOk)
    {
        uninstall_nvapi_drs_preset_hook(false);
        log_msg(1, "ngx_dlssg init_failed step=slInit res=" +
                       std::to_string(static_cast<int>(res)));
        FreeLibrary(mod);
        g_core = SlCoreFns {};
        g_streamline_dir.clear();
        g_plugin_dir_storage.clear();
        g_plugin_dir_ptrs.clear();
        return;
    }

    g_sl_loaded.store(true, std::memory_order_release);
    log_msg(2, "ngx_dlssg sl_init ok app_id=" + std::to_string(kDefaultNgxAppId) +
                 " plugin_dirs=" + std::to_string(g_plugin_dir_ptrs.size()));
}

bool ensure_streamline_loaded()
{
    std::call_once(g_sl_init_once, []() { init_streamline_once(); });
    return g_sl_loaded.load(std::memory_order_acquire);
}

// 必须在 slSetD3DDevice 之后调用（slGetFeatureFunction 的接口契约，sl_core_api.h:300）。
bool resolve_feature_functions()
{
    if (g_core.get_feature_function == nullptr)
        return false;
    auto lookup = [](sl::Feature feature, const char *name, void **out) -> bool
    {
        const sl::Result r =
            se_sl_get_feature_function(g_core.get_feature_function, feature, name, out);
        if (r != sl::Result::eOk || *out == nullptr)
        {
            log_msg(1, std::string("ngx_dlssg feature_fn_missing name=") + name +
                           " res=" + std::to_string(static_cast<int>(r)));
            return false;
        }
        return true;
    };

    void *fn = nullptr;
    if (!lookup(sl::kFeatureDLSS_G, "slDLSSGSetOptions", &fn))
        return false;
    g_feature_fns.dlssg_set_options = reinterpret_cast<SlFeatureFns::PfnDLSSGSetOptions>(fn);
    fn = nullptr;
    if (!lookup(sl::kFeatureDLSS_G, "slDLSSGGetState", &fn))
        return false;
    g_feature_fns.dlssg_get_state = reinterpret_cast<SlFeatureFns::PfnDLSSGGetState>(fn);
    fn = nullptr;
    if (!lookup(sl::kFeatureReflex, "slReflexSetOptions", &fn))
        return false;
    g_feature_fns.reflex_set_options =
        reinterpret_cast<SlFeatureFns::PfnReflexSetOptions>(fn);
    fn = nullptr;
    if (!lookup(sl::kFeatureReflex, "slReflexSleep", &fn))
        return false;
    g_feature_fns.reflex_sleep = reinterpret_cast<SlFeatureFns::PfnReflexSleep>(fn);
    fn = nullptr;
    if (!lookup(sl::kFeaturePCL, "slPCLSetMarker", &fn))
        return false;
    g_feature_fns.pcl_set_marker = reinterpret_cast<SlFeatureFns::PfnPCLSetMarker>(fn);
    // 2026-12-27（DLSS-G PCL Ping 握手）：可选查找 slPCLGetState / slPCLSetOptions；
    // 缺失时不导致 resolve_feature_functions() 失败，避免旧版 sl.pcl.dll 退化。
    g_feature_fns.pcl_get_state = nullptr;
    g_feature_fns.pcl_set_options = nullptr;
    fn = nullptr;
    if (se_sl_get_feature_function(g_core.get_feature_function, sl::kFeaturePCL,
                                   "slPCLGetState", &fn) == sl::Result::eOk &&
        fn != nullptr)
    {
        g_feature_fns.pcl_get_state = reinterpret_cast<SlFeatureFns::PfnPCLGetState>(fn);
    }
    fn = nullptr;
    if (se_sl_get_feature_function(g_core.get_feature_function, sl::kFeaturePCL,
                                   "slPCLSetOptions", &fn) == sl::Result::eOk &&
        fn != nullptr)
    {
        g_feature_fns.pcl_set_options = reinterpret_cast<SlFeatureFns::PfnPCLSetOptions>(fn);
    }
    return true;
}

// ============================================================================
// DLSS-G 输入 Y 轴翻转（2026-12-20）
// 实机 DLSS-G Visualizer 证实：原神离屏 RT（output_target / depth / motion）
// 相对正立的 SwapChain BackBuffer 均为纯垂直翻转（X 轴未镜像）。
// 喂给 Streamline 前在 D3D11 上做 GPU 垂直翻转，并对 mv.y 与 jitter_y 同步取反。
// ============================================================================

constexpr char kFlipDepthMvHlsl[] = R"(
Texture2D<float> in_depth : register(t0);
Texture2D<float2> in_mv : register(t1);
RWTexture2D<float> out_depth : register(u0);
RWTexture2D<float2> out_mv : register(u1);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint w = 0;
    uint h = 0;
    out_depth.GetDimensions(w, h);
    if (id.x >= w || id.y >= h)
        return;
    int3 src = int3(id.x, h - 1u - id.y, 0);
    out_depth[id.xy] = in_depth.Load(src);
    float2 mv = in_mv.Load(src);
    out_mv[id.xy] = float2(mv.x, -mv.y);
}
)";

// 2026-12-22（DLSS-G 静态世界 FP32 运动矢量去量化）：
// 原神运动矢量为 R10G10B10A2 平方编码（10-bit/通道），4K 转动镜头时静态世界会出现等距量化阶梯断层。
// 本 CS 对已翻转的 R16G16_FLOAT 运动矢量原地重算：用无量化 R32_FLOAT 深度经 clip_to_prev_clip
// 得到解析相机运动矢量 cam_mv，仅在 game_mv 与 cam_mv 的差值落在 10-bit 量化误差带内才替换。
// 逐项与 NgxDlssG.h 的 dequantize_static_mv_pixel 同式（系数 / 顺序 / 逐分量运算一致）。
constexpr char kDequantMvHlsl[] = R"(
cbuffer DequantMvParams : register(b0)
{
    float4 clip_to_prev_clip[4];
};

Texture2D<float> in_depth : register(t0);
RWTexture2D<float2> io_mv : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint w = 0;
    uint h = 0;
    io_mv.GetDimensions(w, h);
    if (w == 0u || h == 0u)
        return;
    if (id.x >= w || id.y >= h)
        return;

    float2 game_mv = io_mv[id.xy];
    float z_ndc = in_depth.Load(int3(id.xy, 0));
    // cs_5_0 无 isfinite：标量逐个用 isnan / isinf，float2 用 any(isnan(v)) || any(isinf(v))。
    if (isnan(z_ndc) || isinf(z_ndc) ||
        isnan(game_mv.x) || isinf(game_mv.x) ||
        isnan(game_mv.y) || isinf(game_mv.y))
        return;

    float wf = float(w);
    float hf = float(h);
    float2 pixel = float2(id.xy);
    float2 uv = (pixel + float2(0.5, 0.5)) / float2(wf, hf);
    // 顶左原点像素坐标 → NDC（y 向上）。
    float2 cur_ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);

    // clip_to_prev_clip 为 4 个 float4 行向量：prev_clip = cur_ndc.x*r0 + cur_ndc.y*r1 + z*r2 + r3。
    float4 prev_clip = cur_ndc.x * clip_to_prev_clip[0] +
                       cur_ndc.y * clip_to_prev_clip[1] +
                       z_ndc * clip_to_prev_clip[2] +
                       clip_to_prev_clip[3];
    // prev_clip.w 必须严格大于 1e-5 且有限：+Inf 也满足 > 1e-5，必须显式排除。
    if (!(prev_clip.w > 1e-5f) || isnan(prev_clip.w) || isinf(prev_clip.w))
        return;
    if (any(isnan(prev_clip.xy)) || any(isinf(prev_clip.xy)))
        return;

    float2 prev_ndc = prev_clip.xy / prev_clip.w;
    float2 prev_uv = float2(prev_ndc.x * 0.5 + 0.5, 0.5 - prev_ndc.y * 0.5);
    float2 cam_mv = prev_uv - uv;
    if (any(isnan(cam_mv)) || any(isinf(cam_mv)))
        return;

    // d_est = 0.5 * sqrt(max(|cam_mv|, |game_mv|))，q1 为一个 10-bit LSB 对应的 |mv| 跳变。
    float2 d_est = 0.5 * sqrt(max(abs(cam_mv), abs(game_mv)));
    float2 q1 = 8.0 * max(d_est, float2(1.0 / 1023.0, 1.0 / 1023.0)) / 1023.0;
    float2 err = abs(game_mv - cam_mv);
    // 2026-12-24（收紧静态世界去量化钳位带）：对齐上游 FfxBackend.cpp:671-675 同源注释实测，
    // 11.51°/0.61° 镜头扫视下 100.00%/99.99% 静态像素落于 1.0*q1+0.25/wf 内（实现取 0.35/wf 留余量）；
    // 旧 3.0*q1..5.0*q1 在 4K 下宽达 9~27 px，误将 35.4%（3321/9373）动态伴随物体像素钳死到 cam_mv
    // （warp SAD 6.920 -> 12.836），导致行走/待机角色与动态物体局部撕裂；收紧后可保留动态 MV 同时稳定静态世界。
    float2 lo = 1.0 * q1 + float2(0.35 / wf, 0.35 / hf);
    float2 hi = 1.75 * q1 + float2(0.75 / wf, 0.75 / hf);
    float2 t = saturate((err - lo) / max(hi - lo, float2(1e-7, 1e-7)));
    float tb = max(t.x, t.y);
    float blend = tb * tb * (3.0 - 2.0 * tb);
    if (blend < 1.0f)
        io_mv[id.xy] = lerp(cam_mv, game_mv, blend);
}
)";

// 2026-12-26（DLSS-G 专属深度+运动矢量同步膨胀，可分离 H+V 两遍）：
// 数学等价于 (2r+1)x(2r+1) 最大 reverse-Z 深度对应 MV 膨胀，复杂度由 O(r^2) 降至 O(r)，
// 支持 r=1..16 px；Pass 2 直接同步写回 flipped_motion_uav 与 flipped_depth_uav，
// 使外环 Depth/MV/clipToPrevClip 保持自洽并消除 CopyResource 回拷。
constexpr char kDilateMvHorizHlsl[] = R"(
cbuffer DilateMvParams : register(b0)
{
    int radius;
    int pad0;
    int pad1;
    int pad2;
};

Texture2D<float> in_depth : register(t0);
Texture2D<float2> in_mv : register(t1);
RWTexture2D<float2> out_mv : register(u0);
RWTexture2D<float> out_depth : register(u1);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint w = 0;
    uint h = 0;
    out_mv.GetDimensions(w, h);
    if (id.x >= w || id.y >= h)
        return;

    int r = clamp(radius, 1, 16);
    int2 p = int2(id.xy);
    int max_x = int(w) - 1;
    float c = in_depth.Load(int3(p, 0));
    bool has_valid = !(isnan(c) || isinf(c));
    float best_d = c;
    int best_x = p.x;

    for (int dx = -r; dx <= r; ++dx)
    {
        if (dx == 0)
            continue;
        int qx = clamp(p.x + dx, 0, max_x);
        float d = in_depth.Load(int3(qx, p.y, 0));
        if (isnan(d) || isinf(d))
            continue;
        if (!has_valid || d > best_d)
        {
            has_valid = true;
            best_d = d;
            best_x = qx;
        }
    }
    out_mv[id.xy] = in_mv.Load(int3(best_x, p.y, 0));
    out_depth[id.xy] = has_valid ? best_d : c;
}
)";

constexpr char kDilateMvVertHlsl[] = R"(
cbuffer DilateMvParams : register(b0)
{
    int radius;
    int pad0;
    int pad1;
    int pad2;
};

Texture2D<float> in_depth : register(t0);
Texture2D<float2> in_mv : register(t1);
RWTexture2D<float2> out_mv : register(u0);
RWTexture2D<float> out_depth : register(u1);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint w = 0;
    uint h = 0;
    out_mv.GetDimensions(w, h);
    if (id.x >= w || id.y >= h)
        return;

    int r = clamp(radius, 1, 16);
    int2 p = int2(id.xy);
    int max_y = int(h) - 1;
    float c = in_depth.Load(int3(p, 0));
    bool has_valid = !(isnan(c) || isinf(c));
    float best_d = c;
    int best_y = p.y;

    for (int dy = -r; dy <= r; ++dy)
    {
        if (dy == 0)
            continue;
        int qy = clamp(p.y + dy, 0, max_y);
        float d = in_depth.Load(int3(p.x, qy, 0));
        if (isnan(d) || isinf(d))
            continue;
        if (!has_valid || d > best_d)
        {
            has_valid = true;
            best_d = d;
            best_y = qy;
        }
    }
    out_mv[id.xy] = in_mv.Load(int3(p.x, best_y, 0));
    out_depth[id.xy] = has_valid ? best_d : c;
}
)";

// 2026-12-23（DLSS-G 无深度半透明布料/丝带前景深度补全，方向 A）：
// 原神半透明丝带/内层裙摆满足 reactiveB>0.5 且 (stencil & 4)==0（无深度写入），
// 深度缓冲残留远景背景，与前景运动矢量冲突导致 DLSS-G 解遮挡黑灰糊块与双影。
// Pass 0（1/4 分辨率）：4×4 块内取不透明角色锚点（reactiveB>0.5 且 (stencil&4)!=0）
//   的最大 reverse-Z 前景深度，拆分写入 R32_UINT 坐标 (u0) 与 R32_FLOAT 深度 (u1)；
//   无锚点写 (0xFFFFFFFF, 0.0f)。
// 2026-12-25（合并访存与 NaN 防护）：改为 [numthreads(32, 4, 1)] 每 4 线程协作一个 4×4 块，
//   四线程连续读 px（循环 dy=0..3）实现合并访存，经 512 B LDS 无分歧屏障归约。
//   必须保留显式 isnan/isinf/!(d > 0.0f) 过滤并配合 best_d = 0.0f; if (d > best_d) 比较，
//   避免 D3DCOMPILE_OPTIMIZATION_LEVEL3 下 !found || d > best_d 漏入 quiet-NaN。
constexpr char kClothDepthSeedHlsl[] = R"(
Texture2D<float> in_flipped_depth : register(t0);
Texture2D<uint2> in_stencil : register(t1);
Texture2D<float4> in_motion_raw : register(t2);
RWTexture2D<uint> out_seed_coord : register(u0);
RWTexture2D<float> out_seed_depth : register(u1);
groupshared float s_best[4][32];
[numthreads(32, 4, 1)]
void main(uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    uint fw = 0;
    uint fh = 0;
    in_flipped_depth.GetDimensions(fw, fh);
    uint qw = 0;
    uint qh = 0;
    out_seed_coord.GetDimensions(qw, qh);
    uint lane = gtid.x & 3u;
    uint cx = gid.x * 8u + (gtid.x >> 2u);
    uint cy = gid.y * 4u + gtid.y;
    uint px = cx * 4u + lane;
    float best_d = 0.0f;
    if (px < fw && cy < qh)
    {
        for (uint dy = 0; dy < 4u; ++dy)
        {
            uint py = cy * 4u + dy;
            if (py >= fh)
                break;
            float4 mv = in_motion_raw.Load(int3(px, py, 0));
            if (!(mv.b > 0.5f))
                continue;
            uint st = in_stencil.Load(int3(px, py, 0)).g;
            if ((st & 4u) == 0u)
                continue;
            float d = in_flipped_depth.Load(int3(px, fh - 1u - py, 0));
            if (isnan(d) || isinf(d) || !(d > 0.0f))
                continue;
            if (d > best_d)
                best_d = d;
        }
    }
    s_best[gtid.y][gtid.x] = best_d;
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0u && cx < qw && cy < qh)
    {
        uint base = gtid.x;
        float m = max(max(s_best[gtid.y][base + 0u], s_best[gtid.y][base + 1u]),
                      max(s_best[gtid.y][base + 2u], s_best[gtid.y][base + 3u]));
        if (m > 0.0f)
        {
            out_seed_coord[uint2(cx, cy)] = (cx & 0xFFFFu) | ((cy & 0xFFFFu) << 16u);
            out_seed_depth[uint2(cx, cy)] = m;
        }
        else
        {
            out_seed_coord[uint2(cx, cy)] = 0xFFFFFFFFu;
            out_seed_depth[uint2(cx, cy)] = 0.0f;
        }
    }
}
)";

// Pass 1..K 与末尾 4 步 LDS 融合着色器（kClothDepthJfaHlsl / kClothDepthJfa8421Hlsl）
// 定义于共享头 NgxDlssGClothJfaHlsl.h，供运行期与离线 GPU 逐比特等价性单测共用。

// Final Pass（全分辨率）：仅 reactiveB>0.5 且 (stencil&4)==0 的无深度像素查 JFA，
// 若种子有效、在最大半径内且前景深度更近（reverse-Z 更大），原地写回已翻转深度。
// 2026-12-25（合并访存优化）：改为 [numthreads(32, 8, 1)] 每线程沿 x 隔 32 列处理 4 像素
// （组宽 128 列，Dispatch 组数由 compute_cloth_apply_dispatch_groups 计算）；
// t2 读取 R32_UINT 坐标、命中有效且在半径内后才按 (sx, sy) 读取 t3 R32_FLOAT 种子深度。
// 保持 !(mv.b > 0.5f) 早跳过不白读深度；单像素跳过用 continue（禁止 return）。
constexpr char kClothDepthApplyHlsl[] = R"(
cbuffer ClothDepthParams : register(b0)
{
    uint jfa_step;
    uint max_radius_sq;
    uint pad0;
    uint pad1;
    uint pad2;
    uint pad3;
    uint pad4;
    uint pad5;
};
Texture2D<uint2> in_stencil : register(t0);
Texture2D<float4> in_motion_raw : register(t1);
Texture2D<uint> in_jfa_coord : register(t2);
Texture2D<float> in_seed_depth : register(t3);
RWTexture2D<float> io_flipped_depth : register(u0);
[numthreads(32, 8, 1)]
void main(uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    uint w = 0;
    uint h = 0;
    io_flipped_depth.GetDimensions(w, h);
    uint y = gid.y * 8u + gtid.y;
    if (y >= h)
        return;
    uint raw_y = h - 1u - y;
    uint x = gid.x * 128u + gtid.x;
    for (uint k = 0; k < 4u; ++k)
    {
        uint px = x + k * 32u;
        if (px >= w)
            break;
        float4 mv = in_motion_raw.Load(int3(px, raw_y, 0));
        if (!(mv.b > 0.5f))
            continue;
        uint st = in_stencil.Load(int3(px, raw_y, 0)).g;
        if ((st & 4u) != 0u)
            continue;
        uint s = in_jfa_coord.Load(int3(px >> 2u, raw_y >> 2u, 0));
        if (s == 0xFFFFFFFFu)
            continue;
        int qx = int(px >> 2u);
        int qy = int(raw_y >> 2u);
        int sx = int(s & 0xFFFFu);
        int sy = int(s >> 16u);
        int ddx = qx - sx;
        int ddy = qy - sy;
        if (ddx > 63 || ddx < -63 || ddy > 63 || ddy < -63)
            continue;
        uint d2 = uint(ddx * ddx + ddy * ddy);
        if (d2 > max_radius_sq)
            continue;
        float seed_d = in_seed_depth.Load(int3(sx, sy, 0));
        if (isnan(seed_d) || isinf(seed_d) || !(seed_d > 0.0f))
            continue;
        uint2 dst = uint2(px, y);
        float cur = io_flipped_depth[dst];
        if (isnan(cur) || isinf(cur) || seed_d > cur)
            io_flipped_depth[dst] = seed_d;
    }
}
)";

// 2026-12-25（DLSS-G 融合 cloth_apply + dequant_mv，零 LDS / 零 halo）：
// 将独立 kClothDepthApplyHlsl 与 kDequantMvHlsl 合并为单次 [numthreads(32, 8, 1)] 4px/thread
// Dispatch，写回前景深度后直接复用寄存器 z_ndc 去量化，消除 FP32 深度写后全屏读回。
// t2 读取 R32_UINT 坐标、命中有效且在半径内后才按 (sx, sy) 读取 t3 R32_FLOAT 种子深度。
// 控制流约束：布料深度修复判据仅用嵌套 if，严禁 continue/return 误跳过去量化；
// 所有常量、公式顺序与系数均与原 kClothDepthApplyHlsl / kDequantMvHlsl 逐项一致。
constexpr char kClothApplyDequantMvHlsl[] = R"(
cbuffer ClothApplyDequantParams : register(b0)
{
    float4 clip_to_prev_clip[4];
    uint max_radius_sq;
    uint pad0;
    uint pad1;
    uint pad2;
};
Texture2D<uint2> in_stencil : register(t0);
Texture2D<float4> in_motion_raw : register(t1);
Texture2D<uint> in_jfa_coord : register(t2);
Texture2D<float> in_seed_depth : register(t3);
RWTexture2D<float> io_flipped_depth : register(u0);
RWTexture2D<float2> io_mv : register(u1);
[numthreads(32, 8, 1)]
void main(uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    uint w = 0;
    uint h = 0;
    io_flipped_depth.GetDimensions(w, h);
    if (w == 0u || h == 0u)
        return;
    uint mw = 0;
    uint mh = 0;
    io_mv.GetDimensions(mw, mh);
    if (mw != w || mh != h)
        return;
    uint y = gid.y * 8u + gtid.y;
    if (y >= h)
        return;
    uint raw_y = h - 1u - y;
    float wf = float(w);
    float hf = float(h);
    uint x = gid.x * 128u + gtid.x;
    for (uint k = 0; k < 4u; ++k)
    {
        uint px = x + k * 32u;
        if (px >= w)
            break;
        uint2 dst = uint2(px, y);
        float z_ndc = io_flipped_depth[dst];

        float4 mv_raw = in_motion_raw.Load(int3(px, raw_y, 0));
        if (mv_raw.b > 0.5f)
        {
            uint st = in_stencil.Load(int3(px, raw_y, 0)).g;
            if ((st & 4u) == 0u)
            {
                uint s = in_jfa_coord.Load(int3(px >> 2u, raw_y >> 2u, 0));
                if (s != 0xFFFFFFFFu)
                {
                    int qx = int(px >> 2u);
                    int qy = int(raw_y >> 2u);
                    int sx = int(s & 0xFFFFu);
                    int sy = int(s >> 16u);
                    int ddx = qx - sx;
                    int ddy = qy - sy;
                    if (ddx <= 63 && ddx >= -63 && ddy <= 63 && ddy >= -63)
                    {
                        uint d2 = uint(ddx * ddx + ddy * ddy);
                        if (d2 <= max_radius_sq)
                        {
                            float seed_d = in_seed_depth.Load(int3(sx, sy, 0));
                            if (!isnan(seed_d) && !isinf(seed_d) && seed_d > 0.0f)
                            {
                                if (isnan(z_ndc) || isinf(z_ndc) || seed_d > z_ndc)
                                {
                                    io_flipped_depth[dst] = seed_d;
                                    z_ndc = seed_d;
                                }
                            }
                        }
                    }
                }
            }
        }

        float2 game_mv = io_mv[dst];
        if (isnan(z_ndc) || isinf(z_ndc) ||
            isnan(game_mv.x) || isinf(game_mv.x) ||
            isnan(game_mv.y) || isinf(game_mv.y))
            continue;

        float2 pixel = float2(dst);
        float2 uv = (pixel + float2(0.5, 0.5)) / float2(wf, hf);
        // 顶左原点像素坐标 → NDC（y 向上）。
        float2 cur_ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);

        // clip_to_prev_clip 为 4 个 float4 行向量：prev_clip = cur_ndc.x*r0 + cur_ndc.y*r1 + z*r2 + r3。
        float4 prev_clip = cur_ndc.x * clip_to_prev_clip[0] +
                           cur_ndc.y * clip_to_prev_clip[1] +
                           z_ndc * clip_to_prev_clip[2] +
                           clip_to_prev_clip[3];
        // prev_clip.w 必须严格大于 1e-5 且有限：+Inf 也满足 > 1e-5，必须显式排除。
        if (!(prev_clip.w > 1e-5f) || isnan(prev_clip.w) || isinf(prev_clip.w))
            continue;
        if (any(isnan(prev_clip.xy)) || any(isinf(prev_clip.xy)))
            continue;

        float2 prev_ndc = prev_clip.xy / prev_clip.w;
        float2 prev_uv = float2(prev_ndc.x * 0.5 + 0.5, 0.5 - prev_ndc.y * 0.5);
        float2 cam_mv = prev_uv - uv;
        if (any(isnan(cam_mv)) || any(isinf(cam_mv)))
            continue;

        // d_est = 0.5 * sqrt(max(|cam_mv|, |game_mv|))，q1 为一个 10-bit LSB 对应的 |mv| 跳变。
        float2 d_est = 0.5 * sqrt(max(abs(cam_mv), abs(game_mv)));
        float2 q1 = 8.0 * max(d_est, float2(1.0 / 1023.0, 1.0 / 1023.0)) / 1023.0;
        float2 err = abs(game_mv - cam_mv);
        float2 lo = 1.0 * q1 + float2(0.35 / wf, 0.35 / hf);
        float2 hi = 1.75 * q1 + float2(0.75 / wf, 0.75 / hf);
        float2 t = saturate((err - lo) / max(hi - lo, float2(1e-7, 1e-7)));
        float tb = max(t.x, t.y);
        float blend = tb * tb * (3.0 - 2.0 * tb);
        if (blend < 1.0f)
            io_mv[dst] = lerp(cam_mv, game_mv, blend);
    }
}
)";

constexpr char kFlipHudlessHlsl[] = R"(
Texture2D<float4> in_color : register(t0);
RWTexture2D<float4> out_color : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint w = 0;
    uint h = 0;
    out_color.GetDimensions(w, h);
    if (id.x >= w || id.y >= h)
        return;
    int3 src = int3(id.x, h - 1u - id.y, 0);
    out_color[id.xy] = in_color.Load(src);
}
)";

// 2026-12-20（DLSS-G Preset B UIAlpha）：
// 实测原神 2D UI 离屏 RT 的 alpha 通道采用 SrcAlpha=ZERO / DestAlpha=INV_SRC_ALPHA 混合，
// 存储的是透射率（transmittance = 1 - UI_alpha），且 RT 与 BackBuffer 垂直翻转。
// 本 CS 翻转 Y 轴并取 alpha = saturate(1.0 - a) 写入 R8_UNORM 共享纹理供 DLSS-G UIR 使用。
// 2026-12-21（UIAlpha 线程组/合并访存降本）：4K 诊断构建 GPU timestamp 对照的
// 探索性数据：8×8 68.4 µs → 32×8 每线程 4 个隔 32 列像素 26.95 µs。
// 32×8 线程组每线程沿 x 隔 32 列处理 4 个像素，故 x 方向每组覆盖
// 128 = 32×4 列，Dispatch 组数相应按 ceil(w/128) 计。
// 最终数字以合入前重测为准。
constexpr char kFlipUiAlphaHlsl[] = R"(
Texture2D<float4> in_ui : register(t0);
RWTexture2D<unorm float> out_alpha : register(u0);
[numthreads(32, 8, 1)]
void main(uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    uint w = 0;
    uint h = 0;
    out_alpha.GetDimensions(w, h);
    uint y = gid.y * 8u + gtid.y;
    if (y >= h)
        return;
    uint x = gid.x * 128u + gtid.x;
    for (uint k = 0; k < 4; ++k)
    {
        uint px = x + k * 32u;
        if (px >= w)
            break;
        out_alpha[uint2(px, y)] = saturate(1.0f - in_ui.Load(int3(px, h - 1u - y, 0)).a);
    }
}
)";

// 2026-12-21（SDR 方法 A UIAlpha 提取）：
// 后缓冲在最终 blit 后已由清 Alpha Pass 置 0，并由影子 BlendState 按 1-Π(1-α_i) 累加 UI 覆盖率。
// 与 HDR10 离屏 UI RT（kFlipUiAlphaHlsl）不同，后缓冲已是正向坐标且为标准覆盖率 Alpha，
// 故不做 Y 翻转、不做 1-a 取反；保持 32x8 线程组每线程沿 x 隔 32 列处理 4 像素。
constexpr char kCopySdrUiAlphaHlsl[] = R"(
Texture2D<float4> in_bb : register(t0);
RWTexture2D<unorm float> out_alpha : register(u0);
[numthreads(32, 8, 1)]
void main(uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    uint w = 0;
    uint h = 0;
    out_alpha.GetDimensions(w, h);
    uint y = gid.y * 8u + gtid.y;
    if (y >= h)
        return;
    uint x = gid.x * 128u + gtid.x;
    for (uint k = 0; k < 4; ++k)
    {
        uint px = x + k * 32u;
        if (px >= w)
            break;
        out_alpha[uint2(px, y)] = saturate(in_bb.Load(int3(px, y, 0)).a);
    }
}
)";

// 仅写 Alpha 通道的全屏三角形清零着色器（配合 RenderTargetWriteMask=0x8 使用，零 RGB 写入）。
constexpr char kSdrClearAlphaVsHlsl[] = R"(
float4 main(uint vid : SV_VertexID) : SV_Position
{
    float2 pos = float2((vid == 2u) ? 3.0f : -1.0f, (vid == 1u) ? -3.0f : 1.0f);
    return float4(pos, 0.0f, 1.0f);
}
)";

constexpr char kSdrClearAlphaPsHlsl[] = R"(
float4 main() : SV_Target0
{
    return float4(0.0f, 0.0f, 0.0f, 0.0f);
}
)";

enum class CsCompileResult
{
    Ok,
    CompileFailed,
    CreateFailed,
};

CsCompileResult compile_cs_hlsl(ID3D11Device *dev, const char *hlsl, std::size_t hlsl_len,
                                const char *source_name, ComPtr<ID3D11ComputeShader> &out,
                                const D3D_SHADER_MACRO *defines = nullptr)
{
    out.Reset();
    if (dev == nullptr || hlsl == nullptr || hlsl_len == 0)
        return CsCompileResult::CompileFailed;
    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> err;
    const HRESULT hr = D3DCompile(hlsl, hlsl_len, source_name, defines, nullptr,
                                  "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                                  code.ReleaseAndGetAddressOf(),
                                  err.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !code)
        return CsCompileResult::CompileFailed;
    const HRESULT hr2 = dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(),
                                                 nullptr, out.ReleaseAndGetAddressOf());
    if (FAILED(hr2) || !out)
    {
        out.Reset();
        return CsCompileResult::CreateFailed;
    }
    return CsCompileResult::Ok;
}

// 2026-12-20（DLSS-G Y 轴翻转）：派发 CS 前临时解绑 OM，避免 output_target 同绑 RTV/SRV 导致 D3D11 静默读黑。
// 2026-12-21（SDR 方法 A）：改走注入的 g_orig_om_set_render_targets_fn（零重入），
// 并使用 ComPtr + 退出期 Detach() 保护。
class OmBindGuard
{
public:
    OmBindGuard() = default;
    OmBindGuard(const OmBindGuard &) = delete;
    OmBindGuard &operator=(const OmBindGuard &) = delete;
    ~OmBindGuard() noexcept
    {
        restore();
    }

    bool save_and_unbind(ID3D11DeviceContext *ctx) noexcept
    {
        if (ctx == nullptr || ctx_ != nullptr)
            return false;
        OrigOmSetRenderTargetsFn orig_rt =
            g_orig_om_set_render_targets_fn.load(std::memory_order_acquire);
        if (orig_rt == nullptr)
            return false;
        ID3D11RenderTargetView *raw_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] {};
        ID3D11DepthStencilView *raw_dsv = nullptr;
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, raw_rtvs, &raw_dsv);
        for (std::size_t i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
            rtvs_[i].Attach(raw_rtvs[i]);
        dsv_.Attach(raw_dsv);
        ctx_ = ctx;
        orig_rt_ = orig_rt;
        orig_rt_(ctx_, 0, nullptr, nullptr);
        return true;
    }

    void restore() noexcept
    {
        if (ctx_ == nullptr)
            return;
        if (g_exiting.load(std::memory_order_acquire))
        {
            for (auto &rtv : rtvs_)
                (void)rtv.Detach();
            (void)dsv_.Detach();
            ctx_ = nullptr;
            orig_rt_ = nullptr;
            return;
        }
        ID3D11RenderTargetView *raw_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] {};
        for (std::size_t i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
            raw_rtvs[i] = rtvs_[i].Get();
        if (orig_rt_ != nullptr)
            orig_rt_(ctx_, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, raw_rtvs, dsv_.Get());
        for (auto &rtv : rtvs_)
            rtv.Reset();
        dsv_.Reset();
        ctx_ = nullptr;
        orig_rt_ = nullptr;
    }

private:
    ID3D11DeviceContext *ctx_ = nullptr;
    OrigOmSetRenderTargetsFn orig_rt_ = nullptr;
    ComPtr<ID3D11RenderTargetView> rtvs_[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
    ComPtr<ID3D11DepthStencilView> dsv_;
};

// 2026-12-21（SDR 方法 A 清 Alpha Pass 守卫与状态 RAII 保护）：
// 状态保存/恢复约定（避免污染游戏渲染管线）：
//   1) MRT 守卫：仅当 RTV[0] 底层资源 == backbuffer_tex 且 RTV[1..7] 全空时才放行；
//   2) SO 守卫：D3D11 的 SOGetTargets 无 offsets 出参，任一 SO 槽非空则 fail-open 跳过清零；
//   3) 保存/恢复 VS/PS/GS（含 ClassInstances，容量 253）、IA InputLayout/Topology、
//      BlendState+Factor+Mask（仅经 g_orig_om_set_blend_state_fn 设置与恢复，零重入）、
//      DepthStencilState+StencilRef、RS State、Viewports（容量 16）、Predication。
class SdrClearStateGuard
{
public:
    SdrClearStateGuard() = default;
    SdrClearStateGuard(const SdrClearStateGuard &) = delete;
    SdrClearStateGuard &operator=(const SdrClearStateGuard &) = delete;
    ~SdrClearStateGuard() noexcept
    {
        restore();
    }

    bool prepare_and_save(ID3D11DeviceContext *ctx, void *backbuffer_tex,
                          OrigOmSetBlendStateFn orig_om_bs) noexcept
    {
        if (ctx == nullptr || backbuffer_tex == nullptr || orig_om_bs == nullptr || ctx_ != nullptr)
            return false;

        // 1) MRT 守卫：校验 RTV[0] == backbuffer_tex 且 RTV[1..7] 全为空。
        ID3D11RenderTargetView *raw_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] {};
        ID3D11DepthStencilView *raw_dsv = nullptr;
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, raw_rtvs, &raw_dsv);
        ComPtr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
        for (std::size_t i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
            rtvs[i].Attach(raw_rtvs[i]);
        ComPtr<ID3D11DepthStencilView> dsv;
        dsv.Attach(raw_dsv);

        bool rtv_ok = false;
        if (rtvs[0])
        {
            ComPtr<ID3D11Resource> rt0_res;
            rtvs[0]->GetResource(rt0_res.GetAddressOf());
            if (rt0_res && rt0_res.Get() == backbuffer_tex)
            {
                rtv_ok = true;
                for (std::size_t i = 1; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
                {
                    if (rtvs[i])
                    {
                        rtv_ok = false;
                        break;
                    }
                }
            }
        }
        if (g_exiting.load(std::memory_order_acquire))
        {
            for (auto &r : rtvs)
                (void)r.Detach();
            (void)dsv.Detach();
            return false;
        }
        if (!rtv_ok)
            return false;

        // 2) SO Targets 守卫：D3D11 无 offsets 出参，任一槽非空即 fail-open 跳过清零。
        ID3D11Buffer *raw_so[D3D11_SO_BUFFER_SLOT_COUNT] {};
        ctx->SOGetTargets(D3D11_SO_BUFFER_SLOT_COUNT, raw_so);
        ComPtr<ID3D11Buffer> so_bufs[D3D11_SO_BUFFER_SLOT_COUNT];
        bool so_empty = true;
        for (std::size_t i = 0; i < D3D11_SO_BUFFER_SLOT_COUNT; ++i)
        {
            so_bufs[i].Attach(raw_so[i]);
            if (so_bufs[i])
                so_empty = false;
        }
        if (g_exiting.load(std::memory_order_acquire))
        {
            for (auto &b : so_bufs)
                (void)b.Detach();
            return false;
        }
        if (!so_empty)
            return false;

        ctx_ = ctx;
        orig_om_bs_ = orig_om_bs;

        orig_vs_ci_count_ = D3D11_SHADER_MAX_INTERFACES;
        ctx_->VSGetShader(orig_vs_.GetAddressOf(), orig_vs_ci_, &orig_vs_ci_count_);
        orig_ps_ci_count_ = D3D11_SHADER_MAX_INTERFACES;
        ctx_->PSGetShader(orig_ps_.GetAddressOf(), orig_ps_ci_, &orig_ps_ci_count_);
        orig_gs_ci_count_ = D3D11_SHADER_MAX_INTERFACES;
        ctx_->GSGetShader(orig_gs_.GetAddressOf(), orig_gs_ci_, &orig_gs_ci_count_);

        ctx_->IAGetInputLayout(orig_il_.GetAddressOf());
        ctx_->IAGetPrimitiveTopology(&orig_topo_);

        ctx_->OMGetBlendState(orig_bs_.GetAddressOf(), orig_bf_, &orig_sample_mask_);
        ctx_->OMGetDepthStencilState(orig_dss_.GetAddressOf(), &orig_stencil_ref_);

        ctx_->RSGetState(orig_rs_.GetAddressOf());
        orig_vp_count_ = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        ctx_->RSGetViewports(&orig_vp_count_, orig_vps_);

        ctx_->GetPredication(orig_pred_.GetAddressOf(), &orig_pred_val_);
        return true;
    }

    void copy_orig_blend(ComPtr<ID3D11BlendState> &out_bs, float out_bf[4],
                         std::uint32_t &out_mask) const noexcept
    {
        out_bs = orig_bs_;
        out_bf[0] = orig_bf_[0];
        out_bf[1] = orig_bf_[1];
        out_bf[2] = orig_bf_[2];
        out_bf[3] = orig_bf_[3];
        out_mask = static_cast<std::uint32_t>(orig_sample_mask_);
    }

    void restore() noexcept
    {
        if (ctx_ == nullptr)
            return;
        if (g_exiting.load(std::memory_order_acquire))
        {
            (void)orig_vs_.Detach();
            (void)orig_ps_.Detach();
            (void)orig_gs_.Detach();
            (void)orig_il_.Detach();
            (void)orig_bs_.Detach();
            (void)orig_dss_.Detach();
            (void)orig_rs_.Detach();
            (void)orig_pred_.Detach();
            for (UINT i = 0; i < orig_vs_ci_count_ && i < D3D11_SHADER_MAX_INTERFACES; ++i)
                orig_vs_ci_[i] = nullptr;
            for (UINT i = 0; i < orig_ps_ci_count_ && i < D3D11_SHADER_MAX_INTERFACES; ++i)
                orig_ps_ci_[i] = nullptr;
            for (UINT i = 0; i < orig_gs_ci_count_ && i < D3D11_SHADER_MAX_INTERFACES; ++i)
                orig_gs_ci_[i] = nullptr;
            orig_vs_ci_count_ = 0;
            orig_ps_ci_count_ = 0;
            orig_gs_ci_count_ = 0;
            ctx_ = nullptr;
            orig_om_bs_ = nullptr;
            return;
        }
        ctx_->VSSetShader(orig_vs_.Get(), orig_vs_ci_, orig_vs_ci_count_);
        ctx_->PSSetShader(orig_ps_.Get(), orig_ps_ci_, orig_ps_ci_count_);
        ctx_->GSSetShader(orig_gs_.Get(), orig_gs_ci_, orig_gs_ci_count_);
        ctx_->IASetInputLayout(orig_il_.Get());
        ctx_->IASetPrimitiveTopology(orig_topo_);
        if (orig_om_bs_ != nullptr)
            orig_om_bs_(ctx_, orig_bs_.Get(), orig_bf_, orig_sample_mask_);
        ctx_->OMSetDepthStencilState(orig_dss_.Get(), orig_stencil_ref_);
        ctx_->RSSetState(orig_rs_.Get());
        ctx_->RSSetViewports(orig_vp_count_, orig_vp_count_ > 0 ? orig_vps_ : nullptr);
        ctx_->SetPredication(orig_pred_.Get(), orig_pred_val_);

        auto release_ci = [](ID3D11ClassInstance **arr, UINT &cnt) noexcept
        {
            for (UINT i = 0; i < cnt && i < D3D11_SHADER_MAX_INTERFACES; ++i)
            {
                if (arr[i] != nullptr)
                {
                    arr[i]->Release();
                    arr[i] = nullptr;
                }
            }
            cnt = 0;
        };
        release_ci(orig_vs_ci_, orig_vs_ci_count_);
        release_ci(orig_ps_ci_, orig_ps_ci_count_);
        release_ci(orig_gs_ci_, orig_gs_ci_count_);
        orig_vs_.Reset();
        orig_ps_.Reset();
        orig_gs_.Reset();
        orig_il_.Reset();
        orig_bs_.Reset();
        orig_dss_.Reset();
        orig_rs_.Reset();
        orig_pred_.Reset();
        ctx_ = nullptr;
        orig_om_bs_ = nullptr;
    }

private:
    ID3D11DeviceContext *ctx_ = nullptr;
    OrigOmSetBlendStateFn orig_om_bs_ = nullptr;
    ComPtr<ID3D11VertexShader> orig_vs_;
    ComPtr<ID3D11PixelShader> orig_ps_;
    ComPtr<ID3D11GeometryShader> orig_gs_;
    ID3D11ClassInstance *orig_vs_ci_[D3D11_SHADER_MAX_INTERFACES] {};
    ID3D11ClassInstance *orig_ps_ci_[D3D11_SHADER_MAX_INTERFACES] {};
    ID3D11ClassInstance *orig_gs_ci_[D3D11_SHADER_MAX_INTERFACES] {};
    UINT orig_vs_ci_count_ = 0;
    UINT orig_ps_ci_count_ = 0;
    UINT orig_gs_ci_count_ = 0;
    ComPtr<ID3D11InputLayout> orig_il_;
    D3D11_PRIMITIVE_TOPOLOGY orig_topo_ = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ComPtr<ID3D11BlendState> orig_bs_;
    FLOAT orig_bf_[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    UINT orig_sample_mask_ = 0xFFFFFFFFu;
    ComPtr<ID3D11DepthStencilState> orig_dss_;
    UINT orig_stencil_ref_ = 0;
    ComPtr<ID3D11RasterizerState> orig_rs_;
    D3D11_VIEWPORT orig_vps_[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] {};
    UINT orig_vp_count_ = 0;
    ComPtr<ID3D11Predicate> orig_pred_;
    BOOL orig_pred_val_ = FALSE;
};


// 2026-12-21（P7）：on_draw3_candidate 的 UIAlpha CS 派发前后 CS 管线状态 RAII 保存/恢复。
// 为什么必须恢复：游戏后续 CS 可能依赖原 UAV 的 Append/Consume 计数器（普通重置会归零）；
// 这里用 pUAVInitialCounts = -1 保留原计数，并按「先解绑本 Pass 临时 UAV → 绑回原 UAV →
// 原 SRV → 原 CS」顺序恢复，避免 SRV/UAV 冲突静默解绑。
class CsStateGuard
{
public:
    CsStateGuard() = default;
    CsStateGuard(const CsStateGuard &) = delete;
    CsStateGuard &operator=(const CsStateGuard &) = delete;
    ~CsStateGuard() { restore(); }

    void save(ID3D11DeviceContext *ctx) noexcept
    {
        if (ctx == nullptr || ctx_ != nullptr)
            return;
        ctx_ = ctx;
        // D3D11 的 pNumClassInstances 是 [in, out]：入参为 ppClassInstances 数组容量。
        // 2026-12-21（P7 复审）：必须先把容量置为 D3D11_SHADER_MAX_INTERFACES，否则传 0
        // 会让运行时跳过类实例读取并返回 0，restore 将无法恢复原 CS 的 dynamic linkage。
        orig_ci_count_ = D3D11_SHADER_MAX_INTERFACES;
        ctx_->CSGetShader(orig_cs_.GetAddressOf(), orig_ci_, &orig_ci_count_);
        ctx_->CSGetShaderResources(0, 1, orig_srv_.GetAddressOf());
        ctx_->CSGetUnorderedAccessViews(0, 1, orig_uav_.GetAddressOf());
    }

    void restore() noexcept
    {
        if (ctx_ == nullptr)
            return;
        if (g_exiting.load(std::memory_order_acquire))
        {
            (void)orig_cs_.Detach();
            (void)orig_srv_.Detach();
            (void)orig_uav_.Detach();
            for (UINT i = 0; i < orig_ci_count_ && i < D3D11_SHADER_MAX_INTERFACES; ++i)
                orig_ci_[i] = nullptr; // 退出期不 Release，由 OS 回收
            orig_ci_count_ = 0;
            ctx_ = nullptr;
            return;
        }
        UINT keep_count = static_cast<UINT>(-1);
        ID3D11UnorderedAccessView *null_uav = nullptr;
        ctx_->CSSetUnorderedAccessViews(0, 1, &null_uav, &keep_count);
        ID3D11UnorderedAccessView *uav0 = orig_uav_.Get();
        ctx_->CSSetUnorderedAccessViews(0, 1, &uav0, &keep_count);
        ID3D11ShaderResourceView *srv0 = orig_srv_.Get();
        ctx_->CSSetShaderResources(0, 1, &srv0);
        ctx_->CSSetShader(orig_cs_.Get(), orig_ci_, orig_ci_count_);
        for (UINT i = 0; i < orig_ci_count_ && i < D3D11_SHADER_MAX_INTERFACES; ++i)
        {
            if (orig_ci_[i] != nullptr)
            {
                orig_ci_[i]->Release();
                orig_ci_[i] = nullptr;
            }
        }
        orig_ci_count_ = 0;
        orig_cs_.Reset();
        orig_srv_.Reset();
        orig_uav_.Reset();
        ctx_ = nullptr;
    }

private:
    ID3D11DeviceContext *ctx_ = nullptr;
    ComPtr<ID3D11ComputeShader> orig_cs_;
    ID3D11ClassInstance *orig_ci_[D3D11_SHADER_MAX_INTERFACES] {};
    UINT orig_ci_count_ = 0;
    ComPtr<ID3D11ShaderResourceView> orig_srv_;
    ComPtr<ID3D11UnorderedAccessView> orig_uav_;
};

// 2026-12-22（DLSS-G 静态世界 FP32 运动矢量去量化）：公共清理 helper。
// 调用前提：已持 g_flip_mutex。只做 Detach，绝不触发 COM Release，由调用方在锁外析构释放。
void detach_dequant_cache_locked(ComPtr<ID3D11ComputeShader> &out_cs,
                                 ComPtr<ID3D11Buffer> &out_cb,
                                 ComPtr<ID3D11ShaderResourceView> out_srv[kInputBankCount],
                                 ComPtr<ID3D11Texture2D> out_srv_tex[kInputBankCount]) noexcept
{
    out_cs.Attach(g_dequant_mv_cs.Detach());
    out_cb.Attach(g_dequant_mv_cb.Detach());
    for (std::uint32_t b = 0u; b < kInputBankCount; ++b)
    {
        out_srv[b].Attach(g_flipped_depth_srv[b].Detach());
        out_srv_tex[b].Attach(g_flipped_depth_srv_tex[b].Detach());
    }
}

// 2026-12-26（DLSS-G 专属深度+运动矢量同步膨胀）：公共清理容器（锁内只 Detach，锁外 Release）。
struct DilateMvCacheDetached
{
    ComPtr<ID3D11ComputeShader> h_cs;
    ComPtr<ID3D11ComputeShader> v_cs;
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11ShaderResourceView> motion_srv[kInputBankCount];
    ComPtr<ID3D11Texture2D> motion_srv_tex[kInputBankCount];
    ComPtr<ID3D11Texture2D> depth_scratch_tex;
    ComPtr<ID3D11ShaderResourceView> depth_scratch_srv;
    ComPtr<ID3D11UnorderedAccessView> depth_scratch_uav;
    ComPtr<ID3D11Texture2D> scratch_tex;
    ComPtr<ID3D11ShaderResourceView> scratch_srv;
    ComPtr<ID3D11UnorderedAccessView> scratch_uav;
    ComPtr<ID3D11ComputeShader> cs_3a;
    ComPtr<ID3D11Buffer> cb_3a;
    ComPtr<ID3D11ComputeShader> cs_3c_spec[kDilate3cSpecMaxRadius];
    ComPtr<ID3D11Texture2D> raw_motion_tex[4];
    ComPtr<ID3D11ShaderResourceView> raw_motion_srv[4];
    ComPtr<ID3D11ComputeShader> trans_outline_mv_cs;
    ComPtr<ID3D11Texture2D> trans_outline_frozen_tex[4];
    ComPtr<ID3D11ShaderResourceView> trans_outline_frozen_srv[4];

    void detach_all() noexcept
    {
        (void)h_cs.Detach();
        (void)v_cs.Detach();
        (void)cb.Detach();
        for (std::uint32_t b = 0u; b < kInputBankCount; ++b)
        {
            (void)motion_srv[b].Detach();
            (void)motion_srv_tex[b].Detach();
        }
        (void)depth_scratch_tex.Detach();
        (void)depth_scratch_srv.Detach();
        (void)depth_scratch_uav.Detach();
        (void)scratch_tex.Detach();
        (void)scratch_srv.Detach();
        (void)scratch_uav.Detach();
        (void)cs_3a.Detach();
        (void)cb_3a.Detach();
        for (std::uint32_t i = 0u; i < kDilate3cSpecMaxRadius; ++i)
            (void)cs_3c_spec[i].Detach();
        for (int i = 0; i < 4; ++i)
        {
            (void)raw_motion_tex[i].Detach();
            (void)raw_motion_srv[i].Detach();
            (void)trans_outline_frozen_tex[i].Detach();
            (void)trans_outline_frozen_srv[i].Detach();
        }
        (void)trans_outline_mv_cs.Detach();
    }
};

void detach_dilate_mv_cache_locked(DilateMvCacheDetached &out) noexcept
{
    out.h_cs.Attach(g_dilate_mv_h_cs.Detach());
    out.v_cs.Attach(g_dilate_mv_v_cs.Detach());
    out.cb.Attach(g_dilate_mv_cb.Detach());
    for (std::uint32_t b = 0u; b < kInputBankCount; ++b)
    {
        out.motion_srv[b].Attach(g_flipped_motion_srv[b].Detach());
        out.motion_srv_tex[b].Attach(g_flipped_motion_srv_tex[b].Detach());
    }
    out.depth_scratch_tex.Attach(g_dilate_depth_scratch_d11.Detach());
    out.depth_scratch_srv.Attach(g_dilate_depth_scratch_srv.Detach());
    out.depth_scratch_uav.Attach(g_dilate_depth_scratch_uav.Detach());
    out.scratch_tex.Attach(g_dilate_scratch_d11.Detach());
    out.scratch_srv.Attach(g_dilate_scratch_srv.Detach());
    out.scratch_uav.Attach(g_dilate_scratch_uav.Detach());
    g_dilate_scratch_w = 0;
    g_dilate_scratch_h = 0;
    out.cs_3a.Attach(g_dilate_mv_3a_cs.Detach());
    out.cb_3a.Attach(g_dilate_mv_3a_cb.Detach());
    for (std::uint32_t i = 0u; i < kDilate3cSpecMaxRadius; ++i)
        out.cs_3c_spec[i].Attach(g_dilate_mv_3c_spec_cs[i].Detach());
    for (int i = 0; i < 4; ++i)
    {
        out.raw_motion_tex[i].Attach(g_dilate_raw_motion_srvs[i].tex.Detach());
        out.raw_motion_srv[i].Attach(g_dilate_raw_motion_srvs[i].srv.Detach());
        g_dilate_raw_motion_srvs[i].srv_fmt = DXGI_FORMAT_UNKNOWN;
        g_dilate_raw_motion_srvs[i].tick = 0;
    }
    g_dilate_raw_tick = 0;
    out.trans_outline_mv_cs.Attach(g_trans_outline_mv_cs.Detach());
    for (int i = 0; i < 4; ++i)
    {
        out.trans_outline_frozen_tex[i].Attach(g_trans_outline_frozen_depth_srvs[i].tex.Detach());
        out.trans_outline_frozen_srv[i].Attach(g_trans_outline_frozen_depth_srvs[i].srv.Detach());
        g_trans_outline_frozen_depth_srvs[i].srv_fmt = DXGI_FORMAT_UNKNOWN;
        g_trans_outline_frozen_depth_srvs[i].tick = 0;
    }
    g_trans_outline_frozen_tick = 0;
}

// 2026-12-23（DLSS-G 无深度半透明布料/丝带前景深度补全，方向 A）：公共清理容器。
struct ClothCacheDetached
{
    ComPtr<ID3D11ComputeShader> seed_cs;
    ComPtr<ID3D11ComputeShader> jfa_cs;
    ComPtr<ID3D11ComputeShader> jfa_8421_cs;
    ComPtr<ID3D11ComputeShader> apply_cs;
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11Buffer> jfa_step_cbs[6];
    ComPtr<ID3D11ComputeShader> apply_dequant_cs;
    ComPtr<ID3D11Buffer> apply_dequant_cb;
    ComPtr<ID3D11Texture2D> jfa_tex[2];
    ComPtr<ID3D11ShaderResourceView> jfa_srv[2];
    ComPtr<ID3D11UnorderedAccessView> jfa_uav[2];
    ComPtr<ID3D11Texture2D> seed_depth_tex;
    ComPtr<ID3D11ShaderResourceView> seed_depth_srv;
    ComPtr<ID3D11UnorderedAccessView> seed_depth_uav;
    ComPtr<ID3D11Texture2D> stencil_tex[4];
    ComPtr<ID3D11ShaderResourceView> stencil_srv[4];
    ComPtr<ID3D11Texture2D> motion_tex[4];
    ComPtr<ID3D11ShaderResourceView> motion_srv[4];

    void detach_all() noexcept
    {
        (void)seed_cs.Detach();
        (void)jfa_cs.Detach();
        (void)jfa_8421_cs.Detach();
        (void)apply_cs.Detach();
        (void)cb.Detach();
        for (int i = 0; i < 6; ++i)
            (void)jfa_step_cbs[i].Detach();
        (void)apply_dequant_cs.Detach();
        (void)apply_dequant_cb.Detach();
        for (int i = 0; i < 2; ++i)
        {
            (void)jfa_tex[i].Detach();
            (void)jfa_srv[i].Detach();
            (void)jfa_uav[i].Detach();
        }
        (void)seed_depth_tex.Detach();
        (void)seed_depth_srv.Detach();
        (void)seed_depth_uav.Detach();
        for (int i = 0; i < 4; ++i)
        {
            (void)stencil_tex[i].Detach();
            (void)stencil_srv[i].Detach();
            (void)motion_tex[i].Detach();
            (void)motion_srv[i].Detach();
        }
    }
};

// 调用前提：已持 g_flip_mutex。只做 Detach，绝不触发 COM Release，由调用方在锁外析构释放。
void detach_cloth_cache_locked(ClothCacheDetached &out) noexcept
{
    out.seed_cs.Attach(g_cloth_seed_cs.Detach());
    out.jfa_cs.Attach(g_cloth_jfa_cs.Detach());
    out.jfa_8421_cs.Attach(g_cloth_jfa_8421_cs.Detach());
    out.apply_cs.Attach(g_cloth_apply_cs.Detach());
    out.cb.Attach(g_cloth_cb.Detach());
    for (int i = 0; i < 6; ++i)
        out.jfa_step_cbs[i].Attach(g_cloth_jfa_step_cbs[i].Detach());
    out.apply_dequant_cs.Attach(g_cloth_apply_dequant_cs.Detach());
    out.apply_dequant_cb.Attach(g_cloth_apply_dequant_cb.Detach());
    for (int i = 0; i < 2; ++i)
    {
        out.jfa_tex[i].Attach(g_cloth_jfa_tex[i].Detach());
        out.jfa_srv[i].Attach(g_cloth_jfa_srv[i].Detach());
        out.jfa_uav[i].Attach(g_cloth_jfa_uav[i].Detach());
    }
    out.seed_depth_tex.Attach(g_cloth_seed_depth_tex.Detach());
    out.seed_depth_srv.Attach(g_cloth_seed_depth_srv.Detach());
    out.seed_depth_uav.Attach(g_cloth_seed_depth_uav.Detach());
    for (int i = 0; i < 4; ++i)
    {
        out.stencil_tex[i].Attach(g_cloth_stencil_srvs[i].tex.Detach());
        out.stencil_srv[i].Attach(g_cloth_stencil_srvs[i].srv.Detach());
        g_cloth_stencil_srvs[i].srv_fmt = DXGI_FORMAT_UNKNOWN;
        g_cloth_stencil_srvs[i].tick = 0;
        out.motion_tex[i].Attach(g_cloth_motion_srvs[i].tex.Detach());
        out.motion_srv[i].Attach(g_cloth_motion_srvs[i].srv.Detach());
        g_cloth_motion_srvs[i].srv_fmt = DXGI_FORMAT_UNKNOWN;
        g_cloth_motion_srvs[i].tick = 0;
    }
    g_cloth_jfa_qw = 0;
    g_cloth_jfa_qh = 0;
    g_cloth_jfa_epoch = 0;
    g_cloth_raw_tick = 0;
}

// 2026-12-22（DLSS-G 静态世界 FP32 运动矢量去量化）：
// CS 派发前后的计算管线状态 RAII 保存/恢复；语义对齐既有 CsStateGuard。
// 与 CsStateGuard 的差别：单次 CSGetShader 以 D3D11_SHADER_MAX_INTERFACES 为容量完整保存类实例
// （禁止先用 CSGetShader(nullptr, nullptr, &count) 探测容量，该调用在数组为空时会返回 0 丢实例）；
// save() 返回 bool，失败时不触碰 u0 且释放已取得引用；同时保存 CB0 并按「解绑 u0 → t0 → b0，
// 恢复 CB0 → SRV0 → UAV0 → CS」顺序恢复。退出期只 Detach 不 Release。
class DequantCsStateGuard
{
public:
    DequantCsStateGuard() = default;
    DequantCsStateGuard(const DequantCsStateGuard &) = delete;
    DequantCsStateGuard &operator=(const DequantCsStateGuard &) = delete;
    ~DequantCsStateGuard() noexcept { restore(); }

    bool save(ID3D11DeviceContext *ctx) noexcept
    {
        if (ctx == nullptr || ctx_ != nullptr)
            return false;
        if (g_exiting.load(std::memory_order_acquire))
            return false;
        ctx_ = ctx;
        prev_inst_count_ = D3D11_SHADER_MAX_INTERFACES;
        ctx_->CSGetShader(orig_cs_.GetAddressOf(), prev_inst_, &prev_inst_count_);
        ctx_->CSGetShaderResources(0u, 1u, orig_srv_.GetAddressOf());
        ctx_->CSGetUnorderedAccessViews(0u, 1u, orig_uav_.GetAddressOf());
        ctx_->CSGetConstantBuffers(0u, 1u, orig_cb_.GetAddressOf());
        // 注意：D3D11 允许上下文当前无 CS / SRV / UAV / CB（对应保存为 null），
        // 这是合法的原始状态、restore 时恢复为 null 即可，不能因此判 save 失败；
        // 只有运行时返回非法类实例计数时才视为保存失败。
        if (prev_inst_count_ > D3D11_SHADER_MAX_INTERFACES)
        {
            // 运行时返回非法计数视为保存失败：释放已取得引用并返回 false，绝不触碰 u0。
            // 退出期遵循 loader-lock 纪律：只 Detach / 置空，不 Release。
            if (g_exiting.load(std::memory_order_acquire))
            {
                (void)orig_cs_.Detach();
                (void)orig_srv_.Detach();
                (void)orig_uav_.Detach();
                (void)orig_cb_.Detach();
                for (UINT i = 0; i < D3D11_SHADER_MAX_INTERFACES; ++i)
                    prev_inst_[i] = nullptr;
            }
            else
            {
                for (UINT i = 0; i < D3D11_SHADER_MAX_INTERFACES; ++i)
                {
                    if (prev_inst_[i] != nullptr)
                    {
                        prev_inst_[i]->Release();
                        prev_inst_[i] = nullptr;
                    }
                }
                orig_cs_.Reset();
                orig_srv_.Reset();
                orig_uav_.Reset();
                orig_cb_.Reset();
            }
            prev_inst_count_ = 0;
            ctx_ = nullptr;
            return false;
        }
        return true;
    }

    void restore() noexcept
    {
        if (ctx_ == nullptr)
            return;
        if (g_exiting.load(std::memory_order_acquire))
        {
            (void)orig_cs_.Detach();
            (void)orig_srv_.Detach();
            (void)orig_uav_.Detach();
            (void)orig_cb_.Detach();
            for (UINT i = 0; i < prev_inst_count_ && i < D3D11_SHADER_MAX_INTERFACES; ++i)
                prev_inst_[i] = nullptr; // 退出期不 Release，由 OS 回收
            prev_inst_count_ = 0;
            ctx_ = nullptr;
            return;
        }
        // 先解绑本 Pass 绑定的 u0 / t0 / b0，再按 CB0 → SRV0 → UAV0 → CS 顺序恢复；
        // 恢复 UAV0 时以 pUAVInitialCounts = -1 保留原 Append/Consume 计数器。
        ID3D11UnorderedAccessView *null_uav = nullptr;
        ctx_->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
        ID3D11ShaderResourceView *null_srv = nullptr;
        ctx_->CSSetShaderResources(0u, 1u, &null_srv);
        ID3D11Buffer *null_cb = nullptr;
        ctx_->CSSetConstantBuffers(0u, 1u, &null_cb);
        UINT keep = static_cast<UINT>(-1);
        ID3D11Buffer *cb0 = orig_cb_.Get();
        ctx_->CSSetConstantBuffers(0u, 1u, &cb0);
        ID3D11ShaderResourceView *srv0 = orig_srv_.Get();
        ctx_->CSSetShaderResources(0u, 1u, &srv0);
        ID3D11UnorderedAccessView *uav0 = orig_uav_.Get();
        ctx_->CSSetUnorderedAccessViews(0u, 1u, &uav0, &keep);
        ctx_->CSSetShader(orig_cs_.Get(), prev_inst_, prev_inst_count_);
        for (UINT i = 0; i < prev_inst_count_ && i < D3D11_SHADER_MAX_INTERFACES; ++i)
        {
            if (prev_inst_[i] != nullptr)
            {
                prev_inst_[i]->Release();
                prev_inst_[i] = nullptr;
            }
        }
        prev_inst_count_ = 0;
        orig_cb_.Reset();
        orig_srv_.Reset();
        orig_uav_.Reset();
        orig_cs_.Reset();
        ctx_ = nullptr;
    }

private:
    ID3D11DeviceContext *ctx_ = nullptr;
    ComPtr<ID3D11ComputeShader> orig_cs_;
    ID3D11ClassInstance *prev_inst_[D3D11_SHADER_MAX_INTERFACES] {};
    UINT prev_inst_count_ = 0;
    ComPtr<ID3D11ShaderResourceView> orig_srv_;
    ComPtr<ID3D11UnorderedAccessView> orig_uav_;
    ComPtr<ID3D11Buffer> orig_cb_;
};

// 2026-12-22（DLSS-G 静态世界 FP32 运动矢量去量化）：失败日志限频（前 4 次 + 每 256 次）。
void log_dequant_failure_limited() noexcept
{
    static std::atomic<std::uint32_t> s_dequant_fail_count { 0 };
    const std::uint32_t n = s_dequant_fail_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 4u || (n % 256u) == 0u)
        log_msg(2, "ngx_dlssg mv_dequant_failed");
}

// 2026-12-22（DLSS-G 静态世界 FP32 运动矢量去量化）：仅在设备仍匹配时置位设备级熔断。
void latch_dequant_dev_failed(ID3D11Device *dev) noexcept
{
    std::lock_guard<std::mutex> lock(g_flip_mutex);
    if (g_flip_device == dev)
        g_dequant_dev_failed = true;
}

// 2026-12-22（DLSS-G 静态世界 FP32 运动矢量去量化）：
// 对已翻转的 R16G16_FLOAT 运动矢量原地派发去量化 CS。
// 锁纪律：g_flip_mutex 内只做身份复核、缓存命中判断、熔断标志检查与局部 ComPtr 复制；
// 编译 / COM 创建 / UpdateSubresource / CSSet* / Dispatch / Release 全部在锁外。
// 任何失败都 fail-open 返回 false（绝不触碰 u0 的原值）。
// 2026-12-25：融合路径与独立 dispatch_dequant_mv() 共用同一一次性标记，
// 避免先融合成功、后回退独立去量化时重复打印 mv_dequant_active。
void log_mv_dequant_active_once(std::uint32_t w, std::uint32_t h) noexcept
{
    NGX_DLSSG_LOG_ONCE(2, dlssg_mv_dequant_active,
                       std::string("ngx_dlssg mv_dequant_active w=") + std::to_string(w) +
                           " h=" + std::to_string(h));
}

bool dispatch_dequant_mv(ID3D11DeviceContext *ctx, ID3D11Device *dev,
                         ID3D11Texture2D *flipped_depth,
                         ID3D11Texture2D *flipped_motion,
                         ID3D11UnorderedAccessView *flipped_motion_uav,
                         const ConstantsData &cd, std::uint32_t w, std::uint32_t h,
                         std::uint64_t epoch, std::uint32_t bank) noexcept
{
    if (ctx == nullptr || dev == nullptr || flipped_depth == nullptr ||
        flipped_motion == nullptr || flipped_motion_uav == nullptr || w == 0u || h == 0u)
        return false;
    if (g_exiting.load(std::memory_order_acquire))
        return false;
    const std::uint32_t b = bank & 1u;

    ComPtr<ID3D11ComputeShader> local_cs;
    ComPtr<ID3D11Buffer> local_cb;
    ComPtr<ID3D11ShaderResourceView> local_srv;
    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        if (g_exiting.load(std::memory_order_acquire))
            return false;
        if (g_flip_device != dev || g_flipped_depth_d11[b].Get() != flipped_depth ||
            g_flipped_motion_d11[b].Get() != flipped_motion ||
            g_flipped_motion_uav[b].Get() != flipped_motion_uav ||
            g_flipped_epoch[b] != epoch || g_flipped_w[b] != w || g_flipped_h[b] != h)
            return false; // 身份失配只跳过本次，不写熔断标志
        if (g_dequant_hlsl_compile_failed || g_dequant_dev_failed)
            return false;
        local_cs = g_dequant_mv_cs;
        local_cb = g_dequant_mv_cb;
        if (g_flipped_depth_srv[b] && g_flipped_depth_srv_tex[b].Get() == flipped_depth)
            local_srv = g_flipped_depth_srv[b];
    }

    // CS：缓存缺失时锁外编译；失败按 CsCompileResult 分类落熔断标志。
    if (!local_cs)
    {
        ComPtr<ID3D11ComputeShader> new_cs;
        const CsCompileResult rc = compile_cs_hlsl(dev, kDequantMvHlsl,
                                                  sizeof(kDequantMvHlsl) - 1,
                                                  "ngx_dlssg_dequant_mv", new_cs);
        if (rc != CsCompileResult::Ok || !new_cs)
        {
            if (rc == CsCompileResult::CompileFailed)
            {
                {
                    std::lock_guard<std::mutex> lock(g_flip_mutex);
                    if (g_flip_device == dev)
                        g_dequant_hlsl_compile_failed = true;
                }
                NGX_DLSSG_LOG_ONCE(1, dlssg_dequant_mv_shader_failed,
                                   std::string("ngx_dlssg dequant_mv_shader_failed rc=") +
                                       std::to_string(static_cast<int>(rc)));
            }
            else
            {
                latch_dequant_dev_failed(dev);
                log_dequant_failure_limited();
            }
            return false;
        }
        bool committed = false;
        {
            std::lock_guard<std::mutex> lock(g_flip_mutex);
            if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
                !g_dequant_hlsl_compile_failed && !g_dequant_dev_failed)
            {
                if (!g_dequant_mv_cs)
                    g_dequant_mv_cs.Attach(new_cs.Detach());
                local_cs = g_dequant_mv_cs;
                committed = static_cast<bool>(local_cs);
            }
        }
        if (!committed)
            return false;
    }

    // 常量缓冲：64 字节 4×float4 行向量；每帧锁外 UpdateSubresource 写入最新 clip_to_prev_clip。
    if (!local_cb)
    {
        D3D11_BUFFER_DESC bd {};
        bd.ByteWidth = static_cast<UINT>(sizeof(float) * 16u);
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA init {};
        init.pSysMem = cd.clip_to_prev_clip;
        ComPtr<ID3D11Buffer> new_cb;
        if (FAILED(dev->CreateBuffer(&bd, &init, new_cb.GetAddressOf())) || !new_cb)
        {
            latch_dequant_dev_failed(dev);
            log_dequant_failure_limited();
            return false;
        }
        bool committed = false;
        {
            std::lock_guard<std::mutex> lock(g_flip_mutex);
            if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
                !g_dequant_hlsl_compile_failed && !g_dequant_dev_failed)
            {
                if (!g_dequant_mv_cb)
                    g_dequant_mv_cb.Attach(new_cb.Detach());
                local_cb = g_dequant_mv_cb;
                committed = static_cast<bool>(local_cb);
            }
        }
        if (!committed)
            return false;
    }
    ctx->UpdateSubresource(local_cb.Get(), 0u, nullptr, cd.clip_to_prev_clip, 0u, 0u);

    // 翻转深度 SRV（R32_FLOAT）：缓存缺失或指向旧纹理时锁外重建，提交时二次加锁复核，
    // 旧 SRV / 旧纹理引用移出锁外释放。
    ComPtr<ID3D11ShaderResourceView> old_srv;
    ComPtr<ID3D11Texture2D> old_srv_tex;
    if (!local_srv)
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
        sd.Format = DXGI_FORMAT_R32_FLOAT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MostDetailedMip = 0;
        sd.Texture2D.MipLevels = 1;
        ComPtr<ID3D11ShaderResourceView> new_srv;
        if (FAILED(dev->CreateShaderResourceView(flipped_depth, &sd, new_srv.GetAddressOf())) ||
            !new_srv)
        {
            latch_dequant_dev_failed(dev);
            log_dequant_failure_limited();
            return false;
        }
        bool committed = false;
        {
            std::lock_guard<std::mutex> lock(g_flip_mutex);
            if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
                g_flipped_depth_d11[b].Get() == flipped_depth &&
                !g_dequant_hlsl_compile_failed && !g_dequant_dev_failed)
            {
                if (g_flipped_depth_srv[b] && g_flipped_depth_srv_tex[b].Get() == flipped_depth)
                {
                    local_srv = g_flipped_depth_srv[b];
                }
                else
                {
                    old_srv.Attach(g_flipped_depth_srv[b].Detach());
                    old_srv_tex.Attach(g_flipped_depth_srv_tex[b].Detach());
                    g_flipped_depth_srv[b].Attach(new_srv.Detach());
                    g_flipped_depth_srv_tex[b] = flipped_depth;
                    local_srv = g_flipped_depth_srv[b];
                }
                committed = static_cast<bool>(local_srv);
            }
        }
        if (!committed)
            return false;
    }

    // save 失败不得触碰 u0：在保存成功前不调用任何 CSSet*。
    DequantCsStateGuard guard;
    if (!guard.save(ctx))
    {
        if (g_exiting.load(std::memory_order_acquire))
            return false;
        latch_dequant_dev_failed(dev);
        log_dequant_failure_limited();
        return false;
    }

    ID3D11Buffer *cb0 = local_cb.Get();
    ID3D11ShaderResourceView *srv0 = local_srv.Get();
    ID3D11UnorderedAccessView *uav0 = flipped_motion_uav;
    UINT keep = static_cast<UINT>(-1);
    ctx->CSSetShader(local_cs.Get(), nullptr, 0);
    ctx->CSSetConstantBuffers(0u, 1u, &cb0);
    ctx->CSSetShaderResources(0u, 1u, &srv0);
    ctx->CSSetUnorderedAccessViews(0u, 1u, &uav0, &keep);
    ctx->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);

    // 每次进程首次成功派发只打 1 条；去量化生效的唯一日志判据。
    log_mv_dequant_active_once(w, h);
    return true;
}

// 2026-12-26（DLSS-G 专属深度+运动矢量同步膨胀）：RAII 保存/恢复 t0..t2 / u0..u1 / b0 / CS。
// 2026-12-29（§43 3a）：扩展至 3 个 SRV 槽（t2 为原始未翻转 motion），UAV 维持 2 槽。
class DilateMvCsStateGuard
{
public:
    DilateMvCsStateGuard() noexcept = default;
    ~DilateMvCsStateGuard() noexcept { restore(); }
    DilateMvCsStateGuard(const DilateMvCsStateGuard &) = delete;
    DilateMvCsStateGuard &operator=(const DilateMvCsStateGuard &) = delete;

    bool save(ID3D11DeviceContext *ctx) noexcept
    {
        if (ctx == nullptr || ctx_ != nullptr)
            return false;
        if (g_exiting.load(std::memory_order_acquire))
            return false;
        ctx_ = ctx;
        prev_inst_count_ = D3D11_SHADER_MAX_INTERFACES;
        ctx_->CSGetShader(orig_cs_.GetAddressOf(), prev_inst_, &prev_inst_count_);
        ctx_->CSGetShaderResources(0u, 3u, orig_srvs_);
        ctx_->CSGetUnorderedAccessViews(0u, 2u, orig_uavs_);
        ctx_->CSGetConstantBuffers(0u, 1u, orig_cb_.GetAddressOf());
        if (prev_inst_count_ > D3D11_SHADER_MAX_INTERFACES)
        {
            if (g_exiting.load(std::memory_order_acquire))
            {
                (void)orig_cs_.Detach();
                for (UINT i = 0; i < 3u; ++i)
                    orig_srvs_[i] = nullptr;
                for (UINT i = 0; i < 2u; ++i)
                    orig_uavs_[i] = nullptr;
                (void)orig_cb_.Detach();
                for (UINT i = 0; i < D3D11_SHADER_MAX_INTERFACES; ++i)
                    prev_inst_[i] = nullptr;
            }
            else
            {
                for (UINT i = 0; i < D3D11_SHADER_MAX_INTERFACES; ++i)
                {
                    if (prev_inst_[i] != nullptr)
                    {
                        prev_inst_[i]->Release();
                        prev_inst_[i] = nullptr;
                    }
                }
                for (UINT i = 0; i < 3u; ++i)
                {
                    if (orig_srvs_[i] != nullptr)
                    {
                        orig_srvs_[i]->Release();
                        orig_srvs_[i] = nullptr;
                    }
                }
                for (UINT i = 0; i < 2u; ++i)
                {
                    if (orig_uavs_[i] != nullptr)
                    {
                        orig_uavs_[i]->Release();
                        orig_uavs_[i] = nullptr;
                    }
                }
                orig_cs_.Reset();
                orig_cb_.Reset();
            }
            prev_inst_count_ = 0;
            ctx_ = nullptr;
            return false;
        }
        return true;
    }

    void restore() noexcept
    {
        if (ctx_ == nullptr)
            return;
        if (g_exiting.load(std::memory_order_acquire))
        {
            (void)orig_cs_.Detach();
            for (UINT i = 0; i < 3u; ++i)
                orig_srvs_[i] = nullptr;
            for (UINT i = 0; i < 2u; ++i)
                orig_uavs_[i] = nullptr;
            (void)orig_cb_.Detach();
            for (UINT i = 0; i < prev_inst_count_ && i < D3D11_SHADER_MAX_INTERFACES; ++i)
                prev_inst_[i] = nullptr;
            prev_inst_count_ = 0;
            ctx_ = nullptr;
            return;
        }
        ID3D11UnorderedAccessView *null_uavs[2] = { nullptr, nullptr };
        ctx_->CSSetUnorderedAccessViews(0u, 2u, null_uavs, nullptr);
        ID3D11ShaderResourceView *null_srvs[3] = { nullptr, nullptr, nullptr };
        ctx_->CSSetShaderResources(0u, 3u, null_srvs);
        ID3D11Buffer *null_cb = nullptr;
        ctx_->CSSetConstantBuffers(0u, 1u, &null_cb);
        UINT keep[2] = { static_cast<UINT>(-1), static_cast<UINT>(-1) };
        ID3D11Buffer *cb0 = orig_cb_.Get();
        ctx_->CSSetConstantBuffers(0u, 1u, &cb0);
        ctx_->CSSetShaderResources(0u, 3u, orig_srvs_);
        ctx_->CSSetUnorderedAccessViews(0u, 2u, orig_uavs_, keep);
        ctx_->CSSetShader(orig_cs_.Get(), prev_inst_, prev_inst_count_);
        for (UINT i = 0; i < 3u; ++i)
        {
            if (orig_srvs_[i] != nullptr)
            {
                orig_srvs_[i]->Release();
                orig_srvs_[i] = nullptr;
            }
        }
        for (UINT i = 0; i < 2u; ++i)
        {
            if (orig_uavs_[i] != nullptr)
            {
                orig_uavs_[i]->Release();
                orig_uavs_[i] = nullptr;
            }
        }
        for (UINT i = 0; i < prev_inst_count_ && i < D3D11_SHADER_MAX_INTERFACES; ++i)
        {
            if (prev_inst_[i] != nullptr)
            {
                prev_inst_[i]->Release();
                prev_inst_[i] = nullptr;
            }
        }
        prev_inst_count_ = 0;
        orig_cb_.Reset();
        orig_cs_.Reset();
        ctx_ = nullptr;
    }

private:
    ID3D11DeviceContext *ctx_ = nullptr;
    ComPtr<ID3D11ComputeShader> orig_cs_;
    ID3D11ClassInstance *prev_inst_[D3D11_SHADER_MAX_INTERFACES] {};
    UINT prev_inst_count_ = 0;
    ID3D11ShaderResourceView *orig_srvs_[3] {};
    ID3D11UnorderedAccessView *orig_uavs_[2] {};
    ComPtr<ID3D11Buffer> orig_cb_;
};

void log_dilate_failure_limited() noexcept
{
    static std::atomic<std::uint32_t> s_dilate_fail_count { 0 };
    const std::uint32_t n = s_dilate_fail_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 4u || (n % 256u) == 0u)
        log_msg(2, "ngx_dlssg mv_dilate_failed");
}

void log_dilate_3a_failure_limited() noexcept
{
    static std::atomic<std::uint32_t> s_dilate_3a_fail_count { 0 };
    const std::uint32_t n = s_dilate_3a_fail_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 4u || (n % 256u) == 0u)
        log_msg(2, "ngx_dlssg mv_dilate_3a_failed");
}

void latch_dilate_dev_failed(ID3D11Device *dev) noexcept
{
    std::lock_guard<std::mutex> lock(g_flip_mutex);
    if (g_flip_device == dev)
        g_dilate_dev_failed = true;
}

void latch_dilate_3a_dev_failed(ID3D11Device *dev) noexcept
{
    std::lock_guard<std::mutex> lock(g_flip_mutex);
    if (g_flip_device == dev)
        g_dilate_3a_dev_failed = true;
}

void log_trans_outline_mv_failure_limited() noexcept
{
    static std::atomic<std::uint32_t> s_trans_outline_fail_count { 0 };
    const std::uint32_t n = s_trans_outline_fail_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 4u || (n % 256u) == 0u)
        log_msg(2, "ngx_dlssg trans_outline_mv_failed");
}

void latch_trans_outline_mv_dev_failed(ID3D11Device *dev) noexcept
{
    std::lock_guard<std::mutex> lock(g_flip_mutex);
    if (g_flip_device == dev)
        g_trans_outline_mv_dev_failed = true;
}

// 2027-01-02（CO-TRANS-OUTLINE-MV-01）：三态熔断类别，保证各 Pass 共享缓存但失败互不污染。
enum class DilateFuseKind : std::uint8_t
{
    Legacy = 0,
    Vel3a = 1,
    TransOutlineMv = 2,
};

// 2027-01-01（DLSS-G 3c 固定半径特化）：设备切换/缓存失效时复位 8 槽设备级失败标志。
// 调用方已持非递归 g_flip_mutex；本函数严禁再加锁，避免自死锁。
void reset_dilate_3c_spec_dev_failed_locked() noexcept
{
    for (std::uint32_t i = 0u; i < kDilate3cSpecMaxRadius; ++i)
        g_dilate_3c_spec_dev_failed[i] = false;
}

// 2026-12-29（§43 3a）：3a 与旧两遍共用的输入 SRV / scratch 纹理集合，熔断完全隔离。
struct DilateSharedResources
{
    ComPtr<ID3D11ShaderResourceView> depth_srv;
    ComPtr<ID3D11ShaderResourceView> motion_srv;
    ComPtr<ID3D11Texture2D> depth_scratch;
    ComPtr<ID3D11ShaderResourceView> depth_scratch_srv;
    ComPtr<ID3D11UnorderedAccessView> depth_scratch_uav;
    ComPtr<ID3D11Texture2D> scratch;
    ComPtr<ID3D11ShaderResourceView> scratch_srv;
    ComPtr<ID3D11UnorderedAccessView> scratch_uav;

    ~DilateSharedResources() noexcept
    {
        if (g_exiting.load(std::memory_order_acquire))
        {
            (void)depth_srv.Detach();
            (void)motion_srv.Detach();
            (void)depth_scratch.Detach();
            (void)depth_scratch_srv.Detach();
            (void)depth_scratch_uav.Detach();
            (void)scratch.Detach();
            (void)scratch_srv.Detach();
            (void)scratch_uav.Detach();
        }
    }
};

bool ensure_dilate_shared_inputs_and_scratch(ID3D11Device *dev,
                                             ID3D11Texture2D *flipped_depth,
                                             ID3D11Texture2D *flipped_motion,
                                             std::uint32_t w, std::uint32_t h,
                                             std::uint32_t bank,
                                             DilateFuseKind kind,
                                             DilateSharedResources &out) noexcept
{
    const std::uint32_t b = bank & 1u;
    auto can_commit_locked = [kind]() noexcept -> bool
    {
        switch (kind)
        {
        case DilateFuseKind::Legacy:
            return !g_dilate_hlsl_compile_failed && !g_dilate_dev_failed;
        case DilateFuseKind::Vel3a:
            return !g_dilate_3a_hlsl_compile_failed && !g_dilate_3a_dev_failed;
        case DilateFuseKind::TransOutlineMv:
            return !g_trans_outline_mv_hlsl_compile_failed && !g_trans_outline_mv_dev_failed;
        default:
            return false;
        }
    };
    auto latch_fail = [dev, kind]() noexcept
    {
        switch (kind)
        {
        case DilateFuseKind::Legacy:
            latch_dilate_dev_failed(dev);
            log_dilate_failure_limited();
            break;
        case DilateFuseKind::Vel3a:
            latch_dilate_3a_dev_failed(dev);
            log_dilate_3a_failure_limited();
            break;
        case DilateFuseKind::TransOutlineMv:
            latch_trans_outline_mv_dev_failed(dev);
            log_trans_outline_mv_failure_limited();
            break;
        default:
            break;
        }
    };

    struct SharedCreateLocals
    {
        ComPtr<ID3D11ShaderResourceView> old_depth_srv;
        ComPtr<ID3D11Texture2D> old_depth_srv_tex;
        ComPtr<ID3D11ShaderResourceView> new_depth_srv;
        ComPtr<ID3D11ShaderResourceView> old_motion_srv;
        ComPtr<ID3D11Texture2D> old_motion_srv_tex;
        ComPtr<ID3D11ShaderResourceView> new_motion_srv;
        ComPtr<ID3D11Texture2D> old_depth_scratch;
        ComPtr<ID3D11ShaderResourceView> old_depth_scratch_srv;
        ComPtr<ID3D11UnorderedAccessView> old_depth_scratch_uav;
        ComPtr<ID3D11Texture2D> old_scratch;
        ComPtr<ID3D11ShaderResourceView> old_scratch_srv;
        ComPtr<ID3D11UnorderedAccessView> old_scratch_uav;
        ComPtr<ID3D11Texture2D> new_d_tex;
        ComPtr<ID3D11ShaderResourceView> new_d_srv;
        ComPtr<ID3D11UnorderedAccessView> new_d_uav;
        ComPtr<ID3D11Texture2D> new_m_tex;
        ComPtr<ID3D11ShaderResourceView> new_m_srv;
        ComPtr<ID3D11UnorderedAccessView> new_m_uav;

        ~SharedCreateLocals() noexcept
        {
            if (g_exiting.load(std::memory_order_acquire))
            {
                (void)old_depth_srv.Detach();
                (void)old_depth_srv_tex.Detach();
                (void)new_depth_srv.Detach();
                (void)old_motion_srv.Detach();
                (void)old_motion_srv_tex.Detach();
                (void)new_motion_srv.Detach();
                (void)old_depth_scratch.Detach();
                (void)old_depth_scratch_srv.Detach();
                (void)old_depth_scratch_uav.Detach();
                (void)old_scratch.Detach();
                (void)old_scratch_srv.Detach();
                (void)old_scratch_uav.Detach();
                (void)new_d_tex.Detach();
                (void)new_d_srv.Detach();
                (void)new_d_uav.Detach();
                (void)new_m_tex.Detach();
                (void)new_m_srv.Detach();
                (void)new_m_uav.Detach();
            }
        }
    } locals;

    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        if (g_exiting.load(std::memory_order_acquire) || g_flip_device != dev ||
            !can_commit_locked())
            return false;
        if (g_flipped_depth_srv[b] && g_flipped_depth_srv_tex[b].Get() == flipped_depth)
            out.depth_srv = g_flipped_depth_srv[b];
        if (g_flipped_motion_srv[b] && g_flipped_motion_srv_tex[b].Get() == flipped_motion)
            out.motion_srv = g_flipped_motion_srv[b];
        if (g_dilate_depth_scratch_d11 && g_dilate_depth_scratch_srv &&
            g_dilate_depth_scratch_uav && g_dilate_scratch_d11 &&
            g_dilate_scratch_srv && g_dilate_scratch_uav &&
            g_dilate_scratch_w == w && g_dilate_scratch_h == h)
        {
            out.depth_scratch = g_dilate_depth_scratch_d11;
            out.depth_scratch_srv = g_dilate_depth_scratch_srv;
            out.depth_scratch_uav = g_dilate_depth_scratch_uav;
            out.scratch = g_dilate_scratch_d11;
            out.scratch_srv = g_dilate_scratch_srv;
            out.scratch_uav = g_dilate_scratch_uav;
        }
    }

    if (!out.depth_srv)
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
        sd.Format = DXGI_FORMAT_R32_FLOAT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MostDetailedMip = 0;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(dev->CreateShaderResourceView(flipped_depth, &sd,
                                                 locals.new_depth_srv.GetAddressOf())) ||
            !locals.new_depth_srv)
        {
            latch_fail();
            return false;
        }
        bool committed = false;
        {
            std::lock_guard<std::mutex> lock(g_flip_mutex);
            if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
                g_flipped_depth_d11[b].Get() == flipped_depth && can_commit_locked())
            {
                if (g_flipped_depth_srv[b] && g_flipped_depth_srv_tex[b].Get() == flipped_depth)
                {
                    out.depth_srv = g_flipped_depth_srv[b];
                }
                else
                {
                    locals.old_depth_srv.Attach(g_flipped_depth_srv[b].Detach());
                    locals.old_depth_srv_tex.Attach(g_flipped_depth_srv_tex[b].Detach());
                    g_flipped_depth_srv[b].Attach(locals.new_depth_srv.Detach());
                    g_flipped_depth_srv_tex[b] = flipped_depth;
                    out.depth_srv = g_flipped_depth_srv[b];
                }
                committed = static_cast<bool>(out.depth_srv);
            }
        }
        if (!committed)
            return false;
    }

    if (!out.motion_srv)
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
        sd.Format = DXGI_FORMAT_R16G16_FLOAT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MostDetailedMip = 0;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(dev->CreateShaderResourceView(flipped_motion, &sd,
                                                 locals.new_motion_srv.GetAddressOf())) ||
            !locals.new_motion_srv)
        {
            latch_fail();
            return false;
        }
        bool committed = false;
        {
            std::lock_guard<std::mutex> lock(g_flip_mutex);
            if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
                g_flipped_motion_d11[b].Get() == flipped_motion && can_commit_locked())
            {
                if (g_flipped_motion_srv[b] && g_flipped_motion_srv_tex[b].Get() == flipped_motion)
                {
                    out.motion_srv = g_flipped_motion_srv[b];
                }
                else
                {
                    locals.old_motion_srv.Attach(g_flipped_motion_srv[b].Detach());
                    locals.old_motion_srv_tex.Attach(g_flipped_motion_srv_tex[b].Detach());
                    g_flipped_motion_srv[b].Attach(locals.new_motion_srv.Detach());
                    g_flipped_motion_srv_tex[b] = flipped_motion;
                    out.motion_srv = g_flipped_motion_srv[b];
                }
                committed = static_cast<bool>(out.motion_srv);
            }
        }
        if (!committed)
            return false;
    }

    if (!out.depth_scratch || !out.depth_scratch_srv || !out.depth_scratch_uav ||
        !out.scratch || !out.scratch_srv || !out.scratch_uav)
    {
        auto create_scratch = [dev, w, h](DXGI_FORMAT fmt,
                                          ComPtr<ID3D11Texture2D> &out_tex,
                                          ComPtr<ID3D11ShaderResourceView> &out_srv,
                                          ComPtr<ID3D11UnorderedAccessView> &out_uav) -> bool
        {
            D3D11_TEXTURE2D_DESC td {};
            td.Width = w;
            td.Height = h;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = fmt;
            td.SampleDesc.Count = 1;
            td.SampleDesc.Quality = 0;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, out_tex.GetAddressOf())) || !out_tex)
                return false;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
            sd.Format = fmt;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MostDetailedMip = 0;
            sd.Texture2D.MipLevels = 1;
            if (FAILED(dev->CreateShaderResourceView(out_tex.Get(), &sd, out_srv.GetAddressOf())) ||
                !out_srv)
                return false;
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud {};
            ud.Format = fmt;
            ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            return SUCCEEDED(dev->CreateUnorderedAccessView(out_tex.Get(), &ud,
                                                            out_uav.GetAddressOf())) &&
                   static_cast<bool>(out_uav);
        };

        if (!create_scratch(DXGI_FORMAT_R32_FLOAT, locals.new_d_tex,
                            locals.new_d_srv, locals.new_d_uav) ||
            !create_scratch(DXGI_FORMAT_R16G16_FLOAT, locals.new_m_tex,
                            locals.new_m_srv, locals.new_m_uav))
        {
            latch_fail();
            return false;
        }
        bool committed = false;
        {
            std::lock_guard<std::mutex> lock(g_flip_mutex);
            if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
                can_commit_locked())
            {
                if (g_dilate_depth_scratch_d11 && g_dilate_depth_scratch_srv &&
                    g_dilate_depth_scratch_uav && g_dilate_scratch_d11 &&
                    g_dilate_scratch_srv && g_dilate_scratch_uav &&
                    g_dilate_scratch_w == w && g_dilate_scratch_h == h)
                {
                    out.depth_scratch = g_dilate_depth_scratch_d11;
                    out.depth_scratch_srv = g_dilate_depth_scratch_srv;
                    out.depth_scratch_uav = g_dilate_depth_scratch_uav;
                    out.scratch = g_dilate_scratch_d11;
                    out.scratch_srv = g_dilate_scratch_srv;
                    out.scratch_uav = g_dilate_scratch_uav;
                }
                else
                {
                    locals.old_depth_scratch.Attach(g_dilate_depth_scratch_d11.Detach());
                    locals.old_depth_scratch_srv.Attach(g_dilate_depth_scratch_srv.Detach());
                    locals.old_depth_scratch_uav.Attach(g_dilate_depth_scratch_uav.Detach());
                    locals.old_scratch.Attach(g_dilate_scratch_d11.Detach());
                    locals.old_scratch_srv.Attach(g_dilate_scratch_srv.Detach());
                    locals.old_scratch_uav.Attach(g_dilate_scratch_uav.Detach());
                    g_dilate_depth_scratch_d11.Attach(locals.new_d_tex.Detach());
                    g_dilate_depth_scratch_srv.Attach(locals.new_d_srv.Detach());
                    g_dilate_depth_scratch_uav.Attach(locals.new_d_uav.Detach());
                    g_dilate_scratch_d11.Attach(locals.new_m_tex.Detach());
                    g_dilate_scratch_srv.Attach(locals.new_m_srv.Detach());
                    g_dilate_scratch_uav.Attach(locals.new_m_uav.Detach());
                    g_dilate_scratch_w = w;
                    g_dilate_scratch_h = h;
                    out.depth_scratch = g_dilate_depth_scratch_d11;
                    out.depth_scratch_srv = g_dilate_depth_scratch_srv;
                    out.depth_scratch_uav = g_dilate_depth_scratch_uav;
                    out.scratch = g_dilate_scratch_d11;
                    out.scratch_srv = g_dilate_scratch_srv;
                    out.scratch_uav = g_dilate_scratch_uav;
                }
                committed = static_cast<bool>(out.depth_scratch && out.depth_scratch_srv &&
                                              out.depth_scratch_uav && out.scratch &&
                                              out.scratch_srv && out.scratch_uav);
            }
        }
        if (!committed)
            return false;
    }

    return true;
}

// 2026-12-29（§43 3a）：独立 raw_motion SRV 4 槽 LRU 缓存。
// 2027-01-02（CO-TRANS-OUTLINE-MV-01）：扩展为三态 DilateFuseKind，显式拒绝 Legacy；
// Vel3a 与 TransOutlineMv 共享缓存槽，但 SRV 创建失败仅锁存调用方自身熔断标志。
bool ensure_dilate_raw_motion_srv(ID3D11Device *dev, ID3D11Texture2D *raw_motion,
                                  std::uint32_t w, std::uint32_t h,
                                  DilateFuseKind kind,
                                  ComPtr<ID3D11ShaderResourceView> &out_srv) noexcept
{
    switch (kind)
    {
    case DilateFuseKind::Vel3a:
    case DilateFuseKind::TransOutlineMv:
        break;
    case DilateFuseKind::Legacy:
    default:
        return false;
    }

    if (dev == nullptr || raw_motion == nullptr || w == 0u || h == 0u)
        return false;
    if (g_exiting.load(std::memory_order_acquire))
        return false;

    auto can_commit_locked = [kind]() noexcept -> bool
    {
        if (kind == DilateFuseKind::Vel3a)
            return !g_dilate_3a_hlsl_compile_failed && !g_dilate_3a_dev_failed;
        if (kind == DilateFuseKind::TransOutlineMv)
            return !g_trans_outline_mv_hlsl_compile_failed && !g_trans_outline_mv_dev_failed;
        return false;
    };
    auto latch_fail = [dev, kind]() noexcept
    {
        if (kind == DilateFuseKind::Vel3a)
        {
            latch_dilate_3a_dev_failed(dev);
            log_dilate_3a_failure_limited();
        }
        else if (kind == DilateFuseKind::TransOutlineMv)
        {
            latch_trans_outline_mv_dev_failed(dev);
            log_trans_outline_mv_failure_limited();
        }
    };

    D3D11_TEXTURE2D_DESC md {};
    raw_motion->GetDesc(&md);
    const std::uint32_t srv_fmt_u32 =
        dilate_raw_motion_srv_format(static_cast<std::uint32_t>(md.Format));
    if (md.Width != w || md.Height != h || md.MipLevels != 1u || md.ArraySize != 1u ||
        md.SampleDesc.Count != 1u || (md.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0u ||
        srv_fmt_u32 == 0u)
        return false;

    const DXGI_FORMAT srv_fmt = static_cast<DXGI_FORMAT>(srv_fmt_u32);
    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        if (g_exiting.load(std::memory_order_acquire) || g_flip_device != dev ||
            !can_commit_locked())
            return false;
        for (int i = 0; i < 4; ++i)
        {
            if (g_dilate_raw_motion_srvs[i].tex.Get() == raw_motion &&
                g_dilate_raw_motion_srvs[i].srv_fmt == srv_fmt &&
                g_dilate_raw_motion_srvs[i].srv)
            {
                g_dilate_raw_motion_srvs[i].tick = ++g_dilate_raw_tick;
                out_srv = g_dilate_raw_motion_srvs[i].srv;
                return true;
            }
        }
    }

    struct RawSrvLocals
    {
        ComPtr<ID3D11ShaderResourceView> new_srv;
        ComPtr<ID3D11Texture2D> old_tex;
        ComPtr<ID3D11ShaderResourceView> old_srv;

        ~RawSrvLocals() noexcept
        {
            if (g_exiting.load(std::memory_order_acquire))
            {
                (void)new_srv.Detach();
                (void)old_tex.Detach();
                (void)old_srv.Detach();
            }
        }
    } locals;

    D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
    sd.Format = srv_fmt;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MostDetailedMip = 0;
    sd.Texture2D.MipLevels = 1;
    if (FAILED(dev->CreateShaderResourceView(raw_motion, &sd, locals.new_srv.GetAddressOf())) ||
        !locals.new_srv)
    {
        if (!g_exiting.load(std::memory_order_acquire))
            latch_fail();
        return false;
    }

    bool committed = false;
    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
            can_commit_locked())
        {
            DilateRawSrvSlot *evict = &g_dilate_raw_motion_srvs[0];
            for (int i = 0; i < 4; ++i)
            {
                if (g_dilate_raw_motion_srvs[i].tex.Get() == raw_motion &&
                    g_dilate_raw_motion_srvs[i].srv_fmt == srv_fmt)
                {
                    evict = &g_dilate_raw_motion_srvs[i];
                    break;
                }
                if (!g_dilate_raw_motion_srvs[i].tex)
                {
                    evict = &g_dilate_raw_motion_srvs[i];
                    break;
                }
                if (g_dilate_raw_motion_srvs[i].tick < evict->tick)
                    evict = &g_dilate_raw_motion_srvs[i];
            }
            locals.old_tex.Attach(evict->tex.Detach());
            locals.old_srv.Attach(evict->srv.Detach());
            evict->tex = raw_motion;
            evict->srv.Attach(locals.new_srv.Detach());
            evict->srv_fmt = srv_fmt;
            evict->tick = ++g_dilate_raw_tick;
            out_srv = evict->srv;
            committed = static_cast<bool>(out_srv);
        }
    }
    if (g_exiting.load(std::memory_order_acquire))
    {
        (void)out_srv.Detach();
        return false;
    }
    return committed;
}

// 2027-01-02（CO-TRANS-OUTLINE-MV-01）：冻结深度 SRV 4 槽 LRU 缓存。
// 经 ngx_depth_srv::depth_srv_format 映射；!mapped 时 fail-open 返回 false 且不锁存设备熔断。
bool ensure_trans_outline_frozen_depth_srv(ID3D11Device *dev, ID3D11Texture2D *frozen_depth,
                                           std::uint32_t w, std::uint32_t h,
                                           ComPtr<ID3D11ShaderResourceView> &out_srv) noexcept
{
    if (dev == nullptr || frozen_depth == nullptr || w == 0u || h == 0u)
        return false;
    if (g_exiting.load(std::memory_order_acquire))
        return false;

    D3D11_TEXTURE2D_DESC fd {};
    frozen_depth->GetDesc(&fd);
    if (fd.Width != w || fd.Height != h || fd.MipLevels != 1u || fd.ArraySize != 1u ||
        fd.SampleDesc.Count != 1u || (fd.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0u)
        return false;

    bool mapped = false;
    const DXGI_FORMAT srv_fmt = ngx_depth_srv::depth_srv_format(fd.Format, &mapped);
    if (!mapped)
        return false;

    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        if (g_exiting.load(std::memory_order_acquire) || g_flip_device != dev ||
            g_trans_outline_mv_hlsl_compile_failed || g_trans_outline_mv_dev_failed)
            return false;
        for (int i = 0; i < 4; ++i)
        {
            if (g_trans_outline_frozen_depth_srvs[i].tex.Get() == frozen_depth &&
                g_trans_outline_frozen_depth_srvs[i].srv_fmt == srv_fmt &&
                g_trans_outline_frozen_depth_srvs[i].srv)
            {
                g_trans_outline_frozen_depth_srvs[i].tick = ++g_trans_outline_frozen_tick;
                out_srv = g_trans_outline_frozen_depth_srvs[i].srv;
                return true;
            }
        }
    }

    struct FrozenSrvLocals
    {
        ComPtr<ID3D11ShaderResourceView> new_srv;
        ComPtr<ID3D11Texture2D> old_tex;
        ComPtr<ID3D11ShaderResourceView> old_srv;

        ~FrozenSrvLocals() noexcept
        {
            if (g_exiting.load(std::memory_order_acquire))
            {
                (void)new_srv.Detach();
                (void)old_tex.Detach();
                (void)old_srv.Detach();
            }
        }
    } locals;

    D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
    sd.Format = srv_fmt;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MostDetailedMip = 0;
    sd.Texture2D.MipLevels = 1;
    if (FAILED(dev->CreateShaderResourceView(frozen_depth, &sd, locals.new_srv.GetAddressOf())) ||
        !locals.new_srv)
    {
        if (!g_exiting.load(std::memory_order_acquire))
        {
            latch_trans_outline_mv_dev_failed(dev);
            log_trans_outline_mv_failure_limited();
        }
        return false;
    }

    bool committed = false;
    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
            !g_trans_outline_mv_hlsl_compile_failed && !g_trans_outline_mv_dev_failed)
        {
            TransOutlineFrozenSrvSlot *evict = &g_trans_outline_frozen_depth_srvs[0];
            for (int i = 0; i < 4; ++i)
            {
                if (g_trans_outline_frozen_depth_srvs[i].tex.Get() == frozen_depth &&
                    g_trans_outline_frozen_depth_srvs[i].srv_fmt == srv_fmt)
                {
                    evict = &g_trans_outline_frozen_depth_srvs[i];
                    break;
                }
                if (!g_trans_outline_frozen_depth_srvs[i].tex)
                {
                    evict = &g_trans_outline_frozen_depth_srvs[i];
                    break;
                }
                if (g_trans_outline_frozen_depth_srvs[i].tick < evict->tick)
                    evict = &g_trans_outline_frozen_depth_srvs[i];
            }
            locals.old_tex.Attach(evict->tex.Detach());
            locals.old_srv.Attach(evict->srv.Detach());
            evict->tex = frozen_depth;
            evict->srv.Attach(locals.new_srv.Detach());
            evict->srv_fmt = srv_fmt;
            evict->tick = ++g_trans_outline_frozen_tick;
            out_srv = evict->srv;
            committed = static_cast<bool>(out_srv);
        }
    }
    if (g_exiting.load(std::memory_order_acquire))
    {
        (void)out_srv.Detach();
        return false;
    }
    return committed;
}

// 2027-01-02（CO-TRANS-OUTLINE-MV-01）：零 CB 计算管线守卫，仅保存/恢复 CS + 类实例 + t0..t3 + u0。
class TransOutlineMvCsStateGuard
{
public:
    TransOutlineMvCsStateGuard() noexcept = default;
    ~TransOutlineMvCsStateGuard() noexcept { restore(); }
    TransOutlineMvCsStateGuard(const TransOutlineMvCsStateGuard &) = delete;
    TransOutlineMvCsStateGuard &operator=(const TransOutlineMvCsStateGuard &) = delete;

    bool save(ID3D11DeviceContext *ctx) noexcept
    {
        if (ctx == nullptr || ctx_ != nullptr)
            return false;
        if (g_exiting.load(std::memory_order_acquire))
            return false;
        ctx_ = ctx;
        prev_inst_count_ = D3D11_SHADER_MAX_INTERFACES;
        ctx_->CSGetShader(orig_cs_.GetAddressOf(), prev_inst_, &prev_inst_count_);
        ctx_->CSGetShaderResources(0u, 4u, orig_srvs_);
        ctx_->CSGetUnorderedAccessViews(0u, 1u, orig_uav_.GetAddressOf());
        if (prev_inst_count_ > D3D11_SHADER_MAX_INTERFACES)
        {
            if (g_exiting.load(std::memory_order_acquire))
            {
                (void)orig_cs_.Detach();
                for (UINT i = 0u; i < 4u; ++i)
                    orig_srvs_[i] = nullptr;
                (void)orig_uav_.Detach();
                for (UINT i = 0u; i < D3D11_SHADER_MAX_INTERFACES; ++i)
                    prev_inst_[i] = nullptr;
            }
            else
            {
                for (UINT i = 0u; i < D3D11_SHADER_MAX_INTERFACES; ++i)
                {
                    if (prev_inst_[i] != nullptr)
                    {
                        prev_inst_[i]->Release();
                        prev_inst_[i] = nullptr;
                    }
                }
                for (UINT i = 0u; i < 4u; ++i)
                {
                    if (orig_srvs_[i] != nullptr)
                    {
                        orig_srvs_[i]->Release();
                        orig_srvs_[i] = nullptr;
                    }
                }
                orig_cs_.Reset();
                orig_uav_.Reset();
            }
            prev_inst_count_ = 0u;
            ctx_ = nullptr;
            return false;
        }
        return true;
    }

    void restore() noexcept
    {
        if (ctx_ == nullptr)
            return;
        if (g_exiting.load(std::memory_order_acquire))
        {
            (void)orig_cs_.Detach();
            for (UINT i = 0u; i < 4u; ++i)
                orig_srvs_[i] = nullptr;
            (void)orig_uav_.Detach();
            for (UINT i = 0u; i < prev_inst_count_ && i < D3D11_SHADER_MAX_INTERFACES; ++i)
                prev_inst_[i] = nullptr;
            prev_inst_count_ = 0u;
            ctx_ = nullptr;
            return;
        }
        ID3D11UnorderedAccessView *null_uav = nullptr;
        ctx_->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
        ID3D11ShaderResourceView *null_srvs[4] = { nullptr, nullptr, nullptr, nullptr };
        ctx_->CSSetShaderResources(0u, 4u, null_srvs);
        UINT keep = static_cast<UINT>(-1);
        ctx_->CSSetShaderResources(0u, 4u, orig_srvs_);
        ID3D11UnorderedAccessView *uav0 = orig_uav_.Get();
        ctx_->CSSetUnorderedAccessViews(0u, 1u, &uav0, &keep);
        ctx_->CSSetShader(orig_cs_.Get(), prev_inst_, prev_inst_count_);
        for (UINT i = 0u; i < 4u; ++i)
        {
            if (orig_srvs_[i] != nullptr)
            {
                orig_srvs_[i]->Release();
                orig_srvs_[i] = nullptr;
            }
        }
        for (UINT i = 0u; i < prev_inst_count_ && i < D3D11_SHADER_MAX_INTERFACES; ++i)
        {
            if (prev_inst_[i] != nullptr)
            {
                prev_inst_[i]->Release();
                prev_inst_[i] = nullptr;
            }
        }
        prev_inst_count_ = 0u;
        orig_uav_.Reset();
        orig_cs_.Reset();
        ctx_ = nullptr;
    }

private:
    ID3D11DeviceContext *ctx_ = nullptr;
    ComPtr<ID3D11ComputeShader> orig_cs_;
    ID3D11ClassInstance *prev_inst_[D3D11_SHADER_MAX_INTERFACES] {};
    UINT prev_inst_count_ = 0u;
    ID3D11ShaderResourceView *orig_srvs_[4] {};
    ComPtr<ID3D11UnorderedAccessView> orig_uav_;
};

// 2027-01-02（CO-TRANS-OUTLINE-MV-01）：单 pass 修复半透明布料描边背景 MV；
// 仅改写 DLSS-G 翻转 motion，不触碰 raw_motion.b、SR 或 XeFG。
bool dispatch_repair_trans_outline_mv(ID3D11DeviceContext *ctx, ID3D11Device *dev,
                                      ID3D11Texture2D *flipped_depth,
                                      ID3D11Texture2D *flipped_motion,
                                      ID3D11Texture2D *raw_motion,
                                      ID3D11Texture2D *frozen_depth,
                                      std::uint32_t w, std::uint32_t h,
                                      std::uint64_t epoch, std::uint32_t bank) noexcept
{
    if (g_xefg_native_mode.load(std::memory_order_acquire))
        return false;
    if (ctx == nullptr || dev == nullptr || flipped_depth == nullptr ||
        flipped_motion == nullptr || raw_motion == nullptr || frozen_depth == nullptr ||
        frozen_depth == flipped_depth || w == 0u || h == 0u)
        return false;
    if (g_exiting.load(std::memory_order_acquire))
        return false;
    const std::uint32_t b = bank & 1u;

    struct TransOutlineLocals
    {
        ComPtr<ID3D11ComputeShader> local_cs;
        ComPtr<ID3D11ComputeShader> new_cs;
        ComPtr<ID3D11ShaderResourceView> local_raw_motion_srv;
        ComPtr<ID3D11ShaderResourceView> local_frozen_depth_srv;
        DilateSharedResources shared;

        ~TransOutlineLocals() noexcept
        {
            if (g_exiting.load(std::memory_order_acquire))
            {
                (void)local_cs.Detach();
                (void)new_cs.Detach();
                (void)local_raw_motion_srv.Detach();
                (void)local_frozen_depth_srv.Detach();
            }
        }
    } locals;

    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        if (g_exiting.load(std::memory_order_acquire))
            return false;
        if (g_flip_device != dev || g_flipped_depth_d11[b].Get() != flipped_depth ||
            g_flipped_motion_d11[b].Get() != flipped_motion ||
            g_flipped_epoch[b] != epoch || g_flipped_w[b] != w || g_flipped_h[b] != h)
            return false;
        if (g_trans_outline_mv_hlsl_compile_failed || g_trans_outline_mv_dev_failed)
            return false;
        locals.local_cs = g_trans_outline_mv_cs;
    }

    if (!ensure_dilate_raw_motion_srv(dev, raw_motion, w, h,
                                      DilateFuseKind::TransOutlineMv,
                                      locals.local_raw_motion_srv))
        return false;
    if (!ensure_trans_outline_frozen_depth_srv(dev, frozen_depth, w, h,
                                               locals.local_frozen_depth_srv))
        return false;

    if (!locals.local_cs)
    {
        const CsCompileResult rc =
            compile_cs_hlsl(dev, kRepairTransOutlineMvHlsl,
                            sizeof(kRepairTransOutlineMvHlsl) - 1,
                            "ngx_dlssg_repair_trans_outline_mv", locals.new_cs);
        if (rc != CsCompileResult::Ok || !locals.new_cs)
        {
            if (rc == CsCompileResult::CompileFailed)
            {
                {
                    std::lock_guard<std::mutex> lock(g_flip_mutex);
                    if (g_flip_device == dev)
                        g_trans_outline_mv_hlsl_compile_failed = true;
                }
                NGX_DLSSG_LOG_ONCE(1, dlssg_trans_outline_mv_shader_failed,
                                   std::string("ngx_dlssg trans_outline_mv_shader_failed rc=") +
                                       std::to_string(static_cast<int>(rc)));
            }
            else if (!g_exiting.load(std::memory_order_acquire))
            {
                latch_trans_outline_mv_dev_failed(dev);
                log_trans_outline_mv_failure_limited();
            }
            return false;
        }
        bool committed = false;
        {
            std::lock_guard<std::mutex> lock(g_flip_mutex);
            if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
                !g_trans_outline_mv_hlsl_compile_failed && !g_trans_outline_mv_dev_failed)
            {
                if (!g_trans_outline_mv_cs)
                    g_trans_outline_mv_cs.Attach(locals.new_cs.Detach());
                locals.local_cs = g_trans_outline_mv_cs;
                committed = static_cast<bool>(locals.local_cs);
            }
        }
        if (!committed)
            return false;
    }

    if (!ensure_dilate_shared_inputs_and_scratch(dev, flipped_depth, flipped_motion,
                                                 w, h, b, DilateFuseKind::TransOutlineMv,
                                                 locals.shared))
        return false;

    if (g_exiting.load(std::memory_order_acquire))
        return false;

    TransOutlineMvCsStateGuard guard;
    if (!guard.save(ctx))
    {
        if (g_exiting.load(std::memory_order_acquire))
            return false;
        latch_trans_outline_mv_dev_failed(dev);
        log_trans_outline_mv_failure_limited();
        return false;
    }

    ID3D11ShaderResourceView *srvs[4] = {
        locals.shared.depth_srv.Get(),
        locals.shared.motion_srv.Get(),
        locals.local_raw_motion_srv.Get(),
        locals.local_frozen_depth_srv.Get()
    };
    ID3D11UnorderedAccessView *uav0 = locals.shared.scratch_uav.Get();
    UINT keep = static_cast<UINT>(-1);
    ctx->CSSetShader(locals.local_cs.Get(), nullptr, 0u);
    ctx->CSSetShaderResources(0u, 4u, srvs);
    ctx->CSSetUnorderedAccessViews(0u, 1u, &uav0, &keep);
    ctx->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);

    ID3D11UnorderedAccessView *null_uav = nullptr;
    ctx->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
    ID3D11ShaderResourceView *null_srvs[4] = { nullptr, nullptr, nullptr, nullptr };
    ctx->CSSetShaderResources(0u, 4u, null_srvs);

    if (g_exiting.load(std::memory_order_acquire))
        return false;

    ctx->CopyResource(flipped_motion, locals.shared.scratch.Get());
    guard.restore();

    NGX_DLSSG_LOG_ONCE(3, dlssg_trans_outline_mv_active,
                       std::string("ngx_dlssg trans_outline_mv_active w=") +
                           std::to_string(w) + " h=" + std::to_string(h) +
                           " r=" + std::to_string(kTransOutlineMvRepairRadius));
    return true;
}

// 2026-12-29（§43 3c）：固定 3b-rev2 选点与遮挡阻断逻辑，仅新增选点后相对显示像素速度各向同性宽度门控。
// 继续复用 g_dilate_mv_3a_* 既有槽位名以最小化 diff，保留全部熔断隔离、3-SRV 状态守卫、
// 解绑后再检查 g_exiting 再 CopyResource 回写、退出期仅 Detach 与失败回退旧两遍 auto 不变式。
bool dispatch_dilate_mv_vel_3c(ID3D11DeviceContext *ctx, ID3D11Device *dev,
                               ID3D11Texture2D *flipped_depth,
                               ID3D11Texture2D *flipped_motion,
                               ID3D11Texture2D *raw_motion,
                               std::uint32_t w, std::uint32_t h,
                               std::uint64_t epoch, std::uint32_t bank,
                               std::uint32_t radius,
                               std::uint32_t display_w, std::uint32_t display_h,
                               float mvec_scale_x, float mvec_scale_y) noexcept
{
    if (radius == 0u || radius > kMaxDilateMvRadius || ctx == nullptr || dev == nullptr ||
        flipped_depth == nullptr || flipped_motion == nullptr || raw_motion == nullptr ||
        w == 0u || h == 0u)
        return false;
    if (g_exiting.load(std::memory_order_acquire))
        return false;
    const std::uint32_t b = bank & 1u;

    struct Dilate3aLocals
    {
        ComPtr<ID3D11ComputeShader> local_cs;
        ComPtr<ID3D11Buffer> local_cb;
        ComPtr<ID3D11ShaderResourceView> local_raw_motion_srv;
        ComPtr<ID3D11ComputeShader> new_cs;
        ComPtr<ID3D11Buffer> new_cb;
        ComPtr<ID3D11ComputeShader> ready_cs;
        DilateSharedResources shared;

        ~Dilate3aLocals() noexcept
        {
            if (g_exiting.load(std::memory_order_acquire))
            {
                (void)local_cs.Detach();
                (void)local_cb.Detach();
                (void)local_raw_motion_srv.Detach();
                (void)new_cs.Detach();
                (void)new_cb.Detach();
                (void)ready_cs.Detach();
            }
        }
    } locals;

    bool used_spec = false;
    bool need_spec_compile = false;
    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        if (g_exiting.load(std::memory_order_acquire))
            return false;
        if (g_flip_device != dev || g_flipped_depth_d11[b].Get() != flipped_depth ||
            g_flipped_motion_d11[b].Get() != flipped_motion ||
            g_flipped_epoch[b] != epoch || g_flipped_w[b] != w || g_flipped_h[b] != h)
            return false;
        if (g_dilate_3a_hlsl_compile_failed || g_dilate_3a_dev_failed)
            return false;
        // 2027-01-01（DLSS-G 3c 固定半径特化）：锁内仅查 1..8 槽缓存/失败标志，编译严禁持锁。
        // 锁内只允许对空 ComPtr 做 AddRef；非空 locals.local_cs 的覆盖与旧引用 Release 必须留在锁外。
        if (radius >= 1u && radius <= kDilate3cSpecMaxRadius)
        {
            const std::uint32_t spec_slot = dilate_3c_spec_slot_index(radius);
            if (spec_slot < kDilate3cSpecMaxRadius &&
                !g_dilate_3c_spec_compile_failed[spec_slot] &&
                !g_dilate_3c_spec_dev_failed[spec_slot])
            {
                if (g_dilate_mv_3c_spec_cs[spec_slot])
                {
                    locals.local_cs = g_dilate_mv_3c_spec_cs[spec_slot];
                    used_spec = true;
                }
                else
                {
                    need_spec_compile = true;
                }
            }
        }
        if (!locals.local_cs)
            locals.local_cs = g_dilate_mv_3a_cs;
        locals.local_cb = g_dilate_mv_3a_cb;
    }

    if (!ensure_dilate_raw_motion_srv(dev, raw_motion, w, h, DilateFuseKind::Vel3a,
                                      locals.local_raw_motion_srv))
        return false;

    if (need_spec_compile)
    {
        const std::uint32_t spec_slot = dilate_3c_spec_slot_index(radius);
        char radius_str[4] {};
        std::snprintf(radius_str, sizeof(radius_str), "%u", radius);
        D3D_SHADER_MACRO macros[2] = {
            { "DILATE_FIXED_R", radius_str },
            { nullptr, nullptr }
        };
        const CsCompileResult spec_rc =
            compile_cs_hlsl(dev, kDilateMvVel3cSpecHlsl, sizeof(kDilateMvVel3cSpecHlsl) - 1,
                            "ngx_dlssg_dilate_mv_3c_spec", locals.new_cs, macros);
        if (spec_rc == CsCompileResult::Ok && locals.new_cs)
        {
            bool spec_committed = false;
            {
                std::lock_guard<std::mutex> lock(g_flip_mutex);
                if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
                    !g_dilate_3a_hlsl_compile_failed && !g_dilate_3a_dev_failed &&
                    !g_dilate_3c_spec_compile_failed[spec_slot] &&
                    !g_dilate_3c_spec_dev_failed[spec_slot])
                {
                    if (!g_dilate_mv_3c_spec_cs[spec_slot])
                        g_dilate_mv_3c_spec_cs[spec_slot].Attach(locals.new_cs.Detach());
                    locals.ready_cs = g_dilate_mv_3c_spec_cs[spec_slot];
                    spec_committed = static_cast<bool>(locals.ready_cs);
                }
            }
            if (!spec_committed)
                return false;
            // 锁外覆盖 locals.local_cs（旧 legacy 引用 Release 不在 g_flip_mutex 内）。
            locals.local_cs = locals.ready_cs;
            used_spec = true;
        }
        else
        {
            // 2027-01-01（DLSS-G 3c 固定半径特化）：特殊失败仅熔断本槽，绝不污染 g_dilate_3a_*，
            // 随后自动落入下方 if (!locals.local_cs) 走原 kDilateMvVel3cHlsl（fail-open）。
            if (spec_rc == CsCompileResult::CompileFailed)
            {
                {
                    std::lock_guard<std::mutex> lock(g_flip_mutex);
                    if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire))
                        g_dilate_3c_spec_compile_failed[spec_slot] = true;
                }
            }
            else
            {
                std::lock_guard<std::mutex> lock(g_flip_mutex);
                if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire))
                    g_dilate_3c_spec_dev_failed[spec_slot] = true;
            }
            NGX_DLSSG_LOG_ONCE(2, dlssg_dilate_mv_3c_spec_fallback, [&]() -> std::string
            {
                char buf[96] {};
                std::snprintf(buf, sizeof(buf),
                              "ngx_dlssg dilate_mv_3c_spec_fallback r=%u rc=%d",
                              radius, static_cast<int>(spec_rc));
                return std::string(buf);
            }());
        }
    }

    if (!locals.local_cs)
    {
        const CsCompileResult rc =
            compile_cs_hlsl(dev, kDilateMvVel3cHlsl, sizeof(kDilateMvVel3cHlsl) - 1,
                            "ngx_dlssg_dilate_mv_3c", locals.new_cs);
        if (rc != CsCompileResult::Ok || !locals.new_cs)
        {
            if (rc == CsCompileResult::CompileFailed)
            {
                {
                    std::lock_guard<std::mutex> lock(g_flip_mutex);
                    if (g_flip_device == dev)
                        g_dilate_3a_hlsl_compile_failed = true;
                }
                NGX_DLSSG_LOG_ONCE(1, dlssg_dilate_mv_3c_shader_failed,
                                   std::string("ngx_dlssg dilate_mv_3c_shader_failed rc=") +
                                       std::to_string(static_cast<int>(rc)));
            }
            else if (!g_exiting.load(std::memory_order_acquire))
            {
                latch_dilate_3a_dev_failed(dev);
                log_dilate_3a_failure_limited();
            }
            return false;
        }
        bool committed = false;
        {
            std::lock_guard<std::mutex> lock(g_flip_mutex);
            if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
                !g_dilate_3a_hlsl_compile_failed && !g_dilate_3a_dev_failed)
            {
                if (!g_dilate_mv_3a_cs)
                    g_dilate_mv_3a_cs.Attach(locals.new_cs.Detach());
                locals.local_cs = g_dilate_mv_3a_cs;
                committed = static_cast<bool>(locals.local_cs);
            }
        }
        if (!committed)
            return false;
    }

    // 2026-12-29（§43 3c）：严格 48 B（3 × 16 B 寄存器），与 kDilateMvVel3cHlsl 对齐。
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
    static_assert(offsetof(Dilate3cCbData, min_rel_jump) == 4u,
                  "Dilate3cCbData::min_rel_jump offset");
    static_assert(offsetof(Dilate3cCbData, slope_margin) == 8u,
                  "Dilate3cCbData::slope_margin offset");
    static_assert(offsetof(Dilate3cCbData, dist_wx2) == 12u, "Dilate3cCbData::dist_wx2 offset");
    static_assert(offsetof(Dilate3cCbData, dist_wy2) == 16u, "Dilate3cCbData::dist_wy2 offset");
    static_assert(offsetof(Dilate3cCbData, static_rel_jump) == 20u,
                  "Dilate3cCbData::static_rel_jump offset");
    static_assert(offsetof(Dilate3cCbData, mv_to_disp_x) == 24u,
                  "Dilate3cCbData::mv_to_disp_x offset");
    static_assert(offsetof(Dilate3cCbData, mv_to_disp_y) == 28u,
                  "Dilate3cCbData::mv_to_disp_y offset");
    static_assert(offsetof(Dilate3cCbData, display_w) == 32u, "Dilate3cCbData::display_w offset");
    static_assert(offsetof(Dilate3cCbData, display_h) == 36u, "Dilate3cCbData::display_h offset");
    static_assert(offsetof(Dilate3cCbData, vel_deadzone_px) == 40u,
                  "Dilate3cCbData::vel_deadzone_px offset");
    static_assert(offsetof(Dilate3cCbData, vel_half_scale) == 44u,
                  "Dilate3cCbData::vel_half_scale offset");

    const DilateDisplayDistWeights weights =
        compute_dilate_display_dist_weights(w, h, display_w, display_h);
    const float mv_to_disp_x = mvec_scale_x * static_cast<float>(display_w);
    const float mv_to_disp_y = mvec_scale_y * static_cast<float>(display_h);
    const Dilate3cCbData cb_data {
        static_cast<int>(radius),
        kDilate3aDefaultMinRelJump,
        kDilate3aDefaultSlopeMargin,
        weights.wx2,
        weights.wy2,
        kDilate3bDefaultStaticRelJump,
        mv_to_disp_x,
        mv_to_disp_y,
        display_w,
        display_h,
        kDilate3cDefaultVelDeadzonePx,
        kDilate3cDefaultVelHalfScale
    };

    if (!locals.local_cb)
    {
        D3D11_BUFFER_DESC bd {};
        bd.ByteWidth = static_cast<UINT>(sizeof(Dilate3cCbData));
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA init {};
        init.pSysMem = &cb_data;
        if (FAILED(dev->CreateBuffer(&bd, &init, locals.new_cb.GetAddressOf())) || !locals.new_cb)
        {
            if (!g_exiting.load(std::memory_order_acquire))
            {
                latch_dilate_3a_dev_failed(dev);
                log_dilate_3a_failure_limited();
            }
            return false;
        }
        bool committed = false;
        {
            std::lock_guard<std::mutex> lock(g_flip_mutex);
            if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
                !g_dilate_3a_hlsl_compile_failed && !g_dilate_3a_dev_failed)
            {
                if (!g_dilate_mv_3a_cb)
                    g_dilate_mv_3a_cb.Attach(locals.new_cb.Detach());
                locals.local_cb = g_dilate_mv_3a_cb;
                committed = static_cast<bool>(locals.local_cb);
            }
        }
        if (!committed)
            return false;
    }

    if (!ensure_dilate_shared_inputs_and_scratch(dev, flipped_depth, flipped_motion,
                                                 w, h, b, DilateFuseKind::Vel3a, locals.shared))
        return false;

    if (g_exiting.load(std::memory_order_acquire))
        return false;

    ctx->UpdateSubresource(locals.local_cb.Get(), 0u, nullptr, &cb_data, 0u, 0u);

    DilateMvCsStateGuard guard;
    if (!guard.save(ctx))
    {
        if (g_exiting.load(std::memory_order_acquire))
            return false;
        latch_dilate_3a_dev_failed(dev);
        log_dilate_3a_failure_limited();
        return false;
    }

    const UINT gx = (w + 7u) / 8u;
    const UINT gy = (h + 7u) / 8u;
    ID3D11Buffer *cb0 = locals.local_cb.Get();
    UINT keep[2] = { static_cast<UINT>(-1), static_cast<UINT>(-1) };
    ID3D11ShaderResourceView *srvs[3] = {
        locals.shared.depth_srv.Get(),
        locals.shared.motion_srv.Get(),
        locals.local_raw_motion_srv.Get()
    };
    ID3D11UnorderedAccessView *uavs[2] = {
        locals.shared.scratch_uav.Get(),
        locals.shared.depth_scratch_uav.Get()
    };

    ctx->CSSetShader(locals.local_cs.Get(), nullptr, 0);
    ctx->CSSetConstantBuffers(0u, 1u, &cb0);
    ctx->CSSetShaderResources(0u, 3u, srvs);
    ctx->CSSetUnorderedAccessViews(0u, 2u, uavs, keep);
    ctx->Dispatch(gx, gy, 1u);

    // 显式解绑全部 UAV(2)/SRV(3)/CB(1)，再执行 CopyResource 回写同一对共享纹理。
    ID3D11UnorderedAccessView *null_uavs[2] = { nullptr, nullptr };
    ctx->CSSetUnorderedAccessViews(0u, 2u, null_uavs, nullptr);
    ID3D11ShaderResourceView *null_srvs[3] = { nullptr, nullptr, nullptr };
    ctx->CSSetShaderResources(0u, 3u, null_srvs);
    ID3D11Buffer *null_cb = nullptr;
    ctx->CSSetConstantBuffers(0u, 1u, &null_cb);

    if (g_exiting.load(std::memory_order_acquire))
        return false;

    ctx->CopyResource(flipped_depth, locals.shared.depth_scratch.Get());
    ctx->CopyResource(flipped_motion, locals.shared.scratch.Get());
    guard.restore();

    // 2026-12-29（§43 3c）：移入 LOG_ONCE 表达式内，避免每帧无条件执行 snprintf 格式化（AGENTS.md §三 #9）。
    NGX_DLSSG_LOG_ONCE(3, dlssg_mv_dilate_active_3c, [&]() -> std::string
    {
        char mvscale_buf[64] {};
        std::snprintf(mvscale_buf, sizeof(mvscale_buf), "%.4g,%.4g",
                      static_cast<double>(mvec_scale_x), static_cast<double>(mvec_scale_y));
        return std::string("ngx_dlssg mv_dilate_active mode=auto radius=") +
               std::to_string(radius) +
               " sl_dilated=1 w=" + std::to_string(w) + " h=" + std::to_string(h) +
               " dw=" + std::to_string(display_w) +
               " dh=" + std::to_string(display_h) +
               " mvscale=" + mvscale_buf +
               " algo=vel3c spec=" + std::string(used_spec ? "1" : "0");
    }());
    return true;
}

bool dispatch_dilate_mv(ID3D11DeviceContext *ctx, ID3D11Device *dev,
                        ID3D11Texture2D *flipped_depth,
                        ID3D11Texture2D *flipped_motion,
                        ID3D11UnorderedAccessView *flipped_depth_uav,
                        ID3D11UnorderedAccessView *flipped_motion_uav,
                        std::uint32_t w, std::uint32_t h,
                        std::uint64_t epoch, std::uint32_t bank,
                        std::uint32_t radius,
                        DilateMvMode mode,
                        ID3D11Texture2D *raw_motion = nullptr,
                        std::uint32_t display_w = 0u,
                        std::uint32_t display_h = 0u,
                        float mvec_scale_x = 0.0f,
                        float mvec_scale_y = 0.0f) noexcept
{
    if (radius == 0u || radius > kMaxDilateMvRadius || ctx == nullptr || dev == nullptr ||
        flipped_depth == nullptr || flipped_motion == nullptr ||
        flipped_depth_uav == nullptr || flipped_motion_uav == nullptr ||
        w == 0u || h == 0u)
        return false;
    if (g_exiting.load(std::memory_order_acquire))
        return false;
    const std::uint32_t b = bank & 1u;

    // 2026-12-29（§43 3c）：身份校验通过后、检查旧两遍熔断之前，Auto 优先尝试 3c 速度自适应膨胀。
    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        if (g_exiting.load(std::memory_order_acquire))
            return false;
        if (g_flip_device != dev || g_flipped_depth_d11[b].Get() != flipped_depth ||
            g_flipped_motion_d11[b].Get() != flipped_motion ||
            g_flipped_depth_uav[b].Get() != flipped_depth_uav ||
            g_flipped_motion_uav[b].Get() != flipped_motion_uav ||
            g_flipped_epoch[b] != epoch || g_flipped_w[b] != w || g_flipped_h[b] != h)
            return false;
    }

    if (mode == DilateMvMode::Auto && raw_motion != nullptr)
    {
        if (dispatch_dilate_mv_vel_3c(ctx, dev, flipped_depth, flipped_motion,
                                      raw_motion, w, h, epoch, b, radius,
                                      display_w, display_h,
                                      mvec_scale_x, mvec_scale_y))
            return true;
        if (g_exiting.load(std::memory_order_acquire))
            return false;
    }

    // 退出期遵循 loader-lock 纪律：所有本函数拥有的 ComPtr 统一由 RAII 守卫在退出期仅 Detach 不 Release。
    struct DilateDispatchLocals
    {
        ComPtr<ID3D11ComputeShader> local_h_cs;
        ComPtr<ID3D11ComputeShader> local_v_cs;
        ComPtr<ID3D11Buffer> local_cb;
        ComPtr<ID3D11Buffer> new_cb;
        DilateSharedResources shared;

        ~DilateDispatchLocals() noexcept
        {
            if (g_exiting.load(std::memory_order_acquire))
            {
                (void)local_h_cs.Detach();
                (void)local_v_cs.Detach();
                (void)local_cb.Detach();
                (void)new_cb.Detach();
            }
        }
    } locals;
    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        if (g_exiting.load(std::memory_order_acquire))
            return false;
        if (g_flip_device != dev || g_flipped_depth_d11[b].Get() != flipped_depth ||
            g_flipped_motion_d11[b].Get() != flipped_motion ||
            g_flipped_depth_uav[b].Get() != flipped_depth_uav ||
            g_flipped_motion_uav[b].Get() != flipped_motion_uav ||
            g_flipped_epoch[b] != epoch || g_flipped_w[b] != w || g_flipped_h[b] != h)
            return false;
        if (g_dilate_hlsl_compile_failed || g_dilate_dev_failed)
            return false;
        locals.local_h_cs = g_dilate_mv_h_cs;
        locals.local_v_cs = g_dilate_mv_v_cs;
        locals.local_cb = g_dilate_mv_cb;
    }

    auto ensure_cs = [dev](const char *src, std::size_t src_len, const char *name,
                           ComPtr<ID3D11ComputeShader> &slot,
                           ComPtr<ID3D11ComputeShader> &local_out) -> bool
    {
        if (local_out)
            return true;
        struct LocalCsGuard
        {
            ComPtr<ID3D11ComputeShader> cs;
            ~LocalCsGuard() noexcept
            {
                if (g_exiting.load(std::memory_order_acquire))
                    (void)cs.Detach();
            }
        } new_cs;
        const CsCompileResult rc = compile_cs_hlsl(dev, src, src_len, name, new_cs.cs);
        if (rc != CsCompileResult::Ok || !new_cs.cs)
        {
            if (rc == CsCompileResult::CompileFailed)
            {
                {
                    std::lock_guard<std::mutex> lock(g_flip_mutex);
                    if (g_flip_device == dev)
                        g_dilate_hlsl_compile_failed = true;
                }
                NGX_DLSSG_LOG_ONCE(1, dlssg_dilate_mv_shader_failed,
                                   std::string("ngx_dlssg dilate_mv_shader_failed rc=") +
                                       std::to_string(static_cast<int>(rc)));
            }
            else
            {
                latch_dilate_dev_failed(dev);
                log_dilate_failure_limited();
            }
            return false;
        }
        bool committed = false;
        {
            std::lock_guard<std::mutex> lock(g_flip_mutex);
            if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
                !g_dilate_hlsl_compile_failed && !g_dilate_dev_failed)
            {
                if (!slot)
                    slot.Attach(new_cs.cs.Detach());
                local_out = slot;
                committed = static_cast<bool>(local_out);
            }
        }
        return committed;
    };

    if (!ensure_cs(kDilateMvHorizHlsl, sizeof(kDilateMvHorizHlsl) - 1,
                   "ngx_dlssg_dilate_mv_h", g_dilate_mv_h_cs, locals.local_h_cs) ||
        !ensure_cs(kDilateMvVertHlsl, sizeof(kDilateMvVertHlsl) - 1,
                   "ngx_dlssg_dilate_mv_v", g_dilate_mv_v_cs, locals.local_v_cs))
        return false;

    struct DilateCbData
    {
        int radius;
        int pad0;
        int pad1;
        int pad2;
    };
    const DilateCbData cb_data { static_cast<int>(radius), 0, 0, 0 };

    if (!locals.local_cb)
    {
        D3D11_BUFFER_DESC bd {};
        bd.ByteWidth = static_cast<UINT>(sizeof(DilateCbData));
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA init {};
        init.pSysMem = &cb_data;
        if (FAILED(dev->CreateBuffer(&bd, &init, locals.new_cb.GetAddressOf())) || !locals.new_cb)
        {
            latch_dilate_dev_failed(dev);
            log_dilate_failure_limited();
            return false;
        }
        bool committed = false;
        {
            std::lock_guard<std::mutex> lock(g_flip_mutex);
            if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
                !g_dilate_hlsl_compile_failed && !g_dilate_dev_failed)
            {
                if (!g_dilate_mv_cb)
                    g_dilate_mv_cb.Attach(locals.new_cb.Detach());
                locals.local_cb = g_dilate_mv_cb;
                committed = static_cast<bool>(locals.local_cb);
            }
        }
        if (!committed)
            return false;
    }

    if (!ensure_dilate_shared_inputs_and_scratch(dev, flipped_depth, flipped_motion,
                                                 w, h, b, DilateFuseKind::Legacy, locals.shared))
        return false;

    if (g_exiting.load(std::memory_order_acquire))
        return false;

    ctx->UpdateSubresource(locals.local_cb.Get(), 0u, nullptr, &cb_data, 0u, 0u);

    DilateMvCsStateGuard guard;
    if (!guard.save(ctx))
    {
        if (g_exiting.load(std::memory_order_acquire))
            return false;
        latch_dilate_dev_failed(dev);
        log_dilate_failure_limited();
        return false;
    }

    const UINT gx = (w + 7u) / 8u;
    const UINT gy = (h + 7u) / 8u;
    ID3D11Buffer *cb0 = locals.local_cb.Get();
    UINT keep[2] = { static_cast<UINT>(-1), static_cast<UINT>(-1) };

    // Pass 1：水平膨胀 (flipped_depth, flipped_motion) -> (mv_scratch, depth_scratch)
    ID3D11ShaderResourceView *srvs_h[2] = {
        locals.shared.depth_srv.Get(),
        locals.shared.motion_srv.Get()
    };
    ID3D11UnorderedAccessView *uavs_h[2] = {
        locals.shared.scratch_uav.Get(),
        locals.shared.depth_scratch_uav.Get()
    };
    ctx->CSSetShader(locals.local_h_cs.Get(), nullptr, 0);
    ctx->CSSetConstantBuffers(0u, 1u, &cb0);
    ctx->CSSetShaderResources(0u, 2u, srvs_h);
    ctx->CSSetUnorderedAccessViews(0u, 2u, uavs_h, keep);
    ctx->Dispatch(gx, gy, 1u);

    // 显式解绑 Pass 1 全部 UAV/SRV，防止 scratch 与 flipped_motion 在 Pass 2 触发资源冲突。
    ID3D11UnorderedAccessView *null_uavs[2] = { nullptr, nullptr };
    ctx->CSSetUnorderedAccessViews(0u, 2u, null_uavs, nullptr);
    ID3D11ShaderResourceView *null_srvs[2] = { nullptr, nullptr };
    ctx->CSSetShaderResources(0u, 2u, null_srvs);

    // Pass 2：垂直膨胀 (depth_scratch, mv_scratch) -> (flipped_motion_uav, flipped_depth_uav)
    ID3D11ShaderResourceView *srvs_v[2] = {
        locals.shared.depth_scratch_srv.Get(),
        locals.shared.scratch_srv.Get()
    };
    ID3D11UnorderedAccessView *uavs_v[2] = {
        flipped_motion_uav,
        flipped_depth_uav
    };
    ctx->CSSetShader(locals.local_v_cs.Get(), nullptr, 0);
    ctx->CSSetShaderResources(0u, 2u, srvs_v);
    ctx->CSSetUnorderedAccessViews(0u, 2u, uavs_v, keep);
    ctx->Dispatch(gx, gy, 1u);

    NGX_DLSSG_LOG_ONCE(3, dlssg_mv_dilate_active_legacy,
                       std::string("ngx_dlssg mv_dilate_active mode=") +
                           (mode == DilateMvMode::Auto ? "auto" : "manual") +
                           " radius=" + std::to_string(radius) +
                           " sl_dilated=1 w=" + std::to_string(w) + " h=" + std::to_string(h) +
                           " algo=legacy");
    return true;
}

// 2026-12-23（DLSS-G 无深度半透明布料/丝带前景深度补全，方向 A）：
// 失败日志限频（前 4 次 + 每 256 次）。
void log_cloth_failure_limited() noexcept
{
    static std::atomic<std::uint32_t> s_cloth_fail_count { 0 };
    const std::uint32_t n = s_cloth_fail_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 4u || (n % 256u) == 0u)
        log_msg(2, "ngx_dlssg cloth_depth_repair_failed");
}

// 2026-12-23（DLSS-G 无深度半透明布料/丝带前景深度补全，方向 A）：仅在设备仍匹配时置位熔断。
void latch_cloth_dev_failed(ID3D11Device *dev) noexcept
{
    std::lock_guard<std::mutex> lock(g_flip_mutex);
    if (g_flip_device == dev)
        g_cloth_dev_failed = true;
}

// 2026-12-23（DLSS-G 无深度半透明布料/丝带前景深度补全，方向 A）：
// 2026-12-25：扩展为保存/恢复 t0..t3 四槽 SRV 与 u0..u1 两槽 UAV（逐槽 GetAddressOf 取址），
// 以支持拆分后的种子深度纹理 t3、Pass 0 双 UAV (u0..u1) 及融合 Final Pass。
// 退出期只 Detach 不 Release；save() 失败时不触碰任何绑定。
class ClothDepthCsStateGuard
{
public:
    ClothDepthCsStateGuard() = default;
    ClothDepthCsStateGuard(const ClothDepthCsStateGuard &) = delete;
    ClothDepthCsStateGuard &operator=(const ClothDepthCsStateGuard &) = delete;
    ~ClothDepthCsStateGuard() noexcept { restore(); }

    bool save(ID3D11DeviceContext *ctx) noexcept
    {
        if (ctx == nullptr || ctx_ != nullptr)
            return false;
        if (g_exiting.load(std::memory_order_acquire))
            return false;
        ctx_ = ctx;
        prev_inst_count_ = D3D11_SHADER_MAX_INTERFACES;
        ctx_->CSGetShader(orig_cs_.GetAddressOf(), prev_inst_, &prev_inst_count_);
        for (UINT i = 0; i < 4u; ++i)
            ctx_->CSGetShaderResources(i, 1u, orig_srv_[i].GetAddressOf());
        for (UINT i = 0; i < 2u; ++i)
            ctx_->CSGetUnorderedAccessViews(i, 1u, orig_uav_[i].GetAddressOf());
        ctx_->CSGetConstantBuffers(0u, 1u, orig_cb_.GetAddressOf());
        if (prev_inst_count_ > D3D11_SHADER_MAX_INTERFACES)
        {
            if (g_exiting.load(std::memory_order_acquire))
            {
                (void)orig_cs_.Detach();
                for (UINT i = 0; i < 4u; ++i)
                    (void)orig_srv_[i].Detach();
                for (UINT i = 0; i < 2u; ++i)
                    (void)orig_uav_[i].Detach();
                (void)orig_cb_.Detach();
                for (UINT i = 0; i < D3D11_SHADER_MAX_INTERFACES; ++i)
                    prev_inst_[i] = nullptr;
            }
            else
            {
                for (UINT i = 0; i < D3D11_SHADER_MAX_INTERFACES; ++i)
                {
                    if (prev_inst_[i] != nullptr)
                    {
                        prev_inst_[i]->Release();
                        prev_inst_[i] = nullptr;
                    }
                }
                orig_cs_.Reset();
                for (UINT i = 0; i < 4u; ++i)
                    orig_srv_[i].Reset();
                for (UINT i = 0; i < 2u; ++i)
                    orig_uav_[i].Reset();
                orig_cb_.Reset();
            }
            prev_inst_count_ = 0;
            ctx_ = nullptr;
            return false;
        }
        return true;
    }

    void restore() noexcept
    {
        if (ctx_ == nullptr)
            return;
        if (g_exiting.load(std::memory_order_acquire))
        {
            (void)orig_cs_.Detach();
            for (UINT i = 0; i < 4u; ++i)
                (void)orig_srv_[i].Detach();
            for (UINT i = 0; i < 2u; ++i)
                (void)orig_uav_[i].Detach();
            (void)orig_cb_.Detach();
            for (UINT i = 0; i < prev_inst_count_ && i < D3D11_SHADER_MAX_INTERFACES; ++i)
                prev_inst_[i] = nullptr;
            prev_inst_count_ = 0;
            ctx_ = nullptr;
            return;
        }
        ID3D11UnorderedAccessView *null_uavs[2] = { nullptr, nullptr };
        ctx_->CSSetUnorderedAccessViews(0u, 2u, null_uavs, nullptr);
        ID3D11ShaderResourceView *null_srvs[4] = { nullptr, nullptr, nullptr, nullptr };
        ctx_->CSSetShaderResources(0u, 4u, null_srvs);
        ID3D11Buffer *null_cb = nullptr;
        ctx_->CSSetConstantBuffers(0u, 1u, &null_cb);
        UINT keep[2] = { static_cast<UINT>(-1), static_cast<UINT>(-1) };
        ID3D11Buffer *cb0 = orig_cb_.Get();
        ctx_->CSSetConstantBuffers(0u, 1u, &cb0);
        ID3D11ShaderResourceView *srv0[4] = { orig_srv_[0].Get(), orig_srv_[1].Get(),
                                              orig_srv_[2].Get(), orig_srv_[3].Get() };
        ctx_->CSSetShaderResources(0u, 4u, srv0);
        ID3D11UnorderedAccessView *uav0[2] = { orig_uav_[0].Get(), orig_uav_[1].Get() };
        ctx_->CSSetUnorderedAccessViews(0u, 2u, uav0, keep);
        ctx_->CSSetShader(orig_cs_.Get(), prev_inst_, prev_inst_count_);
        for (UINT i = 0; i < prev_inst_count_ && i < D3D11_SHADER_MAX_INTERFACES; ++i)
        {
            if (prev_inst_[i] != nullptr)
            {
                prev_inst_[i]->Release();
                prev_inst_[i] = nullptr;
            }
        }
        prev_inst_count_ = 0;
        orig_cb_.Reset();
        for (UINT i = 0; i < 4u; ++i)
            orig_srv_[i].Reset();
        for (UINT i = 0; i < 2u; ++i)
            orig_uav_[i].Reset();
        orig_cs_.Reset();
        ctx_ = nullptr;
    }

private:
    ID3D11DeviceContext *ctx_ = nullptr;
    ComPtr<ID3D11ComputeShader> orig_cs_;
    ID3D11ClassInstance *prev_inst_[D3D11_SHADER_MAX_INTERFACES] {};
    UINT prev_inst_count_ = 0;
    ComPtr<ID3D11ShaderResourceView> orig_srv_[4];
    ComPtr<ID3D11UnorderedAccessView> orig_uav_[2];
    ComPtr<ID3D11Buffer> orig_cb_;
};

// 2026-12-23（DLSS-G 无深度半透明布料/丝带前景深度补全，方向 A）：
// 复用 g_flipped_depth_srv 缓存（与 dispatch_dequant_mv 共用同一翻转深度 SRV 槽位）。
// 退出期（g_exiting）不提交且只 Detach 不 Release，避免 D3D 退出死锁。
bool ensure_cloth_flipped_depth_srv(ID3D11Device *dev, ID3D11Texture2D *flipped_depth,
                                    std::uint32_t bank,
                                    ComPtr<ID3D11ShaderResourceView> &out_srv)
{
    if (g_exiting.load(std::memory_order_acquire))
        return false;
    const std::uint32_t b = bank & 1u;
    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        if (g_flip_device == dev && g_flipped_depth_d11[b].Get() == flipped_depth &&
            g_flipped_depth_srv[b] && g_flipped_depth_srv_tex[b].Get() == flipped_depth)
        {
            out_srv = g_flipped_depth_srv[b];
            return true;
        }
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
    sd.Format = DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MostDetailedMip = 0;
    sd.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> new_srv;
    if (FAILED(dev->CreateShaderResourceView(flipped_depth, &sd, new_srv.GetAddressOf())) ||
        !new_srv)
    {
        if (g_exiting.load(std::memory_order_acquire))
            return false;
        latch_cloth_dev_failed(dev);
        log_cloth_failure_limited();
        return false;
    }
    ComPtr<ID3D11ShaderResourceView> old_srv;
    ComPtr<ID3D11Texture2D> old_tex;
    bool committed = false;
    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
            g_flipped_depth_d11[b].Get() == flipped_depth)
        {
            if (g_flipped_depth_srv[b] && g_flipped_depth_srv_tex[b].Get() == flipped_depth)
            {
                out_srv = g_flipped_depth_srv[b];
            }
            else
            {
                old_srv.Attach(g_flipped_depth_srv[b].Detach());
                old_tex.Attach(g_flipped_depth_srv_tex[b].Detach());
                g_flipped_depth_srv[b].Attach(new_srv.Detach());
                g_flipped_depth_srv_tex[b] = flipped_depth;
                out_srv = g_flipped_depth_srv[b];
            }
            committed = static_cast<bool>(out_srv);
        }
    }
    if (g_exiting.load(std::memory_order_acquire))
    {
        (void)old_srv.Detach();
        (void)old_tex.Detach();
        (void)new_srv.Detach();
        (void)out_srv.Detach();
        return false;
    }
    return committed;
}

// 2026-12-23（DLSS-G 无深度半透明布料/丝带前景深度补全，方向 A）：
// 原生游戏纹理 4 槽 LRU SRV 缓存（持纹理强引用防 ABA）；创建在锁外，淘汰旧对象锁外释放。
// 退出期（g_exiting）不提交且只 Detach 不 Release，避免 D3D 退出死锁。
bool ensure_cloth_raw_srv(ID3D11Device *dev, ClothRawSrvSlot slots[4],
                          ID3D11Texture2D *tex, DXGI_FORMAT srv_fmt,
                          ComPtr<ID3D11ShaderResourceView> &out_srv)
{
    if (dev == nullptr || tex == nullptr || srv_fmt == DXGI_FORMAT_UNKNOWN ||
        g_exiting.load(std::memory_order_acquire))
        return false;
    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        if (g_flip_device != dev)
            return false;
        for (int i = 0; i < 4; ++i)
        {
            if (slots[i].tex.Get() == tex && slots[i].srv_fmt == srv_fmt)
            {
                slots[i].tick = ++g_cloth_raw_tick;
                out_srv = slots[i].srv;
                return static_cast<bool>(out_srv);
            }
        }
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
    sd.Format = srv_fmt;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MostDetailedMip = 0;
    sd.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> new_srv;
    if (FAILED(dev->CreateShaderResourceView(tex, &sd, new_srv.GetAddressOf())) || !new_srv)
    {
        if (g_exiting.load(std::memory_order_acquire))
            return false;
        latch_cloth_dev_failed(dev);
        log_cloth_failure_limited();
        return false;
    }
    ClothRawSrvSlot old;
    bool committed = false;
    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire))
        {
            ClothRawSrvSlot *evict = &slots[0];
            for (int i = 0; i < 4; ++i)
            {
                if (slots[i].tex.Get() == tex && slots[i].srv_fmt == srv_fmt)
                {
                    evict = &slots[i];
                    break;
                }
                if (!slots[i].tex)
                {
                    evict = &slots[i];
                    break;
                }
                if (slots[i].tick < evict->tick)
                    evict = &slots[i];
            }
            old.tex.Attach(evict->tex.Detach());
            old.srv.Attach(evict->srv.Detach());
            old.srv_fmt = evict->srv_fmt;
            evict->tex = tex;
            evict->srv.Attach(new_srv.Detach());
            evict->srv_fmt = srv_fmt;
            evict->tick = ++g_cloth_raw_tick;
            out_srv = evict->srv;
            committed = true;
        }
    }
    if (g_exiting.load(std::memory_order_acquire))
    {
        (void)old.tex.Detach();
        (void)old.srv.Detach();
        (void)new_srv.Detach();
        (void)out_srv.Detach();
        return false;
    }
    return committed;
}

// 2026-12-23（DLSS-G 无深度半透明布料/丝带前景深度补全，方向 A）：
// 对已翻转深度做 1/4 分辨率 Jump-Flooding 前景深度扩散并回写无深度丝带/裙摆像素。
// 2026-12-25：支持可选尾部参数将 Final Pass 与静态世界去量化融合为单次 [32,8,1] 4px/thread
// Dispatch；融合资源编译/创建失败时仅置位自身熔断并回退独立 [32,8,1] kClothDepthApplyHlsl，
// *out_dequant_done 保持 false 由外层兜底调用原 dispatch_dequant_mv()。
// 锁纪律：g_flip_mutex 内只做身份复核、缓存命中与局部 ComPtr 复制；编译/COM 创建/
// UpdateSubresource/CSSet*/Dispatch/Release 全部在锁外。任意失败 fail-open 返回 false。
bool dispatch_cloth_depth_repair(ID3D11DeviceContext *ctx, ID3D11Device *dev,
                                 ID3D11Texture2D *flipped_depth,
                                 ID3D11UnorderedAccessView *flipped_depth_uav,
                                 ID3D11Texture2D *raw_depth, ID3D11Texture2D *raw_motion,
                                 std::uint32_t w, std::uint32_t h, std::uint64_t epoch,
                                 std::uint32_t bank,
                                 ID3D11Texture2D *flipped_motion = nullptr,
                                 ID3D11UnorderedAccessView *flipped_motion_uav = nullptr,
                                 const ConstantsData *dequant_cd = nullptr,
                                 bool *out_dequant_done = nullptr) noexcept
{
    if (out_dequant_done != nullptr)
        *out_dequant_done = false;
    if (ctx == nullptr || dev == nullptr || flipped_depth == nullptr ||
        flipped_depth_uav == nullptr || raw_depth == nullptr || raw_motion == nullptr ||
        w == 0u || h == 0u)
        return false;
    if (g_exiting.load(std::memory_order_acquire))
        return false;
    const std::uint32_t b = bank & 1u;

    const ClothDepthRepairParams params = compute_cloth_depth_repair_params(w, h);
    const ClothApplyDispatchGroups seed_groups =
        compute_cloth_seed_dispatch_groups(params.quarter_w, params.quarter_h);
    const ClothApplyDispatchGroups jfa_groups =
        compute_cloth_jfa_dispatch_groups(params.quarter_w, params.quarter_h);
    const ClothApplyDispatchGroups apply_groups = compute_cloth_apply_dispatch_groups(w, h);
    if (!params.valid || !seed_groups.valid || !jfa_groups.valid || !apply_groups.valid)
        return false;

    // 原始纹理格式/尺寸校验：不匹配仅跳过本次（可能处于格式切换过渡帧），不锁存。
    D3D11_TEXTURE2D_DESC dd {};
    D3D11_TEXTURE2D_DESC md {};
    raw_depth->GetDesc(&dd);
    raw_motion->GetDesc(&md);
    const bool depth_fmt_ok =
        dd.Format == DXGI_FORMAT_R32G8X24_TYPELESS ||
        dd.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
        dd.Format == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS ||
        dd.Format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
    const bool motion_fmt_ok =
        md.Format == DXGI_FORMAT_R10G10B10A2_TYPELESS ||
        md.Format == DXGI_FORMAT_R10G10B10A2_UNORM ||
        md.Format == DXGI_FORMAT_R16G16B16A16_UNORM;
    if (!depth_fmt_ok || !motion_fmt_ok)
    {
        if (dd.Width == w && dd.Height == h && md.Width == w && md.Height == h)
        {
            NGX_DLSSG_LOG_ONCE(2, dlssg_cloth_depth_format_unsupported,
                               std::string("ngx_dlssg cloth_depth_format_unsupported depth_fmt=") +
                                   std::to_string(static_cast<int>(dd.Format)) +
                                   " motion_fmt=" + std::to_string(static_cast<int>(md.Format)));
        }
        return false;
    }
    if (dd.Width != w || dd.Height != h ||
        md.Width != w || md.Height != h || dd.MipLevels != 1 || dd.ArraySize != 1 ||
        dd.SampleDesc.Count != 1 || md.MipLevels != 1 || md.ArraySize != 1 ||
        md.SampleDesc.Count != 1 || (dd.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0 ||
        (md.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0)
        return false;

    const bool want_fuse_input =
        flipped_motion != nullptr && flipped_motion_uav != nullptr && dequant_cd != nullptr;
    bool can_fuse = false;

    ComPtr<ID3D11ComputeShader> local_seed;
    ComPtr<ID3D11ComputeShader> local_jfa;
    ComPtr<ID3D11ComputeShader> local_jfa_8421;
    ComPtr<ID3D11ComputeShader> local_apply;
    ComPtr<ID3D11Buffer> local_cb;
    ComPtr<ID3D11Buffer> local_jfa_step_cbs[6];
    ComPtr<ID3D11ShaderResourceView> local_jfa_srv[2];
    ComPtr<ID3D11UnorderedAccessView> local_jfa_uav[2];
    ComPtr<ID3D11ShaderResourceView> local_seed_depth_srv;
    ComPtr<ID3D11UnorderedAccessView> local_seed_depth_uav;
    ComPtr<ID3D11ShaderResourceView> local_flip_depth_srv;
    ComPtr<ID3D11ShaderResourceView> local_stencil_srv;
    ComPtr<ID3D11ShaderResourceView> local_motion_srv;
    ComPtr<ID3D11ComputeShader> local_apply_dequant_cs;
    ComPtr<ID3D11Buffer> local_apply_dequant_cb;
    bool try_jfa_8421 = false;
    bool need_step_cbs = false;
    auto detach_cached_locals = [&]() noexcept
    {
        (void)local_seed.Detach();
        (void)local_jfa.Detach();
        (void)local_jfa_8421.Detach();
        (void)local_apply.Detach();
        (void)local_cb.Detach();
        for (int i = 0; i < 6; ++i)
            (void)local_jfa_step_cbs[i].Detach();
        for (int i = 0; i < 2; ++i)
        {
            (void)local_jfa_srv[i].Detach();
            (void)local_jfa_uav[i].Detach();
        }
        (void)local_seed_depth_srv.Detach();
        (void)local_seed_depth_uav.Detach();
        (void)local_flip_depth_srv.Detach();
        (void)local_stencil_srv.Detach();
        (void)local_motion_srv.Detach();
        (void)local_apply_dequant_cs.Detach();
        (void)local_apply_dequant_cb.Detach();
    };
    bool jfa_hit = false;
    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        if (g_exiting.load(std::memory_order_acquire))
            return false;
        if (g_flip_device != dev || g_flipped_depth_d11[b].Get() != flipped_depth ||
            g_flipped_depth_uav[b].Get() != flipped_depth_uav || g_flipped_epoch[b] != epoch ||
            g_flipped_w[b] != w || g_flipped_h[b] != h)
            return false;
        if (g_cloth_hlsl_compile_failed || g_cloth_dev_failed)
            return false;
        local_seed = g_cloth_seed_cs;
        local_jfa = g_cloth_jfa_cs;
        local_apply = g_cloth_apply_cs;
        local_cb = g_cloth_cb;
        for (int i = 0; i < 6; ++i)
        {
            local_jfa_step_cbs[i] = g_cloth_jfa_step_cbs[i];
            if (!local_jfa_step_cbs[i] && !g_cloth_jfa_step_cbs_dev_failed)
                need_step_cbs = true;
        }
        if (!g_cloth_jfa_8421_compile_failed && !g_cloth_jfa_8421_dev_failed)
        {
            try_jfa_8421 = true;
            local_jfa_8421 = g_cloth_jfa_8421_cs;
        }
        if (g_cloth_jfa_tex[0] && g_cloth_jfa_tex[1] && g_cloth_jfa_srv[0] &&
            g_cloth_jfa_srv[1] && g_cloth_jfa_uav[0] && g_cloth_jfa_uav[1] &&
            g_cloth_seed_depth_tex && g_cloth_seed_depth_srv && g_cloth_seed_depth_uav &&
            g_cloth_jfa_qw == params.quarter_w && g_cloth_jfa_qh == params.quarter_h &&
            g_cloth_jfa_epoch == epoch)
        {
            local_jfa_srv[0] = g_cloth_jfa_srv[0];
            local_jfa_srv[1] = g_cloth_jfa_srv[1];
            local_jfa_uav[0] = g_cloth_jfa_uav[0];
            local_jfa_uav[1] = g_cloth_jfa_uav[1];
            local_seed_depth_srv = g_cloth_seed_depth_srv;
            local_seed_depth_uav = g_cloth_seed_depth_uav;
            jfa_hit = true;
        }
        if (want_fuse_input && g_flipped_motion_d11[b].Get() == flipped_motion &&
            g_flipped_motion_uav[b].Get() == flipped_motion_uav &&
            !g_cloth_apply_dequant_compile_failed && !g_cloth_apply_dequant_dev_failed)
        {
            can_fuse = true;
            local_apply_dequant_cs = g_cloth_apply_dequant_cs;
            local_apply_dequant_cb = g_cloth_apply_dequant_cb;
        }
    }

    // 编译缺失的 CS（锁外）。
    if (!local_seed || !local_jfa || !local_apply)
    {
        ComPtr<ID3D11ComputeShader> new_seed;
        ComPtr<ID3D11ComputeShader> new_jfa;
        ComPtr<ID3D11ComputeShader> new_apply;
        const CsCompileResult rc_seed = compile_cs_hlsl(
            dev, kClothDepthSeedHlsl, sizeof(kClothDepthSeedHlsl) - 1,
            "ngx_dlssg_cloth_depth_seed", new_seed);
        const CsCompileResult rc_jfa =
            (rc_seed == CsCompileResult::Ok)
                ? compile_cs_hlsl(dev, kClothDepthJfaHlsl, sizeof(kClothDepthJfaHlsl) - 1,
                                  "ngx_dlssg_cloth_depth_jfa", new_jfa)
                : rc_seed;
        const CsCompileResult rc_apply =
            (rc_jfa == CsCompileResult::Ok)
                ? compile_cs_hlsl(dev, kClothDepthApplyHlsl, sizeof(kClothDepthApplyHlsl) - 1,
                                  "ngx_dlssg_cloth_depth_apply", new_apply)
                : rc_jfa;
        if (rc_seed != CsCompileResult::Ok || rc_jfa != CsCompileResult::Ok ||
            rc_apply != CsCompileResult::Ok)
        {
            if (g_exiting.load(std::memory_order_acquire))
            {
                (void)new_seed.Detach();
                (void)new_jfa.Detach();
                (void)new_apply.Detach();
                detach_cached_locals();
                return false;
            }
            if (rc_seed == CsCompileResult::CompileFailed ||
                rc_jfa == CsCompileResult::CompileFailed ||
                rc_apply == CsCompileResult::CompileFailed)
            {
                {
                    std::lock_guard<std::mutex> lock(g_flip_mutex);
                    if (g_flip_device == dev)
                        g_cloth_hlsl_compile_failed = true;
                }
                NGX_DLSSG_LOG_ONCE(1, dlssg_cloth_depth_shader_failed,
                                   std::string("ngx_dlssg cloth_depth_shader_failed"));
            }
            else
            {
                latch_cloth_dev_failed(dev);
                log_cloth_failure_limited();
            }
            return false;
        }
        bool committed = false;
        {
            std::lock_guard<std::mutex> lock(g_flip_mutex);
            if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
                !g_cloth_hlsl_compile_failed && !g_cloth_dev_failed)
            {
                if (!g_cloth_seed_cs)
                    g_cloth_seed_cs.Attach(new_seed.Detach());
                if (!g_cloth_jfa_cs)
                    g_cloth_jfa_cs.Attach(new_jfa.Detach());
                if (!g_cloth_apply_cs)
                    g_cloth_apply_cs.Attach(new_apply.Detach());
                local_seed = g_cloth_seed_cs;
                local_jfa = g_cloth_jfa_cs;
                local_apply = g_cloth_apply_cs;
                committed = local_seed && local_jfa && local_apply;
            }
        }
        if (g_exiting.load(std::memory_order_acquire))
        {
            (void)new_seed.Detach();
            (void)new_jfa.Detach();
            (void)new_apply.Detach();
            detach_cached_locals();
            return false;
        }
        if (!committed)
            return false;
    }

    // 常量缓冲（32 字节 = 8 个 uint32）。
    if (!local_cb)
    {
        D3D11_BUFFER_DESC bd {};
        bd.ByteWidth = 32u;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ComPtr<ID3D11Buffer> new_cb;
        if (FAILED(dev->CreateBuffer(&bd, nullptr, new_cb.GetAddressOf())) || !new_cb)
        {
            if (g_exiting.load(std::memory_order_acquire))
            {
                (void)new_cb.Detach();
                detach_cached_locals();
                return false;
            }
            latch_cloth_dev_failed(dev);
            log_cloth_failure_limited();
            return false;
        }
        bool committed = false;
        {
            std::lock_guard<std::mutex> lock(g_flip_mutex);
            if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
                !g_cloth_hlsl_compile_failed && !g_cloth_dev_failed)
            {
                if (!g_cloth_cb)
                    g_cloth_cb.Attach(new_cb.Detach());
                local_cb = g_cloth_cb;
                committed = static_cast<bool>(local_cb);
            }
        }
        if (g_exiting.load(std::memory_order_acquire))
        {
            (void)new_cb.Detach();
            detach_cached_locals();
            return false;
        }
        if (!committed)
            return false;
    }

    // 可选 JFA 8/4/2/1 LDS 融合 CS（锁外编译）：失败仅置位自身熔断并 fail-open 回退原逐拍循环。
    if (try_jfa_8421 && !local_jfa_8421)
    {
        ComPtr<ID3D11ComputeShader> new_jfa_8421;
        const CsCompileResult rc_8421 = compile_cs_hlsl(
            dev, kClothDepthJfa8421Hlsl, sizeof(kClothDepthJfa8421Hlsl) - 1,
            "ngx_dlssg_cloth_depth_jfa_8421", new_jfa_8421);
        if (rc_8421 != CsCompileResult::Ok || !new_jfa_8421)
        {
            if (g_exiting.load(std::memory_order_acquire))
            {
                (void)new_jfa_8421.Detach();
                detach_cached_locals();
                return false;
            }
            {
                std::lock_guard<std::mutex> lock(g_flip_mutex);
                if (g_flip_device == dev)
                {
                    if (rc_8421 == CsCompileResult::CompileFailed)
                        g_cloth_jfa_8421_compile_failed = true;
                    else
                        g_cloth_jfa_8421_dev_failed = true;
                }
            }
        }
        else
        {
            {
                std::lock_guard<std::mutex> lock(g_flip_mutex);
                if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
                    !g_cloth_jfa_8421_compile_failed && !g_cloth_jfa_8421_dev_failed)
                {
                    if (!g_cloth_jfa_8421_cs)
                        g_cloth_jfa_8421_cs.Attach(new_jfa_8421.Detach());
                    local_jfa_8421 = g_cloth_jfa_8421_cs;
                }
            }
            if (g_exiting.load(std::memory_order_acquire))
            {
                (void)new_jfa_8421.Detach();
                detach_cached_locals();
                return false;
            }
        }
    }

    // 预建 6 个 IMMUTABLE JFA 步长常量缓冲（1, 2, 4, 8, 16, 32），消除每步 UpdateSubresource；
    // 失败时 fail-open 回退动态 local_cb，不影响主流程。
    if (need_step_cbs)
    {
        ComPtr<ID3D11Buffer> new_step_cbs[6];
        bool any_created = false;
        bool any_failed = false;
        for (int i = 0; i < 6; ++i)
        {
            if (local_jfa_step_cbs[i])
                continue;
            const std::uint32_t init_data[8] = { 1u << i, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
            D3D11_BUFFER_DESC bd {};
            bd.ByteWidth = 32u;
            bd.Usage = D3D11_USAGE_IMMUTABLE;
            bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            D3D11_SUBRESOURCE_DATA init_sub {};
            init_sub.pSysMem = init_data;
            if (SUCCEEDED(dev->CreateBuffer(&bd, &init_sub, new_step_cbs[i].GetAddressOf())) &&
                new_step_cbs[i])
            {
                any_created = true;
            }
            else
            {
                any_failed = true;
            }
        }
        if (any_created || any_failed)
        {
            {
                std::lock_guard<std::mutex> lock(g_flip_mutex);
                if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
                    !g_cloth_hlsl_compile_failed && !g_cloth_dev_failed)
                {
                    for (int i = 0; i < 6; ++i)
                    {
                        if (!g_cloth_jfa_step_cbs[i] && new_step_cbs[i])
                            g_cloth_jfa_step_cbs[i].Attach(new_step_cbs[i].Detach());
                        if (g_cloth_jfa_step_cbs[i])
                            local_jfa_step_cbs[i] = g_cloth_jfa_step_cbs[i];
                    }
                    if (any_failed)
                        g_cloth_jfa_step_cbs_dev_failed = true;
                }
            }
            if (g_exiting.load(std::memory_order_acquire))
            {
                for (int i = 0; i < 6; ++i)
                    (void)new_step_cbs[i].Detach();
                detach_cached_locals();
                return false;
            }
        }
    }

    // 可选融合 CS（锁外编译）：失败仅置位自身熔断并回退独立 local_apply，不影响基础布料与去量化兜底。
    if (can_fuse && !local_apply_dequant_cs)
    {
        ComPtr<ID3D11ComputeShader> new_fused_cs;
        const CsCompileResult rc_fused = compile_cs_hlsl(
            dev, kClothApplyDequantMvHlsl, sizeof(kClothApplyDequantMvHlsl) - 1,
            "ngx_dlssg_cloth_apply_dequant_mv", new_fused_cs);
        if (rc_fused != CsCompileResult::Ok || !new_fused_cs)
        {
            if (g_exiting.load(std::memory_order_acquire))
            {
                (void)new_fused_cs.Detach();
                detach_cached_locals();
                return false;
            }
            if (rc_fused == CsCompileResult::CompileFailed)
            {
                {
                    std::lock_guard<std::mutex> lock(g_flip_mutex);
                    if (g_flip_device == dev)
                        g_cloth_apply_dequant_compile_failed = true;
                }
                NGX_DLSSG_LOG_ONCE(2, dlssg_cloth_apply_dequant_compile_fb,
                                   "ngx_dlssg cloth_apply_dequant_fallback reason=compile_failed");
            }
            else
            {
                {
                    std::lock_guard<std::mutex> lock(g_flip_mutex);
                    if (g_flip_device == dev)
                        g_cloth_apply_dequant_dev_failed = true;
                }
                NGX_DLSSG_LOG_ONCE(2, dlssg_cloth_apply_dequant_dev_fb,
                                   "ngx_dlssg cloth_apply_dequant_fallback reason=dev_failed");
            }
            can_fuse = false;
        }
        else
        {
            bool committed = false;
            {
                std::lock_guard<std::mutex> lock(g_flip_mutex);
                if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
                    !g_cloth_apply_dequant_compile_failed && !g_cloth_apply_dequant_dev_failed)
                {
                    if (!g_cloth_apply_dequant_cs)
                        g_cloth_apply_dequant_cs.Attach(new_fused_cs.Detach());
                    local_apply_dequant_cs = g_cloth_apply_dequant_cs;
                    committed = static_cast<bool>(local_apply_dequant_cs);
                }
            }
            if (g_exiting.load(std::memory_order_acquire))
            {
                (void)new_fused_cs.Detach();
                detach_cached_locals();
                return false;
            }
            if (!committed)
            {
                // 2026-12-25：并发切设备/失效导致未提交时不置位 dev_failed，仅本次回退。
                can_fuse = false;
            }
        }
    }

    // 可选融合 80 字节常量缓冲（独立于 32 字节 local_cb，锁外创建）。
    if (can_fuse && !local_apply_dequant_cb)
    {
        D3D11_BUFFER_DESC bd {};
        bd.ByteWidth = sizeof(ClothApplyDequantCb);
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ComPtr<ID3D11Buffer> new_fused_cb;
        if (FAILED(dev->CreateBuffer(&bd, nullptr, new_fused_cb.GetAddressOf())) || !new_fused_cb)
        {
            if (g_exiting.load(std::memory_order_acquire))
            {
                (void)new_fused_cb.Detach();
                detach_cached_locals();
                return false;
            }
            {
                std::lock_guard<std::mutex> lock(g_flip_mutex);
                if (g_flip_device == dev)
                    g_cloth_apply_dequant_dev_failed = true;
            }
            NGX_DLSSG_LOG_ONCE(2, dlssg_cloth_apply_dequant_cb_fb,
                               "ngx_dlssg cloth_apply_dequant_fallback reason=dev_failed");
            can_fuse = false;
        }
        else
        {
            bool committed = false;
            {
                std::lock_guard<std::mutex> lock(g_flip_mutex);
                if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
                    !g_cloth_apply_dequant_compile_failed && !g_cloth_apply_dequant_dev_failed)
                {
                    if (!g_cloth_apply_dequant_cb)
                        g_cloth_apply_dequant_cb.Attach(new_fused_cb.Detach());
                    local_apply_dequant_cb = g_cloth_apply_dequant_cb;
                    committed = static_cast<bool>(local_apply_dequant_cb);
                }
            }
            if (g_exiting.load(std::memory_order_acquire))
            {
                (void)new_fused_cb.Detach();
                detach_cached_locals();
                return false;
            }
            if (!committed)
            {
                // 2026-12-25：并发切设备/失效导致未提交时不置位 dev_failed，仅本次回退。
                can_fuse = false;
            }
        }
    }

    // 1/4 分辨率拆分缓存：ping-pong JFA 坐标纹理（R32_UINT）+ 只读种子深度纹理（R32_FLOAT），按 epoch/qw/qh 缓存。
    if (!jfa_hit)
    {
        auto create_jfa_tex = [dev, &params](DXGI_FORMAT fmt,
                                             ComPtr<ID3D11Texture2D> &tex,
                                             ComPtr<ID3D11ShaderResourceView> &srv,
                                             ComPtr<ID3D11UnorderedAccessView> &uav) -> bool
        {
            D3D11_TEXTURE2D_DESC td {};
            td.Width = params.quarter_w;
            td.Height = params.quarter_h;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = fmt;
            td.SampleDesc.Count = 1;
            td.SampleDesc.Quality = 0;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, tex.GetAddressOf())) || !tex)
                return false;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
            sd.Format = fmt;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MostDetailedMip = 0;
            sd.Texture2D.MipLevels = 1;
            if (FAILED(dev->CreateShaderResourceView(tex.Get(), &sd, srv.GetAddressOf())) || !srv)
                return false;
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud {};
            ud.Format = fmt;
            ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            if (FAILED(dev->CreateUnorderedAccessView(tex.Get(), &ud, uav.GetAddressOf())) || !uav)
                return false;
            return true;
        };
        ComPtr<ID3D11Texture2D> new_tex[2];
        ComPtr<ID3D11ShaderResourceView> new_srv[2];
        ComPtr<ID3D11UnorderedAccessView> new_uav[2];
        ComPtr<ID3D11Texture2D> new_seed_depth_tex;
        ComPtr<ID3D11ShaderResourceView> new_seed_depth_srv;
        ComPtr<ID3D11UnorderedAccessView> new_seed_depth_uav;
        if (!create_jfa_tex(DXGI_FORMAT_R32_UINT, new_tex[0], new_srv[0], new_uav[0]) ||
            !create_jfa_tex(DXGI_FORMAT_R32_UINT, new_tex[1], new_srv[1], new_uav[1]) ||
            !create_jfa_tex(DXGI_FORMAT_R32_FLOAT, new_seed_depth_tex, new_seed_depth_srv,
                            new_seed_depth_uav))
        {
            if (g_exiting.load(std::memory_order_acquire))
            {
                for (int i = 0; i < 2; ++i)
                {
                    (void)new_tex[i].Detach();
                    (void)new_srv[i].Detach();
                    (void)new_uav[i].Detach();
                }
                (void)new_seed_depth_tex.Detach();
                (void)new_seed_depth_srv.Detach();
                (void)new_seed_depth_uav.Detach();
                detach_cached_locals();
                return false;
            }
            latch_cloth_dev_failed(dev);
            log_cloth_failure_limited();
            return false;
        }
        ClothCacheDetached old_cloth;
        bool committed = false;
        {
            std::lock_guard<std::mutex> lock(g_flip_mutex);
            if (g_flip_device == dev && !g_exiting.load(std::memory_order_acquire) &&
                !g_cloth_hlsl_compile_failed && !g_cloth_dev_failed)
            {
                for (int i = 0; i < 2; ++i)
                {
                    old_cloth.jfa_tex[i].Attach(g_cloth_jfa_tex[i].Detach());
                    old_cloth.jfa_srv[i].Attach(g_cloth_jfa_srv[i].Detach());
                    old_cloth.jfa_uav[i].Attach(g_cloth_jfa_uav[i].Detach());
                    g_cloth_jfa_tex[i].Attach(new_tex[i].Detach());
                    g_cloth_jfa_srv[i].Attach(new_srv[i].Detach());
                    g_cloth_jfa_uav[i].Attach(new_uav[i].Detach());
                    local_jfa_srv[i] = g_cloth_jfa_srv[i];
                    local_jfa_uav[i] = g_cloth_jfa_uav[i];
                }
                old_cloth.seed_depth_tex.Attach(g_cloth_seed_depth_tex.Detach());
                old_cloth.seed_depth_srv.Attach(g_cloth_seed_depth_srv.Detach());
                old_cloth.seed_depth_uav.Attach(g_cloth_seed_depth_uav.Detach());
                g_cloth_seed_depth_tex.Attach(new_seed_depth_tex.Detach());
                g_cloth_seed_depth_srv.Attach(new_seed_depth_srv.Detach());
                g_cloth_seed_depth_uav.Attach(new_seed_depth_uav.Detach());
                local_seed_depth_srv = g_cloth_seed_depth_srv;
                local_seed_depth_uav = g_cloth_seed_depth_uav;
                g_cloth_jfa_qw = params.quarter_w;
                g_cloth_jfa_qh = params.quarter_h;
                g_cloth_jfa_epoch = epoch;
                committed = true;
            }
        }
        if (g_exiting.load(std::memory_order_acquire))
        {
            old_cloth.detach_all();
            for (int i = 0; i < 2; ++i)
            {
                (void)new_tex[i].Detach();
                (void)new_srv[i].Detach();
                (void)new_uav[i].Detach();
            }
            (void)new_seed_depth_tex.Detach();
            (void)new_seed_depth_srv.Detach();
            (void)new_seed_depth_uav.Detach();
            detach_cached_locals();
            return false;
        }
        if (!committed)
            return false;
    }

    // 翻转深度 SRV（复用去量化缓存）与原生 stencil/motion SRV。
    if (!ensure_cloth_flipped_depth_srv(dev, flipped_depth, b, local_flip_depth_srv))
    {
        if (g_exiting.load(std::memory_order_acquire))
            detach_cached_locals();
        return false;
    }
    if (!ensure_cloth_raw_srv(dev, g_cloth_stencil_srvs, raw_depth,
                              DXGI_FORMAT_X32_TYPELESS_G8X24_UINT, local_stencil_srv))
    {
        if (g_exiting.load(std::memory_order_acquire))
            detach_cached_locals();
        return false;
    }
    if (!ensure_cloth_raw_srv(dev, g_cloth_motion_srvs, raw_motion,
                              static_cast<DXGI_FORMAT>(
                                  mv_precision::resolved_r10_or_r16_srv_format(
                                      static_cast<std::uint32_t>(md.Format))),
                              local_motion_srv))
    {
        if (g_exiting.load(std::memory_order_acquire))
            detach_cached_locals();
        return false;
    }

    ClothDepthCsStateGuard guard;
    if (!guard.save(ctx))
    {
        if (g_exiting.load(std::memory_order_acquire))
        {
            detach_cached_locals();
            return false;
        }
        latch_cloth_dev_failed(dev);
        log_cloth_failure_limited();
        return false;
    }

    std::uint32_t cb_data[8] = { 0u, params.max_radius_cells_sq, 0u, 0u, 0u, 0u, 0u, 0u };
    ID3D11Buffer *cb0 = local_cb.Get();
    ID3D11UnorderedAccessView *null_uav = nullptr;
    ID3D11UnorderedAccessView *null_uavs2[2] = { nullptr, nullptr };
    ID3D11ShaderResourceView *null_srvs[4] = { nullptr, nullptr, nullptr, nullptr };
    UINT keep2[2] = { static_cast<UINT>(-1), static_cast<UINT>(-1) };

    // Pass 0：4×4 块内取不透明角色锚点最大 reverse-Z 深度，拆分写入 R32_UINT 坐标与 R32_FLOAT 深度。
    {
        ID3D11ShaderResourceView *srvs[3] = { local_flip_depth_srv.Get(),
                                              local_stencil_srv.Get(),
                                              local_motion_srv.Get() };
        ID3D11UnorderedAccessView *uavs[2] = { local_jfa_uav[0].Get(),
                                               local_seed_depth_uav.Get() };
        ctx->CSSetShader(local_seed.Get(), nullptr, 0);
        ctx->CSSetShaderResources(0u, 3u, srvs);
        ctx->CSSetUnorderedAccessViews(0u, 2u, uavs, keep2);
        ctx->Dispatch(seed_groups.gx, seed_groups.gy, 1u);
        ctx->CSSetUnorderedAccessViews(0u, 2u, null_uavs2, nullptr);
        ctx->CSSetShaderResources(0u, 3u, null_srvs);
    }

    // Pass 1..K：1/4 分辨率 Jump-Flooding 仅扩散 R32_UINT 坐标；
    // 末尾 4 步为 8/4/2/1 且 local_jfa_8421 就绪时合并为单次 groupshared LDS 派发（4K 6→3 / 1080p 5→2 派发）。
    const bool use_jfa_8421 = local_jfa_8421 != nullptr &&
        params.jfa_step_count >= 4u &&
        params.jfa_steps[params.jfa_step_count - 4u] == 8u &&
        params.jfa_steps[params.jfa_step_count - 3u] == 4u &&
        params.jfa_steps[params.jfa_step_count - 2u] == 2u &&
        params.jfa_steps[params.jfa_step_count - 1u] == 1u;
    const std::uint32_t single_step_count =
        use_jfa_8421 ? (params.jfa_step_count - 4u) : params.jfa_step_count;
    std::uint32_t cur_idx = 0u;
    if (single_step_count > 0u)
    {
        ctx->CSSetShader(local_jfa.Get(), nullptr, 0);
        for (std::uint32_t i = 0; i < single_step_count; ++i)
        {
            const std::uint32_t src = cur_idx;
            const std::uint32_t dst = cur_idx ^ 1u;
            const std::uint32_t step = params.jfa_steps[i];
            ID3D11Buffer *step_cb = nullptr;
            for (int k = 0; k < 6; ++k)
            {
                if (step == (1u << k) && local_jfa_step_cbs[k])
                {
                    step_cb = local_jfa_step_cbs[k].Get();
                    break;
                }
            }
            if (!step_cb)
            {
                cb_data[0] = step;
                ctx->UpdateSubresource(local_cb.Get(), 0u, nullptr, cb_data, 0u, 0u);
                step_cb = cb0;
            }
            ID3D11ShaderResourceView *srvs[1] = { local_jfa_srv[src].Get() };
            ID3D11UnorderedAccessView *uavs[1] = { local_jfa_uav[dst].Get() };
            ctx->CSSetConstantBuffers(0u, 1u, &step_cb);
            ctx->CSSetShaderResources(0u, 1u, srvs);
            ctx->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
            ctx->Dispatch(jfa_groups.gx, jfa_groups.gy, 1u);
            ctx->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
            ctx->CSSetShaderResources(0u, 1u, null_srvs);
            cur_idx = dst;
        }
    }
    if (use_jfa_8421)
    {
        const std::uint32_t src = cur_idx;
        const std::uint32_t dst = cur_idx ^ 1u;
        const UINT qgx16 = (params.quarter_w + 15u) / 16u;
        const UINT qgy16 = (params.quarter_h + 15u) / 16u;
        ID3D11ShaderResourceView *srvs[1] = { local_jfa_srv[src].Get() };
        ID3D11UnorderedAccessView *uavs[1] = { local_jfa_uav[dst].Get() };
        ctx->CSSetShader(local_jfa_8421.Get(), nullptr, 0);
        ctx->CSSetShaderResources(0u, 1u, srvs);
        ctx->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
        ctx->Dispatch(qgx16, qgy16, 1u);
        ctx->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
        ctx->CSSetShaderResources(0u, 1u, null_srvs);
        cur_idx = dst;
    }

    // Final Pass：优先融合路径（单次 [32,8,1] 4px/thread 同时完成前景深度回写与静态世界去量化），
    // 否则回退独立 [32,8,1] kClothDepthApplyHlsl（外层继续兜底 dispatch_dequant_mv()）。
    const std::uint32_t final_idx = cur_idx;
    if (can_fuse && local_apply_dequant_cs && local_apply_dequant_cb)
    {
        const ClothApplyDequantCb fused_cb =
            pack_cloth_apply_dequant_cb(dequant_cd->clip_to_prev_clip,
                                        params.max_radius_cells_sq);
        ID3D11Buffer *fused_cb0 = local_apply_dequant_cb.Get();
        ID3D11ShaderResourceView *srvs[4] = { local_stencil_srv.Get(),
                                              local_motion_srv.Get(),
                                              local_jfa_srv[final_idx].Get(),
                                              local_seed_depth_srv.Get() };
        ID3D11UnorderedAccessView *uavs[2] = { flipped_depth_uav, flipped_motion_uav };
        ID3D11Buffer *null_cb = nullptr;
        ctx->UpdateSubresource(fused_cb0, 0u, nullptr, &fused_cb, 0u, 0u);
        ctx->CSSetShader(local_apply_dequant_cs.Get(), nullptr, 0);
        ctx->CSSetConstantBuffers(0u, 1u, &fused_cb0);
        ctx->CSSetShaderResources(0u, 4u, srvs);
        ctx->CSSetUnorderedAccessViews(0u, 2u, uavs, keep2);
        ctx->Dispatch(apply_groups.gx, apply_groups.gy, 1u);
        ctx->CSSetUnorderedAccessViews(0u, 2u, null_uavs2, nullptr);
        ctx->CSSetShaderResources(0u, 4u, null_srvs);
        ctx->CSSetConstantBuffers(0u, 1u, &null_cb);
        if (out_dequant_done != nullptr)
            *out_dequant_done = true;
        log_mv_dequant_active_once(w, h);
        NGX_DLSSG_LOG_ONCE(3, dlssg_cloth_apply_dequant_fused,
                           std::string("ngx_dlssg cloth_apply_dequant_fused w=") +
                               std::to_string(w) + " h=" + std::to_string(h) +
                               " gx=" + std::to_string(apply_groups.gx) +
                               " gy=" + std::to_string(apply_groups.gy));
    }
    else
    {
        cb_data[0] = 0u;
        ctx->UpdateSubresource(local_cb.Get(), 0u, nullptr, cb_data, 0u, 0u);
        ID3D11ShaderResourceView *srvs[4] = { local_stencil_srv.Get(),
                                              local_motion_srv.Get(),
                                              local_jfa_srv[final_idx].Get(),
                                              local_seed_depth_srv.Get() };
        ID3D11UnorderedAccessView *uavs[1] = { flipped_depth_uav };
        ctx->CSSetShader(local_apply.Get(), nullptr, 0);
        ctx->CSSetConstantBuffers(0u, 1u, &cb0);
        ctx->CSSetShaderResources(0u, 4u, srvs);
        ctx->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
        ctx->Dispatch(apply_groups.gx, apply_groups.gy, 1u);
        ctx->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
        ctx->CSSetShaderResources(0u, 4u, null_srvs);
    }

    NGX_DLSSG_LOG_ONCE(3, dlssg_cloth_depth_repair_active,
                       std::string("ngx_dlssg cloth_depth_repair_active w=") +
                           std::to_string(w) + " h=" + std::to_string(h) + " q=" +
                           std::to_string(params.quarter_w) + "x" +
                           std::to_string(params.quarter_h) + " r_cells=" +
                           std::to_string(params.max_radius_cells) + " steps=" +
                           std::to_string(params.jfa_step_count) + " jfa8421=" +
                           (use_jfa_8421 ? "1" : "0"));
    return true;
}

// 2026-12-21（P3 复审）：仅做「g_flip_device 绑定 + 旧设备缓存清空」，不编译原 kFlipDepthMvHlsl /
// kFlipHudlessHlsl。P3 融合路径的 prepare 只需要合法的 g_flip_device 记账；原翻转 CS 留给
// on_upscale_submit 的兜底路径按需（ensure_flip_shaders）编译，避免首帧白编译两条 CS。
bool ensure_flip_device_bound(ID3D11Device *dev) noexcept
{
    if (dev == nullptr || g_exiting.load(std::memory_order_acquire))
        return false;
    ComPtr<ID3D11ComputeShader> old_dm;
    ComPtr<ID3D11ComputeShader> old_h;
    ComPtr<ID3D11Texture2D> old_fd[kInputBankCount];
    ComPtr<ID3D11Texture2D> old_fm[kInputBankCount];
    ComPtr<ID3D11UnorderedAccessView> old_fdu[kInputBankCount];
    ComPtr<ID3D11UnorderedAccessView> old_fmu[kInputBankCount];
    ComPtr<ID3D11ShaderResourceView> old_sd;
    ComPtr<ID3D11ShaderResourceView> old_sm;
    ComPtr<ID3D11ComputeShader> old_deq_cs;
    ComPtr<ID3D11Buffer> old_deq_cb;
    ComPtr<ID3D11ShaderResourceView> old_deq_srv[kInputBankCount];
    ComPtr<ID3D11Texture2D> old_deq_srv_tex[kInputBankCount];
    ClothCacheDetached old_cloth;
    DilateMvCacheDetached old_dilate;
    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        if (g_flip_device != dev)
        {
            old_dm.Attach(g_flip_depth_mv_cs.Detach());
            old_h.Attach(g_flip_hudless_cs.Detach());
            for (std::uint32_t b = 0u; b < kInputBankCount; ++b)
            {
                old_fd[b].Attach(g_flipped_depth_d11[b].Detach());
                old_fm[b].Attach(g_flipped_motion_d11[b].Detach());
                old_fdu[b].Attach(g_flipped_depth_uav[b].Detach());
                old_fmu[b].Attach(g_flipped_motion_uav[b].Detach());
                g_flipped_epoch[b] = 0;
                ++g_flipped_generation[b];
                g_flipped_w[b] = 0;
                g_flipped_h[b] = 0;
            }
            old_sd.Attach(g_src_depth_srv.Detach());
            old_sm.Attach(g_src_motion_srv.Detach());
            detach_dequant_cache_locked(old_deq_cs, old_deq_cb, old_deq_srv, old_deq_srv_tex);
            detach_cloth_cache_locked(old_cloth);
            detach_dilate_mv_cache_locked(old_dilate);
            g_flip_device = dev;
            g_flip_cs_dev_failed = false;
            g_dequant_dev_failed = false;
            g_dilate_dev_failed = false;
            g_dilate_3a_dev_failed = false;
            g_trans_outline_mv_dev_failed = false;
            reset_dilate_3c_spec_dev_failed_locked();
            g_cloth_dev_failed = false;
            g_cloth_jfa_8421_dev_failed = false;
            g_cloth_jfa_step_cbs_dev_failed = false;
            g_cloth_apply_dequant_dev_failed = false;
            g_src_depth_ptr = nullptr;
            g_src_motion_ptr = nullptr;
            g_src_srv_epoch = 0;
            g_src_srv_w = 0;
            g_src_srv_h = 0;
        }
    }
    if (g_exiting.load(std::memory_order_acquire))
    {
        (void)old_dm.Detach();
        (void)old_h.Detach();
        for (std::uint32_t b = 0u; b < kInputBankCount; ++b)
        {
            (void)old_fd[b].Detach();
            (void)old_fm[b].Detach();
            (void)old_fdu[b].Detach();
            (void)old_fmu[b].Detach();
            (void)old_deq_srv[b].Detach();
            (void)old_deq_srv_tex[b].Detach();
        }
        (void)old_sd.Detach();
        (void)old_sm.Detach();
        (void)old_deq_cs.Detach();
        (void)old_deq_cb.Detach();
        old_cloth.detach_all();
        old_dilate.detach_all();
    }
    return true;
}

bool ensure_flip_shaders(ID3D11Device *dev, ComPtr<ID3D11ComputeShader> *out_dm,
                         ComPtr<ID3D11ComputeShader> *out_h)
{
    if (g_exiting.load(std::memory_order_acquire))
        return false;
    if (out_dm != nullptr)
        out_dm->Reset();
    if (out_h != nullptr)
        out_h->Reset();
    if (dev == nullptr)
        return false;
    // 退出期遵循 loader-lock 纪律：所有本函数拥有的 ComPtr（含锁外编译出的 cs_dm/cs_h）统一只 Detach 不 Release。
    struct EnsureFlipShadersLocals
    {
        ComPtr<ID3D11ComputeShader> old_dm;
        ComPtr<ID3D11ComputeShader> old_h;
        ComPtr<ID3D11Texture2D> old_fd[kInputBankCount];
        ComPtr<ID3D11Texture2D> old_fm[kInputBankCount];
        ComPtr<ID3D11UnorderedAccessView> old_fdu[kInputBankCount];
        ComPtr<ID3D11UnorderedAccessView> old_fmu[kInputBankCount];
        ComPtr<ID3D11ShaderResourceView> old_sd;
        ComPtr<ID3D11ShaderResourceView> old_sm;
        ComPtr<ID3D11ComputeShader> old_deq_cs;
        ComPtr<ID3D11Buffer> old_deq_cb;
        ComPtr<ID3D11ShaderResourceView> old_deq_srv[kInputBankCount];
        ComPtr<ID3D11Texture2D> old_deq_srv_tex[kInputBankCount];
        ClothCacheDetached old_cloth;
        DilateMvCacheDetached old_dilate;
        ComPtr<ID3D11ComputeShader> cs_dm;
        ComPtr<ID3D11ComputeShader> cs_h;

        ~EnsureFlipShadersLocals() noexcept
        {
            if (g_exiting.load(std::memory_order_acquire))
            {
                (void)old_dm.Detach();
                (void)old_h.Detach();
                for (std::uint32_t b = 0u; b < kInputBankCount; ++b)
                {
                    (void)old_fd[b].Detach();
                    (void)old_fm[b].Detach();
                    (void)old_fdu[b].Detach();
                    (void)old_fmu[b].Detach();
                    (void)old_deq_srv[b].Detach();
                    (void)old_deq_srv_tex[b].Detach();
                }
                (void)old_sd.Detach();
                (void)old_sm.Detach();
                (void)old_deq_cs.Detach();
                (void)old_deq_cb.Detach();
                old_cloth.detach_all();
                old_dilate.detach_all();
                (void)cs_dm.Detach();
                (void)cs_h.Detach();
            }
        }
    } locals;
    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        if (g_exiting.load(std::memory_order_acquire) || g_flip_hlsl_compile_failed)
            return false;
        if (g_flip_device != dev)
        {
            locals.old_dm.Attach(g_flip_depth_mv_cs.Detach());
            locals.old_h.Attach(g_flip_hudless_cs.Detach());
            for (std::uint32_t b = 0u; b < kInputBankCount; ++b)
            {
                locals.old_fd[b].Attach(g_flipped_depth_d11[b].Detach());
                locals.old_fm[b].Attach(g_flipped_motion_d11[b].Detach());
                locals.old_fdu[b].Attach(g_flipped_depth_uav[b].Detach());
                locals.old_fmu[b].Attach(g_flipped_motion_uav[b].Detach());
                g_flipped_epoch[b] = 0;
                ++g_flipped_generation[b];
                g_flipped_w[b] = 0;
                g_flipped_h[b] = 0;
            }
            locals.old_sd.Attach(g_src_depth_srv.Detach());
            locals.old_sm.Attach(g_src_motion_srv.Detach());
            detach_dequant_cache_locked(locals.old_deq_cs, locals.old_deq_cb,
                                        locals.old_deq_srv, locals.old_deq_srv_tex);
            detach_cloth_cache_locked(locals.old_cloth);
            detach_dilate_mv_cache_locked(locals.old_dilate);
            g_flip_device = dev;
            g_flip_cs_dev_failed = false;
            g_dequant_dev_failed = false;
            g_dilate_dev_failed = false;
            g_dilate_3a_dev_failed = false;
            g_trans_outline_mv_dev_failed = false;
            reset_dilate_3c_spec_dev_failed_locked();
            g_cloth_dev_failed = false;
            g_cloth_jfa_8421_dev_failed = false;
            g_cloth_jfa_step_cbs_dev_failed = false;
            g_cloth_apply_dequant_dev_failed = false;
            g_src_depth_ptr = nullptr;
            g_src_motion_ptr = nullptr;
            g_src_srv_epoch = 0;
            g_src_srv_w = 0;
            g_src_srv_h = 0;
        }
        if (g_flip_cs_dev_failed)
            return false;
        if (g_flip_depth_mv_cs && g_flip_hudless_cs)
        {
            if (out_dm != nullptr)
                *out_dm = g_flip_depth_mv_cs;
            if (out_h != nullptr)
                *out_h = g_flip_hudless_cs;
            return true;
        }
    }

    const CsCompileResult rc_dm = compile_cs_hlsl(dev, kFlipDepthMvHlsl,
                                                  sizeof(kFlipDepthMvHlsl) - 1,
                                                  "ngx_dlssg_flip_depth_mv", locals.cs_dm);
    const CsCompileResult rc_h =
        (rc_dm == CsCompileResult::Ok)
            ? compile_cs_hlsl(dev, kFlipHudlessHlsl, sizeof(kFlipHudlessHlsl) - 1,
                              "ngx_dlssg_flip_hudless", locals.cs_h)
            : rc_dm;
    if (rc_dm != CsCompileResult::Ok || rc_h != CsCompileResult::Ok)
    {
        {
            std::lock_guard<std::mutex> lock(g_flip_mutex);
            if (g_flip_device == dev)
            {
                if (rc_dm == CsCompileResult::CompileFailed ||
                    rc_h == CsCompileResult::CompileFailed)
                    g_flip_hlsl_compile_failed = true;
                else
                    g_flip_cs_dev_failed = true;
            }
        }
        log_msg(1, std::string("ngx_dlssg flip_shader_create_failed dm=") +
                       std::to_string(static_cast<int>(rc_dm)) + " hudless=" +
                       std::to_string(static_cast<int>(rc_h)));
        return false;
    }

    bool committed = false;
    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        if (!g_exiting.load(std::memory_order_acquire) &&
            !g_flip_hlsl_compile_failed && !g_flip_cs_dev_failed && g_flip_device == dev)
        {
            if (!g_flip_depth_mv_cs)
                g_flip_depth_mv_cs.Attach(locals.cs_dm.Detach());
            if (!g_flip_hudless_cs)
                g_flip_hudless_cs.Attach(locals.cs_h.Detach());
            if (g_flip_depth_mv_cs && g_flip_hudless_cs)
            {
                if (out_dm != nullptr)
                    *out_dm = g_flip_depth_mv_cs;
                if (out_h != nullptr)
                    *out_h = g_flip_hudless_cs;
                committed = true;
            }
        }
    }
    return committed;
}

void invalidate_flip_cache()
{
    ComPtr<ID3D11ComputeShader> old_dm;
    ComPtr<ID3D11ComputeShader> old_h;
    ComPtr<ID3D11Texture2D> old_fd[kInputBankCount];
    ComPtr<ID3D11Texture2D> old_fm[kInputBankCount];
    ComPtr<ID3D11UnorderedAccessView> old_fdu[kInputBankCount];
    ComPtr<ID3D11UnorderedAccessView> old_fmu[kInputBankCount];
    ComPtr<ID3D11ShaderResourceView> old_sd;
    ComPtr<ID3D11ShaderResourceView> old_sm;
    ComPtr<ID3D11ComputeShader> old_deq_cs;
    ComPtr<ID3D11Buffer> old_deq_cb;
    ComPtr<ID3D11ShaderResourceView> old_deq_srv[kInputBankCount];
    ComPtr<ID3D11Texture2D> old_deq_srv_tex[kInputBankCount];
    ClothCacheDetached old_cloth;
    DilateMvCacheDetached old_dilate;
    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        old_dm.Attach(g_flip_depth_mv_cs.Detach());
        old_h.Attach(g_flip_hudless_cs.Detach());
        for (std::uint32_t b = 0u; b < kInputBankCount; ++b)
        {
            old_fd[b].Attach(g_flipped_depth_d11[b].Detach());
            old_fm[b].Attach(g_flipped_motion_d11[b].Detach());
            old_fdu[b].Attach(g_flipped_depth_uav[b].Detach());
            old_fmu[b].Attach(g_flipped_motion_uav[b].Detach());
            g_flipped_epoch[b] = 0;
            ++g_flipped_generation[b];
            g_flipped_w[b] = 0;
            g_flipped_h[b] = 0;
        }
        old_sd.Attach(g_src_depth_srv.Detach());
        old_sm.Attach(g_src_motion_srv.Detach());
        detach_dequant_cache_locked(old_deq_cs, old_deq_cb, old_deq_srv, old_deq_srv_tex);
        detach_cloth_cache_locked(old_cloth);
        detach_dilate_mv_cache_locked(old_dilate);
        g_flip_device = nullptr;
        g_flip_cs_dev_failed = false;
        g_dequant_dev_failed = false;
        g_dilate_dev_failed = false;
        g_dilate_3a_dev_failed = false;
        g_trans_outline_mv_dev_failed = false;
        reset_dilate_3c_spec_dev_failed_locked();
        g_cloth_dev_failed = false;
        g_cloth_jfa_8421_dev_failed = false;
        g_cloth_jfa_step_cbs_dev_failed = false;
        g_cloth_apply_dequant_dev_failed = false;
        g_src_depth_ptr = nullptr;
        g_src_motion_ptr = nullptr;
        g_src_srv_epoch = 0;
        g_src_srv_w = 0;
        g_src_srv_h = 0;
    }
    // 全部旧 COM 对象在锁外析构释放
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    // 2026-12-21（P0）：翻转缓存失效即设备/尺寸重置，时间戳槽位与熔断一并复位。
    reset_flip_ts_ring(g_flip_ts_dm);
    reset_flip_ts_ring(g_flip_ts_hudless);
#endif
}

// 2026-12-21（P3）：确保翻转目标纹理/UAV 存在（按 dev/epoch/w/h/bank 缓存；非 XeFG 恒 bank=0 永不分配 [1]）。
bool ensure_flipped_depth_mv_textures(ID3D11Device *dev, const PoolSnapshotLocal &snap,
                                      std::uint32_t bank,
                                      ComPtr<ID3D11Texture2D> &out_depth,
                                      ComPtr<ID3D11Texture2D> &out_motion,
                                      ComPtr<ID3D11UnorderedAccessView> &out_depth_uav,
                                      ComPtr<ID3D11UnorderedAccessView> &out_motion_uav,
                                      std::uint64_t *out_gen = nullptr)
{
    if (dev == nullptr || snap.render_w == 0u || snap.render_h == 0u)
        return false;
    const std::uint32_t b = bank & 1u;
    ComPtr<ID3D11Texture2D> dst_depth;
    ComPtr<ID3D11Texture2D> dst_motion;
    ComPtr<ID3D11UnorderedAccessView> dst_depth_uav;
    ComPtr<ID3D11UnorderedAccessView> dst_motion_uav;
    ComPtr<ID3D11Texture2D> old_fd;
    ComPtr<ID3D11Texture2D> old_fm;
    ComPtr<ID3D11UnorderedAccessView> old_fdu;
    ComPtr<ID3D11UnorderedAccessView> old_fmu;
    ComPtr<ID3D11ShaderResourceView> old_depth_srv;
    ComPtr<ID3D11Texture2D> old_depth_srv_tex;
    ComPtr<ID3D11ShaderResourceView> old_motion_srv;
    ComPtr<ID3D11Texture2D> old_motion_srv_tex;
    bool tex_hit = false;
    std::uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        if (g_flip_device == dev && g_flipped_depth_d11[b] && g_flipped_motion_d11[b] &&
            g_flipped_depth_uav[b] && g_flipped_motion_uav[b] &&
            g_flipped_epoch[b] == snap.pool_epoch && g_flipped_w[b] == snap.render_w &&
            g_flipped_h[b] == snap.render_h)
        {
            dst_depth = g_flipped_depth_d11[b];
            dst_motion = g_flipped_motion_d11[b];
            dst_depth_uav = g_flipped_depth_uav[b];
            dst_motion_uav = g_flipped_motion_uav[b];
            gen = g_flipped_generation[b];
            tex_hit = true;
        }
    }
    if (!tex_hit)
    {
        auto create_flip_tex = [dev, &snap](DXGI_FORMAT fmt, ComPtr<ID3D11Texture2D> &tex,
                                            ComPtr<ID3D11UnorderedAccessView> &uav) -> bool
        {
            D3D11_TEXTURE2D_DESC td {};
            td.Width = snap.render_w;
            td.Height = snap.render_h;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = fmt;
            td.SampleDesc.Count = 1;
            td.SampleDesc.Quality = 0;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
            td.CPUAccessFlags = 0;
            td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, tex.GetAddressOf())) || !tex)
                return false;
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud {};
            ud.Format = fmt;
            ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            if (FAILED(dev->CreateUnorderedAccessView(tex.Get(), &ud, uav.GetAddressOf())) || !uav)
            {
                tex.Reset();
                return false;
            }
            return true;
        };

        ComPtr<ID3D11Texture2D> new_fd;
        ComPtr<ID3D11Texture2D> new_fm;
        ComPtr<ID3D11UnorderedAccessView> new_fdu;
        ComPtr<ID3D11UnorderedAccessView> new_fmu;
        if (!create_flip_tex(DXGI_FORMAT_R32_FLOAT, new_fd, new_fdu) ||
            !create_flip_tex(DXGI_FORMAT_R16G16_FLOAT, new_fm, new_fmu))
        {
            static std::atomic<std::uint32_t> s_flip_tex_fail { 0 };
            const std::uint32_t n = s_flip_tex_fail.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 4u || (n % 256u) == 0u)
                log_msg(2, "ngx_dlssg flip_depth_mv_tex_failed");
            return false;
        }
        dst_depth = new_fd;
        dst_motion = new_fm;
        dst_depth_uav = new_fdu;
        dst_motion_uav = new_fmu;
        bool committed = false;
        {
            std::lock_guard<std::mutex> lock(g_flip_mutex);
            if (g_flip_device == dev && !g_flip_hlsl_compile_failed && !g_flip_cs_dev_failed)
            {
                old_fd.Attach(g_flipped_depth_d11[b].Detach());
                old_fm.Attach(g_flipped_motion_d11[b].Detach());
                old_fdu.Attach(g_flipped_depth_uav[b].Detach());
                old_fmu.Attach(g_flipped_motion_uav[b].Detach());
                // 2026-12-22（DLSS-G 静态世界 FP32 运动矢量去量化）：翻转深度纹理重建即令本槽 SRV 失效，
                // 防止 SRV 仍指向旧纹理（地址复用会导致身份校验误判）。旧对象移出锁外释放。
                old_depth_srv.Attach(g_flipped_depth_srv[b].Detach());
                old_depth_srv_tex.Attach(g_flipped_depth_srv_tex[b].Detach());
                old_motion_srv.Attach(g_flipped_motion_srv[b].Detach());
                old_motion_srv_tex.Attach(g_flipped_motion_srv_tex[b].Detach());
                g_flipped_depth_d11[b].Attach(new_fd.Detach());
                g_flipped_motion_d11[b].Attach(new_fm.Detach());
                g_flipped_depth_uav[b].Attach(new_fdu.Detach());
                g_flipped_motion_uav[b].Attach(new_fmu.Detach());
                g_flipped_epoch[b] = snap.pool_epoch;
                ++g_flipped_generation[b];
                gen = g_flipped_generation[b];
                g_flipped_w[b] = snap.render_w;
                g_flipped_h[b] = snap.render_h;
                committed = true;
            }
        }
        if (!committed)
            return false;
    }
    out_depth = dst_depth;
    out_motion = dst_motion;
    out_depth_uav = dst_depth_uav;
    out_motion_uav = dst_motion_uav;
    if (out_gen != nullptr)
        *out_gen = gen;
    return true;
}

bool ensure_and_dispatch_flip_depth_mv(ID3D11DeviceContext *ctx, ID3D11Device *dev,
                                       const PoolSnapshotLocal &snap,
                                       std::uint32_t bank,
                                       ComPtr<ID3D11Texture2D> &out_depth_d11,
                                       ComPtr<ID3D11Texture2D> &out_motion_d11,
                                       ComPtr<ID3D11UnorderedAccessView> *out_motion_uav = nullptr,
                                       ComPtr<ID3D11UnorderedAccessView> *out_depth_uav = nullptr,
                                       std::uint64_t *out_gen = nullptr)
{
    if (ctx == nullptr || dev == nullptr || !snap.depth || !snap.motion ||
        snap.render_w == 0u || snap.render_h == 0u)
        return false;

    ComPtr<ID3D11ComputeShader> cs_dm;
    if (!ensure_flip_shaders(dev, std::addressof(cs_dm), nullptr) || !cs_dm)
        return false;

    ComPtr<ID3D11ShaderResourceView> src_depth_srv;
    ComPtr<ID3D11ShaderResourceView> src_motion_srv;
    ComPtr<ID3D11ShaderResourceView> old_sd;
    ComPtr<ID3D11ShaderResourceView> old_sm;
    bool srv_hit = false;
    {
        std::lock_guard<std::mutex> lock(g_flip_mutex);
        if (g_flip_device == dev && g_src_depth_srv && g_src_motion_srv &&
            g_src_depth_ptr == snap.depth.Get() && g_src_motion_ptr == snap.motion.Get() &&
            g_src_srv_epoch == snap.pool_epoch && g_src_srv_w == snap.render_w &&
            g_src_srv_h == snap.render_h)
        {
            src_depth_srv = g_src_depth_srv;
            src_motion_srv = g_src_motion_srv;
            srv_hit = true;
        }
    }
    if (!srv_hit)
    {
        D3D11_TEXTURE2D_DESC dd {};
        D3D11_TEXTURE2D_DESC md {};
        snap.depth->GetDesc(&dd);
        snap.motion->GetDesc(&md);
        if (dd.Width != snap.render_w || dd.Height != snap.render_h ||
            md.Width != snap.render_w || md.Height != snap.render_h ||
            dd.MipLevels != 1 || dd.ArraySize != 1 || dd.SampleDesc.Count != 1 ||
            md.MipLevels != 1 || md.ArraySize != 1 || md.SampleDesc.Count != 1 ||
            (dd.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0 ||
            (md.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0)
        {
            return false;
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC dsd {};
        dsd.Format = DXGI_FORMAT_R32_FLOAT;
        dsd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        dsd.Texture2D.MostDetailedMip = 0;
        dsd.Texture2D.MipLevels = 1;
        ComPtr<ID3D11ShaderResourceView> new_sd;
        if (FAILED(dev->CreateShaderResourceView(snap.depth.Get(), &dsd, new_sd.GetAddressOf())) ||
            !new_sd)
            return false;

        D3D11_SHADER_RESOURCE_VIEW_DESC msd {};
        msd.Format = DXGI_FORMAT_R16G16_FLOAT;
        msd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        msd.Texture2D.MostDetailedMip = 0;
        msd.Texture2D.MipLevels = 1;
        ComPtr<ID3D11ShaderResourceView> new_sm;
        if (FAILED(dev->CreateShaderResourceView(snap.motion.Get(), &msd, new_sm.GetAddressOf())) ||
            !new_sm)
            return false;

        src_depth_srv = new_sd;
        src_motion_srv = new_sm;
        bool committed = false;
        {
            std::lock_guard<std::mutex> lock(g_flip_mutex);
            if (g_flip_device == dev && !g_flip_hlsl_compile_failed && !g_flip_cs_dev_failed)
            {
                old_sd.Attach(g_src_depth_srv.Detach());
                old_sm.Attach(g_src_motion_srv.Detach());
                g_src_depth_srv.Attach(new_sd.Detach());
                g_src_motion_srv.Attach(new_sm.Detach());
                g_src_depth_ptr = snap.depth.Get();
                g_src_motion_ptr = snap.motion.Get();
                g_src_srv_epoch = snap.pool_epoch;
                g_src_srv_w = snap.render_w;
                g_src_srv_h = snap.render_h;
                committed = true;
            }
        }
        if (!committed)
            return false;
    }

    ComPtr<ID3D11Texture2D> dst_depth;
    ComPtr<ID3D11Texture2D> dst_motion;
    ComPtr<ID3D11UnorderedAccessView> dst_depth_uav;
    ComPtr<ID3D11UnorderedAccessView> dst_motion_uav;
    if (!ensure_flipped_depth_mv_textures(dev, snap, bank, dst_depth, dst_motion,
                                         dst_depth_uav, dst_motion_uav, out_gen))
        return false;

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    FlipTsScope ts_scope(g_flip_ts_dm, dev, ctx);
#endif
    ctx->CSSetShader(cs_dm.Get(), nullptr, 0);
    ID3D11ShaderResourceView *srvs[2] = { src_depth_srv.Get(), src_motion_srv.Get() };
    ctx->CSSetShaderResources(0, 2, srvs);
    ID3D11UnorderedAccessView *uavs[2] = { dst_depth_uav.Get(), dst_motion_uav.Get() };
    ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
    const UINT gx = (snap.render_w + 7u) / 8u;
    const UINT gy = (snap.render_h + 7u) / 8u;
    ctx->Dispatch(gx, gy, 1u);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    ts_scope.end();
#endif
    ID3D11UnorderedAccessView *null_uavs[2] = { nullptr, nullptr };
    ctx->CSSetUnorderedAccessViews(0, 2, null_uavs, nullptr);
    ID3D11ShaderResourceView *null_srvs[2] = { nullptr, nullptr };
    ctx->CSSetShaderResources(0, 2, null_srvs);
    ctx->CSSetShader(nullptr, nullptr, 0);

    out_depth_d11 = dst_depth;
    out_motion_d11 = dst_motion;
    if (out_motion_uav != nullptr)
        *out_motion_uav = dst_motion_uav;
    if (out_depth_uav != nullptr)
        *out_depth_uav = dst_depth_uav;
    return true;
}

void invalidate_hudless_cache()
{
    ComPtr<ID3D11Texture2D> old_hudless[kInputBankCount];
    ComPtr<ID3D11UnorderedAccessView> old_hudless_uav[kInputBankCount];
    ComPtr<ID3D11ShaderResourceView> old_out_srv[kOutSrvCacheSlots];
    {
        std::lock_guard<std::mutex> lock(g_pre_overlay_mutex);
        g_hudless_ready_this_frame.store(false, std::memory_order_release);
        for (std::uint32_t b = 0u; b < kInputBankCount; ++b)
        {
            g_hudless_valid[b] = false;
            g_hudless_src_output_ptr[b] = nullptr;
            ++g_hudless_generation[b];
            old_hudless[b].Attach(g_hudless_d11[b].Detach());
            old_hudless_uav[b].Attach(g_hudless_uav[b].Detach());
            g_hudless_epoch[b] = 0;
            g_hudless_w[b] = 0;
            g_hudless_h[b] = 0;
            g_hudless_fmt[b] = 0;
        }
        ++g_out_srv_generation;
        g_hudless_device = nullptr;
        for (std::size_t i = 0; i < kOutSrvCacheSlots; ++i)
        {
            old_out_srv[i].Attach(g_out_srv_cache[i].srv.Detach());
            g_out_srv_cache[i] = OutSrvCacheEntry {};
        }
        g_out_srv_clock = 0;
        g_out_srv_epoch = 0;
    }
    // old_hudless / old_hudless_uav / old_out_srv 在锁外析构释放
}

bool ensure_uialpha_shader(ID3D11Device *dev, ComPtr<ID3D11ComputeShader> &out_cs)
{
    out_cs.Reset();
    if (dev == nullptr || g_exiting.load(std::memory_order_acquire))
        return false;
    SdrDetachedResources detached;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        if (g_uialpha_hlsl_compile_failed || g_exiting.load(std::memory_order_relaxed))
            return false;
        if (g_uialpha_device != dev)
            reset_uialpha_device_locked(dev, detached);
        if (g_uialpha_cs_dev_failed)
            return false;
        if (g_uialpha_cs)
        {
            out_cs = g_uialpha_cs;
            return true;
        }
    }
    // detached 在锁外析构释放
    ComPtr<ID3D11ComputeShader> created_cs;
    const CsCompileResult rc =
        compile_cs_hlsl(dev, kFlipUiAlphaHlsl, sizeof(kFlipUiAlphaHlsl) - 1,
                        "ngx_dlssg_flip_ui_alpha", created_cs);
    if (rc != CsCompileResult::Ok || !created_cs)
    {
        {
            std::lock_guard<std::mutex> lock(g_uialpha_mutex);
            if (g_uialpha_device == dev && !g_exiting.load(std::memory_order_relaxed))
            {
                if (rc == CsCompileResult::CompileFailed)
                    g_uialpha_hlsl_compile_failed = true;
                else
                    g_uialpha_cs_dev_failed = true;
            }
        }
        log_msg(1, std::string("ngx_dlssg uialpha_shader_create_failed rc=") +
                       std::to_string(static_cast<int>(rc)));
        return false;
    }
    bool committed = false;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        if (!g_exiting.load(std::memory_order_relaxed) && !g_uialpha_hlsl_compile_failed &&
            !g_uialpha_cs_dev_failed && g_uialpha_device == dev)
        {
            if (!g_uialpha_cs)
                g_uialpha_cs.Attach(created_cs.Detach());
            if (g_uialpha_cs)
            {
                out_cs = g_uialpha_cs;
                committed = true;
            }
        }
    }
    return committed;
}

bool ensure_sdr_uialpha_shader(ID3D11Device *dev, ComPtr<ID3D11ComputeShader> &out_cs) noexcept
{
    out_cs.Reset();
    if (dev == nullptr || g_exiting.load(std::memory_order_acquire))
        return false;
    SdrDetachedResources detached;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        if (g_sdr_uialpha_hlsl_compile_failed || g_exiting.load(std::memory_order_relaxed))
            return false;
        if (g_uialpha_device != dev)
            reset_uialpha_device_locked(dev, detached);
        if (g_sdr_uialpha_cs_dev_failed)
            return false;
        if (g_sdr_uialpha_cs)
        {
            out_cs = g_sdr_uialpha_cs;
            return true;
        }
    }
    ComPtr<ID3D11ComputeShader> created_cs;
    const CsCompileResult rc =
        compile_cs_hlsl(dev, kCopySdrUiAlphaHlsl, sizeof(kCopySdrUiAlphaHlsl) - 1,
                        "ngx_dlssg_copy_sdr_ui_alpha", created_cs);
    if (rc != CsCompileResult::Ok || !created_cs)
    {
        {
            std::lock_guard<std::mutex> lock(g_uialpha_mutex);
            if (g_uialpha_device == dev && !g_exiting.load(std::memory_order_relaxed))
            {
                if (rc == CsCompileResult::CompileFailed)
                    g_sdr_uialpha_hlsl_compile_failed = true;
                else
                    g_sdr_uialpha_cs_dev_failed = true;
            }
        }
        NGX_DLSSG_LOG_ONCE(1, dlssg_sdr_uialpha_cs_failed,
                           std::string("ngx_dlssg uialpha_shader_create_failed src=sdr_bb rc=") +
                               std::to_string(static_cast<int>(rc)));
        return false;
    }
    bool committed = false;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        if (!g_exiting.load(std::memory_order_relaxed) && !g_sdr_uialpha_hlsl_compile_failed &&
            !g_sdr_uialpha_cs_dev_failed && g_uialpha_device == dev)
        {
            if (!g_sdr_uialpha_cs)
                g_sdr_uialpha_cs.Attach(created_cs.Detach());
            if (g_sdr_uialpha_cs)
            {
                out_cs = g_sdr_uialpha_cs;
                committed = true;
            }
        }
    }
    return committed;
}

struct SdrClearPipeline
{
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11BlendState> bs;
    ComPtr<ID3D11DepthStencilState> dss;
    ComPtr<ID3D11RasterizerState> rs;
};

bool ensure_sdr_clear_pipeline(ID3D11Device *dev, SdrClearPipeline &out) noexcept
{
    out = SdrClearPipeline {};
    if (dev == nullptr || g_exiting.load(std::memory_order_acquire))
        return false;
    SdrDetachedResources detached;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        if (g_sdr_clear_hlsl_compile_failed || g_exiting.load(std::memory_order_relaxed))
            return false;
        if (g_uialpha_device != dev)
            reset_uialpha_device_locked(dev, detached);
        if (g_sdr_clear_dev_failed)
            return false;
        if (g_sdr_clear_vs && g_sdr_clear_ps && g_sdr_clear_bs &&
            g_sdr_clear_dss && g_sdr_clear_rs)
        {
            out.vs = g_sdr_clear_vs;
            out.ps = g_sdr_clear_ps;
            out.bs = g_sdr_clear_bs;
            out.dss = g_sdr_clear_dss;
            out.rs = g_sdr_clear_rs;
            return true;
        }
    }

    ComPtr<ID3DBlob> vs_blob;
    ComPtr<ID3DBlob> ps_blob;
    ComPtr<ID3DBlob> err;
    HRESULT hr = D3DCompile(kSdrClearAlphaVsHlsl, sizeof(kSdrClearAlphaVsHlsl) - 1,
                            "ngx_dlssg_sdr_clear_vs", nullptr, nullptr, "main", "vs_5_0",
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                            vs_blob.ReleaseAndGetAddressOf(), err.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !vs_blob)
    {
        {
            std::lock_guard<std::mutex> lock(g_uialpha_mutex);
            if (g_uialpha_device == dev && !g_exiting.load(std::memory_order_relaxed))
                g_sdr_clear_hlsl_compile_failed = true;
        }
        NGX_DLSSG_LOG_ONCE(1, dlssg_sdr_clear_create_failed,
                           std::string("ngx_dlssg sdr_uialpha_clear_create_failed stage=vs_compile hr=") +
                               std::to_string(static_cast<std::uint32_t>(hr)));
        return false;
    }
    hr = D3DCompile(kSdrClearAlphaPsHlsl, sizeof(kSdrClearAlphaPsHlsl) - 1,
                    "ngx_dlssg_sdr_clear_ps", nullptr, nullptr, "main", "ps_5_0",
                    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                    ps_blob.ReleaseAndGetAddressOf(), err.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !ps_blob)
    {
        {
            std::lock_guard<std::mutex> lock(g_uialpha_mutex);
            if (g_uialpha_device == dev && !g_exiting.load(std::memory_order_relaxed))
                g_sdr_clear_hlsl_compile_failed = true;
        }
        NGX_DLSSG_LOG_ONCE(1, dlssg_sdr_clear_create_failed,
                           std::string("ngx_dlssg sdr_uialpha_clear_create_failed stage=ps_compile hr=") +
                               std::to_string(static_cast<std::uint32_t>(hr)));
        return false;
    }

    SdrClearPipeline created {};
    hr = dev->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                 nullptr, created.vs.ReleaseAndGetAddressOf());
    if (SUCCEEDED(hr) && created.vs)
    {
        hr = dev->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(),
                                    nullptr, created.ps.ReleaseAndGetAddressOf());
    }
    if (SUCCEEDED(hr) && created.ps)
    {
        D3D11_BLEND_DESC bd {};
        bd.RenderTarget[0].BlendEnable = FALSE;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALPHA;
        hr = dev->CreateBlendState(&bd, created.bs.ReleaseAndGetAddressOf());
    }
    if (SUCCEEDED(hr) && created.bs)
    {
        D3D11_DEPTH_STENCIL_DESC dd {};
        dd.DepthEnable = FALSE;
        dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dd.StencilEnable = FALSE;
        hr = dev->CreateDepthStencilState(&dd, created.dss.ReleaseAndGetAddressOf());
    }
    if (SUCCEEDED(hr) && created.dss)
    {
        D3D11_RASTERIZER_DESC rd {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = FALSE;
        rd.ScissorEnable = FALSE;
        hr = dev->CreateRasterizerState(&rd, created.rs.ReleaseAndGetAddressOf());
    }
    if (FAILED(hr) || !created.vs || !created.ps || !created.bs || !created.dss || !created.rs)
    {
        {
            std::lock_guard<std::mutex> lock(g_uialpha_mutex);
            if (g_uialpha_device == dev && !g_exiting.load(std::memory_order_relaxed))
                g_sdr_clear_dev_failed = true;
        }
        NGX_DLSSG_LOG_ONCE(1, dlssg_sdr_clear_create_failed,
                           std::string("ngx_dlssg sdr_uialpha_clear_create_failed stage=create hr=") +
                               std::to_string(static_cast<std::uint32_t>(hr)));
        return false;
    }

    bool committed = false;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        if (!g_exiting.load(std::memory_order_relaxed) && !g_sdr_clear_hlsl_compile_failed &&
            !g_sdr_clear_dev_failed && g_uialpha_device == dev)
        {
            if (!g_sdr_clear_vs)
                g_sdr_clear_vs.Attach(created.vs.Detach());
            if (!g_sdr_clear_ps)
                g_sdr_clear_ps.Attach(created.ps.Detach());
            if (!g_sdr_clear_bs)
                g_sdr_clear_bs.Attach(created.bs.Detach());
            if (!g_sdr_clear_dss)
                g_sdr_clear_dss.Attach(created.dss.Detach());
            if (!g_sdr_clear_rs)
                g_sdr_clear_rs.Attach(created.rs.Detach());
            if (g_sdr_clear_vs && g_sdr_clear_ps && g_sdr_clear_bs &&
                g_sdr_clear_dss && g_sdr_clear_rs)
            {
                out.vs = g_sdr_clear_vs;
                out.ps = g_sdr_clear_ps;
                out.bs = g_sdr_clear_bs;
                out.dss = g_sdr_clear_dss;
                out.rs = g_sdr_clear_rs;
                committed = true;
            }
        }
    }
    return committed;
}

bool get_or_create_sdr_shadow_blend(ID3D11Device *dev, const D3D11_BLEND_DESC &orig_desc,
                                    const SdrBlendDesc &shadow_dec,
                                    ComPtr<ID3D11BlendState> &out_shadow) noexcept
{
    out_shadow.Reset();
    if (dev == nullptr || g_exiting.load(std::memory_order_acquire))
        return false;

    std::uint64_t gen_start = 0;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        if (g_exiting.load(std::memory_order_relaxed))
            return false;
        gen_start = g_sdr_shadow_gen;
        for (std::size_t i = 0; i < kSdrShadowBlendSlots; ++i)
        {
            SdrShadowBlendEntry &e = g_sdr_shadow_cache[i];
            if (e.valid && e.shadow && e.device == dev && sdr_blend_desc_equal(e.desc, orig_desc))
            {
                e.last_use = ++g_sdr_shadow_clock;
                out_shadow = e.shadow;
                return true;
            }
        }
    }

    D3D11_BLEND_DESC shadow_desc = orig_desc;
    shadow_desc.RenderTarget[0].SrcBlendAlpha = static_cast<D3D11_BLEND>(shadow_dec.src_blend_alpha);
    shadow_desc.RenderTarget[0].DestBlendAlpha = static_cast<D3D11_BLEND>(shadow_dec.dest_blend_alpha);
    shadow_desc.RenderTarget[0].BlendOpAlpha = static_cast<D3D11_BLEND_OP>(shadow_dec.blend_op_alpha);
    shadow_desc.RenderTarget[0].RenderTargetWriteMask = static_cast<UINT8>(shadow_dec.write_mask);

    ComPtr<ID3D11BlendState> created;
    const HRESULT hr = dev->CreateBlendState(&shadow_desc, created.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !created)
    {
        static std::atomic<std::uint32_t> s_shadow_fail { 0 };
        const std::uint32_t n = s_shadow_fail.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 4u || (n % 256u) == 0u)
        {
            log_msg(2, "ngx_dlssg sdr_uialpha_shadow_blend_failed hr=" +
                           std::to_string(static_cast<std::uint32_t>(hr)));
        }
        g_sdr_ui_extract_skip.store(true, std::memory_order_release);
        return false;
    }

    ComPtr<ID3D11BlendState> evicted;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        if (!g_exiting.load(std::memory_order_relaxed) && g_sdr_shadow_gen == gen_start)
        {
            std::size_t target = 0;
            bool found_dup = false;
            for (std::size_t i = 0; i < kSdrShadowBlendSlots; ++i)
            {
                const SdrShadowBlendEntry &e = g_sdr_shadow_cache[i];
                if (e.valid && e.shadow && e.device == dev && sdr_blend_desc_equal(e.desc, orig_desc))
                {
                    target = i;
                    found_dup = true;
                    break;
                }
            }
            if (!found_dup)
            {
                std::uint64_t oldest = UINT64_MAX;
                for (std::size_t i = 0; i < kSdrShadowBlendSlots; ++i)
                {
                    if (!g_sdr_shadow_cache[i].valid || !g_sdr_shadow_cache[i].shadow)
                    {
                        target = i;
                        break;
                    }
                    if (g_sdr_shadow_cache[i].last_use < oldest)
                    {
                        oldest = g_sdr_shadow_cache[i].last_use;
                        target = i;
                    }
                }
                SdrShadowBlendEntry &slot = g_sdr_shadow_cache[target];
                evicted.Attach(slot.shadow.Detach());
                slot.valid = true;
                slot.device = dev;
                slot.desc = D3D11_BLEND_DESC {};
                slot.desc.AlphaToCoverageEnable = orig_desc.AlphaToCoverageEnable;
                slot.desc.IndependentBlendEnable = orig_desc.IndependentBlendEnable;
                slot.desc.RenderTarget[0] = orig_desc.RenderTarget[0];
                slot.last_use = ++g_sdr_shadow_clock;
                slot.shadow = created;
            }
            else
            {
                g_sdr_shadow_cache[target].last_use = ++g_sdr_shadow_clock;
                out_shadow = g_sdr_shadow_cache[target].shadow;
                return true;
            }
        }
    }
    // evicted 在锁外析构释放
    out_shadow = created;
    return out_shadow != nullptr;
}

// 2026-12-21（SDR 方法 A 清理）：
// 锁外复制 device 并取得 immediate context 恢复逻辑原 BlendState；锁内仅清原子与移出 ComPtr；
// 全部 COM Release 在锁外执行，且不得在持 g_control_mutex 期间调用本函数。
void reset_sdr_uialpha_state(bool reset_shader = false, bool clear_bb_srv = true) noexcept
{
    g_sdr_ui_blit_armed.store(false, std::memory_order_release);
    // 2026-12-26：仅在 clear_bb_srv=true（生命周期/重置边界）清空，保留 on_upscale_submit(false,false) 跨帧命中。
    if (clear_bb_srv)
        g_sdr_rtv_cache_clear_req.store(true, std::memory_order_release);
    g_sdr_ui_phase_active.store(false, std::memory_order_release);
    g_sdr_ui_bb_bound.store(false, std::memory_order_release);
    g_sdr_ui_extract_skip.store(false, std::memory_order_release);

    ComPtr<ID3D11BlendState> restore_bs;
    float restore_bf[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    std::uint32_t restore_mask = 0xFFFFFFFFu;
    bool need_restore = false;
    SdrDetachedResources detached;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        need_restore = g_sdr_shadow_bound;
        restore_bs = g_sdr_active_orig_bs;
        restore_bf[0] = g_sdr_active_bf[0];
        restore_bf[1] = g_sdr_active_bf[1];
        restore_bf[2] = g_sdr_active_bf[2];
        restore_bf[3] = g_sdr_active_bf[3];
        restore_mask = g_sdr_active_mask;

        detached.active_orig_bs.Attach(g_sdr_active_orig_bs.Detach());
        g_sdr_active_bf[0] = 1.0f;
        g_sdr_active_bf[1] = 1.0f;
        g_sdr_active_bf[2] = 1.0f;
        g_sdr_active_bf[3] = 1.0f;
        g_sdr_active_mask = 0xFFFFFFFFu;
        g_sdr_active_need_shadow = false;
        g_sdr_shadow_bound = false;

        if (clear_bb_srv)
        {
            detached.bb_srv.Attach(g_sdr_bb_srv.srv.Detach());
            g_sdr_bb_srv.device = nullptr;
            g_sdr_bb_srv.tex_ptr = nullptr;
            g_sdr_bb_srv.srv_fmt = 0;
            g_sdr_bb_srv.w = 0;
            g_sdr_bb_srv.h = 0;
            ++g_sdr_bb_srv_gen;
        }

        if (reset_shader)
        {
            detached.sdr_ui_cs.Attach(g_sdr_uialpha_cs.Detach());
            detached.clear_vs.Attach(g_sdr_clear_vs.Detach());
            detached.clear_ps.Attach(g_sdr_clear_ps.Detach());
            detached.clear_bs.Attach(g_sdr_clear_bs.Detach());
            detached.clear_dss.Attach(g_sdr_clear_dss.Detach());
            detached.clear_rs.Attach(g_sdr_clear_rs.Detach());
            g_sdr_uialpha_cs_dev_failed = false;
            g_sdr_clear_dev_failed = false;
            for (std::size_t i = 0; i < kSdrShadowBlendSlots; ++i)
            {
                detached.shadows[i].Attach(g_sdr_shadow_cache[i].shadow.Detach());
                g_sdr_shadow_cache[i].valid = false;
                g_sdr_shadow_cache[i].device = nullptr;
                g_sdr_shadow_cache[i].desc = D3D11_BLEND_DESC {};
                g_sdr_shadow_cache[i].last_use = 0;
            }
            ++g_sdr_shadow_gen;
        }
    }

    if (need_restore && !g_exiting.load(std::memory_order_acquire))
    {
        OrigOmSetBlendStateFn orig_om_bs =
            g_orig_om_set_blend_state_fn.load(std::memory_order_acquire);
        ComPtr<ID3D11Device> dev;
        {
            std::lock_guard<std::mutex> lock(g_control_mutex);
            dev = g_d3d11_device;
        }
        if (dev && orig_om_bs != nullptr)
        {
            ComPtr<ID3D11DeviceContext> ctx;
            dev->GetImmediateContext(ctx.GetAddressOf());
            if (ctx)
                orig_om_bs(ctx.Get(), restore_bs.Get(), restore_bf, restore_mask);
        }
    }
    // restore_bs 与 detached 在锁外析构（退出期由 SdrDetachedResources 仅 Detach）。
    if (g_exiting.load(std::memory_order_acquire))
        (void)restore_bs.Detach();
}

void invalidate_uialpha_cache(bool reset_shader = false)
{
    g_ui_capture_armed.store(false, std::memory_order_release);
    reset_sdr_uialpha_state(reset_shader);
    ComPtr<ID3D11Texture2D> old_tex;
    ComPtr<ID3D11UnorderedAccessView> old_uav;
    ComPtr<ID3D11ComputeShader> old_cs;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        old_tex.Attach(g_uialpha_d11.Detach());
        old_uav.Attach(g_uialpha_uav.Detach());
        g_uialpha_epoch = 0;
        g_uialpha_w = 0;
        g_uialpha_h = 0;
        ++g_uialpha_generation;
        // 2026-12-24：缓存失效时同步清空主/备选输出与 epoch/尺寸元组。
        clear_uialpha_expected_outputs_locked();
        g_uialpha_frame_ready = false;
        if (reset_shader)
        {
            old_cs.Attach(g_uialpha_cs.Detach());
            g_uialpha_device = nullptr;
            g_uialpha_cs_dev_failed = false;
        }
    }
    // 旧 COM 对象在锁外析构释放；默认保留已编译的 CS 缓存，避免 suspend/状态切换触发 hooked_draw 内 D3DCompile
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    if (reset_shader)
        reset_flip_ts_ring(g_flip_ts_ui);
#endif
}

// ============================================================================
// D3D12 共享句柄缓存与围栏淘汰（调用方必须持有 g_control_mutex）
// ============================================================================

// 回调为空时直接返回（不伪造 UINT64_MAX）；仅当回调给出有效完成值且
// completed >= retire_fence_val 才把资源移入 to_destroy，由调用方锁外释放。
void sweep_retired_locked(std::vector<ComPtr<ID3D12Resource>> &to_destroy)
{
    const GetCompletedFenceFn fn = g_completed_fence_getter.load(std::memory_order_acquire);
    void *user = g_completed_fence_user.load(std::memory_order_acquire);
    if (fn == nullptr)
        return;
    std::uint64_t completed = 0;
    if (!fn(user, completed))
        return;
    for (auto it = g_retired.begin(); it != g_retired.end();)
    {
        if (completed >= it->retire_fence_val)
        {
            to_destroy.push_back(std::move(it->resource));
            it = g_retired.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

bool open_shared_d3d12_locked(SharedD12CacheEntry &entry, ID3D11Texture2D *src_d11,
                              std::uint64_t epoch, std::uint32_t w, std::uint32_t h,
                              std::uint32_t fmt, ComPtr<ID3D12Resource> &out_resource,
                              std::uint64_t gen = 0)
{
    if (g_native_d12 == nullptr || src_d11 == nullptr)
        return false;
    if (entry.resource && entry.d11_texture == src_d11 && entry.epoch == epoch &&
        entry.w == w && entry.h == h && entry.fmt == fmt && entry.gen == gen)
    {
        out_resource = entry.resource;
        return true;
    }

    D3D11_TEXTURE2D_DESC td {};
    src_d11->GetDesc(&td);
    // 0x802 = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE
    const UINT need = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    if ((td.MiscFlags & need) != need)
        return false;

    ComPtr<IDXGIResource1> dxgi_res;
    if (FAILED(src_d11->QueryInterface(IID_PPV_ARGS(&dxgi_res))) || !dxgi_res)
        return false;
    HANDLE handle = nullptr;
    if (FAILED(dxgi_res->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle)) ||
        handle == nullptr)
        return false;
    ComPtr<ID3D12Resource> opened;
    const HRESULT hr = g_native_d12->OpenSharedHandle(handle, IID_PPV_ARGS(&opened));
    CloseHandle(handle);
    if (FAILED(hr) || !opened)
        return false;

    // 旧资源绝不直接释放：带饱和 +1 后的安全围栏值进 g_retired，至少等下一帧 Present 围栏完成后释放。
    if (entry.resource)
    {
        RetiredResource rr;
        rr.resource.Attach(entry.resource.Detach());
        rr.retire_fence_val = compute_retire_fence_val(g_last_v_post);
        g_retired.push_back(std::move(rr));
    }
    entry.resource = std::move(opened);
    entry.d11_texture = src_d11;
    entry.epoch = epoch;
    entry.w = w;
    entry.h = h;
    entry.fmt = fmt;
    entry.gen = gen;
    out_resource = entry.resource;
    return true;
}

// ============================================================================
// sl::Constants / sl::DLSSGOptions 构造
// ============================================================================

void fill_sl_constants(const ConstantsData &cd, sl::Constants &sc) noexcept
{
    auto set_matrix = [](sl::float4x4 &mat, const float *m)
    {
        mat.row[0].x = m[0];
        mat.row[0].y = m[1];
        mat.row[0].z = m[2];
        mat.row[0].w = m[3];
        mat.row[1].x = m[4];
        mat.row[1].y = m[5];
        mat.row[1].z = m[6];
        mat.row[1].w = m[7];
        mat.row[2].x = m[8];
        mat.row[2].y = m[9];
        mat.row[2].z = m[10];
        mat.row[2].w = m[11];
        mat.row[3].x = m[12];
        mat.row[3].y = m[13];
        mat.row[3].z = m[14];
        mat.row[3].w = m[15];
    };
    set_matrix(sc.cameraViewToClip, cd.camera_view_to_clip);
    set_matrix(sc.clipToCameraView, cd.clip_to_camera_view);
    set_matrix(sc.clipToLensClip, cd.m);
    set_matrix(sc.clipToPrevClip, cd.clip_to_prev_clip);
    set_matrix(sc.prevClipToClip, cd.prev_clip_to_clip);
    sc.jitterOffset = sl::float2(cd.jitter[0], cd.jitter[1]);
    sc.mvecScale = sl::float2(cd.mvec_scale[0], cd.mvec_scale[1]);
    sc.cameraPinholeOffset = sl::float2(0.0f, 0.0f);
    sc.cameraPos = sl::float3(cd.camera_pos[0], cd.camera_pos[1], cd.camera_pos[2]);
    sc.cameraUp = sl::float3(cd.camera_up[0], cd.camera_up[1], cd.camera_up[2]);
    sc.cameraRight = sl::float3(cd.camera_right[0], cd.camera_right[1], cd.camera_right[2]);
    sc.cameraFwd = sl::float3(cd.camera_fwd[0], cd.camera_fwd[1], cd.camera_fwd[2]);
    sc.cameraNear = cd.near_z;
    sc.cameraFar = cd.far_z;
    sc.cameraFOV = cd.fov_v;
    sc.cameraAspectRatio = cd.aspect;
    sc.motionVectorsInvalidValue = 0.0f;
    sc.depthInverted = cd.depth_inverted ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    sc.cameraMotionIncluded =
        cd.camera_motion_included ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    sc.motionVectors3D = sl::Boolean::eFalse;
    sc.reset = cd.reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    sc.orthographicProjection = sl::Boolean::eFalse;
    sc.motionVectorsDilated =
        cd.motion_vectors_dilated ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    sc.motionVectorsJittered =
        cd.motion_vectors_jittered ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    sc.minRelativeLinearDepthObjectSeparation = 40.0f;
}

sl::DLSSGMode to_sl_dlssg_mode(Mode m) noexcept
{
    switch (m)
    {
        case Mode::On:
            return sl::DLSSGMode::eOn;
        case Mode::Dynamic:
            return sl::DLSSGMode::eDynamic;
        case Mode::Off:
        default:
            return sl::DLSSGMode::eOff;
    }
}

const char *sl_dlssg_mode_name(sl::DLSSGMode m) noexcept
{
    switch (m)
    {
        case sl::DLSSGMode::eOff:
            return "eOff";
        case sl::DLSSGMode::eOn:
            return "eOn";
        case sl::DLSSGMode::eDynamic:
            return "eDynamic";
        case sl::DLSSGMode::eAuto:
            return "eAuto";
        default:
            return "eOff";
    }
}

static_assert(static_cast<std::uint32_t>(sl::DLSSGQueueParallelismMode::eBlockPresentingClientQueue) == 0u,
              "queueParallelismMode mismatch");

sl::DLSSGOptions build_dlssg_options(sl::DLSSGMode mode, const SwapchainDescSnapshot &sc,
                                     std::uint32_t render_w, std::uint32_t render_h,
                                     std::uint32_t display_w, std::uint32_t display_h,
                                     std::uint32_t hudless_fmt,
                                     std::uint32_t uialpha_fmt = 0u,
                                     std::uint32_t num_frames_to_generate = 1u,
                                     std::uint32_t dynamic_target_fps = 0u) noexcept
{
    sl::DLSSGOptions opts {};
    opts.mode = mode;
    // 2026-12-20：v2.14.16 拒绝 numFramesToGenerate=0（eErrorInvalidParameter 25）；
    // 2026-12-23：固定 eOn 允许 1..5（对应 2x..6x），eOff/eDynamic 恒传 1；上界钳制防止
    // 未来调用点传入 >5 触发 eErrorInvalidParameter。
    opts.numFramesToGenerate =
        (mode == sl::DLSSGMode::eOn && num_frames_to_generate >= 1u)
            ? (num_frames_to_generate <= 5u ? num_frames_to_generate : 5u)
            : 1u;
    opts.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
    opts.numBackBuffers = sc.buffers;
    opts.mvecDepthWidth = render_w;
    opts.mvecDepthHeight = render_h;
    opts.colorWidth = sc.width != 0 ? sc.width : display_w;
    opts.colorHeight = sc.height != 0 ? sc.height : display_h;
    opts.colorBufferFormat = sc.format; // 实际 swapchain desc（post-sanitize，例如 28）
    opts.mvecBufferFormat = kDxgiFormatR16G16Float;
    opts.depthBufferFormat = kDxgiFormatR32Float;
    // 2026-12-20（Stage B）：不支持/关闭时显式置 0（DXGI_FORMAT_UNKNOWN），不残留上帧格式。
    opts.hudLessBufferFormat = hudless_fmt;
    opts.uiBufferFormat = uialpha_fmt;
    // 2026-12-20（DLSS-G Preset B）：HUDless 与 UIAlpha 均就绪且非 eOff 时开启 UIR。
    // 2026-12-23：官方 Dynamic MFG 下同样保持 Preset B UIR 生效。
    opts.enableUserInterfaceRecomposition =
        (mode != sl::DLSSGMode::eOff && hudless_fmt != 0u && uialpha_fmt != 0u)
            ? sl::Boolean::eTrue
            : sl::Boolean::eFalse;
    opts.dynamicTargetFrameRate =
        (mode == sl::DLSSGMode::eDynamic) ? static_cast<float>(dynamic_target_fps) : 0.0f;
    opts.queueParallelismMode = sl::DLSSGQueueParallelismMode::eBlockPresentingClientQueue;
    opts.onErrorCallback = &sl_api_error_callback;
    return opts;
}

// 2026-12-21（P5）：从 build_dlssg_options 的入参构造值语义键（字段与 build 一一对应）。
DlssgOptionsKey make_dlssg_options_key(sl::DLSSGMode mode, const SwapchainDescSnapshot &sc,
                                       std::uint32_t render_w, std::uint32_t render_h,
                                       std::uint32_t display_w, std::uint32_t display_h,
                                       std::uint32_t hudless_fmt,
                                       std::uint32_t uialpha_fmt = 0u,
                                       std::uint32_t num_frames_to_generate = 1u,
                                       std::uint32_t dynamic_target_fps = 0u) noexcept
{
    DlssgOptionsKey k;
    k.valid = true;
    k.viewport_id = 0;
    k.mode = static_cast<std::uint32_t>(mode);
    k.num_frames_to_generate =
        (mode == sl::DLSSGMode::eOn && num_frames_to_generate >= 1u)
            ? (num_frames_to_generate <= 5u ? num_frames_to_generate : 5u)
            : 1u;
    k.dynamic_target_fps =
        (mode == sl::DLSSGMode::eDynamic) ? dynamic_target_fps : 0u;
    k.num_back_buffers = sc.buffers;
    k.render_w = render_w;
    k.render_h = render_h;
    k.color_w = sc.width != 0 ? sc.width : display_w;
    k.color_h = sc.height != 0 ? sc.height : display_h;
    k.color_format = sc.format;
    k.hudless_fmt = hudless_fmt;
    k.uialpha_fmt = uialpha_fmt;
    k.queue_parallelism_mode =
        static_cast<std::uint32_t>(sl::DLSSGQueueParallelismMode::eBlockPresentingClientQueue);
    return k;
}

// 2026-12-21（P5）：统一缓存 helper。命中返回 eOk 不调用；未命中锁外调用 set_options，
// 仅在 res == eOk 且期间 epoch 未变时提交 g_last_submitted_opts（并发失效不覆盖）。
sl::Result submit_dlssg_options_cached(const DlssgOptionsKey &key,
                                       const sl::DLSSGOptions &opt) noexcept
{
    const auto set_options_fn = g_feature_fns.dlssg_set_options;
    if (!key.valid || set_options_fn == nullptr)
        return sl::Result::eErrorMissingProxy;
    std::uint64_t captured_epoch = 0;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        if (g_last_submitted_opts.valid && g_last_submitted_opts == key)
            return sl::Result::eOk;
        captured_epoch = g_opts_epoch;
    }
    const sl::ViewportHandle vp(key.viewport_id);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t prof_set_t0 = diag_qpc_now();
#endif
    const sl::Result res = se_sl_dlssg_set_options(set_options_fn, &vp, &opt);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    record_dlssg_prof_set_options(diag_qpc_delta_us(prof_set_t0, diag_qpc_now()));
#endif
    if (res == sl::Result::eOk)
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        if (dlssg_opts_epoch_still_valid(captured_epoch, g_opts_epoch))
            g_last_submitted_opts = key;
    }
    return res;
}

SwapchainDescSnapshot copy_swapchain_desc()
{
    std::lock_guard<std::mutex> lock(g_control_mutex);
    return g_swapchain_desc;
}

void best_effort_options_off() noexcept
{
    const auto set_options_fn = g_feature_fns.dlssg_set_options;
    if (g_exiting.load(std::memory_order_acquire) ||
        !g_sl_features_ready.load(std::memory_order_acquire) ||
        set_options_fn == nullptr)
        return;
    const SwapchainDescSnapshot sc = copy_swapchain_desc();
    // 2026-12-21（P5）：eOff 是生命周期失效动作 —— 先短加锁失效缓存并捕获 epoch，
    // 锁外下发；返回 eOk 且 epoch 未变时提交 eOff 键，减少后续非 3D 首帧重复下发。
    std::uint64_t captured_epoch = 0;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        invalidate_dlssg_opts_locked();
        captured_epoch = g_opts_epoch;
    }
    sl::DLSSGOptions dopt = build_dlssg_options(sl::DLSSGMode::eOff, sc, 0, 0, 0, 0, 0);
    const sl::ViewportHandle vp(0);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t prof_set_t0 = diag_qpc_now();
#endif
    const sl::Result rr = se_sl_dlssg_set_options(set_options_fn, &vp, &dopt);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    record_dlssg_prof_set_options(diag_qpc_delta_us(prof_set_t0, diag_qpc_now()));
#endif
    if (rr == sl::Result::eOk)
    {
        const DlssgOptionsKey key =
            make_dlssg_options_key(sl::DLSSGMode::eOff, sc, 0, 0, 0, 0, 0, 0);
        std::lock_guard<std::mutex> lock(g_control_mutex);
        if (dlssg_opts_epoch_still_valid(captured_epoch, g_opts_epoch))
            g_last_submitted_opts = key;
    }
}

void latch_disabled(const char *reason, int res) noexcept
{
    g_pcl_ping_msg.store(0u, std::memory_order_release);
    g_pcl_ping_pending.store(false, std::memory_order_release);
    g_ui_capture_armed.store(false, std::memory_order_release);
    reset_sdr_uialpha_state(false);
    bool newly = false;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        if (!g_exiting.load(std::memory_order_relaxed))
        {
            g_frame_sm.on_fatal_error();
            g_cur_token = nullptr;
            clear_primed_state_locked();
            newly = !g_disabled.exchange(true, std::memory_order_acq_rel);
        }
        invalidate_dlssg_opts_locked();
    }
    if (newly)
    {
        const std::string msg = std::string("ngx_dlssg disabled reason=") +
                                (reason != nullptr ? reason : "unknown") +
                                " res=" + std::to_string(res);
        log_msg(1, msg);
    }
    best_effort_options_off();
}

// 2026-12-25（OSD 超分后端热切协同）：热路径无锁统一提交门控。
bool dlssg_submission_allowed() noexcept
{
    return dlssg_should_submit_frame(
        g_active.load(std::memory_order_acquire),
        g_disabled.load(std::memory_order_acquire),
        g_exiting.load(std::memory_order_acquire),
        g_user_fg_enabled.load(std::memory_order_acquire),
        g_upscaler_paused.load(std::memory_order_acquire)) &&
        !g_background_suspend.load(std::memory_order_acquire);
}

// 2026-12-25（OSD 超分后端热切协同）：停用或退让时清理跨帧瞬态捕获状态。
// 调用前提：严禁持有 g_control_mutex（reset_sdr_uialpha_state 内部会短暂锁 g_control_mutex）。
void clear_dlssg_transient_frame_state_unlocked() noexcept
{
    g_ui_capture_armed.store(false, std::memory_order_release);
    g_sdr_ui_blit_armed.store(false, std::memory_order_release);
    clear_all_fusion_flags();
    reset_sdr_uialpha_state(false);
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        clear_uialpha_expected_outputs_locked();
        g_uialpha_frame_ready = false;
    }
}

} // namespace

// ============================================================================
// 运行期公开接口
// ============================================================================

// 2026-12-21（P2/P3）：预取结构与析构 —— 退出期只 Detach()，非退出期正常 Release。
DlssgFlipTargets::~DlssgFlipTargets() noexcept
{
    if (g_exiting.load(std::memory_order_acquire))
    {
        (void)depth_uav.Detach();
        (void)mv_uav.Detach();
    }
}

DlssgHudlessTarget::~DlssgHudlessTarget() noexcept
{
    if (g_exiting.load(std::memory_order_acquire))
        (void)hudless_uav.Detach();
}

void note_dispatch_fusion(bool did_flip, bool hudless_written, bool did_cloth_repair) noexcept
{
    g_did_flip_this_frame.store(did_flip, std::memory_order_release);
    g_hudless_written_this_frame.store(hudless_written, std::memory_order_release);
    g_did_cloth_repair_this_frame.store(did_cloth_repair, std::memory_order_release);
}

bool is_active() noexcept
{
    return g_active.load(std::memory_order_acquire);
}

bool is_runtime_active() noexcept
{
    return dlssg_submission_allowed();
}

bool is_upscaler_paused() noexcept
{
    return g_upscaler_paused.load(std::memory_order_acquire);
}

std::uint32_t last_presented_frames() noexcept
{
    if (!dlssg_submission_allowed())
        return 1u;
    return clamp_presented_frames(g_last_presented_frames.load(std::memory_order_acquire));
}

std::uint32_t pcl_ping_message() noexcept
{
    return g_pcl_ping_msg.load(std::memory_order_acquire);
}

void on_pcl_ping_message() noexcept
{
    // 2026-12-27（DLSS-G PCL Ping 握手）：WndProc 热路径仅做无锁原子写，零锁、零日志、零 Streamline 调用。
    if (!g_active.load(std::memory_order_acquire) ||
        g_disabled.load(std::memory_order_acquire) ||
        g_exiting.load(std::memory_order_acquire))
        return;
    g_pcl_ping_pending.store(true, std::memory_order_release);
    g_pcl_ping_rx_count.fetch_add(1u, std::memory_order_relaxed);
}

void set_upscaler_paused(bool paused) noexcept
{
    const bool prev = g_upscaler_paused.exchange(paused, std::memory_order_acq_rel);
    if (paused)
        g_last_presented_frames.store(1u, std::memory_order_release);
    if (prev != paused)
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        invalidate_dlssg_opts_locked();
        g_temporal_reset.mark_discontinuity();
        g_camera_history.clear();
    }
    // 2026-12-25：暂停时在锁外清空已武装捕获与残留 UIAlpha 期望输出，防止跨后端期误消费。
    if (paused)
        clear_dlssg_transient_frame_state_unlocked();
}

void set_reflex_boost(bool boost) noexcept
{
    if (g_xefg_native_mode.load(std::memory_order_relaxed))
        xefg_native::set_low_latency_boost(boost);
    if (g_reflex_boost.exchange(boost, std::memory_order_acq_rel) != boost)
        g_reflex_opts_dirty.store(true, std::memory_order_release);
}

bool is_reflex_boost() noexcept
{
    return g_sl_features_ready.load(std::memory_order_acquire)
               ? g_applied_reflex_boost.load(std::memory_order_acquire)
               : g_reflex_boost.load(std::memory_order_acquire);
}

MfgCapabilities mfg_capabilities() noexcept
{
    std::lock_guard<std::mutex> lock(g_control_mutex);
    return g_mfg_caps;
}

void set_dilate_mv_config(const DilateMvConfig &cfg) noexcept
{
    std::uint32_t packed = 0u;
    if (cfg.mode == DilateMvMode::Auto)
    {
        packed = kDilateMvAutoPacked;
    }
    else if (cfg.mode == DilateMvMode::Manual &&
             cfg.manual_radius >= 1u && cfg.manual_radius <= kMaxDilateMvRadius)
    {
        packed = cfg.manual_radius;
    }
    g_dilate_mv_packed.store(packed, std::memory_order_release);
}

void set_trans_outline_mv_repair(bool enable) noexcept
{
    g_trans_outline_mv_repair.store(enable, std::memory_order_release);
}

bool trans_outline_mv_repair_enabled() noexcept
{
    return g_trans_outline_mv_repair.load(std::memory_order_acquire);
}

DilateMvConfig dilate_mv_config() noexcept
{
    const std::uint32_t packed = g_dilate_mv_packed.load(std::memory_order_acquire);
    if (packed == kDilateMvAutoPacked)
        return { DilateMvMode::Auto, 0u };
    if (packed >= 1u && packed <= kMaxDilateMvRadius)
        return { DilateMvMode::Manual, packed };
    return { DilateMvMode::Off, 0u };
}

// 2026-12-24（重叠期 passthrough 输出备选）：无锁早退；仅活跃期持叶子锁记录同帧备选输出纹理。
// 不检查 g_ui_capture_armed/g_sdr_ui_blit_armed：同帧绘制顺序可能 passthrough 先于 on_upscale_submit 武装。
void note_passthrough_output(const void *output_tex) noexcept
{
    if (output_tex == nullptr || !dlssg_submission_allowed())
        return;
    std::lock_guard<std::mutex> lock(g_uialpha_mutex);
    g_uialpha_expected_outputs.add_alt(output_tex);
}

// 2026-12-21（P3）：调用方在获取 Ngx12Backend::g_mutex 之前调用；只读池元信息 + 叶子锁内取缓存。
bool prepare_flip_depth_mv_uavs(DlssgFlipTargets &out) noexcept
{
    // 2026-12-27（审计 Batch B）：先判提交门控与同帧已接受标记，再取池元信息锁与 g_control_mutex。
    if (!dlssg_submission_allowed() || g_frame_3d_accepted.load(std::memory_order_acquire))
        return false;
    const std::uint32_t bank = current_input_bank();
    std::uint64_t epoch = 0;
    std::uint32_t rw = 0;
    std::uint32_t rh = 0;
    const bool got_meta = ngx12::is_routed()
                              ? ngx12::copy_dlssg_pool_meta(epoch, rw, rh)
                              : ngx::copy_dlssg_pool_meta(epoch, rw, rh);
    if (!got_meta || rw == 0u || rh == 0u)
        return false;
    ComPtr<ID3D11Device> dev;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        dev = g_d3d11_device;
    }
    if (!dev)
        return false;
    if (!ensure_flip_device_bound(dev.Get()))
        return false;
    PoolSnapshotLocal snap {};
    snap.pool_epoch = epoch;
    snap.render_w = rw;
    snap.render_h = rh;
    ComPtr<ID3D11Texture2D> td;
    ComPtr<ID3D11Texture2D> tm;
    ComPtr<ID3D11UnorderedAccessView> du;
    ComPtr<ID3D11UnorderedAccessView> mu;
    if (!ensure_flipped_depth_mv_textures(dev.Get(), snap, bank, td, tm, du, mu))
        return false;
    if (!du || !mu)
        return false;
    out.valid = true;
    out.dev = dev.Get();
    out.epoch = epoch;
    out.w = rw;
    out.h = rh;
    out.depth_uav = du;
    out.mv_uav = mu;
    return true;
}

bool hudless_capture_needed() noexcept
{
    return !g_xefg_native_mode.load(std::memory_order_acquire) || xefg_native::needs_hudless();
}

// 2026-12-21（P2-2B）：HUDLess 目标来自上一帧 on_post_dispatch_pre_overlay 的缓存；
// 调用方在 Ngx12Backend::g_mutex 之外调用，仅叶子锁读缓存。
bool prepare_hudless_uav(DlssgHudlessTarget &out) noexcept
{
    if (!dlssg_submission_allowed() || !hudless_capture_needed() ||
        g_frame_3d_accepted.load(std::memory_order_acquire))
        return false;
    const std::uint32_t bank = current_input_bank();
    std::lock_guard<std::mutex> lock(g_pre_overlay_mutex);
    if (!g_hudless_valid[bank] || !g_hudless_uav[bank] || g_hudless_device == nullptr ||
        g_hudless_w[bank] == 0u || g_hudless_h[bank] == 0u || g_hudless_fmt[bank] == 0u)
        return false;
    out.valid = true;
    out.dev = g_hudless_device;
    out.epoch = g_hudless_epoch[bank];
    out.w = g_hudless_w[bank];
    out.h = g_hudless_h[bank];
    out.fmt = g_hudless_fmt[bank];
    out.hudless_uav = g_hudless_uav[bank];
    return true;
}


void set_pool_exporter(PoolExportFn fn, void *user) noexcept
{
    g_pool_exporter_user.store(user, std::memory_order_release);
    g_pool_exporter.store(fn, std::memory_order_release);
}

void set_completed_fence_getter(GetCompletedFenceFn fn, void *user) noexcept
{
    g_completed_fence_user.store(user, std::memory_order_release);
    g_completed_fence_getter.store(fn, std::memory_order_release);
}

void set_on_activated_callback(void (*fn)()) noexcept
{
    g_on_activated_callback.store(fn, std::memory_order_release);
}

void set_conflict_probe(PrecheckInput (*fn)()) noexcept
{
    g_conflict_probe.store(fn, std::memory_order_release);
}

void set_log_callback(void (*fn)(int level, const char *msg)) noexcept
{
    g_log_callback.store(fn, std::memory_order_release);
    xefg_native::set_log_callback(fn);
}

void set_xefg_mode(bool enabled) noexcept
{
    g_xefg_native_mode.store(enabled, std::memory_order_release);
}

bool is_xefg_mode() noexcept
{
    return g_xefg_native_mode.load(std::memory_order_acquire);
}

void set_xefg_config(const xefg_native::Config &cfg) noexcept
{
    xefg_native::set_config(cfg);
}

void set_xefg_antilag2_max_fps(std::uint32_t max_fps) noexcept
{
    xefg_native::set_antilag2_max_fps(max_fps);
}

void set_xefg_soft_low_latency(bool enabled) noexcept
{
    xefg_native::set_soft_low_latency(enabled);
}

std::string xefg_active_mode_label()
{
    return xefg_native::active_mode_label();
}

int xefg_active_low_latency_kind() noexcept
{
    return xefg_native::active_low_latency_kind();
}

bool xefg_is_reflex_boost_active() noexcept
{
    return xefg_native::is_reflex_boost_active();
}

void reset_xefg_on_fallback() noexcept
{
    const bool was_xefg = g_xefg_native_mode.exchange(false, std::memory_order_acq_rel);
    if (!was_xefg)
        return;
    g_input_bank_idx.store(0u, std::memory_order_release);
    g_hudless_ready_this_frame.store(false, std::memory_order_release);
    xefg_native::sl_shutdown();
    g_sl_loaded.store(false, std::memory_order_release);
    g_sl_shutdown_done.store(false, std::memory_order_release);
    g_sl_features_ready.store(false, std::memory_order_release);
    g_sl_d3d_device.store(nullptr, std::memory_order_release);
    std::vector<ComPtr<ID3D12Resource>> bank1_to_destroy;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        g_precheck_allow.store(false, std::memory_order_release);
        g_precheck_done.store(true, std::memory_order_release);
        g_core = SlCoreFns {};
        g_feature_fns = SlFeatureFns {};
        auto collect_bank1 = [&bank1_to_destroy](SharedD12CacheEntry &entry)
        {
            if (entry.resource)
                bank1_to_destroy.push_back(std::move(entry.resource));
            entry = SharedD12CacheEntry {};
        };
        collect_bank1(g_d12_depth[1]);
        collect_bank1(g_d12_motion[1]);
        collect_bank1(g_d12_hudless[1]);
        invalidate_dlssg_opts_locked();
        g_caps_logged_this_swapchain = false;
        g_mfg_caps = MfgCapabilities {};
        g_mfg_adjust_logged_this_swapchain = false;
        g_mfg_probe_attempted_this_swapchain = false;
    }
    bank1_to_destroy.clear();
    // 锁外清空 HUDLess / Flip 两槽缓存，彻底释放 XeFG 模式可能已分配的槽 1 显存。
    invalidate_hudless_cache();
    invalidate_flip_cache();
}

void set_mfg_config(const MfgConfig &cfg) noexcept
{
    bool want_on = false;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        const bool changed =
            (g_mfg_config.mode != cfg.mode ||
             g_mfg_config.num_frames_to_generate != cfg.num_frames_to_generate ||
             g_mfg_config.dynamic_target_fps != cfg.dynamic_target_fps);
        const bool prev_on = (g_mfg_config.mode != Mode::Off);
        want_on = (cfg.mode != Mode::Off);
        g_mfg_config = cfg;
        g_user_fg_enabled.store(want_on, std::memory_order_release);
        if (!want_on)
        {
            g_last_presented_frames.store(1u, std::memory_order_release);
            g_presented_warmup_probes = 0u;
        }
        if (changed)
        {
            // 2026-12-27：热切倍率/模式时解除旧失败锁存与调整日志去重；
            // 未探测成功过则允许重新探测硬件能力，防止旧失败态阻断新模式。
            g_mfg_caps.fallback_2x_latched = false;
            g_mfg_adjust_logged_this_swapchain = false;
            if (!g_mfg_caps.probed)
                g_mfg_probe_attempted_this_swapchain = false;
            invalidate_dlssg_opts_locked();
        }
        if (prev_on != want_on)
        {
            g_temporal_reset.mark_discontinuity();
            g_camera_history.clear();
        }
    }
    // 2026-12-25：必须在释放 g_control_mutex 后清理瞬态帧状态，避免与 reset_sdr_uialpha_state 内部取锁死锁。
    if (!want_on)
        clear_dlssg_transient_frame_state_unlocked();
}

void add_extra_plugin_dir(const wchar_t *dir)
{
    if (dir == nullptr || dir[0] == L'\0')
        return;
    wchar_t full[MAX_PATH * 2] {};
    const DWORD n = GetFullPathNameW(dir, static_cast<DWORD>(sizeof(full) / sizeof(full[0])), full, nullptr);
    if (n == 0 || n >= sizeof(full) / sizeof(full[0]))
        return;
    std::wstring norm(full, n);
    while (norm.size() > 3u && (norm.back() == L'\\' || norm.back() == L'/'))
        norm.pop_back();
    if (norm.empty())
        return;
    std::lock_guard<std::mutex> lock(g_control_mutex);
    for (const std::wstring &e : g_extra_plugin_dirs)
    {
        if (_wcsicmp(e.c_str(), norm.c_str()) == 0)
            return;
    }
    g_extra_plugin_dirs.push_back(std::move(norm));
}

bool evaluate_precheck() noexcept
{
    if (g_precheck_done.load(std::memory_order_acquire))
        return g_precheck_allow.load(std::memory_order_acquire);

    if (g_xefg_native_mode.load(std::memory_order_acquire))
    {
        std::wstring xefg_dir;
        std::wstring xefg_xess;
        const bool xefg_ok = xefg_native::check_runtime_files(xefg_dir, xefg_xess);
        bool newly_evaluated = false;
        {
            std::lock_guard<std::mutex> lock(g_control_mutex);
            if (!g_precheck_done.load(std::memory_order_relaxed))
            {
                g_precheck_allow.store(xefg_ok, std::memory_order_release);
                g_precheck_done.store(true, std::memory_order_release);
                newly_evaluated = true;
            }
        }
        if (newly_evaluated && !g_exiting.load(std::memory_order_acquire))
        {
            if (xefg_ok)
                log_msg(3, "xefg_native precheck allow=1");
            else
                log_msg(2, "xefg_native precheck allow=0 reason=runtime_files_missing");
        }
        return g_precheck_allow.load(std::memory_order_acquire);
    }

    // 锁外完成探针与本地 DLL 校验（均含文件 I/O，不持控制锁）。
    PrecheckInput in {};
    PrecheckInput (*probe)() = g_conflict_probe.load(std::memory_order_acquire);
    if (probe != nullptr)
        in = probe();

    std::wstring dir;
    const bool files_present = check_runtime_files(dir);
    const bool version_match = files_present ? check_interposer_version(dir) : false;
    in.runtime_files_present = files_present;
    in.runtime_version_match = version_match;

    const PrecheckDecision decision = decide_precheck(in);
    bool newly_evaluated = false;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        if (!g_precheck_done.load(std::memory_order_relaxed))
        {
            g_precheck_allow.store(decision.allow, std::memory_order_release);
            g_precheck_done.store(true, std::memory_order_release);
            newly_evaluated = true;
        }
    }
    if (newly_evaluated && !decision.allow &&
        !g_exiting.load(std::memory_order_acquire))
    {
        log_msg(3, std::string("ngx_dlssg yield reason=") +
                       precheck_reason_token(decision.reason));
    }
    return g_precheck_allow.load(std::memory_order_acquire);
}

bool precheck_allow() noexcept
{
    if (!g_precheck_done.load(std::memory_order_acquire))
        return evaluate_precheck();
    return g_precheck_allow.load(std::memory_order_acquire);
}

bool init_streamline_swapchain(void *native_factory, void *native_d12, const void *d12_desc,
                               void *hwnd, const void *fs_desc, void *restrict_out,
                               void **out_proxy_d12, void **out_proxy_queue,
                               void **out_proxy_factory, void **out_real_sc,
                               std::int32_t *out_hr) noexcept
{
    if (out_hr != nullptr)
        *out_hr = static_cast<std::int32_t>(E_FAIL);
    if (out_proxy_d12 != nullptr)
        *out_proxy_d12 = nullptr;
    if (out_proxy_queue != nullptr)
        *out_proxy_queue = nullptr;
    if (out_proxy_factory != nullptr)
        *out_proxy_factory = nullptr;
    if (out_real_sc != nullptr)
        *out_real_sc = nullptr;

    if (native_factory == nullptr || native_d12 == nullptr || d12_desc == nullptr ||
        hwnd == nullptr || out_proxy_d12 == nullptr || out_proxy_queue == nullptr ||
        out_proxy_factory == nullptr || out_real_sc == nullptr || out_hr == nullptr)
    {
        if (out_hr != nullptr)
            *out_hr = static_cast<std::int32_t>(E_INVALIDARG);
        return false;
    }
    if (g_exiting.load(std::memory_order_acquire))
        return false;

    // 清除上一次未消费的暂存描述，确保失败时不留下陈旧真实描述。
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        g_pending_real_sc_desc = PendingRealSwapchainDesc {};
    }

    if (!ensure_streamline_loaded())
    {
        NGX_DLSSG_LOG_ONCE(1, dlssg_init_load_failed,
                           std::string("ngx_dlssg init_failed step=ensure_streamline_loaded"));
        *out_hr = static_cast<std::int32_t>(E_FAIL);
        return false;
    }

    // slSetD3DDevice（同设备幂等；换设备重设）与 feature 函数绑定（需在 setD3DDevice 之后）。
    // swapchain 创建位于渲染线程且早于任何帧回调；此处不持任何锁调用 Streamline。
    if (g_sl_d3d_device.load(std::memory_order_acquire) != native_d12 ||
        !g_sl_features_ready.load(std::memory_order_acquire))
    {
        sl::Result r = se_sl_set_d3d_device(g_core.set_d3d_device, native_d12);
        if (r != sl::Result::eOk)
        {
            log_msg(1, "ngx_dlssg init_failed step=slSetD3DDevice res=" +
                           std::to_string(static_cast<int>(r)));
            *out_hr = static_cast<std::int32_t>(E_FAIL);
            return false;
        }
        g_sl_d3d_device.store(native_d12, std::memory_order_release);
        g_sl_features_ready.store(false, std::memory_order_release);
        g_applied_reflex_boost.store(false, std::memory_order_release);
        g_pcl_ping_msg.store(0u, std::memory_order_release);
        g_pcl_ping_pending.store(false, std::memory_order_release);
        // 2026-12-21（P5）：D3D 设备重绑 → 选项缓存与采样门控全量失效（不持叶子锁）。
        {
            std::lock_guard<std::mutex> lock(g_control_mutex);
            invalidate_dlssg_opts_locked();
        }

        if (!resolve_feature_functions())
        {
            *out_hr = static_cast<std::int32_t>(E_FAIL);
            return false;
        }

        // 2026-12-25（Reflex Boost 热切）：先清脏再读目标，避免建链与热切并发时丢更新。
        // frameLimitUs=0、useMarkersToOptimize=false；失败仅告警不阻断。
        (void)g_reflex_opts_dirty.exchange(false, std::memory_order_acq_rel);
        const bool boost = g_reflex_boost.load(std::memory_order_acquire);
        (void)apply_sl_reflex_options(boost, "reflex_opts");
        configure_sl_pcl_ping();
        g_sl_features_ready.store(true, std::memory_order_release);
    }

    // 1) 升级 D3D12 设备 → 代理设备；同指针时 slUpgradeInterface 不新增引用，需 AddRef 取得所有权。
    // 2026-12-27（审计 Batch C 探针实测，RTX 4070 SUPER / SL v2.14.16）：
    // same_ptr=0 时返回独立代理 rc=1 并对原生对象 +1，Release()->0 精确归还原生引用，所有权配平。
    void *upg_d12 = native_d12;
    sl::Result r = se_sl_upgrade_interface(g_core.upgrade_interface, &upg_d12);
    if (r != sl::Result::eOk || upg_d12 == nullptr)
    {
        log_msg(1, "ngx_dlssg init_failed step=upgrade_d12 res=" +
                       std::to_string(static_cast<int>(r)));
        *out_hr = static_cast<std::int32_t>(E_FAIL);
        return false;
    }
    ID3D12Device *raw_proxy_d12 = reinterpret_cast<ID3D12Device *>(upg_d12);
    if (upg_d12 == native_d12)
        raw_proxy_d12->AddRef();
    ComPtr<ID3D12Device> local_proxy_d12;
    local_proxy_d12.Attach(raw_proxy_d12);

    // 2) 必须由 proxy 设备建队列（触发 Streamline eID3D12Device_CreateCommandQueue Hook），
    //    不得复用原生队列（手动升级要求由 proxy 设备创建呈现队列）。
    D3D12_COMMAND_QUEUE_DESC qd {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    qd.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    qd.NodeMask = 0;
    ID3D12CommandQueue *raw_queue = nullptr;
    const HRESULT q_hr = se_d12_create_command_queue(local_proxy_d12.Get(), &qd, &raw_queue);
    if (FAILED(q_hr) || raw_queue == nullptr)
    {
        log_msg(1, "ngx_dlssg init_failed step=create_queue hr=" +
                       std::to_string(static_cast<std::int32_t>(q_hr)));
        *out_hr = static_cast<std::int32_t>(FAILED(q_hr) ? q_hr : E_FAIL);
        return false;
    }
    ComPtr<ID3D12CommandQueue> local_queue;
    local_queue.Attach(raw_queue);

    // 3) 升级 DXGI 工厂。
    // 2026-12-27（审计 Batch C 探针实测，RTX 4070 SUPER / SL v2.14.16）：
    // same_ptr=0 时返回独立代理 rc=1 并对原生对象 +1，Release()->0 精确归还原生引用，所有权配平。
    void *upg_factory = native_factory;
    r = se_sl_upgrade_interface(g_core.upgrade_interface, &upg_factory);
    if (r != sl::Result::eOk || upg_factory == nullptr)
    {
        log_msg(1, "ngx_dlssg init_failed step=upgrade_factory res=" +
                       std::to_string(static_cast<int>(r)));
        *out_hr = static_cast<std::int32_t>(E_FAIL);
        return false;
    }
    IDXGIFactory2 *raw_proxy_factory = reinterpret_cast<IDXGIFactory2 *>(upg_factory);
    if (upg_factory == native_factory)
        raw_proxy_factory->AddRef();
    ComPtr<IDXGIFactory2> local_proxy_factory;
    local_proxy_factory.Attach(raw_proxy_factory);

    // 4) 用代理工厂 + 代理队列建真实交换链（禁止 fresh_factory 兜底）。
    IDXGISwapChain1 *raw_sc = nullptr;
    const HRESULT sc_hr = se_factory_create_swapchain_for_hwnd(
        local_proxy_factory.Get(), local_queue.Get(), static_cast<HWND>(hwnd),
        static_cast<const DXGI_SWAP_CHAIN_DESC1 *>(d12_desc),
        static_cast<const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *>(fs_desc),
        static_cast<IDXGIOutput *>(restrict_out), &raw_sc);
    if (FAILED(sc_hr) || raw_sc == nullptr)
    {
        log_msg(1, "ngx_dlssg init_failed step=create_swapchain hr=" +
                       std::to_string(static_cast<std::int32_t>(sc_hr)));
        *out_hr = static_cast<std::int32_t>(FAILED(sc_hr) ? sc_hr : E_FAIL);
        return false;
    }
    ComPtr<IDXGISwapChain1> local_sc1;
    local_sc1.Attach(raw_sc);

    // 确认 Streamline 实际交换链支持 IDXGISwapChain4（GetCurrentBackBufferIndex / Present1）。
    ComPtr<IDXGISwapChain4> local_sc4;
    if (FAILED(local_sc1.As(&local_sc4)) || !local_sc4)
    {
        log_msg(1, "ngx_dlssg init_failed step=qi_swapchain4");
        *out_hr = static_cast<std::int32_t>(E_FAIL);
        return false;
    }

    // 2026-12-20（复审 MAJOR-1）：在此处从真实交换链（local_sc4，即调用方保存的 m_real_sc
    // 同一对象）读取 post-sanitize 描述并暂存给 on_swapchain_created；不能用
    // proxy_swapchain->GetDesc1，后者返回游戏伪装 m_game_desc1（pre-sanitize _SRGB 格式与 1/2 buffer）。
    const DXGI_SWAP_CHAIN_DESC1 *fallback_desc =
        static_cast<const DXGI_SWAP_CHAIN_DESC1 *>(d12_desc);
    DXGI_SWAP_CHAIN_DESC1 real_desc {};
    const HRESULT desc_hr = se_swapchain4_get_desc1(local_sc4.Get(), &real_desc);
    const DXGI_SWAP_CHAIN_DESC1 &src_desc = SUCCEEDED(desc_hr) ? real_desc : *fallback_desc;
    SwapchainDescSnapshot pending_snap {};
    pending_snap.width = src_desc.Width != 0u ? src_desc.Width : fallback_desc->Width;
    pending_snap.height = src_desc.Height != 0u ? src_desc.Height : fallback_desc->Height;
    pending_snap.format = static_cast<std::uint32_t>(
        src_desc.Format != DXGI_FORMAT_UNKNOWN ? src_desc.Format : fallback_desc->Format);
    pending_snap.buffers =
        src_desc.BufferCount != 0u ? src_desc.BufferCount : fallback_desc->BufferCount;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        if (!g_exiting.load(std::memory_order_relaxed) &&
            (pending_snap.width != 0u || pending_snap.height != 0u ||
             pending_snap.format != 0u || pending_snap.buffers != 0u))
        {
            g_pending_real_sc_desc.desc = pending_snap;
            g_pending_real_sc_desc.valid = true;
        }
    }

    // 全部成功后才转移所有权；此前任一步失败由局部 ComPtr 完整回滚。
    *out_proxy_d12 = local_proxy_d12.Detach();
    *out_proxy_queue = local_queue.Detach();
    *out_proxy_factory = local_proxy_factory.Detach();
    *out_real_sc = local_sc1.Detach();
    *out_hr = static_cast<std::int32_t>(S_OK);
    return true;
}

void on_swapchain_created(void *d3d11_device, void *d3d12_native_dev,
                          void *proxy_swapchain) noexcept
{
    g_cur_frame_fg_active.store(false, std::memory_order_release);
    g_vsync_unsupported_for_fg.store(false, std::memory_order_release);
    if (g_exiting.load(std::memory_order_acquire))
        return;

    std::uint32_t log_w = 0;
    std::uint32_t log_h = 0;
    std::uint32_t log_fmt = 0;
    std::uint32_t log_bufs = 0;
    {
        ComPtr<ID3D11Device> old_d11;
        ComPtr<ID3D12Device> old_d12;
        std::vector<ComPtr<ID3D12Resource>> to_destroy;
        {
            std::lock_guard<std::mutex> lock(g_control_mutex);
            if (g_exiting.load(std::memory_order_relaxed))
                return;

            // 2026-12-27（审计 Batch B）：调用方重建交换链前已销毁/排空旧交换链；
            // 旧资源不再带旧时间线 v_post 入 g_retired（重置 g_last_v_post=0 后会跨时间线错配滞留），
            // 统一移入 to_destroy 并在锁外先于 old_d12 析构释放。
            auto collect_entry = [&to_destroy](SharedD12CacheEntry &entry)
            {
                if (entry.resource)
                    to_destroy.push_back(std::move(entry.resource));
                entry = SharedD12CacheEntry {};
            };
            for (std::uint32_t b = 0u; b < kInputBankCount; ++b)
            {
                collect_entry(g_d12_depth[b]);
                collect_entry(g_d12_motion[b]);
                collect_entry(g_d12_hudless[b]);
            }
            collect_entry(g_d12_uialpha);
            for (auto &rr : g_retired)
                to_destroy.push_back(std::move(rr.resource));
            g_retired.clear();
            g_uialpha_tagged_prev = false;
            g_uialpha_opt_fail_streak.store(0, std::memory_order_relaxed);
            g_uialpha_sticky_disabled.store(false, std::memory_order_release);

            old_d11.Attach(g_d3d11_device.Detach());
            old_d12.Attach(g_native_d12.Detach());
            g_d3d11_device = static_cast<ID3D11Device *>(d3d11_device);
            g_native_d12 = static_cast<ID3D12Device *>(d3d12_native_dev);
            g_proxy_swapchain = proxy_swapchain;
            g_swapchain_desc = SwapchainDescSnapshot {};
            // 2026-12-20（复审 MAJOR-1）：优先消费 init_streamline_swapchain 从真实交换链
            // 读出的 post-sanitize 描述；仅当未暂存/无效时才回退 proxy_swapchain->GetDesc1。
            if (g_pending_real_sc_desc.valid)
            {
                g_swapchain_desc = g_pending_real_sc_desc.desc;
                g_pending_real_sc_desc = PendingRealSwapchainDesc {};
            }
            else if (proxy_swapchain != nullptr)
            {
                DXGI_SWAP_CHAIN_DESC1 desc {};
                if (SUCCEEDED(static_cast<IDXGISwapChain1 *>(proxy_swapchain)->GetDesc1(&desc)))
                {
                    g_swapchain_desc.width = desc.Width;
                    g_swapchain_desc.height = desc.Height;
                    g_swapchain_desc.format = static_cast<std::uint32_t>(desc.Format);
                    g_swapchain_desc.buffers = desc.BufferCount;
                }
            }

            // 新建/重建交换链：重置帧状态，但保留已锁存的 disabled 位。
            const bool keep_disabled = g_disabled.load(std::memory_order_relaxed);
            g_frame_sm = FrameStateMachine {};
            g_frame_sm.disabled = keep_disabled;
            // 2026-12-31（N 卡 DLSS-G 后台/失焦挂起）：新交换链复位后台标志（静默，不打印 active=0）；
            // 新代理首帧会强制回调重新同步；同一代理 ResizeBuffers 不走本函数，保留原标志。
            g_background_suspend.store(false, std::memory_order_release);
            g_pool_share_failed.store(false, std::memory_order_release);
            g_last_v_post = 0;
            g_cur_token = nullptr;
            clear_primed_state_locked();
            g_last_dims = FrameDimsCache {};
            // 2026-12-21（P5）：交换链重建 → 选项缓存与采样门控全量失效。
            g_last_presented_frames.store(1u, std::memory_order_release);
            invalidate_dlssg_opts_locked();
            g_temporal_reset.reset_all();
            g_camera_history.clear();
            g_caps_logged_this_swapchain = false;
            g_mfg_caps = MfgCapabilities {};
            g_mfg_adjust_logged_this_swapchain = false;
            g_mfg_probe_attempted_this_swapchain = false;
            g_temporal_reset_log_count.store(0, std::memory_order_relaxed);
            log_w = g_swapchain_desc.width;
            log_h = g_swapchain_desc.height;
            log_fmt = g_swapchain_desc.format;
            log_bufs = g_swapchain_desc.buffers;
        }
        // 旧设备引用在锁外析构（不持锁做 COM Release）。
    }

    g_input_bank_idx.store(0u, std::memory_order_release);
    g_hudless_ready_this_frame.store(false, std::memory_order_release);
    g_active.store(true, std::memory_order_release);
    clear_all_fusion_flags();
    g_frame_3d_accepted.store(false, std::memory_order_release);
    g_frame_queried_presented.store(0u, std::memory_order_release);
    // 在 g_control_mutex 之外清理 HUDLess / UIAlpha 缓存（叶子锁，无嵌套）。
    invalidate_hudless_cache();
    invalidate_uialpha_cache();
    clear_staged_snap(false);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    reset_flip_ts_ring(g_flip_ts_dm);
    reset_flip_ts_ring(g_flip_ts_hudless);
    reset_flip_ts_ring(g_flip_ts_ui);
#endif

    log_msg(3, "ngx_dlssg activated size=" + std::to_string(log_w) + "x" +
                   std::to_string(log_h) + " fmt=" + std::to_string(log_fmt) +
                   " buffers=" + std::to_string(log_bufs));

    // 触发一次激活回调（由调用方注册，例如让 ngx_reflex 让位；回调本身幂等）。
    void (*activated)() = g_on_activated_callback.load(std::memory_order_acquire);
    if (activated != nullptr)
        activated();
}

void on_upscale_submit(const void *input, void *context) noexcept
{
    if (!dlssg_submission_allowed())
    {
        clear_all_fusion_flags();
        g_ui_capture_armed.store(false, std::memory_order_release);
        g_sdr_ui_blit_armed.store(false, std::memory_order_release);
        return;
    }
    // 2026-12-27（审计 Batch B）：同帧已接受一次 3D 提交时立即早退，
    // 防止二次派发走兜底翻转 CS 覆写已打 eValidUntilPresent tag 的共享纹理。
    if (g_frame_3d_accepted.load(std::memory_order_acquire))
    {
        // 2027-01-02（角色界面重叠）：优先新实例时 9 次进入均有同帧两次 SR 成功，另见 uir_switch。
        // 非 SDR 最终合成可能采样第二路，仅补记输出身份，仍由首路提交 FG。HDR10 实测 11 次进入未再见 uir_switch。
        const auto *second = static_cast<const ffx::FrameInput *>(input);
        if (second != nullptr && g_ui_capture_armed.load(std::memory_order_acquire) &&
            second->output_target != nullptr)
        {
            std::lock_guard<std::mutex> lock(g_uialpha_mutex);
            g_uialpha_expected_outputs.add_duplicate_output(
                second->output_target, second->display_w, second->display_h,
                g_uialpha_expected_w, g_uialpha_expected_h,
                g_frame_3d_accepted.load(std::memory_order_acquire),
                g_ui_capture_armed.load(std::memory_order_acquire));
        }
        g_did_flip_this_frame.store(false, std::memory_order_release);
        g_did_cloth_repair_this_frame.store(false, std::memory_order_release);
        return;
    }
    // 2026-12-30（XeFG 双缓冲共享输入）：入口一次性快照当前槽号，整函数严格共用同一 bank。
    const std::uint32_t bank = current_input_bank();

    // 1) 2026-12-21（P6）：优先消费同帧 on_post_dispatch_pre_overlay 暂存的池快照；
    //    只有未命中或 epoch/exporter_user 错配时才回退调用 exporter。
    //    入口两个局部对象必须全新为空：锁内 move 赋值才不会有旧 ComPtr 的 Release。
    PoolSnapshotLocal snap {};
    PoolSnapshotLocal stale {};
    bool pool_valid = false;
    const PoolExportFn exporter = g_pool_exporter.load(std::memory_order_acquire);
    void *exporter_user = g_pool_exporter_user.load(std::memory_order_acquire);
    std::uint64_t cur_epoch = 0;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        cur_epoch = g_last_dims.pool_epoch;
    }
    bool staged_hit = false;
    {
        std::lock_guard<std::mutex> lock(g_pre_overlay_mutex);
        if (g_staged_snap.valid && g_staged_snap.epoch == cur_epoch &&
            g_staged_snap.exporter_user == exporter_user)
        {
            snap = std::move(g_staged_snap.snap);
            g_staged_snap.valid = false;
            staged_hit = true;
        }
        else if (g_staged_snap.valid)
        {
            stale = std::move(g_staged_snap.snap);
            g_staged_snap.valid = false;
        }
    }
    release_or_detach_snap(stale, false);
    if (staged_hit)
    {
        pool_valid = snap.pool_valid;
        if (snap.pool_share_failed)
            g_pool_share_failed.store(true, std::memory_order_release);
    }
    else if (exporter != nullptr && exporter(exporter_user, &snap))
    {
        pool_valid = snap.pool_valid;
        if (snap.pool_share_failed)
            g_pool_share_failed.store(true, std::memory_order_release);
    }
    const bool pool_share_failed = g_pool_share_failed.load(std::memory_order_acquire);

    // 2) 锁外读取 xefg_mode，并在 g_pre_overlay_mutex 叶子锁内统一读取新鲜度与拷贝纯内存字段/强引用，
    //    闭合与 invalidate_hudless_cache() 之间的理论 ABA 窗口。
    // 2027-01-02（CO-H4-2-HUDLESS-FRESH-01）：原生 DLSS-G 与 XeFG 统一经
    // InputBankFlipper::can_use_hudless_for_frame 校验本帧真实写入，杜绝误消费上一帧残留纹理。
    const bool xefg_mode = g_xefg_native_mode.load(std::memory_order_acquire);
    ComPtr<ID3D11Texture2D> hudless_d11;
    std::uint64_t hudless_epoch = 0;
    std::uint64_t hudless_gen = 0;
    std::uint32_t hudless_w = 0;
    std::uint32_t hudless_h = 0;
    std::uint32_t hudless_fmt = 0;
    const void *hudless_src_output_ptr = nullptr;
    bool hudless_valid = false;
    {
        std::lock_guard<std::mutex> lock(g_pre_overlay_mutex);
        const bool hudless_ready = g_hudless_ready_this_frame.load(std::memory_order_acquire);
        if (InputBankFlipper::can_use_hudless_for_frame(
                xefg_mode, g_hudless_valid[bank], hudless_ready) &&
            g_hudless_d11[bank])
        {
            hudless_d11 = g_hudless_d11[bank];
            hudless_valid = true;
            hudless_epoch = g_hudless_epoch[bank];
            hudless_gen = g_hudless_generation[bank];
            hudless_w = g_hudless_w[bank];
            hudless_h = g_hudless_h[bank];
            hudless_fmt = g_hudless_fmt[bank];
            hudless_src_output_ptr = g_hudless_src_output_ptr[bank];
        }
    }

    // 3) 锁外构造 sl::Constants（纯函数 build_constants + 字段填充）。
    const ffx::FrameInput *fi = static_cast<const ffx::FrameInput *>(input);
    ConstantsInput ci {};
    if (fi != nullptr)
    {
        ci.jitter_x = fi->jitter_x;
        // 2026-12-20（DLSS-G Y 轴翻转）：喂给 DLSS-G 的 Color/Depth/MV 均经 CS 垂直翻转，
        // 相机抖动偏移的 Y 分量同步取反以保持与翻转后的坐标系一致（超分侧仍用原值）。
        ci.jitter_y = -fi->jitter_y;
        ci.motion_scale_x = fi->motion_scale_x;
        ci.motion_scale_y = fi->motion_scale_y;
        ci.render_w = static_cast<float>(fi->render_w);
        ci.render_h = static_cast<float>(fi->render_h);
        ci.display_w = static_cast<float>(fi->display_w);
        ci.display_h = static_cast<float>(fi->display_h);
        ci.near_z = fi->camera_near;
        ci.far_z = fi->camera_far;
        ci.fov_v = fi->camera_fov_vertical;
        ci.reset = fi->reset;
        ci.motion_vectors_jittered = ffx::motion_vectors_jittered();
    }
    if (!(ci.render_w > 0.0f))
        ci.render_w = static_cast<float>(snap.render_w);
    if (!(ci.render_h > 0.0f))
        ci.render_h = static_cast<float>(snap.render_h);
    if (!(ci.display_w > 0.0f))
        ci.display_w = static_cast<float>(snap.display_w);
    if (!(ci.display_h > 0.0f))
        ci.display_h = static_cast<float>(snap.display_h);
    ConstantsData cd = build_constants(ci);
    if (!cd.valid)
    {
        pool_valid = false;
        NGX_DLSSG_LOG_ONCE(2, dlssg_constants_invalid,
                           std::string("ngx_dlssg constants_invalid render=") +
                               std::to_string(ci.render_w) + "x" + std::to_string(ci.render_h));
    }
    CameraPoseInput cam_in {};
    if (fi != nullptr && fi->camera_pose.valid)
    {
        cam_in.valid = fi->camera_pose.valid;
        cam_in.orthographic = fi->camera_pose.orthographic;
        cam_in.camera_id = fi->camera_pose.camera_id;
        std::memcpy(cam_in.w2c, fi->camera_pose.w2c, sizeof(cam_in.w2c));
        cam_in.fov_v_rad = fi->camera_pose.fov_v_rad;
        cam_in.aspect = fi->camera_pose.aspect;
        cam_in.near_z = fi->camera_pose.near_z;
        cam_in.far_z = fi->camera_pose.far_z;
    }
    CameraBasis cur_cam {};
    (void)decode_unity_camera_basis(cam_in, cur_cam);

    // 3b) 锁外将 Depth / Motion 垂直翻转（mv.y 取反）后再交给 Streamline。
    ComPtr<ID3D11Texture2D> local_flipped_depth_d11;
    ComPtr<ID3D11Texture2D> local_flipped_motion_d11;
    // 2026-12-22（DLSS-G 静态世界 FP32 运动矢量去量化）：设备与运动矢量 UAV 提升到 3b 块外，
    // 供后续去量化派发点使用（去量化需锁内复核后原地改写同一张 g_flipped_motion_d11）。
    // 2026-12-23（无深度布料/丝带前景深度补全）：同步取回翻转深度 UAV 供补全 CS 原地回写。
    ComPtr<ID3D11Device> flip_d3d11_device;
    ComPtr<ID3D11UnorderedAccessView> local_flipped_motion_uav;
    ComPtr<ID3D11UnorderedAccessView> local_flipped_depth_uav;
    std::uint64_t local_flipped_gen = 0;
    bool flip_ok = false;
    // 2026-12-21（P3）：ngx12 的 merged CS 本帧已融合翻转时跳过 kFlipDepthMvHlsl，
    // 仅从 g_flipped_* 缓存取回纹理；失配则自动回退原翻转 CS。
    const bool did_flip_this_frame =
        g_did_flip_this_frame.exchange(false, std::memory_order_acq_rel);
    // 无条件消费本帧共享布料补全标记，防止某帧未进入 can_cloth 时残留到下一帧误跳过。
    const bool did_cloth_repair_this_frame =
        g_did_cloth_repair_this_frame.exchange(false, std::memory_order_acq_rel);
    if (pool_valid && snap.depth && snap.motion && context != nullptr)
    {
        ID3D11DeviceContext *ctx = static_cast<ID3D11DeviceContext *>(context);
        {
            std::lock_guard<std::mutex> lock(g_control_mutex);
            flip_d3d11_device = g_d3d11_device;
        }
        if (!flip_d3d11_device)
        {
            ID3D11Device *dev = nullptr;
            ctx->GetDevice(&dev);
            if (dev != nullptr)
                flip_d3d11_device.Attach(dev);
        }
        if (did_flip_this_frame && flip_d3d11_device)
        {
            std::lock_guard<std::mutex> lock(g_flip_mutex);
            if (g_flip_device == flip_d3d11_device.Get() && g_flipped_depth_d11[bank] &&
                g_flipped_motion_d11[bank] && g_flipped_epoch[bank] == snap.pool_epoch &&
                g_flipped_w[bank] == snap.render_w && g_flipped_h[bank] == snap.render_h)
            {
                local_flipped_depth_d11 = g_flipped_depth_d11[bank];
                local_flipped_motion_d11 = g_flipped_motion_d11[bank];
                local_flipped_motion_uav = g_flipped_motion_uav[bank];
                local_flipped_depth_uav = g_flipped_depth_uav[bank];
                local_flipped_gen = g_flipped_generation[bank];
                flip_ok = true;
            }
        }
        if (!flip_ok)
        {
            flip_ok = flip_d3d11_device && ensure_and_dispatch_flip_depth_mv(
                ctx, flip_d3d11_device.Get(), snap, bank, local_flipped_depth_d11,
                local_flipped_motion_d11, std::addressof(local_flipped_motion_uav),
                std::addressof(local_flipped_depth_uav), std::addressof(local_flipped_gen));
        }
        if (!flip_ok)
        {
            static std::atomic<std::uint32_t> s_flip_fail_count { 0 };
            const std::uint32_t n = s_flip_fail_count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 4u || (n % 256u) == 0u)
                log_msg(2, "ngx_dlssg depth_mv_flip_failed");
        }
    }

    // 4) 持 g_control_mutex 驱动状态机并打开共享句柄（不取 pre_overlay、不调 Streamline）。
    // 2026-12-20（复审 MINOR-1）：typed_fmt 先于打开 HUDLess 计算；且仅当 HUDLess 缓存与
    // 本帧池快照的 epoch/display_w/display_h/typed_fmt 全部一致时才打 HUDLess tag；
    // 不一致则置 hudless_valid=false（hudLessBufferFormat 随之为 0，不残留旧格式）。
    const std::uint32_t snap_typed_fmt = hudless_typed_format(snap.output_format);
    if (snap_typed_fmt == 0u)
        hudless_valid = false;
    bool accepted = false;
    bool fatal = false;
    ComPtr<ID3D12Resource> local_depth;
    ComPtr<ID3D12Resource> local_motion;
    ComPtr<ID3D12Resource> local_hudless;
    std::uint32_t snap_rw = 0;
    std::uint32_t snap_rh = 0;
    std::uint32_t snap_dw = 0;
    std::uint32_t snap_dh = 0;
    std::uint32_t sc_fmt = 0;
    TemporalResetKey reset_key {};
    TemporalResetDecision reset_dec {};
    bool has_prev_cam = false;
    CameraBasis prev_cam_copy {};
    SubmitActions submit_act {};
    sl::FrameToken *promoted_ft = nullptr;
    {
        // 2026-12-27（R2 MINOR #3）：严格遵循 g_pcl_mutex -> g_control_mutex 锁序。
        std::lock_guard<std::mutex> pcl_lock(g_pcl_mutex);
        std::lock_guard<std::mutex> lock(g_control_mutex);
        if (g_disabled.load(std::memory_order_relaxed) ||
            g_exiting.load(std::memory_order_relaxed))
            return;
        sc_fmt = g_swapchain_desc.format;

        const FrameStateMachine prev_sm = g_frame_sm;
        sl::FrameToken *const snap_primed_ft = g_primed_token;
        const SubmitActions act = g_frame_sm.on_upscale_submit(pool_valid, pool_share_failed);
        if (act.fatal)
        {
            g_disabled.store(true, std::memory_order_release);
            g_cur_token = nullptr;
            clear_primed_state_locked();
            fatal = true;
        }
        else if (act.accepted)
        {
            bool opened_ok = false;
            if (g_native_d12 != nullptr && flip_ok && local_flipped_depth_d11 &&
                local_flipped_motion_d11)
            {
                const bool depth_ok = open_shared_d3d12_locked(
                    g_d12_depth[bank], local_flipped_depth_d11.Get(), snap.pool_epoch,
                    snap.render_w, snap.render_h, kDxgiFormatR32Float, local_depth,
                    local_flipped_gen);
                const bool motion_ok = depth_ok && open_shared_d3d12_locked(
                    g_d12_motion[bank], local_flipped_motion_d11.Get(), snap.pool_epoch,
                    snap.render_w, snap.render_h, kDxgiFormatR16G16Float, local_motion,
                    local_flipped_gen);
                opened_ok = depth_ok && motion_ok;
            }
            if (opened_ok && hudless_valid && hudless_d11)
            {
                const bool hudless_matches =
                    snap_typed_fmt != 0u && hudless_epoch == snap.pool_epoch &&
                    hudless_w == snap.display_w && hudless_h == snap.display_h &&
                    hudless_fmt == snap_typed_fmt;
                if (!hudless_matches ||
                    !open_shared_d3d12_locked(g_d12_hudless[bank], hudless_d11.Get(),
                                              hudless_epoch, hudless_w, hudless_h, hudless_fmt,
                                              local_hudless, hudless_gen))
                {
                    // 缓存与快照不一致或共享打不开：降级为不带 HUDLess（不阻断 DLSS-G 主链）。
                    hudless_valid = false;
                    local_hudless.Reset();
                }
            }
            else
            {
                hudless_valid = false;
                local_hudless.Reset();
            }
            if (!opened_ok)
            {
                // 2026-12-27（R1 MAJOR #2 方案 A）：回滚状态机并保留 g_primed_token /
                // g_render_submit_pending 原样，使后续非 3D on_present_pre() 无缝复用同一 token。
                g_frame_sm = prev_sm;
                g_cur_token = nullptr;
                accepted = false;
            }
            else
            {
                accepted = true;
                g_frame_3d_accepted.store(true, std::memory_order_release);
                submit_act = act;
                g_render_submit_pending.store(false, std::memory_order_release);
                if (!act.acquire_token && snap_primed_ft != nullptr)
                {
                    g_primed_token = nullptr;
                    g_cur_token = snap_primed_ft;
                    promoted_ft = snap_primed_ft;
                }
                snap_rw = snap.render_w != 0u ? snap.render_w
                                              : static_cast<std::uint32_t>(ci.render_w);
                snap_rh = snap.render_h != 0u ? snap.render_h
                                              : static_cast<std::uint32_t>(ci.render_h);
                snap_dw = snap.display_w != 0u ? snap.display_w
                                               : static_cast<std::uint32_t>(ci.display_w);
                snap_dh = snap.display_h != 0u ? snap.display_h
                                               : static_cast<std::uint32_t>(ci.display_h);
                g_last_dims.render_w = snap_rw;
                g_last_dims.render_h = snap_rh;
                g_last_dims.display_w = snap_dw;
                g_last_dims.display_h = snap_dh;
                g_last_dims.hudless_fmt =
                    (hudless_valid && local_hudless && snap_typed_fmt != 0u) ? snap_typed_fmt : 0u;
                g_last_dims.pool_epoch = snap.pool_epoch;
                g_last_dims.uialpha_fmt = 0u;
                // 在既有 control 锁内读取真实交换链尺寸/格式与最终 snap 尺寸并评估单帧 reset。
                const std::uint32_t sc_w = g_swapchain_desc.width;
                const std::uint32_t sc_h = g_swapchain_desc.height;
                reset_key = TemporalResetKey { snap_rw, snap_rh, snap_dw, snap_dh,
                                               sc_w, sc_h, sc_fmt };
                // 2027-01-02（CO-H4-3-CAMID-RESET-01）：同尺寸切镜时按 camera_id 跳变补发单帧
                // reset，与 compute_camera_matrices 及 FfxBackend fg_cam_switched 保持同一判据。
                const bool camera_switched = g_camera_history.switched_from_prev(cur_cam);
                reset_dec = g_temporal_reset.evaluate(reset_key, fi != nullptr ? fi->reset : false,
                                                      camera_switched);
                has_prev_cam = g_camera_history.has_prev;
                if (has_prev_cam)
                    prev_cam_copy = g_camera_history.prev;
            }
        }
    }

    if (fatal)
    {
        NGX_DLSSG_LOG_ONCE(1, dlssg_pool_share_failed,
                           std::string("ngx_dlssg disabled reason=pool_share_failed"));
        best_effort_options_off();
        return;
    }
    if (!accepted)
        return;

    // 2026-12-22（DLSS-G 真实相机矩阵）：在取得 reset_dec 与 prev_cam_copy 后（锁外）
    // 计算矩阵并填充 sl::Constants，确保 reset_dec.reset==true 时强制单位重投影阵。
    if (cur_cam.valid)
    {
        const CameraMatricesResult cm = compute_camera_matrices(
            cur_cam, has_prev_cam ? &prev_cam_copy : nullptr, reset_dec.reset);
        apply_camera_matrices(cd, cm);
    }
    sl::Constants sc {};
    fill_sl_constants(cd, sc);
    if (cd.has_real_camera)
    {
        NGX_DLSSG_LOG_ONCE(3, dlssg_camera_matrices_active,
                           std::string("ngx_dlssg camera_matrices_active near=") +
                               std::to_string(cd.near_z) + " far=" + std::to_string(cd.far_z) +
                               " fov_rad=" + std::to_string(cd.fov_v) +
                               " aspect=" + std::to_string(cd.aspect) +
                               " prev_reproj=" + std::to_string(cd.has_prev_reprojection ? 1 : 0));
    }
    else if (fi != nullptr && fi->camera_pose.valid)
    {
        NGX_DLSSG_LOG_ONCE(2, dlssg_camera_matrices_fallback,
                           std::string("ngx_dlssg camera_matrices_fallback ortho=") +
                               std::to_string(fi->camera_pose.orthographic ? 1 : 0) +
                               " fov_rad=" + std::to_string(fi->camera_pose.fov_v_rad) +
                               " aspect=" + std::to_string(fi->camera_pose.aspect) +
                               " near=" + std::to_string(fi->camera_pose.near_z) +
                               " far=" + std::to_string(fi->camera_pose.far_z));
    }

    // 5) 若未从预热态晋升 token，则锁外获取帧 token；已晋升则直接复用 promoted_ft。
    sl::FrameToken *ft = promoted_ft;
    sl::Result r = sl::Result::eOk;
    if (ft == nullptr)
    {
        r = se_sl_get_new_frame_token(g_core.get_new_frame_token, &ft, nullptr);
        if (r != sl::Result::eOk || ft == nullptr)
        {
            {
                std::lock_guard<std::mutex> lock(g_control_mutex);
                g_frame_sm.on_token_acquire_failed();
                g_frame_3d_accepted.store(false, std::memory_order_release);
                g_cur_token = nullptr;
                clear_primed_state_locked();
            }
            NGX_DLSSG_LOG_ONCE(2, dlssg_get_token_failed,
                               std::string("ngx_dlssg get_token_failed res=") +
                                   std::to_string(static_cast<int>(r)));
            return;
        }

        // 2026-12-20（Stage B）：锁外取 token 后重新加锁复查，防止与并发 suspend/destroy 竞态。
        // 2027-01-02（H4-1 §49）：同步检查 forced_off_this_frame，命中时走既有回滚且不写 g_cur_token。
        {
            std::lock_guard<std::mutex> lock(g_control_mutex);
            if (g_disabled.load(std::memory_order_relaxed) ||
                g_exiting.load(std::memory_order_relaxed) || !g_frame_sm.in_frame ||
                !g_frame_sm.token_acquired || !g_frame_sm.is_3d_frame ||
                g_frame_sm.forced_off_this_frame)
            {
                g_frame_sm.on_token_acquire_failed();
                g_frame_3d_accepted.store(false, std::memory_order_release);
                g_cur_token = nullptr;
                clear_primed_state_locked();
                return;
            }
            g_cur_token = ft;
        }
    }

    const sl::ViewportHandle vp(0);

    // 2026-12-23（DLSS-G 无深度半透明布料/丝带前景深度补全，方向 A）：
    // 在去量化之前对所有有效 3D 帧执行（不依赖 has_prev_reprojection）；任意失败 fail-open。
    // 2026-12-25：仅在 can_dequant_base 为真时调用一次 fi->motion->GetDesc(&md)
    // （保持首帧/reset 不提前打 mv16_unorm）；显式 fused_dequant_done 保证无论 can_cloth 真假，
    // 未完成融合去量化时均兜底调用 dispatch_dequant_mv()。
    // 2026-12-26（单一事实源）：三条 CS 仅读 cd/snap/fi/local_flipped_*，前移至 slSetConstants 之前，
    // 使 sc.motionVectorsDilated 严格等于本帧 dispatch_dilate_mv() 的真实返回值。
    const bool can_dequant_base =
        accepted && local_depth && local_motion && flip_ok &&
        cd.has_real_camera && cd.has_prev_reprojection && context != nullptr &&
        flip_d3d11_device && local_flipped_depth_d11 && local_flipped_motion_d11 &&
        local_flipped_motion_uav && snap_rw > 0u && snap_rh > 0u;
    bool want_dequant = false;
    if (can_dequant_base)
    {
        bool skip_dequant_mv16 = false;
        if (fi != nullptr && fi->motion != nullptr)
        {
            D3D11_TEXTURE2D_DESC md {};
            fi->motion->GetDesc(&md);
            skip_dequant_mv16 =
                mv_precision::is_upgraded_motion_format(static_cast<std::uint32_t>(md.Format));
        }
        if (skip_dequant_mv16)
        {
            NGX_DLSSG_LOG_ONCE(2, dlssg_mv_dequant_skipped_mv16,
                               "ngx_dlssg mv_dequant_skipped reason=mv16_unorm");
        }
        else
        {
            want_dequant = true;
        }
    }

    const bool skip_cloth_live_dsv = (fi != nullptr && fi->live_dsv_depth_active);
    const bool can_cloth =
        !skip_cloth_live_dsv &&
        !did_cloth_repair_this_frame &&
        accepted && local_depth && local_motion && flip_ok && context != nullptr &&
        flip_d3d11_device && local_flipped_depth_d11 && local_flipped_depth_uav &&
        fi != nullptr && fi->depth != nullptr && fi->motion != nullptr &&
        snap_rw > 0u && snap_rh > 0u;
    bool fused_dequant_done = false;
    if (can_cloth)
    {
        (void)dispatch_cloth_depth_repair(
            static_cast<ID3D11DeviceContext *>(context), flip_d3d11_device.Get(),
            local_flipped_depth_d11.Get(), local_flipped_depth_uav.Get(),
            fi->depth, fi->motion, snap_rw, snap_rh, snap.pool_epoch, bank,
            want_dequant ? local_flipped_motion_d11.Get() : nullptr,
            want_dequant ? local_flipped_motion_uav.Get() : nullptr,
            want_dequant ? &cd : nullptr,
            want_dequant ? &fused_dequant_done : nullptr);
    }
    else if (skip_cloth_live_dsv && accepted && flip_ok)
    {
        NGX_DLSSG_LOG_ONCE(3, dlssg_cloth_depth_repair_skipped_live_dsv,
                           "ngx_dlssg cloth_depth_repair_skipped reason=live_dsv_depth");
    }
    else if (did_cloth_repair_this_frame && accepted && flip_ok)
    {
        NGX_DLSSG_LOG_ONCE(3, dlssg_cloth_depth_repair_shared_sr,
                           "ngx_dlssg cloth_depth_repair_skipped reason=sr_shared");
    }

    // 2026-12-22（DLSS-G 静态世界 FP32 运动矢量去量化）：
    // 若融合路径未完成去量化，继续由独立去量化 CS 兜底。reset 帧 / 首帧 / 换相机时
    // has_prev_reprojection == false，整帧不派发；任一资源身份缺失都 fail-open 保留原始 game_mv。
    if (want_dequant && !fused_dequant_done)
    {
        (void)dispatch_dequant_mv(static_cast<ID3D11DeviceContext *>(context),
                                  flip_d3d11_device.Get(), local_flipped_depth_d11.Get(),
                                  local_flipped_motion_d11.Get(), local_flipped_motion_uav.Get(),
                                  cd, snap_rw, snap_rh, snap.pool_epoch, bank);
    }

    // 2027-01-02（CO-TRANS-OUTLINE-MV-01）：在去量化之后、膨胀之前独立执行半透明描边 MV 修复
    // （即使 dilate_cfg.mode == Off 也运行），仅修复 DLSS-G 翻转 MV，不改 SR 与 raw_motion.b。
    if (should_run_trans_outline_mv_repair(
            trans_outline_mv_repair_enabled(),
            g_xefg_native_mode.load(std::memory_order_acquire),
            fi != nullptr && fi->live_dsv_depth_active,
            fi != nullptr && fi->frozen_depth != nullptr,
            fi != nullptr && fi->frozen_depth != fi->depth,
            accepted,
            flip_ok) &&
        !did_cloth_repair_this_frame &&
        context != nullptr && flip_d3d11_device &&
        local_flipped_depth_d11 && local_flipped_motion_d11 &&
        fi != nullptr && fi->motion != nullptr &&
        snap_rw > 0u && snap_rh > 0u)
    {
        (void)dispatch_repair_trans_outline_mv(
            static_cast<ID3D11DeviceContext *>(context), flip_d3d11_device.Get(),
            local_flipped_depth_d11.Get(), local_flipped_motion_d11.Get(),
            fi->motion, fi->frozen_depth, snap_rw, snap_rh, snap.pool_epoch, bank);
    }

    // 2026-12-26（DLSS-G 专属深度+运动矢量同步膨胀）：
    // 在布料深度补全与去量化之后、slSetConstants 与 slSetTagForFrame 之前，
    // 仅改写 DLSS-G 使用的翻转 Depth/MV（不动 SR），并将真实结果写入 sc.motionVectorsDilated。
    const DilateMvConfig dilate_cfg = dilate_mv_config();
    const std::uint32_t run_dilate_r = resolve_dilate_mv_radius(dilate_cfg, snap_rh);
    bool dilated_ok = false;
    if (run_dilate_r > 0u && accepted && flip_ok && context != nullptr &&
        flip_d3d11_device && local_flipped_depth_d11 && local_flipped_motion_d11 &&
        local_flipped_depth_uav && local_flipped_motion_uav && snap_rw > 0u && snap_rh > 0u)
    {
        dilated_ok = dispatch_dilate_mv(static_cast<ID3D11DeviceContext *>(context),
                                        flip_d3d11_device.Get(), local_flipped_depth_d11.Get(),
                                        local_flipped_motion_d11.Get(),
                                        local_flipped_depth_uav.Get(),
                                        local_flipped_motion_uav.Get(), snap_rw, snap_rh,
                                        snap.pool_epoch, bank, run_dilate_r, dilate_cfg.mode,
                                        fi != nullptr ? fi->motion : nullptr,
                                        snap_dw, snap_dh,
                                        cd.mvec_scale[0], cd.mvec_scale[1]);
    }

    // slSetConstants（ViewportHandle(0)）。
    // 按官方状态跃迁决策覆写单帧 reset；仅在返回 eOk 后提交状态机。
    // 2027-01-02（H4-1 §49）：锁外调用前短锁占用 constants_sent，确保同一 token 最多发起 1 次。
    sc.reset = reset_dec.reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    sc.motionVectorsDilated = dilated_ok ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    bool can_send_constants = false;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        can_send_constants = !g_disabled.load(std::memory_order_relaxed) &&
                             !g_exiting.load(std::memory_order_relaxed) &&
                             g_cur_token == ft &&
                             g_frame_sm.try_begin_constants_send();
    }
    if (!can_send_constants)
        return;
    r = se_sl_set_constants(g_core.set_constants, &sc, ft, &vp);
    if (r != sl::Result::eOk)
    {
        latch_disabled("set_constants_failed", static_cast<int>(r));
        return;
    }
    bool reset_committed = false;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        if (!g_disabled.load(std::memory_order_relaxed) &&
            !g_exiting.load(std::memory_order_relaxed) && g_cur_token == ft)
        {
            reset_committed =
                g_temporal_reset.commit_submitted_if_epoch(reset_key, reset_dec.epoch);
            if (cd.has_real_camera)
            {
                (void)g_camera_history.commit_if_epoch(
                    cur_cam, reset_dec.epoch, g_temporal_reset.current_epoch());
            }
            else if (reset_dec.epoch == g_temporal_reset.current_epoch())
            {
                g_camera_history.clear();
            }
        }
    }
    if (reset_dec.reset && reset_dec.reason != TemporalResetReason::Game)
    {
        const std::uint32_t n =
            g_temporal_reset_log_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8u || (n % 64u) == 0u)
        {
            log_msg(3, std::string("ngx_dlssg temporal_reset reason=") +
                           temporal_reset_reason_name(reset_dec.reason) +
                           " render=" + std::to_string(reset_key.render_w) + "x" +
                           std::to_string(reset_key.render_h) +
                           " display=" + std::to_string(reset_key.display_w) + "x" +
                           std::to_string(reset_key.display_h) +
                           " sc=" + std::to_string(reset_key.sc_w) + "x" +
                           std::to_string(reset_key.sc_h) +
                           " fmt=" + std::to_string(reset_key.sc_fmt) +
                           (reset_committed ? "" : " committed=0"));
        }
    }

    // slSetTagForFrame（depth/motion/hudless，仅当 HUDLess 有效；ResourceTag 数组）。
    // 资源状态取 D3D12_RESOURCE_STATE_COMMON：OpenSharedHandle 后资源实际状态即 COMMON，
    // 实测以 COMMON 喂真实 DLSS-G 20 帧 SetTag=eOk / presented=2。
    sl::Resource r_depth(sl::ResourceType::eTex2d, local_depth.Get(),
                         D3D12_RESOURCE_STATE_COMMON);
    sl::Resource r_motion(sl::ResourceType::eTex2d, local_motion.Get(),
                          D3D12_RESOURCE_STATE_COMMON);
    sl::Resource r_hudless(sl::ResourceType::eTex2d, local_hudless.Get(),
                           D3D12_RESOURCE_STATE_COMMON);
    sl::Extent ext_render { 0, 0, snap_rw, snap_rh };
    sl::Extent ext_display { 0, 0, snap_dw, snap_dh };
    sl::ResourceTag tags[3] = {
        sl::ResourceTag(&r_depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent,
                        &ext_render),
        sl::ResourceTag(&r_motion, sl::kBufferTypeMotionVectors,
                        sl::ResourceLifecycle::eValidUntilPresent, &ext_render),
        sl::ResourceTag(&r_hudless, sl::kBufferTypeHUDLessColor,
                        sl::ResourceLifecycle::eValidUntilPresent, &ext_display),
    };
    // 2027-01-02（H4-1 §49）：打 tag 前复核本帧未被并发 gap_reset 强降级/挂起；
    // 失败则跳过打 tag 与 UI 捕获武装，保留 ft 交由 on_present_pre 正常闭合。
    bool can_set_tags = false;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        can_set_tags = !g_disabled.load(std::memory_order_relaxed) &&
                       !g_exiting.load(std::memory_order_relaxed) &&
                       !g_frame_sm.suspended &&
                       !g_frame_sm.forced_off_this_frame &&
                       g_cur_token == ft;
    }
    if (!can_set_tags)
        return;
    const std::uint32_t num_tags = (hudless_valid && local_hudless) ? 3u : 2u;
    r = se_sl_set_tag_for_frame(g_core.set_tag_for_frame, ft, &vp, tags, num_tags);
    if (r != sl::Result::eOk)
    {
        latch_disabled("set_tags_failed", static_cast<int>(r));
        return;
    }

    // slDLSSGSetOptions 移至 on_present_pre 的 3D 分支调用：需要等本帧最终合成 Draw(3)
    // 捕获 UIAlpha 之后才能确定 uiBufferFormat / enableUserInterfaceRecomposition。
    // 原生 XeFG 不消费 UIAlpha，直接跳过 g_uialpha_mutex 加锁与状态重置。
    if (!g_xefg_native_mode.load(std::memory_order_relaxed))
    {
        // SDR(27/28/29/87/90/91) 与 HDR10 互斥武装：
        //   SDR 下置 g_ui_capture_armed=false 并武装 g_sdr_ui_blit_armed（避免 Draw(3) 误用 kFlipUiAlphaHlsl）；
        //   非 SDR（HDR10 等）下置 g_sdr_ui_blit_armed=false 并保持原有 g_ui_capture_armed。
        const bool can_arm_ui_capture = !g_uialpha_sticky_disabled.load(std::memory_order_acquire) &&
                                        !g_exiting.load(std::memory_order_acquire) &&
                                        hudless_valid && local_hudless && snap_typed_fmt != 0u &&
                                        hudless_src_output_ptr != nullptr &&
                                        snap.display_w != 0u && snap.display_h != 0u;
        const bool is_sdr_sc = is_sdr_bb_uialpha_format(sc_fmt);
        if (can_arm_ui_capture && is_sdr_sc)
            reset_sdr_uialpha_state(false, false);
        {
            std::lock_guard<std::mutex> lock(g_uialpha_mutex);
            g_uialpha_frame_ready = false;
            if (can_arm_ui_capture)
            {
                // 2026-12-24（重叠期 passthrough 输出备选）：只更新主指针并保留同帧备选，
                // 支持同帧 passthrough draw 先于本帧 submit 的绘制顺序。
                g_uialpha_expected_outputs.set_primary(hudless_src_output_ptr);
                g_uialpha_expected_epoch = snap.pool_epoch;
                g_uialpha_expected_w = snap.display_w;
                g_uialpha_expected_h = snap.display_h;
            }
            else
            {
                clear_uialpha_expected_outputs_locked();
            }
        }
        if (can_arm_ui_capture)
        {
            if (is_sdr_sc)
            {
                g_ui_capture_armed.store(false, std::memory_order_release);
                g_sdr_ui_extract_skip.store(false, std::memory_order_release);
                g_sdr_ui_blit_armed.store(true, std::memory_order_release);
            }
            else
            {
                g_sdr_ui_blit_armed.store(false, std::memory_order_release);
                g_ui_capture_armed.store(true, std::memory_order_release);
            }
        }
        else
        {
            g_ui_capture_armed.store(false, std::memory_order_release);
            g_sdr_ui_blit_armed.store(false, std::memory_order_release);
        }
    }

    // slPCLSetMarker：仅发射状态机要求的 markers（预热且已由 RT 绑定发过 1,2 时 pcl_count==0）。
    // 2026-12-27（R2 MINOR #3）：持 g_pcl_mutex -> g_control_mutex 复核仍为同一活跃帧后，仅持 g_pcl_mutex 发射。
    if ((submit_act.pcl_count > 0u ||
         g_pcl_ping_pending.load(std::memory_order_acquire)) &&
        ft != nullptr && g_feature_fns.pcl_set_marker != nullptr)
    {
        std::lock_guard<std::mutex> pcl_lock(g_pcl_mutex);
        bool ok_to_emit = false;
        {
            std::lock_guard<std::mutex> lock(g_control_mutex);
            ok_to_emit = !g_disabled.load(std::memory_order_relaxed) &&
                         !g_exiting.load(std::memory_order_relaxed) &&
                         !g_frame_sm.suspended &&
                         !g_frame_sm.present_pre_done &&
                         g_cur_token == ft;
        }
        if (ok_to_emit)
        {
            sl::Result first_bad = sl::Result::eOk;
            for (std::size_t i = 0; i < submit_act.pcl_count; ++i)
            {
                const sl::Result m = se_sl_pcl_set_marker(
                    g_feature_fns.pcl_set_marker,
                    static_cast<sl::PCLMarker>(submit_act.pcl_markers[i]), ft);
                if (m != sl::Result::eOk && first_bad == sl::Result::eOk)
                    first_bad = m;
            }
            if (first_bad != sl::Result::eOk)
            {
                NGX_DLSSG_LOG_ONCE(2, dlssg_pcl_submit_failed,
                                   std::string("ngx_dlssg pcl_submit_failed res=") +
                                       std::to_string(static_cast<int>(first_bad)));
            }
            // 2026-12-27（DLSS-G PCL Ping 握手）：置于循环之后，避免未预热 [0,1,2] 产生 8->0 反序。
            emit_pending_pcl_ping_under_pcl_mutex(ft);
        }
    }
}

void on_post_dispatch_pre_overlay(void *context, void *output_target) noexcept
{
    // 入口即清零本帧 HUDLess 就绪位，确保任意失败/早退分支不会残留 true。
    g_hudless_ready_this_frame.store(false, std::memory_order_release);
    if (!dlssg_submission_allowed())
    {
        clear_all_fusion_flags();
        return;
    }
    if (!hudless_capture_needed())
    {
        g_hudless_written_this_frame.store(false, std::memory_order_release);
        NGX_DLSSG_LOG_ONCE(3, dlssg_hudless_skipped_xefg,
                           "ngx_dlssg hudless_capture_skipped reason=xefg_unused");
        return;
    }
    if (context == nullptr || output_target == nullptr ||
        g_frame_3d_accepted.load(std::memory_order_acquire))
    {
        g_hudless_written_this_frame.store(false, std::memory_order_release);
        return;
    }
    const std::uint32_t bank = current_input_bank();

    // 2026-12-21（P2-2B）：消费本帧 ngx12 finalize 的 HUDLess 融合结果（每帧只消费一次）。
    const bool hudless_written_this_frame =
        g_hudless_written_this_frame.exchange(false, std::memory_order_acq_rel);

    // 1) 锁外刷新池快照。
    PoolSnapshotLocal snap;
    const PoolExportFn exporter = g_pool_exporter.load(std::memory_order_acquire);
    void *exporter_user = g_pool_exporter_user.load(std::memory_order_acquire);
    if (exporter == nullptr || !exporter(exporter_user, &snap))
    {
        invalidate_hudless_cache();
        return;
    }
    if (snap.pool_share_failed)
    {
        g_pool_share_failed.store(true, std::memory_order_release);
        invalidate_hudless_cache();
        return;
    }
    if (!snap.pool_valid)
    {
        invalidate_hudless_cache();
        return;
    }

    // 2) 先判格式：不支持的格式不建不拷，且必须清 g_hudless_valid（防止残留上一帧格式）。
    const std::uint32_t typed_fmt = hudless_typed_format(snap.output_format);
    if (typed_fmt == 0u)
    {
        invalidate_hudless_cache();
        return;
    }
    if (snap.display_w == 0u || snap.display_h == 0u)
    {
        invalidate_hudless_cache();
        return;
    }

    // 3) 取 D3D11 设备（缓存优先；不得在持 g_pre_overlay_mutex 时取 g_control_mutex）。
    ComPtr<ID3D11Device> d3d11_device;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        d3d11_device = g_d3d11_device;
    }
    if (!d3d11_device)
    {
        ID3D11Device *dev = nullptr;
        static_cast<ID3D11DeviceContext *>(context)->GetDevice(&dev);
        if (dev != nullptr)
            d3d11_device.Attach(dev);
    }
    if (!d3d11_device)
    {
        invalidate_hudless_cache();
        return;
    }

    // 2026-12-21（P2-2B）：ngx12 的 finalize CS 本帧已把翻转后的 HUDLess 写入 g_hudless_uav[bank]；
    // 校验缓存状态仍与本帧快照一致 → 只更新 src 指针、置就绪位并暂存快照后直接返回，跳过翻转 CS 与 OmBindGuard。
    if (hudless_written_this_frame)
    {
        bool fused_ok = false;
        {
            std::lock_guard<std::mutex> lock(g_pre_overlay_mutex);
            if (g_hudless_valid[bank] && g_hudless_uav[bank] &&
                g_hudless_device == d3d11_device.Get() &&
                g_hudless_epoch[bank] == snap.pool_epoch &&
                g_hudless_w[bank] == snap.display_w &&
                g_hudless_h[bank] == snap.display_h &&
                g_hudless_fmt[bank] == typed_fmt)
            {
                g_hudless_src_output_ptr[bank] = output_target;
                fused_ok = true;
            }
        }
        if (fused_ok)
        {
            g_hudless_ready_this_frame.store(true, std::memory_order_release);
            stage_pool_snapshot(snap, exporter_user);
            return;
        }
    }

    // 4) 查缓存（叶子锁只做纯内存读），命中取局部强引用；未命中在锁外建 0x802 纹理。
    // 2026-12-20（复审 MINOR-2）：命中分支在同一把锁内合并检查 g_hudless_valid[bank] 与
    // g_hudless_d11[bank]/epoch/w/h/fmt（不提前置 g_hudless_ready_this_frame，等 CS 派发后才置）；
    // miss 创建前记录 g_hudless_generation[bank]，提交锁内比对以防创建期间并发 invalidate 被复活。
    ComPtr<ID3D11Texture2D> local_hudless;
    ComPtr<ID3D11UnorderedAccessView> local_hudless_uav;
    bool cache_hit = false;
    std::uint64_t gen_start = 0;
    {
        std::lock_guard<std::mutex> lock(g_pre_overlay_mutex);
        gen_start = g_hudless_generation[bank];
        cache_hit = g_hudless_valid[bank] && g_hudless_d11[bank] && g_hudless_uav[bank] &&
                    g_hudless_device == d3d11_device.Get() &&
                    g_hudless_epoch[bank] == snap.pool_epoch &&
                    g_hudless_w[bank] == snap.display_w && g_hudless_h[bank] == snap.display_h &&
                    g_hudless_fmt[bank] == typed_fmt;
        if (cache_hit)
        {
            g_hudless_valid[bank] = true;
            g_hudless_src_output_ptr[bank] = output_target;
            local_hudless = g_hudless_d11[bank];
            local_hudless_uav = g_hudless_uav[bank];
        }
    }

    if (!cache_hit)
    {
        D3D11_TEXTURE2D_DESC td {};
        td.Width = snap.display_w;
        td.Height = snap.display_h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = static_cast<DXGI_FORMAT>(typed_fmt);
        td.SampleDesc.Count = 1;
        td.SampleDesc.Quality = 0;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = 0;
        // 0x802 = SHARED | SHARED_NTHANDLE（Stage A 探针 ③ / ⑤ 实测跨 API 可打开）。
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

        ComPtr<ID3D11Texture2D> created;
        const HRESULT hr = d3d11_device->CreateTexture2D(&td, nullptr, created.GetAddressOf());
        if (FAILED(hr) || !created)
        {
            static std::atomic<std::uint32_t> s_create_fail_count { 0 };
            const std::uint32_t n =
                s_create_fail_count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 4u || (n % 256u) == 0u)
            {
                log_msg(2, "ngx_dlssg hudless_create_failed hr=" +
                               std::to_string(static_cast<std::uint32_t>(hr)) + " size=" +
                               std::to_string(snap.display_w) + "x" +
                               std::to_string(snap.display_h) + " fmt=" +
                               std::to_string(typed_fmt));
            }
            invalidate_hudless_cache();
            return;
        }

        D3D11_UNORDERED_ACCESS_VIEW_DESC ud {};
        ud.Format = static_cast<DXGI_FORMAT>(typed_fmt);
        ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11UnorderedAccessView> created_uav;
        const HRESULT uhr =
            d3d11_device->CreateUnorderedAccessView(created.Get(), &ud, created_uav.GetAddressOf());
        if (FAILED(uhr) || !created_uav)
        {
            static std::atomic<std::uint32_t> s_uav_fail_count { 0 };
            const std::uint32_t n = s_uav_fail_count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 4u || (n % 256u) == 0u)
            {
                log_msg(2, "ngx_dlssg hudless_uav_failed hr=" +
                               std::to_string(static_cast<std::uint32_t>(uhr)) + " fmt=" +
                               std::to_string(typed_fmt));
            }
            invalidate_hudless_cache();
            return;
        }

        // 锁外先持有局部强引用（AddRef）；锁内只做指针转移与状态发布，避免在叶子锁内
        // 做 Release 或重新 AddRef。
        local_hudless = created;
        local_hudless_uav = created_uav;
        ComPtr<ID3D11Texture2D> old_hudless[kInputBankCount];
        ComPtr<ID3D11UnorderedAccessView> old_hudless_uav[kInputBankCount];
        ComPtr<ID3D11ShaderResourceView> old_out_srv[kOutSrvCacheSlots];
        bool committed = false;
        {
            std::lock_guard<std::mutex> lock(g_pre_overlay_mutex);
            if (g_hudless_generation[bank] == gen_start)
            {
                const bool dev_changed = (g_hudless_device != d3d11_device.Get());
                const bool epoch_changed =
                    (g_out_srv_epoch != 0u && g_out_srv_epoch != snap.pool_epoch);
                if (dev_changed || epoch_changed)
                {
                    for (std::size_t i = 0; i < kOutSrvCacheSlots; ++i)
                    {
                        old_out_srv[i].Attach(g_out_srv_cache[i].srv.Detach());
                        g_out_srv_cache[i] = OutSrvCacheEntry {};
                    }
                    g_out_srv_clock = 0;
                    ++g_out_srv_generation;
                }
                g_out_srv_epoch = snap.pool_epoch;
                if (dev_changed)
                {
                    for (std::uint32_t b = 0u; b < kInputBankCount; ++b)
                    {
                        old_hudless[b].Attach(g_hudless_d11[b].Detach());
                        old_hudless_uav[b].Attach(g_hudless_uav[b].Detach());
                        g_hudless_epoch[b] = 0;
                        g_hudless_w[b] = 0;
                        g_hudless_h[b] = 0;
                        g_hudless_fmt[b] = 0;
                        g_hudless_valid[b] = false;
                        g_hudless_src_output_ptr[b] = nullptr;
                        if (b != bank)
                            ++g_hudless_generation[b];
                    }
                }
                else
                {
                    old_hudless[bank].Attach(g_hudless_d11[bank].Detach());
                    old_hudless_uav[bank].Attach(g_hudless_uav[bank].Detach());
                }
                g_hudless_d11[bank].Attach(created.Detach());
                g_hudless_uav[bank].Attach(created_uav.Detach());
                g_hudless_device = d3d11_device.Get();
                g_hudless_epoch[bank] = snap.pool_epoch;
                g_hudless_w[bank] = snap.display_w;
                g_hudless_h[bank] = snap.display_h;
                g_hudless_fmt[bank] = typed_fmt;
                g_hudless_valid[bank] = true;
                g_hudless_src_output_ptr[bank] = output_target;
                ++g_hudless_generation[bank];
                committed = true;
            }
        }
        if (!committed)
        {
            // 创建期间发生并发 invalidate/替换：丢弃新建纹理，不复活已失效的缓存。
            return;
        }
        // old_hudless / old_hudless_uav 在锁外析构（不持锁做 COM Release）
    }

    if (!local_hudless || !local_hudless_uav)
    {
        invalidate_hudless_cache();
        return;
    }

    ComPtr<ID3D11ComputeShader> local_cs_hudless;
    if (!ensure_flip_shaders(d3d11_device.Get(), nullptr, std::addressof(local_cs_hudless)) ||
        !local_cs_hudless)
    {
        invalidate_hudless_cache();
        return;
    }

    // 2026-12-21（P2-2A）：SDR 直拷路径优先读 g_inst.output_srv（不绑 OM、无需 OmBindGuard）。
    // 严格门控：仅当 copy_direct_output_srv 返回 SDR 路径且尺寸/格式与 HUDLess 完全一致才用；
    // 否则无缝回退原 output_target SRV 路径。
    DirectOutSrvHolder local_src_srv;
    bool direct_src = false;
    {
        DirectOutSrvHolder direct_holder;
        std::uint32_t direct_w = 0;
        std::uint32_t direct_h = 0;
        DXGI_FORMAT direct_fmt = DXGI_FORMAT_UNKNOWN;
        if (ngx12::is_routed() &&
            ngx12::copy_direct_output_srv(direct_holder.srv, direct_w, direct_h, direct_fmt) &&
            direct_holder.srv && direct_w == snap.display_w && direct_h == snap.display_h &&
            static_cast<std::uint32_t>(direct_fmt) == typed_fmt)
        {
            local_src_srv.srv = direct_holder.srv;
            direct_src = true;
        }
    }
    if (!direct_src)
    {
        // 5a) 获取 output_target 的 typed SRV（4 槽 LRU 缓存）。
        ComPtr<ID3D11ShaderResourceView> old_src_srv;
        bool srv_hit = false;
        std::uint64_t srv_gen_start = 0;
        {
            std::lock_guard<std::mutex> lock(g_pre_overlay_mutex);
            srv_gen_start = g_out_srv_generation;
            for (std::size_t i = 0; i < kOutSrvCacheSlots; ++i)
            {
                OutSrvCacheEntry &e = g_out_srv_cache[i];
                if (e.srv && e.ptr == output_target && e.fmt == typed_fmt &&
                    e.w == snap.display_w && e.h == snap.display_h)
                {
                    e.stamp = ++g_out_srv_clock;
                    local_src_srv.srv = e.srv;
                    srv_hit = true;
                    break;
                }
            }
        }
        if (!srv_hit)
        {
            ID3D11Texture2D *out_tex = static_cast<ID3D11Texture2D *>(output_target);
            D3D11_TEXTURE2D_DESC odesc {};
            out_tex->GetDesc(&odesc);
            if (odesc.Width != snap.display_w || odesc.Height != snap.display_h ||
                odesc.MipLevels != 1 || odesc.ArraySize != 1 || odesc.SampleDesc.Count != 1 ||
                (odesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0)
            {
                static std::atomic<std::uint32_t> s_out_srv_desc_fail { 0 };
                const std::uint32_t n =
                    s_out_srv_desc_fail.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 4u || (n % 256u) == 0u)
                {
                    log_msg(2, "ngx_dlssg hudless_src_desc_invalid w=" +
                                   std::to_string(odesc.Width) + " h=" +
                                   std::to_string(odesc.Height) + " bind=" +
                                   std::to_string(static_cast<std::uint32_t>(odesc.BindFlags)));
                }
                invalidate_hudless_cache();
                return;
            }
            D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
            sd.Format = static_cast<DXGI_FORMAT>(typed_fmt);
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MostDetailedMip = 0;
            sd.Texture2D.MipLevels = 1;
            ComPtr<ID3D11ShaderResourceView> created_srv;
            const HRESULT shr = d3d11_device->CreateShaderResourceView(
                out_tex, &sd, created_srv.GetAddressOf());
            if (FAILED(shr) || !created_srv)
            {
                static std::atomic<std::uint32_t> s_out_srv_create_fail { 0 };
                const std::uint32_t n =
                    s_out_srv_create_fail.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 4u || (n % 256u) == 0u)
                {
                    log_msg(2, "ngx_dlssg hudless_src_srv_failed hr=" +
                                   std::to_string(static_cast<std::uint32_t>(shr)) + " fmt=" +
                                   std::to_string(typed_fmt));
                }
                invalidate_hudless_cache();
                return;
            }
            local_src_srv.srv = created_srv;
            bool committed = false;
            {
                std::lock_guard<std::mutex> lock(g_pre_overlay_mutex);
                if (g_out_srv_generation == srv_gen_start)
                {
                    std::size_t victim = 0;
                    std::uint64_t oldest = UINT64_MAX;
                    for (std::size_t i = 0; i < kOutSrvCacheSlots; ++i)
                    {
                        OutSrvCacheEntry &e = g_out_srv_cache[i];
                        if (!e.srv)
                        {
                            victim = i;
                            break;
                        }
                        if (e.stamp < oldest)
                        {
                            oldest = e.stamp;
                            victim = i;
                        }
                    }
                    OutSrvCacheEntry &dst = g_out_srv_cache[victim];
                    old_src_srv.Attach(dst.srv.Detach());
                    dst.ptr = output_target;
                    dst.fmt = typed_fmt;
                    dst.w = snap.display_w;
                    dst.h = snap.display_h;
                    dst.stamp = ++g_out_srv_clock;
                    dst.srv.Attach(created_srv.Detach());
                    committed = true;
                }
            }
            if (!committed)
                return;
        }
        if (!local_src_srv)
        {
            invalidate_hudless_cache();
            return;
        }
    }

    // 5b) 锁外派发 HUDLess 垂直翻转 CS（先解绑 OM，防止 output_target 同绑 RTV/SRV）。
    ID3D11DeviceContext *ctx = static_cast<ID3D11DeviceContext *>(context);
    OmBindGuard om_guard;
    if (!direct_src && !om_guard.save_and_unbind(ctx))
    {
        // 2027-01-02（CO-H4-2-HUDLESS-FRESH-01）：此处未持 g_pre_overlay_mutex；
        // OM 解绑失败导致本帧未写出 HUDLess，显式失效旧缓存防止保留上一帧状态。
        invalidate_hudless_cache();
        return;
    }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    FlipTsScope ts_scope(g_flip_ts_hudless, d3d11_device.Get(), ctx);
#endif
    ctx->CSSetShader(local_cs_hudless.Get(), nullptr, 0);
    ID3D11ShaderResourceView *srvs[1] = { local_src_srv.Get() };
    ctx->CSSetShaderResources(0, 1, srvs);
    ID3D11UnorderedAccessView *uavs[1] = { local_hudless_uav.Get() };
    ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
    ctx->Dispatch((snap.display_w + 7u) / 8u, (snap.display_h + 7u) / 8u, 1u);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    ts_scope.end();
#endif
    ID3D11UnorderedAccessView *null_uavs[1] = { nullptr };
    ctx->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
    ID3D11ShaderResourceView *null_srvs[1] = { nullptr };
    ctx->CSSetShaderResources(0, 1, null_srvs);
    ctx->CSSetShader(nullptr, nullptr, 0);
    om_guard.restore();
    g_hudless_ready_this_frame.store(true, std::memory_order_release);

    // 2026-12-21（P6）：本函数已用尽 snap —— 最后一步把它暂存给同帧随后的 on_upscale_submit。
    stage_pool_snapshot(snap, exporter_user);
}

bool is_ui_capture_armed() noexcept
{
    if (g_xefg_native_mode.load(std::memory_order_relaxed))
        return false;
    return g_ui_capture_armed.load(std::memory_order_relaxed);
}

void on_draw3_candidate(void *context, void *backbuffer_tex) noexcept
{
    if (!g_ui_capture_armed.load(std::memory_order_acquire) ||
        !g_active.load(std::memory_order_acquire) ||
        g_disabled.load(std::memory_order_acquire) ||
        g_exiting.load(std::memory_order_acquire) ||
        context == nullptr || backbuffer_tex == nullptr)
        return;

    UiExpectedOutputs expected {};
    std::uint64_t expected_epoch = 0;
    std::uint32_t expected_w = 0;
    std::uint32_t expected_h = 0;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        expected = g_uialpha_expected_outputs;
        expected_epoch = g_uialpha_expected_epoch;
        expected_w = g_uialpha_expected_w;
        expected_h = g_uialpha_expected_h;
    }
    if (!expected.any() || expected_w == 0u || expected_h == 0u)
    {
        g_ui_capture_armed.store(false, std::memory_order_release);
        return;
    }

    ID3D11DeviceContext *ctx = static_cast<ID3D11DeviceContext *>(context);

    // 确认 RTV[0] == 代理共享后缓冲。
    ID3D11RenderTargetView *raw_rtv0 = nullptr;
    ctx->OMGetRenderTargets(1, &raw_rtv0, nullptr);
    ComPtr<ID3D11RenderTargetView> rtv0;
    rtv0.Attach(raw_rtv0);
    if (!rtv0)
        return;
    {
        ComPtr<ID3D11Resource> rt_res;
        rtv0->GetResource(rt_res.GetAddressOf());
        if (!rt_res || rt_res.Get() != backbuffer_tex)
            return;
    }

    // 确认 PS SRV[0] == 2D UI 离屏 RT，且 PS SRV[1] == 本帧 output_target。
    ID3D11ShaderResourceView *raw_srvs[2] = { nullptr, nullptr };
    ctx->PSGetShaderResources(0, 2, raw_srvs);
    ComPtr<ID3D11ShaderResourceView> srv0;
    ComPtr<ID3D11ShaderResourceView> srv1;
    srv0.Attach(raw_srvs[0]);
    srv1.Attach(raw_srvs[1]);
    if (!srv0 || !srv1)
        return;
    {
        ComPtr<ID3D11Resource> s1_res;
        srv1->GetResource(s1_res.GetAddressOf());
        if (!s1_res || !expected.matches(s1_res.Get()))
            return;
    }
    ComPtr<ID3D11Resource> s0_res;
    srv0->GetResource(s0_res.GetAddressOf());
    if (!s0_res || expected.matches(s0_res.Get()) || s0_res.Get() == backbuffer_tex)
        return;

    // 校验 UI 源 SRV 与纹理描述。
    D3D11_SHADER_RESOURCE_VIEW_DESC sdesc {};
    srv0->GetDesc(&sdesc);
    if (sdesc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D ||
        sdesc.Texture2D.MostDetailedMip != 0u ||
        ui_src_srv_format(static_cast<std::uint32_t>(sdesc.Format)) == 0u)
        return;
    ComPtr<ID3D11Texture2D> ui_tex;
    if (FAILED(s0_res.As(&ui_tex)) || !ui_tex)
        return;
    D3D11_TEXTURE2D_DESC tdesc {};
    ui_tex->GetDesc(&tdesc);
    if (tdesc.Width != expected_w || tdesc.Height != expected_h ||
        tdesc.MipLevels != 1u || tdesc.ArraySize != 1u ||
        tdesc.SampleDesc.Count != 1u ||
        (tdesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0u ||
        ui_src_srv_format(static_cast<std::uint32_t>(tdesc.Format)) == 0u)
        return;

    // 已锁定本帧唯一合成 Draw(3)，立即解除武装防止同帧重复捕获。
    g_ui_capture_armed.store(false, std::memory_order_release);

    // 取 D3D11 设备（不持任何模块锁调用）。
    ComPtr<ID3D11Device> d3d11_device;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        d3d11_device = g_d3d11_device;
    }
    if (!d3d11_device)
    {
        ID3D11Device *dev = nullptr;
        ctx->GetDevice(&dev);
        if (dev != nullptr)
            d3d11_device.Attach(dev);
    }
    if (!d3d11_device)
        return;

    // 准备 UIAlpha CS 与 R8_UNORM 共享纹理/UAV（0x802）。
    ComPtr<ID3D11ComputeShader> local_cs;
    if (!ensure_uialpha_shader(d3d11_device.Get(), local_cs) || !local_cs)
        return;
    if (g_exiting.load(std::memory_order_acquire))
        return;

    ComPtr<ID3D11Texture2D> local_uialpha_d11;
    ComPtr<ID3D11UnorderedAccessView> local_uialpha_uav;
    bool tex_hit = false;
    std::uint64_t gen_start = 0;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        gen_start = g_uialpha_generation;
        if (g_uialpha_d11 && g_uialpha_uav && g_uialpha_device == d3d11_device.Get() &&
            g_uialpha_epoch == expected_epoch && g_uialpha_w == expected_w &&
            g_uialpha_h == expected_h)
        {
            local_uialpha_d11 = g_uialpha_d11;
            local_uialpha_uav = g_uialpha_uav;
            tex_hit = true;
        }
    }
    if (!tex_hit)
    {
        D3D11_TEXTURE2D_DESC td {};
        td.Width = expected_w;
        td.Height = expected_h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8_UNORM;
        td.SampleDesc.Count = 1;
        td.SampleDesc.Quality = 0;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = 0;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

        ComPtr<ID3D11Texture2D> created_tex;
        const HRESULT hr =
            d3d11_device->CreateTexture2D(&td, nullptr, created_tex.GetAddressOf());
        if (FAILED(hr) || !created_tex)
        {
            static std::atomic<std::uint32_t> s_ua_create_fail { 0 };
            const std::uint32_t n = s_ua_create_fail.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 4u || (n % 256u) == 0u)
            {
                log_msg(2, "ngx_dlssg uialpha_create_failed hr=" +
                               std::to_string(static_cast<std::uint32_t>(hr)) + " size=" +
                               std::to_string(expected_w) + "x" + std::to_string(expected_h));
            }
            return;
        }

        D3D11_UNORDERED_ACCESS_VIEW_DESC ud {};
        ud.Format = DXGI_FORMAT_R8_UNORM;
        ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11UnorderedAccessView> created_uav;
        const HRESULT uhr = d3d11_device->CreateUnorderedAccessView(
            created_tex.Get(), &ud, created_uav.GetAddressOf());
        if (FAILED(uhr) || !created_uav)
        {
            static std::atomic<std::uint32_t> s_ua_uav_fail { 0 };
            const std::uint32_t n = s_ua_uav_fail.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 4u || (n % 256u) == 0u)
            {
                log_msg(2, "ngx_dlssg uialpha_uav_failed hr=" +
                               std::to_string(static_cast<std::uint32_t>(uhr)));
            }
            return;
        }

        local_uialpha_d11 = created_tex;
        local_uialpha_uav = created_uav;
        ComPtr<ID3D11Texture2D> old_tex;
        ComPtr<ID3D11UnorderedAccessView> old_uav;
        bool committed = false;
        {
            std::lock_guard<std::mutex> lock(g_uialpha_mutex);
            if (g_uialpha_generation == gen_start && !g_exiting.load(std::memory_order_relaxed))
            {
                old_tex.Attach(g_uialpha_d11.Detach());
                old_uav.Attach(g_uialpha_uav.Detach());
                g_uialpha_d11.Attach(created_tex.Detach());
                g_uialpha_uav.Attach(created_uav.Detach());
                g_uialpha_device = d3d11_device.Get();
                g_uialpha_epoch = expected_epoch;
                g_uialpha_w = expected_w;
                g_uialpha_h = expected_h;
                ++g_uialpha_generation;
                committed = true;
            }
        }
        if (!committed)
            return;
    }
    if (!local_uialpha_d11 || !local_uialpha_uav)
        return;
    if (g_exiting.load(std::memory_order_acquire))
        return;

    // 派发 UIAlpha CS（不触碰 OM/PS/VS/IA/RS/DSS/Blend，不影响紧随其后的 Draw(3)）。
    // 2026-12-21（P7）：CS 管线状态 RAII 保存/恢复（含 ClassInstances 与 pUAVInitialCounts=-1）。
    CsStateGuard cs_guard;
    cs_guard.save(ctx);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    FlipTsScope ts_scope(g_flip_ts_ui, d3d11_device.Get(), ctx);
#endif
    ctx->CSSetShader(local_cs.Get(), nullptr, 0);
    ID3D11ShaderResourceView *cs_srvs[1] = { srv0.Get() };
    ctx->CSSetShaderResources(0, 1, cs_srvs);
    ID3D11UnorderedAccessView *cs_uavs[1] = { local_uialpha_uav.Get() };
    ctx->CSSetUnorderedAccessViews(0, 1, cs_uavs, nullptr);
    // 2026-12-21（UIAlpha 线程组/合并访存降本）：32×8 线程组、每线程沿 x 隔 32 列
    // 处理 4 个像素，x 方向每组覆盖 128 = 32×4 列；4K 诊断 GPU timestamp 探索性
    // 对照 8×8 68.4 µs → 32×8 26.95 µs，最终数字以合入前重测为准。
    ctx->Dispatch((expected_w + 127u) / 128u, (expected_h + 7u) / 8u, 1u);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    ts_scope.end();
#endif
    cs_guard.restore();

    bool ready = false;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        if (!g_exiting.load(std::memory_order_relaxed) &&
            g_uialpha_d11 == local_uialpha_d11 && g_uialpha_w == expected_w &&
            g_uialpha_h == expected_h && g_uialpha_epoch == expected_epoch)
        {
            g_uialpha_frame_ready = true;
            ready = true;
        }
    }
    if (ready)
    {
        NGX_DLSSG_LOG_ONCE(3, dlssg_uialpha_captured,
                           std::string("ngx_dlssg uialpha_captured w=") +
                               std::to_string(expected_w) + " h=" +
                               std::to_string(expected_h));
    }
}

// ============================================================================
// SDR 交换链方法 A（清后缓冲 Alpha + 影子 BlendState 捕获 2D UIAlpha）
// ============================================================================

void set_d3d11_orig_fns(OrigDrawFn orig_draw, OrigOmSetBlendStateFn orig_om_set_blend,
                        OrigOmSetRenderTargetsFn orig_om_set_rt) noexcept
{
    g_orig_draw_fn.store(orig_draw, std::memory_order_release);
    g_orig_om_set_blend_state_fn.store(orig_om_set_blend, std::memory_order_release);
    g_orig_om_set_render_targets_fn.store(orig_om_set_rt, std::memory_order_release);
}

bool is_sdr_ui_blit_armed() noexcept
{
    if (g_xefg_native_mode.load(std::memory_order_relaxed))
        return false;
    return g_sdr_ui_blit_armed.load(std::memory_order_acquire);
}

bool is_sdr_ui_phase_active() noexcept
{
    return g_sdr_ui_phase_active.load(std::memory_order_acquire);
}

// 无副作用校验：仅确认武装状态、RTV[0] == backbuffer_tex、PS SRV[0] 匹配主输出或本帧备选。
// 不消费武装，确保 hooked_draw_indexed 早退路径下本帧安全回退 Preset A。
bool on_sdr_blit_pre(void *context, void *backbuffer_tex) noexcept
{
    if (!g_sdr_ui_blit_armed.load(std::memory_order_acquire) ||
        !g_active.load(std::memory_order_acquire) ||
        g_disabled.load(std::memory_order_acquire) ||
        g_exiting.load(std::memory_order_acquire) ||
        context == nullptr || backbuffer_tex == nullptr)
        return false;

    UiExpectedOutputs expected {};
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        expected = g_uialpha_expected_outputs;
    }
    if (!expected.any())
        return false;

    ID3D11DeviceContext *ctx = static_cast<ID3D11DeviceContext *>(context);
    ID3D11RenderTargetView *raw_rtv0 = nullptr;
    ctx->OMGetRenderTargets(1, &raw_rtv0, nullptr);
    ComPtr<ID3D11RenderTargetView> rtv0;
    rtv0.Attach(raw_rtv0);
    if (!rtv0)
        return false;
    {
        ComPtr<ID3D11Resource> rt_res;
        rtv0->GetResource(rt_res.GetAddressOf());
        if (!rt_res || rt_res.Get() != backbuffer_tex)
            return false;
    }

    ID3D11ShaderResourceView *raw_srv0 = nullptr;
    ctx->PSGetShaderResources(0, 1, &raw_srv0);
    ComPtr<ID3D11ShaderResourceView> srv0;
    srv0.Attach(raw_srv0);
    if (!srv0)
        return false;
    ComPtr<ID3D11Resource> s0_res;
    srv0->GetResource(s0_res.GetAddressOf());
    return s0_res && expected.matches(s0_res.Get());
}

// 2026-12-21（SDR 方法 A）：最终 DrawIndexed(3) blit 正常路径结束后执行仅写 Alpha 清零。
// 注：12/12 实测 SDR blit 均为 DrawIndexed(3)；不为 Draw(3) 增加对称支持，若出现则本帧不捕获、
// 自动回退 Preset A（安全降级）。
void on_sdr_blit_post(void *context, void *backbuffer_tex) noexcept
{
    if (!g_active.load(std::memory_order_acquire) ||
        g_disabled.load(std::memory_order_acquire) ||
        g_exiting.load(std::memory_order_acquire) ||
        context == nullptr || backbuffer_tex == nullptr)
        return;

    if (!g_sdr_ui_blit_armed.exchange(false, std::memory_order_acq_rel))
        return;
    g_sdr_ui_extract_skip.store(false, std::memory_order_release);

    const OrigDrawFn orig_draw = g_orig_draw_fn.load(std::memory_order_acquire);
    const OrigOmSetBlendStateFn orig_om_bs =
        g_orig_om_set_blend_state_fn.load(std::memory_order_acquire);
    if (orig_draw == nullptr || orig_om_bs == nullptr)
        return;

    std::uint32_t expected_w = 0;
    std::uint32_t expected_h = 0;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        expected_w = g_uialpha_expected_w;
        expected_h = g_uialpha_expected_h;
    }
    if (expected_w == 0u || expected_h == 0u)
        return;

    ID3D11DeviceContext *ctx = static_cast<ID3D11DeviceContext *>(context);
    ComPtr<ID3D11Device> dev;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        dev = g_d3d11_device;
    }
    if (!dev)
    {
        ID3D11Device *raw_dev = nullptr;
        ctx->GetDevice(&raw_dev);
        dev.Attach(raw_dev);
    }
    if (!dev)
        return;

    // 确认后缓冲尺寸与预期一致（防 Resize/异常纹理）。
    ComPtr<ID3D11Texture2D> bb_tex;
    {
        IUnknown *unk = static_cast<IUnknown *>(backbuffer_tex);
        if (FAILED(unk->QueryInterface(__uuidof(ID3D11Texture2D),
                                       reinterpret_cast<void **>(bb_tex.GetAddressOf()))) || !bb_tex)
            return;
    }
    D3D11_TEXTURE2D_DESC bb_desc {};
    bb_tex->GetDesc(&bb_desc);
    if (bb_desc.Width != expected_w || bb_desc.Height != expected_h ||
        bb_desc.Width == 0u || bb_desc.Height == 0u)
        return;

    SdrClearPipeline pipe {};
    if (!ensure_sdr_clear_pipeline(dev.Get(), pipe))
        return;
    if (g_exiting.load(std::memory_order_acquire))
        return;

    bool cleared_ok = false;
    ComPtr<ID3D11BlendState> init_orig_bs;
    float init_bf[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    std::uint32_t init_mask = 0xFFFFFFFFu;
    {
        SdrClearStateGuard guard;
        if (!guard.prepare_and_save(ctx, backbuffer_tex, orig_om_bs))
            return;
        guard.copy_orig_blend(init_orig_bs, init_bf, init_mask);

        D3D11_VIEWPORT vp {};
        vp.TopLeftX = 0.0f;
        vp.TopLeftY = 0.0f;
        vp.Width = static_cast<FLOAT>(bb_desc.Width);
        vp.Height = static_cast<FLOAT>(bb_desc.Height);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        const FLOAT clear_bf[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

        ctx->VSSetShader(pipe.vs.Get(), nullptr, 0);
        ctx->PSSetShader(pipe.ps.Get(), nullptr, 0);
        ctx->GSSetShader(nullptr, nullptr, 0);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        orig_om_bs(ctx, pipe.bs.Get(), clear_bf, 0xFFFFFFFFu);
        ctx->OMSetDepthStencilState(pipe.dss.Get(), 0);
        ctx->RSSetState(pipe.rs.Get());
        ctx->RSSetViewports(1, &vp);
        ctx->SetPredication(nullptr, FALSE);
        orig_draw(ctx, 3, 0);
        guard.restore();
        cleared_ok = true;
    }

    // 仅当 cleared_ok==true 才初始化逻辑原 BlendState 并激活 UI 阶段。
    if (!cleared_ok || g_exiting.load(std::memory_order_acquire))
        return;

    D3D11_BLEND_DESC orig_desc {};
    SdrBlendDesc shadow_dec {};
    bool need_shadow = false;
    if (init_orig_bs)
    {
        init_orig_bs->GetDesc(&orig_desc);
        need_shadow = decide_sdr_ui_shadow_blend(to_sdr_blend_desc(orig_desc), shadow_dec);
    }

    ComPtr<ID3D11BlendState> old_orig_bs;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        old_orig_bs.Attach(g_sdr_active_orig_bs.Detach());
        g_sdr_active_orig_bs = init_orig_bs;
        g_sdr_active_bf[0] = init_bf[0];
        g_sdr_active_bf[1] = init_bf[1];
        g_sdr_active_bf[2] = init_bf[2];
        g_sdr_active_bf[3] = init_bf[3];
        g_sdr_active_mask = init_mask;
        g_sdr_active_need_shadow = need_shadow;
        g_sdr_shadow_bound = false;
    }
    g_sdr_ui_bb_bound.store(true, std::memory_order_release);
    g_sdr_ui_phase_active.store(true, std::memory_order_release);

    if (need_shadow)
    {
        ComPtr<ID3D11BlendState> shadow_bs;
        if (get_or_create_sdr_shadow_blend(dev.Get(), orig_desc, shadow_dec, shadow_bs) && shadow_bs)
        {
            orig_om_bs(ctx, shadow_bs.Get(), init_bf, init_mask);
            std::lock_guard<std::mutex> lock(g_uialpha_mutex);
            if (g_sdr_ui_phase_active.load(std::memory_order_relaxed) &&
                g_sdr_ui_bb_bound.load(std::memory_order_relaxed))
                g_sdr_shadow_bound = true;
        }
    }
    // old_orig_bs 在锁外析构释放
}

void on_sdr_om_set_blend_state(void *context, void *blend_state, const float *blend_factor,
                               std::uint32_t sample_mask) noexcept
{
    const OrigOmSetBlendStateFn orig_om_bs =
        g_orig_om_set_blend_state_fn.load(std::memory_order_acquire);
    ID3D11DeviceContext *ctx = static_cast<ID3D11DeviceContext *>(context);
    ID3D11BlendState *bs = static_cast<ID3D11BlendState *>(blend_state);
    if (orig_om_bs == nullptr || ctx == nullptr)
        return;

    if (!g_sdr_ui_phase_active.load(std::memory_order_acquire) ||
        g_exiting.load(std::memory_order_acquire))
    {
        orig_om_bs(ctx, bs, blend_factor, sample_mask);
        return;
    }

    D3D11_BLEND_DESC orig_desc {};
    SdrBlendDesc shadow_dec {};
    bool need_shadow = false;
    if (bs != nullptr)
    {
        bs->GetDesc(&orig_desc);
        need_shadow = decide_sdr_ui_shadow_blend(to_sdr_blend_desc(orig_desc), shadow_dec);
    }

    const float bf0 = blend_factor != nullptr ? blend_factor[0] : 1.0f;
    const float bf1 = blend_factor != nullptr ? blend_factor[1] : 1.0f;
    const float bf2 = blend_factor != nullptr ? blend_factor[2] : 1.0f;
    const float bf3 = blend_factor != nullptr ? blend_factor[3] : 1.0f;

    // 无论 bb_bound 真假均更新逻辑原状态，供切回后缓冲时重套。
    ComPtr<ID3D11BlendState> old_orig_bs;
    bool bb_bound = false;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        old_orig_bs.Attach(g_sdr_active_orig_bs.Detach());
        g_sdr_active_orig_bs = bs;
        g_sdr_active_bf[0] = bf0;
        g_sdr_active_bf[1] = bf1;
        g_sdr_active_bf[2] = bf2;
        g_sdr_active_bf[3] = bf3;
        g_sdr_active_mask = sample_mask;
        g_sdr_active_need_shadow = need_shadow;
        bb_bound = g_sdr_ui_bb_bound.load(std::memory_order_relaxed);
        if (!bb_bound)
            g_sdr_shadow_bound = false;
    }

    if (!bb_bound || !need_shadow)
    {
        {
            std::lock_guard<std::mutex> lock(g_uialpha_mutex);
            g_sdr_shadow_bound = false;
        }
        orig_om_bs(ctx, bs, blend_factor, sample_mask);
        return;
    }

    ComPtr<ID3D11Device> dev;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        dev = g_d3d11_device;
    }
    if (!dev)
    {
        ID3D11Device *raw_dev = nullptr;
        ctx->GetDevice(&raw_dev);
        dev.Attach(raw_dev);
    }

    ComPtr<ID3D11BlendState> shadow_bs;
    if (dev && get_or_create_sdr_shadow_blend(dev.Get(), orig_desc, shadow_dec, shadow_bs) && shadow_bs)
    {
        orig_om_bs(ctx, shadow_bs.Get(), blend_factor, sample_mask);
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        if (g_sdr_ui_phase_active.load(std::memory_order_relaxed) &&
            g_sdr_ui_bb_bound.load(std::memory_order_relaxed))
            g_sdr_shadow_bound = true;
    }
    else
    {
        {
            std::lock_guard<std::mutex> lock(g_uialpha_mutex);
            g_sdr_shadow_bound = false;
        }
        orig_om_bs(ctx, bs, blend_factor, sample_mask);
    }
}

void on_sdr_om_set_render_targets(void *context, std::uint32_t count, void *const *rtvs,
                                  void *backbuffer_tex, bool rt_unchanged_sentinel) noexcept
{
    if (rt_unchanged_sentinel)
        return;
    if (!g_sdr_ui_phase_active.load(std::memory_order_acquire) ||
        g_exiting.load(std::memory_order_acquire) ||
        context == nullptr || backbuffer_tex == nullptr)
        return;

    // 2026-12-26：在早退守卫后、rtv0 判空前消费异步清空请求，避免退出/非 UI 阶段误触缓存。
    if (g_sdr_rtv_cache_clear_req.load(std::memory_order_acquire) &&
        g_sdr_rtv_cache_clear_req.exchange(false, std::memory_order_acq_rel))
        g_sdr_rtv_bb_cache.clear();

    bool is_bb = false;
    if (count > 0u && rtvs != nullptr && rtvs[0] != nullptr)
    {
        const SdrRtvBbCache::Lookup hit = g_sdr_rtv_bb_cache.lookup(backbuffer_tex, rtvs[0]);
        if (hit == SdrRtvBbCache::Lookup::HitBb)
        {
            is_bb = true;
        }
        else if (hit == SdrRtvBbCache::Lookup::HitNonBb)
        {
            is_bb = false;
        }
        else
        {
            ID3D11RenderTargetView *rtv0 = static_cast<ID3D11RenderTargetView *>(rtvs[0]);
            ComPtr<ID3D11Resource> res;
            rtv0->GetResource(res.GetAddressOf());
            if (res)
            {
                is_bb = (res.Get() == backbuffer_tex);
                g_sdr_rtv_bb_cache.record(backbuffer_tex, rtvs[0], is_bb);
            }
        }
    }

    const bool prev_bb = g_sdr_ui_bb_bound.exchange(is_bb, std::memory_order_acq_rel);
    if (prev_bb == is_bb)
        return;

    const OrigOmSetBlendStateFn orig_om_bs =
        g_orig_om_set_blend_state_fn.load(std::memory_order_acquire);
    if (orig_om_bs == nullptr)
        return;
    ID3D11DeviceContext *ctx = static_cast<ID3D11DeviceContext *>(context);

    ComPtr<ID3D11BlendState> orig_bs;
    float bf[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    std::uint32_t mask = 0xFFFFFFFFu;
    bool need_shadow = false;
    bool shadow_bound = false;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        orig_bs = g_sdr_active_orig_bs;
        bf[0] = g_sdr_active_bf[0];
        bf[1] = g_sdr_active_bf[1];
        bf[2] = g_sdr_active_bf[2];
        bf[3] = g_sdr_active_bf[3];
        mask = g_sdr_active_mask;
        need_shadow = g_sdr_active_need_shadow;
        shadow_bound = g_sdr_shadow_bound;
        if (!is_bb)
            g_sdr_shadow_bound = false;
    }

    if (!is_bb)
    {
        // 切离后缓冲：若曾绑影子状态，立即恢复逻辑原 BlendState。
        if (shadow_bound)
            orig_om_bs(ctx, orig_bs.Get(), bf, mask);
        return;
    }

    // 切回后缓冲：若逻辑原状态需影子替换，重新套用。
    if (need_shadow && orig_bs)
    {
        D3D11_BLEND_DESC orig_desc {};
        SdrBlendDesc shadow_dec {};
        orig_bs->GetDesc(&orig_desc);
        if (decide_sdr_ui_shadow_blend(to_sdr_blend_desc(orig_desc), shadow_dec))
        {
            ComPtr<ID3D11Device> dev;
            {
                std::lock_guard<std::mutex> lock(g_control_mutex);
                dev = g_d3d11_device;
            }
            if (!dev)
            {
                ID3D11Device *raw_dev = nullptr;
                ctx->GetDevice(&raw_dev);
                dev.Attach(raw_dev);
            }
            ComPtr<ID3D11BlendState> shadow_bs;
            if (dev && get_or_create_sdr_shadow_blend(dev.Get(), orig_desc, shadow_dec, shadow_bs) &&
                shadow_bs)
            {
                orig_om_bs(ctx, shadow_bs.Get(), bf, mask);
                std::lock_guard<std::mutex> lock(g_uialpha_mutex);
                if (g_sdr_ui_phase_active.load(std::memory_order_relaxed) &&
                    g_sdr_ui_bb_bound.load(std::memory_order_relaxed))
                    g_sdr_shadow_bound = true;
            }
        }
    }
}

void on_sdr_ui_extract_pre_present(void *backbuffer_tex) noexcept
{
    if (!dlssg_submission_allowed())
    {
        g_sdr_ui_blit_armed.store(false, std::memory_order_release);
        return;
    }
    g_sdr_ui_blit_armed.store(false, std::memory_order_release);
    const bool was_phase_active = g_sdr_ui_phase_active.exchange(false, std::memory_order_acq_rel);
    g_sdr_ui_bb_bound.store(false, std::memory_order_release);
    const bool skip_extract = g_sdr_ui_extract_skip.exchange(false, std::memory_order_acq_rel);

    ComPtr<ID3D11BlendState> restore_bs;
    float restore_bf[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    std::uint32_t restore_mask = 0xFFFFFFFFu;
    bool need_restore_bs = false;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        need_restore_bs = g_sdr_shadow_bound;
        restore_bs.Attach(g_sdr_active_orig_bs.Detach());
        restore_bf[0] = g_sdr_active_bf[0];
        restore_bf[1] = g_sdr_active_bf[1];
        restore_bf[2] = g_sdr_active_bf[2];
        restore_bf[3] = g_sdr_active_bf[3];
        restore_mask = g_sdr_active_mask;
        g_sdr_active_bf[0] = 1.0f;
        g_sdr_active_bf[1] = 1.0f;
        g_sdr_active_bf[2] = 1.0f;
        g_sdr_active_bf[3] = 1.0f;
        g_sdr_active_mask = 0xFFFFFFFFu;
        g_sdr_active_need_shadow = false;
        g_sdr_shadow_bound = false;
        if (was_phase_active)
            g_uialpha_frame_ready = false;
        // 2026-12-24（重叠期 passthrough 输出备选）：桥回调每次 Present 均先调用本函数再调用
        // on_present_pre，因此这里是全部 Present 出口（含 on_present_pre 各早退分支）的主清空点；
        // 必须在既有锁块内无条件清空，避免上一帧的输出指针在下一帧因地址复用被误匹配。
        clear_uialpha_expected_outputs_locked();
    }

    if (g_exiting.load(std::memory_order_acquire))
    {
        (void)restore_bs.Detach();
        return;
    }

    if (!was_phase_active && !need_restore_bs)
        return;

    // g_control_mutex 仅复制 device 与 dims，解锁后再调 GetImmediateContext 及任何 D3D11 API。
    ComPtr<ID3D11Device> dev;
    FrameDimsCache dims {};
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        dev = g_d3d11_device;
        dims = g_last_dims;
    }
    if (!dev)
        return;

    ComPtr<ID3D11DeviceContext> ctx;
    dev->GetImmediateContext(ctx.GetAddressOf());
    if (!ctx)
        return;

    if (need_restore_bs)
    {
        const OrigOmSetBlendStateFn orig_om_bs =
            g_orig_om_set_blend_state_fn.load(std::memory_order_acquire);
        if (orig_om_bs != nullptr)
            orig_om_bs(ctx.Get(), restore_bs.Get(), restore_bf, restore_mask);
    }

    if (!was_phase_active || skip_extract ||
        !g_active.load(std::memory_order_acquire) ||
        g_disabled.load(std::memory_order_acquire) ||
        g_exiting.load(std::memory_order_acquire) ||
        backbuffer_tex == nullptr ||
        dims.display_w == 0u || dims.display_h == 0u)
        return;

    // 校验后缓冲实际纹理尺寸与预期 display_w/h 一致，并用纹理实际格式经 sdr_bb_srv_format 建 SRV。
    ComPtr<ID3D11Texture2D> bb_tex;
    {
        IUnknown *unk = static_cast<IUnknown *>(backbuffer_tex);
        if (FAILED(unk->QueryInterface(__uuidof(ID3D11Texture2D),
                                       reinterpret_cast<void **>(bb_tex.GetAddressOf()))) || !bb_tex)
            return;
    }
    D3D11_TEXTURE2D_DESC bb_desc {};
    bb_tex->GetDesc(&bb_desc);
    const std::uint32_t srv_fmt = sdr_bb_srv_format(static_cast<std::uint32_t>(bb_desc.Format));
    if (bb_desc.Width != dims.display_w || bb_desc.Height != dims.display_h ||
        (bb_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0u || srv_fmt == 0u)
        return;

    ComPtr<ID3D11ComputeShader> local_cs;
    if (!ensure_sdr_uialpha_shader(dev.Get(), local_cs) || !local_cs)
        return;
    if (g_exiting.load(std::memory_order_acquire))
        return;

    // 确保/复用 g_uialpha_d11（R8_UNORM, BIND_UAV|BIND_SRV, MiscFlags=0x802）与 g_uialpha_uav（同 on_draw3_candidate）。
    ComPtr<ID3D11Texture2D> local_uialpha_d11;
    ComPtr<ID3D11UnorderedAccessView> local_uialpha_uav;
    bool tex_hit = false;
    std::uint64_t gen_start = 0;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        gen_start = g_uialpha_generation;
        if (g_uialpha_d11 && g_uialpha_uav && g_uialpha_device == dev.Get() &&
            g_uialpha_epoch == dims.pool_epoch && g_uialpha_w == dims.display_w &&
            g_uialpha_h == dims.display_h)
        {
            local_uialpha_d11 = g_uialpha_d11;
            local_uialpha_uav = g_uialpha_uav;
            tex_hit = true;
        }
    }
    if (!tex_hit)
    {
        D3D11_TEXTURE2D_DESC td {};
        td.Width = dims.display_w;
        td.Height = dims.display_h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8_UNORM;
        td.SampleDesc.Count = 1;
        td.SampleDesc.Quality = 0;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = 0;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

        ComPtr<ID3D11Texture2D> created_tex;
        const HRESULT hr = dev->CreateTexture2D(&td, nullptr, created_tex.GetAddressOf());
        if (FAILED(hr) || !created_tex)
        {
            static std::atomic<std::uint32_t> s_sdr_ua_create_fail { 0 };
            const std::uint32_t n = s_sdr_ua_create_fail.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 4u || (n % 256u) == 0u)
            {
                log_msg(2, "ngx_dlssg uialpha_create_failed src=sdr_bb hr=" +
                               std::to_string(static_cast<std::uint32_t>(hr)) + " size=" +
                               std::to_string(dims.display_w) + "x" + std::to_string(dims.display_h));
            }
            return;
        }

        D3D11_UNORDERED_ACCESS_VIEW_DESC ud {};
        ud.Format = DXGI_FORMAT_R8_UNORM;
        ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11UnorderedAccessView> created_uav;
        const HRESULT uhr = dev->CreateUnorderedAccessView(
            created_tex.Get(), &ud, created_uav.GetAddressOf());
        if (FAILED(uhr) || !created_uav)
        {
            static std::atomic<std::uint32_t> s_sdr_ua_uav_fail { 0 };
            const std::uint32_t n = s_sdr_ua_uav_fail.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 4u || (n % 256u) == 0u)
            {
                log_msg(2, "ngx_dlssg uialpha_uav_failed src=sdr_bb hr=" +
                               std::to_string(static_cast<std::uint32_t>(uhr)));
            }
            return;
        }

        local_uialpha_d11 = created_tex;
        local_uialpha_uav = created_uav;
        ComPtr<ID3D11Texture2D> old_tex;
        ComPtr<ID3D11UnorderedAccessView> old_uav;
        bool committed = false;
        {
            std::lock_guard<std::mutex> lock(g_uialpha_mutex);
            if (g_uialpha_generation == gen_start && !g_exiting.load(std::memory_order_relaxed))
            {
                old_tex.Attach(g_uialpha_d11.Detach());
                old_uav.Attach(g_uialpha_uav.Detach());
                g_uialpha_d11.Attach(created_tex.Detach());
                g_uialpha_uav.Attach(created_uav.Detach());
                g_uialpha_device = dev.Get();
                g_uialpha_epoch = dims.pool_epoch;
                g_uialpha_w = dims.display_w;
                g_uialpha_h = dims.display_h;
                ++g_uialpha_generation;
                committed = true;
            }
        }
        if (!committed)
            return;
    }

    // 复用/创建后缓冲 SRV（必须使用纹理实际 Format 映射的 srv_fmt，如 29->29）。
    ComPtr<ID3D11ShaderResourceView> local_bb_srv;
    bool srv_hit = false;
    std::uint64_t srv_gen_start = 0;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        gen_start = g_uialpha_generation;
        srv_gen_start = g_sdr_bb_srv_gen;
        if (g_sdr_bb_srv.srv && g_sdr_bb_srv.device == dev.Get() &&
            g_sdr_bb_srv.tex_ptr == backbuffer_tex && g_sdr_bb_srv.srv_fmt == srv_fmt &&
            g_sdr_bb_srv.w == bb_desc.Width && g_sdr_bb_srv.h == bb_desc.Height)
        {
            local_bb_srv = g_sdr_bb_srv.srv;
            srv_hit = true;
        }
    }
    if (!srv_hit)
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
        sd.Format = static_cast<DXGI_FORMAT>(srv_fmt);
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MostDetailedMip = 0;
        sd.Texture2D.MipLevels = 1;
        ComPtr<ID3D11ShaderResourceView> created_srv;
        const HRESULT shr = dev->CreateShaderResourceView(
            bb_tex.Get(), &sd, created_srv.GetAddressOf());
        if (FAILED(shr) || !created_srv)
        {
            static std::atomic<std::uint32_t> s_sdr_srv_fail { 0 };
            const std::uint32_t n = s_sdr_srv_fail.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 4u || (n % 256u) == 0u)
            {
                log_msg(2, "ngx_dlssg sdr_uialpha_srv_failed fmt=" + std::to_string(srv_fmt) +
                               " hr=" + std::to_string(static_cast<std::uint32_t>(shr)));
            }
            return;
        }
        local_bb_srv = created_srv;
        ComPtr<ID3D11ShaderResourceView> old_srv;
        {
            std::lock_guard<std::mutex> lock(g_uialpha_mutex);
            if (g_sdr_bb_srv_gen == srv_gen_start && g_uialpha_generation == gen_start &&
                !g_exiting.load(std::memory_order_relaxed))
            {
                old_srv.Attach(g_sdr_bb_srv.srv.Detach());
                g_sdr_bb_srv.srv.Attach(created_srv.Detach());
                g_sdr_bb_srv.device = dev.Get();
                g_sdr_bb_srv.tex_ptr = backbuffer_tex;
                g_sdr_bb_srv.srv_fmt = srv_fmt;
                g_sdr_bb_srv.w = bb_desc.Width;
                g_sdr_bb_srv.h = bb_desc.Height;
            }
        }
    }

    if (g_exiting.load(std::memory_order_acquire) || !local_bb_srv || !local_uialpha_uav)
        return;

    // 派发顺序：OmBindGuard 先解绑 OM（防后缓冲同绑 RTV/SRV 读黑）→ CsStateGuard → 绑 SRV/UAV → Dispatch → 恢复。
    OmBindGuard om_guard;
    if (!om_guard.save_and_unbind(ctx.Get()))
        return;
    CsStateGuard cs_guard;
    cs_guard.save(ctx.Get());
    ctx->CSSetShader(local_cs.Get(), nullptr, 0);
    ID3D11ShaderResourceView *cs_srvs[1] = { local_bb_srv.Get() };
    ctx->CSSetShaderResources(0, 1, cs_srvs);
    ID3D11UnorderedAccessView *cs_uavs[1] = { local_uialpha_uav.Get() };
    ctx->CSSetUnorderedAccessViews(0, 1, cs_uavs, nullptr);
    ctx->Dispatch((dims.display_w + 127u) / 128u, (dims.display_h + 7u) / 8u, 1u);
    cs_guard.restore();
    om_guard.restore();

    bool ready = false;
    {
        std::lock_guard<std::mutex> lock(g_uialpha_mutex);
        if (!g_exiting.load(std::memory_order_relaxed) &&
            g_uialpha_d11 == local_uialpha_d11 && g_uialpha_w == dims.display_w &&
            g_uialpha_h == dims.display_h && g_uialpha_epoch == dims.pool_epoch)
        {
            g_uialpha_frame_ready = true;
            ready = true;
        }
    }
    if (ready)
    {
        NGX_DLSSG_LOG_ONCE(3, dlssg_sdr_uialpha_captured,
                           std::string("ngx_dlssg uialpha_captured w=") +
                               std::to_string(dims.display_w) + " h=" +
                               std::to_string(dims.display_h) + " src=sdr_bb");
    }
}

void on_present_pre(void *proxy_swapchain) noexcept
{
    (void)proxy_swapchain;
    // 2026-12-27（DLSS-G Phase 0）：入口先清零，兜住全部早退/非 3D/eOff/失败分支。
    g_cur_frame_fg_active.store(false, std::memory_order_release);
    g_ui_capture_armed.store(false, std::memory_order_release);
    clear_all_fusion_flags();
    g_hudless_ready_this_frame.store(false, std::memory_order_release);
    g_frame_3d_accepted.store(false, std::memory_order_release);
    g_frame_queried_presented.store(0u, std::memory_order_release);
    clear_staged_snap(false);
    if (!g_active.load(std::memory_order_acquire) ||
        g_disabled.load(std::memory_order_acquire) ||
        g_exiting.load(std::memory_order_acquire))
    {
        g_last_presented_frames.store(1u, std::memory_order_release);
        return;
    }

    // 2026-12-31（N 卡 DLSS-G 后台/失焦挂起）：后台期间门控提交；顶部清理已执行，
    // 并把 presented 倍率重置为 1，避免 OSD 读到后台前的旧值。
    if (g_background_suspend.load(std::memory_order_acquire))
    {
        g_last_presented_frames.store(1u, std::memory_order_release);
        return;
    }

    // 2026-12-25（Reflex Boost 热切）：未热切时仅 1 次 acquire 读；
    // 置于无 token 早退之前，确保非 3D 帧/菜单界面同样即时生效，且不持 g_control_mutex 调 Streamline。
    if (g_reflex_opts_dirty.load(std::memory_order_acquire) &&
        g_sl_features_ready.load(std::memory_order_acquire) &&
        g_reflex_opts_dirty.exchange(false, std::memory_order_acq_rel))
    {
        const bool want_boost = g_reflex_boost.load(std::memory_order_acquire);
        if (want_boost != g_applied_reflex_boost.load(std::memory_order_acquire))
            (void)apply_sl_reflex_options(want_boost, "live_reflex_opts");
    }

    PresentPreActions act {};
    sl::FrameToken *ft = nullptr;
    sl::FrameToken *promoted_ft = nullptr;
    {
        // 2026-12-27：持 g_pcl_mutex -> g_control_mutex 保证与 on_render_submit_start() 的 1,2 严格串行。
        std::lock_guard<std::mutex> pcl_lock(g_pcl_mutex);
        std::lock_guard<std::mutex> lock(g_control_mutex);
        if (!dlssg_submission_allowed())
        {
            g_last_presented_frames.store(1u, std::memory_order_release);
            g_presented_warmup_probes = 0u;
        }
        if (g_disabled.load(std::memory_order_relaxed) ||
            g_exiting.load(std::memory_order_relaxed))
            return;
        if (!g_frame_sm.suspended)
        {
            g_present_thread_id.store(GetCurrentThreadId(), std::memory_order_release);
            g_render_submit_pending.store(false, std::memory_order_release);
        }
        act = g_frame_sm.on_present_pre();
        // 非 3D 帧在此处立即标记中断，确保即使后续获取 token 失败也不漏标。
        if (act.is_non_3d)
        {
            g_last_presented_frames.store(1u, std::memory_order_release);
            g_presented_warmup_probes = 0u;
            g_temporal_reset.mark_discontinuity();
            g_camera_history.clear();
            if (!act.acquire_token)
                promoted_ft = g_primed_token;
            g_primed_token = nullptr;
            if (promoted_ft != nullptr)
                g_cur_token = promoted_ft;
        }
        else if (act.pcl_count > 0u)
        {
            g_primed_token = nullptr;
        }
        ft = g_cur_token;
    }
    if (!act.is_non_3d && act.pcl_count == 0u)
        return;

    const sl::ViewportHandle vp(0);

    if (act.is_non_3d)
    {
        if (act.acquire_token || promoted_ft == nullptr)
        {
            // 非 3D 帧（未预热）：锁外取 token。
            sl::FrameToken *new_ft = nullptr;
            sl::Result r = se_sl_get_new_frame_token(g_core.get_new_frame_token, &new_ft, nullptr);
            if (r != sl::Result::eOk || new_ft == nullptr)
            {
                {
                    std::lock_guard<std::mutex> lock(g_control_mutex);
                    g_frame_sm.on_token_acquire_failed();
                    g_cur_token = nullptr;
                    clear_primed_state_locked();
                }
                NGX_DLSSG_LOG_ONCE(2, dlssg_present_pre_token_failed,
                                   std::string("ngx_dlssg present_pre_token_failed res=") +
                                       std::to_string(static_cast<int>(r)));
                return;
            }

            // 2026-12-20（Stage B）：重新加锁复查后写入 g_cur_token；非 3D 分支额外检查
            // !is_3d_frame && present_pre_done，防止与并发 suspend/destroy 竞态。
            bool valid_frame = false;
            {
                std::lock_guard<std::mutex> lock(g_control_mutex);
                if (!g_disabled.load(std::memory_order_relaxed) &&
                    !g_exiting.load(std::memory_order_relaxed) && g_frame_sm.in_frame &&
                    !g_frame_sm.is_3d_frame && g_frame_sm.present_pre_done)
                {
                    g_cur_token = new_ft;
                    valid_frame = true;
                }
                else
                {
                    g_frame_sm.on_token_acquire_failed();
                    g_cur_token = nullptr;
                    clear_primed_state_locked();
                }
            }
            if (!valid_frame)
                return;
            ft = new_ft;
        }
        else
        {
            ft = promoted_ft;
        }

        {
            std::lock_guard<std::mutex> lock(g_uialpha_mutex);
            // 2026-12-24（重叠期 passthrough 输出备选）：双保险清空，依赖桥回调先调用
            // on_sdr_ui_extract_pre_present 的调用顺序约束；复用既有锁块，不新增锁。
            clear_uialpha_expected_outputs_locked();
            g_uialpha_frame_ready = false;
        }
        {
            std::lock_guard<std::mutex> lock(g_control_mutex);
            g_uialpha_tagged_prev = false;
            g_last_dims.uialpha_fmt = 0u;
        }

        // 非 3D 帧：slSetConstants(reset=true) → clear_tags（清 4 个 tag，每项 .resource=nullptr）
        //           → slDLSSGSetOptions(eOff, numFramesToGenerate=1, flags=eRetainResourcesWhenOff)
        //           → slPCLSetMarker(0..4)。
        const SwapchainDescSnapshot sc_desc = copy_swapchain_desc();
        ConstantsInput ci {};
        ci.reset = true;
        const float w = sc_desc.width != 0 ? static_cast<float>(sc_desc.width) : 1.0f;
        const float h = sc_desc.height != 0 ? static_cast<float>(sc_desc.height) : 1.0f;
        ci.render_w = w;
        ci.render_h = h;
        ci.display_w = w;
        ci.display_h = h;
        ci.motion_scale_x = w;
        ci.motion_scale_y = h;
        const ConstantsData cd = build_constants(ci);
        sl::Constants sc {};
        fill_sl_constants(cd, sc);
        bool send_non_3d_constants = false;
        {
            std::lock_guard<std::mutex> lock(g_control_mutex);
            send_non_3d_constants = !g_disabled.load(std::memory_order_relaxed) &&
                                    !g_exiting.load(std::memory_order_relaxed) &&
                                    g_cur_token == ft &&
                                    g_frame_sm.try_begin_constants_send();
        }
        if (send_non_3d_constants)
            (void)se_sl_set_constants(g_core.set_constants, &sc, ft, &vp);

        if (act.clear_tags)
        {
            // 2026-12-20（Stage B）：v2.14.16 无 slClearTagList；移除 tag 需
            // 传 4 个 ResourceTag 且每项 .resource=nullptr，绝不能传 tags=nullptr, numResources=4。
            sl::ResourceTag tags[4] = {
                sl::ResourceTag(nullptr, sl::kBufferTypeDepth,
                                sl::ResourceLifecycle::eValidUntilPresent, nullptr),
                sl::ResourceTag(nullptr, sl::kBufferTypeMotionVectors,
                                sl::ResourceLifecycle::eValidUntilPresent, nullptr),
                sl::ResourceTag(nullptr, sl::kBufferTypeHUDLessColor,
                                sl::ResourceLifecycle::eValidUntilPresent, nullptr),
                sl::ResourceTag(nullptr, sl::kBufferTypeUIAlpha,
                                sl::ResourceLifecycle::eValidUntilPresent, nullptr),
            };
            (void)se_sl_set_tag_for_frame(g_core.set_tag_for_frame, ft, &vp, tags, 4u);
        }

        if (g_feature_fns.dlssg_set_options != nullptr)
        {
            // 2026-12-21（P5）：非 3D 分支也走同一缓存 helper（eOff 键）。
            const DlssgOptionsKey off_key = make_dlssg_options_key(
                sl::DLSSGMode::eOff, sc_desc, 0, 0, 0, 0, 0, 0);
            sl::DLSSGOptions dopt =
                build_dlssg_options(sl::DLSSGMode::eOff, sc_desc, 0, 0, 0, 0, 0);
            const sl::Result rr = submit_dlssg_options_cached(off_key, dopt);
            if (rr != sl::Result::eOk)
            {
                NGX_DLSSG_LOG_ONCE(2, dlssg_options_off_failed,
                                   std::string("ngx_dlssg options_off_failed res=") +
                                       std::to_string(static_cast<int>(rr)));
            }
        }

        if ((act.pcl_count > 0u ||
             g_pcl_ping_pending.load(std::memory_order_acquire)) &&
            ft != nullptr && g_feature_fns.pcl_set_marker != nullptr)
        {
            std::lock_guard<std::mutex> pcl_lock(g_pcl_mutex);
            bool ok_to_emit = false;
            {
                std::lock_guard<std::mutex> lock(g_control_mutex);
                ok_to_emit = !g_disabled.load(std::memory_order_relaxed) &&
                             !g_exiting.load(std::memory_order_relaxed) &&
                             !g_frame_sm.suspended &&
                             g_cur_token == ft;
            }
            if (ok_to_emit)
            {
                // 2026-12-27（DLSS-G PCL Ping 握手）：在 ePresentStart 之前发射 pending ping；
                // 若循环内不含 ePresentStart，则在循环后兜底发射一次。
                bool ping_emitted_in_loop = false;
                for (std::size_t i = 0; i < act.pcl_count; ++i)
                {
                    const auto mk = static_cast<sl::PCLMarker>(act.pcl_markers[i]);
                    if (!ping_emitted_in_loop && mk == sl::PCLMarker::ePresentStart)
                    {
                        emit_pending_pcl_ping_under_pcl_mutex(ft);
                        ping_emitted_in_loop = true;
                    }
                    (void)se_sl_pcl_set_marker(g_feature_fns.pcl_set_marker, mk, ft);
                }
                if (!ping_emitted_in_loop)
                    emit_pending_pcl_ping_under_pcl_mutex(ft);
            }
        }
    }
    else
    {
        // 3D 帧：token 已在 on_upscale_submit 取得；消费本帧 UIAlpha 捕获结果，
        // 按需打 kBufferTypeUIAlpha tag 并调用 slDLSSGSetOptions(eOn)，再补 PCL 3,4。
        ComPtr<ID3D11Texture2D> local_uialpha_d11;
        std::uint64_t ua_epoch = 0;
        std::uint64_t ua_gen = 0;
        std::uint32_t ua_w = 0;
        std::uint32_t ua_h = 0;
        bool ua_ready = false;
        {
            std::lock_guard<std::mutex> lock(g_uialpha_mutex);
            if (g_uialpha_frame_ready && g_uialpha_d11)
            {
                local_uialpha_d11 = g_uialpha_d11;
                ua_epoch = g_uialpha_epoch;
                ua_gen = g_uialpha_generation;
                ua_w = g_uialpha_w;
                ua_h = g_uialpha_h;
                ua_ready = true;
            }
            g_uialpha_frame_ready = false;
            // 2026-12-24（重叠期 passthrough 输出备选）：双保险清空，依赖桥回调先调用
            // on_sdr_ui_extract_pre_present 的调用顺序约束；复用既有锁块，不新增锁。
            clear_uialpha_expected_outputs_locked();
        }
        if (ft == nullptr)
            return;

        if (!act.forced_off)
        {
        // 2026-12-23（官方 MFG）：固定 3x..6x 或 dynamic 时，先按 slDLSSGGetState 能力探测
        // （每交换链最多一次，锁外调用）；默认 on/2x 不探测，保持零额外调用。
        MfgConfig mfg_cfg {};
        MfgCapabilities mfg_caps_snap {};
        SwapchainDescSnapshot sc_desc {};
        FrameDimsCache dims {};
        bool probe_attempted = false;
        std::uint64_t req_opts_epoch = 0;
        {
            std::lock_guard<std::mutex> lock(g_control_mutex);
            if (g_disabled.load(std::memory_order_relaxed) ||
                g_exiting.load(std::memory_order_relaxed))
                return;
            mfg_cfg = g_mfg_config;
            mfg_caps_snap = g_mfg_caps;
            probe_attempted = g_mfg_probe_attempted_this_swapchain;
            sc_desc = g_swapchain_desc;
            dims = g_last_dims;
            // 2026-12-27：捕获请求时的 opts epoch，用于拦截锁外失败分支被热切抢占后的陈旧反写。
            req_opts_epoch = g_opts_epoch;
        }
        bool probe_log_caps = false;
        bool probe_failed = false;
        sl::Result probe_fail_res = sl::Result::eOk;
        if (!mfg_caps_snap.probed && !probe_attempted && mfg_needs_capability_probe(mfg_cfg) &&
            g_feature_fns.dlssg_get_state != nullptr)
        {
            sl::DLSSGState probe_st {};
            const sl::ViewportHandle probe_vp(0);
            // 用 eOff 探测：实测（RTX 40）首次 slDLSSGSetOptions(eOn) 前即可返回完整硬件能力，
            // 且不会触发任何帧生成状态切换。
            const sl::DLSSGOptions probe_opts = build_dlssg_options(
                sl::DLSSGMode::eOff, sc_desc, dims.render_w, dims.render_h,
                dims.display_w, dims.display_h, dims.hudless_fmt, 0u, 1u, 0u);
            const sl::Result probe_res = se_sl_dlssg_get_state(
                g_feature_fns.dlssg_get_state, &probe_vp, &probe_st, &probe_opts);
            {
                std::lock_guard<std::mutex> lock(g_control_mutex);
                if (!g_exiting.load(std::memory_order_relaxed) &&
                    !g_disabled.load(std::memory_order_relaxed))
                {
                    g_mfg_probe_attempted_this_swapchain = true;
                    if (probe_res == sl::Result::eOk)
                    {
                        g_vsync_unsupported_for_fg.store(
                            probe_st.bIsVsyncSupportAvailable == sl::Boolean::eFalse,
                            std::memory_order_release);
                        g_mfg_caps.probed = true;
                        g_mfg_caps.max_frames_to_generate =
                            probe_st.numFramesToGenerateMax >= 1u
                                ? probe_st.numFramesToGenerateMax
                                : 1u;
                        g_mfg_caps.dynamic_mfg_supported =
                            (probe_st.bIsDynamicMFGSupported == sl::Boolean::eTrue);
                        if (!g_caps_logged_this_swapchain)
                        {
                            g_caps_logged_this_swapchain = true;
                            probe_log_caps = true;
                        }
                    }
                    else
                    {
                        // 探测失败：保持 probed=false，让 resolve_effective_mfg 返回 PendingProbe2x
                        // （静默 2x，不误打印 mfg_clamped/mfg_fallback）；后续 on_present_post
                        // 查询成功仍会刷新真实能力。
                        probe_failed = true;
                        probe_fail_res = probe_res;
                    }
                    mfg_caps_snap = g_mfg_caps;
                }
            }
            if (probe_log_caps)
            {
                const std::uint64_t vram_mb =
                    probe_st.estimatedVRAMUsageInBytes / (1024ull * 1024ull);
                log_msg(3, std::string("ngx_dlssg caps mode=eOff max_gen=") +
                               std::to_string(probe_st.numFramesToGenerateMax) +
                               " dyn_mfg=" +
                               (probe_st.bIsDynamicMFGSupported == sl::Boolean::eTrue ? "1" : "0") +
                               " vsync_sup=" +
                               (probe_st.bIsVsyncSupportAvailable == sl::Boolean::eTrue ? "1" : "0") +
                               " min_dim=" + std::to_string(probe_st.minWidthOrHeight) +
                               " vram_mb=" + std::to_string(vram_mb));
            }
            if (probe_failed)
            {
                log_msg(2, std::string("ngx_dlssg mfg_probe_failed res=") +
                               std::to_string(static_cast<int>(probe_fail_res)) +
                               " fallback=2x");
            }
        }
        const EffectiveMfgOptions eff = resolve_effective_mfg(mfg_cfg, mfg_caps_snap);
        const sl::DLSSGMode active_sl_mode = to_sl_dlssg_mode(eff.mode);
        const std::uint32_t eff_gen = eff.num_frames_to_generate;
        const std::uint32_t eff_target_fps = eff.dynamic_target_fps;
        if (eff.outcome == MfgResolveOutcome::ClampedToMax ||
            eff.outcome == MfgResolveOutcome::FallbackDynamic)
        {
            bool need_adjust_log = false;
            {
                std::lock_guard<std::mutex> lock(g_control_mutex);
                if (!g_mfg_adjust_logged_this_swapchain &&
                    !g_exiting.load(std::memory_order_relaxed))
                {
                    g_mfg_adjust_logged_this_swapchain = true;
                    need_adjust_log = true;
                }
            }
            if (need_adjust_log)
            {
                if (eff.outcome == MfgResolveOutcome::ClampedToMax)
                {
                    log_msg(2, "ngx_dlssg mfg_clamped requested=" +
                                   std::to_string(mfg_cfg.num_frames_to_generate + 1u) +
                                   "x effective=" + std::to_string(eff_gen + 1u) +
                                   "x max_gen=" +
                                   std::to_string(mfg_caps_snap.max_frames_to_generate));
                }
                else
                {
                    log_msg(2, "ngx_dlssg mfg_fallback requested=dynamic effective=2x dyn_mfg=0");
                }
            }
        }

        ComPtr<ID3D12Resource> local_uialpha_d12;
        bool need_clear_uialpha = false;
        bool uialpha_open_failed = false;
        bool preset_a_latch_hit = false;
        std::uint64_t reset_epoch = 0;
        {
            std::lock_guard<std::mutex> lock(g_control_mutex);
            if (g_disabled.load(std::memory_order_relaxed) ||
                g_exiting.load(std::memory_order_relaxed))
                return;
            reset_epoch = g_temporal_reset.current_epoch();
            // 2026-12-21（P5 复审）：Preset A 锁存指纹判定必须前移到打开共享纹理与打 UIAlpha tag
            // 之前 —— 锁存命中时不再打开/打 tag（若上帧曾 tag 则清 tag），并令 uialpha_ok=false。
            if (g_uialpha_preset_a_latch.active)
            {
                const DlssgOptionsKey probe = make_dlssg_options_key(
                    active_sl_mode, sc_desc, dims.render_w, dims.render_h,
                    dims.display_w, dims.display_h, dims.hudless_fmt, kDxgiFormatR8Unorm,
                    eff_gen, eff_target_fps);
                if (uialpha_latch_matches(g_uialpha_preset_a_latch, probe))
                    preset_a_latch_hit = true;
                else
                    g_uialpha_preset_a_latch.active = false;
            }
            if (!preset_a_latch_hit && ua_ready && local_uialpha_d11 && dims.hudless_fmt != 0u &&
                ua_epoch == dims.pool_epoch && ua_w == dims.display_w &&
                ua_h == dims.display_h && dims.display_w != 0u && dims.display_h != 0u)
            {
                if (!open_shared_d3d12_locked(g_d12_uialpha, local_uialpha_d11.Get(),
                                              ua_epoch, ua_w, ua_h, kDxgiFormatR8Unorm,
                                              local_uialpha_d12, ua_gen))
                {
                    local_uialpha_d12.Reset();
                    uialpha_open_failed = true;
                }
            }
            need_clear_uialpha = (!local_uialpha_d12 && g_uialpha_tagged_prev);
            g_uialpha_tagged_prev = (local_uialpha_d12 != nullptr);
            g_last_dims.uialpha_fmt = local_uialpha_d12 ? kDxgiFormatR8Unorm : 0u;
        }
        if (uialpha_open_failed)
        {
            static std::atomic<std::uint32_t> s_ua_open_fail { 0 };
            const std::uint32_t n = s_ua_open_fail.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 4u || (n % 256u) == 0u)
                log_msg(2, "ngx_dlssg uialpha_open_shared_failed");
        }

        sl::Extent ext_display { 0, 0, dims.display_w, dims.display_h };
        sl::Resource r_uialpha(sl::ResourceType::eTex2d, local_uialpha_d12.Get(),
                               D3D12_RESOURCE_STATE_COMMON);
        bool uialpha_ok = (local_uialpha_d12 != nullptr);
        if (local_uialpha_d12)
        {
            sl::ResourceTag ua_tag(&r_uialpha, sl::kBufferTypeUIAlpha,
                                   sl::ResourceLifecycle::eValidUntilPresent, &ext_display);
            const sl::Result ua_res =
                se_sl_set_tag_for_frame(g_core.set_tag_for_frame, ft, &vp, &ua_tag, 1u);
            if (ua_res != sl::Result::eOk)
            {
                static std::atomic<std::uint32_t> s_ua_tag_fail { 0 };
                const std::uint32_t n = s_ua_tag_fail.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 4u || (n % 256u) == 0u)
                {
                    log_msg(2, std::string("ngx_dlssg uialpha_tag_failed res=") +
                                   std::to_string(static_cast<int>(ua_res)));
                }
                uialpha_ok = false;
                {
                    std::lock_guard<std::mutex> lock(g_control_mutex);
                    g_uialpha_tagged_prev = false;
                    g_last_dims.uialpha_fmt = 0u;
                }
            }
        }
        else if (need_clear_uialpha)
        {
            sl::ResourceTag clear_ua(nullptr, sl::kBufferTypeUIAlpha,
                                     sl::ResourceLifecycle::eValidUntilPresent, nullptr);
            (void)se_sl_set_tag_for_frame(g_core.set_tag_for_frame, ft, &vp, &clear_ua, 1u);
        }

        if (g_feature_fns.dlssg_set_options != nullptr)
        {
            const std::uint32_t ua_fmt_opt = uialpha_ok ? kDxgiFormatR8Unorm : 0u;
            // 2026-12-21（P5）：锁存命中已在打开纹理/tag 之前判定（uialpha_ok 已置 false）。
            const std::uint32_t effective_ua_fmt = ua_fmt_opt;
            const DlssgOptionsKey key = make_dlssg_options_key(
                active_sl_mode, sc_desc, dims.render_w, dims.render_h,
                dims.display_w, dims.display_h, dims.hudless_fmt, effective_ua_fmt,
                eff_gen, eff_target_fps);
            sl::DLSSGOptions dopt = build_dlssg_options(
                active_sl_mode, sc_desc, dims.render_w, dims.render_h,
                dims.display_w, dims.display_h, dims.hudless_fmt, effective_ua_fmt,
                eff_gen, eff_target_fps);
            sl::Result rr = submit_dlssg_options_cached(key, dopt);
            const bool is_mfg_request =
                (active_sl_mode == sl::DLSSGMode::eDynamic || eff_gen > 1u);
            bool stale_opts_epoch = false;
            bool preset_a_attempted = false;
            std::uint64_t fallback_epoch = 0;
            if (rr == sl::Result::eOk)
            {
                if (uialpha_ok && effective_ua_fmt != 0u)
                    g_uialpha_opt_fail_streak.store(0, std::memory_order_relaxed);
                // 因 slDLSSGSetOptions 延后到 on_present_pre，UIR A<->B 切换在帧 N 发生时，
                // 帧 N 的 slSetConstants 已发完；此处记账会在帧 N+1 首帧触发 1 次 uir_switch（固有 1 帧滞后）。
                std::lock_guard<std::mutex> lock(g_control_mutex);
                if (!g_disabled.load(std::memory_order_relaxed) &&
                    !g_exiting.load(std::memory_order_relaxed))
                {
                    (void)g_temporal_reset.note_3d_uir_if_epoch(
                        dims.hudless_fmt != 0u && effective_ua_fmt != 0u, reset_epoch);
                }
            }
            else if (uialpha_ok && effective_ua_fmt != 0u)
            {
                // 2026-12-27：保留首次失败码；锁外设参期间若发生热切/失效，跳过重试与失败记账。
                const sl::Result initial_rr = rr;
                static std::atomic<std::uint32_t> s_ua_opt_fail { 0 };
                auto log_ua_opt_fail = [&]()
                {
                    const std::uint32_t n =
                        s_ua_opt_fail.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (n <= 4u || (n % 256u) == 0u)
                    {
                        log_msg(2, std::string("ngx_dlssg uialpha_set_options_failed res=") +
                                       std::to_string(static_cast<int>(initial_rr)));
                    }
                };
                {
                    std::lock_guard<std::mutex> lock(g_control_mutex);
                    if (!dlssg_opts_epoch_still_valid(req_opts_epoch, g_opts_epoch))
                        stale_opts_epoch = true;
                }
                if (!stale_opts_epoch)
                {
                    sl::ResourceTag clear_ua(nullptr, sl::kBufferTypeUIAlpha,
                                             sl::ResourceLifecycle::eValidUntilPresent, nullptr);
                    (void)se_sl_set_tag_for_frame(g_core.set_tag_for_frame, ft, &vp, &clear_ua, 1u);
                    // 2026-12-21（P5）+ 2026-12-27：已清 tag 后短锁复核 epoch；
                    // 无论是否陈旧都必须清 UIAlpha tag 追踪态，仅有效时失效缓存并捕获 fallback_epoch。
                    std::lock_guard<std::mutex> lock(g_control_mutex);
                    g_uialpha_tagged_prev = false;
                    g_last_dims.uialpha_fmt = 0u;
                    if (!dlssg_opts_epoch_still_valid(req_opts_epoch, g_opts_epoch))
                    {
                        stale_opts_epoch = true;
                    }
                    else
                    {
                        invalidate_dlssg_opts_locked();
                        fallback_epoch = g_opts_epoch;
                    }
                }
                if (!stale_opts_epoch)
                {
                    preset_a_attempted = true;
                    // 回退一次 Preset A（无 UIAlpha / 无 UIR），保持原 mode/gen，不直接锁存关闭。
                    const DlssgOptionsKey fallback_key = make_dlssg_options_key(
                        active_sl_mode, sc_desc, dims.render_w, dims.render_h,
                        dims.display_w, dims.display_h, dims.hudless_fmt, 0u,
                        eff_gen, eff_target_fps);
                    sl::DLSSGOptions fallback_opt = build_dlssg_options(
                        active_sl_mode, sc_desc, dims.render_w, dims.render_h,
                        dims.display_w, dims.display_h, dims.hudless_fmt, 0u,
                        eff_gen, eff_target_fps);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    const std::uint64_t prof_set_t0 = diag_qpc_now();
#endif
                    rr = se_sl_dlssg_set_options(g_feature_fns.dlssg_set_options, &vp, &fallback_opt);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    record_dlssg_prof_set_options(
                        diag_qpc_delta_us(prof_set_t0, diag_qpc_now()));
#endif
                    if (rr == sl::Result::eOk)
                    {
                        bool commit_uialpha_fail = false;
                        {
                            std::lock_guard<std::mutex> lock(g_control_mutex);
                            if (dlssg_opts_epoch_still_valid(fallback_epoch, g_opts_epoch))
                            {
                                commit_uialpha_fail = true;
                                g_last_submitted_opts = fallback_key;
                                g_uialpha_preset_a_latch.active = true;
                                g_uialpha_preset_a_latch.mode = fallback_key.mode;
                                g_uialpha_preset_a_latch.num_frames_to_generate =
                                    fallback_key.num_frames_to_generate;
                                g_uialpha_preset_a_latch.dynamic_target_fps =
                                    fallback_key.dynamic_target_fps;
                                g_uialpha_preset_a_latch.render_w = fallback_key.render_w;
                                g_uialpha_preset_a_latch.render_h = fallback_key.render_h;
                                g_uialpha_preset_a_latch.color_w = fallback_key.color_w;
                                g_uialpha_preset_a_latch.color_h = fallback_key.color_h;
                                g_uialpha_preset_a_latch.sc_format = fallback_key.color_format;
                                g_uialpha_preset_a_latch.hudless_fmt = fallback_key.hudless_fmt;
                                g_uialpha_preset_a_latch.uialpha_fmt = ua_fmt_opt;
                                // Preset A 回退成功时实际生效态无 UIAlpha/UIR。
                                if (!g_disabled.load(std::memory_order_relaxed) &&
                                    !g_exiting.load(std::memory_order_relaxed))
                                {
                                    (void)g_temporal_reset.note_3d_uir_if_epoch(false, reset_epoch);
                                }
                            }
                        }
                        if (commit_uialpha_fail)
                        {
                            log_ua_opt_fail();
                            const std::uint32_t streak =
                                g_uialpha_opt_fail_streak.fetch_add(1, std::memory_order_relaxed) + 1;
                            if (streak >= 3u &&
                                !g_uialpha_sticky_disabled.exchange(true, std::memory_order_acq_rel))
                            {
                                log_msg(2, "ngx_dlssg uialpha_sticky_disabled streak=3");
                            }
                        }
                    }
                    else if (!is_mfg_request)
                    {
                        // 非 MFG（2x）连 Preset A 也失败时保留原告警；MFG 失败不误报 UIAlpha 故障。
                        log_ua_opt_fail();
                    }
                }
            }
            bool mfg_fb_attempted = false;
            std::uint64_t mfg_fb_epoch = 0;
            if (!stale_opts_epoch && rr != sl::Result::eOk && is_mfg_request)
            {
                // 2026-12-23（官方 MFG fail-open）+ 2026-12-27：
                // 锁存回退前先复核 epoch，防止并发热切的新模式被陈旧失败帧反写锁回 2x。
                const std::uint64_t expected_opts_epoch =
                    preset_a_attempted ? fallback_epoch : req_opts_epoch;
                {
                    std::lock_guard<std::mutex> lock(g_control_mutex);
                    if (!dlssg_opts_epoch_still_valid(expected_opts_epoch, g_opts_epoch))
                    {
                        stale_opts_epoch = true;
                    }
                    else
                    {
                        invalidate_dlssg_opts_locked();
                        g_mfg_caps.fallback_2x_latched = true;
                        mfg_fb_epoch = g_opts_epoch;
                    }
                }
                if (!stale_opts_epoch)
                {
                    mfg_fb_attempted = true;
                    const std::uint32_t fb_ua_fmt =
                        preset_a_attempted ? 0u : effective_ua_fmt;
                    const DlssgOptionsKey fb2x_key = make_dlssg_options_key(
                        sl::DLSSGMode::eOn, sc_desc, dims.render_w, dims.render_h,
                        dims.display_w, dims.display_h, dims.hudless_fmt, fb_ua_fmt, 1u, 0u);
                    sl::DLSSGOptions fb2x_opt = build_dlssg_options(
                        sl::DLSSGMode::eOn, sc_desc, dims.render_w, dims.render_h,
                        dims.display_w, dims.display_h, dims.hudless_fmt, fb_ua_fmt, 1u, 0u);
                    const sl::Result old_rr = rr;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    const std::uint64_t prof_mfg_fb_t0 = diag_qpc_now();
#endif
                    rr = se_sl_dlssg_set_options(g_feature_fns.dlssg_set_options, &vp, &fb2x_opt);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    record_dlssg_prof_set_options(
                        diag_qpc_delta_us(prof_mfg_fb_t0, diag_qpc_now()));
#endif
                    log_msg(rr == sl::Result::eOk ? 2 : 1,
                            std::string("ngx_dlssg mfg_set_options_fallback res=") +
                                std::to_string(static_cast<int>(old_rr)) +
                                " retry2x_res=" + std::to_string(static_cast<int>(rr)));
                    if (rr == sl::Result::eOk)
                    {
                        std::lock_guard<std::mutex> lock(g_control_mutex);
                        if (dlssg_opts_epoch_still_valid(mfg_fb_epoch, g_opts_epoch))
                        {
                            g_last_submitted_opts = fb2x_key;
                            if (!g_disabled.load(std::memory_order_relaxed) &&
                                !g_exiting.load(std::memory_order_relaxed))
                            {
                                (void)g_temporal_reset.note_3d_uir_if_epoch(
                                    dims.hudless_fmt != 0u && fb_ua_fmt != 0u, reset_epoch);
                            }
                        }
                    }
                }
            }
            if (!stale_opts_epoch && rr != sl::Result::eOk)
            {
                // 2026-12-27：锁外 set_options 失败后、latch_disabled 前再复核一次最新预期 epoch，
                // 避免非 MFG 或 2x 回退失败遇并发热切时误关停 DLSS-G 或跳过 ePresentStart。
                const std::uint64_t latest_expected_epoch =
                    mfg_fb_attempted ? mfg_fb_epoch
                                     : (preset_a_attempted ? fallback_epoch : req_opts_epoch);
                std::lock_guard<std::mutex> lock(g_control_mutex);
                if (!dlssg_opts_epoch_still_valid(latest_expected_epoch, g_opts_epoch))
                    stale_opts_epoch = true;
            }
            // 2026-12-27：stale_opts_epoch 时不得提前 return，需继续发射 ePresentStart 以与 PresentEnd 配对。
            if (!stale_opts_epoch && rr != sl::Result::eOk)
            {
                latch_disabled("set_options_on_failed", static_cast<int>(rr));
                return;
            }
            // 2026-12-27（DLSS-G Phase 0）：统一在 3D 分支尾部记录当帧 DLSS-G 是否真实激活
            // （覆盖缓存命中返回 eOk、Preset A 回退成功、以及 MFG 回退 2x 成功三条路径）。
            const bool fg_active_this_frame =
                !stale_opts_epoch && rr == sl::Result::eOk &&
                (mfg_fb_attempted || active_sl_mode != sl::DLSSGMode::eOff);
            g_cur_frame_fg_active.store(fg_active_this_frame, std::memory_order_release);
        }
        }
        else
        {
            // 2027-01-02（H4-1 §49）：本帧已被 gap_reset 强降级为 eOff，跳过 UIAlpha 与 eOn，
            // 保持 g_cur_frame_fg_active=false / 倍率 1，交由尾部 PCL 3,4 与 on_present_post 闭合。
            g_last_presented_frames.store(1u, std::memory_order_release);
        }

        if (act.pcl_count > 0u && ft != nullptr && g_feature_fns.pcl_set_marker != nullptr)
        {
            std::lock_guard<std::mutex> pcl_lock(g_pcl_mutex);
            bool ok_to_emit = false;
            {
                std::lock_guard<std::mutex> lock(g_control_mutex);
                ok_to_emit = !g_disabled.load(std::memory_order_relaxed) &&
                             !g_exiting.load(std::memory_order_relaxed) &&
                             !g_frame_sm.suspended &&
                             g_cur_token == ft;
            }
            if (ok_to_emit)
            {
                // 2026-12-27（DLSS-G PCL Ping 握手）：3D 帧在 ePresentStart 之前发射 pending ping。
                emit_pending_pcl_ping_under_pcl_mutex(ft);
                for (std::size_t i = 0; i < act.pcl_count; ++i)
                {
                    (void)se_sl_pcl_set_marker(g_feature_fns.pcl_set_marker,
                                               static_cast<sl::PCLMarker>(act.pcl_markers[i]), ft);
                }
            }
        }
    }
}

void on_present_post(void *proxy_swapchain, std::int32_t present_hr,
                     std::uint64_t v_post) noexcept
{
    (void)proxy_swapchain;
    g_cur_frame_fg_active.store(false, std::memory_order_release);
    g_hudless_ready_this_frame.store(false, std::memory_order_release);
    const std::uint32_t frame_queried_presented =
        g_frame_queried_presented.exchange(0u, std::memory_order_acq_rel);
    // 2026-12-31（N 卡 DLSS-G 后台/失焦挂起）：后台期间不推进状态机/不查询状态，顶部已清本帧标志。
    if (g_background_suspend.load(std::memory_order_acquire))
        return;
    if (!g_active.load(std::memory_order_acquire) ||
        g_exiting.load(std::memory_order_acquire))
        return;

    PresentPostActions act {};
    sl::FrameToken *ft = nullptr;
    bool was_3d = false;
    bool allow_prime = false;
    bool xefg_mode_snap = false;
    bool is_suspended_snap = false;
    std::uint64_t captured_epoch = 0;
    SwapchainDescSnapshot sc_desc {};
    FrameDimsCache dims {};
    std::vector<ComPtr<ID3D12Resource>> to_destroy;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        if (g_exiting.load(std::memory_order_relaxed))
            return;
        if (v_post != 0)
            g_last_v_post = v_post;
        was_3d = g_frame_sm.is_3d_frame && !g_frame_sm.forced_off_this_frame;
        act = g_frame_sm.on_present_post(present_hr);
        // 2026-12-30（XeFG 双缓冲共享输入 Ping-Pong）：仅 XeFG、本帧确有 3D 帧且 Present 成功（present_hr >= 0）时翻槽，
        // 避免 FAILED(hr) 跳过 inputs_fence Wait 后翻槽导致下一帧覆写仍在飞的另一 bank（WAR 竞态）。
        const bool xefg_mode = g_xefg_native_mode.load(std::memory_order_acquire);
        xefg_mode_snap = xefg_mode;
        is_suspended_snap = g_frame_sm.suspended;
        const std::uint32_t cur_bank = g_input_bank_idx.load(std::memory_order_acquire);
        g_input_bank_idx.store(
            next_input_bank_after_present(xefg_mode, act.emit_present_end && was_3d,
                                          present_hr, cur_bank),
            std::memory_order_release);
        ft = g_cur_token;
        if (act.emit_present_end)
        {
            // 2026-12-27（R1 MINOR #5）：立即清零 g_cur_token，早于后续锁外查询与预热。
            g_cur_token = nullptr;
            g_render_submit_pending.store(false, std::memory_order_release);
            g_primed_token = nullptr;
        }
        if (!g_disabled.load(std::memory_order_relaxed) && !g_frame_sm.suspended)
            g_present_thread_id.store(GetCurrentThreadId(), std::memory_order_release);
        captured_epoch = g_prime_epoch;
        allow_prime = act.should_sleep &&
                      g_active.load(std::memory_order_relaxed) &&
                      !g_disabled.load(std::memory_order_relaxed) &&
                      !g_exiting.load(std::memory_order_relaxed) &&
                      !g_frame_sm.suspended &&
                      dlssg_submission_allowed();
        sc_desc = g_swapchain_desc;
        dims = g_last_dims;
        sweep_retired_locked(to_destroy);
    }
    // 先清理一轮退休资源（锁外释放，不持 g_control_mutex）。
    to_destroy.clear();

    // 1) PresentEnd(5)：只要本帧 present_pre 已执行，先无条件发（即使 present_hr < 0）。
    if (act.emit_present_end && ft != nullptr && g_feature_fns.pcl_set_marker != nullptr)
    {
        std::lock_guard<std::mutex> pcl_lock(g_pcl_mutex);
        const sl::Result end_res =
            se_sl_pcl_set_marker(g_feature_fns.pcl_set_marker, sl::PCLMarker::ePresentEnd, ft);
        if (end_res != sl::Result::eOk)
        {
            static std::atomic<std::uint32_t> s_present_end_fail_count { 0 };
            const std::uint32_t n =
                s_present_end_fail_count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 4u || (n % 256u) == 0u)
            {
                log_msg(2, "ngx_dlssg present_end_failed res=" +
                               std::to_string(static_cast<int>(end_res)));
            }
        }
    }

    // 2) 2026-12-27：将状态查询前移至下一帧预热之前，避免 slDLSSGGetState 污染下一帧 Simulation 区间。
    //    key 变化 / 恢复 eOk / 生命周期重置后首帧立即采样）。查询参数按 P5 当前生效的
    //    Preset A 锁存态（已锁存则 effective_uialpha_fmt = 0）构造，确保与实际下发一致。
    if (act.query_state)
    {
        const auto get_state_fn = g_feature_fns.dlssg_get_state;
        StateSampleKey cur_key {};
        cur_key.was_3d = was_3d;
        cur_key.render_w = was_3d ? dims.render_w : 0u;
        cur_key.render_h = was_3d ? dims.render_h : 0u;
        cur_key.display_w = was_3d ? dims.display_w : 0u;
        cur_key.display_h = was_3d ? dims.display_h : 0u;
        cur_key.hudless_fmt = was_3d ? dims.hudless_fmt : 0u;
        std::uint32_t ua_fmt_for_query = was_3d ? dims.uialpha_fmt : 0u;
        sl::DLSSGMode query_mode = was_3d ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
        Mode query_eff_mode = Mode::Off;
        std::uint32_t query_gen = 1u;
        std::uint32_t query_target_fps = 0u;
        bool key_changed = false;
        bool need_query = false;
        std::uint64_t opts_epoch = 0;
        {
            std::lock_guard<std::mutex> lock(g_control_mutex);
            opts_epoch = g_opts_epoch;
            if (was_3d)
            {
                const EffectiveMfgOptions eff =
                    resolve_effective_mfg(g_mfg_config, g_mfg_caps);
                query_eff_mode = eff.mode;
                query_mode = to_sl_dlssg_mode(eff.mode);
                query_gen = eff.num_frames_to_generate;
                query_target_fps = eff.dynamic_target_fps;
            }
            if (was_3d && g_uialpha_preset_a_latch.active)
            {
                const DlssgOptionsKey probe = make_dlssg_options_key(
                    query_mode, sc_desc, dims.render_w, dims.render_h,
                    dims.display_w, dims.display_h, dims.hudless_fmt, dims.uialpha_fmt,
                    query_gen, query_target_fps);
                if (uialpha_latch_matches(g_uialpha_preset_a_latch, probe))
                    ua_fmt_for_query = 0u;
            }
            cur_key.effective_uialpha_fmt = ua_fmt_for_query;
            cur_key.effective_mode = static_cast<std::uint32_t>(query_mode);
            cur_key.num_frames_to_generate = query_gen;
            cur_key.dynamic_target_fps = query_target_fps;
            // 2026-12-25（OSD/FPS 浮窗 FG 呈现帧率检测）：必须在 begin() 覆写 prev_key 前判定键变化。
            key_changed = !g_state_sample_gate.has_prev_key ||
                          (cur_key != g_state_sample_gate.prev_key);
            if (key_changed)
                g_presented_warmup_probes = 0u;
            // 2026-12-27：eDynamic 下每 30 帧刷新呈现倍率，is_periodic() 日志周期仍保持 180 帧。
            need_query = g_state_sample_gate.begin(
                cur_key, query_mode == sl::DLSSGMode::eDynamic ? 30u : 180u);
            const bool can_present_fg =
                was_3d && query_mode != sl::DLSSGMode::eOff &&
                dlssg_submission_allowed() && !g_frame_sm.suspended &&
                !g_disabled.load(std::memory_order_relaxed);
            if (!can_present_fg)
            {
                g_presented_warmup_probes = 0u;
                g_last_presented_frames.store(1u, std::memory_order_release);
            }
            else if (g_presented_warmup_probes > 0u)
            {
                if (!need_query)
                {
                    --g_presented_warmup_probes;
                    need_query = true;
                }
                else if (!key_changed)
                {
                    // 防止与 StateSampleGate 的 tick<=4u 首启连查重叠导致超过 6 次额外探测。
                    --g_presented_warmup_probes;
                }
            }
        }
        if (need_query)
        {
            sl::DLSSGState st {};
            const sl::ViewportHandle vp(0);
            sl::Result st_res = sl::Result::eErrorMissingProxy;
            if (get_state_fn != nullptr)
            {
                sl::DLSSGOptions opts = build_dlssg_options(
                    query_mode, sc_desc,
                    cur_key.render_w, cur_key.render_h,
                    cur_key.display_w, cur_key.display_h,
                    cur_key.hudless_fmt, cur_key.effective_uialpha_fmt,
                    query_gen, query_target_fps);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                const std::uint64_t prof_get_t0 = diag_qpc_now();
#endif
                st_res = se_sl_dlssg_get_state(get_state_fn, &vp, &st, &opts);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                record_dlssg_prof_get_state(diag_qpc_delta_us(prof_get_t0, diag_qpc_now()));
#endif
            }
            bool recovered = false;
            bool periodic = false;
            bool log_err = false;
            bool log_caps = false;
            {
                std::lock_guard<std::mutex> lock(g_control_mutex);
                periodic = g_state_sample_gate.is_periodic();
                const bool err_logged = g_state_sample_gate.err_logged;
                recovered = g_state_sample_gate.on_result(st_res == sl::Result::eOk);
                if (st_res != sl::Result::eOk)
                {
                    log_err = periodic || !err_logged;
                    if (log_err)
                        g_state_sample_gate.err_logged = true;
                }
                else
                {
                    // 2026-12-23（官方 MFG）：状态查询成功后同步刷新硬件能力，
                    // 不覆盖已锁存的 MFG 失败回退位；实测非 3D 的 eOff 查询同样返回完整硬件能力，
                    // 因此加载页即可提前就绪并记录首次 ngx_dlssg caps 日志。
                    // 2026-12-27（DLSS-G Phase 0）：显式与 eFalse 比较，避免 eInvalid(2) 误判。
                    g_vsync_unsupported_for_fg.store(
                        st.bIsVsyncSupportAvailable == sl::Boolean::eFalse,
                        std::memory_order_release);
                    g_mfg_caps.probed = true;
                    g_mfg_caps.max_frames_to_generate =
                        st.numFramesToGenerateMax >= 1u ? st.numFramesToGenerateMax : 1u;
                    g_mfg_caps.dynamic_mfg_supported =
                        (st.bIsDynamicMFGSupported == sl::Boolean::eTrue);
                    if (!g_caps_logged_this_swapchain)
                    {
                        g_caps_logged_this_swapchain = true;
                        log_caps = true;
                    }
                }
                // 2026-12-25（OSD/FPS 浮窗 FG 呈现帧率检测）：锁外查询返回后复核运行态与 g_opts_epoch，
                // 若查询期间发生模式热切（如 2x->4x），跳过陈旧写回避免瞬时回退或误武装复查。
                const bool still_valid =
                    was_3d && query_mode != sl::DLSSGMode::eOff &&
                    dlssg_submission_allowed() && !g_frame_sm.suspended &&
                    !g_disabled.load(std::memory_order_relaxed);
                if (!still_valid)
                {
                    g_last_presented_frames.store(1u, std::memory_order_release);
                    g_presented_warmup_probes = 0u;
                }
                else if (g_opts_epoch == opts_epoch)
                {
                    if (st_res == sl::Result::eOk &&
                        static_cast<std::uint32_t>(st.status) == 0u)
                    {
                        const std::uint32_t presented = clamp_presented_frames(
                            resolve_presented_frames_after_inputs_query(
                                st.numFramesActuallyPresented, frame_queried_presented));
                        g_last_presented_frames.store(presented, std::memory_order_release);
                        // 2026-12-27：固定倍率追踪至目标 query_gen+1，动态模式确认 >=2，避免切换卡旧倍率。
                        const std::uint32_t target_mult =
                            expected_presented_for_mode(query_eff_mode, query_gen);
                        if (query_eff_mode == Mode::On)
                        {
                            if (presented == target_mult)
                                g_presented_warmup_probes = 0u;
                            else if (key_changed)
                                g_presented_warmup_probes = 6u;
                        }
                        else if (query_eff_mode == Mode::Dynamic)
                        {
                            if (presented >= 2u)
                                g_presented_warmup_probes = 0u;
                            else if (key_changed)
                                g_presented_warmup_probes = 6u;
                        }
                        else
                        {
                            g_presented_warmup_probes = 0u;
                        }
                    }
                    else
                    {
                        g_last_presented_frames.store(1u, std::memory_order_release);
                        g_presented_warmup_probes = 0u;
                    }
                }
            }
            if (st_res != sl::Result::eOk)
            {
                if (log_err)
                {
                    log_msg(2, std::string("ngx_dlssg state_err res=") +
                                   std::to_string(static_cast<int>(st_res)) +
                                   " mode=" + sl_dlssg_mode_name(query_mode));
                }
            }
            else
            {
                if (log_caps)
                {
                    // build_dlssg_options 未置 eRequestVRAMEstimate，故运行期 vram_mb=0 属预期；
                    // sl::Boolean 必须显式与 eTrue 比较，避免 eInvalid(2) 被误判为 1。
                    const std::uint64_t vram_mb =
                        st.estimatedVRAMUsageInBytes / (1024ull * 1024ull);
                    log_msg(3, std::string("ngx_dlssg caps mode=") +
                                   sl_dlssg_mode_name(query_mode) +
                                   " max_gen=" + std::to_string(st.numFramesToGenerateMax) +
                                   " dyn_mfg=" +
                                   (st.bIsDynamicMFGSupported == sl::Boolean::eTrue ? "1" : "0") +
                                   " vsync_sup=" +
                                   (st.bIsVsyncSupportAvailable == sl::Boolean::eTrue ? "1" : "0") +
                                   " min_dim=" + std::to_string(st.minWidthOrHeight) +
                                   " vram_mb=" + std::to_string(vram_mb));
                }
                if (periodic || recovered)
                {
                    std::string msg = std::string("ngx_dlssg state status=") +
                                      std::to_string(static_cast<std::uint32_t>(st.status)) +
                                      " presented=" +
                                      std::to_string(st.numFramesActuallyPresented) +
                                      " mode=" + sl_dlssg_mode_name(query_mode) +
                                      " gen=" + std::to_string(query_gen);
                    if (query_mode == sl::DLSSGMode::eDynamic)
                    {
                        msg += " target_fps=" + std::to_string(query_target_fps);
                    }
                    log_msg(static_cast<std::uint32_t>(st.status) == 0u ? 3 : 2, msg);
                }
            }
        }
    }

    // 再扫一轮退休资源（锁外释放）。
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        sweep_retired_locked(to_destroy);
    }
    to_destroy.clear();

    // 3) 2026-12-27（下一帧 token 预热）：先取新 next_ft → 无锁 slReflexSleep(*next_ft) →
    //    持 g_pcl_mutex 两次 epoch 复核并立即发 eSimulationStart(0, next_ft)，武装 pending；
    //    SimulationEnd(1)+RenderSubmitStart(2) 延后至下一帧首个 RT/DSV/UAV 绑定。
    bool latch_sleep_failed = false;
    if (allow_prime)
    {
        sl::FrameToken *next_ft = nullptr;
        const sl::Result tok_res =
            se_sl_get_new_frame_token(g_core.get_new_frame_token, &next_ft, nullptr);
        if (tok_res != sl::Result::eOk || next_ft == nullptr)
        {
            NGX_DLSSG_LOG_ONCE(2, dlssg_post_prime_token_failed,
                               std::string("ngx_dlssg post_prime_token_failed res=") +
                                   std::to_string(static_cast<int>(tok_res)));
        }
        else
        {
            const sl::Result sleep_res =
                (g_feature_fns.reflex_sleep != nullptr)
                    ? se_sl_reflex_sleep(g_feature_fns.reflex_sleep, next_ft)
                    : sl::Result::eErrorMissingProxy;
            if (sleep_res == sl::Result::eOk)
            {
                const auto can_commit_prime = [captured_epoch]() noexcept -> bool
                {
                    return g_active.load(std::memory_order_relaxed) &&
                           !g_disabled.load(std::memory_order_relaxed) &&
                           !g_exiting.load(std::memory_order_relaxed) &&
                           !g_frame_sm.suspended &&
                           !g_frame_sm.in_frame &&
                           !g_frame_sm.present_pre_done &&
                           !g_frame_sm.primed &&
                           g_prime_epoch == captured_epoch &&
                           dlssg_submission_allowed();
                };
                std::lock_guard<std::mutex> pcl_lock(g_pcl_mutex);
                bool proceed = false;
                {
                    std::lock_guard<std::mutex> lock(g_control_mutex);
                    proceed = can_commit_prime();
                }
                if (proceed)
                {
                    bool sim_ok = false;
                    if (g_feature_fns.pcl_set_marker != nullptr)
                    {
                        const sl::Result m0 = se_sl_pcl_set_marker(
                            g_feature_fns.pcl_set_marker,
                            sl::PCLMarker::eSimulationStart, next_ft);
                        sim_ok = (m0 == sl::Result::eOk);
                        if (!sim_ok)
                        {
                            NGX_DLSSG_LOG_ONCE(
                                2, dlssg_pcl_sim_start_failed,
                                std::string("ngx_dlssg pcl_submit_failed res=") +
                                    std::to_string(static_cast<int>(m0)));
                        }
                    }
                    // 2026-12-27（R1 MAJOR #1）：二次 epoch 复核，防止发 eSimulationStart 期间
                    // 并发 suspend/destroy/swapchain 重建引起 ABA 污染。
                    bool committed = false;
                    {
                        std::lock_guard<std::mutex> lock(g_control_mutex);
                        if (can_commit_prime())
                        {
                            (void)g_frame_sm.on_sleep_result(true);
                            if (g_frame_sm.on_next_frame_primed(sim_ok))
                            {
                                g_primed_token = next_ft;
                                g_present_thread_id.store(GetCurrentThreadId(),
                                                          std::memory_order_release);
                                g_render_submit_pending.store(true,
                                                              std::memory_order_release);
                                committed = true;
                            }
                        }
                    }
                    // 2026-12-27（DLSS-G PCL Ping 握手）：仅在 sim_ok && committed 后发射，
                    // 避免把 pending ping 消耗在失败或废弃的 next_ft 上。
                    if (sim_ok && committed)
                        emit_pending_pcl_ping_under_pcl_mutex(next_ft);
                }
            }
            else
            {
                bool reached = false;
                {
                    std::lock_guard<std::mutex> lock(g_control_mutex);
                    if (!g_exiting.load(std::memory_order_relaxed) &&
                        !g_disabled.load(std::memory_order_relaxed) &&
                        !g_frame_sm.suspended &&
                        g_prime_epoch == captured_epoch)
                    {
                        if (g_frame_sm.on_sleep_result(false))
                        {
                            g_disabled.store(true, std::memory_order_release);
                            g_last_presented_frames.store(1u, std::memory_order_release);
                            clear_primed_state_locked();
                            reached = true;
                        }
                        else if (g_active.load(std::memory_order_relaxed) &&
                                 !g_frame_sm.in_frame &&
                                 !g_frame_sm.present_pre_done &&
                                 !g_frame_sm.primed &&
                                 dlssg_submission_allowed())
                        {
                            // 2026-12-27（R2 MINOR #2）：Sleep 失败未达阈时仍保留预热 next_ft，
                            // 标志 sim_start_emitted=false，下一帧首 RT 或 submit 补发 0,1,2。
                            if (g_frame_sm.on_next_frame_primed(false))
                            {
                                g_primed_token = next_ft;
                                g_present_thread_id.store(GetCurrentThreadId(),
                                                          std::memory_order_release);
                                g_render_submit_pending.store(true,
                                                              std::memory_order_release);
                            }
                        }
                    }
                }
                if (reached)
                {
                    latch_sleep_failed = true;
                    NGX_DLSSG_LOG_ONCE(
                        1, dlssg_sleep_failed_threshold,
                        std::string("ngx_dlssg disabled reason=sleep_failed_threshold res=") +
                            std::to_string(static_cast<int>(sleep_res)));
                }
                else
                {
                    static std::atomic<std::uint32_t> s_sleep_fail_count { 0 };
                    const std::uint32_t n =
                        s_sleep_fail_count.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (n <= 4u || (n % 256u) == 0u)
                    {
                        log_msg(2, "ngx_dlssg sleep_failed res=" +
                                       std::to_string(static_cast<int>(sleep_res)));
                    }
                }
            }
        }
    }
    else if (xefg_mode_snap && !is_suspended_snap && present_hr >= 0 &&
             !g_exiting.load(std::memory_order_acquire))
    {
        // XeFG 交换链存活但热关闭帧生成（1x）或非 3D 帧跳过 prime 时，仍执行帧首软件限帧（不碰 DLSS-G/PCL 状态机）。
        xefg_native::sleep_soft_cap_if_active();
    }
    if (latch_sleep_failed)
        best_effort_options_off();
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    // 2026-12-21（P0）：1/256 帧输出一条 ngx_dlssg_prof 窗口汇总（翻转 CS GPU µs +
    // slDLSSGSetOptions / slDLSSGGetState CPU µs），窗口计数取完即清零。
    const std::uint64_t prof_frame_n =
        g_dlssg_prof_frame_count.fetch_add(1, std::memory_order_relaxed) + 1;
    // 2026-12-21（阶段一定性）：直接写 (prof_frame_n & 255u) == 0u 时 MSVC 19.52 /O2 把
    // 条件错优化成整 64 位 ==0（obj: lock inc; jne 跳过，无 test/and）→ 256 帧窗口永不到达，
    // ngx_dlssg_prof 0 条。改用 uint32 窄化再掩码，生成 test al,al。
    const std::uint32_t prof_frame_low =
        static_cast<std::uint32_t>(prof_frame_n) & 255u;
    if (prof_frame_low == 0u)
        log_dlssg_prof_window();
#endif
}

// 2026-12-27（精准 Render 线程 PCL/Reflex 边界）：
// 以本帧首个 D3D11 RT/DSV/UAV 绑定作为 SimulationEnd(1)+RenderSubmitStart(2) 边界；
// 跨线程过滤绝不清 pending，避免后台线程误吞主线程信号。
void on_render_submit_start() noexcept
{
    if (!g_render_submit_pending.load(std::memory_order_acquire))
        return;
    // 2026-12-31（N 卡 DLSS-G 后台/失焦挂起）：后台期间不发射 SimulationEnd/RenderSubmitStart 标记，
    // 与既有跨线程早退一致，保留 pending 不清。
    if (g_background_suspend.load(std::memory_order_acquire))
        return;
    const DWORD ptid = g_present_thread_id.load(std::memory_order_acquire);
    if (ptid == 0u || GetCurrentThreadId() != ptid)
        return;
    if (!g_active.load(std::memory_order_acquire) ||
        g_disabled.load(std::memory_order_acquire) ||
        g_exiting.load(std::memory_order_acquire))
        return;

    std::lock_guard<std::mutex> pcl_lock(g_pcl_mutex);
    RenderSubmitActions act {};
    sl::FrameToken *ft = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        if (!g_active.load(std::memory_order_relaxed) ||
            g_disabled.load(std::memory_order_relaxed) ||
            g_exiting.load(std::memory_order_relaxed) ||
            g_frame_sm.suspended ||
            !g_render_submit_pending.load(std::memory_order_relaxed) ||
            g_primed_token == nullptr)
            return;
        g_render_submit_pending.store(false, std::memory_order_release);
        act = g_frame_sm.on_render_submit_start();
        ft = g_primed_token;
    }
    if (ft == nullptr || g_feature_fns.pcl_set_marker == nullptr)
        return;
    if (act.emit && act.pcl_count > 0u)
    {
        sl::Result first_bad = sl::Result::eOk;
        for (std::size_t i = 0; i < act.pcl_count; ++i)
        {
            const sl::Result m = se_sl_pcl_set_marker(
                g_feature_fns.pcl_set_marker,
                static_cast<sl::PCLMarker>(act.pcl_markers[i]), ft);
            if (m != sl::Result::eOk && first_bad == sl::Result::eOk)
                first_bad = m;
        }
        if (first_bad != sl::Result::eOk)
        {
            NGX_DLSSG_LOG_ONCE(2, dlssg_pcl_render_submit_failed,
                               std::string("ngx_dlssg pcl_submit_failed res=") +
                                   std::to_string(static_cast<int>(first_bad)));
        }
    }
    // 2026-12-27（DLSS-G PCL Ping 握手）：置于循环之后避免 8->0 反序；
    // 即使 !act.emit 或 pcl_count==0，只要 token 有效也消费 pending ping。
    emit_pending_pcl_ping_under_pcl_mutex(ft);
}

bool should_disable_vsync_for_present() noexcept
{
    return dlssg_submission_allowed() &&
           g_cur_frame_fg_active.load(std::memory_order_acquire) &&
           g_vsync_unsupported_for_fg.load(std::memory_order_acquire);
}

// 2026-12-27（DLSS-G 审计 Batch C）：严格无锁（调用方持有 D3D12SwapChainProxy::m_mutex）。
// 在 Present 返回后、v_post Signal 前读取 Streamline inputsProcessingCompletionFence；
// 探针实测 slDLSSGGetState(vp, st, nullptr) 耗时 0.2~0.3 us，围栏不可 CreateSharedHandle，
// 故由呈现队列 Wait 后自然串联入既有 v_post（Q3->Q0）围栏。
bool query_inputs_completion_fence(void *&out_fence, std::uint64_t &out_value) noexcept
{
    out_fence = nullptr;
    out_value = 0u;
    if (!g_cur_frame_fg_active.load(std::memory_order_acquire) ||
        !dlssg_submission_allowed() ||
        !g_sl_features_ready.load(std::memory_order_acquire))
        return false;
    const auto get_state_fn = g_feature_fns.dlssg_get_state;
    if (get_state_fn == nullptr)
        return false;
    sl::DLSSGState st {};
    const sl::ViewportHandle vp(0);
    const sl::Result r = se_sl_dlssg_get_state(get_state_fn, &vp, &st, nullptr);
    if (r != sl::Result::eOk)
        return false;
    if (static_cast<std::uint32_t>(st.status) == 0u && st.numFramesActuallyPresented > 0u)
    {
        g_frame_queried_presented.store(st.numFramesActuallyPresented,
                                        std::memory_order_release);
    }
    if (st.inputsProcessingCompletionFence != nullptr &&
        st.lastPresentInputsProcessingCompletionFenceValue != 0u)
    {
        out_fence = st.inputsProcessingCompletionFence;
        out_value = st.lastPresentInputsProcessingCompletionFenceValue;
        return true;
    }
    return false;
}

// 2026-12-31（N 卡 DLSS-G 后台/失焦挂起）：公开 on_suspend_pre 与后台挂起共用本实现；
// mark_sm=false 时保存并恢复 FrameStateMachine::suspended，避免后台挂起清掉窗口操作失败
// 留下的粘滞暂停态，同时仍复用原挂起逻辑（清 token/primed/选项缓存/tags/eOff）。
static void suspend_common(const char *reason, bool mark_sm) noexcept
{
    g_cur_frame_fg_active.store(false, std::memory_order_release);
    clear_all_fusion_flags();
    g_frame_3d_accepted.store(false, std::memory_order_release);
    g_frame_queried_presented.store(0u, std::memory_order_release);
    if (!g_active.load(std::memory_order_acquire) ||
        g_exiting.load(std::memory_order_acquire))
        return;

    SuspendActions act {};
    sl::FrameToken *ft = nullptr;
    {
        // 2026-12-27：先取 g_pcl_mutex 再取 g_control_mutex，与在途 PCL 发射互斥；不补发 ePresentEnd。
        std::lock_guard<std::mutex> pcl_lock(g_pcl_mutex);
        std::lock_guard<std::mutex> lock(g_control_mutex);
        if (g_exiting.load(std::memory_order_relaxed))
            return;
        // 2026-12-31（N 卡 DLSS-G 后台/失焦挂起）：仅后台挂起需要恢复 suspended 原值。
        const bool prev_suspended = g_frame_sm.suspended;
        act = g_frame_sm.on_suspend_pre();
        if (!mark_sm)
            g_frame_sm.suspended = prev_suspended;
        ft = g_cur_token;
        g_cur_token = nullptr;
        clear_primed_state_locked();
        g_uialpha_tagged_prev = false;
        g_last_dims.uialpha_fmt = 0u;
        g_last_presented_frames.store(1u, std::memory_order_release);
        invalidate_dlssg_opts_locked();
        g_temporal_reset.mark_discontinuity();
        g_camera_history.clear();
    }

    // 使本帧 HUDLess / UIAlpha 缓存失效（叶子锁，不持 control 锁）。
    invalidate_hudless_cache();
    invalidate_uialpha_cache();
    clear_staged_snap(false);

    const sl::ViewportHandle vp(0);
    if (ft != nullptr)
    {
        if (act.clear_tags)
        {
            sl::ResourceTag tags[4] = {
                sl::ResourceTag(nullptr, sl::kBufferTypeDepth,
                                sl::ResourceLifecycle::eValidUntilPresent, nullptr),
                sl::ResourceTag(nullptr, sl::kBufferTypeMotionVectors,
                                sl::ResourceLifecycle::eValidUntilPresent, nullptr),
                sl::ResourceTag(nullptr, sl::kBufferTypeHUDLessColor,
                                sl::ResourceLifecycle::eValidUntilPresent, nullptr),
                sl::ResourceTag(nullptr, sl::kBufferTypeUIAlpha,
                                sl::ResourceLifecycle::eValidUntilPresent, nullptr),
            };
            (void)se_sl_set_tag_for_frame(g_core.set_tag_for_frame, ft, &vp, tags, 4u);
        }
        if (act.send_reset_constants)
        {
            ConstantsInput ci {};
            ci.reset = true;
            const SwapchainDescSnapshot sc_desc = copy_swapchain_desc();
            const float w = sc_desc.width != 0 ? static_cast<float>(sc_desc.width) : 1.0f;
            const float h = sc_desc.height != 0 ? static_cast<float>(sc_desc.height) : 1.0f;
            ci.render_w = w;
            ci.render_h = h;
            ci.display_w = w;
            ci.display_h = h;
            ci.motion_scale_x = w;
            ci.motion_scale_y = h;
            const ConstantsData cd = build_constants(ci);
            sl::Constants sc {};
            fill_sl_constants(cd, sc);
            (void)se_sl_set_constants(g_core.set_constants, &sc, ft, &vp);
        }
    }
    if (act.send_options_off)
        best_effort_options_off();

    // suspend 频率通常很低，但 SetColorSpace1 等可能被游戏高频调用：首 8 次 + 每 120 次一条。
    static thread_local std::uint32_t s_suspend_tick = 0;
    const std::uint32_t tick = ++s_suspend_tick;
    if (tick <= 8u || (tick % 120u) == 0u)
    {
        log_msg(3, std::string("ngx_dlssg suspend reason=") +
                       (reason != nullptr ? reason : "unknown"));
    }
}

void on_suspend_pre(const char *reason) noexcept
{
    suspend_common(reason, true);
}

// 2026-12-31（N 卡 DLSS-G 后台/失焦挂起）：XeFG 模式直接早退，行为不变；其余仅门控 DLSS-G 提交，
// 首次置真且已激活时执行一次不置 suspended 的挂起（eOff/清 token/primed/tags），恢复只清标志。
void set_background_suspended(bool background) noexcept
{
    if (g_xefg_native_mode.load(std::memory_order_acquire))
        return;
    if (background)
    {
        if (g_background_suspend.exchange(true, std::memory_order_acq_rel))
            return;
        // 未激活时标志会被 on_swapchain_created 复位，随后由新代理首帧回调重新同步；已激活才实际下发挂起。
        if (g_active.load(std::memory_order_acquire) &&
            !g_exiting.load(std::memory_order_acquire) &&
            !g_disabled.load(std::memory_order_acquire))
        {
            suspend_common("background", false);
            log_msg(2, "ngx_dlssg background_suspend active=1");
        }
        return;
    }
    if (!g_background_suspend.exchange(false, std::memory_order_acq_rel))
        return;
    // 不调用 on_state_post：仅门控提交，窗口操作失败留下的粘滞 suspended 保持不变。
    log_msg(2, "ngx_dlssg background_suspend active=0");
}

// 2027-01-02（H4-1 §49）：长间隔重置独立入口，替代旧 on_background(true/false) 双连发。
// 若同帧已有活跃 3D token，则保留 token 并强制降级本帧为 eOff（绝不二次发常量或孤立 ft1）。
void on_gap_reset_pre() noexcept
{
    if (g_xefg_native_mode.load(std::memory_order_acquire))
        return;
    if (!g_active.load(std::memory_order_acquire) ||
        g_exiting.load(std::memory_order_acquire) ||
        g_background_suspend.load(std::memory_order_acquire))
        return;

    g_cur_frame_fg_active.store(false, std::memory_order_release);
    g_ui_capture_armed.store(false, std::memory_order_release);
    g_sdr_ui_blit_armed.store(false, std::memory_order_release);
    clear_all_fusion_flags();
    g_hudless_ready_this_frame.store(false, std::memory_order_release);
    g_frame_queried_presented.store(0u, std::memory_order_release);

    GapResetActions act {};
    sl::FrameToken *ft = nullptr;
    {
        // 严格保持 g_pcl_mutex -> g_control_mutex 锁序，绝不持锁调 Streamline API 或释放 COM。
        std::lock_guard<std::mutex> pcl_lock(g_pcl_mutex);
        std::lock_guard<std::mutex> lock(g_control_mutex);
        if (g_exiting.load(std::memory_order_relaxed))
            return;
        act = g_frame_sm.on_gap_reset_pre();
        if (!act.active)
            return;
        if (act.mark_discontinuity)
            g_temporal_reset.mark_discontinuity();
        g_camera_history.clear();
        g_uialpha_tagged_prev = false;
        g_last_dims.uialpha_fmt = 0u;
        g_last_presented_frames.store(1u, std::memory_order_release);
        g_presented_warmup_probes = 0u;
        invalidate_dlssg_opts_locked();
        ft = g_cur_token;
        if (!act.keep_active_token)
        {
            g_cur_token = nullptr;
            clear_primed_state_locked();
            g_frame_3d_accepted.store(false, std::memory_order_release);
        }
    }

    invalidate_hudless_cache();
    invalidate_uialpha_cache();
    clear_staged_snap(false);

    const sl::ViewportHandle vp(0);
    if (ft != nullptr)
    {
        if (act.clear_tags)
        {
            sl::ResourceTag tags[4] = {
                sl::ResourceTag(nullptr, sl::kBufferTypeDepth,
                                sl::ResourceLifecycle::eValidUntilPresent, nullptr),
                sl::ResourceTag(nullptr, sl::kBufferTypeMotionVectors,
                                sl::ResourceLifecycle::eValidUntilPresent, nullptr),
                sl::ResourceTag(nullptr, sl::kBufferTypeHUDLessColor,
                                sl::ResourceLifecycle::eValidUntilPresent, nullptr),
                sl::ResourceTag(nullptr, sl::kBufferTypeUIAlpha,
                                sl::ResourceLifecycle::eValidUntilPresent, nullptr),
            };
            (void)se_sl_set_tag_for_frame(g_core.set_tag_for_frame, ft, &vp, tags, 4u);
        }
        if (act.send_reset_constants)
        {
            ConstantsInput ci {};
            ci.reset = true;
            const SwapchainDescSnapshot sc_desc = copy_swapchain_desc();
            const float w = sc_desc.width != 0 ? static_cast<float>(sc_desc.width) : 1.0f;
            const float h = sc_desc.height != 0 ? static_cast<float>(sc_desc.height) : 1.0f;
            ci.render_w = w;
            ci.render_h = h;
            ci.display_w = w;
            ci.display_h = h;
            ci.motion_scale_x = w;
            ci.motion_scale_y = h;
            const ConstantsData cd = build_constants(ci);
            sl::Constants sc {};
            fill_sl_constants(cd, sc);
            (void)se_sl_set_constants(g_core.set_constants, &sc, ft, &vp);
        }
    }
    if (act.send_options_off)
        best_effort_options_off();

    static std::atomic<std::uint32_t> s_gap_reset_tick { 0 };
    const std::uint32_t tick = s_gap_reset_tick.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (tick <= 8u || (tick % 120u) == 0u)
    {
        log_msg(2, std::string("ngx_dlssg gap_reset keep_token=") +
                       (act.keep_active_token ? "1" : "0") +
                       " clear_tags=" + (act.clear_tags ? "1" : "0") +
                       " reset_const=" + (act.send_reset_constants ? "1" : "0"));
    }
}

void on_state_post(bool ok, std::uint32_t w, std::uint32_t h,
                   std::uint32_t fmt) noexcept
{
    if (g_exiting.load(std::memory_order_acquire) ||
        !g_active.load(std::memory_order_acquire))
        return;

    bool invalidate_hudless = false;
    bool size_changed = false;
    std::uint32_t log_w = 0;
    std::uint32_t log_h = 0;
    std::uint32_t log_fmt = 0;
    std::uint32_t log_bufs = 0;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        g_frame_sm.on_state_post(ok);
        if (ok)
        {
            const std::uint32_t old_w = g_swapchain_desc.width;
            const std::uint32_t old_h = g_swapchain_desc.height;
            const std::uint32_t old_f = g_swapchain_desc.format;
            const std::uint32_t old_b = g_swapchain_desc.buffers;
            // 2026-12-20（复审 MAJOR-1）：调用方传入非零 w/h/fmt（桥主文件会传 m_real_sc
            // 的 GetDesc1 真实值）时不得用 g_proxy_swapchain->GetDesc1（游戏伪装
            // m_game_desc1）覆盖；仅对缺失字段（0）回退查询 proxy desc。
            if (w != 0u)
                g_swapchain_desc.width = w;
            if (h != 0u)
                g_swapchain_desc.height = h;
            if (fmt != 0u)
                g_swapchain_desc.format = fmt;
            const bool need_fallback =
                (g_swapchain_desc.width == 0u || g_swapchain_desc.height == 0u ||
                 g_swapchain_desc.format == 0u || g_swapchain_desc.buffers == 0u);
            if (need_fallback && g_proxy_swapchain != nullptr)
            {
                DXGI_SWAP_CHAIN_DESC1 desc {};
                if (SUCCEEDED(static_cast<IDXGISwapChain1 *>(g_proxy_swapchain)->GetDesc1(&desc)))
                {
                    if (g_swapchain_desc.width == 0u && desc.Width != 0u)
                        g_swapchain_desc.width = desc.Width;
                    if (g_swapchain_desc.height == 0u && desc.Height != 0u)
                        g_swapchain_desc.height = desc.Height;
                    if (g_swapchain_desc.format == 0u && desc.Format != DXGI_FORMAT_UNKNOWN)
                        g_swapchain_desc.format = static_cast<std::uint32_t>(desc.Format);
                    if (g_swapchain_desc.buffers == 0u && desc.BufferCount != 0u)
                        g_swapchain_desc.buffers = desc.BufferCount;
                }
            }
            size_changed = (g_swapchain_desc.width != old_w ||
                            g_swapchain_desc.height != old_h ||
                            g_swapchain_desc.format != old_f ||
                            g_swapchain_desc.buffers != old_b);
            // 状态切换（ResizeBuffers/全屏/色彩空间/HDR 元数据）后一律失效 HUDLess 缓存。
            invalidate_hudless = true;
            log_w = g_swapchain_desc.width;
            log_h = g_swapchain_desc.height;
            log_fmt = g_swapchain_desc.format;
            log_bufs = g_swapchain_desc.buffers;
        }
    }

    if (invalidate_hudless)
    {
        invalidate_hudless_cache();
        invalidate_uialpha_cache();
    }

    if (ok)
    {
        if (size_changed)
        {
            log_msg(3, "ngx_dlssg state_post ok=1 size=" + std::to_string(log_w) +
                           "x" + std::to_string(log_h) + " fmt=" +
                           std::to_string(log_fmt) + " buffers=" +
                           std::to_string(log_bufs));
        }
    }
    else
    {
        // 失败粘滞保持 suspended（state machine 已置位）；限频记录。
        static std::atomic<std::uint32_t> s_state_post_fail_count { 0 };
        const std::uint32_t n = s_state_post_fail_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 4u || (n % 120u) == 0u)
            log_msg(2, std::string("ngx_dlssg state_post ok=0 (suspended sticky)"));
    }
}

void on_destroy() noexcept
{
    g_active.store(false, std::memory_order_release);
    g_cur_frame_fg_active.store(false, std::memory_order_release);
    g_vsync_unsupported_for_fg.store(false, std::memory_order_release);
    g_upscaler_paused.store(false, std::memory_order_release);
    g_last_presented_frames.store(1u, std::memory_order_release);
    g_input_bank_idx.store(0u, std::memory_order_release);
    g_hudless_ready_this_frame.store(false, std::memory_order_release);
    clear_all_fusion_flags();
    g_frame_3d_accepted.store(false, std::memory_order_release);
    g_frame_queried_presented.store(0u, std::memory_order_release);
    g_render_submit_pending.store(false, std::memory_order_release);
    g_present_thread_id.store(0u, std::memory_order_release);

    std::vector<ComPtr<ID3D12Resource>> to_destroy;
    ComPtr<ID3D11Device> old_d11;
    ComPtr<ID3D12Device> old_d12;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        g_cur_token = nullptr;
        clear_primed_state_locked();
        g_proxy_swapchain = nullptr;
        g_frame_sm = FrameStateMachine {};
        if (g_disabled.load(std::memory_order_relaxed))
            g_frame_sm.disabled = true;
        for (std::uint32_t b = 0u; b < kInputBankCount; ++b)
        {
            if (g_d12_depth[b].resource)
                to_destroy.push_back(std::move(g_d12_depth[b].resource));
            if (g_d12_motion[b].resource)
                to_destroy.push_back(std::move(g_d12_motion[b].resource));
            if (g_d12_hudless[b].resource)
                to_destroy.push_back(std::move(g_d12_hudless[b].resource));
            g_d12_depth[b] = SharedD12CacheEntry {};
            g_d12_motion[b] = SharedD12CacheEntry {};
            g_d12_hudless[b] = SharedD12CacheEntry {};
        }
        if (g_d12_uialpha.resource)
            to_destroy.push_back(std::move(g_d12_uialpha.resource));
        g_d12_uialpha = SharedD12CacheEntry {};
        g_uialpha_tagged_prev = false;
        g_uialpha_opt_fail_streak.store(0, std::memory_order_relaxed);
        g_uialpha_sticky_disabled.store(false, std::memory_order_release);
        for (auto &rr : g_retired)
            to_destroy.push_back(std::move(rr.resource));
        g_retired.clear();
        g_swapchain_desc = SwapchainDescSnapshot {};
        g_pending_real_sc_desc = PendingRealSwapchainDesc {};
        g_last_dims = FrameDimsCache {};
        g_last_v_post = 0;
        invalidate_dlssg_opts_locked();
        g_temporal_reset.reset_all();
        g_camera_history.clear();
        g_caps_logged_this_swapchain = false;
        g_mfg_caps = MfgCapabilities {};
        g_mfg_adjust_logged_this_swapchain = false;
        g_mfg_probe_attempted_this_swapchain = false;
        old_d11.Attach(g_d3d11_device.Detach());
        old_d12.Attach(g_native_d12.Detach());
    }
    // 锁外释放全部资源与 HUDLess / UIAlpha 缓存（叶子锁单独获取，无嵌套）。
    invalidate_hudless_cache();
    invalidate_flip_cache();
    invalidate_uialpha_cache(true);
    clear_staged_snap(false);
}

void detach_on_process_exit() noexcept
{
    uninstall_nvapi_drs_preset_hook(true);
    xefg_native::detach_on_process_exit();
    g_exiting.store(true, std::memory_order_release);
    g_active.store(false, std::memory_order_release);
    g_cur_frame_fg_active.store(false, std::memory_order_release);
    g_vsync_unsupported_for_fg.store(false, std::memory_order_release);
    g_upscaler_paused.store(false, std::memory_order_release);
    g_reflex_opts_dirty.store(false, std::memory_order_release);
    // 2026-12-31（N 卡 DLSS-G 后台/失焦挂起）：退出时清后台门控标志。
    g_background_suspend.store(false, std::memory_order_release);
    g_applied_reflex_boost.store(false, std::memory_order_release);
    g_last_presented_frames.store(1u, std::memory_order_release);
    g_input_bank_idx.store(0u, std::memory_order_release);
    g_hudless_ready_this_frame.store(false, std::memory_order_release);
    clear_all_fusion_flags();
    g_frame_3d_accepted.store(false, std::memory_order_release);
    g_frame_queried_presented.store(0u, std::memory_order_release);
    g_render_submit_pending.store(false, std::memory_order_release);
    g_present_thread_id.store(0u, std::memory_order_release);
    g_pcl_ping_msg.store(0u, std::memory_order_release);
    g_pcl_ping_pending.store(false, std::memory_order_release);

    // 2026-12-20（loader-lock 纪律）：只 try_lock + Detach() 全部 ComPtr，不调 slShutdown /
    // FreeLibrary / 不阻塞等待任何锁；2026-12-27：绝不触碰 g_pcl_mutex。
    {
        std::unique_lock<std::mutex> lock(g_control_mutex, std::try_to_lock);
        if (lock.owns_lock())
        {
            g_cur_token = nullptr;
            clear_primed_state_locked();
            g_proxy_swapchain = nullptr;
            g_presented_warmup_probes = 0u;
            (void)g_d3d11_device.Detach();
            (void)g_native_d12.Detach();
            for (std::uint32_t b = 0u; b < kInputBankCount; ++b)
            {
                (void)g_d12_depth[b].resource.Detach();
                (void)g_d12_motion[b].resource.Detach();
                (void)g_d12_hudless[b].resource.Detach();
            }
            (void)g_d12_uialpha.resource.Detach();
            g_uialpha_tagged_prev = false;
            for (auto &rr : g_retired)
                (void)rr.resource.Detach();
            g_retired.clear();
            g_temporal_reset.reset_all();
            g_camera_history.clear();
            g_caps_logged_this_swapchain = false;
            g_mfg_caps = MfgCapabilities {};
            g_mfg_adjust_logged_this_swapchain = false;
            g_mfg_probe_attempted_this_swapchain = false;
        }
    }
    {
        std::unique_lock<std::mutex> lock(g_pre_overlay_mutex, std::try_to_lock);
        if (lock.owns_lock())
        {
            for (std::uint32_t b = 0u; b < kInputBankCount; ++b)
            {
                (void)g_hudless_d11[b].Detach();
                (void)g_hudless_uav[b].Detach();
                g_hudless_valid[b] = false;
                ++g_hudless_generation[b];
            }
            g_hudless_device = nullptr;
            for (std::size_t i = 0; i < kOutSrvCacheSlots; ++i)
                (void)g_out_srv_cache[i].srv.Detach();
            g_out_srv_epoch = 0;
            g_staged_snap.snap.detach_all();
            g_staged_snap.valid = false;
        }
    }
    {
        std::unique_lock<std::mutex> lock(g_flip_mutex, std::try_to_lock);
        if (lock.owns_lock())
        {
            (void)g_flip_depth_mv_cs.Detach();
            (void)g_flip_hudless_cs.Detach();
            for (std::uint32_t b = 0u; b < kInputBankCount; ++b)
            {
                (void)g_flipped_depth_d11[b].Detach();
                (void)g_flipped_motion_d11[b].Detach();
                (void)g_flipped_depth_uav[b].Detach();
                (void)g_flipped_motion_uav[b].Detach();
                (void)g_flipped_depth_srv[b].Detach();
                (void)g_flipped_depth_srv_tex[b].Detach();
                (void)g_flipped_motion_srv[b].Detach();
                (void)g_flipped_motion_srv_tex[b].Detach();
            }
            (void)g_src_depth_srv.Detach();
            (void)g_src_motion_srv.Detach();
            (void)g_dequant_mv_cs.Detach();
            (void)g_dequant_mv_cb.Detach();
            (void)g_dilate_mv_h_cs.Detach();
            (void)g_dilate_mv_v_cs.Detach();
            (void)g_dilate_mv_cb.Detach();
            (void)g_dilate_depth_scratch_d11.Detach();
            (void)g_dilate_depth_scratch_srv.Detach();
            (void)g_dilate_depth_scratch_uav.Detach();
            (void)g_dilate_scratch_d11.Detach();
            (void)g_dilate_scratch_srv.Detach();
            (void)g_dilate_scratch_uav.Detach();
            g_dilate_scratch_w = 0;
            g_dilate_scratch_h = 0;
            (void)g_dilate_mv_3a_cs.Detach();
            (void)g_dilate_mv_3a_cb.Detach();
            for (std::uint32_t si = 0u; si < kDilate3cSpecMaxRadius; ++si)
                (void)g_dilate_mv_3c_spec_cs[si].Detach();
            for (int di = 0; di < 4; ++di)
            {
                (void)g_dilate_raw_motion_srvs[di].tex.Detach();
                (void)g_dilate_raw_motion_srvs[di].srv.Detach();
                g_dilate_raw_motion_srvs[di].srv_fmt = DXGI_FORMAT_UNKNOWN;
                g_dilate_raw_motion_srvs[di].tick = 0;
            }
            g_dilate_raw_tick = 0;
            (void)g_trans_outline_mv_cs.Detach();
            for (int ti = 0; ti < 4; ++ti)
            {
                (void)g_trans_outline_frozen_depth_srvs[ti].tex.Detach();
                (void)g_trans_outline_frozen_depth_srvs[ti].srv.Detach();
                g_trans_outline_frozen_depth_srvs[ti].srv_fmt = DXGI_FORMAT_UNKNOWN;
                g_trans_outline_frozen_depth_srvs[ti].tick = 0;
            }
            g_trans_outline_frozen_tick = 0;
            (void)g_cloth_seed_cs.Detach();
            (void)g_cloth_jfa_cs.Detach();
            (void)g_cloth_jfa_8421_cs.Detach();
            (void)g_cloth_apply_cs.Detach();
            (void)g_cloth_cb.Detach();
            for (int ci = 0; ci < 6; ++ci)
                (void)g_cloth_jfa_step_cbs[ci].Detach();
            (void)g_cloth_apply_dequant_cs.Detach();
            (void)g_cloth_apply_dequant_cb.Detach();
            for (int ci = 0; ci < 2; ++ci)
            {
                (void)g_cloth_jfa_tex[ci].Detach();
                (void)g_cloth_jfa_srv[ci].Detach();
                (void)g_cloth_jfa_uav[ci].Detach();
            }
            (void)g_cloth_seed_depth_tex.Detach();
            (void)g_cloth_seed_depth_srv.Detach();
            (void)g_cloth_seed_depth_uav.Detach();
            for (int ci = 0; ci < 4; ++ci)
            {
                (void)g_cloth_stencil_srvs[ci].tex.Detach();
                (void)g_cloth_stencil_srvs[ci].srv.Detach();
                (void)g_cloth_motion_srvs[ci].tex.Detach();
                (void)g_cloth_motion_srvs[ci].srv.Detach();
            }
            g_flip_device = nullptr;
        }
    }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    {
        std::unique_lock<std::mutex> lock(g_flip_ts_mutex, std::try_to_lock);
        if (lock.owns_lock())
        {
            FlipTsRing *rings[3] = { &g_flip_ts_dm, &g_flip_ts_hudless, &g_flip_ts_ui };
            for (FlipTsRing *ring : rings)
            {
                for (FlipTsSlot &slot : ring->slots)
                {
                    (void)slot.disjoint.Detach();
                    (void)slot.t0.Detach();
                    (void)slot.t1.Detach();
                    slot.in_flight = false;
                }
                ring->device = nullptr;
                ring->device_failed = false;
            }
        }
    }
#endif
    g_ui_capture_armed.store(false, std::memory_order_release);
    g_sdr_ui_blit_armed.store(false, std::memory_order_release);
    // 2026-12-26：置于 try_to_lock 块外且早于 g_sdr_ui_phase_active 清零。
    g_sdr_rtv_cache_clear_req.store(true, std::memory_order_release);
    g_sdr_ui_phase_active.store(false, std::memory_order_release);
    g_sdr_ui_bb_bound.store(false, std::memory_order_release);
    g_sdr_ui_extract_skip.store(false, std::memory_order_release);
    {
        std::unique_lock<std::mutex> lock(g_uialpha_mutex, std::try_to_lock);
        if (lock.owns_lock())
        {
            (void)g_uialpha_cs.Detach();
            (void)g_sdr_uialpha_cs.Detach();
            (void)g_sdr_clear_vs.Detach();
            (void)g_sdr_clear_ps.Detach();
            (void)g_sdr_clear_bs.Detach();
            (void)g_sdr_clear_dss.Detach();
            (void)g_sdr_clear_rs.Detach();
            (void)g_sdr_active_orig_bs.Detach();
            (void)g_sdr_bb_srv.srv.Detach();
            g_sdr_bb_srv.device = nullptr;
            g_sdr_bb_srv.tex_ptr = nullptr;
            g_sdr_bb_srv.srv_fmt = 0;
            g_sdr_bb_srv.w = 0;
            g_sdr_bb_srv.h = 0;
            ++g_sdr_bb_srv_gen;
            for (auto &e : g_sdr_shadow_cache)
            {
                (void)e.shadow.Detach();
                e.valid = false;
                e.device = nullptr;
                e.last_use = 0;
            }
            g_sdr_shadow_bound = false;
            g_sdr_active_need_shadow = false;
            (void)g_uialpha_d11.Detach();
            (void)g_uialpha_uav.Detach();
            g_uialpha_device = nullptr;
            g_uialpha_epoch = 0;
            g_uialpha_w = 0;
            g_uialpha_h = 0;
            ++g_uialpha_generation;
            clear_uialpha_expected_outputs_locked();
            g_uialpha_frame_ready = false;
        }
    }
}

void set_render_preset(int preset) noexcept
{
    g_dlssg_render_preset.store(sanitize_render_preset(preset), std::memory_order_release);
}

int render_preset() noexcept
{
    return g_dlssg_render_preset.load(std::memory_order_acquire);
}

void shutdown() noexcept
{
    uninstall_nvapi_drs_preset_hook(false);
    detach_on_process_exit();
    // 2026-12-31（N 卡 DLSS-G 后台/失焦挂起）：detach_on_process_exit 已清标志，这里显式兜底。
    g_background_suspend.store(false, std::memory_order_release);
}

bool is_streamline_loaded() noexcept
{
    return g_sl_loaded.load(std::memory_order_acquire);
}

void shutdown_streamline_before_exit() noexcept
{
    // 2026-12-21（退出崩溃修复）：在宿主 ExitProcess 进入 LdrShutdownProcess 前调用 slShutdown()。
    // 否则 nvngx_dlssg.dll 的 atexit 析构会先于 sl.dlss_g.dll 执行，随后后者静态析构调用
    // NVSDK_NGX_D3D12_ReleaseFeature 访问已销毁的 NGXDLSSGContext 单例（AV=0x48）并卡死退出。
    g_exiting.store(true, std::memory_order_release);
    xefg_native::mark_process_exiting();
    g_active.store(false, std::memory_order_release);
    g_upscaler_paused.store(false, std::memory_order_release);
    g_reflex_opts_dirty.store(false, std::memory_order_release);
    g_applied_reflex_boost.store(false, std::memory_order_release);
    g_last_presented_frames.store(1u, std::memory_order_release);
    clear_all_fusion_flags();
    g_frame_3d_accepted.store(false, std::memory_order_release);
    g_frame_queried_presented.store(0u, std::memory_order_release);
    g_ui_capture_armed.store(false, std::memory_order_release);
    g_sdr_ui_blit_armed.store(false, std::memory_order_release);
    // 2026-12-26：Streamline 关停边界同步置位缓存清空请求，早于 g_sdr_ui_phase_active 清零。
    g_sdr_rtv_cache_clear_req.store(true, std::memory_order_release);
    g_sdr_ui_phase_active.store(false, std::memory_order_release);
    g_sdr_ui_bb_bound.store(false, std::memory_order_release);
    g_sdr_ui_extract_skip.store(false, std::memory_order_release);
    g_sl_features_ready.store(false, std::memory_order_release);
    g_sl_d3d_device.store(nullptr, std::memory_order_release);
    g_pcl_ping_msg.store(0u, std::memory_order_release);
    g_pcl_ping_pending.store(false, std::memory_order_release);
    // 2026-12-21（P5）：Streamline 关停等价于 slFreeResources / slSetFeatureLoaded(false)，
    // 缓存与采样门控一并失效（此刻已无叶子锁持有）。
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        invalidate_dlssg_opts_locked();
        g_caps_logged_this_swapchain = false;
        g_mfg_caps = MfgCapabilities {};
        g_mfg_adjust_logged_this_swapchain = false;
        g_mfg_probe_attempted_this_swapchain = false;
    }
    if (g_sl_shutdown_done.exchange(true, std::memory_order_acq_rel))
        return;
    if (!g_sl_loaded.exchange(false, std::memory_order_acq_rel))
        return;
    if (g_core.shutdown == nullptr)
        return;
    const sl::Result r = se_sl_shutdown(g_core.shutdown);
    g_nvapi_drs_hook_active.store(false, std::memory_order_release);
    log_msg(r == sl::Result::eOk ? 3 : 2,
            "ngx_dlssg sl_shutdown_before_exit res=" +
                std::to_string(static_cast<int>(r)));
}

} // namespace ngx_dlssg

#endif // DX11FSRBRIDGE_ENABLE_NGX && DX11FSRBRIDGE_ENABLE_DLSSG
