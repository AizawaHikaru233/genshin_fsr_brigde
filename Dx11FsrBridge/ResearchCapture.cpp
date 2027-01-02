// 2027-01-01（CO-RESEARCH-01 M1）：原始输入边界只读诊断探针实现。
//
// 设计红线（对应已批准变更单）：
//   1. 只在 DX11FSRBRIDGE_ENABLE_DIAGNOSTICS 构型参与编译；发布构型一行不进二进制。
//   2. 默认关闭：未武装时对外入口只做一次 relaxed 原子读，不分配、不查询、不解绑、不写盘。
//   3. 非阻塞有界单在途包：只发 CopySubresourceRegion + Query(EVENT)，不 Flush、不阻塞 Map、
//      不等查询；只有 GetData(S_OK && BOOL==TRUE) 才在拥有 immediate context 的同一线程 Map。
//   4. 写盘由有界队列 + 独立线程完成；正常 shutdown 先停/收尾写盘线程，再释放队列/COM；
//      detach_on_process_exit 原子停机、不 join、不取锁、不晚调 COM Release（loader lock 纪律）。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)

#include "ResearchCapture.h"
#include "ResearchFrameTrace.h"

#include <windows.h>
#include <d3d11on12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <deque>
#include <filesystem>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

namespace research_capture
{
namespace
{

using Microsoft::WRL::ComPtr;

// ---------------------------------------------------------------------------
// 格式表（精确最低集；未知格式不猜字节宽）
// ---------------------------------------------------------------------------

const FormatInfo &unknown_format_info() noexcept
{
    static const FormatInfo kUnknown {
        DXGI_FORMAT_UNKNOWN,
        "UNSUPPORTED_FORMAT",
        "unsupported",
        0,
        false,
        false,
        false,
        false,
        "",
        "",
        false,
        false,
    };
    return kUnknown;
}

const FormatInfo &lookup_format_internal(DXGI_FORMAT fmt) noexcept
{
    struct Entry
    {
        FormatInfo info;
    };
    static const Entry kTable[] = {
        // 颜色/运动基础格式：字节宽与已批准变更单逐项一致。
        { { DXGI_FORMAT_R16G16B16A16_UNORM, "R16G16B16A16_UNORM", "color", 8, true, false, false, false, "", "", false, false } },
        { { DXGI_FORMAT_R16G16_FLOAT, "R16G16_FLOAT", "color", 4, true, false, false, false, "", "", false, false } },
        { { DXGI_FORMAT_R16G16B16A16_FLOAT, "R16G16B16A16_FLOAT", "color", 8, true, false, false, false, "", "", false, false } },
        { { DXGI_FORMAT_R32G32_FLOAT, "R32G32_FLOAT", "color", 8, true, false, false, false, "", "", false, false } },
        { { DXGI_FORMAT_R32_FLOAT, "R32_FLOAT", "color", 4, true, false, false, false, "", "", false, false } },
        { { DXGI_FORMAT_R8G8B8A8_UNORM, "R8G8B8A8_UNORM", "color", 4, true, false, false, false, "", "", false, false } },
        { { DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, "R8G8B8A8_UNORM_SRGB", "color", 4, true, false, false, false, "", "", true, false } },
        { { DXGI_FORMAT_R8G8B8A8_TYPELESS, "R8G8B8A8_TYPELESS", "color", 4, true, false, false, false, "", "", false, true } },
        { { DXGI_FORMAT_R10G10B10A2_UNORM, "R10G10B10A2_UNORM", "color", 4, true, false, false, false, "", "", false, false } },
        { { DXGI_FORMAT_R10G10B10A2_TYPELESS, "R10G10B10A2_TYPELESS", "color", 4, true, false, false, false, "", "", false, true } },
        { { DXGI_FORMAT_R8_UNORM, "R8_UNORM", "color", 1, true, false, false, false, "", "", false, false } },
        // 2027-01-02（Issue #58）：原生累积绘制绑定 t4（R8_TYPELESS / view=R8_UNORM），补齐格式表以抓取原始字节。
        { { DXGI_FORMAT_R8_TYPELESS, "R8_TYPELESS", "color", 1, true, false, false, false, "", "", false, true } },
        // 深度/模板族（D32_FLOAT_S8X24 与 D24_UNORM_S8）。资源声明格式与视图格式分别记录。
        { { DXGI_FORMAT_R32G8X24_TYPELESS, "R32G8X24_TYPELESS", "depth_stencil", 8, true, true, true, true,
            "D32S8: bytes[0..3]=float32 depth LE; byte[4]=uint8 stencil; bytes[5..7]=padding",
            "typeless", false, true } },
        { { DXGI_FORMAT_D32_FLOAT_S8X24_UINT, "D32_FLOAT_S8X24_UINT", "depth_stencil", 8, true, true, true, true,
            "D32S8: bytes[0..3]=float32 depth LE; byte[4]=uint8 stencil; bytes[5..7]=padding",
            "depth_stencil", false, false } },
        { { DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, "R32_FLOAT_X8X24_TYPELESS", "depth_stencil", 8, true, true, true, true,
            "D32S8: bytes[0..3]=float32 depth LE; byte[4]=uint8 stencil; bytes[5..7]=padding",
            "depth", false, false } },
        { { DXGI_FORMAT_X32_TYPELESS_G8X24_UINT, "X32_TYPELESS_G8X24_UINT", "depth_stencil", 8, true, true, true, true,
            "D32S8: bytes[0..3]=float32 depth LE; byte[4]=uint8 stencil; bytes[5..7]=padding",
            "stencil", false, false } },
        { { DXGI_FORMAT_R24G8_TYPELESS, "R24G8_TYPELESS", "depth_stencil", 4, true, true, true, true,
            "D24S8: uint32 LE bits[0..23]=UNORM24 depth; bits[24..31]=uint8 stencil",
            "typeless", false, true } },
        { { DXGI_FORMAT_D24_UNORM_S8_UINT, "D24_UNORM_S8_UINT", "depth_stencil", 4, true, true, true, true,
            "D24S8: uint32 LE bits[0..23]=UNORM24 depth; bits[24..31]=uint8 stencil",
            "depth_stencil", false, false } },
        { { DXGI_FORMAT_R24_UNORM_X8_TYPELESS, "R24_UNORM_X8_TYPELESS", "depth_stencil", 4, true, true, true, true,
            "D24S8: uint32 LE bits[0..23]=UNORM24 depth; bits[24..31]=uint8 stencil",
            "depth", false, false } },
        { { DXGI_FORMAT_X24_TYPELESS_G8_UINT, "X24_TYPELESS_G8_UINT", "depth_stencil", 4, true, true, true, true,
            "D24S8: uint32 LE bits[0..23]=UNORM24 depth; bits[24..31]=uint8 stencil",
            "stencil", false, false } },
    };
    for (const Entry &e : kTable)
    {
        if (e.info.format == fmt)
            return e.info;
    }
    return unknown_format_info();
}

std::string hex_u64(std::uint64_t v)
{
    char buf[32] {};
    std::snprintf(buf, sizeof(buf), "0x%016llX", static_cast<unsigned long long>(v));
    return std::string(buf);
}

std::string hex_hr(HRESULT hr)
{
    char buf[24] {};
    std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned int>(hr));
    return std::string(buf);
}

std::string format_name_for_json(DXGI_FORMAT fmt)
{
    const FormatInfo &fi = format_info(fmt);
    if (fi.supported)
        return fi.name;
    char buf[48] {};
    std::snprintf(buf, sizeof(buf), "UNSUPPORTED_DXGI_%u", static_cast<unsigned int>(fmt));
    return std::string(buf);
}

ItemStatus status_for_reject_reason(const std::string &reason) noexcept
{
    if (reason == "msaa_sample_count_gt_1")
        return ItemStatus::RejectedMsaa;
    if (reason == "mip_levels_gt_1")
        return ItemStatus::RejectedMipLevelsGt1;
    if (reason == "array_size_gt_1")
        return ItemStatus::RejectedArraySizeGt1;
    if (reason == "unsupported_format")
        return ItemStatus::RejectedUnsupportedFormat;
    if (reason == "zero_size")
        return ItemStatus::RejectedZeroSize;
    if (reason == "not_texture_2d")
        return ItemStatus::RejectedNotTexture2D;
    return ItemStatus::RoiUnsupported;
}

bool view_exposes_depth(DXGI_FORMAT view_format) noexcept
{
    const FormatInfo &fi = format_info(view_format);
    if (!fi.depth_stencil)
        return false;
    const char *m = fi.view_plane_mask;
    return std::strcmp(m, "depth") == 0 ||
           std::strcmp(m, "depth_stencil") == 0 ||
           std::strcmp(m, "typeless") == 0;
}

bool view_exposes_stencil(DXGI_FORMAT view_format) noexcept
{
    const FormatInfo &fi = format_info(view_format);
    if (!fi.depth_stencil)
        return false;
    const char *m = fi.view_plane_mask;
    return std::strcmp(m, "stencil") == 0 ||
           std::strcmp(m, "depth_stencil") == 0 ||
           std::strcmp(m, "typeless") == 0;
}

// ---------------------------------------------------------------------------
// 统计、写盘线程
// ---------------------------------------------------------------------------

struct StatsState
{
    std::atomic<std::uint64_t> requests { 0 }, claims { 0 }, receipts { 0 }, not_enqueued { 0 };
    std::atomic<std::uint64_t> events_requested { 0 };
    std::atomic<std::uint64_t> events_started { 0 };
    std::atomic<std::uint64_t> events_completed { 0 };
    std::atomic<std::uint64_t> events_busy_dropped { 0 };
    std::atomic<std::uint64_t> events_rejected_interop { 0 };
    std::atomic<std::uint64_t> events_failed { 0 };
    std::atomic<std::uint64_t> harvest_pending { 0 };
    std::atomic<std::uint64_t> harvest_completed { 0 };
    std::atomic<std::uint64_t> harvest_abandoned_context_mismatch { 0 };
    std::atomic<std::uint64_t> harvest_abandoned_wrong_thread { 0 };
    std::atomic<std::uint64_t> harvest_abandoned_device_removed { 0 };
    std::atomic<std::uint64_t> harvest_abandoned_timeout { 0 };
    std::atomic<std::uint64_t> harvest_abandoned_shutdown { 0 };
    std::atomic<std::uint64_t> items_requested { 0 };
    std::atomic<std::uint64_t> items_captured { 0 };
    std::atomic<std::uint64_t> items_rejected { 0 };
    std::atomic<std::uint64_t> items_failed { 0 };
    std::atomic<std::uint64_t> writer_enqueued { 0 };
    std::atomic<std::uint64_t> writer_dropped_queue_full { 0 };
    std::atomic<std::uint64_t> writer_written { 0 };
    std::atomic<std::uint64_t> writer_failed { 0 };
};

StatsState g_stats;
// 2027-01-02：低八位为阶段，其余为单调会话号。旧入口即使碰上同一阶段也不能领新票。
using Control = std::uint64_t;
std::atomic<Control> g_control { 0 };
static_assert(std::atomic<Control>::is_always_lock_free);
std::atomic<bool> g_hard_stop { false };
constexpr Phase stage(Control word) noexcept
{
    return static_cast<Phase>(word & 255);
}
constexpr Control tagged(Control word, Phase p) noexcept
{
    return (word & ~Control(255)) | static_cast<Control>(p);
}
bool transition(Control expected, Phase next) noexcept
{
    return stage(expected) != Phase::Detached &&
           g_control.compare_exchange_strong(expected, tagged(expected, next), std::memory_order_acq_rel);
}
bool stopped() noexcept
{
    return stage(g_control.load(std::memory_order_acquire)) == Phase::Detached || g_hard_stop.load();
}

struct Request
{
    std::uint64_t tick = 0;
    std::uintptr_t window = 0;
    RoiRect roi {};
    bool frame_trace = false;
};
// 只由 writer 在 Waiting 发布一次。普通关停 join 后才允许配置下一局。
Request g_request;

// 2027-01-02（CO-RESEARCH-03）：两帧状态机锚点，全部用原子发布以配合 writer_loop 跨线程读取。
struct TraceAnchor
{
    std::atomic<ID3D11DeviceContext *> context { nullptr };
    std::atomic<DWORD> thread_id { 0 };
    std::atomic<std::uint64_t> match_inst { 0 };
    std::atomic<std::uint64_t> generation { 0 };
    std::atomic<std::uint64_t> instance { 0 };
    std::atomic<std::uint32_t> render_w { 0 };
    std::atomic<std::uint32_t> render_h { 0 };
    std::atomic<std::uint64_t> anchor_present_epoch { 0 };
    std::atomic<std::uint64_t> arm_ms { 0 };
    std::atomic<std::uint64_t> start_tick { 0 };
    std::atomic<bool> valid { false };

