#pragma once
// 2027-01-01（CO-RESEARCH-01 M1）：原始输入边界只读诊断探针。
//
// 设计约束（来自已批准变更单，详细理由见实现注释）：
//   - 只在 DX11FSRBRIDGE_ENABLE_DIAGNOSTICS 构型参与编译；发布构型不声明任何符号。
//   - 默认关闭。未武装时渲染入口仅做一次 acquire 原子读即返回，
//     不分配、不查询、不解绑、不写日志、不落盘。
//   - 不新增生产 INI 键；仅诊断构型启动期读取独立侧车 ResearchCapture.ini（[Capture] 段），
//     其余场景仍通过 configure_and_arm 显式 API 启用（无热重载）。
//   - 只发出 GPU CopySubresourceRegion + ID3D11Query(D3D11_QUERY_EVENT)，不 Flush、
//     不阻塞 Map、不等查询；查询完成（BOOL==TRUE）后才允许在拥有 immediate context 的
//     同一渲染线程 Map(READ) -> 自有 CPU 缓冲 -> Unmap。
//   - 写盘由独立有界队列 + 单后台线程完成；正常 shutdown 与 DLL_PROCESS_DETACH 分离，
//     DETACH 路径原子停机、不阻塞 join/取等待锁、不晚调 COM Release。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)

#include <d3d11.h>
#include <dxgi.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace research_capture
{

// 请求 ROI：零基、图像左上原点、渲染像素坐标。它与 raw 缓冲的内存行序（row 0 在前）
// 是两套坐标系，元数据里分开记录，且不做任何上下翻转。
struct RoiRect
{
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

// 由桥在诊断调用点传入的读回安全性状态。
//   - dx11on12：模块会对当前 context 的 ID3D11Device 做
//     QueryInterface(IID_ID3D11On12Device) 真实检测，再与本字段做逻辑或（本字段仅
//     用于离线测试模拟 On12 场景）。真实 On12 必须拒绝采集，绝不进入 staging 创建/复制/Map。
//   - gpu_only_transport：native FFX 的 GPU-only 传输正常路径（来源
//     ffx::interop_capabilities），仅记录元数据，绝不作为拒绝采集的条件。
//   - bypass_dx11on12_guard_for_test：仅 E1 设备移除子测试使用，真实设备是 D3D11On12
//     但该用例只为覆盖设备移除放弃路径，需明确绕过 On12 守卫；桥接线永远保持 false。
struct InteropState
{
    bool dx11on12 = false;
    bool gpu_only_transport = false;
    bool bypass_dx11on12_guard_for_test = false;
};

// 仅 E1 校准测试使用的失败注入开关；诊断侧车固定为 None 且不提供覆盖，
// 桥接线与生产路径永远为 None（不新增生产 INI 键）。
enum class TestFailureInjection : std::uint32_t
{
    None = 0,
    CreateQuery,
    CreateStaging,
    Map,
};

// GetData 轮询结果分类（纯函数，便于离线覆盖 S_OK && done==FALSE 等分支）。
enum class QueryPollClass : std::uint32_t
{
    Complete = 0,
    Pending,
    Failed,
};

enum class Phase : std::uint8_t
{
    Off, Starting, Automatic, Waiting, Pending, Tracing, Claimed, HarvestOnly, Polling, Writing, Terminal, Stopping, Detached
};
inline constexpr std::uint64_t kRequestLifetimeMs = 1000;
inline constexpr std::uint64_t kTraceLifetimeMs = 2000;
Phase phase() noexcept;
// 2027-01-02（CO-RESEARCH-03）：仅 configure_and_arm 成功且 manual+frame_trace 时为 true，
// shutdown/disarm 复位为 false；供桥决定是否挂单帧溯源诊断钩子。
bool wants_frame_trace_hooks() noexcept;

struct CaptureConfig
{
    bool manual = false; // output_dir 是父目录；独占子目录只在武装时创建。
    bool frame_trace = false; // 2027-01-02（CO-RESEARCH-03）：仅 manual 模式允许的单帧 D3D11 溯源。
    std::wstring output_dir;                // 宽字符输出目录；为空时拒绝武装
    bool use_roi = false;                   // false = 整帧；true = 使用 roi
    RoiRect roi {};                         // use_roi 时生效，左上原点零基坐标
    // 本次武装最多启动多少个捕获事件（0=不限；诊断侧车缺省显式写 2，范围 1..64）。
    std::uint32_t max_events = 0;
    // 诊断侧车 ResearchCapture.ini 固定安全默认 16/5000/0/None，未知键不得覆盖这些字段。
    std::uint32_t writer_queue_capacity = 16; // 有界写盘队列容量（至少 1）
    // 以下两个只给 E1 校准测试使用：slow-disk 模拟与超时路径验证。
    // 生产/桥接线始终为 0 与默认超时；不新增生产 INI 键，侧车不提供覆盖。
    std::uint32_t writer_test_delay_ms = 0;
    std::uint32_t packet_timeout_ms = 5000;
    // 仅 E1 校准测试使用：CreateQuery/CreateStaging/Map 失败路径注入；不新增生产 INI 键，
    // 侧车固定 None，桥接线永远为 None。
    TestFailureInjection test_failure_injection = TestFailureInjection::None;
};

enum class ItemStatus : std::uint32_t
{
    Pending = 0,
    Complete,
    RejectedNullView,
    RejectedNullTexture,
    RejectedInvalidSlot,
    RejectedNotTexture2D,
    RejectedMsaa,
    RejectedMipLevelsGt1,
    RejectedArraySizeGt1,
    RejectedUnsupportedFormat,
    RejectedZeroSize,
    RoiUnsupported,
    RejectedInterop,
    FailedCreateStaging,
    FailedCreateQuery,
    FailedCopy,
    FailedMap,
    AbandonedContextMismatch,
    AbandonedWrongThread,
    AbandonedDeviceRemoved,
    AbandonedTimeout,
    AbandonedIncompleteEvent,
    AbandonedShutdown,
    BusyDrop,
};

const char *item_status_name(ItemStatus status) noexcept;

struct FormatInfo
{
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    const char *name = "UNKNOWN";
    const char *family = "unsupported";
    std::uint32_t bytes_per_pixel = 0;
    bool supported = false;
    bool depth_stencil = false;
    bool has_depth_plane = false;
    bool has_stencil_plane = false;
    const char *plane_layout = "";
    const char *view_plane_mask = "";
    bool is_srgb = false;
    bool is_typeless = false;
};

// 返回精确的格式表条目；未知或未列入最低支持集的格式返回 supported=false、
// bytes_per_pixel=0，绝不猜测字节宽。
const FormatInfo &format_info(DXGI_FORMAT format) noexcept;

struct TextureDescSnapshot
{
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t mip_levels = 0;
    std::uint32_t array_size = 0;
    std::uint32_t sample_count = 0;
    std::uint32_t sample_quality = 0;
    bool is_texture_2d = true;
};

struct CopyPlan
{
    bool accepted = false;
    std::string reason;
    DXGI_FORMAT staging_format = DXGI_FORMAT_UNKNOWN;
    std::uint32_t bytes_per_pixel = 0;
    bool depth_stencil = false;
    bool whole_subresource_copy = false; // true: pSrcBox=nullptr, dst (0,0,0)
    bool requested_full_frame = true;
    bool cpu_crop_needed = false;
    RoiRect requested_roi {};
    RoiRect copied_extent {};   // GPU 实际复制的区域（整子资源时为整幅）
    RoiRect staging_rect {};    // 暂存纹理尺寸（同 copied_extent）
    RoiRect cpu_crop_rect {};   // 相对暂存复制结果的裁剪框
    RoiRect output_extent {};   // 写入 raw 缓冲的存储宽高
    D3D11_BOX src_box {};       // 仅非整子资源复制（颜色/运动 ROI）使用
    std::uint32_t staging_width = 0;
    std::uint32_t staging_height = 0;
    std::uint32_t output_row_pitch = 0;
};

// 纯计算：根据纹理描述与 ROI 请求生成复制/裁剪计划。
//   - 非 2D / MSAA / MipLevels>1 / ArraySize>1 / 未知格式 / 尺寸为 0 / ROI 越界均显式拒绝。
//   - 深度/模板族永远整子资源复制（whole_subresource_copy=true），ROI 留给 CPU 裁剪。
//   - 颜色/运动族支持显式 ROI 的 CopySubresourceRegion 子框复制。
CopyPlan make_copy_plan(const TextureDescSnapshot &desc, bool use_roi, const RoiRect &roi);

// 纯工具：按源行距逐行复制并裁剪紧密打包的行序数据（不做翻转或格式转换）。
bool crop_tight_rows(const std::uint8_t *mapped_base,
                     std::uint32_t mapped_row_pitch,
                     const RoiRect &crop_rect,
                     std::uint32_t bytes_per_pixel,
                     std::vector<std::uint8_t> &out) noexcept;

// 标准 CRC32（多项式 0xEDB88320，初值/终值取反）。
std::uint32_t crc32_bytes(const void *data, std::size_t size) noexcept;

// 纯分类：把 context->GetData(event_query, ..., D3D11_ASYNC_GETDATA_DONOTFLUSH)
// 的 (HRESULT, BOOL) 归为 Complete / Pending / Failed。只有 Complete 才允许 Map。
QueryPollClass classify_query_poll(HRESULT hr, BOOL done) noexcept;

// 真实检测：当前 immediate context 的 ID3D11Device 是否实现 ID3D11On12Device。
// 用于 On12 共享队列守卫；与 ffx::interop_capabilities 的能力探测无关。
bool is_dx11on12_context(ID3D11DeviceContext *context) noexcept;

// JSON 字符串转义（纯函数，便于测试确定性输出）。
std::string json_escape(const std::string &text);

// 桥的两个观察时刻输入结构：只读、不含行为决策字段。
struct PreSelectionObservation
{
    ID3D11ShaderResourceView *color_srv = nullptr;
    std::uint32_t color_srv_slot = UINT32_MAX;
    ID3D11ShaderResourceView *depth_srv = nullptr;
    std::uint32_t depth_srv_slot = UINT32_MAX;
    ID3D11ShaderResourceView *motion_srv = nullptr;
    std::uint32_t motion_srv_slot = UINT32_MAX;
    ID3D11ShaderResourceView *transparency_srv = nullptr;
    std::uint32_t transparency_srv_slot = UINT32_MAX;
    ID3D11ShaderResourceView *aux_t7_srv = nullptr;
    std::uint32_t aux_t7_srv_slot = UINT32_MAX;
    ID3D11DepthStencilView *dsv = nullptr;

    bool has_instance_key = false;
    std::uint64_t instance_key = 0;
    bool has_render_generation = false;
    std::uint64_t render_generation = 0;
    bool has_frame_index = false;
    std::uint64_t frame_index = 0;
    std::uint32_t match_path = 0;
    std::uint32_t output_rtv_slot = UINT32_MAX;
    InteropState interop {};
    std::string macro_flags;
};

struct PostSelectionObservation
{
    ID3D11Texture2D *color = nullptr;
    ID3D11Texture2D *depth = nullptr;
    ID3D11Texture2D *motion = nullptr;
    ID3D11Texture2D *transparency = nullptr;
    ID3D11Texture2D *output_target = nullptr;

    // 实际传入后端的 FrameInput 标量参数（原样记录，不重新推导）。
    std::uint32_t render_w = 0;
    std::uint32_t render_h = 0;
    std::uint32_t display_w = 0;
    std::uint32_t display_h = 0;
    float jitter_x = 0.0f;
    float jitter_y = 0.0f;
    float motion_scale_x = 0.0f;
    float motion_scale_y = 0.0f;
    float frame_time_delta_ms = 0.0f;
    bool reset = false;
    bool use_reactive_mask = false;
    bool enable_sharpening = false;
    float sharpness = 0.0f;
    float camera_near = 0.0f;
    float camera_far = 0.0f;
    float camera_fov_vertical = 0.0f;
    bool camera_pose_valid = false;
    bool camera_struct_valid = false;
    bool camera_struct_orthographic = false;
    std::uint64_t camera_struct_camera_id = 0;
    float camera_struct_fov_v_rad = 0.0f;
    float camera_struct_aspect = 0.0f;
    float camera_struct_near_z = 0.0f;
    float camera_struct_far_z = 0.0f;
    std::string camera_position_source;
    std::string camera_struct_source;
    std::string jitter_source;
    std::uint32_t jitter_mode = 0;
    bool jitter_delay = false;
    bool render_jitter_valid = false;

    std::uint32_t match_path = 0;
    std::uint32_t match_token_candidates = 0;
    std::uint32_t match_token_ghosts = 0;
    bool has_instance_key = false;
    std::uint64_t instance_key = 0;
    bool has_render_generation = false;
    std::uint64_t render_generation = 0;
    bool has_frame_index = false;
    std::uint64_t frame_index = 0;
    std::uint32_t color_srv_slot = UINT32_MAX;
    std::uint32_t depth_srv_slot = UINT32_MAX;
    std::uint32_t motion_srv_slot = UINT32_MAX;
    std::uint32_t transparency_srv_slot = UINT32_MAX;
    std::uint32_t output_rtv_slot = UINT32_MAX;
    bool call_dims_mismatch = false;
    std::string backend_name;
    std::string selected_version;
    bool pq_chain_active = false;
    std::string create_flags_hex;
    std::string macro_flags;
    InteropState interop {};
};

// 2027-01-02：入口快照与单次领取绑定，避免重入、B-only 或跨会话补领。
class DrawCapture final
{
public:
    explicit DrawCapture(ID3D11DeviceContext *context) noexcept;
    DrawCapture(const DrawCapture &) = delete;
    DrawCapture &operator=(const DrawCapture &) = delete;
    ~DrawCapture() noexcept;
    bool claim(std::uint64_t match_inst, std::uint64_t generation, std::uint64_t instance) noexcept;
    void pre(const PreSelectionObservation &obs) noexcept;
    bool wants_post() const noexcept;
    void post(const PostSelectionObservation &obs, std::uint64_t instance) noexcept;
    void receipt(bool dispatched) noexcept;
    // 2027-01-02（CO-RESEARCH-03）：帧 F 派发成功后启动单帧溯源（仅 frame_trace_arm_candidate 为真时生效）。
    void after_upscale_submit(std::uint32_t render_w,
                              std::uint32_t render_h,
                              std::uint64_t present_epoch) noexcept;
private:
    void close(bool returned, bool ok) noexcept;
    ID3D11DeviceContext *context_;
    std::uint64_t snapshot_;
    std::uint64_t request_ = 0, event_ = 0;
    bool pre_seen_ = false, post_seen_ = false;
    bool trace_arm_candidate_ = false;
    std::uint64_t trace_arm_match_ = 0;
    std::uint64_t trace_arm_gen_ = 0;
    std::uint64_t trace_arm_inst_ = 0;
};

#if defined(RESEARCH_CAPTURE_TEST)
// 测试目标不编译真实键态读取。采样由 writer 确认；不会向操作系统发送输入。
namespace fixture
{
struct Sample
{
    unsigned keys = 0; // 高位序列 Ctrl/Shift/F11
    unsigned window = 1, after = 1;
    bool owned = true, valid = true;
};
bool sample(Sample input);
void clock_ms(std::uint64_t ms);
void foreground(unsigned window);
void hold_poll(bool pending);
void allow_removed_device_test(bool enabled);
unsigned key_reads();
enum class ThrowAt { None, RawName, Abandon, JsonClose, Mapped };
void inject_once(ThrowAt site);
unsigned map_calls();
unsigned unmap_calls();
unsigned end_calls();
bool prefill_queue();
bool writer_busy();
void hold_locks(std::atomic<bool> &ready, const std::atomic<bool> &release);
bool permanently_stopped();
void set_after_begin_before_trace_cas_hook(void (*fn)() noexcept);
void set_frame_trace_max_bytes(std::uint64_t max_bytes);
}
#endif

struct Stats
{
    std::uint64_t requests = 0, claims = 0, receipts = 0, not_enqueued = 0;
    std::uint64_t events_requested = 0;
    std::uint64_t events_started = 0;
    std::uint64_t events_completed = 0;
    std::uint64_t events_busy_dropped = 0;
    std::uint64_t events_rejected_interop = 0;
    std::uint64_t events_failed = 0;
    std::uint64_t harvest_pending = 0;
    std::uint64_t harvest_completed = 0;
    std::uint64_t harvest_abandoned_context_mismatch = 0;
    std::uint64_t harvest_abandoned_wrong_thread = 0;
    std::uint64_t harvest_abandoned_device_removed = 0;
    std::uint64_t harvest_abandoned_timeout = 0;
    std::uint64_t harvest_abandoned_shutdown = 0;
    std::uint64_t items_requested = 0;
    std::uint64_t items_captured = 0;
    std::uint64_t items_rejected = 0;
    std::uint64_t items_failed = 0;
    std::uint64_t writer_enqueued = 0;
    std::uint64_t writer_dropped_queue_full = 0;
    std::uint64_t writer_written = 0;
    std::uint64_t writer_failed = 0;
    std::uint64_t writer_pending = 0;
};

// ---------------------------------------------------------------------------
// 诊断专用侧车配置解析与启动武装（仅诊断构型；不新增生产 INI 键）
// ---------------------------------------------------------------------------

enum class ConfigLoadStatus : std::uint32_t
{
    Loaded = 0,   // Enable=1 且全部键通过校验（cfg 可交给 configure_and_arm）
    Disabled,     // 侧车缺失 / Enable 缺失或为 0（静默关闭）
    Invalid,      // 配置非法（拒绝武装并记录原因）
};

// 侧车键值读取缓冲长度（宽字符）。测试用它构造截断输入，避免硬编码实现常量。
inline constexpr std::size_t kSidecarValueBufferWChars = 4096;

struct CaptureConfigValue
{
    std::wstring value;
    bool present = false;   // 区分缺键与显式空值（GetPrivateProfileStringW 显式空读回空串）
    bool truncated = false; // 缓冲满截断：拒绝当作合法配置
};

struct RawCaptureIni
{
    CaptureConfigValue enable;
    CaptureConfigValue output_dir;
    CaptureConfigValue max_events;
    CaptureConfigValue roi;
    CaptureConfigValue frame_trace;
};

struct ConfigLoadResult
{
    ConfigLoadStatus status = ConfigLoadStatus::Disabled;
    std::string reason;   // 稳定短原因串：config_missing / disabled / 具体非法原因
    CaptureConfig cfg;    // 仅 status==Loaded 时为经校验的完整配置（max_events 显式默认 2）
};

struct SidecarArmResult
{
    ConfigLoadStatus status = ConfigLoadStatus::Disabled;
    bool armed = false;
    std::string reason;   // 成功 armed；否则 config_missing / disabled / 具体非法原因 / arm_failed
    CaptureConfig cfg;
};

// 纯函数（零文件/日志依赖）：解析并校验原始键值，不创建目录、不访问磁盘。
// 未知键不在入参里，永不参与解析；安全默认固定 16/5000/0/None。
ConfigLoadResult parse_capture_ini(const RawCaptureIni &raw) noexcept;

// 读取显式侧车路径（[Capture] 段，GetPrivateProfileStringW），纯解析并预创建/校验输出目录。
// 无 BridgeLogger 依赖；全部 noexcept，不向调用方抛异常（适配 DllMain attach 链）。
ConfigLoadResult load_sidecar_config(const std::filesystem::path &sidecar_path) noexcept;

// 读取显式侧车路径并在配置合法时调用一次 configure_and_arm；任何失败保持未武装。
SidecarArmResult arm_from_sidecar(const std::filesystem::path &sidecar_path) noexcept;

// 显式运行期武装/解除（本函数不读 INI；诊断侧车由 arm_from_sidecar 解析后调用）。
// 输出目录为空或配置非法时返回 false 并保持未武装。
bool configure_and_arm(const CaptureConfig &cfg);
void disarm() noexcept;

// 旧启动模式专用；手动路径只用 DrawCapture，不能借旧 API 另开包。
bool is_armed() noexcept;

// 生命周期入口：
//   - on_render_entry：仅在拥有 immediate context 的渲染线程进入 try_fb_upscale_draw 时调用，
//     用于同线程异步收割上一包（S_FALSE 继续等，不 Map；完成标志真才 Map）。
//   - observe_pre_selection / observe_post_selection：同一捕获事件的两个只读观察时刻。
//   - shutdown：仅显式离线收尾（loader lock 外，无活跃渲染、并发配置或卸载）。
//   - detach_on_process_exit：DLL_PROCESS_DETACH 专用；原子停机、不 join、不取锁、不晚调 COM Release。
void on_render_entry(ID3D11DeviceContext *context) noexcept;
void observe_pre_selection(ID3D11DeviceContext *context, const PreSelectionObservation &obs) noexcept;
void observe_post_selection(ID3D11DeviceContext *context, const PostSelectionObservation &obs) noexcept;
void shutdown() noexcept;
void detach_on_process_exit() noexcept;

Stats get_stats() noexcept;
void reset_stats_for_test() noexcept;
bool wait_for_writer_idle(std::uint32_t timeout_ms) noexcept;

} // namespace research_capture

#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS
