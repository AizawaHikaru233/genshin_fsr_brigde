// 2027-01-02（CO-RESEARCH-03）：单帧上游 D3D11 绘制/Pass 溯源追踪器实现（仅诊断构型）。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)

#include "ResearchFrameTrace.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <utility>

namespace research_frame_trace
{
namespace
{

// 独立无锁原子快判与 detach 标志：保证未录制零锁，detach_on_process_exit 不碰任何锁或静态对象。
std::atomic<bool> g_recording { false };
std::atomic<bool> g_detached { false };
std::atomic<ID3D11DeviceContext *> g_anchor_context { nullptr };
std::atomic<DWORD> g_anchor_thread_id { 0 };
std::atomic<std::uint64_t> g_session_epoch { 0 };
std::atomic<std::uint32_t> g_anchor_render_w { 0 };
std::atomic<std::uint32_t> g_anchor_render_h { 0 };
std::atomic<PsLookupFn> g_ps_lookup { nullptr };
std::atomic<VsLookupFn> g_vs_lookup { nullptr };
std::atomic<CsLookupFn> g_cs_lookup { nullptr };
std::atomic<PresentEpochFn> g_present_epoch_fn { nullptr };

#if defined(RESEARCH_CAPTURE_TEST)
std::atomic<std::size_t> g_test_max_events { kMaxTraceEvents };
#endif

thread_local bool t_in_record = false;

struct ReentryGuard
{
    bool entered = false;

    ReentryGuard() noexcept
    {
        if (!t_in_record)
        {
            t_in_record = true;
            entered = true;
        }
    }

    ~ReentryGuard() noexcept
    {
        if (entered)
            t_in_record = false;
    }

    ReentryGuard(const ReentryGuard &) = delete;
    ReentryGuard &operator=(const ReentryGuard &) = delete;
};

struct TraceState
{
    std::mutex mutex;
    std::uint64_t session_epoch = 0;
    DWORD anchor_thread_id = 0;
    std::uint64_t next_seq = 1;
    TraceCapture active_capture;
    DepthCopyList depth_copies;
};

// 2027-01-02（B2 + MAJOR-1 修复）：nothrow 堆分配永不析构；避免 Release 无 /EHsc 下抛出，
// 且 FrameTrace=0 时永不触碰本函数即零分配。
TraceState *trace_state_ptr() noexcept
{
    static TraceState *state = new (std::nothrow) TraceState();
    return state;
}

std::uint64_t current_epoch() noexcept
{
    const PresentEpochFn fn = g_present_epoch_fn.load(std::memory_order_acquire);
    return fn != nullptr ? fn() : 0;
}

template <typename T>
void safe_release(T *&ptr) noexcept
{
    if (ptr == nullptr)
        return;
    // 2027-01-02（B2 修复）：DETACH 后严禁晚调 COM Release，防止退出阶段跳进已卸载驱动。
    if (!g_detached.load(std::memory_order_acquire))
        ptr->Release();
    ptr = nullptr;
}

bool fast_entry_allowed(ID3D11DeviceContext *context,
                        std::uint64_t &out_epoch,
                        DWORD &out_tid) noexcept
{
    out_epoch = 0;
    out_tid = 0;
    if (context == nullptr)
        return false;
    if (!g_recording.load(std::memory_order_acquire) || g_detached.load(std::memory_order_acquire))
        return false;
    if (context != g_anchor_context.load(std::memory_order_acquire))
        return false;
    const DWORD tid = GetCurrentThreadId();
    if (tid != g_anchor_thread_id.load(std::memory_order_acquire))
        return false;
    out_epoch = g_session_epoch.load(std::memory_order_acquire);
    out_tid = tid;
    return out_epoch != 0;
}

bool matches_render_size(const Tex2DDescRecord &rec, std::uint32_t render_w, std::uint32_t render_h) noexcept
{
    return rec.valid && rec.width == render_w && rec.height == render_h;
}

// 2027-01-02（CO-RESEARCH-04）：仅跟踪 D32S8 / D24S8 深度-模板格式族（19/20、44/45）。
bool is_depth_stencil_format(DXGI_FORMAT fmt) noexcept
{
    return fmt == DXGI_FORMAT_R32G8X24_TYPELESS ||
           fmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
           fmt == DXGI_FORMAT_R24G8_TYPELESS ||
           fmt == DXGI_FORMAT_D24_UNORM_S8_UINT;
}

bool same_depth_stencil_family(DXGI_FORMAT a, DXGI_FORMAT b) noexcept
{
    if (!is_depth_stencil_format(a) || !is_depth_stencil_format(b))
        return false;
    const bool a_d32s8 = (a == DXGI_FORMAT_R32G8X24_TYPELESS || a == DXGI_FORMAT_D32_FLOAT_S8X24_UINT);
    const bool b_d32s8 = (b == DXGI_FORMAT_R32G8X24_TYPELESS || b == DXGI_FORMAT_D32_FLOAT_S8X24_UINT);
    return a_d32s8 == b_d32s8;
}

// 借用入参 res 绝不在此函数内 Release；仅通过单一 QI 取得规范 ID3D11Texture2D 指针。
bool fill_tex2d_from_resource_keep(ID3D11Resource *res,
                                   Tex2DDescRecord &out,
                                   ID3D11Texture2D **out_tex) noexcept
{
    out = Tex2DDescRecord {};
    if (out_tex != nullptr)
        *out_tex = nullptr;
    if (res == nullptr || g_detached.load(std::memory_order_acquire))
        return false;
    ID3D11Texture2D *tex = nullptr;
    const HRESULT hr = res->QueryInterface(__uuidof(ID3D11Texture2D),
                                           reinterpret_cast<void **>(&tex));
    if (FAILED(hr) || tex == nullptr)
    {
        safe_release(tex);
        return false;
    }
    D3D11_TEXTURE2D_DESC td {};
    tex->GetDesc(&td);
    out.res_id = reinterpret_cast<std::uint64_t>(tex);
    out.tex_format = td.Format;
    out.width = td.Width;
    out.height = td.Height;
    out.mip_levels = td.MipLevels;
    out.array_size = td.ArraySize;
    out.sample_count = td.SampleDesc.Count;
    out.bind_flags = td.BindFlags;
    out.valid = true;
    if (out_tex != nullptr)
        *out_tex = tex;
    else
        safe_release(tex);
    return true;
}

bool fill_tex2d_from_resource(ID3D11Resource *res, Tex2DDescRecord &out) noexcept
{
    return fill_tex2d_from_resource_keep(res, out, nullptr);
}

bool fill_tex2d_from_rtv(ID3D11RenderTargetView *rtv, Tex2DDescRecord &out) noexcept
{
    out = Tex2DDescRecord {};
    if (rtv == nullptr || g_detached.load(std::memory_order_acquire))
        return false;
    ID3D11Resource *res = nullptr;
    rtv->GetResource(&res);
    if (res == nullptr)
        return false;
    const bool ok = fill_tex2d_from_resource(res, out);
    safe_release(res);
    if (!ok)
        return false;
    D3D11_RENDER_TARGET_VIEW_DESC vd {};
    rtv->GetDesc(&vd);
    out.view_id = reinterpret_cast<std::uint64_t>(rtv);
    out.view_format = vd.Format;
    return true;
}

bool fill_tex2d_from_dsv(ID3D11DepthStencilView *dsv, Tex2DDescRecord &out) noexcept
{
    out = Tex2DDescRecord {};
    if (dsv == nullptr || g_detached.load(std::memory_order_acquire))
        return false;
    ID3D11Resource *res = nullptr;
    dsv->GetResource(&res);
    if (res == nullptr)
        return false;
    const bool ok = fill_tex2d_from_resource(res, out);
    safe_release(res);
    if (!ok)
        return false;
    D3D11_DEPTH_STENCIL_VIEW_DESC vd {};
    dsv->GetDesc(&vd);
    out.view_id = reinterpret_cast<std::uint64_t>(dsv);
    out.view_format = vd.Format;
    out.dsv_read_only_depth = (vd.Flags & D3D11_DSV_READ_ONLY_DEPTH) != 0;
    out.dsv_read_only_stencil = (vd.Flags & D3D11_DSV_READ_ONLY_STENCIL) != 0;
    return true;
}

bool fill_tex2d_from_uav(ID3D11UnorderedAccessView *uav, Tex2DDescRecord &out) noexcept
{
    out = Tex2DDescRecord {};
    if (uav == nullptr || g_detached.load(std::memory_order_acquire))
        return false;
    ID3D11Resource *res = nullptr;
    uav->GetResource(&res);
    if (res == nullptr)
        return false;
    const bool ok = fill_tex2d_from_resource(res, out);
    safe_release(res);
    if (!ok)
        return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC vd {};
    uav->GetDesc(&vd);
    out.view_id = reinterpret_cast<std::uint64_t>(uav);
    out.view_format = vd.Format;
    return true;
}

bool fill_tex2d_from_srv(ID3D11ShaderResourceView *srv, Tex2DDescRecord &out) noexcept
{
    out = Tex2DDescRecord {};
    if (srv == nullptr || g_detached.load(std::memory_order_acquire))
        return false;
    ID3D11Resource *res = nullptr;
    srv->GetResource(&res);
    if (res == nullptr)
        return false;
    const bool ok = fill_tex2d_from_resource(res, out);
    safe_release(res);
    if (!ok)
        return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC vd {};
    srv->GetDesc(&vd);
    out.view_id = reinterpret_cast<std::uint64_t>(srv);
    out.view_format = vd.Format;
    return true;
}

void fill_default_blend(TraceEvent &ev) noexcept
{
    ev.is_default_blend = true;
    ev.alpha_to_coverage = false;
    ev.independent_blend = false;
    for (std::uint32_t i = 0; i < kMaxRtvSlots; ++i)
    {
        BlendRtRecord &b = ev.blend_rts[i];
        b.blend_enable = false;
        b.src_blend = D3D11_BLEND_ONE;
        b.dest_blend = D3D11_BLEND_ZERO;
        b.blend_op = D3D11_BLEND_OP_ADD;
        b.src_blend_alpha = D3D11_BLEND_ONE;
        b.dest_blend_alpha = D3D11_BLEND_ZERO;
        b.blend_op_alpha = D3D11_BLEND_OP_ADD;
        b.write_mask = D3D11_COLOR_WRITE_ENABLE_ALL;
    }
}

void fill_default_dss(TraceEvent &ev) noexcept
{
    ev.is_default_dss = true;
    ev.depth_enable = true;
    ev.depth_write_mask_all = true;
    ev.depth_func = D3D11_COMPARISON_LESS;
    ev.stencil_enable = false;
    ev.stencil_read_mask = D3D11_DEFAULT_STENCIL_READ_MASK;
    ev.stencil_write_mask = D3D11_DEFAULT_STENCIL_WRITE_MASK;
    D3D11_DEPTH_STENCILOP_DESC op {};
    op.StencilFailOp = D3D11_STENCIL_OP_KEEP;
    op.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
    op.StencilPassOp = D3D11_STENCIL_OP_KEEP;
    op.StencilFunc = D3D11_COMPARISON_ALWAYS;
    ev.front_face = op;
    ev.back_face = op;
}

void fill_default_rs(TraceEvent &ev) noexcept
{
    ev.is_default_rs = true;
    ev.fill_mode = D3D11_FILL_SOLID;
    ev.cull_mode = D3D11_CULL_BACK;
    ev.front_ccw = false;
    ev.depth_bias = 0;
    ev.depth_bias_clamp = 0.0f;
    ev.slope_scaled_depth_bias = 0.0f;
    ev.depth_clip_enable = true;
    ev.scissor_enable = false;
}

void commit_filtered_event(std::uint64_t local_epoch, DWORD local_tid) noexcept
{
    if (g_detached.load(std::memory_order_acquire))
        return;
    TraceState *st = trace_state_ptr();
    if (st == nullptr)
        return;
    std::lock_guard<std::mutex> lock(st->mutex);
    // 2027-01-02（MINOR-6）：锁内同时核对会话 epoch 与线程 ID，杜绝跨会话旧线程串写。
    if (!g_recording.load(std::memory_order_acquire) ||
        g_detached.load(std::memory_order_acquire) ||
        st->session_epoch != local_epoch ||
        st->anchor_thread_id != local_tid)
    {
        return;
    }
    TraceStatsSnapshot &s = st->active_capture.stats_mut();
    ++st->next_seq;
    ++s.total_events_seen;
    ++s.filtered_events;
}

void commit_recorded_event(TraceEvent &ev,
                           std::uint64_t local_epoch,
                           DWORD local_tid,
                           bool is_deferred_cmd_list = false,
                           ID3D11Texture2D *depth_copy_dst = nullptr,
                           ID3D11Texture2D *depth_copy_src = nullptr) noexcept
{
    if (g_detached.load(std::memory_order_acquire))
        return;
    TraceState *st = trace_state_ptr();
    if (st == nullptr)
        return;
    ID3D11Texture2D *evicted_src = nullptr;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        // 2027-01-02（B2 + MINOR-6 修复）：锁内校验录制状态、detach、会话 epoch 与锚定线程。
        if (!g_recording.load(std::memory_order_acquire) ||
            g_detached.load(std::memory_order_acquire) ||
            st->session_epoch != local_epoch ||
            st->anchor_thread_id != local_tid)
        {
            return;
        }
        ev.seq = st->next_seq++;
        TraceStatsSnapshot &s = st->active_capture.stats_mut();
        ++s.total_events_seen;
        if (is_deferred_cmd_list)
            ++s.deferred_cmd_lists;
        (void)st->active_capture.append(ev);
        // 2027-01-02（CO-RESEARCH-04）：与 TraceEvent 同锁原子提交；即使事件上限截断仍登记深度拷贝源。
        if (depth_copy_dst != nullptr && depth_copy_src != nullptr)
            (void)st->depth_copies.record_locked(depth_copy_dst, depth_copy_src, &evicted_src);
    }
    safe_release(evicted_src);
}

// ---------------------------------------------------------------------------
// 增量 CRC32 与零堆增长固定缓冲 JSONL 流式写入器
// ---------------------------------------------------------------------------

std::uint32_t crc32_update(std::uint32_t state, const void *data, std::size_t size) noexcept
{
    static const std::array<std::uint32_t, 256> kTable = []()
    {
        std::array<std::uint32_t, 256> t {};
        for (std::uint32_t n = 0; n < 256; ++n)
        {
            std::uint32_t c = n;
            for (int k = 0; k < 8; ++k)
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[n] = c;
        }
        return t;
    }();
    std::uint32_t c = state;
    const auto *p = static_cast<const std::uint8_t *>(data);
    if (p != nullptr)
    {
        for (std::size_t i = 0; i < size; ++i)
            c = kTable[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    }
    return c;
}

class LineBuf
{
public:
    char *data = nullptr;
    std::size_t cap = 0;
    std::size_t len = 0;
    bool overflow = false;

    LineBuf(char *buf, std::size_t capacity) noexcept : data(buf), cap(capacity) {}

    void reset() noexcept
    {
        len = 0;
        overflow = false;
    }

    void append_bytes(const char *s, std::size_t n) noexcept
    {
        if (overflow || n == 0)
            return;
        if (len > cap || n > cap - len)
        {
            overflow = true;
            return;
        }
        std::memcpy(data + len, s, n);
        len += n;
    }

    void ch(char c) noexcept
    {
        append_bytes(&c, 1);
    }

    void raw(const char *s) noexcept
    {
        append_bytes(s, std::strlen(s));
    }

    void key(const char *k) noexcept
    {
        ch('"');
        escaped_raw(k);
        raw("\":");
    }

    // 与 research_capture::json_escape 同规则；逐行事件不逐字段分配 std::string。
    void escaped_raw(const char *s) noexcept
    {
        if (s == nullptr)
            return;
        for (const unsigned char *p = reinterpret_cast<const unsigned char *>(s); *p != 0; ++p)
        {
            const unsigned char c = *p;
            switch (c)
            {
            case '"': raw("\\\""); break;
            case '\\': raw("\\\\"); break;
            case '\b': raw("\\b"); break;
            case '\f': raw("\\f"); break;
            case '\n': raw("\\n"); break;
            case '\r': raw("\\r"); break;
            case '\t': raw("\\t"); break;
            default:
                if (c < 0x20)
                {
                    char esc[8] {};
                    std::snprintf(esc, sizeof(esc), "\\u%04X", static_cast<unsigned int>(c));
                    raw(esc);
                }
                else
                {
                    ch(static_cast<char>(c));
                }
                break;
            }
        }
    }

    void str_raw(const char *s) noexcept
    {
        ch('"');
        escaped_raw(s);
        ch('"');
    }

    void boolean(bool v) noexcept
    {
        raw(v ? "true" : "false");
    }

    void u64(std::uint64_t v) noexcept
    {
        char buf[32] {};
        const auto res = std::to_chars(buf, buf + sizeof(buf), v);
        if (res.ec == std::errc())
            append_bytes(buf, static_cast<std::size_t>(res.ptr - buf));
        else
            overflow = true;
    }

    void i64(std::int64_t v) noexcept
    {
        char buf[32] {};
        const auto res = std::to_chars(buf, buf + sizeof(buf), v);
        if (res.ec == std::errc())
            append_bytes(buf, static_cast<std::size_t>(res.ptr - buf));
        else
            overflow = true;
    }

    void hex64_str(std::uint64_t v) noexcept
    {
        char buf[32] {};
        const int n = std::snprintf(buf, sizeof(buf), "\"0x%016llX\"", static_cast<unsigned long long>(v));
        if (n > 0 && static_cast<std::size_t>(n) < sizeof(buf))
            append_bytes(buf, static_cast<std::size_t>(n));
        else
            overflow = true;
    }

    void flt(float v) noexcept
    {
        if (!std::isfinite(v))
        {
            raw("null");
            return;
        }
        char buf[64] {};
        const auto res = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::general, 9);
        if (res.ec == std::errc())
            append_bytes(buf, static_cast<std::size_t>(res.ptr - buf));
        else
            raw("null");
    }
};

class StreamSink
{
public:
    HANDLE file = INVALID_HANDLE_VALUE;
    char *buf = nullptr;
    std::size_t cap = 0;
    std::size_t pos = 0;
    std::uint64_t bytes_written = 0;
    std::uint32_t crc_state = 0xFFFFFFFFu;
    StopCheckFn is_stopped = nullptr;

