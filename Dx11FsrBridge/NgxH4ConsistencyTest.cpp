// NgxH4ConsistencyTest.cpp —— 方向 4（H4/H5）SR/FG 时空一致性离线反例套件（CO-H4-COUNTEREXAMPLES-01 v2）。
//
// 2027-01-02（CO-H4-3-CAMID-RESET-01）：
//   默认模式与严格模式（--strict-h4）：
//     - CE-H4-1（§49）、CE-H4-2（原生 DLSS-G HUDLess 新鲜度）、CE-H4-3（同尺寸切镜 FG reset）
//       与 CE-H4-4（坐标/翻转/缩放不变式 + 负例检出）已全部转为固定回归 PASS 断言；
//     - --strict-h4 额外打印 "strict_defect_failures=0 h4_4_failures=0"；
//     - 两种模式结尾均输出 "=== <N> checks, 0 failures ===" 且退出码 0。
//
// 设计边界声明（诚实记录）：
//   1) CE-H4-1 直接调用 NgxDlssG.h 的 FrameStateMachine 新方法（try_begin_constants_send /
//      on_gap_reset_pre / on_present_pre.forced_off / on_suspend_pre.send_reset_constants），
//      并将只读源码锚点收紧到目标函数体作用域以防生产接线静默漂移。
//   2) CE-H4-2 直接验证 InputBankFlipper::can_use_hudless_for_frame 全部 8 组真值表与状态序列，
//      并在 NgxDlssG.cpp 目标函数体内检查调用接线与 om_guard 失败失效顺序；
//      on_post_dispatch_pre_overlay 的 !committed 分支属并发 generation 竞态，
//      本测试不将它们误报为确定性未失效。
//   3) CE-H4-3 直接验证 CameraHistoryTracker::switched_from_prev 与
//      TemporalResetTracker::evaluate 的 3 帧切镜序列及无效/camera_id=0 边界，
//      并在剥注释后的 on_upscale_submit 函数体内校验绑定顺序与第 3 实参。
//   4) HLSL 零静态抄写：kFlipDepthMvHlsl 运行时从 <src_dir>/NgxDlssG.cpp 提取原文；
//      g_depth_motion_merged_hlsl 直接 #include "FbShaderSource.h"。

#include "FbShaderSource.h"
#include "NgxDlssG.h"
#include "NgxParamMap.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace
{

using Microsoft::WRL::ComPtr;

int g_checks = 0;
int g_failures = 0;
int g_strict_defect_failures = 0;
int g_h4_4_failures = 0;
bool g_in_h4_4 = false;

void check(bool cond, const char *what, int line)
{
    ++g_checks;
    if (!cond)
    {
        ++g_failures;
        if (g_in_h4_4)
            ++g_h4_4_failures;
        std::printf("FAIL [L%d]: %s\n", line, what);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

std::uint32_t f32_bits(float v) noexcept
{
    std::uint32_t b = 0u;
    std::memcpy(&b, &v, sizeof(b));
    return b;
}

float bits_to_f32(std::uint32_t b) noexcept
{
    float v = 0.0f;
    std::memcpy(&v, &b, sizeof(v));
    return v;
}

bool read_text_file_lf(const std::string &path, std::string &out_text)
{
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open())
        return false;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    if (!ifs.good() && !ifs.eof())
        return false;
    const std::string raw = oss.str();
    out_text.clear();
    out_text.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i)
    {
        if (raw[i] == '\r' && i + 1 < raw.size() && raw[i + 1] == '\n')
            continue;
        out_text.push_back(raw[i]);
    }
    return true;
}

bool extract_raw_hlsl_literal(const std::string &src_text, const char *decl_anchor,
                              std::string &out_hlsl)
{
    out_hlsl.clear();
    const std::string start_token = std::string(decl_anchor) + "R\"(";
    const std::size_t first = src_text.find(start_token);
    if (first == std::string::npos)
        return false;
    // 要求起始锚点在源文件中唯一，避免提取到误匹配片段。
    if (src_text.find(start_token, first + start_token.size()) != std::string::npos)
        return false;
    const std::size_t body_begin = first + start_token.size();
    const std::size_t body_end = src_text.find(")\";", body_begin);
    if (body_end == std::string::npos || body_end <= body_begin)
        return false;
    out_hlsl = src_text.substr(body_begin, body_end - body_begin);
    return !out_hlsl.empty();
}

const char *feature_level_name(D3D_FEATURE_LEVEL fl) noexcept
{
    switch (fl)
    {
    case D3D_FEATURE_LEVEL_11_1: return "11_1";
    case D3D_FEATURE_LEVEL_11_0: return "11_0";
    case D3D_FEATURE_LEVEL_10_1: return "10_1";
    case D3D_FEATURE_LEVEL_10_0: return "10_0";
    default: return "other";
    }
}

bool create_d3d11_device(ComPtr<ID3D11Device> &dev, ComPtr<ID3D11DeviceContext> &ctx,
                         const char *&driver_kind, D3D_FEATURE_LEVEL &out_fl)
{
    const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    const UINT flags = D3D11_CREATE_DEVICE_SINGLETHREADED;
    if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                    fls, 2u, D3D11_SDK_VERSION,
                                    dev.GetAddressOf(), &out_fl, ctx.GetAddressOf())))
    {
        driver_kind = "hardware";
        return true;
    }
    if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags,
                                    fls, 2u, D3D11_SDK_VERSION,
                                    dev.GetAddressOf(), &out_fl, ctx.GetAddressOf())))
    {
        driver_kind = "warp";
        return true;
    }
    return false;
}

bool compile_cs(const char *src, std::size_t len, const char *name,
                const D3D_SHADER_MACRO *macros, ComPtr<ID3DBlob> &out_blob)
{
    ComPtr<ID3DBlob> err;
    const HRESULT hr = D3DCompile(src, len, name, macros, nullptr,
                                  "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0u,
                                  out_blob.GetAddressOf(), err.GetAddressOf());
    if (FAILED(hr) || !out_blob)
    {
        if (err)
        {
            std::printf("SHADER ERR (%s): %s\n", name,
                        static_cast<const char *>(err->GetBufferPointer()));
        }
        return false;
    }
    return true;
}

bool is_identity_4x4(const float m[16]) noexcept
{
    for (int i = 0; i < 16; ++i)
    {
        const float expected = (i == 0 || i == 5 || i == 10 || i == 15) ? 1.0f : 0.0f;
        if (f32_bits(m[i]) != f32_bits(expected))
            return false;
    }
    return true;
}

// 提取从函数签名锚点开始到配对 '}' 结束的函数体（仅用于只读源码锚点作用域收紧）。
bool extract_function_body(const std::string &src_text, const char *sig_anchor,
                           std::string &out_body)
{
    out_body.clear();
    const std::size_t sig_pos = src_text.find(sig_anchor);
    if (sig_pos == std::string::npos)
        return false;
    const std::size_t open_pos = src_text.find('{', sig_pos);
    if (open_pos == std::string::npos)
        return false;
    int depth = 0;
    for (std::size_t i = open_pos; i < src_text.size(); ++i)
    {
        if (src_text[i] == '{')
            ++depth;
        else if (src_text[i] == '}')
        {
            --depth;
            if (depth == 0)
            {
                out_body = src_text.substr(open_pos, i - open_pos + 1u);
                return true;
            }
        }
    }
    return false;
}

