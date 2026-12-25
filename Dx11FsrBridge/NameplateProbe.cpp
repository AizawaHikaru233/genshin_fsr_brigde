// ============================================================================
// NameplateProbe.cpp — 诊断探针实现（仅 DX11FSRBRIDGE_ENABLE_DIAGNOSTICS 构型编译）
//
// 设计要点：
//   · 热路径入口 is_capturing()/is_skip_active() 只做一次 relaxed atomic 读；
//   · 热键在 on_fsr_dispatch（每帧仅 1~2 次）里轮询，绝不在每次 Draw 里调 GetAsyncKeyState；
//   · 录制缓冲上限 8192 条：只记录 RTV[0] 尺寸等于 FSR render 尺寸的绘制，超出后放弃
//     继续追加但保留已录条目（dropped 计数），并在下一次 on_fsr_dispatch 立即收尾落盘；
//   · 全部临时 COM 对象严格配对 Release，防止引用计数泄漏；
//   · 文件落盘统一用 CreateFileW(L"CREATE_ALWAYS", FILE_SHARE_READ) 字节写，避免 CRT 流锁。
// ============================================================================

#include <Windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include "NameplateProbe.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace nameplate_probe
{

using Microsoft::WRL::ComPtr;

namespace
{

constexpr std::size_t k_max_draws_per_frame = 8192;
constexpr std::size_t k_last_draws_dump_count = 80;
constexpr std::size_t k_max_srvs_recorded = 8;
constexpr DWORD k_default_probe_hotkey = 118; // VK_F7
constexpr DWORD k_default_skip_hotkey = 119;  // VK_F8

struct SrvBrief
{
    int slot = -1;
    UINT width = 0;
    UINT height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

struct DrawRecord
{
    std::uint64_t seq = 0;
    DrawApi api = DrawApi::DrawIndexed;
    UINT count = 0;
    UINT instance_count = 1;
    UINT start_loc = 0;
    INT base_vertex = 0;
    std::uint64_t ps_hash = 0;
    std::size_t ps_size = 0;
    std::uint64_t vs_hash = 0;
    std::size_t vs_size = 0;
    UINT rtv_count = 0;
    bool has_dsv = false;
    DXGI_FORMAT dsv_format = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT rtv0_format = DXGI_FORMAT_UNKNOWN;
    UINT rtv0_w = 0;
    UINT rtv0_h = 0;
    std::uint64_t rtv0_ptr = 0;
    bool blend_enable = false;
    D3D11_BLEND src_blend = D3D11_BLEND_ZERO;
    D3D11_BLEND dst_blend = D3D11_BLEND_ZERO;
    D3D11_BLEND_OP blend_op = D3D11_BLEND_OP_ADD;
    D3D11_BLEND src_blend_alpha = D3D11_BLEND_ZERO;
    D3D11_BLEND dst_blend_alpha = D3D11_BLEND_ZERO;
    D3D11_BLEND_OP blend_op_alpha = D3D11_BLEND_OP_ADD;
    UINT8 write_mask = 0;
    bool depth_enable = false;
    D3D11_DEPTH_WRITE_MASK depth_write_mask = D3D11_DEPTH_WRITE_MASK_ZERO;
    D3D11_COMPARISON_FUNC depth_func = D3D11_COMPARISON_NEVER;
    bool stencil_enable = false;
    float vp_x = 0.0f;
    float vp_y = 0.0f;
    float vp_w = 0.0f;
    float vp_h = 0.0f;
    std::vector<SrvBrief> srvs;
};

struct CaptureState
{
    std::atomic<bool> active { false };
    std::atomic<bool> finish_requested { false };
    std::uint64_t capture_id = 0;
    std::uint64_t frame_index = 0;
    std::uint64_t total_draws_all = 0;
    std::uint64_t render_rt_draws = 0;
    std::uint64_t dropped_draws = 0;
    UINT target_render_w = 0;
    UINT target_render_h = 0;
    std::vector<DrawRecord> records;
};

std::mutex g_state_mutex;
CaptureState g_capture;
std::atomic<bool> g_skip_active { false };

PsLookupFn g_ps_lookup = nullptr;
VsLookupFn g_vs_lookup = nullptr;
LogFn g_log_fn = nullptr;
std::wstring g_output_dir;
std::uint64_t g_skip_ps_hash = 0;
DWORD g_probe_hotkey = k_default_probe_hotkey;
DWORD g_skip_hotkey = k_default_skip_hotkey;
bool g_probe_hotkey_prev = false;
bool g_skip_hotkey_prev = false;
std::uint64_t g_capture_seq = 0;

// 记录当前录制中的采集目标尺寸（由 on_fsr_dispatch 每次 dispatch 刷新，
// 供 record_draw 在热路径无锁读取）。
std::atomic<std::uint32_t> g_target_render_w { 0 };
std::atomic<std::uint32_t> g_target_render_h { 0 };

const char *blend_name(D3D11_BLEND b)
{
    switch (b)
    {
        case D3D11_BLEND_ZERO: return "ZERO";
        case D3D11_BLEND_ONE: return "ONE";
        case D3D11_BLEND_SRC_COLOR: return "SRC_COLOR";
        case D3D11_BLEND_INV_SRC_COLOR: return "INV_SRC_COLOR";
        case D3D11_BLEND_SRC_ALPHA: return "SRC_ALPHA";
        case D3D11_BLEND_INV_SRC_ALPHA: return "INV_SRC_ALPHA";
        case D3D11_BLEND_DEST_ALPHA: return "DEST_ALPHA";
        case D3D11_BLEND_INV_DEST_ALPHA: return "INV_DEST_ALPHA";
        case D3D11_BLEND_DEST_COLOR: return "DEST_COLOR";
        case D3D11_BLEND_INV_DEST_COLOR: return "INV_DEST_COLOR";
        case D3D11_BLEND_SRC_ALPHA_SAT: return "SRC_ALPHA_SAT";
        case D3D11_BLEND_BLEND_FACTOR: return "BLEND_FACTOR";
        case D3D11_BLEND_INV_BLEND_FACTOR: return "INV_BLEND_FACTOR";
        default: return "OTHER";
    }
}

const char *blend_op_name(D3D11_BLEND_OP op)
{
    switch (op)
    {
        case D3D11_BLEND_OP_ADD: return "ADD";
        case D3D11_BLEND_OP_SUBTRACT: return "SUBTRACT";
        case D3D11_BLEND_OP_REV_SUBTRACT: return "REV_SUBTRACT";
        case D3D11_BLEND_OP_MIN: return "MIN";
        case D3D11_BLEND_OP_MAX: return "MAX";
        default: return "OTHER";
    }
}

const char *depth_func_name(D3D11_COMPARISON_FUNC f)
{
    switch (f)
    {
        case D3D11_COMPARISON_NEVER: return "NEVER";
        case D3D11_COMPARISON_LESS: return "LESS";
        case D3D11_COMPARISON_EQUAL: return "EQUAL";
        case D3D11_COMPARISON_LESS_EQUAL: return "LESS_EQUAL";
        case D3D11_COMPARISON_GREATER: return "GREATER";
        case D3D11_COMPARISON_NOT_EQUAL: return "NOT_EQUAL";
        case D3D11_COMPARISON_GREATER_EQUAL: return "GREATER_EQUAL";
        case D3D11_COMPARISON_ALWAYS: return "ALWAYS";
        default: return "OTHER";
    }
}

bool parse_hex_u64(const std::wstring &text, std::uint64_t &out)
{
    if (text.empty())
        return false;
    size_t parsed = 0;
    try
    {
        out = std::stoull(text, &parsed, 0);
    }
    catch (...)
    {
        return false;
    }
    return parsed == text.size();
}

void log_line(const std::string &line)
{
    if (g_log_fn != nullptr)
        g_log_fn(line);
}

void append_bytes(HANDLE file, const char *data, std::size_t len)
{
    if (file == INVALID_HANDLE_VALUE || data == nullptr || len == 0)
        return;
    DWORD written = 0;
    WriteFile(file, data, static_cast<DWORD>(len), &written, nullptr);
}

void append_str(HANDLE file, const std::string &s)
{
    append_bytes(file, s.data(), s.size());
}

void write_capture_file_locked(std::uint64_t capture_id,
                               ID3D11Texture2D *color_tex,
                               ID3D11Texture2D *depth_tex,
                               ID3D11Texture2D *motion_tex,
                               ID3D11Texture2D *output_tex,
                               std::uint32_t display_w,
                               std::uint32_t display_h,
                               std::uint64_t frame_index)
{
    const CaptureState &cap = g_capture;
    const std::uint64_t color_key = reinterpret_cast<std::uint64_t>(color_tex);

    std::uint64_t fsr_color_draws = 0;
    std::uint64_t fsr_color_blended = 0;
    for (const DrawRecord &r : cap.records)
    {
        if (r.rtv0_ptr != 0 && r.rtv0_ptr == color_key)
        {
            fsr_color_draws++;
            if (r.blend_enable)
                fsr_color_blended++;
        }
    }

    std::filesystem::path out_path = std::filesystem::path(g_output_dir) /
        (L"nameplate_probe_frame_" + std::to_wstring(capture_id) + L".txt");

    HANDLE file = CreateFileW(out_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                              nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        log_line("nameplate_probe_write_failed capture=" + std::to_string(capture_id) +
                 " err=" + std::to_string(GetLastError()));
        return;
    }

    char tmp[1024] {};
    auto emit_line_fmt = [&](const char *fmt, auto... args)
    {
        int n = std::snprintf(tmp, sizeof(tmp), fmt, args...);
        if (n > 0)
        {
            std::size_t len = std::min<std::size_t>(static_cast<std::size_t>(n), sizeof(tmp) - 1);
            append_bytes(file, tmp, len);
        }
    };

    append_str(file, "=== nameplate_probe capture ===\n");
    emit_line_fmt("capture_id=%llu\n", static_cast<unsigned long long>(capture_id));
    emit_line_fmt("frame_index=%llu\n", static_cast<unsigned long long>(frame_index));
    emit_line_fmt("render=%ux%u\n", cap.target_render_w, cap.target_render_h);
    emit_line_fmt("display=%ux%u\n", display_w, display_h);
    emit_line_fmt("color_tex=0x%llx depth_tex=0x%llx motion_tex=0x%llx output_tex=0x%llx\n",
                  static_cast<unsigned long long>(color_key),
                  static_cast<unsigned long long>(reinterpret_cast<std::uint64_t>(depth_tex)),
                  static_cast<unsigned long long>(reinterpret_cast<std::uint64_t>(motion_tex)),
                  static_cast<unsigned long long>(reinterpret_cast<std::uint64_t>(output_tex)));
    emit_line_fmt("total_draws_all=%llu\n", static_cast<unsigned long long>(cap.total_draws_all));
    emit_line_fmt("render_rt_draws=%llu\n", static_cast<unsigned long long>(cap.render_rt_draws));
    emit_line_fmt("dropped_draws=%llu\n", static_cast<unsigned long long>(cap.dropped_draws));
    emit_line_fmt("fsr_color_draws=%llu\n", static_cast<unsigned long long>(fsr_color_draws));
    emit_line_fmt("fsr_color_blended_draws=%llu\n", static_cast<unsigned long long>(fsr_color_blended));
    append_str(file, "\n");

    auto emit_draw_line = [&](const DrawRecord &r)
    {
        emit_line_fmt(
            "seq=%llu api=%s cnt=%u inst=%u start=%u base=%d ps=0x%llx(%zu) vs=0x%llx(%zu) "
            "rtv=%u rtv0=0x%llx:%ux%u:fmt%d dsv=%d:fmt%d "
            "blend=[%d %s/%s/%s %s/%s/%s wm=0x%02x] "
            "dss=[%d %s %s se=%d] vp=[%.1f,%.1f,%.1fx%.1f] srvs=",
            static_cast<unsigned long long>(r.seq),
            draw_api_name(r.api),
            r.count, r.instance_count, r.start_loc, static_cast<int>(r.base_vertex),
            static_cast<unsigned long long>(r.ps_hash), r.ps_size,
            static_cast<unsigned long long>(r.vs_hash), r.vs_size,
            r.rtv_count,
            static_cast<unsigned long long>(r.rtv0_ptr), r.rtv0_w, r.rtv0_h,
            static_cast<int>(r.rtv0_format),
            r.has_dsv ? 1 : 0, static_cast<int>(r.dsv_format),
            r.blend_enable ? 1 : 0,
            blend_name(r.src_blend), blend_name(r.dst_blend), blend_op_name(r.blend_op),
            blend_name(r.src_blend_alpha), blend_name(r.dst_blend_alpha), blend_op_name(r.blend_op_alpha),
            static_cast<unsigned int>(r.write_mask),
            r.depth_enable ? 1 : 0, depth_func_name(r.depth_func),
            r.depth_write_mask == D3D11_DEPTH_WRITE_MASK_ALL ? "WRITE_ALL" : "WRITE_ZERO",
            r.stencil_enable ? 1 : 0,
            r.vp_x, r.vp_y, r.vp_w, r.vp_h);
        for (std::size_t i = 0; i < r.srvs.size(); ++i)
        {
            if (i != 0)
                append_str(file, ";");
            const SrvBrief &s = r.srvs[i];
            emit_line_fmt("%d:%ux%u:fmt%d", s.slot, s.width, s.height, static_cast<int>(s.format));
        }
        append_str(file, "\n");
    };

    // Section 1: FSR ColorRT Blended Draws (chronological)
    append_str(file, "## FSR ColorRT Blended Draws (chronological; rtv0==color_tex && blend_en==1)\n");
    for (const DrawRecord &r : cap.records)
    {
        if (r.rtv0_ptr != 0 && r.rtv0_ptr == color_key && r.blend_enable)
            emit_draw_line(r);
    }
    append_str(file, "\n");

    // Section 2: FSR ColorRT Last 80 Draws (all blend states)
    append_str(file, "## FSR ColorRT Last Draws (all, tail 80; rtv0==color_tex)\n");
    std::vector<std::size_t> fsr_indices;
    fsr_indices.reserve(cap.records.size());
    for (std::size_t i = 0; i < cap.records.size(); ++i)
    {
        if (cap.records[i].rtv0_ptr != 0 && cap.records[i].rtv0_ptr == color_key)
            fsr_indices.push_back(i);
    }
    std::size_t start_idx = 0;
    if (fsr_indices.size() > k_last_draws_dump_count)
        start_idx = fsr_indices.size() - k_last_draws_dump_count;
    for (std::size_t k = start_idx; k < fsr_indices.size(); ++k)
        emit_draw_line(cap.records[fsr_indices[k]]);
    append_str(file, "\n");

    // Section 3: Summary by PS hash (all render-size RT draws)
    struct PsSummary
    {
        std::uint64_t ps_hash = 0;
        std::uint64_t calls = 0;
        std::uint64_t fsr_color_calls = 0;
        std::uint64_t other_rt_calls = 0;
        std::uint64_t min_seq = 0;
        std::uint64_t max_seq = 0;
        UINT min_cnt = 0xFFFFFFFFu;
        UINT max_cnt = 0;
        DXGI_FORMAT rtv0_format = DXGI_FORMAT_UNKNOWN;
        bool blend_enable = false;
        D3D11_DEPTH_WRITE_MASK dwm = D3D11_DEPTH_WRITE_MASK_ZERO;
        bool has_dsv = false;
        std::vector<SrvBrief> sample_srvs;
    };
    std::vector<PsSummary> summaries;
    std::unordered_map<std::uint64_t, std::size_t> ps_index;
    for (const DrawRecord &r : cap.records)
    {
        auto it = ps_index.find(r.ps_hash);
        std::size_t idx = 0;
        if (it == ps_index.end())
        {
            idx = summaries.size();
            ps_index.emplace(r.ps_hash, idx);
            PsSummary s {};
            s.ps_hash = r.ps_hash;
            s.calls = 0;
            s.fsr_color_calls = 0;
            s.other_rt_calls = 0;
            s.min_seq = r.seq;
            s.max_seq = r.seq;
            s.min_cnt = 0xFFFFFFFFu;
            s.max_cnt = 0;
            s.rtv0_format = r.rtv0_format;
            s.blend_enable = r.blend_enable;
            s.dwm = r.depth_write_mask;
            s.has_dsv = r.has_dsv;
            s.sample_srvs = r.srvs;
            summaries.push_back(std::move(s));
        }
        else
        {
            idx = it->second;
        }
        PsSummary &s = summaries[idx];
        s.calls++;
        if (r.rtv0_ptr != 0 && r.rtv0_ptr == color_key)
            s.fsr_color_calls++;
        else
            s.other_rt_calls++;
        s.min_seq = std::min(s.min_seq, r.seq);
        s.max_seq = std::max(s.max_seq, r.seq);
        s.min_cnt = std::min(s.min_cnt, r.count);
        s.max_cnt = std::max(s.max_cnt, r.count);
    }
    std::sort(summaries.begin(), summaries.end(),
              [](const PsSummary &a, const PsSummary &b) { return a.max_seq > b.max_seq; });
    append_str(file, "## Summary by PS Hash (all render-size RT draws; sorted by max_seq desc)\n");
    append_str(file, "ps_hash calls fsr_color_calls other_rt_calls min_seq max_seq min_cnt max_cnt rtv0_fmt blend_en dwm has_dsv sample_srvs\n");
    for (const PsSummary &s : summaries)
    {
        emit_line_fmt(
            "0x%llx %llu %llu %llu %llu %llu %u %u fmt%d %d %s %d ",
            static_cast<unsigned long long>(s.ps_hash),
            static_cast<unsigned long long>(s.calls),
            static_cast<unsigned long long>(s.fsr_color_calls),
            static_cast<unsigned long long>(s.other_rt_calls),
            static_cast<unsigned long long>(s.min_seq),
            static_cast<unsigned long long>(s.max_seq),
            s.min_cnt, s.max_cnt, static_cast<int>(s.rtv0_format),
            s.blend_enable ? 1 : 0,
            s.dwm == D3D11_DEPTH_WRITE_MASK_ALL ? "WRITE_ALL" : "WRITE_ZERO",
            s.has_dsv ? 1 : 0);
        for (std::size_t i = 0; i < s.sample_srvs.size(); ++i)
        {
            if (i != 0)
                append_str(file, ";");
            const SrvBrief &sv = s.sample_srvs[i];
            emit_line_fmt("%d:%ux%u:fmt%d", sv.slot, sv.width, sv.height, static_cast<int>(sv.format));
        }
        append_str(file, "\n");
    }

    CloseHandle(file);
    log_line("nameplate_probe_saved capture=" + std::to_string(capture_id) +
             " path=" + out_path.string() +
             " total_draws=" + std::to_string(cap.total_draws_all) +
             " render_rt_draws=" + std::to_string(cap.render_rt_draws) +
             " dropped=" + std::to_string(cap.dropped_draws) +
             " fsr_color=" + std::to_string(fsr_color_draws) +
             " fsr_color_blended=" + std::to_string(fsr_color_blended));
}

} // namespace

const char *draw_api_name(DrawApi api)
{
    switch (api)
    {
        case DrawApi::DrawIndexed: return "di";
        case DrawApi::Draw: return "dr";
        case DrawApi::DrawIndexedInstanced: return "dii";
        case DrawApi::DrawInstanced: return "dri";
        default: return "?";
    }
}

void configure(const wchar_t *ini_path,
               const wchar_t *output_dir,
               PsLookupFn ps_lookup,
               VsLookupFn vs_lookup,
               LogFn log_fn)
{
    std::lock_guard lock(g_state_mutex);
    g_ps_lookup = ps_lookup;
    g_vs_lookup = vs_lookup;
    g_log_fn = log_fn;
    g_output_dir = output_dir != nullptr ? output_dir : L"";
    g_probe_hotkey = k_default_probe_hotkey;
    g_skip_hotkey = k_default_skip_hotkey;
    g_skip_ps_hash = 0;
    if (ini_path != nullptr)
    {
        const int probe_vk = GetPrivateProfileIntW(L"Dx11FsrBridge", L"FbNameplateProbeHotkey",
                                                   static_cast<int>(k_default_probe_hotkey), ini_path);
        const int skip_vk = GetPrivateProfileIntW(L"Dx11FsrBridge", L"FbNameplateProbeSkipHotkey",
                                                  static_cast<int>(k_default_skip_hotkey), ini_path);
        g_probe_hotkey = static_cast<DWORD>(std::clamp(probe_vk, 0, 255));
        g_skip_hotkey = static_cast<DWORD>(std::clamp(skip_vk, 0, 255));
        wchar_t hash_buf[64] {};
        GetPrivateProfileStringW(L"Dx11FsrBridge", L"FbNameplateProbeSkipPsHash", L"",
                                 hash_buf, static_cast<DWORD>(std::size(hash_buf)), ini_path);
        std::uint64_t parsed = 0;
        if (parse_hex_u64(hash_buf, parsed))
            g_skip_ps_hash = parsed;
    }
}

void shutdown()
{
    g_capture.active.store(false, std::memory_order_relaxed);
    std::lock_guard lock(g_state_mutex);
    g_capture.records.clear();
    g_capture.finish_requested.store(false, std::memory_order_relaxed);
}

bool is_capturing()
{
    return g_capture.active.load(std::memory_order_relaxed);
}

bool is_skip_active()
{
    return g_skip_active.load(std::memory_order_relaxed);
}

bool should_skip_draw(ID3D11DeviceContext *context)
{
    if (context == nullptr || g_skip_ps_hash == 0 || g_ps_lookup == nullptr)
        return false;
    ID3D11PixelShader *raw_ps = nullptr;
    context->PSGetShader(&raw_ps, nullptr, nullptr);
    if (raw_ps == nullptr)
        return false;
    ComPtr<ID3D11PixelShader> ps;
    ps.Attach(raw_ps);
    const ShaderLookupInfo info = g_ps_lookup(ps.Get());
    return info.hash != 0 && info.hash == g_skip_ps_hash;
}

void record_draw(ID3D11DeviceContext *context,
                 DrawApi api,
                 std::uint32_t count,
                 std::uint32_t instance_count,
                 std::uint32_t start_loc,
                 std::int32_t base_vertex)
{
    if (context == nullptr)
        return;

    std::lock_guard lock(g_state_mutex);
    if (!g_capture.active.load(std::memory_order_relaxed))
        return;

    g_capture.total_draws_all++;
    if (g_capture.records.size() >= k_max_draws_per_frame)
    {
        g_capture.dropped_draws++;
        g_capture.finish_requested.store(true, std::memory_order_relaxed);
        return;
    }

    const UINT target_w = g_target_render_w.load(std::memory_order_relaxed);
    const UINT target_h = g_target_render_h.load(std::memory_order_relaxed);

    // RTV[0..3] + DSV（原始指针 + 手动释放，避免把 ComPtr 数组的内存直接交给 D3D 写回）
    ID3D11RenderTargetView *raw_rtvs[4] = { nullptr, nullptr, nullptr, nullptr };
    ID3D11DepthStencilView *raw_dsv = nullptr;
    context->OMGetRenderTargets(4, raw_rtvs, &raw_dsv);
    UINT rtv_count = 0;
    for (UINT i = 0; i < 4; ++i)
    {
        if (raw_rtvs[i] != nullptr)
            rtv_count = i + 1;
    }

    DrawRecord rec {};
    rec.seq = g_capture.total_draws_all;
    rec.api = api;
    rec.count = count;
    rec.instance_count = instance_count;
    rec.start_loc = start_loc;
    rec.base_vertex = base_vertex;
    rec.rtv_count = rtv_count;

    if (raw_dsv != nullptr)
    {
        rec.has_dsv = true;
        D3D11_DEPTH_STENCIL_VIEW_DESC desc {};
        raw_dsv->GetDesc(&desc);
        rec.dsv_format = desc.Format;
    }

    if (raw_rtvs[0] != nullptr)
    {
        ID3D11Resource *res = nullptr;
        raw_rtvs[0]->GetResource(&res);
        if (res != nullptr)
        {
            ID3D11Texture2D *tex = nullptr;
            if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&tex))) && tex != nullptr)
            {
                D3D11_TEXTURE2D_DESC desc {};
                tex->GetDesc(&desc);
                rec.rtv0_w = desc.Width;
                rec.rtv0_h = desc.Height;
                rec.rtv0_format = desc.Format;
                rec.rtv0_ptr = reinterpret_cast<std::uint64_t>(tex);
                tex->Release();
            }
            res->Release();
        }
    }

    for (UINT i = 0; i < 4; ++i)
    {
        if (raw_rtvs[i] != nullptr)
            raw_rtvs[i]->Release();
    }
    if (raw_dsv != nullptr)
        raw_dsv->Release();

    // 仅记录 RTV[0] 尺寸等于 FSR render 尺寸的 draw，避免被 UI/小纹理绘制淹没缓冲。
    const bool size_match = (target_w != 0 && target_h != 0 &&
                             rec.rtv0_w == target_w && rec.rtv0_h == target_h);
    if (!size_match)
        return;
    g_capture.render_rt_draws++;

    // PS/VS hash
    if (g_ps_lookup != nullptr)
    {
        ID3D11PixelShader *raw_ps = nullptr;
        context->PSGetShader(&raw_ps, nullptr, nullptr);
        if (raw_ps != nullptr)
        {
            ComPtr<ID3D11PixelShader> ps;
            ps.Attach(raw_ps);
            const ShaderLookupInfo info = g_ps_lookup(ps.Get());
            rec.ps_hash = info.hash;
            rec.ps_size = info.size;
        }
    }
    if (g_vs_lookup != nullptr)
    {
        ID3D11VertexShader *raw_vs = nullptr;
        context->VSGetShader(&raw_vs, nullptr, nullptr);
        if (raw_vs != nullptr)
        {
            ComPtr<ID3D11VertexShader> vs;
            vs.Attach(raw_vs);
            const ShaderLookupInfo info = g_vs_lookup(vs.Get());
            rec.vs_hash = info.hash;
            rec.vs_size = info.size;
        }
    }

    // BlendState
    ID3D11BlendState *raw_blend = nullptr;
    FLOAT blend_factor[4] {};
    UINT sample_mask = 0;
    context->OMGetBlendState(&raw_blend, blend_factor, &sample_mask);
    if (raw_blend != nullptr)
    {
        ComPtr<ID3D11BlendState> blend_state;
        blend_state.Attach(raw_blend);
        D3D11_BLEND_DESC desc {};
        blend_state->GetDesc(&desc);
        const D3D11_RENDER_TARGET_BLEND_DESC &rt = desc.RenderTarget[0];
        rec.blend_enable = rt.BlendEnable != FALSE;
        rec.src_blend = rt.SrcBlend;
        rec.dst_blend = rt.DestBlend;
        rec.blend_op = rt.BlendOp;
        rec.src_blend_alpha = rt.SrcBlendAlpha;
        rec.dst_blend_alpha = rt.DestBlendAlpha;
        rec.blend_op_alpha = rt.BlendOpAlpha;
        rec.write_mask = rt.RenderTargetWriteMask;
    }
    else
    {
        rec.blend_enable = false;
        rec.src_blend = D3D11_BLEND_ONE;
        rec.dst_blend = D3D11_BLEND_ZERO;
        rec.blend_op = D3D11_BLEND_OP_ADD;
        rec.src_blend_alpha = D3D11_BLEND_ONE;
        rec.dst_blend_alpha = D3D11_BLEND_ZERO;
        rec.blend_op_alpha = D3D11_BLEND_OP_ADD;
        rec.write_mask = 0x0F;
    }

    // DepthStencilState
    ID3D11DepthStencilState *raw_dss = nullptr;
    UINT stencil_ref = 0;
    context->OMGetDepthStencilState(&raw_dss, &stencil_ref);
    if (raw_dss != nullptr)
    {
        ComPtr<ID3D11DepthStencilState> dss;
        dss.Attach(raw_dss);
        D3D11_DEPTH_STENCIL_DESC desc {};
        dss->GetDesc(&desc);
        rec.depth_enable = desc.DepthEnable != FALSE;
        rec.depth_write_mask = desc.DepthWriteMask;
        rec.depth_func = desc.DepthFunc;
        rec.stencil_enable = desc.StencilEnable != FALSE;
    }
    else
    {
        rec.depth_enable = true;
        rec.depth_write_mask = D3D11_DEPTH_WRITE_MASK_ALL;
        rec.depth_func = D3D11_COMPARISON_LESS;
        rec.stencil_enable = false;
    }

    // Viewport
    UINT vp_count = 1;
    D3D11_VIEWPORT vp {};
    context->RSGetViewports(&vp_count, &vp);
    if (vp_count != 0)
    {
        rec.vp_x = vp.TopLeftX;
        rec.vp_y = vp.TopLeftY;
        rec.vp_w = vp.Width;
        rec.vp_h = vp.Height;
    }

    // SRV[0..7]（用于识别字体图集等特征）
    ID3D11ShaderResourceView *raw_srvs[k_max_srvs_recorded] = {
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr
    };
    context->PSGetShaderResources(0, static_cast<UINT>(k_max_srvs_recorded), raw_srvs);
    for (std::size_t i = 0; i < k_max_srvs_recorded; ++i)
    {
        if (raw_srvs[i] != nullptr)
        {
            ID3D11Resource *res = nullptr;
            raw_srvs[i]->GetResource(&res);
            if (res != nullptr)
            {
                ID3D11Texture2D *tex = nullptr;
                if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&tex))) && tex != nullptr)
                {
                    D3D11_TEXTURE2D_DESC desc {};
                    tex->GetDesc(&desc);
                    SrvBrief b {};
                    b.slot = static_cast<int>(i);
                    b.width = desc.Width;
                    b.height = desc.Height;
                    b.format = desc.Format;
                    rec.srvs.push_back(b);
                    tex->Release();
                }
                res->Release();
            }
            raw_srvs[i]->Release();
        }
    }

    g_capture.records.push_back(std::move(rec));
}

void on_fsr_dispatch(ID3D11Texture2D *color_tex,
                     ID3D11Texture2D *depth_tex,
                     ID3D11Texture2D *motion_tex,
                     ID3D11Texture2D *output_tex,
                     std::uint32_t render_w,
                     std::uint32_t render_h,
                     std::uint32_t display_w,
                     std::uint32_t display_h,
                     std::uint64_t frame_index)
{
    g_target_render_w.store(render_w, std::memory_order_relaxed);
    g_target_render_h.store(render_h, std::memory_order_relaxed);

    // 轮询热键上升沿（每帧仅此处调用 GetAsyncKeyState）
    const bool probe_down = g_probe_hotkey != 0 && (GetAsyncKeyState(static_cast<int>(g_probe_hotkey)) & 0x8000) != 0;
    bool just_started = false;
    if (probe_down && !g_probe_hotkey_prev)
    {
        std::lock_guard lock(g_state_mutex);
        g_capture.records.clear();
        g_capture.total_draws_all = 0;
        g_capture.render_rt_draws = 0;
        g_capture.dropped_draws = 0;
        g_capture.frame_index = frame_index;
        g_capture.target_render_w = render_w;
        g_capture.target_render_h = render_h;
        g_capture.finish_requested.store(false, std::memory_order_relaxed);
        g_capture.capture_id = ++g_capture_seq;
        g_capture.active.store(true, std::memory_order_relaxed);
        just_started = true;
        log_line("nameplate_probe_start capture=" + std::to_string(g_capture.capture_id) +
                 " render=" + std::to_string(render_w) + "x" + std::to_string(render_h));
    }
    g_probe_hotkey_prev = probe_down;

    const bool skip_down = g_skip_hotkey != 0 && (GetAsyncKeyState(static_cast<int>(g_skip_hotkey)) & 0x8000) != 0;
    if (skip_down && !g_skip_hotkey_prev && g_skip_ps_hash != 0)
    {
        const bool now = !g_skip_active.load(std::memory_order_relaxed);
        g_skip_active.store(now, std::memory_order_relaxed);
        char hex[32] {};
        std::snprintf(hex, sizeof(hex), "%llx", static_cast<unsigned long long>(g_skip_ps_hash));
        log_line(std::string("nameplate_probe_skip_toggle active=") + (now ? "1" : "0") +
                 " ps_hash=0x" + hex);
    }
    g_skip_hotkey_prev = skip_down;

    if (just_started)
        return;

    if (!g_capture.active.load(std::memory_order_relaxed))
        return;

    // 已跨过启动后的一次完整帧（本次 dispatch 为收尾边界），立即落盘。
    std::lock_guard lock(g_state_mutex);
    if (!g_capture.active.load(std::memory_order_relaxed))
        return;
    const std::uint64_t capture_id = g_capture.capture_id;
    const std::uint64_t frame_idx = g_capture.frame_index;
    g_capture.active.store(false, std::memory_order_relaxed);
    write_capture_file_locked(capture_id, color_tex, depth_tex, motion_tex, output_tex,
                              display_w, display_h, frame_idx);
    g_capture.records.clear();
}

} // namespace nameplate_probe