    StreamSink(HANDLE f, char *b, std::size_t c, StopCheckFn s) noexcept
        : file(f), buf(b), cap(c), is_stopped(s)
    {
    }

    bool stopped_now() const noexcept
    {
        return (is_stopped != nullptr && is_stopped()) || g_detached.load(std::memory_order_acquire);
    }

    TraceWriteResult flush() noexcept
    {
        if (pos == 0)
            return TraceWriteResult::Ok;
        std::size_t offset = 0;
        while (offset < pos)
        {
            // 2027-01-02（Note 3）：每块 WriteFile 前检查停止标志，中止时绝不继续写或删除文件。
            if (stopped_now())
                return TraceWriteResult::Stopped;
            const DWORD chunk = static_cast<DWORD>(pos - offset);
            DWORD written = 0;
            if (!WriteFile(file, buf + offset, chunk, &written, nullptr) || written == 0)
                return TraceWriteResult::WriteFailed;
            offset += static_cast<std::size_t>(written);
        }
        pos = 0;
        return TraceWriteResult::Ok;
    }

    TraceWriteResult write(const char *data, std::size_t len) noexcept
    {
        std::size_t offset = 0;
        while (offset < len)
        {
            if (stopped_now())
                return TraceWriteResult::Stopped;
            if (pos == cap)
            {
                const TraceWriteResult r = flush();
                if (r != TraceWriteResult::Ok)
                    return r;
            }
            const std::size_t take = std::min(len - offset, cap - pos);
            std::memcpy(buf + pos, data + offset, take);
            crc_state = crc32_update(crc_state, data + offset, take);
            pos += take;
            bytes_written += static_cast<std::uint64_t>(take);
            offset += take;
        }
        return TraceWriteResult::Ok;
    }
};

const char *api_name(EventApi api) noexcept
{
    switch (api)
    {
    case EventApi::DrawIndexed: return "DrawIndexed";
    case EventApi::Draw: return "Draw";
    case EventApi::DrawIndexedInstanced: return "DrawIndexedInstanced";
    case EventApi::DrawInstanced: return "DrawInstanced";
    case EventApi::DrawIndexedInstancedIndirect: return "DrawIndexedInstancedIndirect";
    case EventApi::DrawInstancedIndirect: return "DrawInstancedIndirect";
    case EventApi::Dispatch: return "Dispatch";
    case EventApi::DispatchIndirect: return "DispatchIndirect";
    case EventApi::ClearRTV: return "ClearRTV";
    case EventApi::ClearDSV: return "ClearDSV";
    case EventApi::ClearUAVUint: return "ClearUAVUint";
    case EventApi::ClearUAVFloat: return "ClearUAVFloat";
    case EventApi::CopyResource: return "CopyResource";
    case EventApi::CopySubresourceRegion: return "CopySubresourceRegion";
    case EventApi::ResolveSubresource: return "ResolveSubresource";
    case EventApi::ExecuteCommandList: return "ExecuteCommandList";
    }
    return "Unknown";
}

void write_tex_record(LineBuf &lb, const Tex2DDescRecord &t) noexcept
{
    if (!t.valid)
    {
        lb.raw("null");
        return;
    }
    lb.ch('{');
    lb.key("res_id");
    lb.hex64_str(t.res_id);
    lb.ch(',');
    lb.key("view_id");
    lb.hex64_str(t.view_id);
    lb.ch(',');
    lb.key("view_fmt");
    lb.u64(static_cast<std::uint64_t>(t.view_format));
    lb.ch(',');
    lb.key("tex_fmt");
    lb.u64(static_cast<std::uint64_t>(t.tex_format));
    lb.ch(',');
    lb.key("w");
    lb.u64(t.width);
    lb.ch(',');
    lb.key("h");
    lb.u64(t.height);
    lb.ch(',');
    lb.key("mips");
    lb.u64(t.mip_levels);
    lb.ch(',');
    lb.key("array");
    lb.u64(t.array_size);
    lb.ch(',');
    lb.key("samples");
    lb.u64(t.sample_count);
    lb.ch(',');
    lb.key("bind_flags");
    lb.u64(t.bind_flags);
    lb.ch(',');
    lb.key("dsv_ro_depth");
    lb.boolean(t.dsv_read_only_depth);
    lb.ch(',');
    lb.key("dsv_ro_stencil");
    lb.boolean(t.dsv_read_only_stencil);
    lb.ch('}');
}

void write_slot_array(LineBuf &lb, const Tex2DDescRecord *arr, std::uint32_t count) noexcept
{
    lb.ch('[');
    bool first = true;
    for (std::uint32_t i = 0; i < count; ++i)
    {
        if (!arr[i].valid)
            continue;
        if (!first)
            lb.ch(',');
        first = false;
        lb.ch('{');
        lb.key("slot");
        lb.u64(i);
        lb.ch(',');
        lb.key("tex");
        write_tex_record(lb, arr[i]);
        lb.ch('}');
    }
    lb.ch(']');
}

void write_shader_obj(LineBuf &lb,
                      std::uint64_t ptr,
                      std::uint64_t hash,
                      std::size_t size,
                      bool include_outline,
                      bool is_outline_vs) noexcept
{
    if (ptr == 0)
    {
        lb.raw("null");
        return;
    }
    lb.ch('{');
    lb.key("ptr");
    lb.hex64_str(ptr);
    lb.ch(',');
    lb.key("hash");
    lb.hex64_str(hash);
    lb.ch(',');
    lb.key("size");
    lb.u64(static_cast<std::uint64_t>(size));
    if (include_outline)
    {
        lb.ch(',');
        lb.key("is_outline_vs");
        lb.boolean(is_outline_vs);
    }
    lb.ch('}');
}

void write_stencil_op(LineBuf &lb, const D3D11_DEPTH_STENCILOP_DESC &op) noexcept
{
    lb.ch('{');
    lb.key("fail");
    lb.u64(static_cast<std::uint64_t>(op.StencilFailOp));
    lb.ch(',');
    lb.key("depth_fail");
    lb.u64(static_cast<std::uint64_t>(op.StencilDepthFailOp));
    lb.ch(',');
    lb.key("pass");
    lb.u64(static_cast<std::uint64_t>(op.StencilPassOp));
    lb.ch(',');
    lb.key("func");
    lb.u64(static_cast<std::uint64_t>(op.StencilFunc));
    lb.ch('}');
}

bool tex_matches_id(const Tex2DDescRecord &t, std::uint64_t target_id) noexcept
{
    return target_id != 0 && t.valid && t.res_id == target_id;
}

bool is_draw_api(EventApi api) noexcept
{
    return api == EventApi::DrawIndexed || api == EventApi::Draw ||
           api == EventApi::DrawIndexedInstanced || api == EventApi::DrawInstanced ||
           api == EventApi::DrawIndexedInstancedIndirect || api == EventApi::DrawInstancedIndirect;
}

bool is_dispatch_api(EventApi api) noexcept
{
    return api == EventApi::Dispatch || api == EventApi::DispatchIndirect;
}

bool is_clear_api(EventApi api) noexcept
{
    return api == EventApi::ClearRTV || api == EventApi::ClearDSV ||
           api == EventApi::ClearUAVUint || api == EventApi::ClearUAVFloat;
}

bool is_copy_api(EventApi api) noexcept
{
    return api == EventApi::CopyResource || api == EventApi::CopySubresourceRegion ||
           api == EventApi::ResolveSubresource;
}

struct TargetFlags
{
    bool touches_color = false;
    bool touches_depth = false;
    bool touches_motion = false;
    bool touches_output = false;
    bool reads_color = false;
    bool reads_depth = false;
    bool reads_motion = false;
    bool touches_transparency = false;
    bool touches_aux_t7 = false;
    bool reads_transparency = false;
    bool reads_aux_t7 = false;
};

TargetFlags compute_target_flags(const TraceEvent &ev, const TargetResources &tgt) noexcept
{
    TargetFlags f {};
    auto check_write = [&](const Tex2DDescRecord &t)
    {
        if (tex_matches_id(t, tgt.color_id))
            f.touches_color = true;
        if (tex_matches_id(t, tgt.depth_id))
            f.touches_depth = true;
        if (tex_matches_id(t, tgt.motion_id))
            f.touches_motion = true;
        if (tex_matches_id(t, tgt.transparency_id))
            f.touches_transparency = true;
        if (tex_matches_id(t, tgt.aux_t7_id))
            f.touches_aux_t7 = true;
        if (tex_matches_id(t, tgt.output_id))
            f.touches_output = true;
    };
    auto check_read = [&](const Tex2DDescRecord &t)
    {
        if (tex_matches_id(t, tgt.color_id))
            f.reads_color = true;
        if (tex_matches_id(t, tgt.depth_id))
            f.reads_depth = true;
        if (tex_matches_id(t, tgt.motion_id))
            f.reads_motion = true;
        if (tex_matches_id(t, tgt.transparency_id))
            f.reads_transparency = true;
        if (tex_matches_id(t, tgt.aux_t7_id))
            f.reads_aux_t7 = true;
    };
    if (is_draw_api(ev.api))
    {
        for (std::uint32_t i = 0; i < kMaxRtvSlots; ++i)
            check_write(ev.rtvs[i]);
        check_write(ev.dsv);
        for (std::uint32_t i = 0; i < kMaxUavSlots; ++i)
            check_write(ev.om_uavs[i]);
        for (std::uint32_t i = 0; i < kMaxSrvSlots; ++i)
            check_read(ev.ps_srvs[i]);
    }
    else if (is_dispatch_api(ev.api))
    {
        for (std::uint32_t i = 0; i < kMaxUavSlots; ++i)
            check_write(ev.cs_uavs[i]);
        for (std::uint32_t i = 0; i < kMaxSrvSlots; ++i)
            check_read(ev.cs_srvs[i]);
    }
    else if (is_clear_api(ev.api))
    {
        check_write(ev.clear_target);
    }
    else if (is_copy_api(ev.api))
    {
        check_write(ev.copy_dst);
        check_read(ev.copy_src);
    }
    // 2027-01-02（Note 2）：被名牌分流重定向到 OverlayRT 的 draw 并未写入 color_tex，
    // 不得标记 touches_color=true，以免误归因。
    if (ev.redirected_to_overlay)
        f.touches_color = false;
    return f;
}

void format_header_line(LineBuf &lb, const TraceCapture &trace, const TargetResources &tgt) noexcept
{
    // 2027-01-02（MAJOR-1 修复）：全部使用编译期字面量直写固定行缓冲，零 std::string 堆分配。
    const TraceStatsSnapshot &s = trace.stats();
    constexpr const char *kWindowNote =
        "4K DLAA (render==display)下，帧 F 的 post-upscale 绘制落在 [after_upscale_submit(F), claim(F+1)) 窗口内；"
        "且帧 F+1 触发 try_fb_upscale_draw 的末尾绘制会被记录为最后一条 Draw*（实际被桥替换为 ffx::dispatch）。";
    constexpr const char *kEpochNote = "diagnostic_only_may_be_zero_without_present_hook";
    constexpr const char *kLimits[] = {
        "om_uav_and_cs_uav_slots_0_to_7_only",
        "ps_srv_and_cs_srv_slots_0_to_15_only",
        "draw_auto_not_hooked",
        "deferred_context_inner_draws_not_hooked_only_execute_command_list",
        "mip_levels_gt_1_uses_mip0_dimensions",
        "device1_to_5_create_vs_cs_not_hooked_may_miss_hash_or_outline_flag",
    };

    lb.raw("{\"record_type\":\"header\",\"schema\":\"research_capture.frame_trace.v1\",");
    lb.key("render_w");
    lb.u64(trace.render_w());
    lb.ch(',');
    lb.key("render_h");
    lb.u64(trace.render_h());
    lb.ch(',');
    lb.key("display_w");
    lb.u64(tgt.display_w);
    lb.ch(',');
    lb.key("display_h");
    lb.u64(tgt.display_h);
    lb.ch(',');
    lb.key("capture_trigger_draw_present");
    lb.boolean(tgt.capture_trigger_draw_present);
    lb.ch(',');
    lb.key("anchor_present_epoch");
    lb.u64(trace.anchor_present_epoch());
    lb.ch(',');
    lb.key("present_epoch_note");
    lb.str_raw(kEpochNote);
    lb.ch(',');
    lb.key("anchor_identity");
    lb.ch('{');
    lb.key("match");
    lb.u64(trace.anchor_match_inst());
    lb.ch(',');
    lb.key("generation");
    lb.u64(trace.anchor_generation());
    lb.ch(',');
    lb.key("instance");
    lb.u64(trace.anchor_instance());
    lb.raw("},");
    lb.key("target_resources");
    lb.ch('{');
    lb.key("color_id");
    lb.hex64_str(tgt.color_id);
    lb.ch(',');
    lb.key("depth_id");
    lb.hex64_str(tgt.depth_id);
    lb.ch(',');
    lb.key("motion_id");
    lb.hex64_str(tgt.motion_id);
    lb.ch(',');
    lb.key("transparency_id");
    lb.hex64_str(tgt.transparency_id);
    lb.ch(',');
    lb.key("aux_t7_id");
    lb.hex64_str(tgt.aux_t7_id);
    lb.ch(',');
    lb.key("output_id");
    lb.hex64_str(tgt.output_id);
    lb.raw("},");
    lb.key("total_events_seen");
    lb.u64(s.total_events_seen);
    lb.ch(',');
    lb.key("recorded_events");
    lb.u64(s.recorded_events);
    lb.ch(',');
    lb.key("filtered_events");
    lb.u64(s.filtered_events);
    lb.ch(',');
    lb.key("dropped_events");
    lb.u64(s.dropped_events);
    lb.ch(',');
    lb.key("deferred_cmd_lists");
    lb.u64(s.deferred_cmd_lists);
    lb.ch(',');
    lb.key("capture_truncated");
    lb.boolean(s.capture_truncated);
    lb.ch(',');
    lb.key("oom_aborted_alloc");
    lb.boolean(s.oom_aborted_alloc);
    lb.ch(',');
    lb.key("window_note");
    lb.str_raw(kWindowNote);
    lb.ch(',');
    lb.key("coverage_limits");
    lb.ch('[');
    for (std::size_t i = 0; i < std::size(kLimits); ++i)
    {
        if (i != 0)
            lb.ch(',');
        lb.str_raw(kLimits[i]);
    }
    lb.raw("]}\n");
}

void format_event_line(LineBuf &lb, const TraceEvent &ev, const TargetResources &tgt) noexcept
{
    const TargetFlags tf = compute_target_flags(ev, tgt);
    lb.raw("{\"record_type\":\"event\",");
    lb.key("seq");
    lb.u64(ev.seq);
    lb.ch(',');
    lb.key("present_epoch");
    lb.u64(ev.present_epoch);
    lb.ch(',');
    lb.key("api");
    lb.str_raw(api_name(ev.api));
    lb.ch(',');
    lb.key("redirected_to_overlay");
    lb.boolean(ev.redirected_to_overlay);
    lb.ch(',');
    lb.key("pre_redirect_target");
    lb.boolean(ev.pre_redirect_target);
    lb.ch(',');
    lb.key("touches_color");
    lb.boolean(tf.touches_color);
    lb.ch(',');
    lb.key("touches_depth");
    lb.boolean(tf.touches_depth);
    lb.ch(',');
    lb.key("touches_motion");
    lb.boolean(tf.touches_motion);
    lb.ch(',');
    lb.key("touches_output");
    lb.boolean(tf.touches_output);
    lb.ch(',');
    lb.key("reads_color");
    lb.boolean(tf.reads_color);
    lb.ch(',');
    lb.key("reads_depth");
    lb.boolean(tf.reads_depth);
    lb.ch(',');
    lb.key("reads_motion");
    lb.boolean(tf.reads_motion);
    lb.ch(',');
    lb.key("touches_transparency");
    lb.boolean(tf.touches_transparency);
    lb.ch(',');
    lb.key("touches_aux_t7");
    lb.boolean(tf.touches_aux_t7);
    lb.ch(',');
    lb.key("reads_transparency");
    lb.boolean(tf.reads_transparency);
    lb.ch(',');
    lb.key("reads_aux_t7");
    lb.boolean(tf.reads_aux_t7);

    if (is_draw_api(ev.api))
    {
        lb.ch(',');
        lb.key("count");
        lb.u64(ev.arg0);
        lb.ch(',');
        lb.key("instance_count");
        lb.u64(ev.arg1);
        lb.ch(',');
        lb.key("start_loc");
        lb.u64(ev.arg2);
        lb.ch(',');
        lb.key("base_vertex");
        lb.i64(ev.base_vertex);
        lb.ch(',');
        lb.key("start_instance");
        lb.u64(ev.arg3);
        lb.ch(',');
        lb.key("indirect_offset");
        lb.u64(ev.indirect_offset);
        lb.ch(',');
        lb.key("topology");
        lb.u64(static_cast<std::uint64_t>(ev.topology));
        lb.ch(',');
        lb.key("vs");
        write_shader_obj(lb, ev.vs_ptr, ev.vs_hash, ev.vs_size, true, ev.is_outline_vs);
        lb.ch(',');
        lb.key("ps");
        write_shader_obj(lb, ev.ps_ptr, ev.ps_hash, ev.ps_size, false, false);
        lb.ch(',');
        lb.key("rtvs");
        write_slot_array(lb, ev.rtvs, kMaxRtvSlots);
        lb.ch(',');
        lb.key("dsv");
        write_tex_record(lb, ev.dsv);
        lb.ch(',');
        lb.key("om_uavs");
        write_slot_array(lb, ev.om_uavs, kMaxUavSlots);
        lb.ch(',');
        lb.key("ps_srvs");
        write_slot_array(lb, ev.ps_srvs, kMaxSrvSlots);
        lb.ch(',');
        lb.key("blend");
        lb.ch('{');
        lb.key("is_default");
        lb.boolean(ev.is_default_blend);
        lb.ch(',');
        lb.key("alpha_to_coverage");
        lb.boolean(ev.alpha_to_coverage);
        lb.ch(',');
        lb.key("independent_blend");
        lb.boolean(ev.independent_blend);
        lb.ch(',');
        lb.key("sample_mask");
        lb.u64(ev.sample_mask);
        lb.ch(',');
        lb.key("blend_factor");
        lb.ch('[');
        for (int i = 0; i < 4; ++i)
        {
            if (i != 0)
                lb.ch(',');
            lb.flt(ev.blend_factor[i]);
        }
        lb.raw("],");
        lb.key("rts");
        lb.ch('[');
        bool first_rt = true;
        for (std::uint32_t i = 0; i < kMaxRtvSlots; ++i)
        {
            if (!ev.rtvs[i].valid)
                continue;
            if (!first_rt)
                lb.ch(',');
            first_rt = false;
            const BlendRtRecord &br = ev.blend_rts[i];
            lb.ch('{');
            lb.key("slot");
            lb.u64(i);
            lb.ch(',');
            lb.key("blend_enable");
            lb.boolean(br.blend_enable);
            lb.ch(',');
            lb.key("src_blend");
            lb.u64(static_cast<std::uint64_t>(br.src_blend));
            lb.ch(',');
            lb.key("dest_blend");
            lb.u64(static_cast<std::uint64_t>(br.dest_blend));
            lb.ch(',');
            lb.key("blend_op");
            lb.u64(static_cast<std::uint64_t>(br.blend_op));
            lb.ch(',');
            lb.key("src_blend_alpha");
            lb.u64(static_cast<std::uint64_t>(br.src_blend_alpha));
            lb.ch(',');
            lb.key("dest_blend_alpha");
            lb.u64(static_cast<std::uint64_t>(br.dest_blend_alpha));
            lb.ch(',');
            lb.key("blend_op_alpha");
            lb.u64(static_cast<std::uint64_t>(br.blend_op_alpha));
            lb.ch(',');
            lb.key("write_mask");
            lb.u64(br.write_mask);
            lb.ch('}');
        }
        lb.raw("]}");
        lb.ch(',');
        lb.key("dss");
        lb.ch('{');
        lb.key("is_default");
        lb.boolean(ev.is_default_dss);
        lb.ch(',');
        lb.key("depth_enable");
        lb.boolean(ev.depth_enable);
        lb.ch(',');
        lb.key("depth_write_mask");
        lb.str_raw(ev.depth_write_mask_all ? "ALL" : "ZERO");
        lb.ch(',');
        lb.key("depth_func");
        lb.u64(static_cast<std::uint64_t>(ev.depth_func));
        lb.ch(',');
        lb.key("stencil_enable");
        lb.boolean(ev.stencil_enable);
        lb.ch(',');
        lb.key("stencil_read_mask");
        lb.u64(ev.stencil_read_mask);
        lb.ch(',');
        lb.key("stencil_write_mask");
        lb.u64(ev.stencil_write_mask);
        lb.ch(',');
        lb.key("stencil_ref");
        lb.u64(ev.stencil_ref);
        lb.ch(',');
        lb.key("front");
        write_stencil_op(lb, ev.front_face);
        lb.ch(',');
        lb.key("back");
        write_stencil_op(lb, ev.back_face);
        lb.ch('}');
        lb.ch(',');
        lb.key("rs");
        lb.ch('{');
        lb.key("is_default");
        lb.boolean(ev.is_default_rs);
        lb.ch(',');
        lb.key("fill_mode");
        lb.u64(static_cast<std::uint64_t>(ev.fill_mode));
        lb.ch(',');
        lb.key("cull_mode");
        lb.u64(static_cast<std::uint64_t>(ev.cull_mode));
        lb.ch(',');
        lb.key("front_ccw");
        lb.boolean(ev.front_ccw);
        lb.ch(',');
        lb.key("depth_bias");
        lb.i64(ev.depth_bias);
        lb.ch(',');
        lb.key("depth_bias_clamp");
        lb.flt(ev.depth_bias_clamp);
        lb.ch(',');
        lb.key("slope_scaled_depth_bias");
        lb.flt(ev.slope_scaled_depth_bias);
        lb.ch(',');
        lb.key("depth_clip_enable");
        lb.boolean(ev.depth_clip_enable);
        lb.ch(',');
        lb.key("scissor_enable");
        lb.boolean(ev.scissor_enable);
        lb.ch('}');
        lb.ch(',');
        lb.key("viewport");
        if (!ev.has_viewport)
        {
            lb.raw("null");
        }
        else
        {
            lb.ch('{');
            lb.key("x");
            lb.flt(ev.viewport.TopLeftX);
            lb.ch(',');
            lb.key("y");
            lb.flt(ev.viewport.TopLeftY);
            lb.ch(',');
            lb.key("w");
            lb.flt(ev.viewport.Width);
            lb.ch(',');
            lb.key("h");
            lb.flt(ev.viewport.Height);
            lb.ch(',');
            lb.key("min_z");
            lb.flt(ev.viewport.MinDepth);
            lb.ch(',');
            lb.key("max_z");
            lb.flt(ev.viewport.MaxDepth);
            lb.ch('}');
        }
    }
    else if (is_dispatch_api(ev.api))
    {
        lb.ch(',');
        lb.key("group_x");
        lb.u64(ev.arg0);
        lb.ch(',');
        lb.key("group_y");
        lb.u64(ev.arg1);
        lb.ch(',');
        lb.key("group_z");
        lb.u64(ev.arg2);
        lb.ch(',');
        lb.key("indirect_offset");
        lb.u64(ev.indirect_offset);
        lb.ch(',');
        lb.key("cs");
        write_shader_obj(lb, ev.cs_ptr, ev.cs_hash, ev.cs_size, false, false);
        lb.ch(',');
        lb.key("cs_uavs");
        write_slot_array(lb, ev.cs_uavs, kMaxUavSlots);
        lb.ch(',');
        lb.key("cs_srvs");
        write_slot_array(lb, ev.cs_srvs, kMaxSrvSlots);
    }
    else if (is_clear_api(ev.api))
    {
        lb.ch(',');
        lb.key("target");
        write_tex_record(lb, ev.clear_target);
        if (ev.api == EventApi::ClearRTV)
        {
            lb.ch(',');
            lb.key("clear_color");
            lb.ch('[');
            for (int i = 0; i < 4; ++i)
            {
                if (i != 0)
                    lb.ch(',');
                lb.flt(ev.clear_color[i]);
            }
            lb.ch(']');
        }
        else if (ev.api == EventApi::ClearDSV)
        {
            lb.ch(',');
            lb.key("clear_flags");
            lb.u64(ev.arg0);
            lb.ch(',');
            lb.key("depth");
            lb.flt(ev.clear_depth);
            lb.ch(',');
            lb.key("stencil");
            lb.u64(ev.clear_stencil);
        }
        else if (ev.api == EventApi::ClearUAVUint)
        {
            lb.ch(',');
            lb.key("uav_clear_uint");
            lb.ch('[');
            for (int i = 0; i < 4; ++i)
            {
                if (i != 0)
                    lb.ch(',');
                lb.u64(ev.clear_uav_uint[i]);
            }
            lb.ch(']');
        }
        else
        {
            lb.ch(',');
            lb.key("uav_clear_float");
            lb.ch('[');
            for (int i = 0; i < 4; ++i)
            {
                if (i != 0)
                    lb.ch(',');
                lb.flt(ev.clear_uav_float[i]);
            }
            lb.ch(']');
        }
    }
    else if (is_copy_api(ev.api))
    {
        lb.ch(',');
        lb.key("dst");
        write_tex_record(lb, ev.copy_dst);
        lb.ch(',');
        lb.key("src");
        write_tex_record(lb, ev.copy_src);
        lb.ch(',');
        lb.key("dst_subresource");
        lb.u64(ev.arg0);
        lb.ch(',');
        lb.key("src_subresource");
        lb.u64(ev.arg1);
        if (ev.api == EventApi::CopySubresourceRegion)
        {
            lb.ch(',');
            lb.key("dst_x");
            lb.u64(ev.dst_x);
            lb.ch(',');
            lb.key("dst_y");
            lb.u64(ev.dst_y);
            lb.ch(',');
            lb.key("dst_z");
            lb.u64(ev.dst_z);
            lb.ch(',');
            lb.key("src_box");
            if (!ev.has_src_box)
            {
                lb.raw("null");
            }
            else
            {
                lb.ch('{');
                lb.key("left");
                lb.u64(ev.src_box.left);
                lb.ch(',');
                lb.key("top");
                lb.u64(ev.src_box.top);
                lb.ch(',');
                lb.key("front");
                lb.u64(ev.src_box.front);
                lb.ch(',');
                lb.key("right");
                lb.u64(ev.src_box.right);
                lb.ch(',');
                lb.key("bottom");
                lb.u64(ev.src_box.bottom);
                lb.ch(',');
                lb.key("back");
                lb.u64(ev.src_box.back);
                lb.ch('}');
            }
        }
        else if (ev.api == EventApi::ResolveSubresource)
        {
            lb.ch(',');
            lb.key("resolve_format");
            lb.u64(static_cast<std::uint64_t>(ev.resolve_format));
        }
    }
    else if (ev.api == EventApi::ExecuteCommandList)
    {
        lb.ch(',');
        lb.key("command_list_ptr");
        lb.hex64_str(ev.command_list_ptr);
        lb.ch(',');
        lb.key("restore_context_state");
        lb.u64(ev.restore_context_state);
    }
    lb.raw("}\n");
}

} // namespace

