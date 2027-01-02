// 2027-01-02（CO-RESEARCH-03）：单帧上游 D3D11 绘制/Pass 溯源追踪器 E1 测试。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)

#include "OutlineWidthPatcher.h"
#include "ResearchCapture.h"
#include "ResearchFrameTrace.h"

#include <Windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <new>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{

std::atomic<std::uint64_t> g_alloc_count { 0 };
std::atomic<bool> g_track_allocs { false };

int g_checks = 0;
int g_failures = 0;

void check(const char *name, bool ok, const std::string &detail = {})
{
    ++g_checks;
    if (!ok)
    {
        ++g_failures;
        std::fprintf(stderr, "[FAIL] %s%s%s\n",
                     name,
                     detail.empty() ? "" : ": ",
                     detail.c_str());
    }
}

std::filesystem::path exe_dir_path()
{
    wchar_t exe[MAX_PATH] {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    return std::filesystem::path(exe).parent_path();
}

std::filesystem::path g_test_root;

std::filesystem::path make_clean_dir(const wchar_t *name)
{
    std::filesystem::path p = g_test_root / name;
    std::error_code ec;
    std::filesystem::remove_all(p, ec);
    std::filesystem::create_directories(p, ec);
    return p;
}

void cleanup_dir(const std::filesystem::path &p)
{
    std::error_code ec;
    std::filesystem::remove_all(p, ec);
}

bool read_all_text(const std::filesystem::path &p, std::string &out)
{
    out.clear();
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER sz {};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0)
    {
        CloseHandle(h);
        return false;
    }
    out.resize(static_cast<std::size_t>(sz.QuadPart));
    std::size_t off = 0;
    while (off < out.size())
    {
        DWORD got = 0;
        const DWORD want = static_cast<DWORD>(std::min<std::size_t>(out.size() - off, 1u << 20));
        if (!ReadFile(h, out.data() + off, want, &got, nullptr) || got == 0)
        {
            CloseHandle(h);
            return false;
        }
        off += got;
    }
    CloseHandle(h);
    return true;
}

bool write_text_file(const std::filesystem::path &p, const std::string &text, bool exclusive = false)
{
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           exclusive ? CREATE_NEW : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    const BOOL ok = text.empty() ? TRUE : WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    const BOOL closed = CloseHandle(h);
    return ok && closed && (text.empty() || written == text.size());
}

bool await_phase(research_capture::Phase target, std::uint32_t timeout_ms = 2000)
{
    const ULONGLONG end = GetTickCount64() + timeout_ms;
    while (GetTickCount64() < end)
    {
        if (research_capture::phase() == target)
            return true;
        Sleep(2);
    }
    return research_capture::phase() == target;
}

bool trigger_manual()
{
    using namespace research_capture;
    if (!fixture::sample({ 6, 1, 1, true, true }))
        return false;
    if (!fixture::sample({ 7, 1, 1, true, true }))
        return false;
    return await_phase(Phase::Pending);
}

research_capture::CaptureConfig manual_cfg(const std::filesystem::path &parent, bool frame_trace)
{
    research_capture::CaptureConfig cfg {};
    cfg.manual = true;
    cfg.frame_trace = frame_trace;
    cfg.output_dir = parent.wstring();
    cfg.max_events = 1;
    cfg.use_roi = true;
    cfg.roi = { 0, 0, 4, 4 };
    cfg.writer_queue_capacity = 8;
    cfg.packet_timeout_ms = 5000;
    return cfg;
}

struct D3DEnv
{
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11InfoQueue> info_queue;
    bool debug_layer = false;
    std::string adapter_name;
};

bool create_hardware_device(D3DEnv &env)
{
    env = D3DEnv {};
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    const D3D_FEATURE_LEVEL req[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        D3D11_CREATE_DEVICE_DEBUG,
        req,
        2,
        D3D11_SDK_VERSION,
        env.device.GetAddressOf(),
        &fl,
        env.context.GetAddressOf());
    if (SUCCEEDED(hr))
    {
        env.debug_layer = true;
    }
    else
    {
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            0,
            req,
            2,
            D3D11_SDK_VERSION,
            env.device.GetAddressOf(),
            &fl,
            env.context.GetAddressOf());
        if (FAILED(hr))
            return false;
    }
    ComPtr<IDXGIDevice> dxgi_dev;
    if (SUCCEEDED(env.device.As(&dxgi_dev)))
    {
        ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(dxgi_dev->GetAdapter(adapter.GetAddressOf())))
        {
            DXGI_ADAPTER_DESC desc {};
            if (SUCCEEDED(adapter->GetDesc(&desc)))
            {
                char buf[256] {};
                WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, buf, sizeof(buf), nullptr, nullptr);
                env.adapter_name = buf;
            }
        }
    }
    if (env.debug_layer)
    {
        if (SUCCEEDED(env.device.As(&env.info_queue)) && env.info_queue)
            env.info_queue->ClearStoredMessages();
    }
    return true;
}

int count_debug_issues(ID3D11InfoQueue *iq, std::string &first_msg)
{
    first_msg.clear();
    if (!iq)
        return 0;
    const UINT64 count = iq->GetNumStoredMessagesAllowedByRetrievalFilter();
    int bad = 0;
    for (UINT64 i = 0; i < count; ++i)
    {
        SIZE_T len = 0;
        iq->GetMessage(i, nullptr, &len);
        if (len == 0)
            continue;
        std::vector<std::uint8_t> buf(len);
        auto *msg = reinterpret_cast<D3D11_MESSAGE *>(buf.data());
        if (FAILED(iq->GetMessage(i, msg, &len)))
            continue;
        if (msg->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION ||
            msg->Severity == D3D11_MESSAGE_SEVERITY_ERROR ||
            msg->Severity == D3D11_MESSAGE_SEVERITY_WARNING)
        {
            if (first_msg.empty() && msg->pDescription != nullptr)
                first_msg = msg->pDescription;
            ++bad;
        }
    }
    return bad;
}

ComPtr<ID3D11Texture2D> make_tex2d(ID3D11Device *dev, UINT w, UINT h, DXGI_FORMAT fmt, UINT bind_flags,
                                   UINT sample_count = 1, UINT misc_flags = 0)
{
    D3D11_TEXTURE2D_DESC td {};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = sample_count;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = bind_flags;
    td.MiscFlags = misc_flags;
    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, tex.GetAddressOf())))
        return {};
    return tex;
}

inline void push_u32_le(std::vector<std::uint8_t> &buf, std::uint32_t v)
{
    buf.push_back(static_cast<std::uint8_t>(v & 0xffu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8) & 0xffu));
    buf.push_back(static_cast<std::uint8_t>((v >> 16) & 0xffu));
    buf.push_back(static_cast<std::uint8_t>((v >> 24) & 0xffu));
}

std::vector<std::uint8_t> build_synthetic_outline_vs_dxbc()
{
    std::vector<std::uint32_t> words;
    words.push_back((1u << 16u) | 0x0050u); // vs_5_0
    words.push_back(0u);

    // mov r0.z, l(0.01f)
    words.push_back((5u << 24u) | 0x36u);
    words.push_back(0x00100042u);
    words.push_back(0u);
    words.push_back(0x00004001u);
    words.push_back(0x3c23d70au);

    // mul r1.xyz, r0.xyzx, l(0.414250195f, 41.425018311f, 1.242750525f, 1.0f)
    words.push_back((10u << 24u) | 0x38u);
    words.push_back(0x00100072u);
    words.push_back(1u);
    words.push_back(0x00100e42u);
    words.push_back(0u);
    words.push_back(0x00004002u);
    words.push_back(0x3ed4189au);
    words.push_back(0x4225b338u);
    words.push_back(0x3f9f1273u);
    words.push_back(0x3f800000u);

    // ret
    words.push_back((1u << 24u) | 0x3eu);
    words[1] = static_cast<std::uint32_t>(words.size());

    const std::uint32_t chunk_size = static_cast<std::uint32_t>(words.size() * 4u);
    const std::uint32_t total_size = 36u + 8u + chunk_size;

    std::vector<std::uint8_t> dxbc;
    dxbc.reserve(total_size);
    dxbc.push_back('D');
    dxbc.push_back('X');
    dxbc.push_back('B');
    dxbc.push_back('C');
    for (int i = 0; i < 16; ++i)
        dxbc.push_back(0u);
    push_u32_le(dxbc, 1u);
    push_u32_le(dxbc, total_size);
    push_u32_le(dxbc, 1u);
    push_u32_le(dxbc, 36u);
    dxbc.push_back('S');
    dxbc.push_back('H');
    dxbc.push_back('E');
    dxbc.push_back('X');
    push_u32_le(dxbc, chunk_size);
    for (std::uint32_t w : words)
        push_u32_le(dxbc, w);
    outline_patcher::compute_dxbc_checksum(dxbc.data(), dxbc.size(), dxbc.data() + 4);
    return dxbc;
}

std::string serialize_to_string(const research_frame_trace::TraceCapture &cap,
                                const research_frame_trace::TargetResources &tgt,
                                std::uint64_t max_bytes,
                                research_frame_trace::TraceWriteSummary &summary,
                                research_frame_trace::TraceWriteResult &res,
                                research_frame_trace::StopCheckFn stop_fn = nullptr)
{
    const std::filesystem::path tmp = g_test_root / L"tmp_stream.jsonl";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
    {
        res = research_frame_trace::TraceWriteResult::WriteFailed;
        return {};
    }
    res = research_frame_trace::write_frame_trace_jsonl_stream(h, cap, tgt, max_bytes, stop_fn, summary);
    CloseHandle(h);
    std::string text;
    read_all_text(tmp, text);
    DeleteFileW(tmp.c_str());
    return text;
}

std::atomic<bool> g_preempt_hook_called { false };

void preempt_to_claimed_hook() noexcept
{
    g_preempt_hook_called.store(true, std::memory_order_release);
    research_capture::fixture::clock_ms(research_capture::kRequestLifetimeMs + 50);
    const ULONGLONG end = GetTickCount64() + 1000;
    while (research_capture::phase() == research_capture::Phase::Pending && GetTickCount64() < end)
        Sleep(2);
}

bool g_stop_true_flag = true;
bool stop_always_true() noexcept
{
    return g_stop_true_flag;
}

std::unordered_map<std::uint64_t, research_frame_trace::ShaderLookupResult> g_test_ps_map;
std::unordered_map<std::uint64_t, research_frame_trace::ShaderLookupResult> g_test_vs_map;
std::unordered_map<std::uint64_t, research_frame_trace::ShaderLookupResult> g_test_cs_map;
std::unordered_set<std::uint64_t> g_test_outline_vs;
std::atomic<std::uint64_t> g_test_epoch { 42 };

research_frame_trace::ShaderLookupResult test_ps_lookup(ID3D11PixelShader *ps) noexcept
{
    const auto it = g_test_ps_map.find(reinterpret_cast<std::uint64_t>(ps));
    return it != g_test_ps_map.end() ? it->second : research_frame_trace::ShaderLookupResult {};
}

research_frame_trace::ShaderLookupResult test_vs_lookup(ID3D11VertexShader *vs) noexcept
{
    const auto key = reinterpret_cast<std::uint64_t>(vs);
    const auto it = g_test_vs_map.find(key);
    research_frame_trace::ShaderLookupResult r {};
    if (it != g_test_vs_map.end())
        r = it->second;
    r.is_outline_vs = (g_test_outline_vs.find(key) != g_test_outline_vs.end());
    return r;
}

research_frame_trace::ShaderLookupResult test_cs_lookup(ID3D11ComputeShader *cs) noexcept
{
    const auto it = g_test_cs_map.find(reinterpret_cast<std::uint64_t>(cs));
    return it != g_test_cs_map.end() ? it->second : research_frame_trace::ShaderLookupResult {};
}

std::uint64_t test_epoch_fn() noexcept
{
    return g_test_epoch.load(std::memory_order_relaxed);
}

void run_parse_tests()
{
    using namespace research_capture;
    auto base_raw = [](const wchar_t *en, const wchar_t *ft, bool ft_present = true, bool ft_trunc = false)
    {
        RawCaptureIni raw;
        raw.enable = { en, true, false };
        raw.output_dir = { L"C:\\rc_test_dummy", true, false };
        raw.max_events = { L"1", true, false };
        raw.roi = { L"0,0,8,8", true, false };
        if (ft_present)
            raw.frame_trace = { ft != nullptr ? ft : L"", true, ft_trunc };
        return raw;
    };

    const auto def = parse_capture_ini(base_raw(L"manual", nullptr, false));
    check("parse_ft_default_zero", def.status == ConfigLoadStatus::Loaded && !def.cfg.frame_trace);

    const auto m0 = parse_capture_ini(base_raw(L"manual", L"0"));
    check("parse_ft_manual_0", m0.status == ConfigLoadStatus::Loaded && !m0.cfg.frame_trace);

    const auto m1 = parse_capture_ini(base_raw(L"manual", L" 1 "));
    check("parse_ft_manual_1", m1.status == ConfigLoadStatus::Loaded && m1.cfg.frame_trace);

    const auto e0 = parse_capture_ini(base_raw(L"0", L"bogus"));
    check("parse_ft_enable0_short_circuit", e0.status == ConfigLoadStatus::Disabled);

    const auto e1 = parse_capture_ini(base_raw(L"1", L"1"));
    check("parse_ft_enable1_rejected",
          e1.status == ConfigLoadStatus::Invalid && e1.reason == "frame_trace_requires_manual");

    for (const wchar_t *bad : { L"00", L"01", L"+1", L"true", L"2", L"", L"  " })
    {
        const auto r = parse_capture_ini(base_raw(L"manual", bad));
        check("parse_ft_bad_value",
              r.status == ConfigLoadStatus::Invalid && r.reason == "frame_trace_invalid");
    }
    const auto trunc = parse_capture_ini(base_raw(L"manual", L"1", true, true));
    check("parse_ft_truncated",
          trunc.status == ConfigLoadStatus::Invalid && trunc.reason == "frame_trace_invalid");

    RawCaptureIni nul_raw = base_raw(L"manual", L"1");
    nul_raw.frame_trace.value.push_back(L'\0');
    nul_raw.frame_trace.value.push_back(L'x');
    const auto nul_r = parse_capture_ini(nul_raw);
    check("parse_ft_embedded_nul",
          nul_r.status == ConfigLoadStatus::Invalid && nul_r.reason == "frame_trace_invalid");

    const auto sidecar_dir = make_clean_dir(L"sidecar_ft");
    const auto ini = sidecar_dir / L"ResearchCapture.ini";
    const bool w_ok = write_text_file(ini, "[Capture]\r\nEnable=manual\r\nOutputDir=C:\\rc_test_dummy\r\nMaxEvents=1\r\nRoi=0,0,8,8\r\nFrameTrace=1\r\n");
    const auto sc = load_sidecar_config(ini);
    check("parse_ft_sidecar_load", w_ok && sc.status == ConfigLoadStatus::Loaded && sc.cfg.frame_trace);
    cleanup_dir(sidecar_dir);
}

void run_disarmed_and_wants_hooks_tests()
{
    using namespace research_capture;
    g_alloc_count.store(0, std::memory_order_relaxed);
    g_track_allocs.store(true, std::memory_order_relaxed);
    const bool rec = research_frame_trace::is_recording();
    research_frame_trace::record_draw(nullptr, research_frame_trace::EventApi::DrawIndexed, 3, 1, 0, 0, 0, 0, false);
    research_frame_trace::record_dispatch(nullptr, research_frame_trace::EventApi::Dispatch, 1, 1, 1, 0);
    research_frame_trace::record_execute_command_list(nullptr, nullptr, FALSE);
    g_track_allocs.store(false, std::memory_order_relaxed);
    check("trace_disarmed_zero_alloc", !rec && g_alloc_count.load() == 0);

    const auto non_empty = make_clean_dir(L"arm_fail_nonempty");
    write_text_file(non_empty / L"keep.txt", "x");
    check("trace_wants_hooks_false_on_arm_fail",
          !configure_and_arm(manual_cfg(non_empty, true)) && !wants_frame_trace_hooks());
    cleanup_dir(non_empty);

    const auto ok_no_ft = make_clean_dir(L"arm_ok_no_ft");
    check("trace_wants_hooks_false_when_ft0",
          configure_and_arm(manual_cfg(ok_no_ft, false)) && !wants_frame_trace_hooks());
    disarm();
    check("trace_wants_hooks_reset_disarm", !wants_frame_trace_hooks());
    cleanup_dir(ok_no_ft);

    const auto ok_ft = make_clean_dir(L"arm_ok_ft");
    check("trace_wants_hooks_true_when_ft1",
          configure_and_arm(manual_cfg(ok_ft, true)) && wants_frame_trace_hooks());
    shutdown();
    check("trace_wants_hooks_reset_shutdown", !wants_frame_trace_hooks());
    cleanup_dir(ok_ft);
}

void run_two_frame_state_machine_tests(D3DEnv &env, D3DEnv &env2)
{
    using namespace research_capture;
    research_frame_trace::configure(&test_ps_lookup, &test_vs_lookup, &test_cs_lookup, &test_epoch_fn);

    // 1. 帧 F 不采 A/B、保持 Pending；after_upscale_submit 启动 Tracing；同代次/异实例忽略；Tracing 超时
    {
        const auto dir = make_clean_dir(L"sm_timeout");
        fixture::clock_ms(100);
        fixture::foreground(1);
        check("sm_timeout_arm", configure_and_arm(manual_cfg(dir, true)) && trigger_manual());
        {
            DrawCapture f_draw(env.context.Get());
            const bool claimed_f = f_draw.claim(111, 10, 111);
            check("sm_frame_f_skips_ab", !claimed_f && phase() == Phase::Pending);
            f_draw.after_upscale_submit(8, 8, 42);
            check("sm_frame_f_enters_tracing", phase() == Phase::Tracing && research_frame_trace::is_recording());
        }
        check("sm_frame_f_dtor_keeps_tracing", phase() == Phase::Tracing && research_frame_trace::is_recording());
        {
            DrawCapture same_gen(env.context.Get());
            check("sm_same_gen_ignored", !same_gen.claim(111, 10, 111) && phase() == Phase::Tracing);
            DrawCapture diff_inst(env.context.Get());
            check("sm_diff_inst_ignored", !diff_inst.claim(222, 11, 222) && phase() == Phase::Tracing);
        }
        // 时钟回拨防下溢（Note 2）
        fixture::clock_ms(50);
        Sleep(40);
        check("sm_clock_rollback_no_expire", phase() == Phase::Tracing && research_frame_trace::is_recording());

        fixture::clock_ms(100 + kTraceLifetimeMs + 25);
        check("trace_phase_timeout_focus", await_phase(Phase::Terminal) && !research_frame_trace::is_recording());
        std::string meta;
        const bool read_ok = read_all_text(dir / L"manual-01" / L"event_00000001_meta.json", meta);
        check("sm_timeout_meta",
              read_ok &&
              meta.find("\"reason\": \"trace_expired\"") != std::string::npos &&
              meta.find("\"status\": \"aborted\"") != std::string::npos &&
              meta.find("\"file\": null") != std::string::npos &&
              meta.find("\"scene_eligible\": false") != std::string::npos);
        shutdown();
        cleanup_dir(dir);
    }

    // 2. Tracing 失焦放弃
    {
        const auto dir = make_clean_dir(L"sm_focus");
        fixture::clock_ms(200);
        fixture::foreground(1);
        check("sm_focus_arm", configure_and_arm(manual_cfg(dir, true)) && trigger_manual());
        {
            DrawCapture f_draw(env.context.Get());
            (void)f_draw.claim(111, 10, 111);
            f_draw.after_upscale_submit(8, 8, 43);
        }
        fixture::foreground(2);
        check("sm_focus_aborted", await_phase(Phase::Terminal) && !research_frame_trace::is_recording());
        std::string meta;
        const bool read_ok = read_all_text(dir / L"manual-01" / L"event_00000001_meta.json", meta);
        check("sm_focus_meta",
              read_ok &&
              meta.find("\"reason\": \"focus_changed\"") != std::string::npos &&
              meta.find("\"status\": \"aborted\"") != std::string::npos &&
              meta.find("\"file\": null") != std::string::npos);
        fixture::foreground(1);
        shutdown();
        cleanup_dir(dir);
    }

    // 3. after_upscale_submit 抢占（begin_frame 与 CAS 之间被 manual_poll 抢占）
    {
        const auto dir = make_clean_dir(L"sm_preempt");
        fixture::clock_ms(1);
        fixture::foreground(1);
        g_preempt_hook_called.store(false, std::memory_order_release);
        check("sm_preempt_arm", configure_and_arm(manual_cfg(dir, true)) && trigger_manual());
        fixture::set_after_begin_before_trace_cas_hook(&preempt_to_claimed_hook);
        {
            DrawCapture f_draw(env.context.Get());
            (void)f_draw.claim(111, 10, 111);
            f_draw.after_upscale_submit(8, 8, 44);
        }
        check("sm_preempt_aborts_recording",
              g_preempt_hook_called.load(std::memory_order_acquire) &&
              !research_frame_trace::is_recording() &&
              await_phase(Phase::Terminal));
        shutdown();
        cleanup_dir(dir);
    }

    // 4. Phase::Tracing 下 shutdown() 终止录制
    {
        const auto dir = make_clean_dir(L"sm_shutdown");
        fixture::clock_ms(300);
        fixture::foreground(1);
        check("sm_shutdown_arm", configure_and_arm(manual_cfg(dir, true)) && trigger_manual());
        {
            DrawCapture f_draw(env.context.Get());
            (void)f_draw.claim(111, 10, 111);
            f_draw.after_upscale_submit(8, 8, 45);
        }
        check("sm_shutdown_before", phase() == Phase::Tracing && research_frame_trace::is_recording());
        shutdown();
        check("sm_shutdown_stops_trace",
              phase() == Phase::Off && !research_frame_trace::is_recording() && !wants_frame_trace_hooks());
        cleanup_dir(dir);
    }

    // 5. 帧 F+1 context != anchor_context 拒收（aborted_on_claim, file=null）
    {
        const auto dir = make_clean_dir(L"sm_ctx_mismatch");
        fixture::clock_ms(400);
        fixture::foreground(1);
        check("sm_ctx_arm", configure_and_arm(manual_cfg(dir, true)) && trigger_manual());
        {
            DrawCapture f_draw(env.context.Get());
            (void)f_draw.claim(111, 10, 111);
            f_draw.after_upscale_submit(8, 8, 46);
        }
        {
            DrawCapture f1_draw(env2.context.Get());
            const bool ok = f1_draw.claim(111, 11, 111);
            check("sm_ctx_mismatch_rejected", !ok && !research_frame_trace::is_recording());
        }
        check("sm_ctx_mismatch_terminal", await_phase(Phase::Terminal));
        std::string meta;
        const bool read_ok = read_all_text(dir / L"manual-01" / L"event_00000001_meta.json", meta);
        check("sm_ctx_mismatch_meta",
              read_ok &&
              meta.find("\"reason\": \"context_mismatch\"") != std::string::npos &&
              meta.find("\"status\": \"aborted_on_claim\"") != std::string::npos &&
              meta.find("\"file\": null") != std::string::npos);
        shutdown();
        cleanup_dir(dir);
    }

    // 6. 帧 F+1 正常全流程（raw + jsonl + meta 提交、crc32 与 size_bytes 一致、scene_eligible=true）
    {
        const auto dir = make_clean_dir(L"sm_happy");
        fixture::clock_ms(500);
        fixture::foreground(1);
        auto color_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
                                    D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        auto depth_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R32G8X24_TYPELESS,
                                    D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
        auto motion_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R16G16_FLOAT,
                                     D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        auto out_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
                                  D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        ComPtr<ID3D11ShaderResourceView> color_srv, depth_srv, motion_srv;
        ComPtr<ID3D11RenderTargetView> color_rtv;
        env.device->CreateShaderResourceView(color_tex.Get(), nullptr, color_srv.GetAddressOf());
        D3D11_SHADER_RESOURCE_VIEW_DESC dsr {};
        dsr.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        dsr.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        dsr.Texture2D.MipLevels = 1;
        env.device->CreateShaderResourceView(depth_tex.Get(), &dsr, depth_srv.GetAddressOf());
        env.device->CreateShaderResourceView(motion_tex.Get(), nullptr, motion_srv.GetAddressOf());
        env.device->CreateRenderTargetView(color_tex.Get(), nullptr, color_rtv.GetAddressOf());

        check("sm_happy_arm", configure_and_arm(manual_cfg(dir, true)) && trigger_manual());
        {
            DrawCapture f_draw(env.context.Get());
            (void)f_draw.claim(777, 1, 777);
            fixture::clock_ms(600);
            f_draw.after_upscale_submit(8, 8, 50);
        }
        ID3D11RenderTargetView *rtv0 = color_rtv.Get();
        env.context->OMSetRenderTargets(1, &rtv0, nullptr);
        const float cc[4] = { 0.1f, 0.2f, 0.3f, 1.0f };
        research_frame_trace::record_clear_rtv(env.context.Get(), color_rtv.Get(), cc);
        research_frame_trace::record_draw(
            env.context.Get(), research_frame_trace::EventApi::DrawIndexed, 3, 1, 0, 0, 0, 0, false);

        fixture::clock_ms(1700); // claim_ms = 1200 (>1000)，但 arm_ms=100<=1000 且 trace_ms=1100<=2000，必须 eligible！
        {
            DrawCapture f1_draw(env.context.Get());
            const bool claimed = f1_draw.claim(777, 2, 777);
            check("sm_happy_claim", claimed);
            PreSelectionObservation pre {};
            pre.color_srv = color_srv.Get();
            pre.color_srv_slot = 0;
            pre.depth_srv = depth_srv.Get();
            pre.depth_srv_slot = 2;
            pre.motion_srv = motion_srv.Get();
            pre.motion_srv_slot = 3;
            pre.has_instance_key = true;
            pre.instance_key = 777;
            pre.has_render_generation = true;
            pre.render_generation = 2;
            pre.has_frame_index = true;
            pre.frame_index = 20;
            f1_draw.pre(pre);
            PostSelectionObservation post {};
            post.color = color_tex.Get();
            post.depth = depth_tex.Get();
            post.motion = motion_tex.Get();
            post.output_target = out_tex.Get();
            post.render_w = 8;
            post.render_h = 8;
            post.display_w = 8;
            post.display_h = 8;
            post.has_instance_key = true;
            post.instance_key = 777;
            post.has_render_generation = true;
            post.render_generation = 2;
            post.has_frame_index = true;
            post.frame_index = 20;
            post.color_srv_slot = 0;
            post.depth_srv_slot = 2;
            post.motion_srv_slot = 3;
            f1_draw.post(post, 777);
            fixture::clock_ms(1750); // dispatch_ms - claim_ms = 50 <= 1000
            f1_draw.receipt(true);
        }
        env.context->Flush(); // 仅在测试中推进 GPU 命令队列，模块本身绝不 Flush。
        for (int i = 0; i < 400 && phase() != Phase::Terminal; ++i)
        {
            DrawCapture poll(env.context.Get());
            Sleep(5);
        }
        check("sm_happy_terminal", await_phase(Phase::Terminal));
        std::string meta, jsonl;
        const bool m_ok = read_all_text(dir / L"manual-01" / L"event_00000001_meta.json", meta);
        const bool j_ok = read_all_text(dir / L"manual-01" / L"event_00000001_frame_trace.jsonl", jsonl);
        const std::uint32_t actual_crc = crc32_bytes(jsonl.data(), jsonl.size());
        const std::string expected_sz = "\"size_bytes\": " + std::to_string(jsonl.size());
        const std::string expected_crc = "\"crc32\": " + std::to_string(actual_crc);
        check("sm_happy_committed_meta",
              m_ok && j_ok &&
              meta.find("\"scene_eligible\": true") != std::string::npos &&
              meta.find("\"status\": \"committed\"") != std::string::npos &&
              meta.find("\"file\": \"event_00000001_frame_trace.jsonl\"") != std::string::npos &&
              meta.find(expected_sz) != std::string::npos &&
              meta.find(expected_crc) != std::string::npos &&
              meta.find("\"writer_truncated\": false") != std::string::npos &&
              jsonl.find("\"capture_trigger_draw_present\":true") != std::string::npos);
        shutdown();
        cleanup_dir(dir);
    }

    // 7. 原子回滚：raw + jsonl 下 jsonl 临时文件预占导致 write_failed
    {
        const auto dir = make_clean_dir(L"sm_rollback_with_raw");
        fixture::clock_ms(600);
        fixture::foreground(1);
        auto color_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
                                    D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        auto depth_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R32G8X24_TYPELESS,
                                    D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
        auto motion_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R16G16_FLOAT,
                                     D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        auto out_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
                                  D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        ComPtr<ID3D11ShaderResourceView> color_srv, depth_srv, motion_srv;
        env.device->CreateShaderResourceView(color_tex.Get(), nullptr, color_srv.GetAddressOf());
        D3D11_SHADER_RESOURCE_VIEW_DESC dsr {};
        dsr.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        dsr.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        dsr.Texture2D.MipLevels = 1;
        env.device->CreateShaderResourceView(depth_tex.Get(), &dsr, depth_srv.GetAddressOf());
        env.device->CreateShaderResourceView(motion_tex.Get(), nullptr, motion_srv.GetAddressOf());

        check("sm_rb_raw_arm", configure_and_arm(manual_cfg(dir, true)) && trigger_manual());
        write_text_file(dir / L"manual-01" / L"event_00000001_frame_trace.jsonl.rc_tmp", "block", true);
        {
            DrawCapture f_draw(env.context.Get());
            (void)f_draw.claim(777, 1, 777);
            f_draw.after_upscale_submit(8, 8, 51);
        }
        {
            DrawCapture f1_draw(env.context.Get());
            (void)f1_draw.claim(777, 2, 777);
            PreSelectionObservation pre {};
            pre.color_srv = color_srv.Get();
            pre.color_srv_slot = 0;
            pre.depth_srv = depth_srv.Get();
            pre.depth_srv_slot = 2;
            pre.motion_srv = motion_srv.Get();
            pre.motion_srv_slot = 3;
            pre.has_instance_key = true;
            pre.instance_key = 777;
            pre.has_render_generation = true;
            pre.render_generation = 2;
            pre.has_frame_index = true;
            pre.frame_index = 21;
            f1_draw.pre(pre);
            PostSelectionObservation post {};
            post.color = color_tex.Get();
            post.depth = depth_tex.Get();
            post.motion = motion_tex.Get();
            post.output_target = out_tex.Get();
            post.render_w = 8;
            post.render_h = 8;
            post.display_w = 8;
            post.display_h = 8;
            post.has_instance_key = true;
            post.instance_key = 777;
            post.has_render_generation = true;
            post.render_generation = 2;
            post.has_frame_index = true;
            post.frame_index = 21;
            post.color_srv_slot = 0;
            post.depth_srv_slot = 2;
            post.motion_srv_slot = 3;
            f1_draw.post(post, 777);
            f1_draw.receipt(true);
        }
        env.context->Flush(); // 仅在测试中推进 GPU 命令队列，模块本身绝不 Flush。
        for (int i = 0; i < 400 && phase() != Phase::Terminal; ++i)
        {
            DrawCapture poll(env.context.Get());
            Sleep(5);
        }
        std::string meta;
        const bool m_ok = read_all_text(dir / L"manual-01" / L"event_00000001_meta.json", meta);
        const bool raw_removed = !std::filesystem::exists(
            dir / L"manual-01" / L"event_00000001_pre_selection_color_srv.raw");
        check("sm_rb_with_raw_meta",
              await_phase(Phase::Terminal) && m_ok && raw_removed &&
              meta.find("\"capture_status\": \"write_failed\"") != std::string::npos &&
              meta.find("\"status\": \"write_failed\"") != std::string::npos &&
              meta.find("\"file\": null") != std::string::npos &&
              meta.find("\"size_bytes\": null") != std::string::npos &&
              meta.find("\"crc32\": null") != std::string::npos &&
              meta.find("\"writer_truncated\": null") != std::string::npos &&
              meta.find("\"scene_eligible\": false") != std::string::npos &&
              meta.find("\"scene_reason\": \"raw_commit_failed\"") != std::string::npos);
        shutdown();
        cleanup_dir(dir);
    }

    // 8. 原子回滚：仅 .jsonl、无 .raw 失败回滚
    {
        const auto dir = make_clean_dir(L"sm_rollback_jsonl_only");
        fixture::clock_ms(700);
        fixture::foreground(1);
        check("sm_rb_only_arm", configure_and_arm(manual_cfg(dir, true)) && trigger_manual());
        write_text_file(dir / L"manual-01" / L"event_00000001_frame_trace.jsonl.rc_tmp", "block", true);
        {
            DrawCapture f_draw(env.context.Get());
            (void)f_draw.claim(888, 1, 888);
            f_draw.after_upscale_submit(8, 8, 52);
        }
        {
            // F+1 仅 claim 通过后不提交 post/receipt -> abandon 走 submit_manual，0 个 .raw + has_frame_trace=true。
            DrawCapture f1_draw(env.context.Get());
            (void)f1_draw.claim(888, 2, 888);
        }
        std::string meta;
        const bool m_ok = await_phase(Phase::Terminal) &&
                          read_all_text(dir / L"manual-01" / L"event_00000001_meta.json", meta);
        check("sm_rb_jsonl_only_meta",
              m_ok &&
              !std::filesystem::exists(dir / L"manual-01" / L"event_00000001_frame_trace.jsonl") &&
              meta.find("\"capture_status\": \"write_failed\"") != std::string::npos &&
              meta.find("\"status\": \"write_failed\"") != std::string::npos &&
              meta.find("\"file\": null") != std::string::npos &&
              meta.find("\"scene_eligible\": false") != std::string::npos &&
              meta.find("\"scene_reason\": \"raw_commit_failed\"") != std::string::npos);
        shutdown();
        cleanup_dir(dir);
    }

    // 9. writer_truncated=true 经 writer_loop / commit_manual 回填进 meta.json 且 CRC32 一致
    {
        const auto dir = make_clean_dir(L"sm_writer_truncated");
        fixture::clock_ms(800);
        fixture::foreground(1);
        ComPtr<ID3D11DeviceContext> deferred_ctx;
        ComPtr<ID3D11CommandList> cmd_list;
        env.device->CreateDeferredContext(0, deferred_ctx.GetAddressOf());
        deferred_ctx->FinishCommandList(FALSE, cmd_list.GetAddressOf());

        check("sm_wtrunc_arm", configure_and_arm(manual_cfg(dir, true)) && trigger_manual());
        {
            DrawCapture f_draw(env.context.Get());
            (void)f_draw.claim(901, 1, 901);
            fixture::clock_ms(850);
            f_draw.after_upscale_submit(8, 8, 60);
        }
        for (int i = 0; i < 20; ++i)
            research_frame_trace::record_execute_command_list(env.context.Get(), cmd_list.Get(), FALSE);
        fixture::set_frame_trace_max_bytes(2048);
        fixture::clock_ms(900);
        {
            // F+1 仅 claim 通过后不提交 post/receipt -> abandon 走 submit_manual，0 个 .raw + writer_truncated=true。
            DrawCapture f1_draw(env.context.Get());
            (void)f1_draw.claim(901, 2, 901);
        }
        std::string meta, jsonl;
        const bool ok_files = await_phase(Phase::Terminal) &&
                              read_all_text(dir / L"manual-01" / L"event_00000001_meta.json", meta) &&
                              read_all_text(dir / L"manual-01" / L"event_00000001_frame_trace.jsonl", jsonl);
        const std::uint32_t actual_crc = crc32_bytes(jsonl.data(), jsonl.size());
        const std::string expected_sz = "\"size_bytes\": " + std::to_string(jsonl.size());
        const std::string expected_crc = "\"crc32\": " + std::to_string(actual_crc);
        check("sm_wtrunc_meta_backfill",
              ok_files &&
              meta.find("\"status\": \"committed\"") != std::string::npos &&
              meta.find("\"writer_truncated\": true") != std::string::npos &&
              meta.find(expected_sz) != std::string::npos &&
              meta.find(expected_crc) != std::string::npos &&
              jsonl.find("\"record_type\":\"writer_truncated\"") != std::string::npos);
        shutdown();
        cleanup_dir(dir);
    }
}

void run_d3d11_full_path_tests(D3DEnv &env)
{
    using namespace research_frame_trace;
    configure(&test_ps_lookup, &test_vs_lookup, &test_cs_lookup, &test_epoch_fn);
    g_test_ps_map.clear();
    g_test_vs_map.clear();
    g_test_cs_map.clear();
    g_test_outline_vs.clear();

    const UINT W = 16;
    const UINT H = 16;
    auto color_tex = make_tex2d(env.device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM,
                                D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
    auto motion_tex = make_tex2d(env.device.Get(), W, H, DXGI_FORMAT_R16G16B16A16_UNORM,
                                 D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    auto depth_tex = make_tex2d(env.device.Get(), W, H, DXGI_FORMAT_R32G8X24_TYPELESS,
                                D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
    auto small_tex = make_tex2d(env.device.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET);
    auto msaa_tex = make_tex2d(env.device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, 2);
    auto resolve_dst = make_tex2d(env.device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET);

    D3D11_BUFFER_DESC bdesc {};
    bdesc.ByteWidth = 64;
    bdesc.Usage = D3D11_USAGE_DEFAULT;
    bdesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bdesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    ComPtr<ID3D11Buffer> raw_buf;
    env.device->CreateBuffer(&bdesc, nullptr, raw_buf.GetAddressOf());

    ComPtr<ID3D11RenderTargetView> color_rtv, motion_rtv, small_rtv;
    ComPtr<ID3D11UnorderedAccessView> color_uav, buf_uav;
    ComPtr<ID3D11ShaderResourceView> color_srv;
    ComPtr<ID3D11DepthStencilView> dsv_rw, dsv_ro;

    env.device->CreateRenderTargetView(color_tex.Get(), nullptr, color_rtv.GetAddressOf());
    env.device->CreateRenderTargetView(motion_tex.Get(), nullptr, motion_rtv.GetAddressOf());
    env.device->CreateRenderTargetView(small_tex.Get(), nullptr, small_rtv.GetAddressOf());
    env.device->CreateShaderResourceView(color_tex.Get(), nullptr, color_srv.GetAddressOf());
    env.device->CreateUnorderedAccessView(color_tex.Get(), nullptr, color_uav.GetAddressOf());

    D3D11_UNORDERED_ACCESS_VIEW_DESC buv {};
    buv.Format = DXGI_FORMAT_R32_TYPELESS;
    buv.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    buv.Buffer.NumElements = 16;
    buv.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    env.device->CreateUnorderedAccessView(raw_buf.Get(), &buv, buf_uav.GetAddressOf());

    D3D11_DEPTH_STENCIL_VIEW_DESC dsvd {};
    dsvd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    dsvd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    env.device->CreateDepthStencilView(depth_tex.Get(), &dsvd, dsv_rw.GetAddressOf());
    dsvd.Flags = D3D11_DSV_READ_ONLY_DEPTH | D3D11_DSV_READ_ONLY_STENCIL;
    env.device->CreateDepthStencilView(depth_tex.Get(), &dsvd, dsv_ro.GetAddressOf());

    // 合成描边 VS 验证指纹 + ABA 测试
    const std::vector<std::uint8_t> outline_dxbc = build_synthetic_outline_vs_dxbc();
    std::vector<std::uint8_t> tmp_patch;
    const auto patch_res = outline_patcher::try_patch_vertex_shader(
        outline_dxbc.data(), outline_dxbc.size(), 2.0f, tmp_patch);
    check("d3d_synthetic_outline_fingerprint", patch_res.patched);

    ComPtr<ID3DBlob> vs_blob, ps_blob, cs_blob;
    const char *kVsSrc = "float4 main(uint id:SV_VertexID):SV_POSITION{return float4(0,0,0,1);}";
    const char *kPsSrc = "float4 main():SV_Target{return float4(1,0,0,1);}";
    const char *kCsSrc = "RWTexture2D<float4> u:register(u0);[numthreads(1,1,1)]void main(uint3 i:SV_DispatchThreadID){u[i.xy]=1;}";
    D3DCompile(kVsSrc, std::strlen(kVsSrc), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, vs_blob.GetAddressOf(), nullptr);
    D3DCompile(kPsSrc, std::strlen(kPsSrc), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, ps_blob.GetAddressOf(), nullptr);
    D3DCompile(kCsSrc, std::strlen(kCsSrc), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, cs_blob.GetAddressOf(), nullptr);
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11ComputeShader> cs;
    env.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, vs.GetAddressOf());
    env.device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, ps.GetAddressOf());
    env.device->CreateComputeShader(cs_blob->GetBufferPointer(), cs_blob->GetBufferSize(), nullptr, cs.GetAddressOf());

    g_test_vs_map[reinterpret_cast<std::uint64_t>(vs.Get())] = { 0x1111, vs_blob->GetBufferSize(), false };
    g_test_outline_vs.insert(reinterpret_cast<std::uint64_t>(vs.Get()));
    g_test_ps_map[reinterpret_cast<std::uint64_t>(ps.Get())] = { 0x2222, ps_blob->GetBufferSize(), false };
    g_test_cs_map[reinterpret_cast<std::uint64_t>(cs.Get())] = { 0x3333, cs_blob->GetBufferSize(), false };

    // MRT IndependentBlendEnable
    D3D11_BLEND_DESC bd {};
    bd.IndependentBlendEnable = TRUE;
    bd.RenderTarget[0].BlendEnable = FALSE;
    bd.RenderTarget[0].RenderTargetWriteMask = 0x0F;
    bd.RenderTarget[1].BlendEnable = TRUE;
    bd.RenderTarget[1].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[1].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[1].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[1].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[1].DestBlendAlpha = D3D11_BLEND_ZERO;
    bd.RenderTarget[1].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[1].RenderTargetWriteMask = 0x03;
    ComPtr<ID3D11BlendState> bs;
    env.device->CreateBlendState(&bd, bs.GetAddressOf());

    D3D11_DEPTH_STENCIL_DESC dsd {};
    dsd.DepthEnable = TRUE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    dsd.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
    dsd.StencilEnable = TRUE;
    dsd.StencilReadMask = 0xFF;
    dsd.StencilWriteMask = 0x04;
    dsd.FrontFace = { D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_REPLACE, D3D11_COMPARISON_ALWAYS };
    dsd.BackFace = dsd.FrontFace;
    ComPtr<ID3D11DepthStencilState> dss;
    env.device->CreateDepthStencilState(&dsd, dss.GetAddressOf());

    D3D11_RASTERIZER_DESC rsd {};
    rsd.FillMode = D3D11_FILL_SOLID;
    rsd.CullMode = D3D11_CULL_FRONT;
    rsd.DepthBias = 7;
    rsd.DepthClipEnable = TRUE;
    ComPtr<ID3D11RasterizerState> rs;
    env.device->CreateRasterizerState(&rsd, rs.GetAddressOf());

    // 延迟上下文生成 CommandList
    ComPtr<ID3D11DeviceContext> deferred_ctx;
    ComPtr<ID3D11CommandList> cmd_list;
    env.device->CreateDeferredContext(0, deferred_ctx.GetAddressOf());
    deferred_ctx->FinishCommandList(FALSE, cmd_list.GetAddressOf());

    check("d3d_begin_frame", begin_frame(env.context.Get(), GetCurrentThreadId(), W, H, 100, 1, 2, 1));

    // 默认空状态（nullptr）+ 无视口
    env.context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    env.context->OMSetDepthStencilState(nullptr, 0);
    env.context->RSSetState(nullptr);
    env.context->RSSetViewports(0, nullptr);
    ID3D11RenderTargetView *mrt[2] = { color_rtv.Get(), motion_rtv.Get() };
    env.context->OMSetRenderTargets(2, mrt, dsv_rw.Get());
    env.context->VSSetShader(vs.Get(), nullptr, 0);
    env.context->PSSetShader(ps.Get(), nullptr, 0);
    record_draw(env.context.Get(), EventApi::DrawIndexed, 3, 1, 0, 0, 0, 0, false);

    // 非渲染尺寸过滤
    ID3D11RenderTargetView *small_arr[1] = { small_rtv.Get() };
    env.context->OMSetRenderTargets(1, small_arr, nullptr);
    record_draw(env.context.Get(), EventApi::Draw, 6, 1, 0, 0, 0, 0, false);

    // MRT IndependentBlend + 描边 VS + 模板位写入 + 只读 DSV 另测一次
    const float bf[4] = { 0.5f, 0.25f, 0.75f, 1.0f };
    env.context->OMSetBlendState(bs.Get(), bf, 0xFFu);
    env.context->OMSetDepthStencilState(dss.Get(), 0x04);
    env.context->RSSetState(rs.Get());
    D3D11_VIEWPORT vp { 0, 0, static_cast<float>(W), static_cast<float>(H), 0.0f, 1.0f };
    env.context->RSSetViewports(1, &vp);
    env.context->OMSetRenderTargets(2, mrt, dsv_rw.Get());
    record_draw(env.context.Get(), EventApi::DrawIndexedInstanced, 3, 2, 0, 0, 0, 0, false);

    // 重定向到 OverlayRT（Note 2：touches_color 必须为 false）
    record_draw(env.context.Get(), EventApi::DrawIndexed, 6, 1, 0, 0, 0, 0, true);

    // 模拟 ABA：同指针覆盖为非描边 VS
    g_test_outline_vs.erase(reinterpret_cast<std::uint64_t>(vs.Get()));
    env.context->OMSetRenderTargets(1, mrt, dsv_ro.Get());
    record_draw(env.context.Get(), EventApi::DrawInstanced, 3, 1, 0, 0, 0, 0, false);

    // 解绑 RTV 避免与 CS UAV / SRV 冲突
    ID3D11RenderTargetView *null_rtvs[2] = { nullptr, nullptr };
    env.context->OMSetRenderTargets(2, null_rtvs, nullptr);

    ID3D11UnorderedAccessView *uav0 = color_uav.Get();
    env.context->CSSetUnorderedAccessViews(0, 1, &uav0, nullptr);
    env.context->CSSetShader(cs.Get(), nullptr, 0);
    record_dispatch(env.context.Get(), EventApi::Dispatch, 2, 2, 1, 0);
    ID3D11UnorderedAccessView *null_uav = nullptr;
    env.context->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);

    const float nan_val = std::numeric_limits<float>::quiet_NaN();
    const float inf_val = std::numeric_limits<float>::infinity();
    const float clear_nan[4] = { nan_val, inf_val, -inf_val, 1.0f };
    record_clear_rtv(env.context.Get(), color_rtv.Get(), clear_nan);
    record_clear_dsv(env.context.Get(), dsv_rw.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.5f, 0x04);
    const UINT u_vals[4] = { 1, 2, 3, 4 };
    record_clear_uav_uint(env.context.Get(), color_uav.Get(), u_vals);
    record_clear_uav_uint(env.context.Get(), buf_uav.Get(), u_vals); // Buffer 必须跳过
    record_clear_uav_float(env.context.Get(), color_uav.Get(), clear_nan);
    record_copy_resource(env.context.Get(), color_tex.Get(), motion_tex.Get());
    D3D11_BOX box { 0, 0, 0, 4, 4, 1 };
    record_copy_subresource_region(env.context.Get(), color_tex.Get(), 0, 0, 0, 0, motion_tex.Get(), 0, &box);
    record_copy_subresource_region(env.context.Get(), color_tex.Get(), 0, 0, 0, 0, motion_tex.Get(), 0, nullptr);
    record_resolve_subresource(env.context.Get(), resolve_dst.Get(), 0, msaa_tex.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    record_execute_command_list(env.context.Get(), cmd_list.Get(), FALSE);

    TraceCapture cap = finish_frame();
    TargetResources tgt {};
    tgt.color_id = reinterpret_cast<std::uint64_t>(color_tex.Get());
    tgt.depth_id = reinterpret_cast<std::uint64_t>(depth_tex.Get());
    tgt.motion_id = reinterpret_cast<std::uint64_t>(motion_tex.Get());
    tgt.output_id = reinterpret_cast<std::uint64_t>(resolve_dst.Get());
    tgt.display_w = W;
    tgt.display_h = H;
    tgt.capture_trigger_draw_present = true;

    TraceWriteSummary sum {};
    TraceWriteResult wr = TraceWriteResult::Ok;
    const std::string jsonl = serialize_to_string(cap, tgt, kMaxTraceJsonlBytes, sum, wr);
    check("d3d_stream_ok", wr == TraceWriteResult::Ok && !sum.writer_truncated);
    auto extract_line_containing = [&](const char *needle) -> std::string
    {
        const std::size_t hit = jsonl.find(needle);
        if (hit == std::string::npos)
            return {};
        const std::size_t start = jsonl.rfind('\n', hit);
        const std::size_t from = (start == std::string::npos) ? 0 : (start + 1);
        const std::size_t end = jsonl.find('\n', hit);
        return jsonl.substr(from, end == std::string::npos ? std::string::npos : (end - from));
    };
    auto extract_obj_after = [](const std::string &line, const char *key) -> std::string
    {
        const std::size_t kpos = line.find(key);
        if (kpos == std::string::npos)
            return {};
        const std::size_t bpos = line.find('{', kpos + std::strlen(key));
        if (bpos == std::string::npos)
            return {};
        int depth = 0;
        for (std::size_t i = bpos; i < line.size(); ++i)
        {
            if (line[i] == '{') ++depth;
            else if (line[i] == '}')
            {
                --depth;
                if (depth == 0)
                    return line.substr(bpos, i - bpos + 1);
            }
        }
        return {};
    };
    const std::string ev1 = extract_line_containing("\"seq\":1,");
    const std::string ev1_blend = extract_obj_after(ev1, "\"blend\":");
    const std::string ev1_dss = extract_obj_after(ev1, "\"dss\":");
    const std::string ev1_rs = extract_obj_after(ev1, "\"rs\":");
    check("d3d_default_states_and_null_vp",
          !ev1.empty() &&
          ev1_blend.find("\"is_default\":true") != std::string::npos &&
          ev1_dss.find("\"is_default\":true") != std::string::npos &&
          ev1_dss.find("\"depth_write_mask\":\"ALL\"") != std::string::npos &&
          ev1_rs.find("\"is_default\":true") != std::string::npos &&
          ev1_rs.find("\"cull_mode\":3") != std::string::npos &&
          ev1.find("\"viewport\":null") != std::string::npos);
    check("d3d_filtered_non_render_size", cap.stats().filtered_events == 1);
    const std::string ev_mrt = extract_line_containing("\"api\":\"DrawIndexedInstanced\"");
    const std::string ev_mrt_blend = extract_obj_after(ev_mrt, "\"blend\":");
    const std::size_t slot0_pos = ev_mrt_blend.find("{\"slot\":0,");
    const std::size_t slot0_end = slot0_pos != std::string::npos ? ev_mrt_blend.find('}', slot0_pos) : std::string::npos;
    const std::string slot0_obj = (slot0_pos != std::string::npos && slot0_end != std::string::npos)
        ? ev_mrt_blend.substr(slot0_pos, slot0_end - slot0_pos + 1) : std::string();
    const std::size_t slot1_pos = ev_mrt_blend.find("{\"slot\":1,");
    const std::size_t slot1_end = slot1_pos != std::string::npos ? ev_mrt_blend.find('}', slot1_pos) : std::string::npos;
    const std::string slot1_obj = (slot1_pos != std::string::npos && slot1_end != std::string::npos)
        ? ev_mrt_blend.substr(slot1_pos, slot1_end - slot1_pos + 1) : std::string();
    check("trace_mrt_independent_blend",
          !ev_mrt.empty() && !ev_mrt_blend.empty() &&
          ev_mrt_blend.find("\"independent_blend\":true") != std::string::npos &&
          slot0_obj.find("\"blend_enable\":false") != std::string::npos &&
          slot0_obj.find("\"write_mask\":15") != std::string::npos &&
          slot1_obj.find("\"blend_enable\":true") != std::string::npos &&
          slot1_obj.find("\"write_mask\":3") != std::string::npos);
    const std::string ev_aba = extract_line_containing("\"api\":\"DrawInstanced\"");
    check("d3d_outline_vs_and_aba",
          !ev_mrt.empty() && !ev_aba.empty() &&
          ev_mrt.find("\"is_outline_vs\":true") != std::string::npos &&
          ev_aba.find("\"is_outline_vs\":false") != std::string::npos);
    check("d3d_redirect_no_touches_color",
          jsonl.find("\"redirected_to_overlay\":true,\"pre_redirect_target\":true,\"touches_color\":false") != std::string::npos);
    check("d3d_ro_dsv_and_stencil",
          jsonl.find("\"dsv_ro_depth\":true,\"dsv_ro_stencil\":true") != std::string::npos &&
          jsonl.find("\"stencil_write_mask\":4,\"stencil_ref\":4") != std::string::npos);
    check("d3d_dispatch_clears_copies_resolve_cmdlist",
          jsonl.find("\"api\":\"Dispatch\"") != std::string::npos &&
          jsonl.find("\"api\":\"ClearRTV\"") != std::string::npos &&
          jsonl.find("\"api\":\"ClearDSV\"") != std::string::npos &&
          jsonl.find("\"api\":\"ClearUAVUint\"") != std::string::npos &&
          jsonl.find("\"api\":\"ClearUAVFloat\"") != std::string::npos &&
          jsonl.find("\"api\":\"CopyResource\"") != std::string::npos &&
          jsonl.find("\"api\":\"CopySubresourceRegion\"") != std::string::npos &&
          jsonl.find("\"api\":\"ResolveSubresource\"") != std::string::npos &&
          jsonl.find("\"api\":\"ExecuteCommandList\"") != std::string::npos &&
          cap.stats().deferred_cmd_lists == 1);
    check("d3d_nan_inf_null",
          jsonl.find("\"clear_color\":[null,null,null,1]") != std::string::npos &&
          jsonl.find("\"uav_clear_float\":[null,null,null,1]") != std::string::npos);

    // ClearUAVUintBuffer 跳过校验：ClearUAVUint 仅出现 1 次
    const std::size_t first_uav_uint = jsonl.find("\"api\":\"ClearUAVUint\"");
    check("d3d_buffer_uav_skipped",
          first_uav_uint != std::string::npos &&
          jsonl.find("\"api\":\"ClearUAVUint\"", first_uav_uint + 1) == std::string::npos);

    // 截断上限（捕获期）与流式字节上限
    set_max_events_for_test(3);
    check("d3d_cap_begin", begin_frame(env.context.Get(), GetCurrentThreadId(), W, H, 101, 1, 3, 1));
    for (int i = 0; i < 5; ++i)
        record_execute_command_list(env.context.Get(), cmd_list.Get(), FALSE);
    TraceCapture cap_trunc = finish_frame();
    set_max_events_for_test(kMaxTraceEvents);
    check("d3d_capture_truncated",
          cap_trunc.stats().capture_truncated &&
          cap_trunc.stats().recorded_events == 3 &&
          cap_trunc.stats().dropped_events == 2);

    TraceWriteSummary byte_sum {};
    TraceWriteResult byte_wr = TraceWriteResult::Ok;
    const std::string trunc_jsonl = serialize_to_string(cap, tgt, 2048, byte_sum, byte_wr);
    const std::uint32_t trunc_crc = research_capture::crc32_bytes(trunc_jsonl.data(), trunc_jsonl.size());
    check("d3d_writer_byte_cap_truncated",
          byte_wr == TraceWriteResult::Ok &&
          byte_sum.writer_truncated &&
          byte_sum.omitted_events > 0 &&
          byte_sum.size_bytes == trunc_jsonl.size() &&
          byte_sum.crc32 == trunc_crc &&
          trunc_jsonl.find("\"record_type\":\"writer_truncated\"") != std::string::npos);

    // Note 3：stopped 中止立即返回 Stopped
    TraceWriteSummary stop_sum {};
    TraceWriteResult stop_wr = TraceWriteResult::Ok;
    g_stop_true_flag = true;
    (void)serialize_to_string(cap, tgt, kMaxTraceJsonlBytes, stop_sum, stop_wr, &stop_always_true);
    check("d3d_writer_stopped_aborts", stop_wr == TraceWriteResult::Stopped);
}

ULONG get_ref_count(IUnknown *obj)
{
    if (obj == nullptr)
        return 0;
    obj->AddRef();
    return obj->Release();
}

std::string hex_u64_test(std::uint64_t v)
{
    char buf[32] {};
    std::snprintf(buf, sizeof(buf), "0x%016llX", static_cast<unsigned long long>(v));
    return buf;
}

void run_live_dsv_depth_copy_tests(D3DEnv &env)
{
    using namespace research_capture;

    auto make_depth_srv = [&](ID3D11Texture2D *tex, ComPtr<ID3D11ShaderResourceView> &out)
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC dsr {};
        dsr.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        dsr.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        dsr.Texture2D.MipLevels = 1;
        env.device->CreateShaderResourceView(tex, &dsr, out.GetAddressOf());
    };
    auto make_dsv = [&](ID3D11Texture2D *tex, ComPtr<ID3D11DepthStencilView> &out)
    {
        D3D11_DEPTH_STENCIL_VIEW_DESC dsvd {};
        dsvd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        dsvd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        env.device->CreateDepthStencilView(tex, &dsvd, out.GetAddressOf());
    };
    auto drive_capture = [&](std::uint64_t match, std::uint64_t epoch, std::uint64_t frame_idx,
                             ID3D11ShaderResourceView *color_srv,
                             ID3D11ShaderResourceView *depth_srv,
                             ID3D11ShaderResourceView *motion_srv,
                             ID3D11Texture2D *color_tex,
                             ID3D11Texture2D *frozen_depth_tex,
                             ID3D11Texture2D *motion_tex,
                             ID3D11Texture2D *out_tex,
                             auto &&during_tracing,
                             auto &&after_pre)
    {
        {
            DrawCapture f_draw(env.context.Get());
            (void)f_draw.claim(match, 1, match);
            f_draw.after_upscale_submit(8, 8, epoch);
        }
        during_tracing();
        {
            DrawCapture f1_draw(env.context.Get());
            (void)f1_draw.claim(match, 2, match);
            PreSelectionObservation pre {};
            pre.color_srv = color_srv;
            pre.color_srv_slot = 0;
            pre.depth_srv = depth_srv;
            pre.depth_srv_slot = 2;
            pre.motion_srv = motion_srv;
            pre.motion_srv_slot = 3;
            pre.has_instance_key = true;
            pre.instance_key = match;
            pre.has_render_generation = true;
            pre.render_generation = 2;
            pre.has_frame_index = true;
            pre.frame_index = frame_idx;
            f1_draw.pre(pre);
            after_pre();
            PostSelectionObservation post {};
            post.color = color_tex;
            post.depth = frozen_depth_tex;
            post.motion = motion_tex;
            post.output_target = out_tex;
            post.render_w = 8;
            post.render_h = 8;
            post.display_w = 8;
            post.display_h = 8;
            post.has_instance_key = true;
            post.instance_key = match;
            post.has_render_generation = true;
            post.render_generation = 2;
            post.has_frame_index = true;
            post.frame_index = frame_idx;
            post.color_srv_slot = 0;
            post.depth_srv_slot = 2;
            post.motion_srv_slot = 3;
            f1_draw.post(post, match);
            f1_draw.receipt(true);
        }
        env.context->Flush();
        for (int i = 0; i < 400 && phase() != Phase::Terminal; ++i)
        {
            DrawCapture poll(env.context.Get());
            Sleep(5);
        }
    };

    // 1. d3d_live_dsv_depth_copy_diff：live_dsv 与 frozen_depth 像素差异 + 引用计数精确回落
    {
        const auto dir = make_clean_dir(L"live_dsv_diff");
        fixture::clock_ms(1000);
        fixture::foreground(1);
        auto color_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
                                    D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        auto motion_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R16G16_FLOAT,
                                     D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        auto out_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
                                  D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        auto live_dsv_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R32G8X24_TYPELESS,
                                       D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
        auto frozen_depth_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R32G8X24_TYPELESS,
                                           D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
        ComPtr<ID3D11ShaderResourceView> color_srv, depth_srv, motion_srv;
        ComPtr<ID3D11DepthStencilView> live_dsv;
        env.device->CreateShaderResourceView(color_tex.Get(), nullptr, color_srv.GetAddressOf());
        make_depth_srv(frozen_depth_tex.Get(), depth_srv);
        env.device->CreateShaderResourceView(motion_tex.Get(), nullptr, motion_srv.GetAddressOf());
        make_dsv(live_dsv_tex.Get(), live_dsv);

        ID3D11ShaderResourceView *ps_srvs[1] = { depth_srv.Get() };
        env.context->OMSetRenderTargets(0, nullptr, live_dsv.Get());
        env.context->PSSetShaderResources(2, 1, ps_srvs);
        const ULONG base_live = get_ref_count(live_dsv_tex.Get());
        const ULONG base_frozen = get_ref_count(frozen_depth_tex.Get());

        bool tracing_ref_ok = false;
        bool post_pre_ref_ok = false;
        check("d3d_live_dsv_diff_arm", configure_and_arm(manual_cfg(dir, true)) && trigger_manual());
        drive_capture(
            1201, 70, 30,
            color_srv.Get(), depth_srv.Get(), motion_srv.Get(),
            color_tex.Get(), frozen_depth_tex.Get(), motion_tex.Get(), out_tex.Get(),
            [&]()
            {
                env.context->ClearDepthStencilView(live_dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.5f, 0);
                research_frame_trace::record_copy_resource(
                    env.context.Get(), frozen_depth_tex.Get(), live_dsv_tex.Get());
                env.context->CopyResource(frozen_depth_tex.Get(), live_dsv_tex.Get());
                tracing_ref_ok =
                    (get_ref_count(live_dsv_tex.Get()) == base_live + 1) &&
                    (get_ref_count(frozen_depth_tex.Get()) == base_frozen + 1);
                env.context->ClearDepthStencilView(live_dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.1f, 128);
            },
            [&]()
            {
                post_pre_ref_ok =
                    (get_ref_count(live_dsv_tex.Get()) == base_live) &&
                    (get_ref_count(frozen_depth_tex.Get()) == base_frozen);
            });

        ID3D11ShaderResourceView *null_srv = nullptr;
        env.context->OMSetRenderTargets(0, nullptr, nullptr);
        env.context->PSSetShaderResources(2, 1, &null_srv);

        std::string meta, live_raw, frozen_raw;
        const bool files_ok =
            await_phase(Phase::Terminal) &&
            read_all_text(dir / L"manual-01" / L"event_00000001_meta.json", meta) &&
            read_all_text(dir / L"manual-01" / L"event_00000001_pre_selection_live_dsv_depth.raw", live_raw) &&
            read_all_text(dir / L"manual-01" / L"event_00000001_pre_selection_depth_srv.raw", frozen_raw);

        bool pixels_ok = (live_raw.size() == 4u * 4u * 8u && frozen_raw.size() == 4u * 4u * 8u);
        if (pixels_ok)
        {
            for (std::size_t i = 0; i < 16u; ++i)
            {
                float lz = 0.0f;
                float fz = 0.0f;
                std::memcpy(&lz, live_raw.data() + i * 8u, sizeof(float));
                std::memcpy(&fz, frozen_raw.data() + i * 8u, sizeof(float));
                const auto ls = static_cast<std::uint8_t>(live_raw[i * 8u + 4u]);
                const auto fs = static_cast<std::uint8_t>(frozen_raw[i * 8u + 4u]);
                if (std::fabs(lz - 0.1f) > 1e-6f || ls != 128u ||
                    std::fabs(fz - 0.5f) > 1e-6f || fs != 0u)
                {
                    pixels_ok = false;
                    break;
                }
            }
        }
        const std::string expected_id =
            "\"live_dsv_copy_source_id\": \"" + hex_u64_test(reinterpret_cast<std::uint64_t>(live_dsv_tex.Get())) + "\"";
        check("d3d_live_dsv_depth_copy_diff",
              tracing_ref_ok && post_pre_ref_ok && files_ok && pixels_ok &&
              meta.find("\"status\": \"complete\"") != std::string::npos &&
              meta.find("\"capture_status\": \"complete\"") != std::string::npos &&
              meta.find("\"live_dsv_copy_source_observed\": true") != std::string::npos &&
              meta.find(expected_id) != std::string::npos,
              "tr_ref=" + std::to_string(tracing_ref_ok ? 1 : 0) +
              " post_pre_ref=" + std::to_string(post_pre_ref_ok ? 1 : 0) +
              " px=" + std::to_string(pixels_ok ? 1 : 0));
        shutdown();
        cleanup_dir(dir);
    }

    // 2. d3d_no_live_dsv_copy_observed：无匹配 CopyResource 时不把事件降为 partial
    {
        const auto dir = make_clean_dir(L"live_dsv_none");
        fixture::clock_ms(1100);
        fixture::foreground(1);
        auto color_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
                                    D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        auto motion_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R16G16_FLOAT,
                                     D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        auto out_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
                                  D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        auto frozen_depth_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R32G8X24_TYPELESS,
                                           D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
        ComPtr<ID3D11ShaderResourceView> color_srv, depth_srv, motion_srv;
        env.device->CreateShaderResourceView(color_tex.Get(), nullptr, color_srv.GetAddressOf());
        make_depth_srv(frozen_depth_tex.Get(), depth_srv);
        env.device->CreateShaderResourceView(motion_tex.Get(), nullptr, motion_srv.GetAddressOf());

        check("d3d_no_live_dsv_arm", configure_and_arm(manual_cfg(dir, true)) && trigger_manual());
        drive_capture(
            1202, 71, 31,
            color_srv.Get(), depth_srv.Get(), motion_srv.Get(),
            color_tex.Get(), frozen_depth_tex.Get(), motion_tex.Get(), out_tex.Get(),
            []() {},
            []() {});

        std::string meta;
        const bool m_ok = await_phase(Phase::Terminal) &&
                          read_all_text(dir / L"manual-01" / L"event_00000001_meta.json", meta);
        const std::size_t notes_pos = meta.find("\"notes\":");
        const std::size_t notes_end = (notes_pos != std::string::npos) ? meta.find(']', notes_pos) : std::string::npos;
        const std::string notes_slice = (notes_pos != std::string::npos && notes_end != std::string::npos)
            ? meta.substr(notes_pos, notes_end - notes_pos + 1) : std::string();
        check("d3d_no_live_dsv_copy_observed",
              m_ok &&
              meta.find("\"status\": \"complete\"") != std::string::npos &&
              meta.find("\"capture_status\": \"complete\"") != std::string::npos &&
              meta.find("\"live_dsv_copy_source_observed\": false") != std::string::npos &&
              meta.find("\"live_dsv_copy_source_id\": null") != std::string::npos &&
              meta.find("\"role\": \"pre_selection_live_dsv_depth\"") != std::string::npos &&
              meta.find("\"status\": \"rejected_null_texture\"") != std::string::npos &&
              meta.find("\"reason\": \"no_live_dsv_copy_observed\"") != std::string::npos &&
              notes_slice.find("\"no_live_dsv_copy_observed\"") != std::string::npos);
        shutdown();
        cleanup_dir(dir);
    }

    // 3. d3d_live_dsv_copy_filter_depth_only：仅调 record_copy_resource 验证过滤、同 dst 覆盖与 cap=4 溢出
    {
        using namespace research_frame_trace;
        auto rgba_dst = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
        auto rgba_src = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
        auto small_d_dst = make_tex2d(env.device.Get(), 4, 4, DXGI_FORMAT_R32G8X24_TYPELESS, D3D11_BIND_DEPTH_STENCIL);
        auto small_d_src = make_tex2d(env.device.Get(), 4, 4, DXGI_FORMAT_R32G8X24_TYPELESS, D3D11_BIND_DEPTH_STENCIL);
        auto d24 = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R24G8_TYPELESS, D3D11_BIND_DEPTH_STENCIL);
        ComPtr<ID3D11Texture2D> dsts[5], srcs[5];
        for (int i = 0; i < 5; ++i)
        {
            dsts[i] = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R32G8X24_TYPELESS,
                                 D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
            srcs[i] = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R32G8X24_TYPELESS,
                                 D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
        }
        auto src0_alt = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R32G8X24_TYPELESS,
                                   D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);

        const ULONG b_rgba_d = get_ref_count(rgba_dst.Get());
        const ULONG b_rgba_s = get_ref_count(rgba_src.Get());
        const ULONG b_sm_d = get_ref_count(small_d_dst.Get());
        const ULONG b_sm_s = get_ref_count(small_d_src.Get());
        const ULONG b_d24 = get_ref_count(d24.Get());
        ULONG b_dst[5] {}, b_src[5] {};
        for (int i = 0; i < 5; ++i)
        {
            b_dst[i] = get_ref_count(dsts[i].Get());
            b_src[i] = get_ref_count(srcs[i].Get());
        }
        const ULONG b_src0_alt = get_ref_count(src0_alt.Get());

        // 3a. 过滤 RGBA8、错尺寸、自拷贝、D32S8<->D24S8 跨族
        check("d3d_filter_begin", begin_frame(env.context.Get(), GetCurrentThreadId(), 8, 8, 200, 1, 1, 1));
        record_copy_resource(env.context.Get(), rgba_dst.Get(), rgba_src.Get());
        record_copy_resource(env.context.Get(), small_d_dst.Get(), small_d_src.Get());
        record_copy_resource(env.context.Get(), dsts[0].Get(), dsts[0].Get());
        record_copy_resource(env.context.Get(), dsts[0].Get(), d24.Get());
        record_copy_resource(env.context.Get(), d24.Get(), dsts[0].Get());
        DepthCopyList filtered;
        (void)finish_frame(&filtered);
        check("d3d_filter_rejects_non_depth_and_mismatch",
              filtered.size() == 0 && !filtered.truncated() &&
              filtered.find_src_for_dst(0) == nullptr &&
              get_ref_count(rgba_dst.Get()) == b_rgba_d &&
              get_ref_count(rgba_src.Get()) == b_rgba_s &&
              get_ref_count(small_d_dst.Get()) == b_sm_d &&
              get_ref_count(small_d_src.Get()) == b_sm_s &&
              get_ref_count(d24.Get()) == b_d24 &&
              get_ref_count(dsts[0].Get()) == b_dst[0]);

        // 3b. 同 dst 覆盖（最新胜出，旧 src 释放）+ 满 4 项刷新已有 dst 不截断
        check("d3d_cap_refresh_begin", begin_frame(env.context.Get(), GetCurrentThreadId(), 8, 8, 201, 1, 1, 1));
        for (int i = 0; i < 4; ++i)
            record_copy_resource(env.context.Get(), dsts[i].Get(), srcs[i].Get());
        record_copy_resource(env.context.Get(), dsts[0].Get(), src0_alt.Get());
        const bool mid_ref_ok =
            (get_ref_count(dsts[0].Get()) == b_dst[0] + 1) &&
            (get_ref_count(srcs[0].Get()) == b_src[0]) &&
            (get_ref_count(src0_alt.Get()) == b_src0_alt + 1);
        DepthCopyList full_ok;
        (void)finish_frame(&full_ok);
        const bool full_lookup_ok =
            (full_ok.size() == kMaxDepthCopySources) &&
            !full_ok.truncated() &&
            (full_ok.find_src_for_dst(reinterpret_cast<std::uint64_t>(dsts[0].Get())) == src0_alt.Get()) &&
            (full_ok.find_src_for_dst(0) == nullptr);
        full_ok.clear_unless_detached();
        check("d3d_overwrite_and_refresh_at_cap",
              mid_ref_ok && full_lookup_ok &&
              get_ref_count(dsts[0].Get()) == b_dst[0] &&
              get_ref_count(srcs[0].Get()) == b_src[0] &&
              get_ref_count(src0_alt.Get()) == b_src0_alt);

        // 3c. 满 4 项后再插入第 5 个新 dst -> truncated=true 且第 5 组引用计数不变，meta.json notes 含标记
        const auto dir = make_clean_dir(L"live_dsv_truncated");
        fixture::clock_ms(1200);
        fixture::foreground(1);
        auto color_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
                                    D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        auto motion_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R16G16_FLOAT,
                                     D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        auto out_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
                                  D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        ComPtr<ID3D11ShaderResourceView> color_srv, depth_srv, motion_srv;
        env.device->CreateShaderResourceView(color_tex.Get(), nullptr, color_srv.GetAddressOf());
        make_depth_srv(dsts[0].Get(), depth_srv);
        env.device->CreateShaderResourceView(motion_tex.Get(), nullptr, motion_srv.GetAddressOf());

        bool fifth_ref_unchanged = false;
        check("d3d_trunc_arm", configure_and_arm(manual_cfg(dir, true)) && trigger_manual());
        drive_capture(
            1203, 72, 32,
            color_srv.Get(), depth_srv.Get(), motion_srv.Get(),
            color_tex.Get(), dsts[0].Get(), motion_tex.Get(), out_tex.Get(),
            [&]()
            {
                for (int i = 0; i < 4; ++i)
                    record_copy_resource(env.context.Get(), dsts[i].Get(), srcs[i].Get());
                record_copy_resource(env.context.Get(), dsts[0].Get(), src0_alt.Get());
                record_copy_resource(env.context.Get(), dsts[4].Get(), srcs[4].Get());
                fifth_ref_unchanged =
                    (get_ref_count(dsts[4].Get()) == b_dst[4]) &&
                    (get_ref_count(srcs[4].Get()) == b_src[4]);
            },
            []() {});

        std::string meta;
        const bool m_ok = await_phase(Phase::Terminal) &&
                          read_all_text(dir / L"manual-01" / L"event_00000001_meta.json", meta);
        const std::size_t notes_pos = meta.find("\"notes\":");
        const std::size_t notes_end = (notes_pos != std::string::npos) ? meta.find(']', notes_pos) : std::string::npos;
        const std::string notes_slice = (notes_pos != std::string::npos && notes_end != std::string::npos)
            ? meta.substr(notes_pos, notes_end - notes_pos + 1) : std::string();
        const std::string expected_id =
            "\"live_dsv_copy_source_id\": \"" + hex_u64_test(reinterpret_cast<std::uint64_t>(src0_alt.Get())) + "\"";
        check("d3d_live_dsv_copy_filter_depth_only",
              fifth_ref_unchanged && m_ok &&
              meta.find("\"live_dsv_copy_source_observed\": true") != std::string::npos &&
              meta.find(expected_id) != std::string::npos &&
              notes_slice.find("\"live_dsv_copy_truncated\"") != std::string::npos);
        shutdown();
        cleanup_dir(dir);
    }

    // 4. d3d_live_dsv_name_collision_rollback：预置同名哨兵触发 commit_manual 回滚
    {
        const auto dir = make_clean_dir(L"live_dsv_collision");
        fixture::clock_ms(1300);
        fixture::foreground(1);
        auto color_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
                                    D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        auto motion_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R16G16_FLOAT,
                                     D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        auto out_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
                                  D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        auto live_dsv_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R32G8X24_TYPELESS,
                                       D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
        auto frozen_depth_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R32G8X24_TYPELESS,
                                           D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
        ComPtr<ID3D11ShaderResourceView> color_srv, depth_srv, motion_srv;
        env.device->CreateShaderResourceView(color_tex.Get(), nullptr, color_srv.GetAddressOf());
        make_depth_srv(frozen_depth_tex.Get(), depth_srv);
        env.device->CreateShaderResourceView(motion_tex.Get(), nullptr, motion_srv.GetAddressOf());

        check("d3d_collision_arm", configure_and_arm(manual_cfg(dir, true)) && trigger_manual());
        const auto sentinel_path = dir / L"manual-01" / L"event_00000001_pre_selection_live_dsv_depth.raw";
        const std::string sentinel_data = "SENTINEL_KEEP_ME";
        check("d3d_collision_sentinel", write_text_file(sentinel_path, sentinel_data, true));
        drive_capture(
            1204, 73, 33,
            color_srv.Get(), depth_srv.Get(), motion_srv.Get(),
            color_tex.Get(), frozen_depth_tex.Get(), motion_tex.Get(), out_tex.Get(),
            [&]()
            {
                research_frame_trace::record_copy_resource(
                    env.context.Get(), frozen_depth_tex.Get(), live_dsv_tex.Get());
            },
            []() {});

        std::string meta, sentinel_after;
        const bool ok_files = await_phase(Phase::Terminal) &&
                              read_all_text(dir / L"manual-01" / L"event_00000001_meta.json", meta) &&
                              read_all_text(sentinel_path, sentinel_after);
        check("d3d_live_dsv_name_collision_rollback",
              ok_files &&
              sentinel_after == sentinel_data &&
              !std::filesystem::exists(dir / L"manual-01" / L"event_00000001_pre_selection_color_srv.raw") &&
              !std::filesystem::exists(dir / L"manual-01" / L"event_00000001_pre_selection_depth_srv.raw") &&
              !std::filesystem::exists(dir / L"manual-01" / L"event_00000001_pre_selection_motion_srv.raw") &&
              !std::filesystem::exists(dir / L"manual-01" / L"event_00000001_frame_trace.jsonl") &&
              meta.find("\"capture_status\": \"write_failed\"") != std::string::npos &&
              meta.find("\"status\": \"write_failed\"") != std::string::npos);
        shutdown();
        cleanup_dir(dir);
    }
}