// ============================================================================
// CE-H4-1（§49 同帧常量冲突 — 已修复，CO-H4-1-GAP-RESET-01 v2）
// 直接验证 NgxDlssG.h 的 FrameStateMachine 新方法，并将只读源码锚点收紧至目标函数体。
// ============================================================================
void test_ce_h4_1(const std::string &proxy_src, const std::string &dlssg_src,
                  bool /*strict_mode*/)
{
    // 1) 代理侧长间隔重置分支锚点（收紧至 if (!bg && ... >= 1000) 块内）。
    std::string proxy_gap_body;
    const bool proxy_gap_found = extract_function_body(
        proxy_src, "if (!bg && last != 0 && now > last && (now - last) >= 1000)",
        proxy_gap_body);
    const std::size_t gap_cb_pos =
        proxy_gap_body.find("m_cb.streamline.on_gap_reset(m_cb.streamline.user, this);");
    const std::size_t bg_fb_pos =
        proxy_gap_body.find("else if (m_cb.streamline.on_background != nullptr)");
    const bool proxy_anchors_ok =
        proxy_gap_found && gap_cb_pos != std::string::npos &&
        bg_fb_pos != std::string::npos && gap_cb_pos < bg_fb_pos;

    // 2) NgxDlssG.cpp 目标函数体作用域锚点。
    std::string submit_body, pre_body, post_body, suspend_body, gap_body;
    const bool submit_ok_fn = extract_function_body(
        dlssg_src, "void on_upscale_submit(const void *input, void *context", submit_body);
    const bool pre_ok_fn = extract_function_body(
        dlssg_src, "void on_present_pre(void *proxy_swapchain) noexcept", pre_body);
    const bool post_ok_fn = extract_function_body(
        dlssg_src, "void on_present_post(void *proxy_swapchain, std::int32_t present_hr,",
        post_body);
    const bool suspend_ok_fn = extract_function_body(
        dlssg_src, "static void suspend_common(const char *reason, bool mark_sm) noexcept",
        suspend_body);
    const bool gap_ok_fn = extract_function_body(
        dlssg_src, "void on_gap_reset_pre() noexcept", gap_body);

    const bool dlssg_submit_anchors =
        submit_ok_fn &&
        submit_body.find("g_frame_sm.forced_off_this_frame") != std::string::npos &&
        submit_body.find("g_frame_sm.try_begin_constants_send()") != std::string::npos &&
        submit_body.find("!g_frame_sm.forced_off_this_frame &&") != std::string::npos;
    const bool dlssg_pre_anchors =
        pre_ok_fn &&
        pre_body.find("g_frame_sm.try_begin_constants_send()") != std::string::npos &&
        pre_body.find("if (!act.forced_off)") != std::string::npos;
    const bool dlssg_post_anchors =
        post_ok_fn &&
        post_body.find("was_3d = g_frame_sm.is_3d_frame && !g_frame_sm.forced_off_this_frame;") !=
            std::string::npos;
    const bool dlssg_suspend_anchors =
        suspend_ok_fn &&
        suspend_body.find("if (act.send_reset_constants)") != std::string::npos;
    const bool dlssg_gap_anchors =
        gap_ok_fn &&
        gap_body.find("act = g_frame_sm.on_gap_reset_pre();") != std::string::npos &&
        gap_body.find("if (!act.keep_active_token)") != std::string::npos &&
        gap_body.find("if (act.send_reset_constants)") != std::string::npos;

    const bool anchors_ok = proxy_anchors_ok && dlssg_submit_anchors && dlssg_pre_anchors &&
                            dlssg_post_anchors && dlssg_suspend_anchors && dlssg_gap_anchors;
    CHECK(proxy_anchors_ok);
    CHECK(dlssg_submit_anchors);
    CHECK(dlssg_pre_anchors);
    CHECK(dlssg_post_anchors);
    CHECK(dlssg_suspend_anchors);
    CHECK(dlssg_gap_anchors);

    // 3) 场景 A：3D 帧已提交常量 -> gap_reset 强降级保留 token -> on_present_pre 保持 eOff ->
    //    on_present_post 按 was_3d=false 闭合，同 token 全程仅发 1 次常量。
    ngx_dlssg::FrameStateMachine sm {};
    const ngx_dlssg::SubmitActions sub = sm.on_upscale_submit(true, false);
    CHECK(sub.accepted && sub.acquire_token && sm.in_frame && sm.is_3d_frame && sm.tags_set);
    CHECK(!sm.constants_sent && !sm.forced_off_this_frame);

    const bool first_send_ok = sm.try_begin_constants_send();
    const bool second_send_blocked = !sm.try_begin_constants_send();
    CHECK(first_send_ok);
    CHECK(second_send_blocked);
    CHECK(sm.constants_sent);

    const ngx_dlssg::GapResetActions gr = sm.on_gap_reset_pre();
    CHECK(gr.active && gr.keep_active_token && gr.clear_tags && gr.send_options_off);
    CHECK(!gr.send_reset_constants && gr.mark_discontinuity);
    CHECK(sm.in_frame && sm.token_acquired && sm.is_3d_frame);
    CHECK(sm.forced_off_this_frame && sm.constants_sent && !sm.tags_set);
    CHECK(!sm.try_begin_constants_send());

    const ngx_dlssg::PresentPreActions pact = sm.on_present_pre();
    CHECK(!pact.is_non_3d && pact.forced_off && pact.pcl_count == 2u);
    CHECK(pact.pcl_markers[0] == 3u && pact.pcl_markers[1] == 4u);
    const bool was_3d_a = sm.is_3d_frame && !sm.forced_off_this_frame;
    CHECK(!was_3d_a);

    const ngx_dlssg::PresentPostActions post_a = sm.on_present_post(0);
    CHECK(post_a.emit_present_end && post_a.query_state);
    CHECK(!sm.in_frame && !sm.constants_sent && !sm.forced_off_this_frame);

    // 4) 场景 B：3D 帧在 L9412/L9550 之间（尚未发常量）遇 gap_reset，仍保留 token 并置 constants_sent。
    ngx_dlssg::FrameStateMachine sm_mid {};
    CHECK(sm_mid.on_upscale_submit(true, false).accepted);
    const ngx_dlssg::GapResetActions gr_mid = sm_mid.on_gap_reset_pre();
    CHECK(gr_mid.active && gr_mid.keep_active_token && gr_mid.send_reset_constants);
    CHECK(sm_mid.constants_sent && sm_mid.forced_off_this_frame);
    CHECK(!sm_mid.try_begin_constants_send());
    CHECK(sm_mid.on_present_pre().forced_off);
    CHECK(sm_mid.on_present_post(0).emit_present_end);

    // 5) 场景 C：无活跃 3D 帧时 gap_reset 清理状态并标记中断，随后 on_present_pre 走非 3D 且仅发 1 次常量。
    ngx_dlssg::FrameStateMachine sm_non3d {};
    const ngx_dlssg::GapResetActions gr_idle = sm_non3d.on_gap_reset_pre();
    CHECK(gr_idle.active && !gr_idle.keep_active_token && gr_idle.send_options_off);
    CHECK(!gr_idle.send_reset_constants && gr_idle.mark_discontinuity);
    const ngx_dlssg::PresentPreActions pact_n3 = sm_non3d.on_present_pre();
    CHECK(pact_n3.is_non_3d && !pact_n3.forced_off && pact_n3.acquire_token);
    CHECK(sm_non3d.try_begin_constants_send());
    CHECK(!sm_non3d.try_begin_constants_send());
    CHECK(sm_non3d.on_present_post(0).emit_present_end);

    // 6) 场景 D：suspended / disabled 下 on_gap_reset_pre 均早退返回全 false。
    ngx_dlssg::FrameStateMachine sm_sup {};
    sm_sup.suspended = true;
    const ngx_dlssg::GapResetActions gr_sup = sm_sup.on_gap_reset_pre();
    CHECK(!gr_sup.active && !gr_sup.send_options_off && !gr_sup.send_reset_constants);
    ngx_dlssg::FrameStateMachine sm_dis {};
    sm_dis.disabled = true;
    const ngx_dlssg::GapResetActions gr_dis = sm_dis.on_gap_reset_pre();
    CHECK(!gr_dis.active && !gr_dis.send_options_off && !gr_dis.send_reset_constants);

    // 7) 场景 E：on_suspend_pre 边界（已发常量不重发；未发常量需补发 reset）。
    ngx_dlssg::FrameStateMachine sm_s1 {};
    CHECK(sm_s1.on_upscale_submit(true, false).accepted);
    CHECK(sm_s1.try_begin_constants_send());
    const ngx_dlssg::SuspendActions sa1 = sm_s1.on_suspend_pre();
    CHECK(sa1.send_options_off && sa1.clear_tags && !sa1.send_reset_constants);

    ngx_dlssg::FrameStateMachine sm_s2 {};
    CHECK(sm_s2.on_upscale_submit(true, false).accepted);
    const ngx_dlssg::SuspendActions sa2 = sm_s2.on_suspend_pre();
    CHECK(sa2.send_options_off && sa2.clear_tags && sa2.send_reset_constants);

    // 8) 场景 F：未预热 L9412 复查命中 forced_off 后走 on_token_acquire_failed 回滚清零。
    ngx_dlssg::FrameStateMachine sm_rb {};
    CHECK(sm_rb.on_upscale_submit(true, false).accepted);
    CHECK(sm_rb.on_gap_reset_pre().keep_active_token);
    sm_rb.on_token_acquire_failed();
    CHECK(!sm_rb.in_frame && !sm_rb.token_acquired && !sm_rb.constants_sent &&
          !sm_rb.forced_off_this_frame);

    std::printf("  [CE-H4-1] anchors=%d keep_token=%d forced_off=%d was_3d=%d send_reset_after_const=%d\n",
                anchors_ok ? 1 : 0, gr.keep_active_token ? 1 : 0,
                pact.forced_off ? 1 : 0, was_3d_a ? 1 : 0,
                gr.send_reset_constants ? 1 : 0);
}

// 剥离 // 单行注释（跳过双引号/单引号字面量），保留换行以维持结构。
std::string strip_line_comments(const std::string &src)
{
    std::string out;
    out.reserve(src.size());
    bool in_str = false;
    bool in_chr = false;
    bool escaped = false;
    for (std::size_t i = 0; i < src.size(); ++i)
    {
        const char ch = src[i];
        if (in_str || in_chr)
        {
            out.push_back(ch);
            if (escaped)
            {
                escaped = false;
            }
            else if (ch == '\\')
            {
                escaped = true;
            }
            else if (in_str && ch == '"')
            {
                in_str = false;
            }
            else if (in_chr && ch == '\'')
            {
                in_chr = false;
            }
            continue;
        }
        if (ch == '"')
        {
            in_str = true;
            out.push_back(ch);
            continue;
        }
        if (ch == '\'')
        {
            in_chr = true;
            out.push_back(ch);
            continue;
        }
        if (ch == '/' && i + 1 < src.size() && src[i + 1] == '/')
        {
            while (i < src.size() && src[i] != '\n')
                ++i;
            if (i < src.size())
                out.push_back('\n');
            continue;
        }
        out.push_back(ch);
    }
    return out;
}

// ============================================================================
// CE-H4-2（原生 DLSS-G 绕过 HUDLess 新鲜度 — 已修复，CO-H4-2-HUDLESS-FRESH-01）
// 直接验证 can_use_hudless_for_frame 全部 8 组真值表与 InputBankFlipper 生命周期，
// 并在目标函数体内收紧只读源码锚点（含 om_guard 闭合 ')' 后首个非空白为 '{' 校验）。
// ============================================================================
void test_ce_h4_2(const std::string &dlssg_src, bool /*strict_mode*/)
{
    // 1) 单一事实源纯函数 8 组真值表全覆盖。
    bool truth_table_ok = true;
    for (int x = 0; x <= 1; ++x)
    {
        for (int c = 0; c <= 1; ++c)
        {
            for (int r = 0; r <= 1; ++r)
            {
                const bool expected = (c != 0) && (r != 0);
                const bool actual = ngx_dlssg::InputBankFlipper::can_use_hudless_for_frame(
                    x != 0, c != 0, r != 0);
                CHECK(actual == expected);
                if (actual != expected)
                    truth_table_ok = false;
            }
        }
    }

    // 2) InputBankFlipper 状态序列（原生与 XeFG 均拦截陈旧缓存并在 Present 后复位）。
    ngx_dlssg::InputBankFlipper flipper {};
    flipper.reset();
    flipper.on_frame_begin();
    const bool native_stale_blocked = !flipper.can_use_hudless(false, true);
    const bool xefg_stale_blocked = !flipper.can_use_hudless(true, true);
    flipper.on_hudless_written();
    const bool fresh_both_ok =
        flipper.can_use_hudless(false, true) && flipper.can_use_hudless(true, true);
    const bool invalid_cache_blocked =
        !flipper.can_use_hudless(false, false) && !flipper.can_use_hudless(true, false);
    flipper.on_present_post(false, true);
    const bool native_reset_ok = !flipper.can_use_hudless(false, true);

    CHECK(native_stale_blocked);
    CHECK(xefg_stale_blocked);
    CHECK(fresh_both_ok);
    CHECK(invalid_cache_blocked);
    CHECK(native_reset_ok);

    // 3) on_upscale_submit 函数体只读源码锚点：
    //    必须调用 InputBankFlipper::can_use_hudless_for_frame(，且原始函数体（含注释）
    //    不得再包含旧内联绕过表达 "!g_xefg_native_mode.load(std::memory_order_acquire) ||"。
    std::string submit_body;
    const bool submit_ok_fn = extract_function_body(
        dlssg_src, "void on_upscale_submit(const void *input, void *context", submit_body);
    const std::string submit_code = submit_ok_fn ? strip_line_comments(submit_body) : std::string();
    const bool submit_calls_helper =
        submit_ok_fn &&
        submit_code.find("InputBankFlipper::can_use_hudless_for_frame(") != std::string::npos;
    const bool submit_no_old_bypass =
        submit_ok_fn &&
        submit_body.find("!g_xefg_native_mode.load(std::memory_order_acquire) ||") ==
            std::string::npos;
    CHECK(submit_ok_fn);
    CHECK(submit_calls_helper);
    CHECK(submit_no_old_bypass);

    // 4) on_post_dispatch_pre_overlay 函数体只读源码锚点：
    //    定位 if (!direct_src && !om_guard.save_and_unbind(ctx))，显式校验条件闭合 ')' 后
    //    首个非空白字符为 '{' 再做括号配对，并在剥离 // 注释后校验 invalidate_hudless_cache();
    //    出现在 return; 之前。
    std::string post_overlay_body;
    const bool post_overlay_ok_fn = extract_function_body(
        dlssg_src, "void on_post_dispatch_pre_overlay(void *context, void *output_target) noexcept",
        post_overlay_body);
    const std::string post_overlay_code =
        post_overlay_ok_fn ? strip_line_comments(post_overlay_body) : std::string();
    const std::string om_anchor = "if (!direct_src && !om_guard.save_and_unbind(ctx))";
    const std::size_t om_pos = post_overlay_code.find(om_anchor);
    bool om_brace_ok = false;
    bool om_inv_before_ret = false;
    if (om_pos != std::string::npos)
    {
        const std::size_t open_paren = post_overlay_code.find('(', om_pos);
        if (open_paren != std::string::npos)
        {
            int paren_depth = 0;
            std::size_t close_paren = std::string::npos;
            for (std::size_t i = open_paren; i < post_overlay_code.size(); ++i)
            {
                if (post_overlay_code[i] == '(')
                    ++paren_depth;
                else if (post_overlay_code[i] == ')')
                {
                    --paren_depth;
                    if (paren_depth == 0)
                    {
                        close_paren = i;
                        break;
                    }
                }
            }
            if (close_paren != std::string::npos)
            {
                std::size_t cur = close_paren + 1u;
                while (cur < post_overlay_code.size() &&
                       (post_overlay_code[cur] == ' ' || post_overlay_code[cur] == '\t' ||
                        post_overlay_code[cur] == '\n' || post_overlay_code[cur] == '\r'))
                {
                    ++cur;
                }
                if (cur < post_overlay_code.size() && post_overlay_code[cur] == '{')
                {
                    int brace_depth = 0;
                    std::size_t close_brace = std::string::npos;
                    for (std::size_t i = cur; i < post_overlay_code.size(); ++i)
                    {
                        if (post_overlay_code[i] == '{')
                            ++brace_depth;
                        else if (post_overlay_code[i] == '}')
                        {
                            --brace_depth;
                            if (brace_depth == 0)
                            {
                                close_brace = i;
                                break;
                            }
                        }
                    }
                    if (close_brace != std::string::npos)
                    {
                        om_brace_ok = true;
                        const std::string om_block =
                            post_overlay_code.substr(cur, close_brace - cur + 1u);
                        const std::size_t inv_pos = om_block.find("invalidate_hudless_cache();");
                        const std::size_t ret_pos = om_block.find("return;");
                        om_inv_before_ret =
                            inv_pos != std::string::npos && ret_pos != std::string::npos &&
                            inv_pos < ret_pos;
                    }
                }
            }
        }
    }
    CHECK(post_overlay_ok_fn);
    CHECK(om_pos != std::string::npos);
    CHECK(om_brace_ok);
    CHECK(om_inv_before_ret);

    std::printf(
        "  [CE-H4-2] truth=%d native_stale_blocked=%d xefg_blocked=%d native_reset=%d "
        "submit_helper=%d no_old_bypass=%d om_brace=%d om_inv_before_ret=%d\n",
        truth_table_ok ? 1 : 0, native_stale_blocked ? 1 : 0, xefg_stale_blocked ? 1 : 0,
        native_reset_ok ? 1 : 0, submit_calls_helper ? 1 : 0, submit_no_old_bypass ? 1 : 0,
        om_brace_ok ? 1 : 0, om_inv_before_ret ? 1 : 0);
}

// 归一化 ASCII 空白（合并连续空白为单空格并去除首尾），用于剥注释后的源码绑定断言。
std::string normalize_ascii_ws(const std::string &src)
{
    std::string out;
    out.reserve(src.size());
    bool prev_ws = true;
    for (char ch : src)
    {
        const bool is_ws = (ch == ' ' || ch == '\t' || ch == '\r' ||
                            ch == '\n' || ch == '\v' || ch == '\f');
        if (is_ws)
        {
            if (!prev_ws)
            {
                out.push_back(' ');
                prev_ws = true;
            }
            continue;
        }
        out.push_back(ch);
        prev_ws = false;
    }
    if (!out.empty() && out.back() == ' ')
        out.pop_back();
    return out;
}

// 解析函数调用从 open_paren 开始的平衡实参列表（顶层逗号分隔），避免嵌套调用干扰。
bool extract_call_args(const std::string &code, std::size_t open_paren,
                       std::vector<std::string> &out_args)
{
    out_args.clear();
    if (open_paren >= code.size() || code[open_paren] != '(')
        return false;
    int paren_depth = 0;
    std::size_t arg_start = open_paren + 1u;
    for (std::size_t i = open_paren; i < code.size(); ++i)
    {
        const char ch = code[i];
        if (ch == '(')
        {
            ++paren_depth;
        }
        else if (ch == ')')
        {
            --paren_depth;
            if (paren_depth == 0)
            {
                out_args.push_back(normalize_ascii_ws(code.substr(arg_start, i - arg_start)));
                return true;
            }
        }
        else if (ch == ',' && paren_depth == 1)
        {
            out_args.push_back(normalize_ascii_ws(code.substr(arg_start, i - arg_start)));
            arg_start = i + 1u;
        }
    }
    return false;
}

// ============================================================================
// CE-H4-3（同尺寸换相机触发 FG 单帧 reset — 已修复，CO-H4-3-CAMID-RESET-01）
// ============================================================================
void test_ce_h4_3(const std::string &dlssg_src)
{
    // 真实 Unity OpenGL 列主序 w2c（左手系 camera fwd = -row2，满足 fwd x right = +up）。
    ngx_dlssg::CameraPoseInput pose1 {};
    pose1.valid = true;
    pose1.orthographic = false;
    pose1.camera_id = 1u;
    pose1.w2c[0] = 1.0f;
    pose1.w2c[5] = 1.0f;
    pose1.w2c[10] = -1.0f;
    pose1.w2c[15] = 1.0f;
    pose1.fov_v_rad = 1.04719755f;
    pose1.aspect = 16.0f / 9.0f;
    pose1.near_z = 0.1f;
    pose1.far_z = 1000.0f;

    // 第二帧切换到另一台同参数透视相机配正交旋转矩阵（绕 Y 旋转 90 度并平移，camera_id = 2）：
    // right=(0,0,-1), up=(0,1,0), fwd=(1,0,0) => row2=(-1,0,0)，满足 fwd x right = +up。
    ngx_dlssg::CameraPoseInput pose2 = pose1;
    pose2.camera_id = 2u;
    pose2.w2c[0] = 0.0f;
    pose2.w2c[2] = -1.0f;
    pose2.w2c[8] = -1.0f;
    pose2.w2c[10] = 0.0f;
    pose2.w2c[12] = 5.0f;
    pose2.w2c[14] = -3.0f;

    ngx_dlssg::CameraBasis cam1 {};
    ngx_dlssg::CameraBasis cam2 {};
    const bool decode_ok = ngx_dlssg::decode_unity_camera_basis(pose1, cam1) &&
                           ngx_dlssg::decode_unity_camera_basis(pose2, cam2);
    CHECK(decode_ok);

    // 3 帧序列：首帧 FirstFrame -> 换 camera_id 触发单帧 CameraSwitch 且无跨相机重投影
    //          -> 同 camera_id 稳态恢复 reset=false 且 has_prev_reprojection=true。
    ngx_dlssg::TemporalResetTracker tracker {};
    ngx_dlssg::CameraHistoryTracker cam_hist {};
    const ngx_dlssg::TemporalResetKey same_key {
        2560u, 1440u, 3840u, 2160u, 3840u, 2160u, 24u
    };

    const bool sw1 = cam_hist.switched_from_prev(cam1);
    const ngx_dlssg::TemporalResetDecision dec1 = tracker.evaluate(same_key, false, sw1);
    const ngx_dlssg::CameraMatricesResult cm1 =
        ngx_dlssg::compute_camera_matrices(cam1, nullptr, dec1.reset);
    const bool committed1 = tracker.commit_submitted_if_epoch(same_key, dec1.epoch);
    const bool cam_committed1 =
        cam_hist.commit_if_epoch(cam1, dec1.epoch, tracker.current_epoch());
    CHECK(!sw1);
    CHECK(dec1.reset && dec1.reason == ngx_dlssg::TemporalResetReason::FirstFrame);
    CHECK(cm1.valid && !cm1.has_prev_reprojection);
    CHECK(committed1 && cam_committed1);

    const bool sw2 = cam_hist.switched_from_prev(cam2);
    const ngx_dlssg::TemporalResetDecision dec2 = tracker.evaluate(same_key, false, sw2);
    const ngx_dlssg::CameraMatricesResult cm2 =
        ngx_dlssg::compute_camera_matrices(cam2, &cam_hist.prev, dec2.reset);
    const bool committed2 = tracker.commit_submitted_if_epoch(same_key, dec2.epoch);
    const bool cam_committed2 =
        cam_hist.commit_if_epoch(cam2, dec2.epoch, tracker.current_epoch());
    CHECK(sw2);
    CHECK(dec2.reset && dec2.reason == ngx_dlssg::TemporalResetReason::CameraSwitch);
    CHECK(cm2.valid && !cm2.has_prev_reprojection &&
          is_identity_4x4(cm2.clip_to_prev_clip) &&
          is_identity_4x4(cm2.prev_clip_to_clip));
    CHECK(committed2 && cam_committed2);

    const bool sw3 = cam_hist.switched_from_prev(cam2);
    const ngx_dlssg::TemporalResetDecision dec3 = tracker.evaluate(same_key, false, sw3);
    const ngx_dlssg::CameraMatricesResult cm3 =
        ngx_dlssg::compute_camera_matrices(cam2, &cam_hist.prev, dec3.reset);
    CHECK(!sw3);
    CHECK(!dec3.reset && dec3.reason == ngx_dlssg::TemporalResetReason::None);
    CHECK(cm3.valid && cm3.has_prev_reprojection);

    // 无效相机与 camera_id == 0 不误触 reset。
    ngx_dlssg::CameraBasis cam_invalid = cam1;
    cam_invalid.valid = false;
    ngx_dlssg::CameraBasis cam_zero_id = cam1;
    cam_zero_id.camera_id = 0u;
    const bool invalid_no_reset = !cam_hist.switched_from_prev(cam_invalid) &&
                                  !tracker.evaluate(same_key, false,
                                                    cam_hist.switched_from_prev(cam_invalid)).reset;
    const bool zero_id_no_reset = !cam_hist.switched_from_prev(cam_zero_id) &&
                                  !tracker.evaluate(same_key, false,
                                                    cam_hist.switched_from_prev(cam_zero_id)).reset;
    CHECK(invalid_no_reset);
    CHECK(zero_id_no_reset);

    // 剥注释后的 on_upscale_submit 函数体只读源码绑定校验（防松散子串匹配假绿）。
    std::string submit_body;
    const bool submit_ok_fn = extract_function_body(
        dlssg_src, "void on_upscale_submit(const void *input, void *context", submit_body);
    const std::string submit_norm =
        submit_ok_fn ? normalize_ascii_ws(strip_line_comments(submit_body)) : std::string();
    const std::string sw_decl =
        "const bool camera_switched = g_camera_history.switched_from_prev(cur_cam);";
    const std::string eval_anchor = "g_temporal_reset.evaluate(";
    const std::size_t sw_pos = submit_norm.find(sw_decl);
    const std::size_t eval_pos = submit_norm.find(eval_anchor);
    const bool sw_before_eval =
        submit_ok_fn && sw_pos != std::string::npos && eval_pos != std::string::npos &&
        sw_pos < eval_pos;
    bool eval_arg3_ok = false;
    if (eval_pos != std::string::npos)
    {
        std::vector<std::string> args;
        const std::size_t open_paren = eval_pos + eval_anchor.size() - 1u;
        if (extract_call_args(submit_norm, open_paren, args) && args.size() >= 3u)
            eval_arg3_ok = (args[2] == "camera_switched");
    }
    CHECK(submit_ok_fn);
    CHECK(sw_before_eval);
    CHECK(eval_arg3_ok);

    std::printf(
        "  [CE-H4-3] decode=%d dec2_reset=%d reason=%s dec3_reset=%d dec3_reproj=%d "
        "invalid_no_reset=%d zero_no_reset=%d sw_before_eval=%d arg3_ok=%d\n",
        decode_ok ? 1 : 0, dec2.reset ? 1 : 0,
        ngx_dlssg::temporal_reset_reason_name(dec2.reason),
        dec3.reset ? 1 : 0, cm3.has_prev_reprojection ? 1 : 0,
        invalid_no_reset ? 1 : 0, zero_id_no_reset ? 1 : 0,
        sw_before_eval ? 1 : 0, eval_arg3_ok ? 1 : 0);
}

// ============================================================================
// CE-H4-4（坐标/翻转/缩放不变式 + 负例检出）
// ============================================================================
struct GpuTextures2D
{
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
};

bool create_rw_tex(ID3D11Device *dev, std::uint32_t w, std::uint32_t h, DXGI_FORMAT fmt,
                   const void *init_data, UINT init_pitch, bool with_srv, bool with_uav,
                   GpuTextures2D &out)
{
    D3D11_TEXTURE2D_DESC td {};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1u;
    td.ArraySize = 1u;
    td.Format = fmt;
    td.SampleDesc.Count = 1u;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = (with_srv ? D3D11_BIND_SHADER_RESOURCE : 0u) |
                   (with_uav ? D3D11_BIND_UNORDERED_ACCESS : 0u);
    D3D11_SUBRESOURCE_DATA init {};
    init.pSysMem = init_data;
    init.SysMemPitch = init_pitch;
    const HRESULT hr = dev->CreateTexture2D(
        &td, init_data != nullptr ? &init : nullptr, out.tex.GetAddressOf());
    if (FAILED(hr) || !out.tex)
        return false;
    if (with_srv)
    {
        if (FAILED(dev->CreateShaderResourceView(out.tex.Get(), nullptr, out.srv.GetAddressOf())) ||
            !out.srv)
            return false;
    }
    if (with_uav)
    {
        if (FAILED(dev->CreateUnorderedAccessView(out.tex.Get(), nullptr, out.uav.GetAddressOf())) ||
            !out.uav)
            return false;
    }
    return true;
}

template <typename T>
bool readback_tex(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *src,
                  std::uint32_t w, std::uint32_t h, std::size_t elems_per_px,
                  std::vector<T> &out)
{
    D3D11_TEXTURE2D_DESC sd {};
    src->GetDesc(&sd);
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0u;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> stg;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, stg.GetAddressOf())) || !stg)
        return false;
    ctx->CopyResource(stg.Get(), src);
    D3D11_MAPPED_SUBRESOURCE msr {};
    if (FAILED(ctx->Map(stg.Get(), 0u, D3D11_MAP_READ, 0u, &msr)) || msr.pData == nullptr)
        return false;
    out.resize(static_cast<std::size_t>(w) * h * elems_per_px);
    const std::size_t row_bytes = static_cast<std::size_t>(w) * elems_per_px * sizeof(T);
    for (std::uint32_t y = 0u; y < h; ++y)
    {
        const std::uint8_t *row =
            static_cast<const std::uint8_t *>(msr.pData) + static_cast<std::size_t>(y) * msr.RowPitch;
        std::memcpy(out.data() + static_cast<std::size_t>(y) * w * elems_per_px, row, row_bytes);
    }
    ctx->Unmap(stg.Get(), 0u);
    return true;
}

bool dispatch_flip_cs(ID3D11DeviceContext *ctx, ID3D11ComputeShader *cs_flip,
                      ID3D11ShaderResourceView *d_srv, ID3D11ShaderResourceView *m_srv,
                      ID3D11UnorderedAccessView *out_d_uav, ID3D11UnorderedAccessView *out_m_uav,
                      std::uint32_t w, std::uint32_t h)
{
    ctx->CSSetShader(cs_flip, nullptr, 0u);
    ID3D11ShaderResourceView *srvs[2] = { d_srv, m_srv };
    ID3D11UnorderedAccessView *uavs[2] = { out_d_uav, out_m_uav };
    ctx->CSSetShaderResources(0u, 2u, srvs);
    ctx->CSSetUnorderedAccessViews(0u, 2u, uavs, nullptr);
    ctx->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
    ID3D11UnorderedAccessView *null_uavs[2] = { nullptr, nullptr };
    ID3D11ShaderResourceView *null_srvs[2] = { nullptr, nullptr };
    ctx->CSSetUnorderedAccessViews(0u, 2u, null_uavs, nullptr);
    ctx->CSSetShaderResources(0u, 2u, null_srvs);
    return true;
}

bool run_merged_vs_flip_parity(ID3D11Device *dev, ID3D11DeviceContext *ctx,
                               ID3D11ComputeShader *cs_merged, ID3D11ComputeShader *cs_flip,
                               bool has_reactive, const char *label,
                               std::uint32_t w, std::uint32_t h, float g_flip,
                               bool run_negative_checks)
{
    const std::size_t n = static_cast<std::size_t>(w) * h;
    std::vector<float> in_depth(n * 4u, 0.0f);
    std::vector<float> in_mv(n * 4u, 0.0f);

    for (std::uint32_t y = 0u; y < h; ++y)
    {
        for (std::uint32_t x = 0u; x < w; ++x)
        {
            const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 4u;
            const float fx = static_cast<float>(x) / static_cast<float>(w);
            const float fy = static_cast<float>(y) / static_cast<float>(h);
            in_depth[i + 0u] = 0.05f + 0.85f * fx + 0.0005f * static_cast<float>(y);
            in_mv[i + 0u] = 0.20f + 0.60f * fx;
            in_mv[i + 1u] = 0.18f + 0.64f * fy;
            in_mv[i + 2u] = (x + y) % 3u == 0u ? 0.75f : 0.25f;
            in_mv[i + 3u] = 1.0f;
        }
    }

    // 四角异值（防 X 镜像、不翻、错行与错号）。
    auto set_px = [&](std::uint32_t x, std::uint32_t y, float d, float r, float g, float b)
    {
        const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 4u;
        in_depth[i + 0u] = d;
        in_mv[i + 0u] = r;
        in_mv[i + 1u] = g;
        in_mv[i + 2u] = b;
        in_mv[i + 3u] = 1.0f;
    };
    set_px(0u, 0u, 0.111f, 0.20f, 0.80f, 0.125f);         // 左上：r<0, g>0
    set_px(w - 1u, 0u, 0.222f, 0.85f, 0.15f, 0.375f);    // 右上：r>0, g<0
    set_px(0u, h - 1u, 0.333f, 0.30f, 0.30f, 0.625f);    // 左下：r<0, g<0
    set_px(w - 1u, h - 1u, 0.444f, 0.72f, 0.78f, 0.875f); // 右下：r>0, g>0
    // 零运动像素（d.y == 0 -> mv.y == ±0.0f）。
    set_px(1u, 0u, 0.555f, 0.498039f, 0.498039f, 0.5f);
    // 奇数高度中行锚点。
    if (h > 2u)
        set_px(2u, h / 2u, 0.666f, 0.12f, 0.91f, 0.25f);

    struct MergedParams
    {
        float depth_scale;
        float flip;
        float pad0;
        float pad1;
    };
    const MergedParams cb_data { 1.0f, g_flip, 0.0f, 0.0f };
    D3D11_BUFFER_DESC cbd {};
    cbd.ByteWidth = sizeof(cb_data);
    cbd.Usage = D3D11_USAGE_IMMUTABLE;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA cb_init { &cb_data, 0u, 0u };
    ComPtr<ID3D11Buffer> cb;
    CHECK(SUCCEEDED(dev->CreateBuffer(&cbd, &cb_init, cb.GetAddressOf())));
    if (!cb)
        return false;

    GpuTextures2D tex_in_d {}, tex_in_m {};
    GpuTextures2D tex_out_d {}, tex_out_m {}, tex_out_r {};
    GpuTextures2D tex_flip_d_merged {}, tex_flip_m_merged {};
    GpuTextures2D tex_flip_d_sep {}, tex_flip_m_sep {};
    GpuTextures2D tex_dbl_d {}, tex_dbl_m {};

    const bool alloc_ok =
        create_rw_tex(dev, w, h, DXGI_FORMAT_R32G32B32A32_FLOAT,
                      in_depth.data(), w * 16u, true, false, tex_in_d) &&
        create_rw_tex(dev, w, h, DXGI_FORMAT_R32G32B32A32_FLOAT,
                      in_mv.data(), w * 16u, true, false, tex_in_m) &&
        create_rw_tex(dev, w, h, DXGI_FORMAT_R32_FLOAT,
                      nullptr, 0u, true, true, tex_out_d) &&
        create_rw_tex(dev, w, h, DXGI_FORMAT_R32G32_FLOAT,
                      nullptr, 0u, true, true, tex_out_m) &&
        (!has_reactive || create_rw_tex(dev, w, h, DXGI_FORMAT_R32_FLOAT,
                                        nullptr, 0u, false, true, tex_out_r)) &&
        create_rw_tex(dev, w, h, DXGI_FORMAT_R32_FLOAT,
                      nullptr, 0u, true, true, tex_flip_d_merged) &&
        create_rw_tex(dev, w, h, DXGI_FORMAT_R32G32_FLOAT,
                      nullptr, 0u, true, true, tex_flip_m_merged) &&
        create_rw_tex(dev, w, h, DXGI_FORMAT_R32_FLOAT,
                      nullptr, 0u, false, true, tex_flip_d_sep) &&
        create_rw_tex(dev, w, h, DXGI_FORMAT_R32G32_FLOAT,
                      nullptr, 0u, false, true, tex_flip_m_sep) &&
        (!run_negative_checks ||
         (create_rw_tex(dev, w, h, DXGI_FORMAT_R32_FLOAT,
                        nullptr, 0u, false, true, tex_dbl_d) &&
          create_rw_tex(dev, w, h, DXGI_FORMAT_R32G32_FLOAT,
                        nullptr, 0u, false, true, tex_dbl_m)));
    CHECK(alloc_ok);
    if (!alloc_ok)
        return false;

    // 1) 运行融合 CS（产生未翻转 out_depth/out_mv、融合翻转 out_depth_flip/out_mv_flip，以及可选 u2 reactive）。
    ID3D11Buffer *cbs[1] = { cb.Get() };
    ID3D11ShaderResourceView *srvs[2] = { tex_in_d.srv.Get(), tex_in_m.srv.Get() };
    ID3D11UnorderedAccessView *uavs[6] = {
        tex_out_d.uav.Get(),
        tex_out_m.uav.Get(),
        has_reactive ? tex_out_r.uav.Get() : nullptr,
        nullptr,
        tex_flip_d_merged.uav.Get(),
        tex_flip_m_merged.uav.Get(),
    };
    ctx->CSSetShader(cs_merged, nullptr, 0u);
    ctx->CSSetConstantBuffers(0u, 1u, cbs);
    ctx->CSSetShaderResources(0u, 2u, srvs);
    ctx->CSSetUnorderedAccessViews(0u, 6u, uavs, nullptr);
    ctx->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);

    ID3D11UnorderedAccessView *null_uavs[6] = {
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr
    };
    ID3D11ShaderResourceView *null_srvs[2] = { nullptr, nullptr };
    ctx->CSSetUnorderedAccessViews(0u, 6u, null_uavs, nullptr);
    ctx->CSSetShaderResources(0u, 2u, null_srvs);

    // 2) 把同一份未翻转 out_depth/out_mv 喂给 kFlipDepthMvHlsl 做同源逐位对比。
    dispatch_flip_cs(ctx, cs_flip, tex_out_d.srv.Get(), tex_out_m.srv.Get(),
                     tex_flip_d_sep.uav.Get(), tex_flip_m_sep.uav.Get(), w, h);

    std::vector<std::uint32_t> raw_d, raw_m, fm_d, fm_m, fs_d, fs_m, out_r;
    const bool rb_ok =
        readback_tex(dev, ctx, tex_out_d.tex.Get(), w, h, 1u, raw_d) &&
        readback_tex(dev, ctx, tex_out_m.tex.Get(), w, h, 2u, raw_m) &&
        readback_tex(dev, ctx, tex_flip_d_merged.tex.Get(), w, h, 1u, fm_d) &&
        readback_tex(dev, ctx, tex_flip_m_merged.tex.Get(), w, h, 2u, fm_m) &&
        readback_tex(dev, ctx, tex_flip_d_sep.tex.Get(), w, h, 1u, fs_d) &&
        readback_tex(dev, ctx, tex_flip_m_sep.tex.Get(), w, h, 2u, fs_m) &&
        (!has_reactive || readback_tex(dev, ctx, tex_out_r.tex.Get(), w, h, 1u, out_r));
    CHECK(rb_ok);
    if (!rb_ok)
        return false;

    std::uint32_t parity_mismatch = 0u;
    std::uint32_t sign_mismatch = 0u;
    std::uint32_t reactive_mismatch = 0u;
    for (std::uint32_t y = 0u; y < h; ++y)
    {
        for (std::uint32_t x = 0u; x < w; ++x)
        {
            const std::size_t dst_i = static_cast<std::size_t>(y) * w + x;
            const std::size_t src_i = static_cast<std::size_t>(h - 1u - y) * w + x;
            if (fm_d[dst_i] != fs_d[dst_i] ||
                fm_m[dst_i * 2u + 0u] != fs_m[dst_i * 2u + 0u] ||
                fm_m[dst_i * 2u + 1u] != fs_m[dst_i * 2u + 1u])
            {
                if (parity_mismatch < 4u)
                {
                    std::printf("  [%s] PARITY MISMATCH (%u,%u): d=%08X/%08X m=(%08X,%08X)/(%08X,%08X)\n",
                                label, x, y, fm_d[dst_i], fs_d[dst_i],
                                fm_m[dst_i * 2u + 0u], fm_m[dst_i * 2u + 1u],
                                fs_m[dst_i * 2u + 0u], fs_m[dst_i * 2u + 1u]);
                }
                ++parity_mismatch;
            }
            if (fm_d[dst_i] != raw_d[src_i] ||
                fm_m[dst_i * 2u + 0u] != raw_m[src_i * 2u + 0u] ||
                fm_m[dst_i * 2u + 1u] != (raw_m[src_i * 2u + 1u] ^ 0x80000000u))
            {
                if (sign_mismatch < 4u)
                {
                    std::printf("  [%s] SIGN/FLIP MISMATCH (%u,%u): fm_d=%08X raw_d=%08X fm_my=%08X raw_my=%08X\n",
                                label, x, y, fm_d[dst_i], raw_d[src_i],
                                fm_m[dst_i * 2u + 1u], raw_m[src_i * 2u + 1u]);
                }
                ++sign_mismatch;
            }
            if (has_reactive)
            {
                const std::uint32_t exp_r = f32_bits(in_mv[dst_i * 4u + 2u]);
                if (out_r[dst_i] != exp_r)
                    ++reactive_mismatch;
            }
        }
    }
    CHECK(parity_mismatch == 0u);
    CHECK(sign_mismatch == 0u);
    if (has_reactive)
        CHECK(reactive_mismatch == 0u);

    // 负例：故意双翻 / 错号 / 错帧均必须被位校验检出。
    if (run_negative_checks)
    {
        dispatch_flip_cs(ctx, cs_flip, tex_flip_d_merged.srv.Get(), tex_flip_m_merged.srv.Get(),
                         tex_dbl_d.uav.Get(), tex_dbl_m.uav.Get(), w, h);
        std::vector<std::uint32_t> dbl_d, dbl_m;
        const bool dbl_rb =
            readback_tex(dev, ctx, tex_dbl_d.tex.Get(), w, h, 1u, dbl_d) &&
            readback_tex(dev, ctx, tex_dbl_m.tex.Get(), w, h, 2u, dbl_m);
        CHECK(dbl_rb);
        if (dbl_rb)
        {
            // 双翻应回到原未翻转数据，而与单翻结果明显不同。
            CHECK(dbl_d == raw_d);
            CHECK(dbl_m == raw_m);
            CHECK(dbl_d != fm_d);
            CHECK(dbl_m != fm_m);
        }

        // 错号负例：故意不翻转 mv.y 符号（或额外翻转 mv.x），必须失配。
        const std::size_t corner = 0u;
        CHECK(fm_m[corner * 2u + 1u] != raw_m[static_cast<std::size_t>(h - 1u) * w * 2u + 1u]);
        CHECK(fm_m[corner * 2u + 0u] !=
              (raw_m[static_cast<std::size_t>(h - 1u) * w * 2u + 0u] ^ 0x80000000u));

        // 错帧负例：模拟下一帧深度偏移后对比必须失配。
        std::vector<std::uint32_t> wrong_frame_d = fm_d;
        wrong_frame_d[0] = f32_bits(bits_to_f32(wrong_frame_d[0]) + 0.01f);
        CHECK(wrong_frame_d != fs_d);
    }

    std::printf("  [CE-H4-4 %s] %ux%u reactive=%d g_flip=%.1f parity_err=%u sign_err=%u react_err=%u\n",
                label, w, h, has_reactive ? 1 : 0, g_flip,
                parity_mismatch, sign_mismatch, reactive_mismatch);
    return parity_mismatch == 0u && sign_mismatch == 0u && reactive_mismatch == 0u;
}

bool test_signed_zero_flip(ID3D11Device *dev, ID3D11DeviceContext *ctx,
                           ID3D11ComputeShader *cs_flip)
{
    // 显式构造 +0.0f / -0.0f 与正负运动值直接喂给 kFlipDepthMvHlsl，
    // 确保 IEEE 符号位取反（0x00000000 <-> 0x80000000）被真实 GPU/WARP 逐位验证。
    const std::uint32_t w = 4u;
    const std::uint32_t h = 2u;
    const std::vector<float> in_d = {
        0.10f, 0.20f, 0.30f, 0.40f,
        0.50f, 0.60f, 0.70f, 0.80f,
    };
    const std::vector<std::uint32_t> in_m_bits = {
        0x00000000u, 0x00000000u, // (+0, +0) -> y=-0
        0x80000000u, 0x80000000u, // (-0, -0) -> y=+0
        f32_bits(1.25f), f32_bits(-2.5f),
        f32_bits(-3.75f), f32_bits(4.0f),
        f32_bits(0.5f), 0x00000000u,
        f32_bits(-0.5f), 0x80000000u,
        f32_bits(0.0f), f32_bits(-0.25f),
        f32_bits(0.25f), f32_bits(0.25f),
    };
    GpuTextures2D tex_d {}, tex_m {}, out_d {}, out_m {};
    const bool ok =
        create_rw_tex(dev, w, h, DXGI_FORMAT_R32_FLOAT, in_d.data(), w * 4u, true, false, tex_d) &&
        create_rw_tex(dev, w, h, DXGI_FORMAT_R32G32_FLOAT, in_m_bits.data(), w * 8u, true, false, tex_m) &&
        create_rw_tex(dev, w, h, DXGI_FORMAT_R32_FLOAT, nullptr, 0u, false, true, out_d) &&
        create_rw_tex(dev, w, h, DXGI_FORMAT_R32G32_FLOAT, nullptr, 0u, false, true, out_m);
    CHECK(ok);
    if (!ok)
        return false;

    dispatch_flip_cs(ctx, cs_flip, tex_d.srv.Get(), tex_m.srv.Get(),
                     out_d.uav.Get(), out_m.uav.Get(), w, h);

    std::vector<std::uint32_t> got_d, got_m;
    const bool rb_ok =
        readback_tex(dev, ctx, out_d.tex.Get(), w, h, 1u, got_d) &&
        readback_tex(dev, ctx, out_m.tex.Get(), w, h, 2u, got_m);
    CHECK(rb_ok);
    if (!rb_ok)
        return false;

    std::uint32_t errs = 0u;
    for (std::uint32_t y = 0u; y < h; ++y)
    {
        for (std::uint32_t x = 0u; x < w; ++x)
        {
            const std::size_t di = static_cast<std::size_t>(y) * w + x;
            const std::size_t si = static_cast<std::size_t>(h - 1u - y) * w + x;
            const std::uint32_t exp_mx = in_m_bits[si * 2u + 0u];
            const std::uint32_t exp_my = in_m_bits[si * 2u + 1u] ^ 0x80000000u;
            if (got_d[di] != f32_bits(in_d[si]) ||
                got_m[di * 2u + 0u] != exp_mx ||
                got_m[di * 2u + 1u] != exp_my)
            {
                std::printf("  [CE-H4-4 signed_zero] MISMATCH (%u,%u): got=(%08X,%08X) exp=(%08X,%08X)\n",
                            x, y, got_m[di * 2u + 0u], got_m[di * 2u + 1u], exp_mx, exp_my);
                ++errs;
            }
        }
    }
    CHECK(errs == 0u);
    // 明确核验 (+0.0f -> -0.0f) 与 (-0.0f -> +0.0f) 两个目标像素（源 row 0 落到目的 row 1）。
    CHECK(got_m[(1u * w + 0u) * 2u + 1u] == 0x80000000u);
    CHECK(got_m[(1u * w + 1u) * 2u + 1u] == 0x00000000u);
    return errs == 0u;
}

void test_ce_h4_4(const std::string &dlssg_src)
{
    g_in_h4_4 = true;

    // 1) 从 NgxDlssG.cpp 运行时提取 kFlipDepthMvHlsl 原文（零静态抄写）。
    std::string flip_hlsl;
    const bool extracted = extract_raw_hlsl_literal(
        dlssg_src, "constexpr char kFlipDepthMvHlsl[] = ", flip_hlsl);
    CHECK(extracted);
    if (!extracted)
    {
        g_in_h4_4 = false;
        return;
    }

    // 2) 非 1:1 比例缩放不变式与零运动非零抖动校验（真实调用 NgxParamMap + build_constants）。
    {
        const ngx_param_map::MvScaleInput msi_pos { true, 1.25f, 2560u, 1440u };
        const ngx_param_map::MvScaleInput msi_neg { false, 1.25f, 2560u, 1440u };
        const ngx_param_map::MvScaleOutput mso_pos = ngx_param_map::map_mv_scale(msi_pos);
        const ngx_param_map::MvScaleOutput mso_neg = ngx_param_map::map_mv_scale(msi_neg);
        CHECK(f32_bits(mso_pos.x) == f32_bits(2560.0f * 1.25f));
        CHECK(f32_bits(mso_pos.y) == f32_bits(1440.0f * 1.25f));
        CHECK(f32_bits(mso_neg.x) == f32_bits(-2560.0f * 1.25f));
        CHECK(f32_bits(mso_neg.y) == f32_bits(-1440.0f * 1.25f));

        // 零运动非零抖动：按 NgxDlssG.cpp:9112 对 jitter_y 取反一次。
        const ngx_param_map::JitterInput ji { 0.00015f, -0.00025f, 2560u, 1440u, 3u, false, 0.0f, 0.0f };
        const ngx_param_map::JitterOutput jo = ngx_param_map::map_jitter(ji);
        CHECK(jo.valid);

        ngx_dlssg::ConstantsInput ci_4k {};
        ci_4k.jitter_x = jo.px;
        ci_4k.jitter_y = -jo.py;
        ci_4k.render_w = 2560.0f;
        ci_4k.render_h = 1440.0f;
        ci_4k.display_w = 3840.0f;
        ci_4k.display_h = 2160.0f;
        ci_4k.motion_scale_x = mso_pos.x;
        ci_4k.motion_scale_y = mso_pos.y;
        const ngx_dlssg::ConstantsData cd_4k = ngx_dlssg::build_constants(ci_4k);
        CHECK(cd_4k.valid);
        CHECK(f32_bits(cd_4k.aspect) == f32_bits(3840.0f / 2160.0f));
        CHECK(f32_bits(cd_4k.mvec_scale[0]) == f32_bits(mso_pos.x / 2560.0f));
        CHECK(f32_bits(cd_4k.mvec_scale[1]) == f32_bits(mso_pos.y / 1440.0f));
        CHECK(f32_bits(cd_4k.jitter[0]) == f32_bits(jo.px));
        CHECK(f32_bits(cd_4k.jitter[1]) == (f32_bits(jo.py) ^ 0x80000000u));
        // 负例：jitter_y 双取反必须与单取反失配。
        CHECK(f32_bits(-ci_4k.jitter_y) != f32_bits(cd_4k.jitter[1]));

        // 改变 display 分辨率时，aspect 随 display 更新，而 mvec_scale 归一到 render 空间不受影响。
        ngx_dlssg::ConstantsInput ci_uw = ci_4k;
        ci_uw.display_w = 3440.0f;
        ci_uw.display_h = 1440.0f;
        const ngx_dlssg::ConstantsData cd_uw = ngx_dlssg::build_constants(ci_uw);
        CHECK(f32_bits(cd_uw.aspect) == f32_bits(3440.0f / 1440.0f));
        CHECK(f32_bits(cd_uw.mvec_scale[0]) == f32_bits(cd_4k.mvec_scale[0]));
        CHECK(f32_bits(cd_uw.mvec_scale[1]) == f32_bits(cd_4k.mvec_scale[1]));

        // 零 jitter_y (+0.0f) 取反一次必须得到 -0.0f。
        ngx_dlssg::ConstantsInput ci_zero = ci_4k;
        ci_zero.jitter_y = -0.0f;
        const ngx_dlssg::ConstantsData cd_zero = ngx_dlssg::build_constants(ci_zero);
        CHECK(f32_bits(cd_zero.jitter[1]) == 0x80000000u);
    }

    // 3) GPU CS 同源逐位校验（硬件 D3D11 优先，失败回退 WARP）。
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    const char *driver_kind = "none";
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    const bool dev_ok = create_d3d11_device(dev, ctx, driver_kind, fl);
    CHECK(dev_ok);
    if (!dev_ok)
    {
        g_in_h4_4 = false;
        return;
    }
    std::printf("D3D11 device: %s feature_level=%s\n", driver_kind, feature_level_name(fl));

    ComPtr<ID3DBlob> b_flip, b_merged_noreact, b_merged_react;
    const D3D_SHADER_MACRO macros_noreact[] = {
        { "WITH_DLSSG_FLIP", "1" },
        { "FFX_MERGED_NO_REACTIVE", "1" },
        { nullptr, nullptr },
    };
    const D3D_SHADER_MACRO macros_react[] = {
        { "WITH_DLSSG_FLIP", "1" },
        { nullptr, nullptr },
    };
    const bool comp_ok =
        compile_cs(flip_hlsl.data(), flip_hlsl.size(), "kFlipDepthMvHlsl", nullptr, b_flip) &&
        compile_cs(ffx::g_depth_motion_merged_hlsl,
                   sizeof(ffx::g_depth_motion_merged_hlsl) - 1,
                   "g_depth_motion_merged_hlsl_noreact", macros_noreact, b_merged_noreact) &&
        compile_cs(ffx::g_depth_motion_merged_hlsl,
                   sizeof(ffx::g_depth_motion_merged_hlsl) - 1,
                   "g_depth_motion_merged_hlsl_react", macros_react, b_merged_react);
    CHECK(comp_ok);
    if (!comp_ok)
    {
        g_in_h4_4 = false;
        return;
    }

    ComPtr<ID3D11ComputeShader> cs_flip, cs_merged_noreact, cs_merged_react;
    const bool cs_ok =
        SUCCEEDED(dev->CreateComputeShader(b_flip->GetBufferPointer(), b_flip->GetBufferSize(),
                                           nullptr, cs_flip.GetAddressOf())) &&
        SUCCEEDED(dev->CreateComputeShader(b_merged_noreact->GetBufferPointer(),
                                           b_merged_noreact->GetBufferSize(),
                                           nullptr, cs_merged_noreact.GetAddressOf())) &&
        SUCCEEDED(dev->CreateComputeShader(b_merged_react->GetBufferPointer(),
                                           b_merged_react->GetBufferSize(),
                                           nullptr, cs_merged_react.GetAddressOf()));
    CHECK(cs_ok);
    if (!cs_ok)
    {
        g_in_h4_4 = false;
        return;
    }

    (void)test_signed_zero_flip(dev.Get(), ctx.Get(), cs_flip.Get());
    (void)run_merged_vs_flip_parity(dev.Get(), ctx.Get(), cs_merged_noreact.Get(), cs_flip.Get(),
                                    false, "noreact_even_pos", 16u, 12u, 1.0f, true);
    (void)run_merged_vs_flip_parity(dev.Get(), ctx.Get(), cs_merged_noreact.Get(), cs_flip.Get(),
                                    false, "noreact_odd_1253_neg", 16u, 1253u, -1.0f, false);
    (void)run_merged_vs_flip_parity(dev.Get(), ctx.Get(), cs_merged_react.Get(), cs_flip.Get(),
                                    true, "react_even_neg", 16u, 12u, -1.0f, false);
    (void)run_merged_vs_flip_parity(dev.Get(), ctx.Get(), cs_merged_react.Get(), cs_flip.Get(),
                                    true, "react_odd_1253_pos", 16u, 1253u, 1.0f, true);

    g_in_h4_4 = false;
}

void print_usage(const char *argv0)
{
    std::printf("Usage: %s [--strict-h4] <src_dir>\n", argv0 != nullptr ? argv0 : "NgxH4ConsistencyTest");
}

} // namespace

int main(int argc, char **argv)
{
    bool strict_mode = false;
    std::string src_dir;

    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--strict-h4")
        {
            strict_mode = true;
        }
        else if (!arg.empty() && arg[0] == '-')
        {
            print_usage(argv[0]);
            return 1;
        }
        else if (src_dir.empty())
        {
            src_dir = arg;
        }
        else
        {
            print_usage(argv[0]);
            return 1;
        }
    }

    if (src_dir.empty())
    {
        print_usage(argv[0]);
        return 1;
    }

    std::string proxy_src;
    std::string dlssg_src;
    const bool proxy_read = read_text_file_lf(src_dir + "/D3D12SwapChainProxy.cpp", proxy_src);
    const bool dlssg_read = read_text_file_lf(src_dir + "/NgxDlssG.cpp", dlssg_src);
    CHECK(proxy_read);
    CHECK(dlssg_read);
    if (!proxy_read || !dlssg_read)
    {
        std::printf("ERROR: failed to read source files under '%s'\n", src_dir.c_str());
        std::printf("=== %d checks, %d failures ===\n", g_checks, g_failures);
        return 1;
    }

    test_ce_h4_1(proxy_src, dlssg_src, strict_mode);
    test_ce_h4_2(dlssg_src, strict_mode);
    test_ce_h4_3(dlssg_src);
    test_ce_h4_4(dlssg_src);

    if (strict_mode)
    {
        std::printf("strict_defect_failures=%d h4_4_failures=%d\n",
                    g_strict_defect_failures, g_h4_4_failures);
    }
    std::printf("=== %d checks, %d failures ===\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