// ---------------------------------------------------------------------------
// TraceCapture
// ---------------------------------------------------------------------------

TraceCapture::TraceCapture(TraceCapture &&other) noexcept
{
    *this = std::move(other);
}

TraceCapture &TraceCapture::operator=(TraceCapture &&other) noexcept
{
    if (this == &other)
        return *this;
    reset();
    for (std::size_t i = 0; i < kMaxChunks; ++i)
    {
        chunks_[i] = other.chunks_[i];
        other.chunks_[i] = nullptr;
    }
    chunk_count_ = other.chunk_count_;
    event_count_ = other.event_count_;
    max_events_ = other.max_events_;
    render_w_ = other.render_w_;
    render_h_ = other.render_h_;
    anchor_present_epoch_ = other.anchor_present_epoch_;
    anchor_match_inst_ = other.anchor_match_inst_;
    anchor_generation_ = other.anchor_generation_;
    anchor_instance_ = other.anchor_instance_;
    stats_ = other.stats_;

    other.chunk_count_ = 0;
    other.event_count_ = 0;
    other.max_events_ = kMaxTraceEvents;
    other.render_w_ = 0;
    other.render_h_ = 0;
    other.anchor_present_epoch_ = 0;
    other.anchor_match_inst_ = 0;
    other.anchor_generation_ = 0;
    other.anchor_instance_ = 0;
    other.stats_ = TraceStatsSnapshot {};
    return *this;
}

TraceCapture::~TraceCapture() noexcept
{
    reset();
}

void TraceCapture::reset() noexcept
{
    const bool detached = g_detached.load(std::memory_order_acquire);
    for (std::size_t i = 0; i < kMaxChunks; ++i)
    {
        if (chunks_[i] != nullptr && !detached)
            delete[] chunks_[i];
        chunks_[i] = nullptr;
    }
    chunk_count_ = 0;
    event_count_ = 0;
    max_events_ = kMaxTraceEvents;
    render_w_ = 0;
    render_h_ = 0;
    anchor_present_epoch_ = 0;
    anchor_match_inst_ = 0;
    anchor_generation_ = 0;
    anchor_instance_ = 0;
    stats_ = TraceStatsSnapshot {};
}

bool TraceCapture::init_first_chunk(std::uint32_t render_w,
                                    std::uint32_t render_h,
                                    std::uint64_t anchor_present_epoch,
                                    std::uint64_t anchor_match_inst,
                                    std::uint64_t anchor_generation,
                                    std::uint64_t anchor_instance,
                                    std::size_t max_events) noexcept
{
    reset();
    TraceEvent *first = new (std::nothrow) TraceEvent[kChunkEvents];
    if (first == nullptr)
        return false;
    chunks_[0] = first;
    chunk_count_ = 1;
    event_count_ = 0;
    max_events_ = std::min(max_events, kMaxTraceEvents);
    render_w_ = render_w;
    render_h_ = render_h;
    anchor_present_epoch_ = anchor_present_epoch;
    anchor_match_inst_ = anchor_match_inst;
    anchor_generation_ = anchor_generation;
    anchor_instance_ = anchor_instance;
    return true;
}

bool TraceCapture::append(const TraceEvent &ev) noexcept
{
    if (event_count_ >= max_events_ || event_count_ >= kMaxTraceEvents)
    {
        stats_.capture_truncated = true;
        ++stats_.dropped_events;
        return false;
    }
    const std::size_t chunk_idx = event_count_ / kChunkEvents;
    const std::size_t slot_idx = event_count_ % kChunkEvents;
    if (chunk_idx >= kMaxChunks)
    {
        stats_.capture_truncated = true;
        ++stats_.dropped_events;
        return false;
    }
    if (chunks_[chunk_idx] == nullptr)
    {
        // Release 未开 /EHsc，必须使用 nothrow 分配并在 OOM 时置截断标志而非 terminate。
        TraceEvent *mem = new (std::nothrow) TraceEvent[kChunkEvents];
        if (mem == nullptr)
        {
            stats_.capture_truncated = true;
            stats_.oom_aborted_alloc = true;
            ++stats_.dropped_events;
            return false;
        }
        chunks_[chunk_idx] = mem;
        if (chunk_idx + 1 > chunk_count_)
            chunk_count_ = chunk_idx + 1;
    }
    chunks_[chunk_idx][slot_idx] = ev;
    ++event_count_;
    ++stats_.recorded_events;
    return true;
}

std::size_t TraceCapture::size() const noexcept
{
    return event_count_;
}

const TraceEvent *TraceCapture::event_at(std::size_t index) const noexcept
{
    if (index >= event_count_)
        return nullptr;
    const std::size_t chunk_idx = index / kChunkEvents;
    const std::size_t slot_idx = index % kChunkEvents;
    if (chunk_idx >= kMaxChunks || chunks_[chunk_idx] == nullptr)
        return nullptr;
    return &chunks_[chunk_idx][slot_idx];
}

// ---------------------------------------------------------------------------
// DepthCopyList
// ---------------------------------------------------------------------------

DepthCopyList::DepthCopyList(DepthCopyList &&other) noexcept
{
    *this = std::move(other);
}

DepthCopyList &DepthCopyList::operator=(DepthCopyList &&other) noexcept
{
    if (this == &other)
        return *this;
    clear_unless_detached();
    for (std::size_t i = 0; i < kMaxDepthCopySources; ++i)
    {
        entries_[i] = other.entries_[i];
        other.entries_[i] = DepthCopySource {};
    }
    count_ = other.count_;
    truncated_ = other.truncated_;
    other.count_ = 0;
    other.truncated_ = false;
    return *this;
}

DepthCopyList::~DepthCopyList() noexcept
{
    clear_unless_detached();
}

void DepthCopyList::swap(DepthCopyList &other) noexcept
{
    if (this == &other)
        return;
    for (std::size_t i = 0; i < kMaxDepthCopySources; ++i)
        std::swap(entries_[i], other.entries_[i]);
    std::swap(count_, other.count_);
    std::swap(truncated_, other.truncated_);
}

void DepthCopyList::clear_unless_detached() noexcept
{
    // DETACH 后严禁晚调 COM Release，防止退出阶段跳进已卸载驱动。
    const bool detached = is_detached();
    for (std::size_t i = 0; i < kMaxDepthCopySources; ++i)
    {
        if (!detached)
        {
            if (entries_[i].dst != nullptr)
                entries_[i].dst->Release();
            if (entries_[i].src != nullptr)
                entries_[i].src->Release();
        }
        entries_[i] = DepthCopySource {};
    }
    count_ = 0;
    truncated_ = false;
}

ID3D11Texture2D *DepthCopyList::find_src_for_dst(std::uint64_t dst_res_id) const noexcept
{
    if (dst_res_id == 0)
        return nullptr;
    for (std::size_t i = 0; i < count_; ++i)
    {
        if (entries_[i].dst != nullptr &&
            reinterpret_cast<std::uint64_t>(entries_[i].dst) == dst_res_id)
        {
            return entries_[i].src;
        }
    }
    return nullptr;
}

bool DepthCopyList::record_locked(ID3D11Texture2D *dst_tex,
                                  ID3D11Texture2D *src_tex,
                                  ID3D11Texture2D **out_evicted_src) noexcept
{
    if (out_evicted_src != nullptr)
        *out_evicted_src = nullptr;
    if (dst_tex == nullptr || src_tex == nullptr)
        return false;
    // 先查已有 dst，保证表满时仍可原位刷新最新 src 而不误置 truncated_。
    for (std::size_t i = 0; i < count_; ++i)
    {
        if (entries_[i].dst == dst_tex)
        {
            if (entries_[i].src == src_tex)
                return true;
            // 先 AddRef 新 src 再换出旧 src，确保同指针别名或锁外释放期间引用有效。
            src_tex->AddRef();
            if (out_evicted_src != nullptr)
                *out_evicted_src = entries_[i].src;
            entries_[i].src = src_tex;
            return true;
        }
    }
    if (count_ >= kMaxDepthCopySources)
    {
        truncated_ = true;
        return false;
    }
    dst_tex->AddRef();
    src_tex->AddRef();
    entries_[count_].dst = dst_tex;
    entries_[count_].src = src_tex;
    ++count_;
    return true;
}

// ---------------------------------------------------------------------------
// 生命周期与配置 API
// ---------------------------------------------------------------------------

void configure(PsLookupFn ps_lookup,
               VsLookupFn vs_lookup,
               CsLookupFn cs_lookup,
               PresentEpochFn present_epoch_fn) noexcept
{
    g_ps_lookup.store(ps_lookup, std::memory_order_release);
    g_vs_lookup.store(vs_lookup, std::memory_order_release);
    g_cs_lookup.store(cs_lookup, std::memory_order_release);
    g_present_epoch_fn.store(present_epoch_fn, std::memory_order_release);
}

std::uint64_t query_present_epoch() noexcept
{
    return current_epoch();
}

bool is_recording() noexcept
{
    return g_recording.load(std::memory_order_relaxed);
}

bool is_detached() noexcept
{
    return g_detached.load(std::memory_order_acquire);
}