    void clear() noexcept
    {
        valid.store(false, std::memory_order_release);
        context.store(nullptr, std::memory_order_release);
        thread_id.store(0, std::memory_order_release);
        match_inst.store(0, std::memory_order_release);
        generation.store(0, std::memory_order_release);
        instance.store(0, std::memory_order_release);
        render_w.store(0, std::memory_order_release);
        render_h.store(0, std::memory_order_release);
        anchor_present_epoch.store(0, std::memory_order_release);
        arm_ms.store(0, std::memory_order_release);
        start_tick.store(0, std::memory_order_release);
    }
};
TraceAnchor g_trace_anchor;
std::atomic<bool> g_wants_frame_trace_hooks { false };
#if defined(RESEARCH_CAPTURE_TEST)
std::atomic<void (*)() noexcept> g_after_begin_before_trace_cas { nullptr };
std::atomic<std::uint64_t> g_test_frame_trace_max_bytes { research_frame_trace::kMaxTraceJsonlBytes };
#endif
#if defined(RESEARCH_CAPTURE_TEST)
std::atomic<std::uint64_t> g_clock { 1 };
std::atomic<unsigned> g_window { 1 }, g_key_reads { 0 };
std::atomic<bool> g_hold { false }, g_removed_test { false }, g_paused { false };
fixture::Sample g_sample;
std::atomic<unsigned> g_maps { 0 }, g_unmaps { 0 }, g_ends { 0 };
thread_local fixture::ThrowAt g_throw = fixture::ThrowAt::None;
void throw_once(fixture::ThrowAt site)
{
    if (g_throw != site) return;
    g_throw = fixture::ThrowAt::None;
    throw std::bad_alloc();
}
std::atomic<bool> g_sample_ready { false };
#endif
std::uint64_t now_ms() noexcept
{
#if defined(RESEARCH_CAPTURE_TEST)
    return g_clock.load();
#else
    return GetTickCount64();
#endif
}
std::uintptr_t foreground_window() noexcept
{
#if defined(RESEARCH_CAPTURE_TEST)
    return g_window.load();
#else
    const HWND w = GetForegroundWindow();
    DWORD pid = 0;
    return w && GetWindowThreadProcessId(w, &pid) && pid == GetCurrentProcessId()
               ? reinterpret_cast<std::uintptr_t>(w) : 0;
#endif
}
void manual_poll(Control word, std::uintptr_t &qualified) noexcept;
std::atomic<bool> g_state_initialized { false };
std::atomic<std::uint64_t> g_session_counter { 0 };

void reset_stats_atomics() noexcept
{
    g_stats.requests = g_stats.claims = g_stats.receipts = g_stats.not_enqueued = 0;
    g_stats.events_requested.store(0, std::memory_order_relaxed);
    g_stats.events_started.store(0, std::memory_order_relaxed);
    g_stats.events_completed.store(0, std::memory_order_relaxed);
    g_stats.events_busy_dropped.store(0, std::memory_order_relaxed);
    g_stats.events_rejected_interop.store(0, std::memory_order_relaxed);
    g_stats.events_failed.store(0, std::memory_order_relaxed);
    g_stats.harvest_pending.store(0, std::memory_order_relaxed);
    g_stats.harvest_completed.store(0, std::memory_order_relaxed);
    g_stats.harvest_abandoned_context_mismatch.store(0, std::memory_order_relaxed);
    g_stats.harvest_abandoned_wrong_thread.store(0, std::memory_order_relaxed);
    g_stats.harvest_abandoned_device_removed.store(0, std::memory_order_relaxed);
    g_stats.harvest_abandoned_timeout.store(0, std::memory_order_relaxed);
    g_stats.harvest_abandoned_shutdown.store(0, std::memory_order_relaxed);
    g_stats.items_requested.store(0, std::memory_order_relaxed);
    g_stats.items_captured.store(0, std::memory_order_relaxed);
    g_stats.items_rejected.store(0, std::memory_order_relaxed);
    g_stats.items_failed.store(0, std::memory_order_relaxed);
    g_stats.writer_enqueued.store(0, std::memory_order_relaxed);
    g_stats.writer_dropped_queue_full.store(0, std::memory_order_relaxed);
    g_stats.writer_written.store(0, std::memory_order_relaxed);
    g_stats.writer_failed.store(0, std::memory_order_relaxed);
}

struct RawFileJob
{
    std::string name;
    std::wstring full_path;
    std::vector<std::uint8_t> bytes;
};

struct WriterJob
{
    Control writing = 0;
    std::uint64_t session_id = 0;
    std::uint64_t event_id = 0;
    std::wstring meta_full_path;
    std::string meta_json;
    std::string raw_failure_json;
    std::string serialize_failure_json;
    std::vector<RawFileJob> raw_files;
    bool has_frame_trace = false;
    std::wstring frame_trace_full_path;
    std::string frame_trace_filename;
    research_frame_trace::TraceCapture frame_trace;
    research_frame_trace::TargetResources frame_trace_targets {};
    std::uint64_t frame_trace_max_bytes = research_frame_trace::kMaxTraceJsonlBytes;
    std::size_t ft_summary_offset = 0;
    std::size_t ft_summary_len = 0;
};

struct WriterState
{
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<WriterJob> queue;
    // 故意堆分配 std::thread：DETACH 时进程退出不走 std::thread 析构，
    // 避免未 join 的 std::thread 触发 std::terminate；正常 shutdown 负责 join + delete。
    std::thread *thread = nullptr;
#if defined(RESEARCH_CAPTURE_TEST)
    unsigned injected = 0;
#endif
    std::atomic<bool> drain_stop { false };
    std::atomic<std::uint32_t> capacity { 16 };
    std::atomic<std::uint32_t> test_delay_ms { 0 };
    // 2027-01-01（代码审核 m3）：queue_size 与 inflight 统一在 mutex 内维护，
    // 消除「pop 后 queue_size=0 且 inflight 尚未 +1」的 0/0 窗口；不再用分离原子计数。
    std::uint64_t queue_size = 0;
    std::uint64_t inflight = 0;
};

// 故意永不析构：detach_on_process_exit 在 loader lock 下不取锁、不销毁等待原语，
// 后台线程只持有自有数据与完整路径并据此自行退出。
WriterState &writer_state()
{
    static WriterState *state = new WriterState();
    return *state;
}

void ensure_parent_directories_w(const std::wstring &file_path)
{
    const std::size_t slash = file_path.find_last_of(L"\\/");
    if (slash == std::wstring::npos)
        return;
    const std::wstring dir = file_path.substr(0, slash);
    if (dir.empty())
        return;
    for (std::size_t i = 0; i < dir.size(); ++i)
    {
        if (dir[i] != L'\\' && dir[i] != L'/')
            continue;
        if (i == 0)
            continue;
        if (i == 2 && dir.size() > 1 && dir[1] == L':')
            continue;
        const std::wstring sub = dir.substr(0, i);
        if (!sub.empty() && sub != L"." && sub != L"..")
            CreateDirectoryW(sub.c_str(), nullptr);
    }
    if (dir != L"." && dir != L"..")
        CreateDirectoryW(dir.c_str(), nullptr);
}

bool write_bytes_wide(const std::wstring &full_path, const void *data, std::size_t size,
                      bool exclusive = false)
{
    if (stopped()) return false;
    if (!exclusive) ensure_parent_directories_w(full_path);
    if (stopped()) return false;
    HANDLE h = CreateFileW(full_path.c_str(),
                           GENERIC_WRITE,
                           FILE_SHARE_READ,
                           nullptr,
                           exclusive ? CREATE_NEW : CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    const std::uint8_t *p = static_cast<const std::uint8_t *>(data);
    std::size_t remaining = size;
    bool ok = true;
    while (remaining > 0)
    {
        if (stopped()) { ok = false; break; }
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(remaining, 16u * 1024u * 1024u));
        DWORD written = 0;
        if (!WriteFile(h, p, chunk, &written, nullptr) || written == 0)
        {
            ok = false;
            break;
        }
        p += written;
        remaining -= written;
    }
    ok = CloseHandle(h) && ok;
    if (exclusive && !ok && !stopped()) DeleteFileW(full_path.c_str());
    return ok;
}

std::wstring join_wide(const std::wstring &dir, const std::wstring &name)
{
    if (dir.empty())
        return name;
    const wchar_t last = dir.back();
    if (last == L'\\' || last == L'/')
        return dir + name;
    return dir + L"\\" + name;
}

std::wstring ascii_to_wide(const std::string &s)
{
    std::wstring out;
    out.reserve(s.size());
    for (unsigned char c : s)
        out.push_back(static_cast<wchar_t>(c));
    return out;
}

std::string build_writer_failure_json(std::uint64_t session_id,
                                      std::uint64_t event_id,
                                      const std::string &reason)
{
    std::string out;
    out.reserve(256 + reason.size() * 2);
    out += "{\"schema\": \"research_capture.m1.v1\", \"session_id\": ";
    out += std::to_string(session_id);
    out += ", \"event_id\": ";
    out += std::to_string(event_id);
    out += ", \"status\": \"write_failed\", \"reason\": \"";
    out += json_escape(reason);
    out += "\", \"items\": [], \"note\": \"raw write failed; partial raw files cleaned up; success metadata not written\"}";
    return out;
}

bool write_bytes_wide_atomic(const std::wstring &full_path,
                             const void *data,
                             std::size_t size)
{
    const std::wstring tmp = full_path + L".rc_tmp";
    if (!write_bytes_wide(tmp, data, size))
    {
        DeleteFileW(tmp.c_str());
        return false;
    }
    if (stopped()) return false;
    if (!MoveFileExW(tmp.c_str(), full_path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

void write_failure_metadata(const WriterJob &job, const std::string &reason) noexcept
{
    try
    {
        const std::string failure_json =
            build_writer_failure_json(job.session_id, job.event_id, reason);
        (void)write_bytes_wide_atomic(job.meta_full_path, failure_json.data(), failure_json.size());
    }
    catch (...)
    {
    }
}

// 2027-01-02：手动目录不复用；临时与最终名字都不能覆盖已有文件。
// 在首次写入前完成路径分配，回滚只删除本次成功改名的前缀和刚创建的临时文件。
bool commit_manual(const WriterJob &job)
{
    std::vector<std::wstring> tmp;
    for (const auto &rf : job.raw_files) tmp.push_back(rf.full_path + L".rc_tmp");
    const auto meta_tmp = job.meta_full_path + L".rc_tmp";
    const auto ft_tmp = job.has_frame_trace ? (job.frame_trace_full_path + L".rc_tmp") : std::wstring();
    auto commit = [](const std::wstring &temp, const std::wstring &dest, const void *bytes, std::size_t size)
    {
        if (stopped() || !write_bytes_wide(temp, bytes, size, true)) return false;
        if (!stopped() && MoveFileExW(temp.c_str(), dest.c_str(), MOVEFILE_WRITE_THROUGH)) return true;
        if (!stopped()) DeleteFileW(temp.c_str());
        return false;
    };
    std::size_t n = 0;
    bool raw_failed = false;
    bool ft_committed = false;
    bool ft_serialize_failed = false;
    research_frame_trace::TraceWriteSummary ft_summary {};

    for (; n < tmp.size(); ++n)
    {
        const auto &rf = job.raw_files[n];
        if (!commit(tmp[n], rf.full_path, rf.bytes.data(), rf.bytes.size()))
        {
            raw_failed = true;
            break;
        }
    }

    if (!raw_failed && job.has_frame_trace)
    {
        if (stopped()) return false;
        HANDLE h = CreateFileW(ft_tmp.c_str(),
                               GENERIC_WRITE,
                               FILE_SHARE_READ,
                               nullptr,
                               CREATE_NEW,
                               FILE_ATTRIBUTE_NORMAL,
                               nullptr);
        if (h == INVALID_HANDLE_VALUE)
        {
            raw_failed = true;
        }
        else
        {
            const auto wr = research_frame_trace::write_frame_trace_jsonl_stream(
                h,
                job.frame_trace,
                job.frame_trace_targets,
                job.frame_trace_max_bytes,
                &stopped,
                ft_summary);
            const BOOL closed = CloseHandle(h);
            // 2027-01-02（Note 3）：stopped 中止时绝不调用 DeleteFileW 或 MoveFileExW。
            if (wr == research_frame_trace::TraceWriteResult::Stopped || stopped())
                return false;
            if (wr == research_frame_trace::TraceWriteResult::SerializeFailed)
            {
                if (!stopped()) DeleteFileW(ft_tmp.c_str());
                ft_serialize_failed = true;
                raw_failed = true;
            }
            else if (wr != research_frame_trace::TraceWriteResult::Ok || !closed)
            {
                if (!stopped()) DeleteFileW(ft_tmp.c_str());
                raw_failed = true;
            }
            else if (stopped())
            {
                return false;
            }
            else if (MoveFileExW(ft_tmp.c_str(), job.frame_trace_full_path.c_str(),
                                 MOVEFILE_WRITE_THROUGH))
            {
                ft_committed = true;
            }
            else
            {
                if (!stopped()) DeleteFileW(ft_tmp.c_str());
                raw_failed = true;
            }
        }
    }

    if (!raw_failed)
    {
        // 2027-01-02（Note 1）：成功态 meta.json 拿到流式 TraceWriteSummary 后再组装并原子提交。
        std::string final_meta;
        const std::string *meta_ptr = &job.meta_json;
        if (job.has_frame_trace && job.ft_summary_len > 0 &&
            job.ft_summary_offset + job.ft_summary_len <= job.meta_json.size())
        {
            final_meta.reserve(job.meta_json.size() + 64);
            final_meta.append(job.meta_json, 0, job.ft_summary_offset);
            final_meta += "\"size_bytes\": ";
            final_meta += std::to_string(ft_summary.size_bytes);
            final_meta += ", \"crc32\": ";
            final_meta += std::to_string(ft_summary.crc32);
            final_meta += ", \"writer_truncated\": ";
            final_meta += ft_summary.writer_truncated ? "true" : "false";
            final_meta.append(job.meta_json, job.ft_summary_offset + job.ft_summary_len, std::string::npos);
            meta_ptr = &final_meta;
        }
        if (commit(meta_tmp, job.meta_full_path, meta_ptr->data(), meta_ptr->size()))
            return true;
    }

    if (ft_committed && !stopped()) DeleteFileW(job.frame_trace_full_path.c_str());
    while (n && !stopped()) DeleteFileW(job.raw_files[--n].full_path.c_str());
    if (raw_failed && !stopped())
    {
        const auto &failure = (ft_serialize_failed && !job.serialize_failure_json.empty())
                                  ? job.serialize_failure_json
                                  : job.raw_failure_json;
        if (!failure.empty()) commit(meta_tmp, job.meta_full_path, failure.data(), failure.size());
    }
    return false;
}

bool process_writer_job(const WriterJob &job) noexcept
{
    // 2027-01-01（代码审核 MAJOR 2）：事务式提交顺序。
    // 先写全部 raw 临时文件，全部成功后原子改名；任一 raw 写入/改名失败都清理本次已写文件，
    // 不写「成功」meta，只写明确 write_failed 元数据，避免盘上出现 complete+raw_file/CRC 伪成功。
    try
    {
        if (job.writing) return commit_manual(job);
        if (job.raw_files.empty())
            return write_bytes_wide_atomic(job.meta_full_path, job.meta_json.data(), job.meta_json.size());

        std::vector<std::wstring> temp_paths;
        temp_paths.reserve(job.raw_files.size());
        for (const RawFileJob &rf : job.raw_files)
        {
            const std::wstring tmp = rf.full_path + L".rc_tmp";
            const bool wrote = write_bytes_wide(
                tmp, rf.bytes.empty() ? nullptr : rf.bytes.data(), rf.bytes.size());
            if (stopped()) return false;
            if (!wrote)
            {
                for (const std::wstring &p : temp_paths)
                    DeleteFileW(p.c_str());
                DeleteFileW(tmp.c_str());
                write_failure_metadata(job, "raw_write_failed:" +
                                                (rf.name.empty() ? std::string("unknown") : rf.name));
                return false;
            }
            temp_paths.push_back(tmp);
        }

        std::vector<std::wstring> committed_paths;
        committed_paths.reserve(job.raw_files.size());
        for (std::size_t i = 0; i < job.raw_files.size(); ++i)
        {
            if (stopped()) return false;
            if (!MoveFileExW(temp_paths[i].c_str(), job.raw_files[i].full_path.c_str(),
                             MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            {
                for (std::size_t j = i; j < temp_paths.size(); ++j)
                    DeleteFileW(temp_paths[j].c_str());
                for (const std::wstring &p : committed_paths)
                    DeleteFileW(p.c_str());
                const std::string &name = job.raw_files[i].name;
                write_failure_metadata(job, "raw_commit_failed:" +
                                                (name.empty() ? std::string("unknown") : name));
                return false;
            }
            committed_paths.push_back(job.raw_files[i].full_path);
        }

        if (!write_bytes_wide_atomic(job.meta_full_path, job.meta_json.data(), job.meta_json.size()))
        {
            if (stopped()) return false;
            // raw 已提交但成功 meta 写失败：清理本次 raw，避免留下无成功元数据的半套产物。
            for (const std::wstring &p : committed_paths)
                DeleteFileW(p.c_str());
            write_failure_metadata(job, "meta_write_failed");
            return false;
        }
        return true;
    }
    catch (...)
    {
        return false;
    }
}

void writer_loop()
{
    WriterState &ws = writer_state();
    std::uintptr_t qualified = 0;
    for (;;)
    {
        WriterJob job;
        bool have_job = false;
        {
            std::unique_lock<std::mutex> lock(ws.mutex);
            ws.cv.wait_for(lock, std::chrono::milliseconds(20), [&ws]() -> bool
            {
                return stopped() ||
                       ws.drain_stop.load(std::memory_order_relaxed) ||
                       !ws.queue.empty();
            });
            if (stopped())
                return;
#if defined(RESEARCH_CAPTURE_TEST)
            if (g_paused && !ws.drain_stop)
            {
                ws.cv.wait_for(lock, std::chrono::milliseconds(20));
                continue;
            }
#endif
            if (!ws.queue.empty())
            {
                job = std::move(ws.queue.front());
                ws.queue.pop_front();
                ws.queue_size = static_cast<std::uint64_t>(ws.queue.size());
                ++ws.inflight;
                have_job = true;
            }
            else if (ws.drain_stop.load(std::memory_order_relaxed))
            {
                return;
            }
        }
        if (!have_job)
        {
            const Control word = g_control.load(std::memory_order_acquire);
            const Phase st = stage(word);
            if (st == Phase::Waiting || st == Phase::Pending || st == Phase::Tracing)
                manual_poll(word, qualified);
            continue;
        }

        auto finish_inflight = [&ws]()
        {
            {
                std::lock_guard<std::mutex> lock(ws.mutex);
                if (ws.inflight > 0)
                    --ws.inflight;
            }
            ws.cv.notify_all();
        };

        // 2027-01-01（代码审核 m4）：hard_stop 后不得继续 process_writer_job；
        // 先清 inflight 再退出，避免正常等待者误判。
        if (stopped())
        {
            finish_inflight();
            return;
        }
        const std::uint32_t delay_ms = ws.test_delay_ms.load(std::memory_order_relaxed);
        if (delay_ms > 0)
        {
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(delay_ms);
            while (std::chrono::steady_clock::now() < deadline &&
                   !stopped())
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        if (stopped())
        {
            finish_inflight();
            return;
        }
        const bool ok = process_writer_job(job);
        if (ok)
            g_stats.writer_written.fetch_add(1, std::memory_order_relaxed);
        else
            g_stats.writer_failed.fetch_add(1, std::memory_order_relaxed);
        if (job.writing) transition(job.writing, Phase::Terminal);
        finish_inflight();
    }
}

bool ensure_writer_started(std::uint32_t capacity, std::uint32_t test_delay_ms)
{
    WriterState &ws = writer_state();
    bool need_start = false;
    {
        std::lock_guard<std::mutex> lock(ws.mutex);
        ws.capacity.store(std::max<std::uint32_t>(1, capacity), std::memory_order_relaxed);
        ws.test_delay_ms.store(test_delay_ms, std::memory_order_relaxed);

        ws.drain_stop.store(false, std::memory_order_relaxed);
        ws.queue_size = static_cast<std::uint64_t>(ws.queue.size());
        if (ws.thread == nullptr)
        {
            ws.inflight = 0;
            need_start = true;
        }
    }
    if (need_start)
    {
        std::thread *t = nullptr;
        try
        {
            t = new std::thread(&writer_loop);
        }
        catch (...)
        {
            return false;
        }
        std::lock_guard<std::mutex> lock(ws.mutex);
        if (ws.thread == nullptr)
            ws.thread = t;
        else
        {
            // 极少数并发 arm 情况：已有线程，直接放弃新线程对象；调用方不并发 arm。
            t->detach();
            delete t;
        }
    }
    return true;
}

bool enqueue_writer_job(WriterJob &&job)
{
    WriterState &ws = writer_state();
    {
        std::lock_guard<std::mutex> lock(ws.mutex);
        if (stopped())
            return false;
        if (ws.queue.size() >= ws.capacity.load(std::memory_order_relaxed))
        {
            g_stats.writer_dropped_queue_full.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        ws.queue.push_back(std::move(job));
        ws.queue_size = static_cast<std::uint64_t>(ws.queue.size());
    }
    ws.cv.notify_one();
    g_stats.writer_enqueued.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// ---------------------------------------------------------------------------
// 捕获包与条目元数据
// ---------------------------------------------------------------------------

struct PreMeta
{
    bool observed = false;
    bool has_instance_key = false;
    std::uint64_t instance_key = 0;
    bool has_render_generation = false;
    std::uint64_t render_generation = 0;
    bool has_frame_index = false;
    std::uint64_t frame_index = 0;
    std::uint32_t match_path = 0;
    std::uint32_t color_srv_slot = UINT32_MAX;
    std::uint32_t depth_srv_slot = UINT32_MAX;
    std::uint32_t motion_srv_slot = UINT32_MAX;
    std::uint32_t transparency_srv_slot = UINT32_MAX;
    std::uint32_t aux_t7_srv_slot = UINT32_MAX;
    std::uint32_t output_rtv_slot = UINT32_MAX;
    InteropState interop {};
    std::string macro_flags;
};

struct PostMeta
{
    bool observed = false;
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
    bool has_output_target = false;
    std::uint64_t output_target_id = 0;
    TextureDescSnapshot output_target_desc {};
};

struct ItemRecord
{
    std::uint64_t item_id = 0;
    std::string role;
    std::string stage;
    std::string slot_name;
    bool has_slot = false;
    std::uint32_t slot = 0;
    bool has_view_id = false;
    std::uint64_t view_id = 0;
    std::string view_kind;
    bool has_view_format = false;
    DXGI_FORMAT view_format = DXGI_FORMAT_UNKNOWN;
    bool has_resource_id = false;
    std::uint64_t resource_id = 0;
    bool has_desc = false;
    TextureDescSnapshot desc {};
    UINT bind_flags = 0;
    UINT misc_flags = 0;
    UINT usage = 0;

    CopyPlan plan {};
    ItemStatus status = ItemStatus::Pending;
    std::string reason;
    bool final_counted = false;
    ComPtr<ID3D11Texture2D> staging;
    bool issued_copy = false;
    std::uint32_t mapped_row_pitch = 0;
    std::uint32_t stored_row_pitch = 0;
    std::uint32_t crc32 = 0;
    std::uint64_t raw_size_bytes = 0;
    std::vector<std::uint8_t> raw;
    std::string raw_filename;
};

struct ManualRecord
{
    Control owner = 0;
    RoiRect roi {};
    std::uint64_t match = 0, generation = 0, instance = 0, post_instance = 0;
    std::uint64_t claim_ms = 0, dispatch_ms = 0;
    bool claimed = false, focus = false, returned = false, ok = false, return_focus = false;
    bool dsv_bound = false;
    // 2027-01-02（CO-RESEARCH-03）：单帧溯源状态与统计快照。
    bool frame_trace_enabled = false;
    std::string frame_trace_status = "disabled";
    bool has_trace_capture = false;
    research_frame_trace::TraceCapture trace_capture;
    research_frame_trace::TraceStatsSnapshot trace_stats {};
    // 2027-01-02（CO-RESEARCH-04）：仅在 claim->pre 期间于渲染线程短期持有的 CopyResource 深度源。
    research_frame_trace::DepthCopyList depth_copy_sources;
    bool live_dsv_copy_source_observed = false;
    std::uint64_t live_dsv_copy_source_id = 0;
    bool live_dsv_copy_truncated = false;
    bool arm_ms_valid = false;
    std::uint64_t arm_ms = 0;
    bool trace_ms_valid = false;
    std::uint64_t trace_ms = 0;
    bool anchor_identity_valid = false;
    std::uint64_t anchor_match = 0, anchor_generation = 0, anchor_instance = 0;
    bool anchor_present_epoch_valid = false;
    std::uint64_t anchor_present_epoch = 0;
    bool capture_present_epoch_valid = false;
    std::uint64_t capture_present_epoch = 0;
};

struct Packet
{
    ManualRecord manual;
    bool active = false;
    bool query_ended = false;
    std::uint64_t session_id = 0;
    std::uint64_t event_id = 0;
    DWORD owner_thread_id = 0;
    std::uint64_t start_tick = 0;
    std::uint32_t timeout_ms = 5000;
    std::wstring output_dir;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Query> event_query;
    PreMeta pre_meta;
    PostMeta post_meta;
    bool has_pre_color_res = false;
    std::uint64_t pre_color_res = 0;
    bool has_pre_depth_res = false;
    std::uint64_t pre_depth_res = 0;
    bool has_pre_motion_res = false;
    std::uint64_t pre_motion_res = 0;
    bool has_pre_transparency_res = false;
    std::uint64_t pre_transparency_res = 0;
    bool has_pre_aux_t7_res = false;
    std::uint64_t pre_aux_t7_res = 0;
    bool has_pre_dsv_res = false;
    std::uint64_t pre_dsv_res = 0;
    bool has_post_color_res = false;
    std::uint64_t post_color_res = 0;
    bool has_post_depth_res = false;
    std::uint64_t post_depth_res = 0;
    bool has_post_motion_res = false;
    std::uint64_t post_motion_res = 0;
    bool has_post_transparency_res = false;
    std::uint64_t post_transparency_res = 0;
    std::string event_status = "pending";
    std::string event_reason;
    std::vector<ItemRecord> items;
    std::uint64_t next_item_id = 1;
};

struct RenderState
{
    std::mutex mutex;
    Packet packet;
    bool skip_post_this_event = false;
    CaptureConfig config;
    bool configured = false;
    std::uint64_t session_seq = 0;
    std::uint64_t event_seq = 0;
    std::uint64_t events_started_in_arm = 0;
};

RenderState &render_state()
{
    static RenderState *state = new RenderState();
    return *state;
}

void mark_item_final(ItemRecord &item, ItemStatus status, const std::string &reason)
{
    if (item.final_counted)
        return;
    item.status = status;
    item.reason = reason;
    item.final_counted = true;
    switch (status)
    {
    case ItemStatus::Complete:
        g_stats.items_captured.fetch_add(1, std::memory_order_relaxed);
        break;
    case ItemStatus::RejectedNullView:
    case ItemStatus::RejectedNullTexture:
    case ItemStatus::RejectedInvalidSlot:
    case ItemStatus::RejectedNotTexture2D:
    case ItemStatus::RejectedMsaa:
    case ItemStatus::RejectedMipLevelsGt1:
    case ItemStatus::RejectedArraySizeGt1:
    case ItemStatus::RejectedUnsupportedFormat:
    case ItemStatus::RejectedZeroSize:
    case ItemStatus::RoiUnsupported:
    case ItemStatus::RejectedInterop:
        g_stats.items_rejected.fetch_add(1, std::memory_order_relaxed);
        break;
    case ItemStatus::FailedCreateStaging:
    case ItemStatus::FailedCreateQuery:
    case ItemStatus::FailedCopy:
    case ItemStatus::FailedMap:
    case ItemStatus::AbandonedContextMismatch:
    case ItemStatus::AbandonedWrongThread:
    case ItemStatus::AbandonedDeviceRemoved:
    case ItemStatus::AbandonedTimeout:
    case ItemStatus::AbandonedIncompleteEvent:
    case ItemStatus::AbandonedShutdown:
    case ItemStatus::BusyDrop:
    case ItemStatus::Pending:
        g_stats.items_failed.fetch_add(1, std::memory_order_relaxed);
        break;
    }
}

std::string make_event_prefix(std::uint64_t event_id)
{
    char buf[64] {};
    std::snprintf(buf, sizeof(buf), "event_%08llu", static_cast<unsigned long long>(event_id));
    return std::string(buf);
}

// ---------------------------------------------------------------------------
// JSON 元数据序列化
// ---------------------------------------------------------------------------

class JsonBuilder
{
public:
    std::string text;
    bool failed = false;

    void raw(const char *s)
    {
        text += s;
    }

    void key(const char *k)
    {
        text.push_back('"');
        text += json_escape(k);
        text += "\": ";
    }

    void str(const std::string &v)
    {
        text.push_back('"');
        text += json_escape(v);
        text.push_back('"');
    }

    void boolean(bool v)
    {
        text += v ? "true" : "false";
    }

    void u64(std::uint64_t v)
    {
        char buf[32] {};
        const auto res = std::to_chars(buf, buf + sizeof(buf), v);
        if (res.ec == std::errc())
            text.append(buf, res.ptr);
        else
            text += "0";
    }

    void flt(float v)
    {
        if (!std::isfinite(v))
        {
            text += "null";
            return;
        }
        char buf[64] {};
        const auto res = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::general, 9);
        if (res.ec == std::errc())
            text.append(buf, res.ptr);
        else
            text += "null";
    }

    void slot_opt(bool has, std::uint32_t slot)
    {
        if (!has || slot == UINT32_MAX)
            text += "null";
        else
            u64(slot);
    }
};

class JsonObj
{
public:
    explicit JsonObj(JsonBuilder &jb) : j(jb)
    {
        j.raw("{");
    }

    ~JsonObj() noexcept
    {
        // 2027-01-02：闭括号也可能扩容；析构不能抛出，整个文档必须作废。
        try
        {
#if defined(RESEARCH_CAPTURE_TEST)
            throw_once(fixture::ThrowAt::JsonClose);
#endif
            j.raw("}");
        }
        catch (...) { j.failed = true; }
    }

    JsonObj(const JsonObj &) = delete;
    JsonObj &operator=(const JsonObj &) = delete;

    void pre()
    {
        if (!first)
            j.raw(", ");
        first = false;
    }

    void key_only(const char *k)
    {
        pre();
        j.key(k);
    }

    void str(const char *k, const std::string &v)
    {
        key_only(k);
        j.str(v);
    }

    void boolean(const char *k, bool v)
    {
        key_only(k);
        j.boolean(v);
    }

    void u64(const char *k, std::uint64_t v)
    {
        key_only(k);
        j.u64(v);
    }

    void opt_u64(const char *k, bool has, std::uint64_t v)
    {
        key_only(k);
        if (!has)
            j.raw("null");
        else
            j.u64(v);
    }

    void flt(const char *k, float v)
    {
        key_only(k);
        j.flt(v);
    }

    void slot_value(const char *k, bool has, std::uint32_t slot)
    {
        key_only(k);
        j.slot_opt(has, slot);
    }

    void null_value(const char *k)
    {
        key_only(k);
        j.raw("null");
    }

private:
    JsonBuilder &j;
    bool first = true;
};

void write_rect(JsonBuilder &j, const RoiRect &r)
{
    JsonObj o(j);
    o.u64("x", r.x);
    o.u64("y", r.y);
    o.u64("width", r.width);
    o.u64("height", r.height);
}

void write_format_desc(JsonBuilder &j, DXGI_FORMAT fmt)
{
    const FormatInfo &fi = format_info(fmt);
    JsonObj o(j);
    o.u64("dxgi_format", static_cast<std::uint64_t>(fmt));
    o.str("dxgi_format_name", format_name_for_json(fmt));
    o.boolean("supported", fi.supported);
    o.str("family", fi.family);
    o.u64("bytes_per_pixel", fi.bytes_per_pixel);
    o.boolean("depth_stencil", fi.depth_stencil);
    o.boolean("is_srgb", fi.is_srgb);
    o.boolean("is_typeless", fi.is_typeless);
}

void write_planes(JsonBuilder &j, const ItemRecord &it)
{
    if (!it.has_desc || !format_info(it.desc.format).depth_stencil)
    {
        j.raw("null");
        return;
    }
    const FormatInfo &fi = format_info(it.desc.format);
    const DXGI_FORMAT inspected_view = it.has_view_format ? it.view_format : it.desc.format;
    const bool captured = (it.status == ItemStatus::Complete);
    const std::string plane_status = captured ? "captured_in_whole_subresource_raw" : "missing";
    const std::string plane_reason = captured ? "" : (it.reason.empty() ? "not_captured" : it.reason);

    JsonObj root(j);
    root.key_only("depth");
    {
        JsonObj d(j);
        d.boolean("raw_contains_bits", captured && fi.has_depth_plane);
        d.boolean("view_exposes", view_exposes_depth(inspected_view));
        d.str("view_plane_mask", format_info(inspected_view).view_plane_mask);
        d.str("status", plane_status);
        d.str("reason", plane_reason);
        d.str("layout", fi.plane_layout);
    }
    root.key_only("stencil");
    {
        JsonObj s(j);
        s.boolean("raw_contains_bits", captured && fi.has_stencil_plane);
        s.boolean("view_exposes", view_exposes_stencil(inspected_view));
        s.str("view_plane_mask", format_info(inspected_view).view_plane_mask);
        s.str("status", plane_status);
        s.str("reason", plane_reason);
        s.str("layout", fi.plane_layout);
    }
}

void write_item(JsonBuilder &j, const ItemRecord &it, bool raw_failed)
{
    JsonObj o(j);
    o.u64("item_id", it.item_id);
    o.str("role", it.role);
    o.str("stage", it.stage);
    o.str("slot_name", it.slot_name);
    o.slot_value("slot", it.has_slot, it.slot);
    o.str("view_kind", it.view_kind);
    o.key_only("view_id");
    if (it.has_view_id)
        j.str(hex_u64(it.view_id));
    else
        j.raw("null");
    o.key_only("view_format");
    if (it.has_view_format)
        write_format_desc(j, it.view_format);
    else
        j.raw("null");
    o.key_only("resource_id");
    if (it.has_resource_id)
        j.str(hex_u64(it.resource_id));
    else
        j.raw("null");

    o.key_only("descriptor");
    if (it.has_desc)
    {
        JsonObj d(j);
        d.key_only("format");
        write_format_desc(j, it.desc.format);
        d.u64("width", it.desc.width);
        d.u64("height", it.desc.height);
        d.u64("mip_levels", it.desc.mip_levels);
        d.u64("array_size", it.desc.array_size);
        d.u64("sample_count", it.desc.sample_count);
        d.u64("sample_quality", it.desc.sample_quality);
        d.u64("bind_flags", it.bind_flags);
        d.u64("misc_flags", it.misc_flags);
        d.u64("usage", it.usage);
    }
    else
    {
        j.raw("null");
    }

    o.key_only("copy_plan");
    {
        JsonObj cp(j);
        cp.boolean("accepted", it.plan.accepted);
        cp.str("plan_reason", it.plan.reason);
        cp.u64("bytes_per_pixel", it.plan.bytes_per_pixel);
        cp.boolean("depth_stencil", it.plan.depth_stencil);
        cp.boolean("requested_full_frame", it.plan.requested_full_frame);
        cp.key_only("requested_roi");
        if (it.plan.requested_full_frame)
            j.raw("null");
        else
            write_rect(j, it.plan.requested_roi);
        cp.boolean("whole_subresource_copy", it.plan.whole_subresource_copy);
        cp.boolean("has_src_box", !it.plan.whole_subresource_copy && it.plan.accepted);
        cp.key_only("src_box");
        if (!it.plan.whole_subresource_copy && it.plan.accepted)
        {
            JsonObj sb(j);
            sb.u64("left", it.plan.src_box.left);
            sb.u64("top", it.plan.src_box.top);
            sb.u64("front", it.plan.src_box.front);
            sb.u64("right", it.plan.src_box.right);
            sb.u64("bottom", it.plan.src_box.bottom);
            sb.u64("back", it.plan.src_box.back);
        }
        else
        {
            j.raw("null");
        }
        cp.key_only("copied_extent");
        write_rect(j, it.plan.copied_extent);
        cp.key_only("staging_extent");
        write_rect(j, it.plan.staging_rect);
        cp.boolean("cpu_crop_needed", it.plan.cpu_crop_needed);
        cp.key_only("cpu_crop_rect");
        write_rect(j, it.plan.cpu_crop_rect);
        cp.key_only("stored_extent");
        write_rect(j, it.plan.output_extent);
        cp.u64("staging_format", static_cast<std::uint64_t>(it.plan.staging_format));
    }

    o.key_only("result");
    {
        JsonObj r(j);
        r.str("status", item_status_name(it.status));
        r.str("reason", it.reason);
        const bool committed = !raw_failed && !it.raw_filename.empty() && it.status == ItemStatus::Complete;
        r.boolean("has_raw_file", committed);
        r.key_only("raw_file");
        if (committed)
            j.str(it.raw_filename);
        else
            j.raw("null");
        r.key_only("raw_size_bytes");
        if (it.status == ItemStatus::Complete)
            j.u64(it.raw_size_bytes);
        else
            j.raw("null");
        r.key_only("crc32");
        if (it.status == ItemStatus::Complete)
            j.u64(it.crc32);
        else
            j.raw("null");
        r.key_only("d3d11_mapped_row_pitch");
        if (it.status == ItemStatus::Complete)
            j.u64(it.mapped_row_pitch);
        else
            j.raw("null");
        r.key_only("stored_row_pitch");
        if (it.status == ItemStatus::Complete)
            j.u64(it.stored_row_pitch);
        else
            j.raw("null");
        r.str("raw_layout", "tightly_packed_rows_row0_first");
    }

    o.key_only("planes");
    write_planes(j, it);
}

void write_pre_snapshot(JsonBuilder &j, const PreMeta &m)
{
    JsonObj o(j);
    o.boolean("observed", m.observed);
    o.u64("match_path", m.match_path);
    o.key_only("slots");
    {
        JsonObj s(j);
        s.slot_value("color_srv_slot", true, m.color_srv_slot);
        s.slot_value("depth_srv_slot", true, m.depth_srv_slot);
        s.slot_value("motion_srv_slot", true, m.motion_srv_slot);
        s.slot_value("transparency_srv_slot", true, m.transparency_srv_slot);
        s.slot_value("aux_t7_srv_slot", true, m.aux_t7_srv_slot);
        s.slot_value("output_rtv_slot", true, m.output_rtv_slot);
    }
    o.key_only("interop");
    {
        JsonObj io(j);
        io.boolean("dx11on12", m.interop.dx11on12);
        io.boolean("gpu_only_transport", m.interop.gpu_only_transport);
    }
    o.str("macro_flags", m.macro_flags);
}

void write_post_snapshot(JsonBuilder &j, const PostMeta &m, bool manual)
{
    JsonObj o(j);
    o.boolean("observed", m.observed);
    o.key_only("frame_input");
    {
        JsonObj fi(j);
        fi.u64("render_w", m.render_w);
        fi.u64("render_h", m.render_h);
        fi.u64("display_w", m.display_w);
        fi.u64("display_h", m.display_h);
        fi.flt("jitter_x", m.jitter_x);
        fi.flt("jitter_y", m.jitter_y);
        fi.flt("motion_scale_x", m.motion_scale_x);
        fi.flt("motion_scale_y", m.motion_scale_y);
        fi.flt("frame_time_delta_ms", m.frame_time_delta_ms);
        fi.boolean("reset", m.reset);
        fi.boolean("use_reactive_mask", m.use_reactive_mask);
        fi.boolean("enable_sharpening", m.enable_sharpening);
        fi.flt("sharpness", m.sharpness);
        fi.flt("camera_near", m.camera_near);
        fi.flt("camera_far", m.camera_far);
        fi.flt("camera_fov_vertical", m.camera_fov_vertical);
        fi.boolean("camera_pose_valid", m.camera_pose_valid);
        fi.str("camera_position_source", m.camera_position_source);
        fi.boolean("camera_struct_valid", m.camera_struct_valid);
        fi.str("camera_struct_source", m.camera_struct_source);
        fi.boolean("camera_struct_orthographic", m.camera_struct_orthographic);
        fi.u64("camera_struct_camera_id", m.camera_struct_camera_id);
        fi.flt("camera_struct_fov_v_rad", m.camera_struct_fov_v_rad);
        fi.flt("camera_struct_aspect", m.camera_struct_aspect);
        fi.flt("camera_struct_near_z", m.camera_struct_near_z);
        fi.flt("camera_struct_far_z", m.camera_struct_far_z);
    }
    o.key_only("jitter");
    {
        JsonObj ji(j);
        ji.str("source", m.jitter_source);
        ji.u64("mode", m.jitter_mode);
        ji.boolean("delay", m.jitter_delay);
        ji.boolean("render_jitter_valid", m.render_jitter_valid);
    }
    o.key_only("route");
    {
        JsonObj r(j);
        r.str("backend_name", m.backend_name);
        if (!manual)
        {
            r.str("selected_version", m.selected_version);
            r.boolean("pq_chain_active", m.pq_chain_active);
            r.str("create_flags_hex", m.create_flags_hex);
        }
        r.u64("match_path", m.match_path);
        r.u64("match_token_candidates", m.match_token_candidates);
        r.u64("match_token_ghosts", m.match_token_ghosts);
        r.boolean("call_dims_mismatch", m.call_dims_mismatch);
        r.key_only("slots");
        {
            JsonObj s(j);
            s.slot_value("color_srv_slot", true, m.color_srv_slot);
            s.slot_value("depth_srv_slot", true, m.depth_srv_slot);
            s.slot_value("motion_srv_slot", true, m.motion_srv_slot);
            s.slot_value("transparency_srv_slot", true, m.transparency_srv_slot);
            s.slot_value("output_rtv_slot", true, m.output_rtv_slot);
        }
        r.key_only("interop");
        {
            JsonObj io(j);
            io.boolean("dx11on12", m.interop.dx11on12);
            io.boolean("gpu_only_transport", m.interop.gpu_only_transport);
        }
        r.str("macro_flags", m.macro_flags);
        r.key_only("output_target");
        if (m.has_output_target)
        {
            JsonObj ot(j);
            ot.str("resource_id", hex_u64(m.output_target_id));
            ot.key_only("descriptor");
            {
                JsonObj d(j);
                d.key_only("format");
                write_format_desc(j, m.output_target_desc.format);
                d.u64("width", m.output_target_desc.width);
                d.u64("height", m.output_target_desc.height);
                d.u64("mip_levels", m.output_target_desc.mip_levels);
                d.u64("array_size", m.output_target_desc.array_size);
                d.u64("sample_count", m.output_target_desc.sample_count);
            }
        }
        else
        {
            j.raw("null");
        }
    }
    o.str("macro_flags", m.macro_flags);
}

void write_manual(JsonBuilder &j,
                  JsonObj &root,
                  const Packet &pkt,
                  bool raw_failed,
                  const char *ft_status_override = nullptr,
                  std::size_t *out_ft_sum_off = nullptr,
                  std::size_t *out_ft_sum_len = nullptr)
{
    const auto &m = pkt.manual;
    const auto &a = pkt.pre_meta;
    const auto &b = pkt.post_meta;
    const bool known = a.observed && b.observed && a.has_instance_key && b.has_instance_key &&
        a.has_render_generation && b.has_render_generation && a.has_frame_index && b.has_frame_index;
    // 2027-01-02：缺帧不能掩盖已知的实例或代次冲突；0 帧是否有效只看显式有效位。
    const bool conflict = (a.has_instance_key && a.instance_key != m.match) ||
        (b.has_instance_key && b.instance_key != m.match) ||
        (a.has_render_generation && a.render_generation != m.generation) ||
        (b.has_render_generation && b.render_generation != m.generation) ||
        (a.has_frame_index && b.has_frame_index && a.frame_index != b.frame_index);
    const bool same = known && !conflict;
    const bool instance_ok = m.instance && m.match == m.instance && m.instance == m.post_instance;
    bool dims_known = b.observed && b.render_w && b.render_h && b.display_w && b.display_h && b.has_output_target;
    bool dims_conflict = b.call_dims_mismatch || (b.has_output_target &&
        ((b.display_w && b.output_target_desc.width != b.display_w) ||
         (b.display_h && b.output_target_desc.height != b.display_h)));
    bool partial = false;
    for (const auto &it : pkt.items)
    {
        const bool transparency = it.role == "pre_selection_transparency_srv" ||
                                  it.role == "post_selection_input_transparency";
        const bool is_aux_t7 = it.role == "pre_selection_aux_t7_srv";
        // 2027-01-02（Issue #58）：诊断固定槽位布局会主动读取 t4/t7，未绑定 SRV 不应降级整包；
        // 保留 post_selection_input_transparency 既有判定，不掩盖非 Complete 或 !has_desc 的真实异常。
        if ((transparency && it.reason == "slot_not_configured") ||
            (it.role == "pre_selection_transparency_srv" && it.reason == "no_bound_srv") ||
            (is_aux_t7 && (it.reason == "slot_not_configured" || it.reason == "no_bound_srv")) ||
            (it.role == "pre_selection_dsv" && it.reason == "no_bound_dsv") ||
            (it.role == "pre_selection_live_dsv_depth" && it.reason == "no_live_dsv_copy_observed")) continue;
        if (it.status != ItemStatus::Complete) partial = true;
        if (!it.has_desc) dims_known = false;
        // aux_t7 在非 1.0x 渲染比例下可能为输出尺寸，仅跳过 dims_conflict 检查避免误报。
        else if (!is_aux_t7 &&
                 ((b.render_w && it.desc.width != b.render_w) ||
                  (b.render_h && it.desc.height != b.render_h))) dims_conflict = true;
    }
    root.u64("request_id", 1);
    root.key_only("requested_roi");
    write_rect(j, m.roi);
    root.str("capture_status", raw_failed ? "write_failed" :
             partial && pkt.event_status == "complete" ? "partial" : pkt.event_status);
    root.str("writer", raw_failed ? "raw_commit_failed" : "committed"); // 只有最后一次原子改名成功时外界才能读到此文件。
    root.boolean("claimed", m.claimed);
    root.opt_u64("claim_ms", m.claimed, m.claim_ms);
    root.opt_u64("dispatch_ms", m.returned, m.dispatch_ms);
    root.boolean("claim_focus", m.focus);
    root.boolean("pre_valid", a.observed);
    root.boolean("post_valid", b.observed);
    if (a.observed) root.boolean("dsv_bound", m.dsv_bound); else root.null_value("dsv_bound");
    root.boolean("dispatch_returned", m.returned);
    if (m.returned)
    {
        root.boolean("dispatch_ok", m.ok);
        root.boolean("dispatch_focus", m.return_focus);
    }
    else
    {
        root.null_value("dispatch_ok");
        root.null_value("dispatch_focus");
    }
    root.opt_u64("match_inst", m.claimed, m.match);
    root.opt_u64("call_instance", m.claimed, m.instance);
    root.opt_u64("call_generation", m.claimed, m.generation);
    root.opt_u64("post_call_instance", b.observed, m.post_instance);
    auto identity = [&](const char *key, const auto &obs)
    {
        root.key_only(key);
        JsonObj obj(j);
        obj.opt_u64("instance", obs.has_instance_key, obs.instance_key);
        obj.opt_u64("generation", obs.has_render_generation, obs.render_generation);
        obj.opt_u64("frame", obs.has_frame_index, obs.frame_index);
    };
    identity("a_identity", a);
    identity("b_identity", b);
    root.str("ab_identity", conflict ? "mismatch" : known ? "match" : "unknown");
    const bool instance_conflict = (m.instance && m.match && m.instance != m.match) ||
        (m.post_instance && m.match && m.post_instance != m.match) ||
        (m.instance && m.post_instance && m.instance != m.post_instance);
    root.str("instance_status", instance_conflict ? "mismatch" : instance_ok ? "match" : "unknown");
    root.str("dimensions", dims_conflict ? "mismatch" : dims_known ? "match" : "unknown");
    const char *reason = nullptr;
    if (m.frame_trace_enabled)
    {
        const std::string ft_status = raw_failed
            ? std::string(ft_status_override != nullptr ? ft_status_override : "write_failed")
            : (m.has_trace_capture ? std::string("committed") : m.frame_trace_status);
        const bool ft_committed = !raw_failed && m.has_trace_capture && ft_status == "committed";
        const bool trace_timing_ok = m.arm_ms_valid && m.arm_ms <= kRequestLifetimeMs &&
                                     m.trace_ms_valid && m.trace_ms <= kTraceLifetimeMs;
        const bool dispatch_delta_ok = m.returned && m.dispatch_ms >= m.claim_ms &&
                                       (m.dispatch_ms - m.claim_ms) <= kRequestLifetimeMs;
        const char *fail_why = pkt.event_reason.empty() ? "trace_timing_invalid" : pkt.event_reason.c_str();
        reason = !m.claimed || !m.focus || !trace_timing_ok ? fail_why :
            !m.returned ? "missing_receipt" : !m.return_focus ? "focus_changed" :
            !dispatch_delta_ok ? "dispatch_late" : !m.ok ? "dispatch_false" :
            !same || !instance_ok ? "identity_unconfirmed" : !dims_known || dims_conflict ? "dimensions_unconfirmed" :
            pkt.event_status != "complete" || partial ? "capture_incomplete" :
            !ft_committed ? "frame_trace_incomplete" : nullptr;
        root.key_only("frame_trace");
        {
            JsonObj ft(j);
            ft.boolean("enabled", true);
            ft.str("status", ft_status);
            ft.key_only("file");
            if (ft_committed)
                j.str(make_event_prefix(pkt.event_id) + "_frame_trace.jsonl");
            else
                j.raw("null");
            // 预留三个仅在流式写盘完成后才能确定的字段位置（Note 1）；回滚态均为 null。
            ft.pre();
            const std::size_t sum_off = j.text.size();
            j.raw("\"size_bytes\": null, \"crc32\": null, \"writer_truncated\": null");
            const std::size_t sum_len = j.text.size() - sum_off;
            if (ft_committed && out_ft_sum_off != nullptr && out_ft_sum_len != nullptr)
            {
                *out_ft_sum_off = sum_off;
                *out_ft_sum_len = sum_len;
            }
            ft.key_only("anchor_identity");
            if (!m.anchor_identity_valid)
                j.raw("null");
            else
            {
                JsonObj aid(j);
                aid.u64("match", m.anchor_match);
                aid.u64("generation", m.anchor_generation);
                aid.u64("instance", m.anchor_instance);
            }
            ft.opt_u64("anchor_present_epoch", m.anchor_present_epoch_valid, m.anchor_present_epoch);
            ft.opt_u64("capture_present_epoch", m.capture_present_epoch_valid, m.capture_present_epoch);
            ft.opt_u64("arm_ms", m.arm_ms_valid, m.arm_ms);
            ft.opt_u64("trace_ms", m.trace_ms_valid, m.trace_ms);
            ft.u64("total_events_seen", m.trace_stats.total_events_seen);
            ft.u64("recorded_events", m.trace_stats.recorded_events);
            ft.u64("filtered_events", m.trace_stats.filtered_events);
            ft.u64("dropped_events", m.trace_stats.dropped_events);
            ft.u64("deferred_cmd_lists", m.trace_stats.deferred_cmd_lists);
            ft.boolean("capture_truncated", m.trace_stats.capture_truncated);
        }
    }
    else
    {
        reason = !m.claimed || !m.focus || m.claim_ms > kRequestLifetimeMs ? pkt.event_reason.c_str() :
            !m.returned ? "missing_receipt" : !m.return_focus ? "focus_changed" :
            m.dispatch_ms > kRequestLifetimeMs ? "dispatch_late" : !m.ok ? "dispatch_false" :
            !same || !instance_ok ? "identity_unconfirmed" : !dims_known || dims_conflict ? "dimensions_unconfirmed" :
            pkt.event_status != "complete" || partial ? "capture_incomplete" : nullptr;
    }
    root.boolean("scene_eligible", !raw_failed && !reason);
    root.str("scene_reason", raw_failed ? "raw_commit_failed" : reason ? reason : "machine_conditions_only");
    root.null_value("ngx_effective");
    root.key_only("ffx_wrapper_pre_dispatch");
    if (!b.observed) j.raw("null");
    else
    {
        JsonObj w(j);
        w.str("selected_version", b.selected_version);
        w.boolean("pq_chain_active", b.pq_chain_active);
        w.str("create_flags_hex", b.create_flags_hex);
    }
}

std::string build_metadata_json(const Packet &pkt,
                                bool raw_failed = false,
                                const char *ft_status_override = nullptr,
                                std::size_t *out_ft_sum_off = nullptr,
                                std::size_t *out_ft_sum_len = nullptr)
{
    try
    {
        JsonBuilder j;
        {
            JsonObj root(j);
            root.str("schema", pkt.manual.owner ? "research_capture.manual.v1" : "research_capture.m1.v1");
            if (pkt.manual.owner)
                write_manual(j, root, pkt, raw_failed, ft_status_override, out_ft_sum_off, out_ft_sum_len);
            root.u64("session_id", pkt.session_id);
            root.u64("event_id", pkt.event_id);
            root.str("status", raw_failed ? "write_failed" : pkt.event_status);
            root.str("reason", raw_failed ? "raw_commit_failed" : pkt.event_reason);

            root.key_only("coordinate_convention");
            {
                JsonObj cc(j);
                cc.str("requested_roi_origin", "top_left_zero_based_render_pixels");
                cc.str("x_axis", "right");
                cc.str("y_axis", "down");
                cc.str("raw_row_order", "memory_row_0_first_row_major");
                cc.boolean("vertical_flip_applied", false);
                cc.str("derivation", "none_raw_gpu_bytes_no_format_conversion");
            }

            root.key_only("identity");
            {
                JsonObj id(j);
                const bool has_inst = (pkt.pre_meta.observed && pkt.pre_meta.has_instance_key) ||
                                      (pkt.post_meta.observed && pkt.post_meta.has_instance_key);
                const std::uint64_t inst = (pkt.pre_meta.observed && pkt.pre_meta.has_instance_key)
                                               ? pkt.pre_meta.instance_key
                                               : pkt.post_meta.instance_key;
                const bool has_gen = (pkt.pre_meta.observed && pkt.pre_meta.has_render_generation) ||
                                     (pkt.post_meta.observed && pkt.post_meta.has_render_generation);
                const std::uint64_t gen = (pkt.pre_meta.observed && pkt.pre_meta.has_render_generation)
                                              ? pkt.pre_meta.render_generation
                                              : pkt.post_meta.render_generation;
                const bool has_frame = (pkt.pre_meta.observed && pkt.pre_meta.has_frame_index) ||
                                       (pkt.post_meta.observed && pkt.post_meta.has_frame_index);
                const std::uint64_t frame = (pkt.pre_meta.observed && pkt.pre_meta.has_frame_index)
                                                ? pkt.pre_meta.frame_index
                                                : pkt.post_meta.frame_index;
                id.opt_u64("instance_key", has_inst, inst);
                id.opt_u64("render_generation", has_gen, gen);
                id.opt_u64("frame_index", has_frame, frame);
                id.u64("event_id", pkt.event_id);
            }

            root.key_only("snapshots");
            {
                JsonObj snap(j);
                snap.key_only("pre_selection");
                write_pre_snapshot(j, pkt.pre_meta);
                snap.key_only("post_selection");
                write_post_snapshot(j, pkt.post_meta, pkt.manual.owner != 0);
            }

            root.key_only("consistency");
            {
                JsonObj c(j);
                c.boolean("pre_observed", pkt.pre_meta.observed);
                c.boolean("post_observed", pkt.post_meta.observed);
                c.key_only("color_resource_same_pre_srv_vs_actual");
                if (pkt.has_pre_color_res && pkt.has_post_color_res)
                    j.boolean(pkt.pre_color_res == pkt.post_color_res);
                else
                    j.raw("null");
                c.key_only("depth_srv_resource_equals_actual_depth");
                if (pkt.has_pre_depth_res && pkt.has_post_depth_res)
                    j.boolean(pkt.pre_depth_res == pkt.post_depth_res);
                else
                    j.raw("null");
                c.key_only("dsv_resource_equals_actual_depth");
                if (pkt.has_pre_dsv_res && pkt.has_post_depth_res)
                    j.boolean(pkt.pre_dsv_res == pkt.post_depth_res);
                else
                    j.raw("null");
                c.key_only("depth_selection_changed");
                if (pkt.has_pre_depth_res && pkt.has_pre_dsv_res && pkt.has_post_depth_res)
                    j.boolean(pkt.pre_depth_res != pkt.post_depth_res);
                else
                    j.raw("null");
                const bool has_live_dsv_item = std::any_of(
                    pkt.items.begin(), pkt.items.end(),
                    [](const ItemRecord &it) { return it.role == "pre_selection_live_dsv_depth"; });
                c.key_only("live_dsv_copy_source_observed");
                if (has_live_dsv_item)
                    j.boolean(pkt.manual.live_dsv_copy_source_observed);
                else
                    j.raw("null");
                c.key_only("live_dsv_copy_source_id");
                if (has_live_dsv_item && pkt.manual.live_dsv_copy_source_observed)
                    j.str(hex_u64(pkt.manual.live_dsv_copy_source_id));
                else
                    j.raw("null");
                c.key_only("notes");
                {
                    j.raw("[");
                    bool first_note = true;
                    auto add_note = [&](const char *note)
                    {
                        if (!first_note)
                            j.raw(", ");
                        first_note = false;
                        j.str(note);
                    };
                    if (!pkt.pre_meta.observed)
                        add_note("missing_pre_selection_observation");
                    if (!pkt.post_meta.observed)
                        add_note("missing_post_selection_observation");
                    if (pkt.pre_meta.observed && !pkt.has_pre_dsv_res)
                        add_note(pkt.manual.dsv_bound ? "bound_dsv_unreadable" : "no_bound_dsv_observed");
                    if (has_live_dsv_item && !pkt.manual.live_dsv_copy_source_observed)
                        add_note("no_live_dsv_copy_observed");
                    if (pkt.manual.frame_trace_enabled && pkt.manual.live_dsv_copy_truncated)
                        add_note("live_dsv_copy_truncated");
                    j.raw("]");
                }
            }

            root.key_only("interop");
            {
                JsonObj io(j);
                io.boolean("dx11on12", pkt.pre_meta.interop.dx11on12 || pkt.post_meta.interop.dx11on12);
                io.boolean("gpu_only_transport", pkt.pre_meta.interop.gpu_only_transport ||
                                                  pkt.post_meta.interop.gpu_only_transport);
            }
            root.str("macro_flags", !pkt.pre_meta.macro_flags.empty() ? pkt.pre_meta.macro_flags
                                                                      : pkt.post_meta.macro_flags);

            root.key_only("items");
            {
                j.raw("[");
                for (std::size_t i = 0; i < pkt.items.size(); ++i)
                {
                    if (i != 0)
                        j.raw(", ");
                    write_item(j, pkt.items[i], raw_failed);
                }
                j.raw("]");
            }
        }
        if (j.failed) return {};
        return std::move(j.text);
    }
    catch (...)
    {
        if (pkt.manual.owner) return {};
        return "{\"schema\":\"research_capture.m1.v1\",\"status\":\"metadata_serialization_failed\"}";
    }
}

WriterJob make_metadata_only_job(const Packet &pkt)
{
    WriterJob job;
    job.session_id = pkt.session_id;
    job.event_id = pkt.event_id;
    const std::string prefix = make_event_prefix(pkt.event_id);
    job.meta_full_path = join_wide(pkt.output_dir, ascii_to_wide(prefix + "_meta.json"));
    job.meta_json = build_metadata_json(pkt);
    return job;
}

// 2027-01-02：只有领取者、过期裁决者或唯一收割者可交付。普通停机独占收尾，不再开放领取。
void submit_manual(Packet &pkt) noexcept
{
    const Control owner = pkt.manual.owner;
    const bool draining = stage(owner) == Phase::Stopping;
    if (!draining && !transition(owner, Phase::Writing)) return;
    const auto writing = tagged(owner, Phase::Writing);
    try
    {
        WriterJob job;
        job.session_id = pkt.session_id;
        job.event_id = pkt.event_id;
        const std::string prefix = make_event_prefix(pkt.event_id);
        job.meta_full_path = join_wide(pkt.output_dir, ascii_to_wide(prefix + "_meta.json"));
        job.has_frame_trace = pkt.manual.frame_trace_enabled && pkt.manual.has_trace_capture;
        job.meta_json = build_metadata_json(
            pkt, false, nullptr,
            job.has_frame_trace ? &job.ft_summary_offset : nullptr,
            job.has_frame_trace ? &job.ft_summary_len : nullptr);
        job.writing = writing;
        for (auto &it : pkt.items)
        {
            if (it.status != ItemStatus::Complete || it.raw_filename.empty()) continue;
            job.raw_files.push_back({ it.raw_filename, join_wide(pkt.output_dir, ascii_to_wide(it.raw_filename)),
                                      std::move(it.raw) });
        }
        // 2027-01-02（Note 1）：同一份不可变观测预制成功与回滚终态。回滚后全部 raw_file 与
        // frame_trace.file 均为 null，size_bytes/crc32/writer_truncated 均为 null。
        if ((!job.raw_files.empty() || job.has_frame_trace) && !job.meta_json.empty())
            job.raw_failure_json = build_metadata_json(pkt, true, "write_failed");
        if (job.has_frame_trace && !job.meta_json.empty())
        {
            job.serialize_failure_json = build_metadata_json(pkt, true, "serialize_failed");
            job.frame_trace_filename = prefix + "_frame_trace.jsonl";
            job.frame_trace_full_path = join_wide(pkt.output_dir, ascii_to_wide(job.frame_trace_filename));
            job.frame_trace = std::move(pkt.manual.trace_capture);
            pkt.manual.has_trace_capture = false;
            job.frame_trace_targets.color_id = pkt.has_post_color_res ? pkt.post_color_res : 0;
            job.frame_trace_targets.depth_id = pkt.has_post_depth_res ? pkt.post_depth_res : 0;
            job.frame_trace_targets.motion_id = pkt.has_post_motion_res ? pkt.post_motion_res : 0;
            // 2027-01-02（Issue #58）：post 未传入 transparency 时回退 pre 观察到的 t4 ID，
            // 以便在 frame_trace.jsonl 中索引全部读写 t4/t7 的上游 Pass。
            job.frame_trace_targets.transparency_id =
                pkt.has_post_transparency_res ? pkt.post_transparency_res
                : (pkt.has_pre_transparency_res ? pkt.pre_transparency_res : 0);
            job.frame_trace_targets.aux_t7_id =
                pkt.has_pre_aux_t7_res ? pkt.pre_aux_t7_res : 0;
            job.frame_trace_targets.output_id = pkt.post_meta.has_output_target ? pkt.post_meta.output_target_id : 0;
            job.frame_trace_targets.display_w = pkt.post_meta.display_w;
            job.frame_trace_targets.display_h = pkt.post_meta.display_h;
            job.frame_trace_targets.capture_trigger_draw_present =
                (pkt.post_meta.render_w != 0 &&
                 pkt.post_meta.render_w == pkt.post_meta.display_w &&
                 pkt.post_meta.render_h == pkt.post_meta.display_h);
#if defined(RESEARCH_CAPTURE_TEST)
            job.frame_trace_max_bytes = g_test_frame_trace_max_bytes.exchange(
                research_frame_trace::kMaxTraceJsonlBytes, std::memory_order_acq_rel);
#endif
        }
        const bool need_fail_json = !job.raw_files.empty() || job.has_frame_trace;
        const bool fail_json_ok = !need_fail_json || !job.raw_failure_json.empty();
        const bool ft_json_ok = !job.has_frame_trace ||
                                (!job.serialize_failure_json.empty() && job.ft_summary_len > 0);
        if (!job.meta_json.empty() && fail_json_ok && ft_json_ok &&
            enqueue_writer_job(std::move(job))) return;
    }
    catch (...) {}
    ++g_stats.not_enqueued;
    if (!draining) transition(writing, Phase::Terminal);
}

void init_manual(Packet &p, Control owner)
{
    p.manual.owner = owner;
    p.manual.roi = g_request.roi;
    p.manual.frame_trace_enabled = g_request.frame_trace;
    p.session_id = owner >> 8;
    p.event_id = 1;
    p.output_dir = render_state().config.output_dir;
    p.active = true;
    ++g_stats.events_requested;
}

void manual_poll(Control word, std::uintptr_t &qualified) noexcept
{
    if (stage(word) == Phase::Pending)
    {
        const bool expired = now_ms() - g_request.tick > kRequestLifetimeMs;
        if (!expired && foreground_window() == g_request.window) return;
        if (!transition(word, Phase::Claimed)) return;
        const auto owner = tagged(word, Phase::Claimed);
        try
        {
            Packet failed;
            init_manual(failed, owner);
            if (failed.manual.frame_trace_enabled)
                failed.manual.frame_trace_status = "aborted";
            failed.event_status = "rejected";
            failed.event_reason = expired ? "request_expired" : "focus_changed";
            ++g_stats.events_failed;
            submit_manual(failed);
        }
        catch (...)
        {
            ++g_stats.not_enqueued;
            transition(owner, Phase::Terminal);
        }
        return;
    }
    if (stage(word) == Phase::Tracing)
    {
        const std::uint64_t now = now_ms();
        const std::uint64_t start_tick = g_trace_anchor.start_tick.load(std::memory_order_acquire);
        // 2027-01-02（Note 2）：防时钟回拨导致无符号减法下溢误判超时。
        const bool expired = (now >= start_tick) && (now - start_tick > kTraceLifetimeMs);
        if (!expired && foreground_window() == g_request.window) return;
        if (!transition(word, Phase::Claimed)) return;
        research_frame_trace::abort_frame();
        const auto owner = tagged(word, Phase::Claimed);
        try
        {
            Packet failed;
            init_manual(failed, owner);
            failed.manual.frame_trace_enabled = true;
            failed.manual.frame_trace_status = "aborted";
            failed.manual.arm_ms_valid = true;
            failed.manual.arm_ms = g_trace_anchor.arm_ms.load(std::memory_order_acquire);
            failed.manual.trace_ms_valid = (now >= start_tick);
            failed.manual.trace_ms = (now >= start_tick) ? (now - start_tick) : 0;
            failed.manual.anchor_identity_valid = true;
            failed.manual.anchor_match = g_trace_anchor.match_inst.load(std::memory_order_acquire);
            failed.manual.anchor_generation = g_trace_anchor.generation.load(std::memory_order_acquire);
            failed.manual.anchor_instance = g_trace_anchor.instance.load(std::memory_order_acquire);
            failed.manual.anchor_present_epoch_valid = true;
            failed.manual.anchor_present_epoch = g_trace_anchor.anchor_present_epoch.load(std::memory_order_acquire);
            failed.event_status = "rejected";
            failed.event_reason = expired ? "trace_expired" : "focus_changed";
            ++g_stats.events_failed;
            submit_manual(failed);
        }
        catch (...)
        {
            ++g_stats.not_enqueued;
            transition(owner, Phase::Terminal);
        }
        return;
    }
#if defined(RESEARCH_CAPTURE_TEST)
    if (!g_sample_ready.load()) return;
    const auto input = g_sample;
    g_window = input.owned ? input.window : 0;
#endif
    const auto before = foreground_window();
    unsigned keys = 0;
    if (before)
    {
#if defined(RESEARCH_CAPTURE_TEST)
        ++g_key_reads;
        keys = input.valid ? input.keys : 0;
        g_window = input.after;
#else
        if (GetAsyncKeyState(VK_CONTROL) & 0x8000) keys |= 4;
        if (GetAsyncKeyState(VK_SHIFT) & 0x8000) keys |= 2;
        if (GetAsyncKeyState(VK_F11) & 0x8000) keys |= 1;
#endif
    }
    const bool valid = before && foreground_window() == before;
    const bool issue = valid && qualified == before && keys == 7;
    qualified = valid && keys == 6 ? before : 0;
    if (issue)
    {
        const auto &cfg = render_state().config;
        g_request = { now_ms(), before, cfg.roi, cfg.frame_trace };
        if (transition(word, Phase::Pending)) ++g_stats.requests;
    }
#if defined(RESEARCH_CAPTURE_TEST)
    g_sample_ready = false;
#endif
}

void enqueue_metadata_only(Packet &pkt) noexcept
{
    if (pkt.manual.owner) return submit_manual(pkt);
    try
    {
        WriterJob job = make_metadata_only_job(pkt);
        (void)enqueue_writer_job(std::move(job));
    }
    catch (...)
    {
        g_stats.writer_failed.fetch_add(1, std::memory_order_relaxed);
    }
}

void clear_packet_com(Packet &pkt) noexcept
{
    // 2027-01-02：释放可能回调驱动；停机后不再主动清剩余引用，由进程回收。
    for (ItemRecord &it : pkt.items)
    {
        if (stopped()) return;
        it.staging.Reset();
    }
    if (!stopped()) pkt.manual.depth_copy_sources.clear_unless_detached();
    if (!stopped()) pkt.event_query.Reset();
    if (!stopped()) pkt.context.Reset();
    if (!stopped()) pkt.device.Reset();
    if (!stopped())
    {
        pkt.manual.trace_capture.reset();
        pkt.manual.has_trace_capture = false;
    }
}

void abandon_packet_locked(RenderState &rs,
                           ItemStatus item_status,
                           const std::string &event_status,
                           const std::string &reason,
                           bool count_event_failure = true)
{
    Packet &pkt = rs.packet;
    if (!pkt.active || stopped())
        return;
    for (ItemRecord &it : pkt.items)
    {
        if (!it.final_counted)
            mark_item_final(it, item_status, reason);
    }
    pkt.event_status = event_status;
    pkt.event_reason = reason;
    if (count_event_failure)
        g_stats.events_failed.fetch_add(1, std::memory_order_relaxed);
    enqueue_metadata_only(pkt);
    clear_packet_com(pkt);
    if (!stopped()) pkt = Packet {};
}

void fill_pre_meta(PreMeta &m, const PreSelectionObservation &obs, const InteropState &interop)
{
    m.observed = true;
    m.has_instance_key = obs.has_instance_key;
    m.instance_key = obs.instance_key;
    m.has_render_generation = obs.has_render_generation;
    m.render_generation = obs.render_generation;
    m.has_frame_index = obs.has_frame_index;
    m.frame_index = obs.frame_index;
    m.match_path = obs.match_path;
    m.color_srv_slot = obs.color_srv_slot;
    m.depth_srv_slot = obs.depth_srv_slot;
    m.motion_srv_slot = obs.motion_srv_slot;
    m.transparency_srv_slot = obs.transparency_srv_slot;
    m.aux_t7_srv_slot = obs.aux_t7_srv_slot;
    m.output_rtv_slot = obs.output_rtv_slot;
    m.interop = interop;
    m.macro_flags = obs.macro_flags;
}

void fill_post_meta(PostMeta &m, const PostSelectionObservation &obs, const InteropState &interop)
{
    m.observed = true;
    m.render_w = obs.render_w;
    m.render_h = obs.render_h;
    m.display_w = obs.display_w;
    m.display_h = obs.display_h;
    m.jitter_x = obs.jitter_x;
    m.jitter_y = obs.jitter_y;
    m.motion_scale_x = obs.motion_scale_x;
    m.motion_scale_y = obs.motion_scale_y;
    m.frame_time_delta_ms = obs.frame_time_delta_ms;
    m.reset = obs.reset;
    m.use_reactive_mask = obs.use_reactive_mask;
    m.enable_sharpening = obs.enable_sharpening;
    m.sharpness = obs.sharpness;
    m.camera_near = obs.camera_near;
    m.camera_far = obs.camera_far;
    m.camera_fov_vertical = obs.camera_fov_vertical;
    m.camera_pose_valid = obs.camera_pose_valid;
    m.camera_struct_valid = obs.camera_struct_valid;
    m.camera_struct_orthographic = obs.camera_struct_orthographic;
    m.camera_struct_camera_id = obs.camera_struct_camera_id;
    m.camera_struct_fov_v_rad = obs.camera_struct_fov_v_rad;
    m.camera_struct_aspect = obs.camera_struct_aspect;
    m.camera_struct_near_z = obs.camera_struct_near_z;
    m.camera_struct_far_z = obs.camera_struct_far_z;
    m.camera_position_source = obs.camera_position_source;
    m.camera_struct_source = obs.camera_struct_source;
    m.jitter_source = obs.jitter_source;
    m.jitter_mode = obs.jitter_mode;
    m.jitter_delay = obs.jitter_delay;
    m.render_jitter_valid = obs.render_jitter_valid;
    m.match_path = obs.match_path;
    m.match_token_candidates = obs.match_token_candidates;
    m.match_token_ghosts = obs.match_token_ghosts;
    m.has_instance_key = obs.has_instance_key;
    m.instance_key = obs.instance_key;
    m.has_render_generation = obs.has_render_generation;
    m.render_generation = obs.render_generation;
    m.has_frame_index = obs.has_frame_index;
    m.frame_index = obs.frame_index;
    m.color_srv_slot = obs.color_srv_slot;
    m.depth_srv_slot = obs.depth_srv_slot;
    m.motion_srv_slot = obs.motion_srv_slot;
    m.transparency_srv_slot = obs.transparency_srv_slot;
    m.output_rtv_slot = obs.output_rtv_slot;
    m.call_dims_mismatch = obs.call_dims_mismatch;
    m.backend_name = obs.backend_name;
    m.selected_version = obs.selected_version;
    m.pq_chain_active = obs.pq_chain_active;
    m.create_flags_hex = obs.create_flags_hex;
    m.macro_flags = obs.macro_flags;
    m.interop = interop;
    if (obs.output_target != nullptr)
    {
        D3D11_TEXTURE2D_DESC td {};
        obs.output_target->GetDesc(&td);
        m.has_output_target = true;
        m.output_target_id = reinterpret_cast<std::uint64_t>(obs.output_target);
        m.output_target_desc.format = td.Format;
        m.output_target_desc.width = td.Width;
        m.output_target_desc.height = td.Height;
        m.output_target_desc.mip_levels = td.MipLevels;
        m.output_target_desc.array_size = td.ArraySize;
        m.output_target_desc.sample_count = td.SampleDesc.Count;
        m.output_target_desc.sample_quality = td.SampleDesc.Quality;
        m.output_target_desc.is_texture_2d = true;
    }
}

bool copy_texture_desc(ID3D11Texture2D *tex, TextureDescSnapshot &desc, UINT &bind_flags,
                       UINT &misc_flags, UINT &usage) noexcept
{
    if (tex == nullptr)
        return false;
    D3D11_TEXTURE2D_DESC td {};
    tex->GetDesc(&td);
    desc.format = td.Format;
    desc.width = td.Width;
    desc.height = td.Height;
    desc.mip_levels = td.MipLevels;
    desc.array_size = td.ArraySize;
    desc.sample_count = td.SampleDesc.Count;
    desc.sample_quality = td.SampleDesc.Quality;
    desc.is_texture_2d = true;
    bind_flags = td.BindFlags;
    misc_flags = td.MiscFlags;
    usage = td.Usage;
    return true;
}

void init_requested_plan(ItemRecord &item, bool use_roi, const RoiRect &roi)
{
    // 2027-01-01（代码审核 m2）：在任何拒绝路径之前先保留调用方请求的整帧/ROI，
    // 避免 null view / 非法描述符等早退路径在元数据里误报 requested_full_frame=true。
    item.plan.requested_full_frame = !use_roi;
    if (use_roi)
        item.plan.requested_roi = roi;
}

bool create_staging_and_copy(ItemRecord &item, ID3D11Device *dev, ID3D11DeviceContext *ctx,
                             ID3D11Texture2D *src_tex, bool test_fail_staging)
{
    if (test_fail_staging)
    {
        // 仅 E1 失败注入：不创建 staging、不发出复制，验证失败路径不泄漏且不产出 raw。
        mark_item_final(item, ItemStatus::FailedCreateStaging,
                        "create_staging_failed:injected_for_test");
        return false;
    }
    D3D11_TEXTURE2D_DESC sd {};
    sd.Width = item.plan.staging_width;
    sd.Height = item.plan.staging_height;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.Format = item.plan.staging_format;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    if (stopped()) return false;
    const HRESULT hr = dev->CreateTexture2D(&sd, nullptr, item.staging.GetAddressOf());
    if (stopped()) return false;
    if (FAILED(hr) || item.staging == nullptr)
    {
        // 失败返回路径显式释放可能已被部分设置的暂存指针，避免引用计数泄漏。
        item.staging.Reset();
        item.issued_copy = false;
        mark_item_final(item, ItemStatus::FailedCreateStaging, "create_staging_failed:" + hex_hr(hr));
        return false;
    }
    // 深度/模板必须 pSrcBox=nullptr 整子资源复制；颜色/运动 ROI 用显式 D3D11_BOX。
    ctx->CopySubresourceRegion(item.staging.Get(),
                               0,
                               0,
                               0,
                               0,
                               src_tex,
                               0,
                               item.plan.whole_subresource_copy ? nullptr : &item.plan.src_box);
    item.issued_copy = true;
    return true;
}

std::size_t append_view_item(Packet &pkt,
                             bool use_roi,
                             const RoiRect &roi,
                             ID3D11Device *dev,
                             ID3D11DeviceContext *ctx,
                             ID3D11ShaderResourceView *srv,
                             ID3D11DepthStencilView *dsv,
                             const char *role,
                             const char *stage,
                             const char *slot_name,
                             bool has_slot,
                             std::uint32_t slot,
                             const char *null_reason,
                             bool allow_copy,
                             bool test_fail_staging)
{
    ItemRecord item;
    item.item_id = pkt.next_item_id++;
    item.role = role;
    item.stage = stage;
    item.slot_name = slot_name;
    item.has_slot = has_slot;
    item.slot = slot;
    item.view_kind = (dsv != nullptr || std::strcmp(role, "pre_selection_dsv") == 0) ? "dsv" : "srv";
    init_requested_plan(item, use_roi, roi);
    g_stats.items_requested.fetch_add(1, std::memory_order_relaxed);

    auto push_and_return = [&]() -> std::size_t
    {
        pkt.items.push_back(std::move(item));
        return pkt.items.size() - 1;
    };

    if (has_slot && slot >= 128u)
    {
        mark_item_final(item, ItemStatus::RejectedInvalidSlot, "srv_slot_out_of_range");
        return push_and_return();
    }
    if (srv == nullptr && dsv == nullptr)
    {
        mark_item_final(item, ItemStatus::RejectedNullView, null_reason != nullptr ? null_reason : "null_bound_view");
        return push_and_return();
    }

    if (dsv != nullptr)
    {
        item.has_view_id = true;
        item.view_id = reinterpret_cast<std::uint64_t>(dsv);
        D3D11_DEPTH_STENCIL_VIEW_DESC vd {};
        dsv->GetDesc(&vd);
        item.has_view_format = true;
        item.view_format = vd.Format;
    }
    if (srv != nullptr)
    {
        // 同时存在时以 SRV 为主（DSV 只在 pre_selection_dsv 传 dsv 参数）。
        if (!item.has_view_id)
        {
            item.has_view_id = true;
            item.view_id = reinterpret_cast<std::uint64_t>(srv);
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC vd {};
        srv->GetDesc(&vd);
        item.has_view_format = true;
        item.view_format = vd.Format;
    }

    ID3D11Resource *res = nullptr;
    if (dsv != nullptr && srv == nullptr)
        dsv->GetResource(&res);
    else
        srv->GetResource(&res);
    if (res == nullptr)
    {
        mark_item_final(item, ItemStatus::RejectedNullView, "view_has_no_resource");
        return push_and_return();
    }
    ComPtr<ID3D11Texture2D> tex;
    const HRESULT qi = res->QueryInterface(IID_PPV_ARGS(tex.GetAddressOf()));
    res->Release();
    if (FAILED(qi) || tex == nullptr)
    {
        mark_item_final(item, ItemStatus::RejectedNotTexture2D, "resource_not_texture2d");
        return push_and_return();
    }
    item.has_resource_id = true;
    item.resource_id = reinterpret_cast<std::uint64_t>(tex.Get());
    item.has_desc = copy_texture_desc(tex.Get(), item.desc, item.bind_flags, item.misc_flags, item.usage);

    item.plan = make_copy_plan(item.desc, use_roi, roi);
    if (!item.plan.accepted)
    {
        mark_item_final(item, status_for_reject_reason(item.plan.reason), item.plan.reason);
        return push_and_return();
    }
    if (!allow_copy)
    {
        mark_item_final(item, ItemStatus::FailedCreateQuery, "event_query_create_failed");
        return push_and_return();
    }
    (void)create_staging_and_copy(item, dev, ctx, tex.Get(), test_fail_staging);
    return push_and_return();
}

std::size_t append_texture_item(Packet &pkt,
                                bool use_roi,
                                const RoiRect &roi,
                                ID3D11Device *dev,
                                ID3D11DeviceContext *ctx,
                                ID3D11Texture2D *tex,
                                const char *role,
                                const char *stage,
                                const char *slot_name,
                                bool has_slot,
                                std::uint32_t slot,
                                const char *null_reason,
                                bool allow_copy,
                                bool test_fail_staging)
{
    ItemRecord item;
    item.item_id = pkt.next_item_id++;
    item.role = role;
    item.stage = stage;
    item.slot_name = slot_name;
    item.has_slot = has_slot;
    item.slot = slot;
    item.view_kind = "texture_input";
    init_requested_plan(item, use_roi, roi);
    g_stats.items_requested.fetch_add(1, std::memory_order_relaxed);

    auto push_and_return = [&]() -> std::size_t
    {
        pkt.items.push_back(std::move(item));
        return pkt.items.size() - 1;
    };

    if (tex == nullptr)
    {
        mark_item_final(item, ItemStatus::RejectedNullTexture, null_reason != nullptr ? null_reason : "null_frame_input_texture");
        return push_and_return();
    }
    item.has_resource_id = true;
    item.resource_id = reinterpret_cast<std::uint64_t>(tex);
    item.has_desc = copy_texture_desc(tex, item.desc, item.bind_flags, item.misc_flags, item.usage);
    item.plan = make_copy_plan(item.desc, use_roi, roi);
    if (!item.plan.accepted)
    {
        mark_item_final(item, status_for_reject_reason(item.plan.reason), item.plan.reason);
        return push_and_return();
    }
    if (!allow_copy)
    {
        mark_item_final(item, ItemStatus::FailedCreateQuery, "event_query_create_failed");
        return push_and_return();
    }
    (void)create_staging_and_copy(item, dev, ctx, tex, test_fail_staging);
    return push_and_return();
}

void append_pre_items(Packet &pkt,
                      bool use_roi,
                      const RoiRect &roi,
                      ID3D11Device *dev,
                      ID3D11DeviceContext *ctx,
                      const PreSelectionObservation &obs,
                      bool allow_copy,
                      bool test_fail_staging)
{
    auto add = [&](ID3D11ShaderResourceView *srv, ID3D11DepthStencilView *dsv,
                   const char *role, const char *slot_name, std::uint32_t slot,
                   const char *null_reason, bool *has_res, std::uint64_t *res_id)
    {
        const bool has_slot = (slot != UINT32_MAX);
        const std::size_t idx = append_view_item(pkt, use_roi, roi, dev, ctx, srv, dsv,
                                                 role, "pre_selection", slot_name,
                                                 has_slot, has_slot ? slot : 0u,
                                                 null_reason, allow_copy, test_fail_staging);
        if (has_res != nullptr && res_id != nullptr && pkt.items[idx].has_resource_id)
        {
            *has_res = true;
            *res_id = pkt.items[idx].resource_id;
        }
    };
    add(obs.color_srv, nullptr, "pre_selection_color_srv", "color_srv_slot", obs.color_srv_slot,
        obs.color_srv_slot == UINT32_MAX ? "slot_not_configured" : "no_bound_srv",
        &pkt.has_pre_color_res, &pkt.pre_color_res);
    add(obs.depth_srv, nullptr, "pre_selection_depth_srv", "depth_srv_slot", obs.depth_srv_slot,
        obs.depth_srv_slot == UINT32_MAX ? "slot_not_configured" : "no_bound_srv",
        &pkt.has_pre_depth_res, &pkt.pre_depth_res);
    add(obs.motion_srv, nullptr, "pre_selection_motion_srv", "motion_srv_slot", obs.motion_srv_slot,
        obs.motion_srv_slot == UINT32_MAX ? "slot_not_configured" : "no_bound_srv",
        &pkt.has_pre_motion_res, &pkt.pre_motion_res);
    add(obs.transparency_srv, nullptr, "pre_selection_transparency_srv", "transparency_srv_slot",
        obs.transparency_srv_slot,
        obs.transparency_srv_slot == UINT32_MAX ? "slot_not_configured" : "no_bound_srv",
        &pkt.has_pre_transparency_res, &pkt.pre_transparency_res);
    // 2027-01-02（Issue #58）：默认未设 aux_t7 时不追加条目，维持既有 9-item 单测契约。
    if (obs.aux_t7_srv_slot != UINT32_MAX || obs.aux_t7_srv != nullptr)
    {
        add(obs.aux_t7_srv, nullptr, "pre_selection_aux_t7_srv", "aux_t7_srv_slot",
            obs.aux_t7_srv_slot,
            obs.aux_t7_srv_slot == UINT32_MAX ? "slot_not_configured" : "no_bound_srv",
            &pkt.has_pre_aux_t7_res, &pkt.pre_aux_t7_res);
    }
    // DSV 没有槽位号（OM 唯一）；slot_name 固定 om_dsv。
    const std::size_t dsv_idx = append_view_item(pkt, use_roi, roi, dev, ctx, nullptr, obs.dsv,
                                                 "pre_selection_dsv", "pre_selection", "om_dsv",
                                                 false, 0u, "no_bound_dsv", allow_copy, test_fail_staging);
    if (pkt.items[dsv_idx].has_resource_id)
    {
        pkt.has_pre_dsv_res = true;
        pkt.pre_dsv_res = pkt.items[dsv_idx].resource_id;
    }
}

void append_post_items(Packet &pkt,
                       bool use_roi,
                       const RoiRect &roi,
                       ID3D11Device *dev,
                       ID3D11DeviceContext *ctx,
                       const PostSelectionObservation &obs,
                       bool allow_copy,
                       bool test_fail_staging)
{
    auto add = [&](ID3D11Texture2D *tex, const char *role, const char *slot_name,
                   std::uint32_t slot, const char *null_reason,
                   bool *has_res, std::uint64_t *res_id)
    {
        const bool has_slot = (slot != UINT32_MAX);
        const std::size_t idx = append_texture_item(pkt, use_roi, roi, dev, ctx, tex,
                                                    role, "post_selection", slot_name,
                                                    has_slot, has_slot ? slot : 0u,
                                                    null_reason, allow_copy, test_fail_staging);
        if (has_res != nullptr && res_id != nullptr && pkt.items[idx].has_resource_id)
        {
            *has_res = true;
            *res_id = pkt.items[idx].resource_id;
        }
    };
    add(obs.color, "post_selection_input_color", "color_srv_slot", obs.color_srv_slot,
        "null_frame_input_color", &pkt.has_post_color_res, &pkt.post_color_res);
    add(obs.depth, "post_selection_input_depth", "depth_srv_slot", obs.depth_srv_slot,
        "null_frame_input_depth", &pkt.has_post_depth_res, &pkt.post_depth_res);
    add(obs.motion, "post_selection_input_motion", "motion_srv_slot", obs.motion_srv_slot,
        "null_frame_input_motion", &pkt.has_post_motion_res, &pkt.post_motion_res);
    add(obs.transparency, "post_selection_input_transparency", "transparency_srv_slot",
        obs.transparency_srv_slot,
        obs.transparency_srv_slot == UINT32_MAX ? "slot_not_configured" : "null_frame_input_transparency",
        &pkt.has_post_transparency_res, &pkt.post_transparency_res);
}

void abandon_in_flight_locked(RenderState &rs,
                              ItemStatus item_status,
                              const std::string &event_status,
                              const std::string &reason,
                              std::atomic<std::uint64_t> *counter)
{
    if (!rs.packet.active || stopped())
        return;
    for (ItemRecord &it : rs.packet.items)
    {
        if (!it.final_counted)
            mark_item_final(it, item_status, reason);
    }
#if defined(RESEARCH_CAPTURE_TEST)
    throw_once(fixture::ThrowAt::Abandon);
#endif
    rs.packet.event_status = event_status;
    rs.packet.event_reason = reason;
    if (counter != nullptr)
        counter->fetch_add(1, std::memory_order_relaxed);
    g_stats.events_failed.fetch_add(1, std::memory_order_relaxed);
    enqueue_metadata_only(rs.packet);
    clear_packet_com(rs.packet);
    if (!stopped()) rs.packet = Packet {};
}

// 2027-01-02：Map 成功即接管配对责任，异常和停机也不得留下已映射的 staging。
struct ScopedUnmap
{
    ID3D11DeviceContext *context;
    ID3D11Texture2D *texture;
    void finish() noexcept
    {
        if (!texture) return;
        context->Unmap(texture, 0);
        texture = nullptr;
#if defined(RESEARCH_CAPTURE_TEST)
        ++g_unmaps;
#endif
    }
    ~ScopedUnmap() noexcept { finish(); }
};

void harvest_complete_locked(RenderState &rs)
{
    Packet &pkt = rs.packet;
    if (!pkt.active || stopped())
        return;
    for (ItemRecord &it : pkt.items)
    {
        if (it.final_counted)
            continue;
        if (!it.issued_copy || it.staging == nullptr)
        {
            mark_item_final(it, ItemStatus::FailedCopy, "no_copy_issued");
            continue;
        }
        if (stopped()) return;
        D3D11_MAPPED_SUBRESOURCE mapped {};
        HRESULT mhr = E_FAIL;
        if (rs.config.test_failure_injection != TestFailureInjection::Map)
        {
#if defined(RESEARCH_CAPTURE_TEST)
            ++g_maps;
#endif
            mhr = pkt.context->Map(it.staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
        }
        ScopedUnmap guard { pkt.context.Get(), SUCCEEDED(mhr) ? it.staging.Get() : nullptr };
        if (stopped()) return;
        if (FAILED(mhr) || mapped.pData == nullptr)
        {
            mark_item_final(it, ItemStatus::FailedMap, "map_failed:" + hex_hr(mhr));
            continue;
        }
#if defined(RESEARCH_CAPTURE_TEST)
        throw_once(fixture::ThrowAt::Mapped);
#endif
        const std::uint64_t cx1 = static_cast<std::uint64_t>(it.plan.cpu_crop_rect.x) +
                                  static_cast<std::uint64_t>(it.plan.cpu_crop_rect.width);
        const std::uint64_t cy1 = static_cast<std::uint64_t>(it.plan.cpu_crop_rect.y) +
                                  static_cast<std::uint64_t>(it.plan.cpu_crop_rect.height);
        const bool bounds_ok = cx1 <= it.plan.staging_width && cy1 <= it.plan.staging_height;
        std::vector<std::uint8_t> raw_bytes;
        const bool crop_ok = bounds_ok && crop_tight_rows(static_cast<const std::uint8_t *>(mapped.pData),
                                                          mapped.RowPitch,
                                                          it.plan.cpu_crop_rect,
                                                          it.plan.bytes_per_pixel,
                                                          raw_bytes);
        const std::uint32_t mapped_pitch = mapped.RowPitch;
        guard.finish();
        if (stopped()) return;
        if (!crop_ok)
        {
            mark_item_final(it, ItemStatus::FailedMap, bounds_ok ? "crop_rows_failed" : "crop_out_of_bounds");
            continue;
        }
        it.raw = std::move(raw_bytes);
        it.mapped_row_pitch = mapped_pitch;
        it.stored_row_pitch = it.plan.output_row_pitch;
        it.raw_size_bytes = static_cast<std::uint64_t>(it.raw.size());
        it.crc32 = crc32_bytes(it.raw.data(), it.raw.size());
#if defined(RESEARCH_CAPTURE_TEST)
        throw_once(fixture::ThrowAt::RawName);
#endif
        it.raw_filename = make_event_prefix(pkt.event_id) + "_" + it.role + ".raw";
        mark_item_final(it, ItemStatus::Complete, "ok");
    }

    bool any_complete = false;
    for (const ItemRecord &it : pkt.items)
    {
        if (it.status == ItemStatus::Complete)
        {
            any_complete = true;
            break;
        }
    }
    pkt.event_status = any_complete ? "complete" : "failed";
    pkt.event_reason = any_complete ? "ok" : "no_items_mapped";

    if (pkt.manual.owner)
    {
        submit_manual(pkt);
        ++g_stats.harvest_completed;
        if (any_complete) ++g_stats.events_completed;
        else ++g_stats.events_failed;
        clear_packet_com(pkt);
        if (!stopped()) pkt = Packet {};
        return;
    }
    WriterJob job = make_metadata_only_job(pkt);
    for (ItemRecord &it : pkt.items)
    {
        if (it.status == ItemStatus::Complete && !it.raw_filename.empty())
        {
            RawFileJob rf;
            rf.name = it.raw_filename;
            rf.full_path = join_wide(pkt.output_dir, ascii_to_wide(it.raw_filename));
            rf.bytes = std::move(it.raw);
            job.raw_files.push_back(std::move(rf));
        }
    }
    try
    {
        (void)enqueue_writer_job(std::move(job));
    }
    catch (...)
    {
        g_stats.writer_failed.fetch_add(1, std::memory_order_relaxed);
    }
    g_stats.harvest_completed.fetch_add(1, std::memory_order_relaxed);
    if (any_complete)
        g_stats.events_completed.fetch_add(1, std::memory_order_relaxed);
    else
        g_stats.events_failed.fetch_add(1, std::memory_order_relaxed);
    clear_packet_com(pkt);
    if (!stopped()) pkt = Packet {};
}

void poll_packet_locked(RenderState &rs, ID3D11DeviceContext *context)
{
    Packet &pkt = rs.packet;
    if (!pkt.active || stopped())
        return;
    if (!pkt.query_ended)
    {
        abandon_packet_locked(rs, ItemStatus::AbandonedIncompleteEvent,
                              "abandoned_incomplete_event",
                              "missing_post_selection_before_next_entry");
        return;
    }
    if (context == nullptr)
        return;
    if (GetCurrentThreadId() != pkt.owner_thread_id)
    {
        abandon_in_flight_locked(rs, ItemStatus::AbandonedWrongThread,
                                 "abandoned_wrong_thread", "wrong_thread",
                                 &g_stats.harvest_abandoned_wrong_thread);
        return;
    }
    if (context != pkt.context.Get())
    {
        abandon_in_flight_locked(rs, ItemStatus::AbandonedContextMismatch,
                                 "abandoned_context_mismatch", "context_changed",
                                 &g_stats.harvest_abandoned_context_mismatch);
        return;
    }
    ComPtr<ID3D11Device> cur_dev;
    ID3D11Device *raw_dev = nullptr;
    context->GetDevice(&raw_dev);
    if (stopped()) return; // 进程退出：不再释放刚从驱动获得的引用。
    cur_dev.Attach(raw_dev);
    if (cur_dev == nullptr || cur_dev.Get() != pkt.device.Get())
    {
        abandon_in_flight_locked(rs, ItemStatus::AbandonedContextMismatch,
                                 "abandoned_context_mismatch", "device_changed",
                                 &g_stats.harvest_abandoned_context_mismatch);
        return;
    }
    cur_dev.Reset();
    if (stopped()) return;
    const HRESULT removed = pkt.device->GetDeviceRemovedReason();
    if (stopped()) return;
    if (FAILED(removed))
    {
        abandon_in_flight_locked(rs, ItemStatus::AbandonedDeviceRemoved,
                                 "abandoned_device_removed",
                                 "device_removed:" + hex_hr(removed),
                                 &g_stats.harvest_abandoned_device_removed);
        return;
    }

    BOOL done = FALSE;
#if defined(RESEARCH_CAPTURE_TEST)
    const HRESULT hr = pkt.manual.owner && g_hold ? S_FALSE :
#else
    const HRESULT hr =
#endif
        context->GetData(pkt.event_query.Get(),
                                        &done,
                                        sizeof(done),
                                        D3D11_ASYNC_GETDATA_DONOTFLUSH);
    if (stopped()) return;
    const QueryPollClass poll = classify_query_poll(hr, done);
    if (poll == QueryPollClass::Complete)
    {
        harvest_complete_locked(rs);
        return;
    }
    if (poll == QueryPollClass::Pending)
    {
        const std::uint64_t now = pkt.manual.owner ? now_ms() : GetTickCount64();
        if (now >= pkt.start_tick &&
            (now - pkt.start_tick) >= static_cast<std::uint64_t>(pkt.timeout_ms))
        {
            abandon_in_flight_locked(rs, ItemStatus::AbandonedTimeout,
                                     "abandoned_timeout", "query_timeout",
                                     &g_stats.harvest_abandoned_timeout);
        }
        else
        {
            g_stats.harvest_pending.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    // FAILED(hr)：区分设备移除与其他 GetData 失败，绝不 Map 旧暂存。
    const HRESULT removed_after = pkt.device->GetDeviceRemovedReason();
    if (stopped()) return;
    if (FAILED(removed_after))
    {
        abandon_in_flight_locked(rs, ItemStatus::AbandonedDeviceRemoved,
                                 "abandoned_device_removed",
                                 "getdata_failed_device_removed:" + hex_hr(hr),
                                 &g_stats.harvest_abandoned_device_removed);
    }
    else
    {
        abandon_in_flight_locked(rs, ItemStatus::FailedCopy,
                                 "failed", "getdata_failed:" + hex_hr(hr), nullptr);
    }
}

InteropState resolve_effective_interop(ID3D11DeviceContext *context,
                                      const InteropState &input) noexcept
{
    // 2027-01-01（代码审核 MAJOR 1）：真实 D3D11On12 检测以 context 的 ID3D11Device
    // QueryInterface(IID_ID3D11On12Device) 为准；ffx::interop_capabilities 的 dx11on12
    // 只是能力探测，不再作为拒绝依据。gpu_only_transport 仅记录，不拒绝。
    InteropState out;
    out.dx11on12 = is_dx11on12_context(context) || input.dx11on12;
    out.gpu_only_transport = input.gpu_only_transport;
    out.bypass_dx11on12_guard_for_test = input.bypass_dx11on12_guard_for_test;
    return out;
}

bool interop_requires_reject(const InteropState &effective) noexcept
{
    return effective.dx11on12 && !effective.bypass_dx11on12_guard_for_test;
}

void observe_pre_selection_impl(ID3D11DeviceContext *context, const PreSelectionObservation &obs)
{
    RenderState &rs = render_state();
    std::lock_guard<std::mutex> lock(rs.mutex);
    rs.skip_post_this_event = false;

    const InteropState eff_interop = resolve_effective_interop(context, obs.interop);

    if (rs.packet.active)
    {
        if (!rs.packet.query_ended)
        {
            abandon_packet_locked(rs, ItemStatus::AbandonedIncompleteEvent,
                                  "abandoned_incomplete_event",
                                  "superseded_by_pre_selection");
        }
        else
        {
            g_stats.events_requested.fetch_add(1, std::memory_order_relaxed);
            g_stats.events_busy_dropped.fetch_add(1, std::memory_order_relaxed);
            Packet drop;
            drop.session_id = rs.session_seq;
            drop.event_id = ++rs.event_seq;
            drop.output_dir = rs.config.output_dir;
            fill_pre_meta(drop.pre_meta, obs, eff_interop);
            drop.event_status = "busy_drop";
            drop.event_reason = "single_packet_in_flight";
            enqueue_metadata_only(drop);
            rs.skip_post_this_event = true;
            return;
        }
    }

    if (interop_requires_reject(eff_interop))
    {
        g_stats.events_requested.fetch_add(1, std::memory_order_relaxed);
        g_stats.events_rejected_interop.fetch_add(1, std::memory_order_relaxed);
        Packet rej;
        rej.session_id = rs.session_seq;
        rej.event_id = ++rs.event_seq;
        rej.output_dir = rs.config.output_dir;
        fill_pre_meta(rej.pre_meta, obs, eff_interop);
        rej.event_status = "rejected_interop";
        rej.event_reason = "dx11on12";
        enqueue_metadata_only(rej);
        rs.skip_post_this_event = true;
        return;
    }

    if (rs.config.max_events > 0 && rs.events_started_in_arm >= rs.config.max_events)
    {
        rs.skip_post_this_event = true;
        return;
    }

    ComPtr<ID3D11Device> dev;
    if (context != nullptr)
    {
        ID3D11Device *raw_dev = nullptr;
        context->GetDevice(&raw_dev);
        dev.Attach(raw_dev);
    }
    if (dev == nullptr)
    {
        g_stats.events_requested.fetch_add(1, std::memory_order_relaxed);
        g_stats.events_failed.fetch_add(1, std::memory_order_relaxed);
        Packet fail;
        fail.session_id = rs.session_seq;
        fail.event_id = ++rs.event_seq;
        fail.output_dir = rs.config.output_dir;
        fill_pre_meta(fail.pre_meta, obs, eff_interop);
        fail.event_status = "failed";
        fail.event_reason = "context_or_device_null";
        enqueue_metadata_only(fail);
        rs.skip_post_this_event = true;
        return;
    }

    Packet p;
    p.session_id = rs.session_seq;
    p.event_id = ++rs.event_seq;
    p.owner_thread_id = GetCurrentThreadId();
    p.start_tick = GetTickCount64();
    p.timeout_ms = std::max<std::uint32_t>(1, rs.config.packet_timeout_ms);
    p.output_dir = rs.config.output_dir;
    p.device = dev;
    p.context = context;
    fill_pre_meta(p.pre_meta, obs, eff_interop);

    g_stats.events_requested.fetch_add(1, std::memory_order_relaxed);
    g_stats.events_started.fetch_add(1, std::memory_order_relaxed);
    rs.events_started_in_arm++;

    const D3D11_QUERY_DESC qd { D3D11_QUERY_EVENT, 0 };
    HRESULT qhr = E_FAIL;
    if (rs.config.test_failure_injection != TestFailureInjection::CreateQuery)
        qhr = dev->CreateQuery(&qd, p.event_query.GetAddressOf());
    const bool allow_copy = SUCCEEDED(qhr) && p.event_query != nullptr;
    append_pre_items(p, rs.config.use_roi, rs.config.roi, dev.Get(), context, obs, allow_copy,
                     rs.config.test_failure_injection == TestFailureInjection::CreateStaging);
    if (!allow_copy)
    {
        p.event_status = "failed";
        p.event_reason = "create_query_failed:" + hex_hr(qhr);
        g_stats.events_failed.fetch_add(1, std::memory_order_relaxed);
        enqueue_metadata_only(p);
        p = Packet {};
        rs.skip_post_this_event = true;
        return;
    }
    p.active = true;
    p.query_ended = false;
    rs.packet = std::move(p);
}

void observe_post_selection_impl(ID3D11DeviceContext *context, const PostSelectionObservation &obs)
{
    RenderState &rs = render_state();
    std::lock_guard<std::mutex> lock(rs.mutex);
    if (rs.skip_post_this_event)
        return;

    const InteropState eff_interop = resolve_effective_interop(context, obs.interop);
    const bool test_fail_staging =
        (rs.config.test_failure_injection == TestFailureInjection::CreateStaging);

    if (interop_requires_reject(eff_interop))
    {
        const std::string reason = "dx11on12";
        if (rs.packet.active && !rs.packet.query_ended)
        {
            // 2027-01-01（代码审核 m1）：先记录真实 post 快照（含实际 interop=true），
            // 再标 rejected_interop，避免 root interop 与 post.observed 自相矛盾。
            fill_post_meta(rs.packet.post_meta, obs, eff_interop);
            for (ItemRecord &it : rs.packet.items)
            {
                if (!it.final_counted)
                    mark_item_final(it, ItemStatus::RejectedInterop, reason);
            }
            rs.packet.event_status = "rejected_interop";
            rs.packet.event_reason = reason;
            g_stats.events_rejected_interop.fetch_add(1, std::memory_order_relaxed);
            enqueue_metadata_only(rs.packet);
            clear_packet_com(rs.packet);
            if (!stopped()) rs.packet = Packet {};
        }
        else if (rs.packet.active && rs.packet.query_ended)
        {
            g_stats.events_requested.fetch_add(1, std::memory_order_relaxed);
            g_stats.events_busy_dropped.fetch_add(1, std::memory_order_relaxed);
            Packet drop;
            drop.session_id = rs.session_seq;
            drop.event_id = ++rs.event_seq;
            drop.output_dir = rs.config.output_dir;
            fill_post_meta(drop.post_meta, obs, eff_interop);
            drop.event_status = "busy_drop";
            drop.event_reason = "single_packet_in_flight";
            enqueue_metadata_only(drop);
        }
        else
        {
            g_stats.events_requested.fetch_add(1, std::memory_order_relaxed);
            g_stats.events_rejected_interop.fetch_add(1, std::memory_order_relaxed);
            Packet rej;
            rej.session_id = rs.session_seq;
            rej.event_id = ++rs.event_seq;
            rej.output_dir = rs.config.output_dir;
            fill_post_meta(rej.post_meta, obs, eff_interop);
            rej.event_status = "rejected_interop";
            rej.event_reason = reason;
            enqueue_metadata_only(rej);
        }
        rs.skip_post_this_event = true;
        return;
    }

    if (rs.packet.active)
    {
        if (rs.packet.query_ended)
        {
            // 上一个包仍在途（未在入口收割）时，B 时刻不能覆盖或另开新包。
            g_stats.events_requested.fetch_add(1, std::memory_order_relaxed);
            g_stats.events_busy_dropped.fetch_add(1, std::memory_order_relaxed);
            Packet drop;
            drop.session_id = rs.session_seq;
            drop.event_id = ++rs.event_seq;
            drop.output_dir = rs.config.output_dir;
            fill_post_meta(drop.post_meta, obs, eff_interop);
            drop.event_status = "busy_drop";
            drop.event_reason = "single_packet_in_flight";
            enqueue_metadata_only(drop);
            rs.skip_post_this_event = true;
            return;
        }
        const bool thread_ctx_ok = (context != nullptr &&
                                    context == rs.packet.context.Get() &&
                                    GetCurrentThreadId() == rs.packet.owner_thread_id);
        ComPtr<ID3D11Device> cur_dev;
        if (context != nullptr)
        {
            ID3D11Device *raw_dev = nullptr;
            context->GetDevice(&raw_dev);
            cur_dev.Attach(raw_dev);
        }
        if (!thread_ctx_ok || cur_dev == nullptr || cur_dev.Get() != rs.packet.device.Get())
        {
            abandon_in_flight_locked(rs, ItemStatus::AbandonedContextMismatch,
                                     "abandoned_context_mismatch", "post_selection_identity_mismatch",
                                     &g_stats.harvest_abandoned_context_mismatch);
            rs.skip_post_this_event = true;
            return;
        }
        fill_post_meta(rs.packet.post_meta, obs, eff_interop);
        append_post_items(rs.packet, rs.config.use_roi, rs.config.roi,
                          rs.packet.device.Get(), context, obs, true, test_fail_staging);
        bool any_issued = false;
        for (const ItemRecord &it : rs.packet.items)
        {
            if (it.issued_copy && !it.final_counted)
            {
                any_issued = true;
                break;
            }
        }
        if (any_issued)
        {
            context->End(rs.packet.event_query.Get());
            rs.packet.query_ended = true;
        }
        else
        {
            rs.packet.event_status = "failed";
            rs.packet.event_reason = "no_capturable_items";
            g_stats.events_failed.fetch_add(1, std::memory_order_relaxed);
            enqueue_metadata_only(rs.packet);
            clear_packet_com(rs.packet);
            if (!stopped()) rs.packet = Packet {};
        }
        return;
    }

    // A 时刻未启动包（例如只观测到 B）：按单在途与安全守卫规则单独记录 B-only 快照。
    if (rs.config.max_events > 0 && rs.events_started_in_arm >= rs.config.max_events)
    {
        rs.skip_post_this_event = true;
        return;
    }

    ComPtr<ID3D11Device> dev;
    if (context != nullptr)
    {
        ID3D11Device *raw_dev = nullptr;
        context->GetDevice(&raw_dev);
        dev.Attach(raw_dev);
    }
    if (dev == nullptr)
    {
        g_stats.events_requested.fetch_add(1, std::memory_order_relaxed);
        g_stats.events_failed.fetch_add(1, std::memory_order_relaxed);
        Packet fail;
        fail.session_id = rs.session_seq;
        fail.event_id = ++rs.event_seq;
        fail.output_dir = rs.config.output_dir;
        fill_post_meta(fail.post_meta, obs, eff_interop);
        fail.event_status = "failed";
        fail.event_reason = "context_or_device_null";
        enqueue_metadata_only(fail);
        rs.skip_post_this_event = true;
        return;
    }

    Packet p;
    p.session_id = rs.session_seq;
    p.event_id = ++rs.event_seq;
    p.owner_thread_id = GetCurrentThreadId();
    p.start_tick = GetTickCount64();
    p.timeout_ms = std::max<std::uint32_t>(1, rs.config.packet_timeout_ms);
    p.output_dir = rs.config.output_dir;
    p.device = dev;
    p.context = context;
    p.pre_meta.observed = false;
    fill_post_meta(p.post_meta, obs, eff_interop);
    g_stats.events_requested.fetch_add(1, std::memory_order_relaxed);
    g_stats.events_started.fetch_add(1, std::memory_order_relaxed);
    rs.events_started_in_arm++;

    const D3D11_QUERY_DESC qd { D3D11_QUERY_EVENT, 0 };
    HRESULT qhr = E_FAIL;
    if (rs.config.test_failure_injection != TestFailureInjection::CreateQuery)
        qhr = dev->CreateQuery(&qd, p.event_query.GetAddressOf());
    const bool allow_copy = SUCCEEDED(qhr) && p.event_query != nullptr;
    append_post_items(p, rs.config.use_roi, rs.config.roi, dev.Get(), context, obs, allow_copy,
                      test_fail_staging);
    if (!allow_copy)
    {
        p.event_status = "failed";
        p.event_reason = "create_query_failed:" + hex_hr(qhr);
        g_stats.events_failed.fetch_add(1, std::memory_order_relaxed);
        enqueue_metadata_only(p);
        p = Packet {};
        rs.skip_post_this_event = true;
        return;
    }
    bool any_issued = false;
    for (const ItemRecord &it : p.items)
    {
        if (it.issued_copy && !it.final_counted)
        {
            any_issued = true;
            break;
        }
    }
    if (any_issued)
    {
        context->End(p.event_query.Get());
        p.active = true;
        p.query_ended = true;
        rs.packet = std::move(p);
    }
    else
    {
        p.event_status = "failed";
        p.event_reason = "no_capturable_items";
        g_stats.events_failed.fetch_add(1, std::memory_order_relaxed);
        enqueue_metadata_only(p);
        p = Packet {};
    }
}

void on_render_entry_impl(ID3D11DeviceContext *context)
{
    RenderState &rs = render_state();
    std::lock_guard<std::mutex> lock(rs.mutex);
    rs.skip_post_this_event = false;
    if (!rs.packet.active)
        return;
    poll_packet_locked(rs, context);
}

void fail_packet_on_exception() noexcept
{
    try
    {
        RenderState &rs = render_state();
        std::lock_guard<std::mutex> lock(rs.mutex);
        if (rs.packet.active)
        {
            abandon_packet_locked(rs, ItemStatus::AbandonedShutdown, "failed", "exception");
        }
    }
    catch (...)
    {
    }
}

} // namespace

// ---------------------------------------------------------------------------
// 公开纯函数
// ---------------------------------------------------------------------------

const FormatInfo &format_info(DXGI_FORMAT format) noexcept
{
    return lookup_format_internal(format);
}

const char *item_status_name(ItemStatus status) noexcept
{
    switch (status)
    {
    case ItemStatus::Pending: return "pending";
    case ItemStatus::Complete: return "complete";
    case ItemStatus::RejectedNullView: return "rejected_null_view";
    case ItemStatus::RejectedNullTexture: return "rejected_null_texture";
    case ItemStatus::RejectedInvalidSlot: return "rejected_invalid_slot";
    case ItemStatus::RejectedNotTexture2D: return "rejected_not_texture2d";
    case ItemStatus::RejectedMsaa: return "rejected_msaa";
    case ItemStatus::RejectedMipLevelsGt1: return "rejected_mip_levels_gt_1";
    case ItemStatus::RejectedArraySizeGt1: return "rejected_array_size_gt_1";
    case ItemStatus::RejectedUnsupportedFormat: return "rejected_unsupported_format";
    case ItemStatus::RejectedZeroSize: return "rejected_zero_size";
    case ItemStatus::RoiUnsupported: return "roi_unsupported";
    case ItemStatus::RejectedInterop: return "rejected_interop";
    case ItemStatus::FailedCreateStaging: return "failed_create_staging";
    case ItemStatus::FailedCreateQuery: return "failed_create_query";
    case ItemStatus::FailedCopy: return "failed_copy";
    case ItemStatus::FailedMap: return "failed_map";
    case ItemStatus::AbandonedContextMismatch: return "abandoned_context_mismatch";
    case ItemStatus::AbandonedWrongThread: return "abandoned_wrong_thread";
    case ItemStatus::AbandonedDeviceRemoved: return "abandoned_device_removed";
    case ItemStatus::AbandonedTimeout: return "abandoned_timeout";
    case ItemStatus::AbandonedIncompleteEvent: return "abandoned_incomplete_event";
    case ItemStatus::AbandonedShutdown: return "abandoned_shutdown";
    case ItemStatus::BusyDrop: return "busy_drop";
    }
    return "unknown";
}

CopyPlan make_copy_plan(const TextureDescSnapshot &desc, bool use_roi, const RoiRect &roi)
{
    CopyPlan plan {};
    // 2027-01-01（代码审核 m2）：入口先保留请求形态，任何后续拒绝路径都不得把 ROI 请求误报成整帧。
    plan.requested_full_frame = !use_roi;
    if (use_roi)
        plan.requested_roi = roi;
    if (!desc.is_texture_2d)
    {
        plan.reason = "not_texture_2d";
        return plan;
    }
    if (desc.width == 0 || desc.height == 0)
    {
        plan.reason = "zero_size";
        return plan;
    }
    if (desc.sample_count != 1)
    {
        plan.reason = "msaa_sample_count_gt_1";
        return plan;
    }
    if (desc.mip_levels != 1)
    {
        plan.reason = "mip_levels_gt_1";
        return plan;
    }
    if (desc.array_size != 1)
    {
        plan.reason = "array_size_gt_1";
        return plan;
    }
    const FormatInfo &fi = format_info(desc.format);
    if (!fi.supported || fi.bytes_per_pixel == 0)
    {
        plan.reason = "unsupported_format";
        return plan;
    }

    plan.staging_format = desc.format;
    plan.bytes_per_pixel = fi.bytes_per_pixel;
    plan.depth_stencil = fi.depth_stencil;

    RoiRect target {};
    if (use_roi)
    {
        if (roi.width == 0 || roi.height == 0)
        {
            plan.reason = "roi_zero_size";
            return plan;
        }
        const std::uint64_t x1 = static_cast<std::uint64_t>(roi.x) + static_cast<std::uint64_t>(roi.width);
        const std::uint64_t y1 = static_cast<std::uint64_t>(roi.y) + static_cast<std::uint64_t>(roi.height);
        if (x1 > static_cast<std::uint64_t>(desc.width) ||
            y1 > static_cast<std::uint64_t>(desc.height))
        {
            plan.reason = "roi_out_of_bounds";
            return plan;
        }
        target = roi;
    }
    else
    {
        target = RoiRect { 0, 0, desc.width, desc.height };
        plan.requested_roi = target;
    }

    const std::uint64_t row_bytes = static_cast<std::uint64_t>(target.width) * fi.bytes_per_pixel;
    if (row_bytes == 0 || row_bytes > 0xFFFFFFFFull)
    {
        plan.reason = "pitch_overflow";
        return plan;
    }
    plan.output_extent = RoiRect { 0, 0, target.width, target.height };
    plan.output_row_pitch = static_cast<std::uint32_t>(row_bytes);

    if (fi.depth_stencil)
    {
        // 深度/模板禁止部分 D3D11_BOX 复制：必须整子资源复制（pSrcBox=nullptr），
        // ROI 留给 CPU 按 crop_rect 裁剪；元数据同时记录整拷范围与裁剪框。
        plan.whole_subresource_copy = true;
        plan.staging_width = desc.width;
        plan.staging_height = desc.height;
        plan.staging_rect = RoiRect { 0, 0, desc.width, desc.height };
        plan.copied_extent = RoiRect { 0, 0, desc.width, desc.height };
        plan.cpu_crop_needed = use_roi;
        plan.cpu_crop_rect = use_roi ? roi : RoiRect { 0, 0, desc.width, desc.height };
        plan.src_box = D3D11_BOX {};
    }
    else if (use_roi)
    {
        plan.whole_subresource_copy = false;
        plan.staging_width = roi.width;
        plan.staging_height = roi.height;
        plan.staging_rect = RoiRect { 0, 0, roi.width, roi.height };
        plan.copied_extent = roi;
        plan.cpu_crop_needed = false;
        plan.cpu_crop_rect = RoiRect { 0, 0, roi.width, roi.height };
        plan.src_box.left = roi.x;
        plan.src_box.top = roi.y;
        plan.src_box.front = 0;
        plan.src_box.right = roi.x + roi.width;
        plan.src_box.bottom = roi.y + roi.height;
        plan.src_box.back = 1;
    }
    else
    {
        plan.whole_subresource_copy = true;
        plan.staging_width = desc.width;
        plan.staging_height = desc.height;
        plan.staging_rect = RoiRect { 0, 0, desc.width, desc.height };
        plan.copied_extent = RoiRect { 0, 0, desc.width, desc.height };
        plan.cpu_crop_needed = false;
        plan.cpu_crop_rect = RoiRect { 0, 0, desc.width, desc.height };
        plan.src_box = D3D11_BOX {};
    }

    plan.accepted = true;
    plan.reason = "ok";
    return plan;
}

bool crop_tight_rows(const std::uint8_t *mapped_base,
                     std::uint32_t mapped_row_pitch,
                     const RoiRect &crop_rect,
                     std::uint32_t bytes_per_pixel,
                     std::vector<std::uint8_t> &out) noexcept
{
    if (mapped_base == nullptr || bytes_per_pixel == 0 ||
        crop_rect.width == 0 || crop_rect.height == 0)
        return false;
    const std::uint64_t x_bytes = static_cast<std::uint64_t>(crop_rect.x) * bytes_per_pixel;
    const std::uint64_t row_bytes = static_cast<std::uint64_t>(crop_rect.width) * bytes_per_pixel;
    if (x_bytes > mapped_row_pitch || row_bytes > mapped_row_pitch - x_bytes)
        return false;
    const std::uint64_t total_bytes = row_bytes * static_cast<std::uint64_t>(crop_rect.height);
    if (total_bytes == 0 || total_bytes > static_cast<std::uint64_t>(SIZE_MAX))
        return false;
    try
    {
        out.resize(static_cast<std::size_t>(total_bytes));
    }
    catch (...)
    {
        return false;
    }
    for (std::uint32_t y = 0; y < crop_rect.height; ++y)
    {
        const std::uint64_t src_row_index = static_cast<std::uint64_t>(crop_rect.y) + y;
        const std::uint64_t src_offset = src_row_index * mapped_row_pitch + x_bytes;
        if (src_offset > static_cast<std::uint64_t>(SIZE_MAX) - row_bytes)
            return false;
        const std::uint8_t *src = mapped_base + static_cast<std::size_t>(src_offset);
        std::uint8_t *dst = out.data() + static_cast<std::size_t>(
                                               static_cast<std::uint64_t>(y) * row_bytes);
        std::memcpy(dst, src, static_cast<std::size_t>(row_bytes));
    }
    return true;
}

std::uint32_t crc32_bytes(const void *data, std::size_t size) noexcept
{
    static const std::array<std::uint32_t, 256> table = []()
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
    std::uint32_t c = 0xFFFFFFFFu;
    const std::uint8_t *p = static_cast<const std::uint8_t *>(data);
    if (p != nullptr)
    {
        for (std::size_t i = 0; i < size; ++i)
            c = table[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

QueryPollClass classify_query_poll(HRESULT hr, BOOL done) noexcept
{
    // 2027-01-01（代码审核 m7）：把 GetData 的 (HRESULT, BOOL) 分类抽成纯函数，
    // 明确覆盖 S_OK && done==FALSE 仍为 Pending（不得 Map），只有 S_OK 且 done 非 0 才 Complete。
    if (hr == S_OK && done != FALSE)
        return QueryPollClass::Complete;
    if (hr == S_FALSE || (hr == S_OK && done == FALSE))
        return QueryPollClass::Pending;
    return QueryPollClass::Failed;
}

bool is_dx11on12_context(ID3D11DeviceContext *context) noexcept
{
    // 2027-01-01（代码审核 MAJOR 1）：真实检测当前 immediate context 的 device 是否实现
    // ID3D11On12Device。普通 D3D11 device QueryInterface 返回 E_NOINTERFACE；
    // 由 D3D11On12CreateDevice 创建的 device 返回 S_OK。
    if (context == nullptr)
        return false;
    ID3D11Device *raw_dev = nullptr;
    context->GetDevice(&raw_dev);
    if (raw_dev == nullptr)
        return false;
    ID3D11On12Device *on12 = nullptr;
    const HRESULT hr = raw_dev->QueryInterface(__uuidof(ID3D11On12Device),
                                               reinterpret_cast<void **>(&on12));
    const bool detected = SUCCEEDED(hr) && on12 != nullptr;
    if (on12 != nullptr)
        on12->Release();
    raw_dev->Release();
    return detected;
}

std::string json_escape(const std::string &text)
{
    std::string out;
    out.reserve(text.size() + 8);
    for (unsigned char c : text)
    {
        switch (c)
        {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20)
            {
                char buf[8] {};
                std::snprintf(buf, sizeof(buf), "\\u%04X", static_cast<unsigned int>(c));
                out += buf;
            }
            else
            {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// 诊断专用侧车配置解析与启动武装（不新增生产 INI 键，仅诊断构型）
// ---------------------------------------------------------------------------

// GetPrivateProfileStringW 对显式空值（Key=）与缺键若不设非空默认值无法区分：
// 带哨兵默认值后，缺键返回哨兵，显式空返回长度 0 / 空串（见 NgxConfigParse.h 同源约定）。
constexpr wchar_t kRcMissingSentinel[] = L"\x0001__RC_KEY_MISSING__\x0001";
constexpr std::size_t kRcMissingSentinelLen =
    sizeof(kRcMissingSentinel) / sizeof(kRcMissingSentinel[0]) - 1;

bool is_ascii_space(wchar_t ch) noexcept
{
    return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n' ||
           ch == L'\v' || ch == L'\f';
}

std::wstring trim_ascii(const std::wstring &text)
{
    std::size_t first = 0;
    const std::size_t n = text.size();
    while (first < n && is_ascii_space(text[first]))
        ++first;
    std::size_t last = n;
    while (last > first && is_ascii_space(text[last - 1]))
        --last;
    return text.substr(first, last - first);
}

bool is_all_ascii_digits(const std::wstring &text) noexcept
{
    if (text.empty())
        return false;
    for (wchar_t ch : text)
    {
        if (ch < L'0' || ch > L'9')
            return false;
    }
    return true;
}

// 手写严格十进制解析：仅 0..9，拒绝正负号/空白/非 ASCII/溢出；不依赖 locale 或异常。
bool parse_decimal_u32_strict(const std::wstring &digits, std::uint32_t &out) noexcept
{
    if (!is_all_ascii_digits(digits))
        return false;
    std::uint64_t value = 0;
    for (wchar_t ch : digits)
    {
        value = value * 10u + static_cast<std::uint64_t>(ch - L'0');
        if (value > 0xFFFFFFFFull)
            return false;
    }
    out = static_cast<std::uint32_t>(value);
    return true;
}

bool ascii_equals_ci(const std::wstring &text, const wchar_t *lower_literal) noexcept
{
    if (lower_literal == nullptr)
        return false;
    std::size_t i = 0;
    for (; lower_literal[i] != L'\0'; ++i)
    {
        if (i >= text.size())
            return false;
        wchar_t c = text[i];
        if (c >= L'A' && c <= L'Z')
            c = static_cast<wchar_t>(c - L'A' + L'a');
        if (c != lower_literal[i])
            return false;
    }
    return i == text.size();
}

bool parse_roi_value(const std::wstring &text, RoiRect &out, std::string &reason) noexcept
{
    // 严格 4 项 x,y,w,h：逗号分隔、每项非空纯十进制 uint32；拒绝嵌入空白/符号/尾随字符。
    std::array<std::uint32_t, 4> values {};
    std::size_t part_index = 0;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= text.size(); ++i)
    {
        if (i != text.size() && text[i] != L',')
            continue;
        if (part_index >= values.size() || i == start)
        {
            reason = "roi_invalid";
            return false;
        }
        const std::wstring part = text.substr(start, i - start);
        if (!is_all_ascii_digits(part))
        {
            reason = "roi_invalid";
            return false;
        }
        std::uint32_t value = 0;
        if (!parse_decimal_u32_strict(part, value))
        {
            reason = "roi_overflow";
            return false;
        }
        values[part_index++] = value;
        start = i + 1;
    }
    if (part_index != 4)
    {
        reason = "roi_invalid";
        return false;
    }
    if (values[2] == 0 || values[3] == 0)
    {
        reason = "roi_zero_dimension";
        return false;
    }
    out.x = values[0];
    out.y = values[1];
    out.width = values[2];
    out.height = values[3];
    return true;
}

bool read_sidecar_value(const std::filesystem::path &sidecar_path,
                        const wchar_t *key,
                        CaptureConfigValue &out) noexcept
{
    // 侧车编码：GetPrivateProfileStringW 原生支持 ASCII/ANSI 与 UTF-16LE BOM；
    // 含非 ASCII 路径须使用 UTF-16LE BOM 侧车（E2 使用纯 ASCII 绝对路径）。
    out = CaptureConfigValue {};
    try
    {
        wchar_t buf[kSidecarValueBufferWChars] {};
        const DWORD cap = static_cast<DWORD>(kSidecarValueBufferWChars);
        const DWORD len = GetPrivateProfileStringW(L"Capture", key, kRcMissingSentinel,
                                                   buf, cap, sidecar_path.c_str());
        if (len == static_cast<DWORD>(kRcMissingSentinelLen) &&
            std::wcscmp(buf, kRcMissingSentinel) == 0)
            return true;
        out.present = true;
        if (len >= cap - 1)
        {
            // 缓冲满时 GetPrivateProfileStringW 返回 nSize-1；截断值不可作为合法路径/配置。
            out.truncated = true;
            out.value.assign(buf, static_cast<std::size_t>(cap - 1));
            return true;
        }
        out.value.assign(buf, static_cast<std::size_t>(len));
        return true;
    }
    catch (...)
    {
        out = CaptureConfigValue {};
        return false;
    }
}

bool create_directory_chain_w(const std::wstring &dir, std::string &reason) noexcept
{
    if (dir.empty())
    {
        reason = "output_dir_empty";
        return false;
    }
    const DWORD existing = GetFileAttributesW(dir.c_str());
    if (existing != INVALID_FILE_ATTRIBUTES)
    {
        if ((existing & FILE_ATTRIBUTE_DIRECTORY) == 0)
        {
            reason = "output_dir_not_directory";
            return false;
        }
        return true;
    }

    // 跳过盘符/UNC/扩展前缀根，仅从根下普通分量起逐级 CreateDirectoryW，
    // 避免尝试创建 C: 或 \\server\share 根。
    std::size_t i = 0;
    const std::size_t n = dir.size();
    std::wstring prefix;
    prefix.reserve(n);
    if (n >= 4 && dir[0] == L'\\' && dir[1] == L'\\' &&
        (dir[2] == L'?' || dir[2] == L'.') && (dir[3] == L'\\' || dir[3] == L'/'))
    {
        i = 4;
        if (n >= i + 4 &&
            (dir[i] == L'U' || dir[i] == L'u') &&
            (dir[i + 1] == L'N' || dir[i + 1] == L'n') &&
            (dir[i + 2] == L'C' || dir[i + 2] == L'c') &&
            (dir[i + 3] == L'\\' || dir[i + 3] == L'/'))
        {
            i += 4;
            for (int comp = 0; comp < 2 && i < n; ++comp)
            {
                while (i < n && dir[i] != L'\\' && dir[i] != L'/')
                    ++i;
                if (i < n)
                    ++i;
            }
        }
        else
        {
            if (i + 1 < n && dir[i + 1] == L':')
                i += 2;
            if (i < n && (dir[i] == L'\\' || dir[i] == L'/'))
                ++i;
        }
        prefix.assign(dir, 0, i);
    }
    else if (n >= 2 && (dir[0] == L'\\' || dir[0] == L'/') &&
             (dir[1] == L'\\' || dir[1] == L'/'))
    {
        i = 2;
        for (int comp = 0; comp < 2 && i < n; ++comp)
        {
            while (i < n && dir[i] != L'\\' && dir[i] != L'/')
                ++i;
            if (i < n)
                ++i;
        }
        prefix.assign(dir, 0, i);
    }
    else if (n >= 2 && dir[1] == L':')
    {
        i = 2;
        if (i < n && (dir[i] == L'\\' || dir[i] == L'/'))
            ++i;
        prefix.assign(dir, 0, i);
    }
    else if (n >= 1 && (dir[0] == L'\\' || dir[0] == L'/'))
    {
        i = 1;
        prefix.assign(dir, 0, i);
    }

    while (i < n)
    {
        while (i < n && (dir[i] == L'\\' || dir[i] == L'/'))
            ++i;
        if (i >= n)
            break;
        if (!prefix.empty() && prefix.back() != L'\\' && prefix.back() != L'/')
            prefix.push_back(L'\\');
        const std::size_t start = i;
        while (i < n && dir[i] != L'\\' && dir[i] != L'/')
            ++i;
        prefix.append(dir, start, i - start);
        if (!CreateDirectoryW(prefix.c_str(), nullptr))
        {
            const DWORD err = GetLastError();
            if (err != ERROR_ALREADY_EXISTS)
            {
                reason = "output_dir_create_failed";
                return false;
            }
            const DWORD attr = GetFileAttributesW(prefix.c_str());
            if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) == 0)
            {
                reason = "output_dir_not_directory";
                return false;
            }
        }
    }

    const DWORD final_attr = GetFileAttributesW(dir.c_str());
    if (final_attr == INVALID_FILE_ATTRIBUTES)
    {
        reason = "output_dir_create_failed";
        return false;
    }
    if ((final_attr & FILE_ATTRIBUTE_DIRECTORY) == 0)
    {
        reason = "output_dir_not_directory";
        return false;
    }
    return true;
}

bool verify_directory_writable_w(const std::wstring &dir) noexcept
{
    wchar_t probe_name[128] {};
    static std::atomic<std::uint32_t> probe_seq { 0 };
    const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
    const unsigned int seq =
        static_cast<unsigned int>(probe_seq.fetch_add(1, std::memory_order_relaxed));
    const int written = std::swprintf(probe_name, sizeof(probe_name) / sizeof(probe_name[0]),
                                      L".research_capture_probe_%lu_%u.tmp", pid, seq);
    if (written <= 0)
        return false;

    std::wstring probe_path = dir;
    if (!probe_path.empty() && probe_path.back() != L'\\' && probe_path.back() != L'/')
        probe_path.push_back(L'\\');
    probe_path += probe_name;

    HANDLE h = CreateFileW(probe_path.c_str(), GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    CloseHandle(h);
    DeleteFileW(probe_path.c_str());
    return true;
}

bool ensure_output_directory_ready_w(const std::wstring &dir, std::string &reason) noexcept
{
    if (!create_directory_chain_w(dir, reason))
        return false;
    if (!verify_directory_writable_w(dir))
    {
        reason = "output_dir_not_writable";
        return false;
    }
    return true;
}

ConfigLoadResult parse_capture_ini(const RawCaptureIni &raw) noexcept
{
    ConfigLoadResult result;
    // 安全默认显式写入：未知键不会覆盖这些字段，max_events 不沿用结构默认 0=不限。
    result.cfg.manual = false;
    result.cfg.frame_trace = false;
    result.cfg.use_roi = false;
    result.cfg.roi = RoiRect {};
    result.cfg.max_events = 2;
    result.cfg.writer_queue_capacity = 16;
    result.cfg.writer_test_delay_ms = 0;
    result.cfg.packet_timeout_ms = 5000;
    result.cfg.test_failure_injection = TestFailureInjection::None;

    try
    {
        if (!raw.enable.present)
        {
            result.status = ConfigLoadStatus::Disabled;
            result.reason = "disabled";
            return result;
        }
        if (raw.enable.truncated)
        {
            result.status = ConfigLoadStatus::Invalid;
            result.reason = "enable_invalid";
            return result;
        }
        const std::wstring enable = trim_ascii(raw.enable.value);
        if (enable.find(L'\0') != std::wstring::npos || enable.empty())
        {
            result.status = ConfigLoadStatus::Invalid;
            result.reason = "enable_invalid";
            return result;
        }
        if (enable == L"0")
        {
            // Enable=0 短路：其余键即使非法或残留也不影响关闭结果。
            result.status = ConfigLoadStatus::Disabled;
            result.reason = "disabled";
            return result;
        }
        result.cfg.manual = enable == L"manual";
        if (!result.cfg.manual && enable != L"1")
        {
            result.status = ConfigLoadStatus::Invalid;
            result.reason = "enable_invalid";
            return result;
        }

        if (!raw.output_dir.present)
        {
            result.status = ConfigLoadStatus::Invalid;
            result.reason = "output_dir_missing";
            return result;
        }
        if (raw.output_dir.truncated)
        {
            result.status = ConfigLoadStatus::Invalid;
            result.reason = "output_dir_truncated";
            return result;
        }
        const std::wstring output_dir = trim_ascii(raw.output_dir.value);
        if (output_dir.empty())
        {
            result.status = ConfigLoadStatus::Invalid;
            result.reason = "output_dir_empty";
            return result;
        }
        if (output_dir.find(L'\0') != std::wstring::npos)
        {
            result.status = ConfigLoadStatus::Invalid;
            result.reason = "output_dir_invalid";
            return result;
        }
        if (!std::filesystem::path(output_dir).is_absolute())
        {
            result.status = ConfigLoadStatus::Invalid;
            result.reason = "output_dir_not_absolute";
            return result;
        }

        if (raw.max_events.present)
        {
            if (raw.max_events.truncated)
            {
                result.status = ConfigLoadStatus::Invalid;
                result.reason = "max_events_out_of_range";
                return result;
            }
            const std::wstring max_events = trim_ascii(raw.max_events.value);
            if (max_events.empty())
            {
                result.status = ConfigLoadStatus::Invalid;
                result.reason = "max_events_empty";
                return result;
            }
            if (!is_all_ascii_digits(max_events))
            {
                result.status = ConfigLoadStatus::Invalid;
                result.reason = "max_events_invalid";
                return result;
            }
            std::uint32_t parsed_max_events = 0;
            if (!parse_decimal_u32_strict(max_events, parsed_max_events) ||
                parsed_max_events < 1 || parsed_max_events > 64)
            {
                result.status = ConfigLoadStatus::Invalid;
                result.reason = "max_events_out_of_range";
                return result;
            }
            result.cfg.max_events = parsed_max_events;
        }

        if (raw.roi.present)
        {
            if (raw.roi.truncated)
            {
                result.status = ConfigLoadStatus::Invalid;
                result.reason = "roi_invalid";
                return result;
            }
            const std::wstring roi_value = trim_ascii(raw.roi.value);
            if (!roi_value.empty() && roi_value != L"0" && !ascii_equals_ci(roi_value, L"off"))
            {
                if (!parse_roi_value(roi_value, result.cfg.roi, result.reason))
                {
                    result.status = ConfigLoadStatus::Invalid;
                    return result;
                }
                result.cfg.use_roi = true;
            }
            else
            {
                result.cfg.use_roi = false;
                result.cfg.roi = RoiRect {};
            }
        }

        if (raw.frame_trace.present)
        {
            if (raw.frame_trace.truncated)
            {
                result.status = ConfigLoadStatus::Invalid;
                result.reason = "frame_trace_invalid";
                return result;
            }
            const std::wstring ft = trim_ascii(raw.frame_trace.value);
            if (ft.find(L'\0') != std::wstring::npos || ft.empty())
            {
                result.status = ConfigLoadStatus::Invalid;
                result.reason = "frame_trace_invalid";
                return result;
            }
            if (ft == L"0")
                result.cfg.frame_trace = false;
            else if (ft == L"1")
                result.cfg.frame_trace = true;
            else
            {
                result.status = ConfigLoadStatus::Invalid;
                result.reason = "frame_trace_invalid";
                return result;
            }
        }

        if (result.cfg.frame_trace && !result.cfg.manual)
        {
            result.status = ConfigLoadStatus::Invalid;
            result.reason = "frame_trace_requires_manual";
            return result;
        }
        if (result.cfg.manual && (!raw.max_events.present || result.cfg.max_events != 1 || !result.cfg.use_roi))
        {
            result.status = ConfigLoadStatus::Invalid;
            result.reason = !raw.max_events.present || result.cfg.max_events != 1 ? "manual_limit" : "manual_roi";
            return result;
        }
        result.cfg.output_dir = output_dir;
        result.status = ConfigLoadStatus::Loaded;
        result.reason.clear();
        return result;
    }
    catch (...)
    {
        result.status = ConfigLoadStatus::Invalid;
        result.reason = "parse_exception";
        return result;
    }
}

ConfigLoadResult load_sidecar_config(const std::filesystem::path &sidecar_path) noexcept
{
    ConfigLoadResult result;
    result.status = ConfigLoadStatus::Disabled;
    result.reason = "config_missing";
    try
    {
        if (sidecar_path.empty())
            return result;
        const DWORD attr = GetFileAttributesW(sidecar_path.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES)
            return result;
        if ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
            result.status = ConfigLoadStatus::Invalid;
            result.reason = "sidecar_not_file";
            return result;
        }

        RawCaptureIni raw;
        bool read_ok = true;
        read_ok = read_sidecar_value(sidecar_path, L"Enable", raw.enable) && read_ok;
        read_ok = read_sidecar_value(sidecar_path, L"OutputDir", raw.output_dir) && read_ok;
        read_ok = read_sidecar_value(sidecar_path, L"MaxEvents", raw.max_events) && read_ok;
        read_ok = read_sidecar_value(sidecar_path, L"Roi", raw.roi) && read_ok;
        read_ok = read_sidecar_value(sidecar_path, L"FrameTrace", raw.frame_trace) && read_ok;
        if (!read_ok)
        {
            result.status = ConfigLoadStatus::Invalid;
            result.reason = "config_read_error";
            return result;
        }

        result = parse_capture_ini(raw);
        if (result.status == ConfigLoadStatus::Loaded && !result.cfg.manual)
        {
            std::string dir_reason;
            if (!ensure_output_directory_ready_w(result.cfg.output_dir, dir_reason))
            {
                result.status = ConfigLoadStatus::Invalid;
                result.reason = dir_reason.empty() ? std::string("output_dir_create_failed")
                                                   : std::move(dir_reason);
            }
        }
        return result;
    }
    catch (...)
    {
        result.status = ConfigLoadStatus::Invalid;
        result.reason = "config_read_exception";
        return result;
    }
}

SidecarArmResult arm_from_sidecar(const std::filesystem::path &sidecar_path) noexcept
{
    SidecarArmResult out;
    try
    {
        if (stopped()) return out;
        ConfigLoadResult loaded = load_sidecar_config(sidecar_path);
        out.status = loaded.status;
        out.reason = std::move(loaded.reason);
        out.cfg = std::move(loaded.cfg);
        out.armed = false;
        if (out.status != ConfigLoadStatus::Loaded)
            return out;
        if (configure_and_arm(out.cfg))
        {
            out.armed = true;
            out.reason = out.cfg.manual ? "waiting" : "armed";
        }
        else
        {
            out.armed = false;
            out.reason = "arm_failed";
        }
        return out;
    }
    catch (...)
    {
        out.status = ConfigLoadStatus::Invalid;
        out.armed = false;
        out.reason = "arm_exception";
        return out;
    }
}

// ---------------------------------------------------------------------------
// 公开运行期 API
// ---------------------------------------------------------------------------

// 2027-01-02：手动包通过阶段转移独占，不能让重入入口碰到未闭合的 A/B。
DrawCapture::DrawCapture(ID3D11DeviceContext *context) noexcept
    : context_(context), snapshot_(g_control.load(std::memory_order_acquire))
{
    if (stage(snapshot_) == Phase::Automatic) on_render_entry(context);
    if (stage(snapshot_) != Phase::HarvestOnly || !transition(snapshot_, Phase::Polling)) return;
    auto &rs = render_state();
    const auto polling = tagged(snapshot_, Phase::Polling);
    rs.packet.manual.owner = polling;
    try
    {
        poll_packet_locked(rs, context);
        if (rs.packet.active) transition(polling, Phase::HarvestOnly);
    }
    catch (...)
    {
        clear_packet_com(rs.packet);
        if (stopped()) return;
        rs.packet = Packet {};
        ++g_stats.not_enqueued;
        transition(polling, Phase::Terminal);
    }
}

bool DrawCapture::claim(std::uint64_t match, std::uint64_t generation, std::uint64_t instance) noexcept
{
    const Phase snap_stage = stage(snapshot_);
    if (snap_stage == Phase::Automatic) return true;
    if (snap_stage == Phase::Pending && g_request.frame_trace)
    {
        // 2027-01-02（CO-RESEARCH-03）：帧 F 校验通过时保持 request_=0 且停留在 Pending，
        // 仅记录候选并在 after_upscale_submit 启动单帧溯源。
        const std::uint64_t now = now_ms();
        const bool tick_ok = now >= g_request.tick;
        const std::uint64_t claim_ms = tick_ok ? (now - g_request.tick) : 0;
        const bool focus = foreground_window() == g_request.window;
        bool on12 = false;
        const char *why = (!tick_ok || claim_ms > kRequestLifetimeMs) ? "request_expired" :
            !focus ? "focus_changed" :
            (!match || !generation) ? "missing_identity" :
            (!context_ || context_->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) ? "not_immediate" : nullptr;
        if (!why)
        {
            InteropState io {};
            io.dx11on12 = is_dx11on12_context(context_);
#if defined(RESEARCH_CAPTURE_TEST)
            io.bypass_dx11on12_guard_for_test = g_removed_test;
#endif
            if (interop_requires_reject(io))
            {
                on12 = true;
                why = "dx11on12";
            }
        }
        if (!why)
        {
            trace_arm_candidate_ = true;
            trace_arm_match_ = match;
            trace_arm_gen_ = generation;
            trace_arm_inst_ = instance;
            return false;
        }
        if (!transition(snapshot_, Phase::Claimed)) return false;
        ++g_stats.claims;
        if (on12) ++g_stats.events_rejected_interop;
        const Control owner = tagged(snapshot_, Phase::Claimed);
        auto &p = render_state().packet;
        try
        {
            init_manual(p, owner);
            request_ = 1;
            event_ = p.event_id;
            auto &m = p.manual;
            m.claimed = true;
            m.match = match;
            m.instance = instance;
            m.generation = generation;
            m.claim_ms = claim_ms;
            m.focus = focus;
            m.frame_trace_enabled = true;
            m.frame_trace_status = "aborted";
            p.pre_meta.interop.dx11on12 = on12;
            p.owner_thread_id = GetCurrentThreadId();
            p.event_status = on12 ? "rejected_interop" : "rejected";
            p.event_reason = why;
        }
        catch (...)
        {
            request_ = 0;
            clear_packet_com(p);
            if (!stopped()) p = Packet {};
            ++g_stats.not_enqueued;
            transition(owner, Phase::Terminal);
        }
        return false;
    }
    if (snap_stage == Phase::Tracing)
    {
        if (match != g_trace_anchor.match_inst.load(std::memory_order_acquire) ||
            generation == g_trace_anchor.generation.load(std::memory_order_acquire))
        {
            return false;
        }
        if (!transition(snapshot_, Phase::Claimed)) return false;
        // 2027-01-02（B1/B2 修复）：赢得 Tracing->Claimed 后立即收束溯源，早于 pre()。
        research_frame_trace::DepthCopyList depth_copies;
        research_frame_trace::TraceCapture captured = research_frame_trace::finish_frame(&depth_copies);
        ++g_stats.claims;
        const Control owner = tagged(snapshot_, Phase::Claimed);
        auto &p = render_state().packet;
        try
        {
            init_manual(p, owner);
            request_ = 1;
            event_ = p.event_id;
            auto &m = p.manual;
            const std::uint64_t now = now_ms();
            const std::uint64_t start_tick = g_trace_anchor.start_tick.load(std::memory_order_acquire);
            const bool trace_tick_ok = now >= start_tick;
            const bool claim_tick_ok = now >= g_request.tick;
            m.claimed = true;
            m.match = match;
            m.instance = instance;
            m.generation = generation;
            m.claim_ms = claim_tick_ok ? (now - g_request.tick) : 0;
            m.focus = foreground_window() == g_request.window;
            m.frame_trace_enabled = true;
            m.arm_ms_valid = true;
            m.arm_ms = g_trace_anchor.arm_ms.load(std::memory_order_acquire);
            m.trace_ms_valid = trace_tick_ok;
            m.trace_ms = trace_tick_ok ? (now - start_tick) : 0;
            m.anchor_identity_valid = true;
            m.anchor_match = g_trace_anchor.match_inst.load(std::memory_order_acquire);
            m.anchor_generation = g_trace_anchor.generation.load(std::memory_order_acquire);
            m.anchor_instance = g_trace_anchor.instance.load(std::memory_order_acquire);
            m.anchor_present_epoch_valid = true;
            m.anchor_present_epoch = g_trace_anchor.anchor_present_epoch.load(std::memory_order_acquire);
            m.capture_present_epoch_valid = true;
            m.capture_present_epoch = research_frame_trace::query_present_epoch();
            m.trace_stats = captured.stats();
            m.live_dsv_copy_truncated = depth_copies.truncated();
            p.owner_thread_id = GetCurrentThreadId();
            const char *why = (!trace_tick_ok || m.trace_ms > kTraceLifetimeMs) ? "trace_expired" :
                !m.focus ? "focus_changed" :
                (context_ != g_trace_anchor.context.load(std::memory_order_acquire)) ? "context_mismatch" :
                (!context_ || context_->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) ? "not_immediate" : nullptr;
            if (!why)
            {
                p.pre_meta.interop.dx11on12 = is_dx11on12_context(context_);
#if defined(RESEARCH_CAPTURE_TEST)
                p.pre_meta.interop.bypass_dx11on12_guard_for_test = g_removed_test;
#endif
                if (interop_requires_reject(p.pre_meta.interop))
                {
                    why = "dx11on12";
                    ++g_stats.events_rejected_interop;
                }
            }
            if (!why)
            {
                m.trace_capture = std::move(captured);
                m.has_trace_capture = true;
                m.depth_copy_sources = std::move(depth_copies);
                m.frame_trace_status = "captured";
                return true;
            }
            captured.reset();
            depth_copies.clear_unless_detached();
            m.frame_trace_status = "aborted_on_claim";
            p.event_status = p.pre_meta.interop.dx11on12 ? "rejected_interop" : "rejected";
            p.event_reason = why;
        }
        catch (...)
        {
            depth_copies.clear_unless_detached();
            request_ = 0;
            clear_packet_com(p);
            if (!stopped()) p = Packet {};
            ++g_stats.not_enqueued;
            transition(owner, Phase::Terminal);
        }
        return false;
    }
    if (snap_stage != Phase::Pending || !transition(snapshot_, Phase::Claimed)) return false;
    ++g_stats.claims;
    const Control owner = tagged(snapshot_, Phase::Claimed);
    auto &p = render_state().packet;
    try
    {
        init_manual(p, owner);
        request_ = 1;
        event_ = p.event_id;
        auto &m = p.manual;
        m.claimed = true;
        m.match = match;
        m.instance = instance;
        m.generation = generation;
        m.claim_ms = now_ms() - g_request.tick;
        m.focus = foreground_window() == g_request.window;
        p.owner_thread_id = GetCurrentThreadId();
        const char *why = m.claim_ms > kRequestLifetimeMs ? "request_expired" : !m.focus ? "focus_changed" :
            !match || !generation ? "missing_identity" : !context_ || context_->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE
                ? "not_immediate" : nullptr;
        if (!why)
        {
            p.pre_meta.interop.dx11on12 = is_dx11on12_context(context_);
#if defined(RESEARCH_CAPTURE_TEST)
            p.pre_meta.interop.bypass_dx11on12_guard_for_test = g_removed_test;
#endif
            if (interop_requires_reject(p.pre_meta.interop))
            {
                why = "dx11on12";
                ++g_stats.events_rejected_interop;
            }
        }
        if (!why) return true;
        p.event_status = p.pre_meta.interop.dx11on12 ? "rejected_interop" : "rejected";
        p.event_reason = why;
    }
    catch (...)
    {
        request_ = 0;
        clear_packet_com(p);
        if (!stopped()) p = Packet {};
        ++g_stats.not_enqueued;
        transition(owner, Phase::Terminal);
    }
    return false;
}

void DrawCapture::pre(const PreSelectionObservation &obs) noexcept
{
    if (stage(snapshot_) == Phase::Automatic) return observe_pre_selection(context_, obs);
    if (!request_ || pre_seen_ || g_control.load() != tagged(snapshot_, Phase::Claimed)) return;
    auto &rs = render_state();
    auto &p = rs.packet;
    if (p.event_status != "pending" || p.owner_thread_id != GetCurrentThreadId()) return;
    // 2027-01-02（CO-RESEARCH-04）：无论正常完成、早返或异常，离开 pre() 时立即释放短期深度拷贝源引用。
    struct DepthCopyReleaseGuard
    {
        Packet &pkt;
        ~DepthCopyReleaseGuard() noexcept
        {
            if (!stopped())
                pkt.manual.depth_copy_sources.clear_unless_detached();
        }
    } depth_copy_guard { p };
    try
    {
        pre_seen_ = true;
        p.manual.dsv_bound = obs.dsv != nullptr;
        auto interop = p.pre_meta.interop;
        interop.gpu_only_transport = obs.interop.gpu_only_transport;
        fill_pre_meta(p.pre_meta, obs, interop);
        if (!obs.has_instance_key || obs.instance_key != p.manual.match || !obs.has_render_generation ||
            obs.render_generation != p.manual.generation)
        {
            p.event_reason = "pre_identity_mismatch";
            return;
        }
        context_->GetDevice(p.device.GetAddressOf());
        if (!p.device || FAILED(p.device->GetDeviceRemovedReason()))
        {
            p.event_reason = "device_unavailable";
            return;
        }
        if (stopped()) return;
        ++g_stats.events_started;
        p.context = context_;
        p.start_tick = now_ms();
        p.timeout_ms = rs.config.packet_timeout_ms;
        const D3D11_QUERY_DESC qd { D3D11_QUERY_EVENT, 0 };
        const auto injection = rs.config.test_failure_injection;
        const bool allow = injection != TestFailureInjection::CreateQuery &&
            SUCCEEDED(p.device->CreateQuery(&qd, p.event_query.GetAddressOf())) && p.event_query;
        if (stopped()) return;
        append_pre_items(p, true, p.manual.roi, p.device.Get(), context_, obs, allow,
                         injection == TestFailureInjection::CreateStaging);
        if (p.manual.frame_trace_enabled)
        {
            ID3D11Texture2D *live_src = (p.has_pre_depth_res && p.pre_depth_res != 0)
                ? p.manual.depth_copy_sources.find_src_for_dst(p.pre_depth_res)
                : nullptr;
            p.manual.live_dsv_copy_source_observed = (live_src != nullptr);
            p.manual.live_dsv_copy_source_id = (live_src != nullptr)
                ? reinterpret_cast<std::uint64_t>(live_src)
                : 0;
            append_texture_item(p, true, p.manual.roi, p.device.Get(), context_, live_src,
                                "pre_selection_live_dsv_depth", "pre_selection", "copy_src_of_depth",
                                false, 0u, "no_live_dsv_copy_observed", allow,
                                injection == TestFailureInjection::CreateStaging);
        }
        if (!allow) p.event_reason = "create_query_failed";
    }
    catch (...) { pre_seen_ = false; }
}

bool DrawCapture::wants_post() const noexcept
{
    return stage(snapshot_) == Phase::Automatic || (request_ && pre_seen_ && !post_seen_ &&
        g_control.load() == tagged(snapshot_, Phase::Claimed));
}

void DrawCapture::post(const PostSelectionObservation &obs, std::uint64_t instance) noexcept
{
    if (stage(snapshot_) == Phase::Automatic) return observe_post_selection(context_, obs);
    if (!wants_post()) return;
    auto &rs = render_state();
    auto &p = rs.packet;
    if (p.owner_thread_id != GetCurrentThreadId()) return;
    try
    {
        post_seen_ = true;
        p.manual.post_instance = instance;
        auto interop = p.pre_meta.interop;
        interop.gpu_only_transport = obs.interop.gpu_only_transport;
        fill_post_meta(p.post_meta, obs, interop);
        if (!p.event_query) return;
        const auto &a = p.pre_meta;
        if (!obs.has_instance_key || obs.instance_key != a.instance_key || !obs.has_render_generation ||
            obs.render_generation != a.render_generation || !a.has_frame_index || !obs.has_frame_index ||
            obs.frame_index != a.frame_index || instance != p.manual.instance ||
            instance != p.manual.match)
        {
            p.event_reason = "post_identity_mismatch";
            return;
        }
        append_post_items(p, true, p.manual.roi, p.device.Get(), context_, obs, true,
                          rs.config.test_failure_injection == TestFailureInjection::CreateStaging);
        if (stopped()) return;
        if (std::none_of(p.items.begin(), p.items.end(), [](const auto &it) { return it.issued_copy; }))
        {
            p.event_reason = "no_capturable_items";
            return;
        }
#if defined(RESEARCH_CAPTURE_TEST)
        ++g_ends;
#endif
        context_->End(p.event_query.Get());
        p.query_ended = true;
    }
    catch (...) { post_seen_ = false; }
}

DrawCapture::~DrawCapture() noexcept { close(false, false); }
void DrawCapture::receipt(bool dispatched) noexcept { close(true, dispatched); }

void DrawCapture::after_upscale_submit(std::uint32_t render_w,
                                       std::uint32_t render_h,
                                       std::uint64_t present_epoch) noexcept
{
    if (!trace_arm_candidate_) return;
    trace_arm_candidate_ = false;
    if (stage(g_control.load(std::memory_order_acquire)) != Phase::Pending || stopped())
        return;
    const std::uint64_t now = now_ms();
    if (foreground_window() != g_request.window) return;
    if (now < g_request.tick || (now - g_request.tick) > kRequestLifetimeMs) return;
    if (render_w == 0 || render_h == 0) return;

    const std::uint64_t arm_ms = now - g_request.tick;
    // 2027-01-02（B1 修复）：先发布全部锚点字段，再 begin_frame()，最后 CAS Pending->Tracing。
    g_trace_anchor.context.store(context_, std::memory_order_relaxed);
    g_trace_anchor.thread_id.store(GetCurrentThreadId(), std::memory_order_relaxed);
    g_trace_anchor.match_inst.store(trace_arm_match_, std::memory_order_relaxed);
    g_trace_anchor.generation.store(trace_arm_gen_, std::memory_order_relaxed);
    g_trace_anchor.instance.store(trace_arm_inst_, std::memory_order_relaxed);
    g_trace_anchor.render_w.store(render_w, std::memory_order_relaxed);
    g_trace_anchor.render_h.store(render_h, std::memory_order_relaxed);
    g_trace_anchor.anchor_present_epoch.store(present_epoch, std::memory_order_relaxed);
    g_trace_anchor.arm_ms.store(arm_ms, std::memory_order_relaxed);
    g_trace_anchor.start_tick.store(now, std::memory_order_release);
    g_trace_anchor.valid.store(true, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);

    // 2027-01-02（MINOR-7）：begin_frame 前再确认本会话仍处于 Pending 且未停机，并记录精确 epoch。
    if (g_control.load(std::memory_order_acquire) != snapshot_ ||
        stage(snapshot_) != Phase::Pending || stopped())
    {
        return;
    }
    std::uint64_t trace_epoch = 0;
    const bool begun = research_frame_trace::begin_frame(
        context_, GetCurrentThreadId(), render_w, render_h,
        present_epoch, trace_arm_match_, trace_arm_gen_, trace_arm_inst_, &trace_epoch);
    if (!begun)
    {
        if (!transition(snapshot_, Phase::Claimed)) return;
        const Control owner = tagged(snapshot_, Phase::Claimed);
        try
        {
            Packet failed;
            init_manual(failed, owner);
            failed.manual.frame_trace_enabled = true;
            failed.manual.frame_trace_status = "begin_failed";
            failed.manual.arm_ms_valid = true;
            failed.manual.arm_ms = arm_ms;
            failed.manual.anchor_identity_valid = true;
            failed.manual.anchor_match = trace_arm_match_;
            failed.manual.anchor_generation = trace_arm_gen_;
            failed.manual.anchor_instance = trace_arm_inst_;
            failed.manual.anchor_present_epoch_valid = true;
            failed.manual.anchor_present_epoch = present_epoch;
            failed.event_status = "failed";
            failed.event_reason = "trace_begin_failed";
            ++g_stats.events_failed;
            submit_manual(failed);
        }
        catch (...)
        {
            ++g_stats.not_enqueued;
            transition(owner, Phase::Terminal);
        }
        return;
    }

#if defined(RESEARCH_CAPTURE_TEST)
    if (auto hook = g_after_begin_before_trace_cas.exchange(nullptr, std::memory_order_acq_rel))
        hook();
#endif
    if (!transition(snapshot_, Phase::Tracing))
    {
        // 已被 manual_poll 超时/失焦抢占：仅中止本次 begin_frame 对应会话，绝不误杀新会话。
        research_frame_trace::abort_frame(trace_epoch);
        return;
    }
}

void DrawCapture::close(bool returned, bool ok) noexcept
{
    if (!request_) return;
    request_ = 0;
    const auto owner = tagged(snapshot_, Phase::Claimed);
    if (g_control.load() != owner) return;
    auto &rs = render_state();
    auto &p = rs.packet;
    if (p.session_id != (owner >> 8) || p.event_id != event_ || p.owner_thread_id != GetCurrentThreadId()) return;
    if (returned)
    {
        ++g_stats.receipts;
        p.manual.returned = true;
        p.manual.ok = ok;
        const std::uint64_t now = now_ms();
        // 2027-01-02（MINOR-8）：时钟回拨时 fail-closed，避免无符号下溢误判或放行。
        p.manual.dispatch_ms = (now >= g_request.tick) ? (now - g_request.tick) : (kRequestLifetimeMs + 1);
        p.manual.return_focus = foreground_window() == g_request.window;
        if (p.query_ended && post_seen_)
        {
            transition(owner, Phase::HarvestOnly);
            return;
        }
    }
    try
    {
        if (p.event_status == "pending") p.event_status = "failed";
        if (p.event_reason.empty()) p.event_reason = !post_seen_ ? "missing_post" : "missing_receipt";
        abandon_packet_locked(rs, ItemStatus::AbandonedIncompleteEvent, p.event_status, p.event_reason);
    }
    catch (...)
    {
        ++g_stats.not_enqueued;
        clear_packet_com(p);
        if (!stopped()) p = Packet {};
        transition(owner, Phase::Terminal);
    }
}

Phase phase() noexcept
{
    return stage(g_control.load(std::memory_order_acquire));
}

bool wants_frame_trace_hooks() noexcept
{
    return g_wants_frame_trace_hooks.load(std::memory_order_acquire);
}

bool is_armed() noexcept
{
    return phase() == Phase::Automatic;
}

static bool take_manual_directory(CaptureConfig &cfg)
{
    if (cfg.max_events != 1 || !cfg.use_roi || !cfg.roi.width || !cfg.roi.height ||
        !std::filesystem::path(cfg.output_dir).is_absolute() || !std::filesystem::is_directory(cfg.output_dir) ||
        !std::filesystem::is_empty(cfg.output_dir)) return false;
    cfg.output_dir = join_wide(cfg.output_dir, L"manual-01");
    if (!CreateDirectoryW(cfg.output_dir.c_str(), nullptr)) return false;
    const auto probe = join_wide(cfg.output_dir, L".write_probe");
    return write_bytes_wide(probe, "", 0, true) && DeleteFileW(probe.c_str());
}

bool configure_and_arm(const CaptureConfig &cfg)
{
    if (cfg.output_dir.empty())
        return false;
    Control old = g_control.load();
    if (stage(old) != Phase::Off && (cfg.manual || stage(old) != Phase::Automatic)) return false;
    const Control start = tagged((g_session_counter.fetch_add(1) + 1) << 8, Phase::Starting);
    if (!g_control.compare_exchange_strong(old, start)) return false;
    research_frame_trace::abort_frame();
    g_trace_anchor.clear();
    g_wants_frame_trace_hooks.store(false, std::memory_order_release);
    auto reject = [start]()
    {
        g_wants_frame_trace_hooks.store(false, std::memory_order_release);
        transition(start, Phase::Off);
        return false;
    };
    try
    {
        CaptureConfig prepared = cfg;
        if (cfg.manual && !take_manual_directory(prepared)) return reject();
        if (stopped()) return false;
        RenderState &rs = render_state();
        (void)writer_state();
        g_state_initialized.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(rs.mutex);
            if (rs.packet.active)
            {
                abandon_packet_locked(rs, ItemStatus::AbandonedShutdown,
                                      "abandoned_shutdown", "reconfigure");
            }
            rs.config = std::move(prepared);
            if (rs.config.writer_queue_capacity == 0)
                rs.config.writer_queue_capacity = 1;
            if (rs.config.packet_timeout_ms == 0)
                rs.config.packet_timeout_ms = 5000;
            rs.configured = true;
            rs.skip_post_this_event = false;
            rs.events_started_in_arm = 0;
            rs.session_seq = start >> 8;
        }
        if (stopped() || !ensure_writer_started(cfg.writer_queue_capacity, cfg.writer_test_delay_ms))
            return reject();
        const bool ok = transition(start, cfg.manual ? Phase::Waiting : Phase::Automatic);
        // 2027-01-02（Note 2）：仅在成功转入 Waiting 且 manual+frame_trace 时置 true。
        g_wants_frame_trace_hooks.store(ok && cfg.manual && cfg.frame_trace, std::memory_order_release);
        return ok;
    }
    catch (...)
    {
        return reject();
    }
}

void disarm() noexcept
{
    const Control word = g_control.load();
    if (stage(word) != Phase::Automatic)
    {
        if (stage(word) != Phase::Off) shutdown();
        return;
    }
    if (!transition(word, Phase::Off)) return;
    g_wants_frame_trace_hooks.store(false, std::memory_order_release);
    if (!g_state_initialized.load(std::memory_order_relaxed))
        return;
    try
    {
        RenderState &rs = render_state();
        std::lock_guard<std::mutex> lock(rs.mutex);
        if (rs.packet.active)
        {
            g_stats.harvest_abandoned_shutdown.fetch_add(1, std::memory_order_relaxed);
            abandon_packet_locked(rs, ItemStatus::AbandonedShutdown,
                                  "abandoned_shutdown", "disarm");
        }
        rs.skip_post_this_event = false;
    }
    catch (...)
    {
    }
}

void on_render_entry(ID3D11DeviceContext *context) noexcept
{
    if (!is_armed())
        return;
    try
    {
        on_render_entry_impl(context);
    }
    catch (...)
    {
        fail_packet_on_exception();
    }
}

void observe_pre_selection(ID3D11DeviceContext *context, const PreSelectionObservation &obs) noexcept
{
    if (!is_armed())
        return;
    try
    {
        observe_pre_selection_impl(context, obs);
    }
    catch (...)
    {
        fail_packet_on_exception();
    }
}

void observe_post_selection(ID3D11DeviceContext *context, const PostSelectionObservation &obs) noexcept
{
    if (!is_armed())
        return;
    try
    {
        observe_post_selection_impl(context, obs);
    }
    catch (...)
    {
        fail_packet_on_exception();
    }
}

void shutdown() noexcept
{
    Control word = g_control.load();
    do
    {
        if (stage(word) == Phase::Detached || stage(word) == Phase::Stopping || stage(word) == Phase::Starting)
            return;
    } while (!g_control.compare_exchange_weak(word, tagged(word, Phase::Stopping)));
    const auto stopping = tagged(word, Phase::Stopping);
    // 2027-01-02（B2 修复）：join 之前即刻停录，防止退出窗口内渲染线程继续向追踪器写入。
    research_frame_trace::abort_frame();
    g_wants_frame_trace_hooks.store(false, std::memory_order_release);
    try
    {
        if (!g_state_initialized.load(std::memory_order_acquire))
        {
            g_trace_anchor.clear();
            transition(stopping, Phase::Off);
            return;
        }
        Packet pending;
        {
            RenderState &rs = render_state();
            std::lock_guard<std::mutex> lock(rs.mutex);
            if (rs.packet.active)
            {
                Packet &p = rs.packet;
                g_stats.harvest_abandoned_shutdown.fetch_add(1, std::memory_order_relaxed);
                for (ItemRecord &it : p.items)
                {
                    if (!it.final_counted)
                        mark_item_final(it, ItemStatus::AbandonedShutdown, "shutdown");
                }
                p.event_status = "abandoned_shutdown";
                p.event_reason = "shutdown";
                g_stats.events_failed.fetch_add(1, std::memory_order_relaxed);
                if (p.manual.owner) p.manual.owner = stopping;
                if (p.manual.has_trace_capture)
                {
                    p.manual.trace_capture.reset();
                    p.manual.has_trace_capture = false;
                    p.manual.frame_trace_status = "aborted";
                }
                enqueue_metadata_only(p);
                // 先移出 COM/CPU 缓冲，等写盘线程收尾后再释放（严格满足先停线程）。
                pending = std::move(p);
                p = Packet {};
            }
            rs.skip_post_this_event = false;
        }

        WriterState &ws = writer_state();
        std::thread *thread_to_join = nullptr;
        {
            std::lock_guard<std::mutex> lock(ws.mutex);
#if defined(RESEARCH_CAPTURE_TEST)
            if (g_paused.exchange(false))
            {
                ws.queue.clear(); // 仅预填的占位任务，永不作为请求做写盘。
                ws.queue_size = ws.injected = 0;
            }
#endif
            ws.drain_stop.store(true, std::memory_order_relaxed);
            thread_to_join = ws.thread;
            ws.thread = nullptr;
        }
        ws.cv.notify_all();
        if (thread_to_join != nullptr)
        {
            if (thread_to_join->joinable())
                thread_to_join->join();
            delete thread_to_join;
        }
        {
            std::lock_guard<std::mutex> lock(ws.mutex);
            ws.queue.clear();
            ws.queue_size = 0;
            ws.inflight = 0;
            ws.drain_stop.store(false, std::memory_order_relaxed);
        }
        ws.cv.notify_all();
        clear_packet_com(pending);
        pending = Packet {};
        research_frame_trace::abort_frame();
        g_trace_anchor.clear();
        g_wants_frame_trace_hooks.store(false, std::memory_order_release);
        transition(stopping, Phase::Off);
    }
    catch (...)
    {
    }
}

void detach_on_process_exit() noexcept
{
    // 2027-01-02：不假定 CRT 和 DETACH 顺序；不遍历可能正被修改的包。进程态永不析构，
    // 交 OS 回收。writer 至迟下次轮询看到终止；不支持运行时 FreeLibrary。
    research_frame_trace::detach_on_process_exit();
    g_control.exchange(static_cast<Control>(Phase::Detached), std::memory_order_acq_rel);
    g_hard_stop.store(true, std::memory_order_release);
}

Stats get_stats() noexcept
{
    Stats s;
    s.requests = g_stats.requests.load();
    s.claims = g_stats.claims.load();
    s.receipts = g_stats.receipts.load();
    s.not_enqueued = g_stats.not_enqueued.load();
    s.events_requested = g_stats.events_requested.load(std::memory_order_relaxed);
    s.events_started = g_stats.events_started.load(std::memory_order_relaxed);
    s.events_completed = g_stats.events_completed.load(std::memory_order_relaxed);
    s.events_busy_dropped = g_stats.events_busy_dropped.load(std::memory_order_relaxed);
    s.events_rejected_interop = g_stats.events_rejected_interop.load(std::memory_order_relaxed);
    s.events_failed = g_stats.events_failed.load(std::memory_order_relaxed);
    s.harvest_pending = g_stats.harvest_pending.load(std::memory_order_relaxed);
    s.harvest_completed = g_stats.harvest_completed.load(std::memory_order_relaxed);
    s.harvest_abandoned_context_mismatch =
        g_stats.harvest_abandoned_context_mismatch.load(std::memory_order_relaxed);
    s.harvest_abandoned_wrong_thread =
        g_stats.harvest_abandoned_wrong_thread.load(std::memory_order_relaxed);
    s.harvest_abandoned_device_removed =
        g_stats.harvest_abandoned_device_removed.load(std::memory_order_relaxed);
    s.harvest_abandoned_timeout =
        g_stats.harvest_abandoned_timeout.load(std::memory_order_relaxed);
    s.harvest_abandoned_shutdown =
        g_stats.harvest_abandoned_shutdown.load(std::memory_order_relaxed);
    s.items_requested = g_stats.items_requested.load(std::memory_order_relaxed);
    s.items_captured = g_stats.items_captured.load(std::memory_order_relaxed);
    s.items_rejected = g_stats.items_rejected.load(std::memory_order_relaxed);
    s.items_failed = g_stats.items_failed.load(std::memory_order_relaxed);
    s.writer_enqueued = g_stats.writer_enqueued.load(std::memory_order_relaxed);
    s.writer_dropped_queue_full = g_stats.writer_dropped_queue_full.load(std::memory_order_relaxed);
    s.writer_written = g_stats.writer_written.load(std::memory_order_relaxed);
    s.writer_failed = g_stats.writer_failed.load(std::memory_order_relaxed);
    if (!stopped() && g_state_initialized.load(std::memory_order_relaxed))
    {
        WriterState &ws = writer_state();
        std::lock_guard<std::mutex> lock(ws.mutex);
        s.writer_pending = ws.queue_size + ws.inflight;
    }
    return s;
}

void reset_stats_for_test() noexcept
{
    reset_stats_atomics();
}

bool wait_for_writer_idle(std::uint32_t timeout_ms) noexcept
{
    if (stopped() || !g_state_initialized.load(std::memory_order_relaxed))
        return true;
    WriterState &ws = writer_state();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    // 2027-01-01（代码审核 m3）：与 writer/enqueue 共用同一把锁与条件变量，
    // 同一锁内检查 queue.empty() 与 inflight==0，消除 0/0 竞态窗口。
    std::unique_lock<std::mutex> lock(ws.mutex);
    auto idle = [&ws]() -> bool
    {
        return ws.queue.empty() && ws.inflight == 0;
    };
    if (idle())
        return true;
    return ws.cv.wait_until(lock, deadline, idle);
}

#if defined(RESEARCH_CAPTURE_TEST)
namespace fixture
{
bool sample(Sample input)
{
    if (phase() != Phase::Waiting || g_sample_ready) return false;
    g_sample = input;
    g_sample_ready = true;
    const auto end = GetTickCount64() + 1000;
    while (g_sample_ready && GetTickCount64() < end) Sleep(1);
    return !g_sample_ready;
}
void clock_ms(std::uint64_t ms) { g_clock = ms; }
void foreground(unsigned window) { g_window = window; }
void hold_poll(bool pending) { g_hold = pending; }
void allow_removed_device_test(bool enabled) { g_removed_test = enabled; }
unsigned key_reads() { return g_key_reads.load(); }
void inject_once(ThrowAt site) { g_throw = site; }
unsigned map_calls() { return g_maps.load(); }
unsigned unmap_calls() { return g_unmaps.load(); }
unsigned end_calls() { return g_ends.load(); }
bool prefill_queue()
{
    auto &ws = writer_state();
    std::lock_guard<std::mutex> lock(ws.mutex);
    if (!ws.queue.empty() || ws.inflight || phase() != Phase::Pending) return false;
    g_paused = true;
    ws.injected = ws.capacity.load();
    ws.queue.resize(ws.injected);
    ws.queue_size = ws.queue.size();
    return ws.injected && ws.queue_size == ws.capacity.load();
}
bool writer_busy()
{
    auto &ws = writer_state();
    std::lock_guard<std::mutex> lock(ws.mutex);
    return ws.inflight == 1;
}
void hold_locks(std::atomic<bool> &ready, const std::atomic<bool> &release)
{
    std::lock_guard<std::mutex> render_lock(render_state().mutex);
    std::lock_guard<std::mutex> writer_lock(writer_state().mutex);
    ready = true;
    while (!release) std::this_thread::yield();
}
bool permanently_stopped() { return phase() == Phase::Detached && g_hard_stop; }
void set_after_begin_before_trace_cas_hook(void (*fn)() noexcept)
{
    g_after_begin_before_trace_cas.store(fn, std::memory_order_release);
}
void set_frame_trace_max_bytes(std::uint64_t max_bytes)
{
    g_test_frame_trace_max_bytes.store(max_bytes, std::memory_order_release);
}
} // namespace fixture
#endif

} // namespace research_capture
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS

