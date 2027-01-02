// NgxH4ConsistencyTest.cpp —— 方向 4（H4/H5）SR/FG 时空一致性离线反例套件（CO-H4-COUNTEREXAMPLES-01 v2）。
//
// 2027-01-02（CO-H4-COUNTEREXAMPLES-01 v2）：
//   默认模式：NgxH4ConsistencyTest <src_dir>
//     - CE-H4-4（坐标/翻转/缩放不变式 + 负例检出）全部 PASS；
//     - CE-H4-1/2/3 精确复现当前基线缺陷并打印 [BASELINE_DEFECT] CE-H4-x reproduced；
//     - 结尾输出 "=== <N> checks, 0 failures ===" 且退出码 0。
//   严格模式：NgxH4ConsistencyTest --strict-h4 <src_dir>
//     - CE-H4-1/2/3 各收敛为单一聚合失败项并打印 [STRICT_FAIL] CE-H4-x；
//     - 打印 "strict_defect_failures=<n> h4_4_failures=<m>"（未修基线应为 3 与 0）；
//     - 结尾输出 "=== <N> checks, 3 failures ===" 且退出码非 0。
//
// 设计边界声明（诚实记录）：
//   1) CE-H4-1 是基于 D3D12SwapChainProxy.cpp / NgxDlssG.cpp 当前控制流的可执行时序规格复现
//      （非生产胶水函数直测），附只读源码锚点校验防止与真实源码静默漂移；
//      未来 L2-Maint 修复 H4-1 时必须将对应决策抽入 NgxDlssG.h 纯逻辑层并改接本测试，
//      禁止仅改 Mock 宣布转绿。
//   2) CE-H4-2 直接调用 NgxDlssG.h 的 InputBankFlipper，同时附只读源码锚点核对
//      NgxDlssG.cpp:9079-9080 内联新鲜度表达式与 L10114-10115 om_guard 早退现状；
//      NgxDlssG.cpp:9961-9965 与 10101-10102（!committed）属并发 generation 竞态，
//      本测试不将它们误报为确定性未失效。
//   3) HLSL 零静态抄写：kFlipDepthMvHlsl 运行时从 <src_dir>/NgxDlssG.cpp 提取原文；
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