bool begin_frame(ID3D11DeviceContext *anchor_context,
                 DWORD anchor_thread_id,
                 std::uint32_t render_w,
                 std::uint32_t render_h,
                 std::uint64_t anchor_present_epoch,
                 std::uint64_t anchor_match_inst,
                 std::uint64_t anchor_generation,
                 std::uint64_t anchor_instance,
                 std::uint64_t *out_session_epoch) noexcept
{
    if (out_session_epoch != nullptr)
        *out_session_epoch = 0;
    if (g_detached.load(std::memory_order_acquire))
        return false;
    if (anchor_context == nullptr || anchor_thread_id == 0 || render_w == 0 || render_h == 0)
        return false;

    TraceState *st = trace_state_ptr();
    if (st == nullptr)
        return false;

    std::size_t limit = kMaxTraceEvents;
#if defined(RESEARCH_CAPTURE_TEST)
    limit = std::min(g_test_max_events.load(std::memory_order_acquire), kMaxTraceEvents);
#endif
    TraceCapture fresh;
    if (!fresh.init_first_chunk(render_w, render_h, anchor_present_epoch,
                                anchor_match_inst, anchor_generation, anchor_instance, limit))
    {
        return false;
    }

    DepthCopyList stale_copies;
    bool started = false;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        if (!g_detached.load(std::memory_order_acquire))
        {
            const std::uint64_t new_epoch = st->session_epoch + 1;
            st->session_epoch = new_epoch;
            st->anchor_thread_id = anchor_thread_id;
            st->next_seq = 1;
            st->active_capture = std::move(fresh);
            st->depth_copies.swap(stale_copies);
            g_session_epoch.store(new_epoch, std::memory_order_release);
            g_anchor_context.store(anchor_context, std::memory_order_release);
            g_anchor_thread_id.store(anchor_thread_id, std::memory_order_release);
            g_anchor_render_w.store(render_w, std::memory_order_release);
            g_anchor_render_h.store(render_h, std::memory_order_release);
            g_recording.store(true, std::memory_order_release);
            if (out_session_epoch != nullptr)
                *out_session_epoch = new_epoch;
            started = true;
        }
    }
    stale_copies.clear_unless_detached();
    return started;
}

TraceCapture finish_frame(DepthCopyList *out_depth_copies) noexcept
{
    g_recording.exchange(false, std::memory_order_acq_rel);
    if (g_detached.load(std::memory_order_acquire))
    {
        if (out_depth_copies != nullptr)
            out_depth_copies->clear_unless_detached();
        return TraceCapture {};
    }
    TraceState *st = trace_state_ptr();
    if (st == nullptr)
    {
        if (out_depth_copies != nullptr)
            out_depth_copies->clear_unless_detached();
        return TraceCapture {};
    }
    DepthCopyList captured_copies;
    TraceCapture captured;
    bool ok = false;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        if (!g_detached.load(std::memory_order_acquire))
        {
            st->anchor_thread_id = 0;
            g_anchor_context.store(nullptr, std::memory_order_release);
            g_anchor_thread_id.store(0, std::memory_order_release);
            g_anchor_render_w.store(0, std::memory_order_release);
            g_anchor_render_h.store(0, std::memory_order_release);
            captured = std::move(st->active_capture);
            st->depth_copies.swap(captured_copies);
            ok = true;
        }
    }
    if (out_depth_copies != nullptr)
    {
        if (ok)
            *out_depth_copies = std::move(captured_copies);
        else
            out_depth_copies->clear_unless_detached();
    }
    else
    {
        captured_copies.clear_unless_detached();
    }
    return captured;
}

void abort_frame(std::uint64_t expected_epoch) noexcept
{
    if (expected_epoch == 0)
        g_recording.exchange(false, std::memory_order_acq_rel);
    if (g_detached.load(std::memory_order_acquire))
        return;
    TraceState *st = trace_state_ptr();
    if (st == nullptr)
        return;
    DepthCopyList stale_copies;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        if (g_detached.load(std::memory_order_acquire))
            return;
        // 2027-01-02（MINOR-7）：指定 expected_epoch 时仅中止对应会话，避免误杀新会话录制。
        if (expected_epoch != 0 && st->session_epoch != expected_epoch)
            return;
        g_recording.store(false, std::memory_order_release);
        st->anchor_thread_id = 0;
        g_anchor_context.store(nullptr, std::memory_order_release);
        g_anchor_thread_id.store(0, std::memory_order_release);
        g_anchor_render_w.store(0, std::memory_order_release);
        g_anchor_render_h.store(0, std::memory_order_release);
        st->active_capture.reset();
        st->depth_copies.swap(stale_copies);
    }
    stale_copies.clear_unless_detached();
}

void detach_on_process_exit() noexcept
{
    // 2027-01-02（B2 修复）：零锁、零 join、零 COM 调用、零堆操作。
    g_recording.store(false, std::memory_order_release);
    g_detached.store(true, std::memory_order_release);
}

// ---------------------------------------------------------------------------
// 录制入口（全部 D3D11 只读查询与 shader lookup 回调均在 TraceState::mutex 锁外执行）
// ---------------------------------------------------------------------------

void record_draw(ID3D11DeviceContext *context,
                 EventApi api,
                 UINT arg0,
                 UINT arg1,
                 UINT arg2,
                 INT base_vertex,
                 UINT arg3,
                 UINT indirect_offset,
                 bool redirected_to_overlay) noexcept
{
    std::uint64_t local_epoch = 0;
    DWORD local_tid = 0;
    if (!fast_entry_allowed(context, local_epoch, local_tid))
        return;
    ReentryGuard guard;
    if (!guard.entered)
        return;

    const std::uint32_t render_w = g_anchor_render_w.load(std::memory_order_acquire);
    const std::uint32_t render_h = g_anchor_render_h.load(std::memory_order_acquire);
    TraceEvent ev {};
    ev.api = api;
    ev.present_epoch = current_epoch();
    ev.redirected_to_overlay = redirected_to_overlay;
    ev.pre_redirect_target = redirected_to_overlay;
    ev.arg0 = arg0;
    ev.arg1 = arg1;
    ev.arg2 = arg2;
    ev.base_vertex = base_vertex;
    ev.arg3 = arg3;
    ev.indirect_offset = indirect_offset;

    ID3D11RenderTargetView *raw_rtvs[kMaxRtvSlots] {};
    ID3D11DepthStencilView *raw_dsv = nullptr;
    context->OMGetRenderTargets(kMaxRtvSlots, raw_rtvs, &raw_dsv);

    // 2027-01-02：分开查询 OM UAV，避免 FL 11_0/11_1 Debug Layer 对合并查询的槽位限制报错。
    ID3D11UnorderedAccessView *raw_uavs[kMaxUavSlots] {};
    context->OMGetRenderTargetsAndUnorderedAccessViews(
        0, nullptr, nullptr, 0, kMaxUavSlots, raw_uavs);

    bool matched = false;
    for (std::uint32_t i = 0; i < kMaxRtvSlots; ++i)
    {
        if (raw_rtvs[i] != nullptr)
        {
            if (fill_tex2d_from_rtv(raw_rtvs[i], ev.rtvs[i]) &&
                matches_render_size(ev.rtvs[i], render_w, render_h))
            {
                matched = true;
            }
            safe_release(raw_rtvs[i]);
        }
    }
    if (raw_dsv != nullptr)
    {
        if (fill_tex2d_from_dsv(raw_dsv, ev.dsv) &&
            matches_render_size(ev.dsv, render_w, render_h))
        {
            matched = true;
        }
        safe_release(raw_dsv);
    }
    for (std::uint32_t i = 0; i < kMaxUavSlots; ++i)
    {
        if (raw_uavs[i] != nullptr)
        {
            if (fill_tex2d_from_uav(raw_uavs[i], ev.om_uavs[i]) &&
                matches_render_size(ev.om_uavs[i], render_w, render_h))
            {
                matched = true;
            }
            safe_release(raw_uavs[i]);
        }
    }

    if (g_detached.load(std::memory_order_acquire))
        return;
    if (!matched)
    {
        commit_filtered_event(local_epoch, local_tid);
        return;
    }

    context->IAGetPrimitiveTopology(&ev.topology);

    if (g_detached.load(std::memory_order_acquire))
        return;
    // 显式传 nullptr, nullptr，避免驱动返回并 AddRef ID3D11ClassInstance 造成泄漏。
    ID3D11VertexShader *raw_vs = nullptr;
    context->VSGetShader(&raw_vs, nullptr, nullptr);
    if (raw_vs != nullptr)
    {
        ev.vs_ptr = reinterpret_cast<std::uint64_t>(raw_vs);
        const VsLookupFn vs_fn = g_vs_lookup.load(std::memory_order_acquire);
        if (vs_fn != nullptr)
        {
            const ShaderLookupResult info = vs_fn(raw_vs);
            ev.vs_hash = info.hash;
            ev.vs_size = info.size;
            ev.is_outline_vs = info.is_outline_vs;
        }
        safe_release(raw_vs);
    }

    if (g_detached.load(std::memory_order_acquire))
        return;
    ID3D11PixelShader *raw_ps = nullptr;
    context->PSGetShader(&raw_ps, nullptr, nullptr);
    if (raw_ps != nullptr)
    {
        ev.ps_ptr = reinterpret_cast<std::uint64_t>(raw_ps);
        const PsLookupFn ps_fn = g_ps_lookup.load(std::memory_order_acquire);
        if (ps_fn != nullptr)
        {
            const ShaderLookupResult info = ps_fn(raw_ps);
            ev.ps_hash = info.hash;
            ev.ps_size = info.size;
        }
        safe_release(raw_ps);
    }

    if (g_detached.load(std::memory_order_acquire))
        return;
    ID3D11BlendState *raw_bs = nullptr;
    context->OMGetBlendState(&raw_bs, ev.blend_factor, &ev.sample_mask);
    if (raw_bs == nullptr)
    {
        fill_default_blend(ev);
    }
    else
    {
        D3D11_BLEND_DESC bd {};
        raw_bs->GetDesc(&bd);
        ev.is_default_blend = false;
        ev.alpha_to_coverage = bd.AlphaToCoverageEnable != FALSE;
        ev.independent_blend = bd.IndependentBlendEnable != FALSE;
        for (std::uint32_t i = 0; i < kMaxRtvSlots; ++i)
        {
            const std::uint32_t src_slot = ev.independent_blend ? i : 0u;
            const D3D11_RENDER_TARGET_BLEND_DESC &rb = bd.RenderTarget[src_slot];
            BlendRtRecord &out = ev.blend_rts[i];
            out.blend_enable = rb.BlendEnable != FALSE;
            out.src_blend = rb.SrcBlend;
            out.dest_blend = rb.DestBlend;
            out.blend_op = rb.BlendOp;
            out.src_blend_alpha = rb.SrcBlendAlpha;
            out.dest_blend_alpha = rb.DestBlendAlpha;
            out.blend_op_alpha = rb.BlendOpAlpha;
            out.write_mask = rb.RenderTargetWriteMask;
        }
        safe_release(raw_bs);
    }

    if (g_detached.load(std::memory_order_acquire))
        return;
    ID3D11DepthStencilState *raw_dss = nullptr;
    context->OMGetDepthStencilState(&raw_dss, &ev.stencil_ref);
    if (raw_dss == nullptr)
    {
        fill_default_dss(ev);
    }
    else
    {
        D3D11_DEPTH_STENCIL_DESC dsd {};
        raw_dss->GetDesc(&dsd);
        ev.is_default_dss = false;
        ev.depth_enable = dsd.DepthEnable != FALSE;
        ev.depth_write_mask_all = (dsd.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL);
        ev.depth_func = dsd.DepthFunc;
        ev.stencil_enable = dsd.StencilEnable != FALSE;
        ev.stencil_read_mask = dsd.StencilReadMask;
        ev.stencil_write_mask = dsd.StencilWriteMask;
        ev.front_face = dsd.FrontFace;
        ev.back_face = dsd.BackFace;
        safe_release(raw_dss);
    }

    if (g_detached.load(std::memory_order_acquire))
        return;
    ID3D11RasterizerState *raw_rs = nullptr;
    context->RSGetState(&raw_rs);
    if (raw_rs == nullptr)
    {
        fill_default_rs(ev);
    }
    else
    {
        D3D11_RASTERIZER_DESC rsd {};
        raw_rs->GetDesc(&rsd);
        ev.is_default_rs = false;
        ev.fill_mode = rsd.FillMode;
        ev.cull_mode = rsd.CullMode;
        ev.front_ccw = rsd.FrontCounterClockwise != FALSE;
        ev.depth_bias = rsd.DepthBias;
        ev.depth_bias_clamp = rsd.DepthBiasClamp;
        ev.slope_scaled_depth_bias = rsd.SlopeScaledDepthBias;
        ev.depth_clip_enable = rsd.DepthClipEnable != FALSE;
        ev.scissor_enable = rsd.ScissorEnable != FALSE;
        safe_release(raw_rs);
    }

    if (g_detached.load(std::memory_order_acquire))
        return;
    UINT vp_count = 1;
    context->RSGetViewports(&vp_count, &ev.viewport);
    ev.has_viewport = (vp_count != 0);
    if (!ev.has_viewport)
        ev.viewport = D3D11_VIEWPORT {};

    if (g_detached.load(std::memory_order_acquire))
        return;
    ID3D11ShaderResourceView *raw_srvs[kMaxSrvSlots] {};
    context->PSGetShaderResources(0, kMaxSrvSlots, raw_srvs);
    for (std::uint32_t i = 0; i < kMaxSrvSlots; ++i)
    {
        if (raw_srvs[i] != nullptr)
        {
            (void)fill_tex2d_from_srv(raw_srvs[i], ev.ps_srvs[i]);
            safe_release(raw_srvs[i]);
        }
    }

    commit_recorded_event(ev, local_epoch, local_tid);
}