void run_issue58_t4_t7_trace_tests(D3DEnv &env)
{
    using namespace research_frame_trace;
    configure(&test_ps_lookup, &test_vs_lookup, &test_cs_lookup, &test_epoch_fn);

    const UINT W = 16;
    const UINT H = 16;
    auto color_tex = make_tex2d(env.device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM,
                                D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    auto t4_tex = make_tex2d(env.device.Get(), W, H, DXGI_FORMAT_R8_TYPELESS,
                             D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
    auto t7_tex = make_tex2d(env.device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_TYPELESS,
                             D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
    auto other_tex = make_tex2d(env.device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM,
                                D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);

    D3D11_RENDER_TARGET_VIEW_DESC rtv4d {};
    rtv4d.Format = DXGI_FORMAT_R8_UNORM;
    rtv4d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    D3D11_SHADER_RESOURCE_VIEW_DESC srv4d {};
    srv4d.Format = DXGI_FORMAT_R8_UNORM;
    srv4d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv4d.Texture2D.MipLevels = 1;
    D3D11_UNORDERED_ACCESS_VIEW_DESC uav4d {};
    uav4d.Format = DXGI_FORMAT_R8_UNORM;
    uav4d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;

    D3D11_RENDER_TARGET_VIEW_DESC rtv7d {};
    rtv7d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtv7d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    D3D11_SHADER_RESOURCE_VIEW_DESC srv7d {};
    srv7d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv7d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv7d.Texture2D.MipLevels = 1;
    D3D11_UNORDERED_ACCESS_VIEW_DESC uav7d {};
    uav7d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uav7d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;

    ComPtr<ID3D11RenderTargetView> color_rtv, t4_rtv, t7_rtv, other_rtv;
    ComPtr<ID3D11ShaderResourceView> t4_srv, t7_srv, other_srv;
    ComPtr<ID3D11UnorderedAccessView> t4_uav, t7_uav, other_uav;
    const bool views_ok =
        SUCCEEDED(env.device->CreateRenderTargetView(color_tex.Get(), nullptr, color_rtv.GetAddressOf())) &&
        SUCCEEDED(env.device->CreateRenderTargetView(t4_tex.Get(), &rtv4d, t4_rtv.GetAddressOf())) &&
        SUCCEEDED(env.device->CreateRenderTargetView(t7_tex.Get(), &rtv7d, t7_rtv.GetAddressOf())) &&
        SUCCEEDED(env.device->CreateRenderTargetView(other_tex.Get(), nullptr, other_rtv.GetAddressOf())) &&
        SUCCEEDED(env.device->CreateShaderResourceView(t4_tex.Get(), &srv4d, t4_srv.GetAddressOf())) &&
        SUCCEEDED(env.device->CreateShaderResourceView(t7_tex.Get(), &srv7d, t7_srv.GetAddressOf())) &&
        SUCCEEDED(env.device->CreateShaderResourceView(other_tex.Get(), nullptr, other_srv.GetAddressOf())) &&
        SUCCEEDED(env.device->CreateUnorderedAccessView(t4_tex.Get(), &uav4d, t4_uav.GetAddressOf())) &&
        SUCCEEDED(env.device->CreateUnorderedAccessView(t7_tex.Get(), &uav7d, t7_uav.GetAddressOf())) &&
        SUCCEEDED(env.device->CreateUnorderedAccessView(other_tex.Get(), nullptr, other_uav.GetAddressOf()));
    check("issue58_trace_views_created", views_ok);
    if (!views_ok)
        return;

    check("issue58_trace_begin", begin_frame(env.context.Get(), GetCurrentThreadId(), W, H, 200, 1, 1, 1));

    auto unbind_all = [&]()
    {
        ID3D11ShaderResourceView *ns[8] = {};
        ID3D11UnorderedAccessView *nu[2] = {};
        ID3D11RenderTargetView *nr[2] = {};
        env.context->OMSetRenderTargets(2, nr, nullptr);
        env.context->PSSetShaderResources(0, 8, ns);
        env.context->CSSetShaderResources(0, 8, ns);
        env.context->CSSetUnorderedAccessViews(0, 2, nu, nullptr);
    };

    // seq=1: Draw 写 t4 + 读 t7
    unbind_all();
    ID3D11RenderTargetView *rtv_w4 = t4_rtv.Get();
    env.context->OMSetRenderTargets(1, &rtv_w4, nullptr);
    ID3D11ShaderResourceView *srv_r7 = t7_srv.Get();
    env.context->PSSetShaderResources(7, 1, &srv_r7);
    record_draw(env.context.Get(), EventApi::DrawIndexed, 3, 1, 0, 0, 0, 0, false);

    // seq=2: Draw 重定向到 OverlayRT，仅清 touches_color，不清 touches_transparency/touches_aux_t7
    unbind_all();
    ID3D11RenderTargetView *mrt_ct7[2] = { color_rtv.Get(), t7_rtv.Get() };
    env.context->OMSetRenderTargets(2, mrt_ct7, nullptr);
    ID3D11ShaderResourceView *srv_r4 = t4_srv.Get();
    env.context->PSSetShaderResources(4, 1, &srv_r4);
    record_draw(env.context.Get(), EventApi::DrawIndexed, 3, 1, 0, 0, 0, 0, true);

    // seq=3: Draw 反例（均不涉及 t4/t7；避免将同一资源同时绑为 RTV 与 SRV）
    unbind_all();
    ID3D11RenderTargetView *rtv_o = other_rtv.Get();
    env.context->OMSetRenderTargets(1, &rtv_o, nullptr);
    record_draw(env.context.Get(), EventApi::Draw, 3, 1, 0, 0, 0, 0, false);

    // seq=4: Dispatch 写 t7 + 读 t4
    unbind_all();
    ID3D11UnorderedAccessView *uav_w7 = t7_uav.Get();
    env.context->CSSetUnorderedAccessViews(0, 1, &uav_w7, nullptr);
    env.context->CSSetShaderResources(4, 1, &srv_r4);
    record_dispatch(env.context.Get(), EventApi::Dispatch, 1, 1, 1, 0);

    // seq=5: ClearRTV t4
    unbind_all();
    const float cc[4] = { 0, 0, 0, 1 };
    record_clear_rtv(env.context.Get(), t4_rtv.Get(), cc);

    // seq=6: CopyResource dst=t4, src=t7
    record_copy_resource(env.context.Get(), t4_tex.Get(), t7_tex.Get());

    // seq=7: CopyResource 反例
    record_copy_resource(env.context.Get(), other_tex.Get(), color_tex.Get());

    unbind_all();
    TraceCapture cap = finish_frame();
    TargetResources tgt {};
    tgt.color_id = reinterpret_cast<std::uint64_t>(color_tex.Get());
    tgt.transparency_id = reinterpret_cast<std::uint64_t>(t4_tex.Get());
    tgt.aux_t7_id = reinterpret_cast<std::uint64_t>(t7_tex.Get());
    tgt.display_w = W;
    tgt.display_h = H;

    TraceWriteSummary sum {};
    TraceWriteResult wr = TraceWriteResult::Ok;
    const std::string jsonl = serialize_to_string(cap, tgt, kMaxTraceJsonlBytes, sum, wr);
    auto extract_line = [&](const char *needle) -> std::string
    {
        const std::size_t hit = jsonl.find(needle);
        if (hit == std::string::npos)
            return {};
        const std::size_t start = jsonl.rfind('\n', hit);
        const std::size_t from = (start == std::string::npos) ? 0 : (start + 1);
        const std::size_t end = jsonl.find('\n', hit);
        return jsonl.substr(from, end == std::string::npos ? std::string::npos : (end - from));
    };

    const std::string hdr = extract_line("\"record_type\":\"header\"");
    const std::string e1 = extract_line("\"seq\":1,");
    const std::string e2 = extract_line("\"seq\":2,");
    const std::string e3 = extract_line("\"seq\":3,");
    const std::string e4 = extract_line("\"seq\":4,");
    const std::string e5 = extract_line("\"seq\":5,");
    const std::string e6 = extract_line("\"seq\":6,");
    const std::string e7 = extract_line("\"seq\":7,");
    const std::string want_t4 = "\"transparency_id\":\"" + hex_u64_test(tgt.transparency_id) + "\"";
    const std::string want_t7 = "\"aux_t7_id\":\"" + hex_u64_test(tgt.aux_t7_id) + "\"";

    check("issue58_trace_header_ids",
          wr == TraceWriteResult::Ok &&
          hdr.find(want_t4) != std::string::npos &&
          hdr.find(want_t7) != std::string::npos);
    check("issue58_trace_draw_flags",
          e1.find("\"touches_transparency\":true,\"touches_aux_t7\":false,\"reads_transparency\":false,\"reads_aux_t7\":true") != std::string::npos &&
          e2.find("\"touches_color\":false,") != std::string::npos &&
          e2.find("\"touches_transparency\":false,\"touches_aux_t7\":true,\"reads_transparency\":true,\"reads_aux_t7\":false") != std::string::npos &&
          e3.find("\"touches_transparency\":false,\"touches_aux_t7\":false,\"reads_transparency\":false,\"reads_aux_t7\":false") != std::string::npos);
    check("issue58_trace_dispatch_clear_copy_flags",
          e4.find("\"touches_transparency\":false,\"touches_aux_t7\":true,\"reads_transparency\":true,\"reads_aux_t7\":false") != std::string::npos &&
          e5.find("\"touches_transparency\":true,\"touches_aux_t7\":false,\"reads_transparency\":false,\"reads_aux_t7\":false") != std::string::npos &&
          e6.find("\"touches_transparency\":true,\"touches_aux_t7\":false,\"reads_transparency\":false,\"reads_aux_t7\":true") != std::string::npos &&
          e7.find("\"touches_transparency\":false,\"touches_aux_t7\":false,\"reads_transparency\":false,\"reads_aux_t7\":false") != std::string::npos);

    // 验证 submit_manual 在 post.transparency == nullptr 时从 pre 回退 transparency_id，且填入 aux_t7_id
    {
        using namespace research_capture;
        const auto dir = make_clean_dir(L"issue58_pre_fallback_trace");
        fixture::clock_ms(600);
        fixture::foreground(1);
        check("issue58_fallback_arm", configure_and_arm(manual_cfg(dir, true)) && trigger_manual());
        {
            DrawCapture f_draw(env.context.Get());
            (void)f_draw.claim(888, 1, 888);
            fixture::clock_ms(600);
            f_draw.after_upscale_submit(W, H, 99);
        }
        record_clear_rtv(env.context.Get(), t4_rtv.Get(), cc);
        record_copy_resource(env.context.Get(), t7_tex.Get(), color_tex.Get());
        fixture::clock_ms(700);
        {
            DrawCapture f1(env.context.Get());
            const bool claimed = f1.claim(888, 2, 888);
            check("issue58_fallback_claim", claimed);
            PreSelectionObservation pre {};
            pre.transparency_srv = t4_srv.Get();
            pre.transparency_srv_slot = 4;
            pre.aux_t7_srv = t7_srv.Get();
            pre.aux_t7_srv_slot = 7;
            pre.has_instance_key = true;
            pre.instance_key = 888;
            pre.has_render_generation = true;
            pre.render_generation = 2;
            pre.has_frame_index = true;
            pre.frame_index = 12;
            f1.pre(pre);
            PostSelectionObservation post {};
            post.transparency = nullptr;
            post.render_w = W;
            post.render_h = H;
            post.display_w = W;
            post.display_h = H;
            post.has_instance_key = true;
            post.instance_key = 888;
            post.has_render_generation = true;
            post.render_generation = 2;
            post.has_frame_index = true;
            post.frame_index = 12;
            f1.post(post, 888);
            fixture::clock_ms(720);
            f1.receipt(true);
        }
        env.context->Flush();
        for (int i = 0; i < 400 && phase() != Phase::Terminal; ++i)
        {
            DrawCapture poll(env.context.Get());
            Sleep(5);
        }
        std::string fjsonl;
        const bool j_ok = await_phase(Phase::Terminal) &&
                          read_all_text(dir / L"manual-01" / L"event_00000001_frame_trace.jsonl", fjsonl);
        check("issue58_fallback_header_uses_pre_t4_and_t7",
              j_ok &&
              fjsonl.find(want_t4) != std::string::npos &&
              fjsonl.find(want_t7) != std::string::npos &&
              fjsonl.find("\"touches_transparency\":true") != std::string::npos &&
              fjsonl.find("\"touches_aux_t7\":true") != std::string::npos);
        shutdown();
        cleanup_dir(dir);
    }
}

void run_bridge_wiring_guards()
{
    std::string src;
    const auto path = std::filesystem::path(__FILE__).parent_path() / L"Dx11FsrBridge.cpp";
    check("bridge_src_read", read_all_text(path, src));

    const auto disp = src.find("const bool ffx_dispatched = ffx::dispatch(sdk_in,");
    const auto if_disp = src.find("if (ffx_dispatched)", disp);
    const auto after_sub = src.find("rc_draw.after_upscale_submit(", if_disp);
    const auto after_line_start = (after_sub != std::string::npos) ? (src.rfind('\n', after_sub) + 1) : std::string::npos;
    std::string after_line = (after_line_start != std::string::npos && after_sub != std::string::npos)
        ? src.substr(after_line_start, after_sub - after_line_start) : std::string();
    const auto first_non_ws = after_line.find_first_not_of(" \t\r");
    const bool after_not_comment = first_non_ws == std::string::npos || after_line.compare(first_non_ws, 2, "//") != 0;
    const auto dlssg_if = src.find("#if defined(DX11FSRBRIDGE_ENABLE_NGX) && defined(DX11FSRBRIDGE_ENABLE_DLSSG)", if_disp);
    const auto di_typedef = src.find("using draw_instanced_fn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT, UINT, UINT);");
    const auto di_hook_sig = src.find("void STDMETHODCALLTYPE hooked_draw_instanced(");
    const auto di_hook_body = (di_hook_sig != std::string::npos) ? src.find("hooked_draw_indexed(", di_hook_sig) : std::string::npos;
    const std::string di_hook_slice = (di_hook_sig != std::string::npos && di_hook_body != std::string::npos)
        ? src.substr(di_hook_sig, di_hook_body - di_hook_sig) : std::string();
    check("trace_bridge_after_submit",
          disp != std::string::npos && if_disp != std::string::npos &&
          after_sub != std::string::npos && dlssg_if != std::string::npos &&
          after_sub > if_disp && after_sub < dlssg_if && after_not_comment &&
          di_typedef != std::string::npos &&
          di_hook_slice.find("UINT start_instance_location") != std::string::npos &&
          di_hook_slice.find("g_original_draw_instanced(context, vertex_count_per_instance, instance_count,") != std::string::npos &&
          di_hook_slice.find("start_vertex_location, start_instance_location);") != std::string::npos &&
          di_hook_slice.find("0, start_instance_location, 0, false);") != std::string::npos);

    check("bridge_7_slot_constants",
          src.find("k_context_base_methods + 32") != std::string::npos &&
          src.find("k_context_base_methods + 33") != std::string::npos &&
          src.find("k_context_base_methods + 35") != std::string::npos &&
          src.find("k_context_base_methods + 44") != std::string::npos &&
          src.find("k_context_base_methods + 45") != std::string::npos &&
          src.find("k_context_base_methods + 50") != std::string::npos &&
          src.find("k_context_base_methods + 51") != std::string::npos);

    check("bridge_outline_scratch_and_aba",
          src.find("trace_scratch") != std::string::npos &&
          src.find("g_outline_vs_keys.insert(key);") != std::string::npos &&
          src.find("g_outline_vs_keys.erase(key);") != std::string::npos);

    const auto di_pos = src.find("void STDMETHODCALLTYPE hooked_draw_indexed(");
    const auto d_pos = src.find("void STDMETHODCALLTYPE hooked_draw(", di_pos);
    const auto d_end = src.find("void STDMETHODCALLTYPE hooked_copy_resource(", d_pos);
    const auto di_skip = src.find("if (fb_family_skip_gate(context, index_count, true))", di_pos);
    const auto di_rec = src.find("research_frame_trace::record_draw(", di_skip);
    const auto di_redir = src.find("try_redirect_draw(", di_pos);
    const auto di_redir_rec = src.find("research_frame_trace::record_draw(", di_redir);
    const auto di_redir_true = (di_redir_rec != std::string::npos) ? src.find("0, 0, true);", di_redir_rec) : std::string::npos;
    const auto d_skip = src.find("if (fb_family_skip_gate(context, vertex_count, false))", d_pos);
    const auto d_rec = src.find("research_frame_trace::record_draw(", d_skip);
    const auto d_redir = src.find("try_redirect_draw(", d_pos);
    const auto d_redir_rec = src.find("research_frame_trace::record_draw(", d_redir);
    const auto d_redir_true = (d_redir_rec != std::string::npos) ? src.find("0, 0, 0, true);", d_redir_rec) : std::string::npos;
    const auto di_redir_endif = (di_redir_true != std::string::npos) ? src.find("#endif", di_redir_true) : std::string::npos;
    const auto d_redir_endif = (d_redir_true != std::string::npos) ? src.find("#endif", d_redir_true) : std::string::npos;
    const auto di_rec_endif = (di_rec != std::string::npos) ? src.find("#endif", di_rec) : std::string::npos;
    const auto d_rec_endif = (d_rec != std::string::npos) ? src.find("#endif", d_rec) : std::string::npos;
    check("bridge_draw_indexed_order",
          di_pos != std::string::npos && d_pos != std::string::npos && d_end != std::string::npos &&
          di_skip != std::string::npos && di_rec != std::string::npos &&
          di_rec > di_skip && di_rec < d_pos &&
          src.substr(di_skip, di_rec - di_skip).find("#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)") != std::string::npos &&
          di_rec_endif != std::string::npos && di_rec_endif < d_pos &&
          di_redir != std::string::npos && di_redir_rec != std::string::npos &&
          di_redir_true != std::string::npos && di_redir_true < di_skip &&
          src.substr(di_redir, di_redir_rec - di_redir).find("#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)") != std::string::npos &&
          di_redir_endif != std::string::npos && di_redir_endif < di_skip &&
          d_skip != std::string::npos && d_rec != std::string::npos &&
          d_rec > d_skip && d_rec < d_end &&
          src.substr(d_skip, d_rec - d_skip).find("#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)") != std::string::npos &&
          d_rec_endif != std::string::npos && d_rec_endif < d_end &&
          d_redir != std::string::npos && d_redir_rec != std::string::npos &&
          d_redir_true != std::string::npos && d_redir_true < d_skip &&
          src.substr(d_redir, d_redir_rec - d_redir).find("#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)") != std::string::npos &&
          d_redir_endif != std::string::npos && d_redir_endif < d_skip);
}

int run_detach_child()
{
    D3DEnv env;
    if (!create_hardware_device(env))
        return 2;
    // 放在 exe 旁而非 %TEMP%：低完整性工作区进程无法写入 MEDIUM IL 的 %TEMP%。
    const auto dir = exe_dir_path() / L"rc_ft_test_tmp" / L"detach_child";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    research_capture::fixture::clock_ms(100);
    research_capture::fixture::foreground(1);
    if (!research_capture::configure_and_arm(manual_cfg(dir, true)) || !trigger_manual())
        return 3;
    {
        research_capture::DrawCapture f_draw(env.context.Get());
        (void)f_draw.claim(999, 1, 999);
        f_draw.after_upscale_submit(8, 8, 9);
    }
    if (research_capture::phase() != research_capture::Phase::Tracing ||
        !research_frame_trace::is_recording())
        return 4;
    research_capture::detach_on_process_exit();
    if (!research_capture::fixture::permanently_stopped() ||
        !research_frame_trace::is_detached() ||
        research_frame_trace::is_recording())
        return 5;
    research_frame_trace::record_draw(
        env.context.Get(), research_frame_trace::EventApi::DrawIndexed, 3, 1, 0, 0, 0, 0, false);
    std::filesystem::remove_all(dir, ec);
    return 0;
}

int run_detach_child_depth()
{
    D3DEnv env;
    if (!create_hardware_device(env))
        return 2;
    const auto dir = exe_dir_path() / L"rc_ft_test_tmp" / L"detach_child_depth";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    research_capture::fixture::clock_ms(100);
    research_capture::fixture::foreground(1);
    if (!research_capture::configure_and_arm(manual_cfg(dir, true)) || !trigger_manual())
        return 3;
    auto live_dsv_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R32G8X24_TYPELESS,
                                   D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
    auto frozen_depth_tex = make_tex2d(env.device.Get(), 8, 8, DXGI_FORMAT_R32G8X24_TYPELESS,
                                       D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
    const ULONG base_live = get_ref_count(live_dsv_tex.Get());
    const ULONG base_frozen = get_ref_count(frozen_depth_tex.Get());
    {
        research_capture::DrawCapture f_draw(env.context.Get());
        (void)f_draw.claim(998, 1, 998);
        f_draw.after_upscale_submit(8, 8, 10);
    }
    if (research_capture::phase() != research_capture::Phase::Tracing ||
        !research_frame_trace::is_recording())
        return 4;
    research_frame_trace::record_copy_resource(
        env.context.Get(), frozen_depth_tex.Get(), live_dsv_tex.Get());
    if (get_ref_count(live_dsv_tex.Get()) != base_live + 1 ||
        get_ref_count(frozen_depth_tex.Get()) != base_frozen + 1)
        return 6;
    research_capture::detach_on_process_exit();
    if (!research_capture::fixture::permanently_stopped() ||
        !research_frame_trace::is_detached() ||
        research_frame_trace::is_recording())
        return 5;
    research_frame_trace::record_copy_resource(
        env.context.Get(), frozen_depth_tex.Get(), live_dsv_tex.Get());
    std::filesystem::remove_all(dir, ec);
    return 0;
}

void run_detach_subprocess_test()
{
    wchar_t exe[MAX_PATH] {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    auto run_child = [&](const wchar_t *flag, const char *check_name)
    {
        std::wstring cmd = std::wstring(L"\"") + exe + L"\" " + flag;
        STARTUPINFOW si {};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi {};
        const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
        if (!ok)
        {
            check(check_name, false);
            return;
        }
        const DWORD wait = WaitForSingleObject(pi.hProcess, 10000);
        DWORD code = 999;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        check(check_name, wait == WAIT_OBJECT_0 && code == 0,
              "exit=" + std::to_string(code));
    };
    run_child(L"--detach-child", "detach_subprocess_exit_zero");
    run_child(L"--detach-child-depth", "detach_subprocess_depth_copy_exit_zero");
}

} // namespace

void *operator new(std::size_t size)
{
    if (g_track_allocs.load(std::memory_order_relaxed))
        g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    void *p = std::malloc(size == 0 ? 1 : size);
    if (!p)
        throw std::bad_alloc();
    return p;
}

void operator delete(void *p) noexcept
{
    std::free(p);
}

void operator delete(void *p, std::size_t) noexcept
{
    std::free(p);
}

int main(int argc, char **argv)
{
    if (argc >= 2 && std::strcmp(argv[1], "--detach-child") == 0)
        return run_detach_child();
    if (argc >= 2 && std::strcmp(argv[1], "--detach-child-depth") == 0)
        return run_detach_child_depth();

    // 放在 exe 旁而非 %TEMP%：低完整性工作区进程无法写入 MEDIUM IL 的 %TEMP%。
    g_test_root = exe_dir_path() / L"rc_ft_test_tmp" /
                  (L"run_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(g_test_root, ec);
    std::filesystem::create_directories(g_test_root, ec);

    run_parse_tests();
    run_disarmed_and_wants_hooks_tests();
    run_bridge_wiring_guards();

    D3DEnv env, env2;
    const bool dev1 = create_hardware_device(env);
    const bool dev2 = create_hardware_device(env2);
    std::printf("adapter=%s debug_layer=%d\n", env.adapter_name.c_str(), env.debug_layer ? 1 : 0);
    check("hw_d3d11_devices_created", dev1 && dev2);
    check("hw_d3d11_debug_layer_enabled", env.debug_layer);
    if (dev1 && dev2)
    {
        run_d3d11_full_path_tests(env);
        run_two_frame_state_machine_tests(env, env2);
        run_live_dsv_depth_copy_tests(env);
        run_issue58_t4_t7_trace_tests(env);
        std::string first_msg;
        const int dbg_issues = count_debug_issues(env.info_queue.Get(), first_msg);
        check("d3d11_debug_layer_zero_issues", dbg_issues == 0, first_msg);
        std::string first_msg2;
        const int dbg_issues2 = count_debug_issues(env2.info_queue.Get(), first_msg2);
        check("d3d11_debug_layer_dev2_zero_issues", dbg_issues2 == 0, first_msg2);
    }

    run_detach_subprocess_test();

    std::filesystem::remove_all(g_test_root, ec);
    std::printf("=== checks=%d, failures=%d ===\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}

#else
int main() { return 0; }
#endif