void check_strict_defect(bool strict_mode, const char *id, bool defect_reproduced,
                         bool evidence_ok)
{
    if (!evidence_ok)
    {
        ++g_checks;
        ++g_failures;
        std::printf("FAIL [%s]: baseline evidence/anchor check failed\n", id);
        return;
    }

    if (strict_mode)
    {
        ++g_checks;
        if (defect_reproduced)
        {
            ++g_failures;
            ++g_strict_defect_failures;
            std::printf("[STRICT_FAIL] %s\n", id);
        }
        else
        {
            std::printf("[STRICT_PASS] %s\n", id);
        }
        return;
    }

    ++g_checks;
    if (defect_reproduced)
    {
        std::printf("[BASELINE_DEFECT] %s reproduced\n", id);
    }
    else
    {
        ++g_failures;
        std::printf("FAIL [%s]: expected baseline defect was not reproduced\n", id);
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

// ============================================================================
// CE-H4-1（§49 同帧常量冲突）
// 边界声明：本用例为基于 D3D12SwapChainProxy.cpp / NgxDlssG.cpp 当前控制流的
// 可执行时序规格复现（非生产胶水函数直测）；未来 L2-Maint 修复 H4-1 时必须将
// 对应决策抽入 NgxDlssG.h 纯逻辑层并改接本测试，禁止仅改 Mock 宣布转绿。
// ============================================================================
void test_ce_h4_1(const std::string &proxy_src, const std::string &dlssg_src,
                  bool strict_mode)
{
    // 只读源码锚点校验：防止 Mock 与真实源码静默漂移。
    const std::size_t gap_pos = proxy_src.find("streamline_gap_reset");
    const bool proxy_anchors_ok =
        gap_pos != std::string::npos &&
        proxy_src.find("if (!bg && last != 0 && now > last && (now - last) >= 1000)") !=
            std::string::npos &&
        proxy_src.find("m_cb.streamline.on_background(m_cb.streamline.user, this, true);") !=
            std::string::npos &&
        proxy_src.find("m_cb.streamline.on_background(m_cb.streamline.user, this, false);") !=
            std::string::npos;

    const std::size_t suspend_pos =
        dlssg_src.find("static void suspend_common(const char *reason, bool mark_sm) noexcept");
    const bool dlssg_suspend_ok =
        suspend_pos != std::string::npos &&
        dlssg_src.find("const bool prev_suspended = g_frame_sm.suspended;", suspend_pos) !=
            std::string::npos &&
        dlssg_src.find("act = g_frame_sm.on_suspend_pre();", suspend_pos) !=
            std::string::npos &&
        dlssg_src.find("g_frame_sm.suspended = prev_suspended;", suspend_pos) !=
            std::string::npos &&
        dlssg_src.find("if (act.send_options_off)\n        best_effort_options_off();",
                       suspend_pos) != std::string::npos &&
        dlssg_src.find("suspend_common(\"background\", false);", suspend_pos) !=
            std::string::npos;

    const bool dlssg_submit_present_ok =
        dlssg_src.find("sc.motionVectorsDilated = dilated_ok ? sl::Boolean::eTrue : sl::Boolean::eFalse;") !=
            std::string::npos &&
        dlssg_src.find("act = g_frame_sm.on_present_pre();") != std::string::npos &&
        dlssg_src.find("se_sl_set_constants(g_core.set_constants, &sc, ft, &vp);") !=
            std::string::npos;

    struct ConstCall
    {
        std::uint64_t token = 0u;
        bool reset = false;
        bool dilated = false;
        bool identity_cam = false;
    };

    ngx_dlssg::FrameStateMachine sm {};
    std::uint64_t next_token = 1u;
    std::uint64_t cur_token = 0u;
    std::uint32_t options_off_calls = 0u;
    std::vector<ConstCall> calls;

    // 1) 3D 帧 on_upscale_submit：分配 ft1 并提交真实常量（reset=false, dilated=true）。
    const ngx_dlssg::SubmitActions sub = sm.on_upscale_submit(true, false);
    const bool submit_ok = sub.accepted && sub.acquire_token && sub.send_constants &&
                           sub.set_tags && sm.tags_set && sm.in_frame && !sm.present_pre_done;
    cur_token = next_token++;
    const std::uint64_t ft1 = cur_token;

    ngx_dlssg::ConstantsInput ci_3d {};
    ci_3d.jitter_x = 0.25f;
    ci_3d.jitter_y = -0.125f;
    ci_3d.render_w = 2560.0f;
    ci_3d.render_h = 1440.0f;
    ci_3d.display_w = 3840.0f;
    ci_3d.display_h = 2160.0f;
    ci_3d.motion_scale_x = 2560.0f;
    ci_3d.motion_scale_y = 1440.0f;
    ci_3d.reset = false;
    ci_3d.motion_vectors_dilated = true;
    const ngx_dlssg::ConstantsData cd_3d = ngx_dlssg::build_constants(ci_3d);
    calls.push_back({ ft1, cd_3d.reset, cd_3d.motion_vectors_dilated,
                      is_identity_4x4(cd_3d.camera_view_to_clip) });

    // 2) streamline_gap_reset -> set_background_suspended(true) -> suspend_common("background", false)。
    //    保存并恢复 suspended，清空 tags_set / in_frame / present_pre_done，
    //    仍持局部变量 ft1 写单位阵 + reset=true，并调 best_effort_options_off()。
    const bool prev_suspended = sm.suspended;
    const ngx_dlssg::SuspendActions sact = sm.on_suspend_pre();
    sm.suspended = prev_suspended;
    const std::uint64_t ft_suspend = cur_token;
    cur_token = 0u;
    const bool suspend_state_ok = !sm.suspended && !sm.tags_set && !sm.in_frame &&
                                  !sm.present_pre_done && ft_suspend == ft1;

    if (ft_suspend != 0u)
    {
        ngx_dlssg::ConstantsInput ci_sup {};
        ci_sup.reset = true;
        ci_sup.render_w = 3840.0f;
        ci_sup.render_h = 2160.0f;
        ci_sup.display_w = 3840.0f;
        ci_sup.display_h = 2160.0f;
        ci_sup.motion_scale_x = 3840.0f;
        ci_sup.motion_scale_y = 2160.0f;
        const ngx_dlssg::ConstantsData cd_sup = ngx_dlssg::build_constants(ci_sup);
        calls.push_back({ ft_suspend, cd_sup.reset, cd_sup.motion_vectors_dilated,
                          is_identity_4x4(cd_sup.camera_view_to_clip) });
    }
    if (sact.send_options_off)
        ++options_off_calls;

    // 3) streamline_gap_reset 紧接 set_background_suspended(false)（不改动 sm.suspended），
    //    随后进入 on_present_pre()：走非 3D 分支且 act.clear_tags == false，新取 ft2 写第 3 次常量。
    const ngx_dlssg::PresentPreActions pact = sm.on_present_pre();
    const bool pre_state_ok = pact.is_non_3d && !pact.clear_tags && pact.acquire_token;
    std::uint64_t ft2 = 0u;
    if (pact.acquire_token)
    {
        ft2 = next_token++;
        cur_token = ft2;
    }
    if (pact.send_constants)
    {
        ngx_dlssg::ConstantsInput ci_pre {};
        ci_pre.reset = pact.reset;
        ci_pre.render_w = 3840.0f;
        ci_pre.render_h = 2160.0f;
        ci_pre.display_w = 3840.0f;
        ci_pre.display_h = 2160.0f;
        ci_pre.motion_scale_x = 3840.0f;
        ci_pre.motion_scale_y = 2160.0f;
        const ngx_dlssg::ConstantsData cd_pre = ngx_dlssg::build_constants(ci_pre);
        calls.push_back({ ft2, cd_pre.reset, cd_pre.motion_vectors_dilated,
                          is_identity_4x4(cd_pre.camera_view_to_clip) });
    }

    const bool anchors_ok = proxy_anchors_ok && dlssg_suspend_ok && dlssg_submit_present_ok;
    const bool seq_valid = submit_ok && suspend_state_ok && pre_state_ok &&
                           cd_3d.valid && (ft2 != 0u) && (ft2 != ft1);
    const bool defect_reproduced =
        (calls.size() == 3u) &&
        (calls[0].token == ft1 && !calls[0].reset && calls[0].dilated) &&
        (calls[1].token == ft1 && calls[1].reset && !calls[1].dilated && calls[1].identity_cam) &&
        (calls[2].token == ft2 && calls[2].reset && !calls[2].dilated && calls[2].identity_cam) &&
        (!pact.clear_tags) && (options_off_calls == 1u);

    std::printf("  [CE-H4-1] anchors=%d calls=%zu ft1_conflict=%d clear_tags=%d options_off=%u\n",
                anchors_ok ? 1 : 0, calls.size(),
                (calls.size() >= 2u && calls[0].token == calls[1].token &&
                 calls[0].reset != calls[1].reset) ? 1 : 0,
                pact.clear_tags ? 1 : 0, options_off_calls);

    check_strict_defect(strict_mode, "CE-H4-1", defect_reproduced, anchors_ok && seq_valid);
}

// ============================================================================
// CE-H4-2（原生 DLSS-G 绕过 HUDLess 新鲜度）
// 说明：NgxDlssG.cpp:9079-9080 目前内联重复了 !g_xefg_native_mode || g_hudless_ready_this_frame，
// 尚未调用 InputBankFlipper::can_use_hudless()；此处同步校验只读源码锚点防止单边修复假绿。
// ============================================================================
void test_ce_h4_2(const std::string &dlssg_src, bool strict_mode)
{
    ngx_dlssg::InputBankFlipper flipper {};
    flipper.reset();
    flipper.on_frame_begin();

    const bool native_stale_allowed = flipper.can_use_hudless(false, true);
    const bool xefg_stale_blocked = !flipper.can_use_hudless(true, true);

    flipper.on_hudless_written();
    const bool fresh_both_ok =
        flipper.can_use_hudless(false, true) && flipper.can_use_hudless(true, true);
    const bool invalid_cache_blocked =
        !flipper.can_use_hudless(false, false) && !flipper.can_use_hudless(true, false);

    // 只读源码锚点校验：核对 L9079-9080 内联表达与 L10114-10115 om_guard 早退未失效现状。
    const bool inline_freshness_present =
        dlssg_src.find("const bool hudless_fresh = !g_xefg_native_mode.load(std::memory_order_acquire) ||") !=
            std::string::npos &&
        dlssg_src.find("g_hudless_ready_this_frame.load(std::memory_order_acquire);") !=
            std::string::npos;
    const bool cpp_calls_helper = dlssg_src.find("can_use_hudless(") != std::string::npos;

    const std::size_t om_pos = dlssg_src.find("if (!direct_src && !om_guard.save_and_unbind(ctx))");
    bool om_early_return_no_invalidate = false;
    if (om_pos != std::string::npos)
    {
        const std::string snippet = dlssg_src.substr(om_pos, 96u);
        om_early_return_no_invalidate =
            snippet.find("return;") != std::string::npos &&
            snippet.find("invalidate_hudless_cache();") == std::string::npos;
    }

    const bool anchors_ok = (om_pos != std::string::npos) && xefg_stale_blocked &&
                            fresh_both_ok && invalid_cache_blocked;
    // 在未修基线上：InputBankFlipper 放行原生陈旧缓存 + 源码仍为内联绕过 + om_guard 早退未失效。
    const bool defect_reproduced =
        native_stale_allowed || (inline_freshness_present && !cpp_calls_helper) ||
        om_early_return_no_invalidate;

    std::printf("  [CE-H4-2] native_stale=%d xefg_blocked=%d inline_bypass=%d cpp_calls_helper=%d om_no_inv=%d\n",
                native_stale_allowed ? 1 : 0, xefg_stale_blocked ? 1 : 0,
                inline_freshness_present ? 1 : 0, cpp_calls_helper ? 1 : 0,
                om_early_return_no_invalidate ? 1 : 0);

    check_strict_defect(strict_mode, "CE-H4-2", defect_reproduced, anchors_ok);
}

// ============================================================================
// CE-H4-3（同尺寸换相机不触发 FG reset）
// ============================================================================
void test_ce_h4_3(bool strict_mode)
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

    // 第二帧切换到另一台同参数合法正交相机（绕 Y 旋转 90 度并平移，camera_id = 2）：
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

    const ngx_dlssg::CameraMatricesResult cm =
        ngx_dlssg::compute_camera_matrices(cam2, &cam1, false);

    ngx_dlssg::TemporalResetTracker tracker {};
    const ngx_dlssg::TemporalResetKey same_key {
        2560u, 1440u, 3840u, 2160u, 3840u, 2160u, 24u
    };
    const ngx_dlssg::TemporalResetDecision dec1 = tracker.evaluate(same_key, false);
    const bool committed1 = tracker.commit_submitted_if_epoch(same_key, dec1.epoch);
    const ngx_dlssg::TemporalResetDecision dec2 = tracker.evaluate(same_key, false);

    const bool evidence_ok = decode_ok && cm.valid && dec1.reset && committed1 &&
                             is_identity_4x4(cm.clip_to_prev_clip) &&
                             is_identity_4x4(cm.prev_clip_to_clip);
    const bool defect_reproduced = (!cm.has_prev_reprojection) && (!dec2.reset);

    std::printf("  [CE-H4-3] decode=%d has_prev_reproj=%d id_c2p=%d dec2_reset=%d reason=%s\n",
                decode_ok ? 1 : 0, cm.has_prev_reprojection ? 1 : 0,
                is_identity_4x4(cm.clip_to_prev_clip) ? 1 : 0,
                dec2.reset ? 1 : 0, ngx_dlssg::temporal_reset_reason_name(dec2.reason));

    check_strict_defect(strict_mode, "CE-H4-3", defect_reproduced, evidence_ok);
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
    test_ce_h4_3(strict_mode);
    test_ce_h4_4(dlssg_src);

    if (strict_mode)
    {
        std::printf("strict_defect_failures=%d h4_4_failures=%d\n",
                    g_strict_defect_failures, g_h4_4_failures);
    }
    std::printf("=== %d checks, %d failures ===\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