void record_dispatch(ID3D11DeviceContext *context,
                     EventApi api,
                     UINT group_x,
                     UINT group_y,
                     UINT group_z,
                     UINT indirect_offset) noexcept
{
    std::uint64_t local_epoch = 0;
    DWORD local_tid = 0;
    if (!fast_entry_allowed(context, local_epoch, local_tid))
        return;
    ReentryGuard guard;
    if (!guard.entered)
        return;

    const std::uint32_t render_w = g_anchor_render_w.load(std::memory_order_acquire);
    const std::uint32_t render_h = g_anchor_render_h.load(std::memory_order_acquire);
    TraceEvent ev {};
    ev.api = api;
    ev.present_epoch = current_epoch();
    ev.arg0 = group_x;
    ev.arg1 = group_y;
    ev.arg2 = group_z;
    ev.indirect_offset = indirect_offset;

    ID3D11UnorderedAccessView *raw_uavs[kMaxUavSlots] {};
    context->CSGetUnorderedAccessViews(0, kMaxUavSlots, raw_uavs);
    bool matched = false;
    for (std::uint32_t i = 0; i < kMaxUavSlots; ++i)
    {
        if (raw_uavs[i] != nullptr)
        {
            if (fill_tex2d_from_uav(raw_uavs[i], ev.cs_uavs[i]) &&
                matches_render_size(ev.cs_uavs[i], render_w, render_h))
            {
                matched = true;
            }
            safe_release(raw_uavs[i]);
        }
    }

    if (g_detached.load(std::memory_order_acquire))
        return;
    if (!matched)
    {
        commit_filtered_event(local_epoch, local_tid);
        return;
    }

    if (g_detached.load(std::memory_order_acquire))
        return;
    ID3D11ShaderResourceView *raw_srvs[kMaxSrvSlots] {};
    context->CSGetShaderResources(0, kMaxSrvSlots, raw_srvs);
    for (std::uint32_t i = 0; i < kMaxSrvSlots; ++i)
    {
        if (raw_srvs[i] != nullptr)
        {
            (void)fill_tex2d_from_srv(raw_srvs[i], ev.cs_srvs[i]);
            safe_release(raw_srvs[i]);
        }
    }

    if (g_detached.load(std::memory_order_acquire))
        return;
    ID3D11ComputeShader *raw_cs = nullptr;
    context->CSGetShader(&raw_cs, nullptr, nullptr);
    if (raw_cs != nullptr)
    {
        ev.cs_ptr = reinterpret_cast<std::uint64_t>(raw_cs);
        const CsLookupFn cs_fn = g_cs_lookup.load(std::memory_order_acquire);
        if (cs_fn != nullptr)
        {
            const ShaderLookupResult info = cs_fn(raw_cs);
            ev.cs_hash = info.hash;
            ev.cs_size = info.size;
        }
        safe_release(raw_cs);
    }

    commit_recorded_event(ev, local_epoch, local_tid);
}

void record_clear_rtv(ID3D11DeviceContext *context,
                      ID3D11RenderTargetView *rtv,
                      const FLOAT color[4]) noexcept
{
    std::uint64_t local_epoch = 0;
    DWORD local_tid = 0;
    if (rtv == nullptr || color == nullptr || !fast_entry_allowed(context, local_epoch, local_tid))
        return;
    ReentryGuard guard;
    if (!guard.entered)
        return;

    const std::uint32_t render_w = g_anchor_render_w.load(std::memory_order_acquire);
    const std::uint32_t render_h = g_anchor_render_h.load(std::memory_order_acquire);
    TraceEvent ev {};
    ev.api = EventApi::ClearRTV;
    ev.present_epoch = current_epoch();
    if (!fill_tex2d_from_rtv(rtv, ev.clear_target))
        return;
    if (g_detached.load(std::memory_order_acquire))
        return;
    if (!matches_render_size(ev.clear_target, render_w, render_h))
    {
        commit_filtered_event(local_epoch, local_tid);
        return;
    }
    std::memcpy(ev.clear_color, color, sizeof(ev.clear_color));
    commit_recorded_event(ev, local_epoch, local_tid);
}

void record_clear_dsv(ID3D11DeviceContext *context,
                      ID3D11DepthStencilView *dsv,
                      UINT flags,
                      FLOAT depth,
                      UINT8 stencil) noexcept
{
    std::uint64_t local_epoch = 0;
    DWORD local_tid = 0;
    if (dsv == nullptr || !fast_entry_allowed(context, local_epoch, local_tid))
        return;
    ReentryGuard guard;
    if (!guard.entered)
        return;

    const std::uint32_t render_w = g_anchor_render_w.load(std::memory_order_acquire);
    const std::uint32_t render_h = g_anchor_render_h.load(std::memory_order_acquire);
    TraceEvent ev {};
    ev.api = EventApi::ClearDSV;
    ev.present_epoch = current_epoch();
    if (!fill_tex2d_from_dsv(dsv, ev.clear_target))
        return;
    if (g_detached.load(std::memory_order_acquire))
        return;
    if (!matches_render_size(ev.clear_target, render_w, render_h))
    {
        commit_filtered_event(local_epoch, local_tid);
        return;
    }
    ev.arg0 = flags;
    ev.clear_depth = depth;
    ev.clear_stencil = stencil;
    commit_recorded_event(ev, local_epoch, local_tid);
}

void record_clear_uav_uint(ID3D11DeviceContext *context,
                           ID3D11UnorderedAccessView *uav,
                           const UINT values[4]) noexcept
{
    std::uint64_t local_epoch = 0;
    DWORD local_tid = 0;
    if (uav == nullptr || values == nullptr || !fast_entry_allowed(context, local_epoch, local_tid))
        return;
    ReentryGuard guard;
    if (!guard.entered)
        return;

    const std::uint32_t render_w = g_anchor_render_w.load(std::memory_order_acquire);
    const std::uint32_t render_h = g_anchor_render_h.load(std::memory_order_acquire);
    TraceEvent ev {};
    ev.api = EventApi::ClearUAVUint;
    ev.present_epoch = current_epoch();
    // Buffer / Texture1D / Texture3D 对 QI(ID3D11Texture2D) 返回 E_NOINTERFACE 时直接跳过。
    if (!fill_tex2d_from_uav(uav, ev.clear_target))
        return;
    if (g_detached.load(std::memory_order_acquire))
        return;
    if (!matches_render_size(ev.clear_target, render_w, render_h))
    {
        commit_filtered_event(local_epoch, local_tid);
        return;
    }
    std::memcpy(ev.clear_uav_uint, values, sizeof(ev.clear_uav_uint));
    commit_recorded_event(ev, local_epoch, local_tid);
}

void record_clear_uav_float(ID3D11DeviceContext *context,
                            ID3D11UnorderedAccessView *uav,
                            const FLOAT values[4]) noexcept
{
    std::uint64_t local_epoch = 0;
    DWORD local_tid = 0;
    if (uav == nullptr || values == nullptr || !fast_entry_allowed(context, local_epoch, local_tid))
        return;
    ReentryGuard guard;
    if (!guard.entered)
        return;

    const std::uint32_t render_w = g_anchor_render_w.load(std::memory_order_acquire);
    const std::uint32_t render_h = g_anchor_render_h.load(std::memory_order_acquire);
    TraceEvent ev {};
    ev.api = EventApi::ClearUAVFloat;
    ev.present_epoch = current_epoch();
    if (!fill_tex2d_from_uav(uav, ev.clear_target))
        return;
    if (g_detached.load(std::memory_order_acquire))
        return;
    if (!matches_render_size(ev.clear_target, render_w, render_h))
    {
        commit_filtered_event(local_epoch, local_tid);
        return;
    }
    std::memcpy(ev.clear_uav_float, values, sizeof(ev.clear_uav_float));
    commit_recorded_event(ev, local_epoch, local_tid);
}

void record_copy_resource(ID3D11DeviceContext *context,
                          ID3D11Resource *dst,
                          ID3D11Resource *src) noexcept
{
    std::uint64_t local_epoch = 0;
    DWORD local_tid = 0;
    if (dst == nullptr || src == nullptr || !fast_entry_allowed(context, local_epoch, local_tid))
        return;
    ReentryGuard guard;
    if (!guard.entered)
        return;

    const std::uint32_t render_w = g_anchor_render_w.load(std::memory_order_acquire);
    const std::uint32_t render_h = g_anchor_render_h.load(std::memory_order_acquire);
    TraceEvent ev {};
    ev.api = EventApi::CopyResource;
    ev.present_epoch = current_epoch();
    ID3D11Texture2D *dst_tex = nullptr;
    ID3D11Texture2D *src_tex = nullptr;
    struct CopyTexReleaseGuard
    {
        ID3D11Texture2D *&dst;
        ID3D11Texture2D *&src;
        ~CopyTexReleaseGuard() noexcept
        {
            safe_release(dst);
            safe_release(src);
        }
    } tex_guard { dst_tex, src_tex };

    const bool dst_ok = fill_tex2d_from_resource_keep(dst, ev.copy_dst, &dst_tex);
    const bool src_ok = fill_tex2d_from_resource_keep(src, ev.copy_src, &src_tex);
    if (g_detached.load(std::memory_order_acquire))
        return;
    if (!dst_ok && !src_ok)
        return;
    if (!matches_render_size(ev.copy_dst, render_w, render_h) &&
        !matches_render_size(ev.copy_src, render_w, render_h))
    {
        commit_filtered_event(local_epoch, local_tid);
        return;
    }
    // 2027-01-02（CO-RESEARCH-04）：仅记录同尺寸、异资源、同深度-模板格式族的 CopyResource。
    const bool track_depth_copy =
        dst_ok && src_ok &&
        matches_render_size(ev.copy_dst, render_w, render_h) &&
        matches_render_size(ev.copy_src, render_w, render_h) &&
        dst_tex != src_tex &&
        same_depth_stencil_family(ev.copy_dst.tex_format, ev.copy_src.tex_format);
    commit_recorded_event(ev, local_epoch, local_tid, false,
                          track_depth_copy ? dst_tex : nullptr,
                          track_depth_copy ? src_tex : nullptr);
}

void record_copy_subresource_region(ID3D11DeviceContext *context,
                                    ID3D11Resource *dst,
                                    UINT dst_subresource,
                                    UINT dst_x,
                                    UINT dst_y,
                                    UINT dst_z,
                                    ID3D11Resource *src,
                                    UINT src_subresource,
                                    const D3D11_BOX *src_box) noexcept
{
    std::uint64_t local_epoch = 0;
    DWORD local_tid = 0;
    if (dst == nullptr || src == nullptr || !fast_entry_allowed(context, local_epoch, local_tid))
        return;
    ReentryGuard guard;
    if (!guard.entered)
        return;

    const std::uint32_t render_w = g_anchor_render_w.load(std::memory_order_acquire);
    const std::uint32_t render_h = g_anchor_render_h.load(std::memory_order_acquire);
    TraceEvent ev {};
    ev.api = EventApi::CopySubresourceRegion;
    ev.present_epoch = current_epoch();
    const bool dst_ok = fill_tex2d_from_resource(dst, ev.copy_dst);
    const bool src_ok = fill_tex2d_from_resource(src, ev.copy_src);
    if (g_detached.load(std::memory_order_acquire))
        return;
    if (!dst_ok && !src_ok)
        return;
    if (!matches_render_size(ev.copy_dst, render_w, render_h) &&
        !matches_render_size(ev.copy_src, render_w, render_h))
    {
        commit_filtered_event(local_epoch, local_tid);
        return;
    }
    ev.arg0 = dst_subresource;
    ev.arg1 = src_subresource;
    ev.dst_x = dst_x;
    ev.dst_y = dst_y;
    ev.dst_z = dst_z;
    if (src_box != nullptr)
    {
        ev.has_src_box = true;
        ev.src_box = *src_box;
    }
    commit_recorded_event(ev, local_epoch, local_tid);
}

void record_resolve_subresource(ID3D11DeviceContext *context,
                                ID3D11Resource *dst,
                                UINT dst_subresource,
                                ID3D11Resource *src,
                                UINT src_subresource,
                                DXGI_FORMAT format) noexcept
{
    std::uint64_t local_epoch = 0;
    DWORD local_tid = 0;
    if (dst == nullptr || src == nullptr || !fast_entry_allowed(context, local_epoch, local_tid))
        return;
    ReentryGuard guard;
    if (!guard.entered)
        return;

    const std::uint32_t render_w = g_anchor_render_w.load(std::memory_order_acquire);
    const std::uint32_t render_h = g_anchor_render_h.load(std::memory_order_acquire);
    TraceEvent ev {};
    ev.api = EventApi::ResolveSubresource;
    ev.present_epoch = current_epoch();
    const bool dst_ok = fill_tex2d_from_resource(dst, ev.copy_dst);
    const bool src_ok = fill_tex2d_from_resource(src, ev.copy_src);
    if (g_detached.load(std::memory_order_acquire))
        return;
    if (!dst_ok && !src_ok)
        return;
    if (!matches_render_size(ev.copy_dst, render_w, render_h) &&
        !matches_render_size(ev.copy_src, render_w, render_h))
    {
        commit_filtered_event(local_epoch, local_tid);
        return;
    }
    ev.arg0 = dst_subresource;
    ev.arg1 = src_subresource;
    ev.resolve_format = format;
    commit_recorded_event(ev, local_epoch, local_tid);
}

void record_execute_command_list(ID3D11DeviceContext *context,
                                 ID3D11CommandList *cmd_list,
                                 BOOL restore_context_state) noexcept
{
    std::uint64_t local_epoch = 0;
    DWORD local_tid = 0;
    if (cmd_list == nullptr || !fast_entry_allowed(context, local_epoch, local_tid))
        return;
    ReentryGuard guard;
    if (!guard.entered)
        return;

    TraceEvent ev {};
    ev.api = EventApi::ExecuteCommandList;
    ev.present_epoch = current_epoch();
    ev.command_list_ptr = reinterpret_cast<std::uint64_t>(cmd_list);
    ev.restore_context_state = restore_context_state != FALSE ? 1u : 0u;
    commit_recorded_event(ev, local_epoch, local_tid, true);
}

// ---------------------------------------------------------------------------
// 流式 JSONL 写盘
// ---------------------------------------------------------------------------

TraceWriteResult write_frame_trace_jsonl_stream(HANDLE file,
                                                const TraceCapture &trace,
                                                const TargetResources &targets,
                                                std::uint64_t max_bytes,
                                                StopCheckFn is_stopped,
                                                TraceWriteSummary &out) noexcept
{
    out = TraceWriteSummary {};
    if (file == INVALID_HANDLE_VALUE || file == nullptr)
        return TraceWriteResult::WriteFailed;
    if ((is_stopped != nullptr && is_stopped()) || g_detached.load(std::memory_order_acquire))
        return TraceWriteResult::Stopped;

    constexpr std::size_t kFlushBufBytes = 64u * 1024u;
    constexpr std::size_t kLineBufBytes = 64u * 1024u;
    constexpr std::uint64_t kTruncLineReserve = 192u;

    char *flush_buf = new (std::nothrow) char[kFlushBufBytes];
    char *line_buf = new (std::nothrow) char[kLineBufBytes];
    if (flush_buf == nullptr || line_buf == nullptr)
    {
        delete[] flush_buf;
        delete[] line_buf;
        return TraceWriteResult::SerializeFailed;
    }

    struct BuffersGuard
    {
        char *a;
        char *b;
        ~BuffersGuard() noexcept
        {
            delete[] a;
            delete[] b;
        }
    } guard { flush_buf, line_buf };

    StreamSink sink(file, flush_buf, kFlushBufBytes, is_stopped);
    LineBuf lb(line_buf, kLineBufBytes);

    lb.reset();
    format_header_line(lb, trace, targets);
    if (lb.overflow)
        return TraceWriteResult::SerializeFailed;
    if (max_bytes != 0 && static_cast<std::uint64_t>(lb.len) > max_bytes)
        return TraceWriteResult::SerializeFailed;

    TraceWriteResult wr = sink.write(lb.data, lb.len);
    if (wr != TraceWriteResult::Ok)
        return wr;

    const std::size_t total = trace.size();
    std::uint64_t written_events = 0;
    bool writer_truncated = false;
    for (std::size_t i = 0; i < total; ++i)
    {
        if (sink.stopped_now())
            return TraceWriteResult::Stopped;
        const TraceEvent *ev = trace.event_at(i);
        if (ev == nullptr)
            return TraceWriteResult::SerializeFailed;

        lb.reset();
        format_event_line(lb, *ev, targets);
        if (lb.overflow)
            return TraceWriteResult::SerializeFailed;

        const std::uint64_t projected = sink.bytes_written + static_cast<std::uint64_t>(lb.len);
        if (max_bytes != 0 && projected + kTruncLineReserve > max_bytes)
        {
            writer_truncated = true;
            lb.reset();
            lb.raw("{\"record_type\":\"writer_truncated\",");
            lb.key("written_events");
            lb.u64(written_events);
            lb.ch(',');
            lb.key("omitted_events");
            lb.u64(static_cast<std::uint64_t>(total - i));
            lb.ch(',');
            lb.key("max_bytes");
            lb.u64(max_bytes);
            lb.raw("}\n");
            if (lb.overflow)
                return TraceWriteResult::SerializeFailed;
            wr = sink.write(lb.data, lb.len);
            if (wr != TraceWriteResult::Ok)
                return wr;
            break;
        }

        wr = sink.write(lb.data, lb.len);
        if (wr != TraceWriteResult::Ok)
            return wr;
        ++written_events;
    }

    wr = sink.flush();
    if (wr != TraceWriteResult::Ok)
        return wr;

    out.size_bytes = sink.bytes_written;
    out.crc32 = sink.crc_state ^ 0xFFFFFFFFu;
    out.written_events = written_events;
    out.omitted_events = static_cast<std::uint64_t>(total) - written_events;
    out.writer_truncated = writer_truncated;
    return TraceWriteResult::Ok;
}

#if defined(RESEARCH_CAPTURE_TEST)
void set_max_events_for_test(std::size_t max_events) noexcept
{
    g_test_max_events.store(std::min(max_events, kMaxTraceEvents), std::memory_order_release);
}

void reset_for_test() noexcept
{
    g_recording.store(false, std::memory_order_release);
    g_detached.store(false, std::memory_order_release);
    g_anchor_context.store(nullptr, std::memory_order_release);
    g_anchor_thread_id.store(0, std::memory_order_release);
    g_anchor_render_w.store(0, std::memory_order_release);
    g_anchor_render_h.store(0, std::memory_order_release);
    g_ps_lookup.store(nullptr, std::memory_order_release);
    g_vs_lookup.store(nullptr, std::memory_order_release);
    g_cs_lookup.store(nullptr, std::memory_order_release);
    g_present_epoch_fn.store(nullptr, std::memory_order_release);
    g_test_max_events.store(kMaxTraceEvents, std::memory_order_release);
    TraceState *st = trace_state_ptr();
    if (st == nullptr)
        return;
    DepthCopyList stale_copies;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        st->anchor_thread_id = 0;
        st->next_seq = 1;
        st->active_capture.reset();
        st->depth_copies.swap(stale_copies);
    }
    stale_copies.clear_unless_detached();
}
#endif

} // namespace research_frame_trace

#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS
