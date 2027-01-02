#pragma once
// 2027-01-02（CO-RESEARCH-03）：单帧上游 D3D11 绘制/Pass 溯源追踪器（仅诊断构型）。
//
// 设计约束：
//   - 全文件包裹在 DX11FSRBRIDGE_ENABLE_DIAGNOSTICS 内；发布构型零符号、零代码。
//   - 热路径快判 is_recording() 为单次 relaxed 原子读，未录制时零锁、零分配、零 COM 查询。
//   - TraceEvent 为纯 POD，绝不跨帧持有任何 COM 引用；所有临时 COM 指针在函数返回前释放
//     （若 g_detached 已置位则跳过晚调 Release，遵守 DLL_PROCESS_DETACH 安全红线）。
//   - Release 未开 /EHsc，缓冲采用 new (std::nothrow) 分块数组 + 固定缓冲流式 JSONL 写盘，
//     避免 std::bad_alloc 触发 terminate，并将 JSONL 体积限制在 128 MiB。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)

#include <d3d11.h>

#include <cstddef>
#include <cstdint>

namespace research_frame_trace
{

inline constexpr std::size_t kChunkEvents = 1024;
inline constexpr std::size_t kMaxChunks = 16;
inline constexpr std::size_t kMaxTraceEvents = kChunkEvents * kMaxChunks;
inline constexpr std::uint64_t kMaxTraceJsonlBytes = 128ull * 1024ull * 1024ull;
inline constexpr std::uint32_t kMaxRtvSlots = 8;
inline constexpr std::uint32_t kMaxUavSlots = 8;
inline constexpr std::uint32_t kMaxSrvSlots = 16;
inline constexpr std::size_t kMaxDepthCopySources = 4;

enum class EventApi : std::uint8_t
{
    DrawIndexed = 0,
    Draw,
    DrawIndexedInstanced,
    DrawInstanced,
    DrawIndexedInstancedIndirect,
    DrawInstancedIndirect,
    Dispatch,
    DispatchIndirect,
    ClearRTV,
    ClearDSV,
    ClearUAVUint,
    ClearUAVFloat,
    CopyResource,
    CopySubresourceRegion,
    ResolveSubresource,
    ExecuteCommandList,
};

struct ShaderLookupResult
{
    std::uint64_t hash = 0;
    std::size_t size = 0;
    bool is_outline_vs = false;
};

using PsLookupFn = ShaderLookupResult (*)(ID3D11PixelShader *) noexcept;
using VsLookupFn = ShaderLookupResult (*)(ID3D11VertexShader *) noexcept;
using CsLookupFn = ShaderLookupResult (*)(ID3D11ComputeShader *) noexcept;
using PresentEpochFn = std::uint64_t (*)() noexcept;
using StopCheckFn = bool (*)() noexcept;

struct Tex2DDescRecord
{
    std::uint64_t res_id = 0;
    std::uint64_t view_id = 0;
    DXGI_FORMAT view_format = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT tex_format = DXGI_FORMAT_UNKNOWN;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t mip_levels = 0;
    std::uint32_t array_size = 0;
    std::uint32_t sample_count = 0;
    std::uint32_t bind_flags = 0;
    bool valid = false;
    bool dsv_read_only_depth = false;
    bool dsv_read_only_stencil = false;
};

struct BlendRtRecord
{
    bool blend_enable = false;
    D3D11_BLEND src_blend = D3D11_BLEND_ONE;
    D3D11_BLEND dest_blend = D3D11_BLEND_ZERO;
    D3D11_BLEND_OP blend_op = D3D11_BLEND_OP_ADD;
    D3D11_BLEND src_blend_alpha = D3D11_BLEND_ONE;
    D3D11_BLEND dest_blend_alpha = D3D11_BLEND_ZERO;
    D3D11_BLEND_OP blend_op_alpha = D3D11_BLEND_OP_ADD;
    UINT8 write_mask = D3D11_COLOR_WRITE_ENABLE_ALL;
};

// 纯 POD 事件记录（零 COM 引用、零堆指针）。
struct TraceEvent
{
    std::uint64_t seq = 0;
    std::uint64_t present_epoch = 0;
    EventApi api = EventApi::DrawIndexed;
    bool redirected_to_overlay = false;
    bool pre_redirect_target = false;
    bool has_viewport = false;
    bool is_default_blend = false;
    bool is_default_dss = false;
    bool is_default_rs = false;
    bool alpha_to_coverage = false;
    bool independent_blend = false;
    bool depth_enable = false;
    bool depth_write_mask_all = false;
    bool stencil_enable = false;
    bool front_ccw = false;
    bool depth_clip_enable = false;
    bool scissor_enable = false;
    bool is_outline_vs = false;
    bool has_src_box = false;

    UINT arg0 = 0;
    UINT arg1 = 0;
    UINT arg2 = 0;
    UINT arg3 = 0;
    INT base_vertex = 0;
    UINT indirect_offset = 0;
    D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    UINT sample_mask = 0xFFFFFFFFu;
    float blend_factor[4] {};
    BlendRtRecord blend_rts[kMaxRtvSlots] {};

    D3D11_COMPARISON_FUNC depth_func = D3D11_COMPARISON_LESS;
    UINT8 stencil_read_mask = D3D11_DEFAULT_STENCIL_READ_MASK;
    UINT8 stencil_write_mask = D3D11_DEFAULT_STENCIL_WRITE_MASK;
    UINT stencil_ref = 0;
    D3D11_DEPTH_STENCILOP_DESC front_face {};
    D3D11_DEPTH_STENCILOP_DESC back_face {};

    D3D11_FILL_MODE fill_mode = D3D11_FILL_SOLID;
    D3D11_CULL_MODE cull_mode = D3D11_CULL_BACK;
    INT depth_bias = 0;
    float depth_bias_clamp = 0.0f;
    float slope_scaled_depth_bias = 0.0f;
    D3D11_VIEWPORT viewport {};

    std::uint64_t vs_ptr = 0;
    std::uint64_t vs_hash = 0;
    std::size_t vs_size = 0;
    std::uint64_t ps_ptr = 0;
    std::uint64_t ps_hash = 0;
    std::size_t ps_size = 0;
    std::uint64_t cs_ptr = 0;
    std::uint64_t cs_hash = 0;
    std::size_t cs_size = 0;

    Tex2DDescRecord rtvs[kMaxRtvSlots] {};
    Tex2DDescRecord dsv {};
    Tex2DDescRecord om_uavs[kMaxUavSlots] {};
    Tex2DDescRecord ps_srvs[kMaxSrvSlots] {};
    Tex2DDescRecord cs_uavs[kMaxUavSlots] {};
    Tex2DDescRecord cs_srvs[kMaxSrvSlots] {};
    Tex2DDescRecord clear_target {};
    Tex2DDescRecord copy_dst {};
    Tex2DDescRecord copy_src {};

    float clear_color[4] {};
    float clear_depth = 0.0f;
    UINT8 clear_stencil = 0;
    UINT clear_uav_uint[4] {};
    float clear_uav_float[4] {};
    UINT dst_x = 0;
    UINT dst_y = 0;
    UINT dst_z = 0;
    D3D11_BOX src_box {};
    DXGI_FORMAT resolve_format = DXGI_FORMAT_UNKNOWN;
    std::uint64_t command_list_ptr = 0;
    UINT restore_context_state = 0;
};

struct TraceStatsSnapshot
{
    std::uint64_t total_events_seen = 0;
    std::uint64_t recorded_events = 0;
    std::uint64_t filtered_events = 0;
    std::uint64_t dropped_events = 0;
    std::uint64_t deferred_cmd_lists = 0;
    bool capture_truncated = false;
    bool oom_aborted_alloc = false;
};

class TraceCapture final
{
public:
    TraceCapture() noexcept = default;
    TraceCapture(const TraceCapture &) = delete;
    TraceCapture &operator=(const TraceCapture &) = delete;
    TraceCapture(TraceCapture &&other) noexcept;
    TraceCapture &operator=(TraceCapture &&other) noexcept;
    ~TraceCapture() noexcept;

    bool init_first_chunk(std::uint32_t render_w,
                          std::uint32_t render_h,
                          std::uint64_t anchor_present_epoch,
                          std::uint64_t anchor_match_inst,
                          std::uint64_t anchor_generation,
                          std::uint64_t anchor_instance,
                          std::size_t max_events = kMaxTraceEvents) noexcept;
    bool append(const TraceEvent &ev) noexcept;
    void reset() noexcept;

    std::size_t size() const noexcept;
    const TraceEvent *event_at(std::size_t index) const noexcept;
    const TraceStatsSnapshot &stats() const noexcept { return stats_; }
    TraceStatsSnapshot &stats_mut() noexcept { return stats_; }
    std::uint32_t render_w() const noexcept { return render_w_; }
    std::uint32_t render_h() const noexcept { return render_h_; }
    std::uint64_t anchor_present_epoch() const noexcept { return anchor_present_epoch_; }
    std::uint64_t anchor_match_inst() const noexcept { return anchor_match_inst_; }
    std::uint64_t anchor_generation() const noexcept { return anchor_generation_; }
    std::uint64_t anchor_instance() const noexcept { return anchor_instance_; }
    std::size_t max_events() const noexcept { return max_events_; }

private:
    TraceEvent *chunks_[kMaxChunks] {};
    std::size_t chunk_count_ = 0;
    std::size_t event_count_ = 0;
    std::size_t max_events_ = kMaxTraceEvents;
    std::uint32_t render_w_ = 0;
    std::uint32_t render_h_ = 0;
    std::uint64_t anchor_present_epoch_ = 0;
    std::uint64_t anchor_match_inst_ = 0;
    std::uint64_t anchor_generation_ = 0;
    std::uint64_t anchor_instance_ = 0;
    TraceStatsSnapshot stats_ {};
};

// 2027-01-02（CO-RESEARCH-04）：仅在帧内短期持有 CopyResource 的深度-模板源/目的纹理引用。
struct DepthCopySource
{
    ID3D11Texture2D *dst = nullptr;
    ID3D11Texture2D *src = nullptr;
};

// 固定容量无堆分配；不可拷贝、可移动；Release 仅在 !is_detached() 且锁外执行。
class DepthCopyList final
{
public:
    DepthCopyList() noexcept = default;
    DepthCopyList(const DepthCopyList &) = delete;
    DepthCopyList &operator=(const DepthCopyList &) = delete;
    DepthCopyList(DepthCopyList &&other) noexcept;
    DepthCopyList &operator=(DepthCopyList &&other) noexcept;
    ~DepthCopyList() noexcept;

    void swap(DepthCopyList &other) noexcept;
    void clear_unless_detached() noexcept;

    std::size_t size() const noexcept { return count_; }
    const DepthCopySource *at(std::size_t index) const noexcept
    {
        return index < count_ ? &entries_[index] : nullptr;
    }
    bool truncated() const noexcept { return truncated_; }

    ID3D11Texture2D *find_src_for_dst(std::uint64_t dst_res_id) const noexcept;
    // 需在 TraceState::mutex 锁内调用；被替换的旧 src 通过 *out_evicted_src 带出并在锁外 Release。
    bool record_locked(ID3D11Texture2D *dst_tex,
                       ID3D11Texture2D *src_tex,
                       ID3D11Texture2D **out_evicted_src) noexcept;

private:
    DepthCopySource entries_[kMaxDepthCopySources] {};
    std::size_t count_ = 0;
    bool truncated_ = false;
};

// TargetResources 仅存 uint64_t 资源 ID 与标量尺寸，严禁跨线程持有 COM 指针。
struct TargetResources
{
    std::uint64_t color_id = 0;
    std::uint64_t depth_id = 0;
    std::uint64_t motion_id = 0;
    std::uint64_t transparency_id = 0;
    std::uint64_t aux_t7_id = 0;
    std::uint64_t output_id = 0;
    std::uint32_t display_w = 0;
    std::uint32_t display_h = 0;
    bool capture_trigger_draw_present = false;
};

struct TraceWriteSummary
{
    std::uint64_t size_bytes = 0;
    std::uint32_t crc32 = 0;
    std::uint64_t written_events = 0;
    std::uint64_t omitted_events = 0;
    bool writer_truncated = false;
};

enum class TraceWriteResult : std::uint8_t
{
    Ok = 0,
    Stopped,
    SerializeFailed,
    WriteFailed,
};

void configure(PsLookupFn ps_lookup,
               VsLookupFn vs_lookup,
               CsLookupFn cs_lookup,
               PresentEpochFn present_epoch_fn) noexcept;

std::uint64_t query_present_epoch() noexcept;

bool is_recording() noexcept;
bool is_detached() noexcept;

bool begin_frame(ID3D11DeviceContext *anchor_context,
                 DWORD anchor_thread_id,
                 std::uint32_t render_w,
                 std::uint32_t render_h,
                 std::uint64_t anchor_present_epoch,
                 std::uint64_t anchor_match_inst,
                 std::uint64_t anchor_generation,
                 std::uint64_t anchor_instance,
                 std::uint64_t *out_session_epoch = nullptr) noexcept;

TraceCapture finish_frame(DepthCopyList *out_depth_copies = nullptr) noexcept;
// expected_epoch == 0 表示无条件中止；非 0 时仅中止匹配的会话，避免并发跨会话误杀新录制。
void abort_frame(std::uint64_t expected_epoch = 0) noexcept;
void detach_on_process_exit() noexcept;

void record_draw(ID3D11DeviceContext *context,
                 EventApi api,
                 UINT arg0,
                 UINT arg1,
                 UINT arg2,
                 INT base_vertex,
                 UINT arg3,
                 UINT indirect_offset,
                 bool redirected_to_overlay) noexcept;

void record_dispatch(ID3D11DeviceContext *context,
                     EventApi api,
                     UINT group_x,
                     UINT group_y,
                     UINT group_z,
                     UINT indirect_offset) noexcept;

void record_clear_rtv(ID3D11DeviceContext *context,
                      ID3D11RenderTargetView *rtv,
                      const FLOAT color[4]) noexcept;

void record_clear_dsv(ID3D11DeviceContext *context,
                      ID3D11DepthStencilView *dsv,
                      UINT flags,
                      FLOAT depth,
                      UINT8 stencil) noexcept;

void record_clear_uav_uint(ID3D11DeviceContext *context,
                           ID3D11UnorderedAccessView *uav,
                           const UINT values[4]) noexcept;

void record_clear_uav_float(ID3D11DeviceContext *context,
                            ID3D11UnorderedAccessView *uav,
                            const FLOAT values[4]) noexcept;

void record_copy_resource(ID3D11DeviceContext *context,
                          ID3D11Resource *dst,
                          ID3D11Resource *src) noexcept;

void record_copy_subresource_region(ID3D11DeviceContext *context,
                                    ID3D11Resource *dst,
                                    UINT dst_subresource,
                                    UINT dst_x,
                                    UINT dst_y,
                                    UINT dst_z,
                                    ID3D11Resource *src,
                                    UINT src_subresource,
                                    const D3D11_BOX *src_box) noexcept;

void record_resolve_subresource(ID3D11DeviceContext *context,
                                ID3D11Resource *dst,
                                UINT dst_subresource,
                                ID3D11Resource *src,
                                UINT src_subresource,
                                DXGI_FORMAT format) noexcept;

void record_execute_command_list(ID3D11DeviceContext *context,
                                 ID3D11CommandList *cmd_list,
                                 BOOL restore_context_state) noexcept;

TraceWriteResult write_frame_trace_jsonl_stream(HANDLE file,
                                                const TraceCapture &trace,
                                                const TargetResources &targets,
                                                std::uint64_t max_bytes,
                                                StopCheckFn is_stopped,
                                                TraceWriteSummary &out) noexcept;

#if defined(RESEARCH_CAPTURE_TEST)
void set_max_events_for_test(std::size_t max_events) noexcept;
void reset_for_test() noexcept;
#endif

} // namespace research_frame_trace

#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS
