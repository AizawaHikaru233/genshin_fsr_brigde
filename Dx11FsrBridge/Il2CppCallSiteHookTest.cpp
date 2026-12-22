// Il2CppCallSiteHookTest.cpp - standalone test for the il2cpp callsite hook.
// Allocates two executable pages, plants fake FFX_FSR2 Render/UpdateCommandBuffer
// prologues, then exercises observe mode (pass-through + count) and skip mode
// (early return + count), plus shutdown restore. ASCII-only.
#include "Il2CppCallSiteHook.h"

#include <Windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace
{
constexpr std::uint8_t k_render_head[12] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53};
constexpr std::uint8_t k_ucb_head[8] = {0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x28};
constexpr std::uint8_t k_camera_head[14] = {
    0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53,
    0x48, 0x81, 0xEC, 0x40, 0x01, 0x00, 0x00,
};
// body right after the 12-byte head. The head pushes 8 regs (64 bytes of stack),
// so the body must restore RSP before ret (mirrors a real epilogue):
//   mov dword ptr [rcx], 0x11223344 ; add rsp, 0x40 ; ret
constexpr std::uint8_t k_body[] = {0xC7, 0x01, 0x44, 0x33, 0x22, 0x11, 0x48, 0x83, 0xC4, 0x40, 0xC3};
constexpr std::uint8_t k_camera_body[] = {
    0xC7, 0x01, 0x88, 0x77, 0x66, 0x55,             // mov dword ptr [rcx], 0x55667788
    0x48, 0x81, 0xC4, 0x40, 0x01, 0x00, 0x00,       // add rsp, 0x140
    0x5B, 0x5F, 0x5E, 0x41, 0x5E, 0x41, 0x5F, 0xC3, // pop saved regs; ret
};

int failures = 0;
#define CHECK(cond, msg)                                                    \
    do                                                                      \
    {                                                                       \
        if (!(cond))                                                        \
        {                                                                   \
            std::printf("FAIL: %s\n", msg);                                 \
            ++failures;                                                     \
        }                                                                   \
        else                                                                \
        {                                                                   \
            std::printf("ok:   %s\n", msg);                                 \
        }                                                                   \
    } while (0)

std::uint8_t *g_base = nullptr;
std::uint8_t *g_render = nullptr;
std::uint8_t *g_ucb = nullptr;
std::uint8_t *g_camera = nullptr;
std::uint32_t g_magic = 0;

void setup_pages()
{
    const std::size_t page_size = 0x2000;
    g_base = static_cast<std::uint8_t *>(VirtualAlloc(nullptr, page_size * 2, MEM_COMMIT | MEM_RESERVE,
                                                      PAGE_EXECUTE_READWRITE));
    // render at page2 start (rva 0x2000 relative to g_base); ucb at render-0x70
    g_render = g_base + page_size;
    g_ucb = g_render - 0x70;
    g_camera = g_base + 0x1000;
    std::memcpy(g_render, k_render_head, sizeof(k_render_head));
    std::memcpy(g_render + sizeof(k_render_head), k_body, sizeof(k_body));
    std::memcpy(g_ucb, k_ucb_head, sizeof(k_ucb_head));
    std::memcpy(g_camera, k_camera_head, sizeof(k_camera_head));
    std::memcpy(g_camera + sizeof(k_camera_head), k_camera_body, sizeof(k_camera_body));
}

using render_fn = void (*)(void *this_ptr, void *context);

void run_test(bool skip_mode)
{
    il2cpp_callsite::Config cfg;
    cfg.skip_render = skip_mode;
    cfg.render_rva = 0x2000;
    cfg.update_cmd_buffer_rva = 0x2000 - 0x70;
    cfg.offsets = {0x24, 0x50, 0x58, 0x68, true};
    const std::uint64_t exe_base = reinterpret_cast<std::uint64_t>(g_base);
    const bool installed = il2cpp_callsite::install(exe_base, cfg);
    CHECK(installed, "install returns true");
    CHECK(il2cpp_callsite::active(), "active() true after install");

    // 假 FFX_FSR2 实例（字段布局：jitter Vector2@0x24, frameIndex@0x50,
    // renderSize Vector2Int@0x58, displaySize Vector2Int@0x68）
    std::uint8_t instance[0x80] {};
    *reinterpret_cast<float *>(instance + 0x24) = 0.25f;
    *reinterpret_cast<float *>(instance + 0x28) = -0.125f;
    *reinterpret_cast<std::uint32_t *>(instance + 0x50) = 42;
    *reinterpret_cast<std::uint32_t *>(instance + 0x58) = 960;
    *reinterpret_cast<std::uint32_t *>(instance + 0x5C) = 540;
    *reinterpret_cast<std::uint32_t *>(instance + 0x68) = 1920;
    *reinterpret_cast<std::uint32_t *>(instance + 0x6C) = 1080;

    const std::uint64_t gen_before = il2cpp_callsite::params_generation();
    const std::uint64_t calls_before = il2cpp_callsite::render_call_count();
    const render_fn fn = reinterpret_cast<render_fn>(g_render);
    fn(instance, nullptr);
    const std::uint64_t calls_after = il2cpp_callsite::render_call_count();
    CHECK(calls_after == calls_before + 1, "render call counted once");
    CHECK(il2cpp_callsite::params_generation() == gen_before + 1, "params generation advanced");

    il2cpp_callsite::CapturedParams cp {};
    const bool got = il2cpp_callsite::last_params(cp);
    CHECK(got, "last_params returns true");
    CHECK(cp.render_w == 960 && cp.render_h == 540, "render size captured");
    CHECK(cp.display_w == 1920 && cp.display_h == 1080, "display size captured");
    CHECK(cp.frame_index == 42, "frame index captured");
    CHECK(cp.jitter_x == 0.25f && cp.jitter_y == -0.125f, "jitter captured");

    if (skip_mode)
        CHECK(*reinterpret_cast<std::uint32_t *>(instance + 0x00) == 0, "skip mode: original body NOT executed");
    else
        CHECK(*reinterpret_cast<std::uint32_t *>(instance + 0x00) == 0x11223344,
              "observe mode: original body executed (pass-through)");

    il2cpp_callsite::shutdown();
    CHECK(!il2cpp_callsite::active(), "active() false after shutdown");
    CHECK(std::memcmp(g_render, k_render_head, sizeof(k_render_head)) == 0, "shutdown restores original bytes");
}

void run_verify_failure()
{
    // wrong RVA: install must fail without touching memory
    const std::uint64_t exe_base = reinterpret_cast<std::uint64_t>(g_base);
    il2cpp_callsite::Config cfg;
    cfg.render_rva = 0x2000 + 0x80; // points mid-function, head mismatch
    cfg.update_cmd_buffer_rva = 0x2000 - 0x70;
    cfg.offsets = {0x24, 0x50, 0x58, 0x68, true};
    const bool installed = il2cpp_callsite::install(exe_base, cfg);
    CHECK(!installed, "install fails on prologue mismatch");
    CHECK(!il2cpp_callsite::active(), "not active after failed install");
    CHECK(std::memcmp(g_render, k_render_head, sizeof(k_render_head)) == 0, "memory untouched after failed install");
    il2cpp_callsite::shutdown();
}

void run_camera_hook_test()
{
    il2cpp_callsite::Config cfg;
    cfg.camera_rva = 0x1000;
    const std::uint64_t exe_base = reinterpret_cast<std::uint64_t>(g_base);
    CHECK(il2cpp_callsite::install_camera(exe_base, cfg), "camera: install returns true");

    std::uint32_t instance_magic = 0;
    float camera[64] {};
    camera[0] = 1.25f;
    camera[17] = -3.5f;
    using camera_fn = void (*)(void *this_ptr, void *camera_ptr);
    const camera_fn fn = reinterpret_cast<camera_fn>(g_camera);
    fn(&instance_magic, camera);
    CHECK(instance_magic == 0x55667788, "camera: original body executed with preserved rcx");
    CHECK(il2cpp_callsite::camera_ready(), "camera: capture became ready");
    float captured[64] {};
    const std::size_t n = il2cpp_callsite::camera_floats(captured, 64);
    CHECK(n == 64 && captured[0] == 1.25f && captured[17] == -3.5f,
          "camera: rdx data captured and preserved");

    il2cpp_callsite::shutdown();
    CHECK(std::memcmp(g_camera, k_camera_head, sizeof(k_camera_head)) == 0,
          "camera: shutdown restores full 14-byte prologue");
}
} // namespace

void run_per_instance_test()
{
    // 2026-08-25：多实例隔离——两个假实例各自 Render，验证 per-instance 参数/代次互不污染
    // （修复前：全局代次 + 全局参数，UI 实例 Render 会污染主实例 dispatch）。
    std::uint8_t inst_a[0x80] {};
    *reinterpret_cast<float *>(inst_a + 0x24) = 0.25f;
    *reinterpret_cast<float *>(inst_a + 0x28) = -0.125f;
    *reinterpret_cast<std::uint32_t *>(inst_a + 0x50) = 42;
    *reinterpret_cast<std::uint32_t *>(inst_a + 0x58) = 960;
    *reinterpret_cast<std::uint32_t *>(inst_a + 0x5C) = 540;
    *reinterpret_cast<std::uint32_t *>(inst_a + 0x68) = 1920;
    *reinterpret_cast<std::uint32_t *>(inst_a + 0x6C) = 1080;

    std::uint8_t inst_b[0x80] {};
    *reinterpret_cast<float *>(inst_b + 0x24) = 0.5f;
    *reinterpret_cast<float *>(inst_b + 0x28) = 0.125f;
    *reinterpret_cast<std::uint32_t *>(inst_b + 0x50) = 7;
    *reinterpret_cast<std::uint32_t *>(inst_b + 0x58) = 1280;
    *reinterpret_cast<std::uint32_t *>(inst_b + 0x5C) = 720;
    *reinterpret_cast<std::uint32_t *>(inst_b + 0x68) = 2560;
    *reinterpret_cast<std::uint32_t *>(inst_b + 0x6C) = 1440;

    il2cpp_callsite::Config cfg;
    cfg.skip_render = true;
    cfg.render_rva = 0x2000;
    cfg.update_cmd_buffer_rva = 0x2000 - 0x70;
    cfg.offsets = {0x24, 0x50, 0x58, 0x68, true};
    const std::uint64_t exe_base = reinterpret_cast<std::uint64_t>(g_base);
    const bool installed = il2cpp_callsite::install(exe_base, cfg);
    CHECK(installed, "per-instance: install returns true");

    const render_fn fn = reinterpret_cast<render_fn>(g_render);
    fn(inst_a, nullptr);
    fn(inst_b, nullptr);
    fn(inst_a, nullptr);

    // per-instance params 相互隔离
    il2cpp_callsite::CapturedParams pa {};
    il2cpp_callsite::CapturedParams pb {};
    std::uint64_t ga = 0, gb = 0;
    const std::uint64_t a_ptr = reinterpret_cast<std::uint64_t>(inst_a);
    const std::uint64_t b_ptr = reinterpret_cast<std::uint64_t>(inst_b);
    CHECK(il2cpp_callsite::last_params_for(a_ptr, pa, ga), "per-instance: last_params_for(A) true");
    CHECK(il2cpp_callsite::last_params_for(b_ptr, pb, gb), "per-instance: last_params_for(B) true");
    CHECK(pa.frame_index == 42 && pb.frame_index == 7, "per-instance: frame index isolated");
    CHECK(pa.render_w == 960 && pb.render_w == 1280, "per-instance: render size isolated");
    CHECK(pa.jitter_x == 0.25f && pb.jitter_x == 0.5f, "per-instance: jitter isolated");

    // 代次：A 渲染两次（第 1、3 次）、B 一次（第 2 次）→ A 代次更高且都 > 0
    CHECK(ga > gb && gb > 0, "per-instance: generations isolated (A newer than B)");
    CHECK(il2cpp_callsite::params_generation_for(a_ptr) == ga, "per-instance: generation_for(A) matches");
    CHECK(il2cpp_callsite::params_generation_for(b_ptr) == gb, "per-instance: generation_for(B) matches");

    // known_instances 返回两个实例
    std::uint64_t insts[8] {};
    std::size_t n = 0;
    il2cpp_callsite::known_instances(insts, 8, n);
    CHECK(n == 2, "per-instance: known_instances count == 2");
    bool found_a = false, found_b = false;
    for (std::size_t i = 0; i < n; ++i)
    {
        if (insts[i] == a_ptr) found_a = true;
        if (insts[i] == b_ptr) found_b = true;
    }
    CHECK(found_a && found_b, "per-instance: both instances listed");

    // 全局兼容接口仍返回"最近一次 Render"（= A 的第二次）
    il2cpp_callsite::CapturedParams gp {};
    const bool got = il2cpp_callsite::last_params(gp);
    CHECK(got && gp.frame_index == 42, "per-instance: global last_params still latest (A)");

    il2cpp_callsite::shutdown();
    CHECK(!il2cpp_callsite::active(), "per-instance: inactive after shutdown");
}

void run_pending_token_sentinel_test()
{
    std::uint8_t inst_p[0x80] {};
    *reinterpret_cast<float *>(inst_p + 0x24) = 0.25f;
    *reinterpret_cast<float *>(inst_p + 0x28) = -0.25f;
    *reinterpret_cast<std::uint32_t *>(inst_p + 0x50) = 101;
    *reinterpret_cast<std::uint32_t *>(inst_p + 0x58) = 960;
    *reinterpret_cast<std::uint32_t *>(inst_p + 0x5C) = 540;
    *reinterpret_cast<std::uint32_t *>(inst_p + 0x68) = 1920;
    *reinterpret_cast<std::uint32_t *>(inst_p + 0x6C) = 1080;

    il2cpp_callsite::Config cfg;
    cfg.skip_render = true;
    cfg.render_rva = 0x2000;
    cfg.update_cmd_buffer_rva = 0x2000 - 0x70;
    cfg.offsets = {0x24, 0x50, 0x58, 0x68, true};
    const std::uint64_t exe_base = reinterpret_cast<std::uint64_t>(g_base);
    CHECK(il2cpp_callsite::install(exe_base, cfg), "pending-sentinel: install returns true");

    const std::uint64_t inst_p_ptr = reinterpret_cast<std::uint64_t>(inst_p);
    il2cpp_callsite::RenderToken tok {};

    // 1) 未知实例（尚未 Render 前）应返回 false
    CHECK(!il2cpp_callsite::latest_pending_render_token_for(inst_p_ptr, 960, 540, tok),
          "pending-sentinel: unknown instance returns false");

    // 2) 连续 Render 两次（frame_index = 101, 102）
    const render_fn fn = reinterpret_cast<render_fn>(g_render);
    fn(inst_p, nullptr);
    *reinterpret_cast<std::uint32_t *>(inst_p + 0x50) = 102;
    fn(inst_p, nullptr);

    // 3) 分辨率不匹配应返回 false
    CHECK(!il2cpp_callsite::latest_pending_render_token_for(inst_p_ptr, 1280, 720, tok),
          "pending-sentinel: resolution mismatch returns false");

    // 4) 查询 960x540 返回最早 token（frame_index == 101）
    CHECK(il2cpp_callsite::latest_pending_render_token_for(inst_p_ptr, 960, 540, tok) &&
              tok.params.frame_index == 101,
          "pending-sentinel: first token is frame 101");

    // 5) 消费第一枚后，再查询应返回第二枚（frame_index == 102）
    CHECK(il2cpp_callsite::consume_render_token_for(inst_p_ptr, tok.generation),
          "pending-sentinel: consume first token succeeds");
    CHECK(il2cpp_callsite::latest_pending_render_token_for(inst_p_ptr, 960, 540, tok) &&
              tok.params.frame_index == 102,
          "pending-sentinel: second token is frame 102");

    // 6) 消费第二枚后，已知实例空 pending 应返回 false
    CHECK(il2cpp_callsite::consume_render_token_for(inst_p_ptr, tok.generation),
          "pending-sentinel: consume second token succeeds");
    CHECK(!il2cpp_callsite::latest_pending_render_token_for(inst_p_ptr, 960, 540, tok),
          "pending-sentinel: empty pending returns false");

    // 7) 收尾
    il2cpp_callsite::shutdown();
    CHECK(!il2cpp_callsite::active(), "pending-sentinel: inactive after shutdown");
}

// 2026-09-23 新增：验证两条新行为。
// 此前 install 失败只返回 false（调用点无法区分原因），shutdown 盲目还原
// （会把别人的补丁抹掉）—— 两者都需要测试守住。
void run_install_reason_test()
{
    const std::uint64_t exe_base = reinterpret_cast<std::uint64_t>(g_base);
    il2cpp_callsite::Config cfg;
    cfg.update_cmd_buffer_rva = 0x2000 - 0x70;
    cfg.offsets = {0x24, 0x50, 0x58, 0x68, true};

    // 1) RVA 为 0
    cfg.render_rva = 0;
    const char *reason = nullptr;
    CHECK(!il2cpp_callsite::install(exe_base, cfg, &reason), "reason: rva=0 fails");
    CHECK(reason != nullptr && std::strcmp(reason, "bad_rva") == 0, "reason: rva=0 reports bad_rva");

    // 2) 序言不匹配（模拟游戏更新后 RVA 偏移）
    cfg.render_rva = 0x2000 + 0x80;
    reason = nullptr;
    CHECK(!il2cpp_callsite::install(exe_base, cfg, &reason), "reason: bad prologue fails");
    CHECK(reason != nullptr && std::strcmp(reason, "render_prologue_mismatch") == 0,
          "reason: bad prologue reports render_prologue_mismatch");

    // 3) ucb 关系不匹配（ucb 不在 render 之前）
    cfg.render_rva = 0x2000;
    cfg.update_cmd_buffer_rva = 0x2000 + 0x10;
    reason = nullptr;
    CHECK(!il2cpp_callsite::install(exe_base, cfg, &reason), "reason: bad ucb relation fails");
    CHECK(reason != nullptr && std::strcmp(reason, "ucb_relation_mismatch") == 0,
          "reason: bad ucb relation reports ucb_relation_mismatch");

    // 不传 out_reason 时行为不变（旧调用点兼容）
    CHECK(!il2cpp_callsite::install(exe_base, cfg), "reason: null out_reason still fails cleanly");
    il2cpp_callsite::shutdown();
}

void run_shutdown_skip_when_overwritten_test()
{
    const std::uint64_t exe_base = reinterpret_cast<std::uint64_t>(g_base);
    il2cpp_callsite::Config cfg;
    cfg.render_rva = 0x2000;
    cfg.update_cmd_buffer_rva = 0x2000 - 0x70;
    cfg.offsets = {0x24, 0x50, 0x58, 0x68, true};
    CHECK(il2cpp_callsite::install(exe_base, cfg), "overwritten: install returns true");

    // 模拟"另一个插件在我们的跳转之上又写了补丁"：
    // 直接改写目标前 12 字节为一段可识别的标记。
    std::uint8_t foreign[sizeof(k_render_head)];
    for (std::size_t i = 0; i < sizeof(foreign); ++i)
        foreign[i] = static_cast<std::uint8_t>(0xA0 + i);
    DWORD old_protect = 0;
    CHECK(VirtualProtect(g_render, sizeof(foreign), PAGE_EXECUTE_READWRITE, &old_protect) != 0,
          "overwritten: unprotect");
    std::memcpy(g_render, foreign, sizeof(foreign));
    VirtualProtect(g_render, sizeof(foreign), old_protect, &old_protect);

    il2cpp_callsite::shutdown();

    // 关键断言：**不得**把对方的补丁还原成我们的 g_saved
    CHECK(std::memcmp(g_render, foreign, sizeof(foreign)) == 0,
          "overwritten: shutdown does NOT clobber a foreign patch");
    CHECK(!il2cpp_callsite::active(), "overwritten: inactive after shutdown");

    // 复位，避免影响后续用例
    std::memcpy(g_render, k_render_head, sizeof(k_render_head));
}

void run_prologue_decoder_tests()
{
    using il2cpp_callsite::decode_safe_prologue_len;
    // 1) 12B pushes
    CHECK(decode_safe_prologue_len(k_render_head, sizeof(k_render_head), 12, 24) == 12,
          "prologue: 12B push sequence accepted");
    // 2) 14B pushes + sub rsp, 0x140
    CHECK(decode_safe_prologue_len(k_camera_head, sizeof(k_camera_head), 12, 24) == 14,
          "prologue: 14B camera sequence accepted");
    // 3) 17B mov [rsp+8],rbx; mov [rsp+10],rbp; sub rsp,0x120
    const std::uint8_t p17[17] = {
        0x48, 0x89, 0x5C, 0x24, 0x08,
        0x48, 0x89, 0x6C, 0x24, 0x10,
        0x48, 0x81, 0xEC, 0x20, 0x01, 0x00, 0x00,
    };
    CHECK(decode_safe_prologue_len(p17, sizeof(p17), 12, 24) == 17,
          "prologue: 17B sequence accepted");
    // 4) mov r64,r64 (mod==3, 3B) + lea rbp,[rsp+disp] + movaps [rsp+disp],xmm8
    const std::uint8_t p_reg_lea_xmm[] = {
        0x48, 0x89, 0xD9,                   // mov rcx, rbx (3)
        0x48, 0x8D, 0x6C, 0x24, 0x20,       // lea rbp, [rsp+0x20] (5)
        0x44, 0x0F, 0x29, 0x44, 0x24, 0x30, // movaps [rsp+0x30], xmm8 (6) -> total 14
    };
    CHECK(decode_safe_prologue_len(p_reg_lea_xmm, sizeof(p_reg_lea_xmm), 12, 24) == 14,
          "prologue: mov r64,r64 + lea + movaps xmm8 accepted");
    // 5) 负例：SIB != 0x24
    const std::uint8_t bad_sib[16] = {
        0x48, 0x89, 0x4C, 0x25, 0x20, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x90, 0x90, 0x90,
    };
    CHECK(decode_safe_prologue_len(bad_sib, sizeof(bad_sib), 12, 24) == 0,
          "prologue: SIB != 0x24 rejected");
    // 6) 负例：RIP-relative (mod==0, rm==5)
    const std::uint8_t bad_rip[16] = {
        0x48, 0x89, 0x05, 0x11, 0x22, 0x33, 0x44, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x90,
    };
    CHECK(decode_safe_prologue_len(bad_rip, sizeof(bad_rip), 12, 24) == 0,
          "prologue: RIP-relative rejected");
    // 7) 负例：截断
    CHECK(decode_safe_prologue_len(k_render_head, 10, 12, 24) == 0,
          "prologue: truncated avail < min_len rejected");
    const std::uint8_t trunc_insn[12] = {0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x81, 0xEC, 0x00};
    CHECK(decode_safe_prologue_len(trunc_insn, 12, 12, 24) == 0,
          "prologue: truncated multi-byte insn rejected");
    // 8) 负例：0xCC / 0xE8 call
    const std::uint8_t bad_call[16] = {0x56, 0x57, 0xE8, 0x00, 0x00, 0x00, 0x00, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x90, 0x90, 0x90};
    CHECK(decode_safe_prologue_len(bad_call, sizeof(bad_call), 12, 24) == 0,
          "prologue: call instruction stops decode before min_len");
}

void run_dynamic_offsets_and_bad_offsets_test()
{
    const std::uint64_t exe_base = reinterpret_cast<std::uint64_t>(g_base);
    // 1) bad_field_offsets
    {
        il2cpp_callsite::Config cfg;
        cfg.render_rva = 0x2000;
        cfg.update_cmd_buffer_rva = 0;
        cfg.offsets = il2cpp_callsite::FieldOffsets {}; // invalid
        const char *reason = nullptr;
        CHECK(!il2cpp_callsite::install(exe_base, cfg, &reason), "bad_field_offsets: install fails");
        CHECK(reason != nullptr && std::strcmp(reason, "bad_field_offsets") == 0,
              "bad_field_offsets: reason matches");
    }

    // 2) field_offsets_valid 校验规则
    CHECK(!il2cpp_callsite::field_offsets_valid({0x24, 0x24, 0x58, 0x68, true}),
          "field_offsets_valid: duplicate rejected");
    CHECK(!il2cpp_callsite::field_offsets_valid({0x25, 0x50, 0x58, 0x68, true}),
          "field_offsets_valid: unaligned rejected");
    CHECK(!il2cpp_callsite::field_offsets_valid({0x08, 0x50, 0x58, 0x68, true}),
          "field_offsets_valid: < 0x10 rejected");
    CHECK(!il2cpp_callsite::field_offsets_valid({0x24, 0x50, 0x58, 0x204, true}),
          "field_offsets_valid: > 0x200 rejected");

    // 3) 自定义动态偏移 + update_cmd_buffer_rva == 0
    {
        il2cpp_callsite::Config cfg;
        cfg.skip_render = true;
        cfg.render_rva = 0x2000;
        cfg.update_cmd_buffer_rva = 0;
        cfg.offsets = {0x30, 0x60, 0x70, 0x80, true};
        const char *reason = nullptr;
        CHECK(il2cpp_callsite::install(exe_base, cfg, &reason),
              "dynamic_offsets: install with ucb=0 succeeds");

        std::uint8_t inst[0x100] {};
        *reinterpret_cast<float *>(inst + 0x30) = 0.375f;
        *reinterpret_cast<float *>(inst + 0x34) = -0.25f;
        *reinterpret_cast<std::uint32_t *>(inst + 0x60) = 99;
        *reinterpret_cast<std::uint32_t *>(inst + 0x70) = 1600;
        *reinterpret_cast<std::uint32_t *>(inst + 0x74) = 900;
        *reinterpret_cast<std::uint32_t *>(inst + 0x80) = 3200;
        *reinterpret_cast<std::uint32_t *>(inst + 0x84) = 1800;

        const render_fn fn = reinterpret_cast<render_fn>(g_render);
        fn(inst, nullptr);
        il2cpp_callsite::CapturedParams cp {};
        CHECK(il2cpp_callsite::last_params(cp) &&
                  cp.frame_index == 99 && cp.render_w == 1600 && cp.display_w == 3200 &&
                  cp.jitter_x == 0.375f && cp.jitter_y == -0.25f,
              "dynamic_offsets: on_render_enter reads custom offsets");
        il2cpp_callsite::shutdown();
    }
}

void run_synthetic_pe_detect_test()
{
    // 2026-12-16（跨段检测覆盖）：构造最小 64 位 PE 镜像（.text 放 Setter，.rdata 放指针表，il2cpp 放合成方法）
    constexpr std::size_t k_img_size = 0x10000;
    auto *img = static_cast<std::uint8_t *>(
        VirtualAlloc(nullptr, k_img_size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    std::memset(img, 0xCC, k_img_size);

    auto *dos = reinterpret_cast<IMAGE_DOS_HEADER *>(img);
    dos->e_magic = IMAGE_DOS_SIGNATURE;
    dos->e_lfanew = 0x80;
    auto *nt = reinterpret_cast<IMAGE_NT_HEADERS64 *>(img + dos->e_lfanew);
    nt->Signature = IMAGE_NT_SIGNATURE;
    nt->FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
    nt->FileHeader.NumberOfSections = 3;
    nt->FileHeader.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER64);
    nt->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
    nt->OptionalHeader.SizeOfImage = k_img_size;

    auto *secs = IMAGE_FIRST_SECTION(nt);
    std::memcpy(secs[0].Name, ".text\0\0\0", 8);
    secs[0].VirtualAddress = 0x1000;
    secs[0].Misc.VirtualSize = 0x1000;
    secs[0].Characteristics = IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_CNT_CODE;

    std::memcpy(secs[1].Name, ".rdata\0\0", 8);
    secs[1].VirtualAddress = 0x2000;
    secs[1].Misc.VirtualSize = 0x1000;
    secs[1].Characteristics = IMAGE_SCN_MEM_READ | IMAGE_SCN_CNT_INITIALIZED_DATA;

    std::memcpy(secs[2].Name, "il2cpp\0\0", 8);
    secs[2].VirtualAddress = 0x3000;
    secs[2].Misc.VirtualSize = 0xD000;
    secs[2].Characteristics = IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_CNT_CODE;

    constexpr std::uint32_t k_mat_rva = 0x1100;
    constexpr std::uint32_t k_bool_rva = 0x1200;
    constexpr std::uint32_t k_cam_rva = 0x4000;
    constexpr std::uint32_t k_render_rva = 0x4400;
    constexpr std::uint32_t k_dup_render_rva = 0x4800;

    // 70 个方法指针（满足 >= 64）
    auto *ptrs = reinterpret_cast<std::uint64_t *>(img + 0x2000);
    std::size_t ptr_count = 0;
    for (std::uint32_t i = 0; i < 64; ++i)
        ptrs[ptr_count++] = reinterpret_cast<std::uint64_t>(img) + 0x3000 + i * 0x20;
    ptrs[ptr_count++] = reinterpret_cast<std::uint64_t>(img) + k_cam_rva;
    ptrs[ptr_count++] = reinterpret_cast<std::uint64_t>(img) + k_render_rva;
    ptrs[ptr_count++] = reinterpret_cast<std::uint64_t>(img) + 0x4C00;

    // MatrixSetter (16B) & BoolSetter (19B)
    const std::uint8_t mat_head[16] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
        0xEC, 0x20, 0x48, 0x8B, 0xFA, 0x48, 0x8B, 0xD9,
    };
    const std::uint8_t bool_head[19] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20,
        0x0F, 0xB6, 0xFA, 0x48, 0x8B, 0xD9, 0x48, 0x85, 0xC9,
    };
    std::memcpy(img + k_mat_rva, mat_head, sizeof(mat_head));
    std::memcpy(img + k_bool_rva, bool_head, sizeof(bool_head));

    // ConfigureJitteredProjectionMatrix @ k_cam_rva:
    //   m_FrameIndex @ 0x58 (load 8B + store 89)
    //   m_RenderSize @ 0x60 (movsd F2 0F 10 -> cvtdq2ps 0F 5B -> divps 0F 5E -> mov [rcx+0x28], rax)
    //   Halton 81 FA FE FF FF 7F
    //   call MatrixSetter ; xor edx, edx ; call BoolSetter
    std::uint8_t *cam = img + k_cam_rva;
    std::size_t cp = 0;
    cam[cp++] = 0x8B; cam[cp++] = 0x41; cam[cp++] = 0x58;                   // mov eax, [rcx+0x58]
    cam[cp++] = 0x89; cam[cp++] = 0x41; cam[cp++] = 0x58;                   // mov [rcx+0x58], eax
    cam[cp++] = 0x81; cam[cp++] = 0xFA; cam[cp++] = 0xFE; cam[cp++] = 0xFF; cam[cp++] = 0xFF; cam[cp++] = 0x7F;
    cam[cp++] = 0xF2; cam[cp++] = 0x0F; cam[cp++] = 0x10; cam[cp++] = 0x41; cam[cp++] = 0x60; // movsd xmm0, [rcx+0x60]
    cam[cp++] = 0x0F; cam[cp++] = 0x5B; cam[cp++] = 0xC0;                   // cvtdq2ps xmm0, xmm0
    cam[cp++] = 0x0F; cam[cp++] = 0x5E; cam[cp++] = 0xC1;                   // divps xmm0, xmm1
    cam[cp++] = 0x48; cam[cp++] = 0x89; cam[cp++] = 0x41; cam[cp++] = 0x28; // mov [rcx+0x28], rax
    auto emit_call = [&](std::uint32_t fn_rva, std::uint32_t target_rva) {
        cam[cp++] = 0xE8;
        const std::int32_t rel = static_cast<std::int32_t>(target_rva) -
            static_cast<std::int32_t>(fn_rva + cp + 4);
        std::memcpy(cam + cp, &rel, 4);
        cp += 4;
    };
    emit_call(k_cam_rva, k_mat_rva);
    cam[cp++] = 0x31; cam[cp++] = 0xD2; // xor edx, edx
    emit_call(k_cam_rva, k_bool_rva);

    // FFX_FSR2::Render @ k_render_rva:
    //   mov ecx, 0x19 ; cmove eax, ecx ; mov eax, [rbx+0x70] ; mov ecx, [rbx+0x74]
    const std::uint8_t render_body[] = {
        0xB9, 0x19, 0x00, 0x00, 0x00,       // mov ecx, 0x19
        0x0F, 0x44, 0xC1,                   // cmove eax, ecx
        0x8B, 0x43, 0x70,                   // mov eax, [rbx+0x70]
        0x8B, 0x4B, 0x74,                   // mov ecx, [rbx+0x74]
        0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
        0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
        0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
    };
    std::memcpy(img + k_render_rva, render_body, sizeof(render_body));

    il2cpp_callsite::SemanticCallsite out {};
    const bool ok = il2cpp_callsite::detect_ffx12_callsite(reinterpret_cast<std::uint64_t>(img), out);
    CHECK(ok, "synthetic PE: detect_ffx12_callsite succeeds");
    CHECK(out.camera_rva == k_cam_rva, "synthetic PE: camera_rva exact");
    CHECK(out.render_rva == k_render_rva, "synthetic PE: render_rva exact");
    CHECK(out.projection_setter_rva == k_mat_rva, "synthetic PE: projection_setter_rva exact");
    CHECK(out.bool_setter_rva == k_bool_rva, "synthetic PE: bool_setter_rva exact");
    CHECK(out.offsets.valid && out.offsets.jitter == 0x28 && out.offsets.frame_index == 0x58 &&
              out.offsets.render_size == 0x60 && out.offsets.display_size == 0x70,
          "synthetic PE: all 4 dynamic offsets exact");

    // 负例：BoolSetter 序言不匹配 -> 失败
    img[k_bool_rva + 10] = 0x48;
    CHECK(!il2cpp_callsite::detect_ffx12_callsite(reinterpret_cast<std::uint64_t>(img), out),
          "synthetic PE: mismatched BoolSetter rejected");
    img[k_bool_rva + 10] = 0x0F;

    // 负例：Render 歧义（窗口内出现第二个匹配函数）-> 失败
    std::memcpy(img + k_dup_render_rva, render_body, sizeof(render_body));
    ptrs[ptr_count++] = reinterpret_cast<std::uint64_t>(img) + k_dup_render_rva;
    CHECK(!il2cpp_callsite::detect_ffx12_callsite(reinterpret_cast<std::uint64_t>(img), out),
          "synthetic PE: ambiguous Render rejected");

    VirtualFree(img, 0, MEM_RELEASE);
}

void run_native_camera_offsets_and_snapshot_test()
{
    // 2026-12-22（DLSS-G 真实相机矩阵）：合成 PE 字节码验证语义偏移提取与 on_camera_enter -> on_render_enter 快照。
    constexpr std::size_t k_img_size = 0x10000;
    auto *img = static_cast<std::uint8_t *>(
        VirtualAlloc(nullptr, k_img_size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    std::memset(img, 0xCC, k_img_size);

    auto emit_rel32 = [&](std::uint32_t at_rva, std::uint8_t op, std::uint32_t target_rva)
    {
        img[at_rva] = op;
        const std::int32_t rel =
            static_cast<std::int32_t>(target_rva) - static_cast<std::int32_t>(at_rva + 5u);
        std::memcpy(img + at_rva + 1u, &rel, 4);
    };
    auto emit_movups_disp = [&](std::uint32_t at_rva, std::uint8_t modrm, std::uint32_t disp)
    {
        img[at_rva] = 0x0Fu;
        img[at_rva + 1u] = 0x11u;
        img[at_rva + 2u] = modrm;
        std::memcpy(img + at_rva + 3u, &disp, 4);
    };
    auto emit_movss_disp = [&](std::uint32_t at_rva, std::uint8_t modrm, std::uint32_t disp)
    {
        img[at_rva] = 0xF3u;
        img[at_rva + 1u] = 0x0Fu;
        img[at_rva + 2u] = 0x10u;
        img[at_rva + 3u] = modrm;
        std::memcpy(img + at_rva + 4u, &disp, 4);
    };

    constexpr std::uint32_t k_to_obj_rva = 0x1100;
    constexpr std::uint32_t k_proj_setter_rva = 0x1200;
    constexpr std::uint32_t k_set_proj_rva = 0x1500;
    constexpr std::uint32_t k_cam_rva = 0x2000;
    constexpr std::uint32_t k_icall_fov_rva = 0x2400;
    constexpr std::uint32_t k_icall_aspect_rva = 0x2480;
    constexpr std::uint32_t k_icall_near_rva = 0x2500;
    constexpr std::uint32_t k_icall_far_rva = 0x2580;
    constexpr std::uint32_t k_get_fov_rva = 0x2700;
    constexpr std::uint32_t k_get_aspect_rva = 0x2800;
    constexpr std::uint32_t k_get_near_rva = 0x2880;
    constexpr std::uint32_t k_get_far_rva = 0x2900;

    // to_obj: mov rax, [rcx + 0x10]; ret
    img[k_to_obj_rva + 0] = 0x48u;
    img[k_to_obj_rva + 1] = 0x8Bu;
    img[k_to_obj_rva + 2] = 0x41u;
    img[k_to_obj_rva + 3] = 0x10u;
    img[k_to_obj_rva + 4] = 0xC3u;

    // proj_setter: call to_obj; nop; jmp set_proj
    emit_rel32(k_proj_setter_rva + 4u, 0xE8u, k_to_obj_rva);
    emit_rel32(k_proj_setter_rva + 12u, 0xE9u, k_set_proj_rva);

    // set_w2c in [k_set_proj_rva - 0x60, k_set_proj_rva): 0x898..0x8C8
    emit_movups_disp(k_set_proj_rva - 0x50u, 0x81u, 0x898u);
    emit_movups_disp(k_set_proj_rva - 0x40u, 0x89u, 0x8A8u);
    emit_movups_disp(k_set_proj_rva - 0x30u, 0x91u, 0x8B8u);
    emit_movups_disp(k_set_proj_rva - 0x20u, 0x99u, 0x8C8u);

    // set_proj: 0x8D8..0x908 (also include an unrelated F3 0F 11 movss that must be skipped)
    img[k_set_proj_rva + 0x10u] = 0xF3u;
    emit_movups_disp(k_set_proj_rva + 0x11u, 0x81u, 0x200u);
    emit_movups_disp(k_set_proj_rva + 0x20u, 0x81u, 0x8D8u);
    emit_movups_disp(k_set_proj_rva + 0x30u, 0x89u, 0x8E8u);
    emit_movups_disp(k_set_proj_rva + 0x40u, 0x91u, 0x8F8u);
    emit_movups_disp(k_set_proj_rva + 0x50u, 0x99u, 0x908u);

    // camera_rva: divps (0F 5E), skipped call to proj_setter, then 4 icalls calling to_obj
    img[k_cam_rva + 0x20u] = 0x0Fu;
    img[k_cam_rva + 0x21u] = 0x5Eu;
    emit_rel32(k_cam_rva + 0x30u, 0xE8u, k_proj_setter_rva);
    emit_rel32(k_cam_rva + 0x40u, 0xE8u, k_icall_fov_rva);
    emit_rel32(k_cam_rva + 0x50u, 0xE8u, k_icall_aspect_rva);
    emit_rel32(k_cam_rva + 0x60u, 0xE8u, k_icall_near_rva);
    emit_rel32(k_cam_rva + 0x70u, 0xE8u, k_icall_far_rva);

    auto setup_icall = [&](std::uint32_t icall_rva, std::uint32_t native_rva)
    {
        emit_rel32(icall_rva + 4u, 0xE8u, k_to_obj_rva);
        emit_rel32(icall_rva + 12u, 0xE9u, native_rva);
    };
    setup_icall(k_icall_fov_rva, k_get_fov_rva);
    setup_icall(k_icall_aspect_rva, k_get_aspect_rva);
    setup_icall(k_icall_near_rva, k_get_near_rva);
    setup_icall(k_icall_far_rva, k_get_far_rva);

    // GetFieldOfView: earlier decoy offset + final true offset 0xA58 using [rax+disp32]
    emit_movss_disp(k_get_fov_rva + 0x08u, 0x81u, 0x500u);
    emit_movss_disp(k_get_fov_rva + 0x80u, 0x80u, 0xA58u);
    // GetAspect / GetNear / GetFar using [rcx+disp32] (modrm 0x81)
    emit_movss_disp(k_get_aspect_rva + 0x04u, 0x81u, 0xEA0u);
    emit_movss_disp(k_get_near_rva + 0x04u, 0x81u, 0xD90u);
    emit_movss_disp(k_get_far_rva + 0x04u, 0x81u, 0xD94u);

    const std::uint64_t base = reinterpret_cast<std::uint64_t>(img);
    il2cpp_callsite::NativeCameraOffsets off {};
    CHECK(il2cpp_callsite::extract_native_camera_offsets(base, k_cam_rva, k_proj_setter_rva, off),
          "native_cam_off: valid synthetic layout extracted");
    CHECK(off.valid && off.cached_ptr == 0x10u && off.world_to_cam == 0x898u &&
              off.proj == 0x8D8u && off.fov == 0xA58u && off.aspect == 0xEA0u &&
              off.near_clip == 0xD90u && off.far_clip == 0xD94u,
          "native_cam_off: all 7 offsets exact");

    // 负例：RVA == 0
    il2cpp_callsite::NativeCameraOffsets bad {};
    CHECK(!il2cpp_callsite::extract_native_camera_offsets(base, 0u, k_proj_setter_rva, bad) &&
              !bad.valid,
          "native_cam_off: camera_rva=0 rejected");
    CHECK(!il2cpp_callsite::extract_native_camera_offsets(base, k_cam_rva, 0u, bad) &&
              !bad.valid,
          "native_cam_off: proj_setter_rva=0 rejected");

    // 负例：缺失 SetWorldToCameraMatrix
    std::uint8_t saved_w2c[0x60] {};
    std::memcpy(saved_w2c, img + k_set_proj_rva - 0x60u, sizeof(saved_w2c));
    std::memset(img + k_set_proj_rva - 0x60u, 0x90, sizeof(saved_w2c));
    CHECK(!il2cpp_callsite::extract_native_camera_offsets(base, k_cam_rva, k_proj_setter_rva, bad) &&
              !bad.valid,
          "native_cam_off: missing w2c rejected");
    std::memcpy(img + k_set_proj_rva - 0x60u, saved_w2c, sizeof(saved_w2c));

    // 负例：w2c + 0x40 != proj
    const std::uint32_t wrong_w2c = 0x888u;
    std::memcpy(img + k_set_proj_rva - 0x50u + 3u, &wrong_w2c, 4);
    const std::uint32_t wrong_w2c_1 = 0x898u;
    const std::uint32_t wrong_w2c_2 = 0x8A8u;
    const std::uint32_t wrong_w2c_3 = 0x8B8u;
    std::memcpy(img + k_set_proj_rva - 0x40u + 3u, &wrong_w2c_1, 4);
    std::memcpy(img + k_set_proj_rva - 0x30u + 3u, &wrong_w2c_2, 4);
    std::memcpy(img + k_set_proj_rva - 0x20u + 3u, &wrong_w2c_3, 4);
    CHECK(!il2cpp_callsite::extract_native_camera_offsets(base, k_cam_rva, k_proj_setter_rva, bad) &&
              !bad.valid,
          "native_cam_off: w2c+0x40!=proj rejected");
    std::memcpy(img + k_set_proj_rva - 0x60u, saved_w2c, sizeof(saved_w2c));

    // on_camera_enter -> on_render_enter 快照测试（透视 + 正交 + shutdown 清理）
    il2cpp_callsite::set_native_camera_offsets(off);
    il2cpp_callsite::Config cfg;
    cfg.skip_render = true;
    cfg.render_rva = 0x2000;
    cfg.camera_rva = 0x1000;
    cfg.update_cmd_buffer_rva = 0x2000 - 0x70;
    cfg.offsets = {0x24, 0x50, 0x58, 0x68, true};
    const std::uint64_t exe_base = reinterpret_cast<std::uint64_t>(g_base);
    CHECK(il2cpp_callsite::install(exe_base, cfg), "native_snap: install render ok");
    CHECK(il2cpp_callsite::install_camera(exe_base, cfg), "native_snap: install camera ok");

    alignas(16) std::uint8_t inst[0x80] {};
    *reinterpret_cast<std::uint32_t *>(inst + 0x50) = 77;
    *reinterpret_cast<std::uint32_t *>(inst + 0x58) = 1280;
    *reinterpret_cast<std::uint32_t *>(inst + 0x5C) = 720;
    *reinterpret_cast<std::uint32_t *>(inst + 0x68) = 1920;
    *reinterpret_cast<std::uint32_t *>(inst + 0x6C) = 1080;

    alignas(16) std::uint8_t native_cam[0x1000] {};
    alignas(16) std::uint8_t managed_cam[0x100] {};
    *reinterpret_cast<std::uint64_t *>(managed_cam + off.cached_ptr) =
        reinterpret_cast<std::uint64_t>(native_cam);

    const float w2c[16] = {
        -1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 0.995066f, -0.0992157f, 0.0f,
        0.0f, 0.0992157f, 0.995066f, 0.0f,
        0.0f, -5.9704f, 0.595294f, 1.0f,
    };
    std::memcpy(native_cam + off.world_to_cam, w2c, sizeof(w2c));
    float proj[16] {};
    proj[11] = -1.0f;
    proj[15] = 0.0f;
    std::memcpy(native_cam + off.proj, proj, sizeof(proj));
    *reinterpret_cast<float *>(native_cam + off.fov) = 45.0f;
    *reinterpret_cast<float *>(native_cam + off.aspect) = 1.77795f;
    *reinterpret_cast<float *>(native_cam + off.near_clip) = 0.25f;
    *reinterpret_cast<float *>(native_cam + off.far_clip) = 600.0f;

    using camera_fn = void (*)(void *this_ptr, void *camera_ptr);
    const camera_fn cam_fn = reinterpret_cast<camera_fn>(g_camera);
    const render_fn ren_fn = reinterpret_cast<render_fn>(g_render);

    // OnPreCull 先登记 managed_cam，随后 Render 读取当帧原生快照。
    cam_fn(inst, managed_cam);
    ren_fn(inst, nullptr);
    il2cpp_callsite::CapturedParams cp {};
    CHECK(il2cpp_callsite::last_params(cp) && cp.camera.valid,
          "native_snap: perspective snapshot captured");
    CHECK(!cp.camera.orthographic &&
              cp.camera.camera_id == reinterpret_cast<std::uint64_t>(native_cam) &&
              cp.camera.fov_deg == 45.0f && cp.camera.aspect == 1.77795f &&
              cp.camera.near_clip == 0.25f && cp.camera.far_clip == 600.0f &&
              cp.camera.w2c[13] == -5.9704f,
          "native_snap: perspective fields match");

    // 正交投影标记
    proj[11] = 0.0f;
    proj[15] = 1.0f;
    std::memcpy(native_cam + off.proj, proj, sizeof(proj));
    ren_fn(inst, nullptr);
    CHECK(il2cpp_callsite::last_params(cp) && cp.camera.valid && cp.camera.orthographic,
          "native_snap: orthographic detected");

    // shutdown 清理 managed_cam 与 valid 标志：再次重新 install 后未调 cam_fn 前无快照
    il2cpp_callsite::shutdown();
    CHECK(il2cpp_callsite::install(exe_base, cfg), "native_snap: reinstall render ok");
    ren_fn(inst, nullptr);
    CHECK(il2cpp_callsite::last_params(cp) && !cp.camera.valid,
          "native_snap: shutdown cleared native camera state");
    il2cpp_callsite::shutdown();

    VirtualFree(img, 0, MEM_RELEASE);
}

void run_camera_stub_register_and_lockfree_test()
{
    // 2026-12-23（DLSS-G 相机钩子去锁与易失寄存器保存）：
    // 1) 新 build_camera_stub 必须保存/恢复 rcx/rdx/r8/r9 与 xmm0..xmm3，
    //    防止观察者调用破坏被钩函数参数寄存器；
    // 2) capture_floats=false 时跳过 256B 浮点拷贝（camera_ready()==false），
    //    但无锁 8 槽表仍能把 managed_cam 传给 on_render_enter 读取原生快照。
    il2cpp_callsite::shutdown();

    constexpr std::uint32_t k_reg_target_rva = 0x3000;
    std::uint8_t *target = g_base + k_reg_target_rva;
    const std::uint8_t prologue[] = {
        0x41, 0x57,             // push r15
        0x41, 0x56,             // push r14
        0x41, 0x55,             // push r13
        0x41, 0x54,             // push r12
        0x56,                   // push rsi
        0x57,                   // push rdi
        0x53,                   // push rbx
        0x48, 0x83, 0xEC, 0x20, // sub rsp, 0x20
    };
    const std::uint8_t body[] = {
        0x48, 0x89, 0x51, 0x10, // mov [rcx+0x10], rdx
        0x4C, 0x89, 0x41, 0x18, // mov [rcx+0x18], r8
        0x4C, 0x89, 0x49, 0x20, // mov [rcx+0x20], r9
        0x0F, 0x11, 0x41, 0x30, // movups [rcx+0x30], xmm0
        0x0F, 0x11, 0x49, 0x40, // movups [rcx+0x40], xmm1
        0x0F, 0x11, 0x51, 0x50, // movups [rcx+0x50], xmm2
        0x0F, 0x11, 0x59, 0x60, // movups [rcx+0x60], xmm3
        0x48, 0x83, 0xC4, 0x20, // add rsp, 0x20
        0x5B,                   // pop rbx
        0x5F,                   // pop rdi
        0x5E,                   // pop rsi
        0x41, 0x5C,             // pop r12
        0x41, 0x5D,             // pop r13
        0x41, 0x5E,             // pop r14
        0x41, 0x5F,             // pop r15
        0xC3,                   // ret
    };
    std::memcpy(target, prologue, sizeof(prologue));
    std::memcpy(target + sizeof(prologue), body, sizeof(body));
    FlushInstructionCache(GetCurrentProcess(), target, sizeof(prologue) + sizeof(body));

    il2cpp_callsite::Config cfg;
    cfg.skip_render = true;
    cfg.render_rva = 0x2000;
    cfg.camera_rva = k_reg_target_rva;
    cfg.update_cmd_buffer_rva = 0x2000 - 0x70;
    cfg.offsets = {0x24, 0x50, 0x58, 0x68, true};
    const std::uint64_t exe_base = reinterpret_cast<std::uint64_t>(g_base);
    const std::uint64_t calls_before = il2cpp_callsite::camera_call_count();
    CHECK(il2cpp_callsite::install_camera(exe_base, cfg, false),
          "cam_stub: install with capture_floats=false ok");
    CHECK(!il2cpp_callsite::camera_ready(),
          "cam_stub: capture_floats=false skips 256B float copy");

    alignas(16) std::uint8_t reg_sink[0x100] {};
    alignas(16) std::uint8_t dummy_cam[0x40] {};
    using reg_fn = void (*)(void *, void *, std::uint64_t, std::uint64_t);
    const reg_fn fn = reinterpret_cast<reg_fn>(target);
    fn(reg_sink, dummy_cam, 0x1122334455667788ull, 0x99AABBCCDDEEFF00ull);
    std::uint64_t got_rdx = 0, got_r8 = 0, got_r9 = 0;
    std::memcpy(&got_rdx, reg_sink + 0x10, sizeof(got_rdx));
    std::memcpy(&got_r8, reg_sink + 0x18, sizeof(got_r8));
    std::memcpy(&got_r9, reg_sink + 0x20, sizeof(got_r9));
    CHECK(got_rdx == reinterpret_cast<std::uint64_t>(dummy_cam),
          "cam_stub: rdx preserved through observer call");
    CHECK(got_r8 == 0x1122334455667788ull && got_r9 == 0x99AABBCCDDEEFF00ull,
          "cam_stub: r8/r9 preserved through observer call");
    CHECK(il2cpp_callsite::camera_call_count() == calls_before + 1,
          "cam_stub: observer invoked once");

    // Windows x64 按参数位置分配寄存器：arg3 → xmm2、arg4 → xmm3。
    using xmm_fn = void (*)(void *, void *, double, double);
    const xmm_fn xfn = reinterpret_cast<xmm_fn>(target);
    std::memset(reg_sink, 0, sizeof(reg_sink));
    xfn(reg_sink, dummy_cam, 1.5, -2.25);
    double got_xmm2 = 0.0, got_xmm3 = 0.0;
    std::memcpy(&got_xmm2, reg_sink + 0x50, sizeof(got_xmm2));
    std::memcpy(&got_xmm3, reg_sink + 0x60, sizeof(got_xmm3));
    CHECK(got_xmm2 == 1.5 && got_xmm3 == -2.25,
          "cam_stub: xmm2/xmm3 preserved through observer call");
    il2cpp_callsite::shutdown();

    // capture_floats=false 仍通过无锁 8 槽表把 managed_cam 传递到 on_render_enter。
    il2cpp_callsite::NativeCameraOffsets off {};
    off.valid = true;
    off.cached_ptr = 0x10u;
    off.world_to_cam = 0x898u;
    off.proj = 0x8D8u;
    off.fov = 0xA58u;
    off.aspect = 0xEA0u;
    off.near_clip = 0xD90u;
    off.far_clip = 0xD94u;
    il2cpp_callsite::set_native_camera_offsets(off);

    cfg.camera_rva = 0x1000;
    CHECK(il2cpp_callsite::install(exe_base, cfg),
          "cam_stub: install render for lockfree test");
    CHECK(il2cpp_callsite::install_camera(exe_base, cfg, false),
          "cam_stub: install camera with capture_floats=false for lockfree test");
    CHECK(!il2cpp_callsite::camera_ready(),
          "cam_stub: camera_ready false when copy disabled");

    alignas(16) std::uint8_t inst[0x80] {};
    *reinterpret_cast<std::uint32_t *>(inst + 0x50) = 88;
    *reinterpret_cast<std::uint32_t *>(inst + 0x58) = 1280;
    *reinterpret_cast<std::uint32_t *>(inst + 0x5C) = 720;
    *reinterpret_cast<std::uint32_t *>(inst + 0x68) = 1920;
    *reinterpret_cast<std::uint32_t *>(inst + 0x6C) = 1080;

    alignas(16) std::uint8_t native_cam[0x1000] {};
    alignas(16) std::uint8_t managed_cam[0x100] {};
    *reinterpret_cast<std::uint64_t *>(managed_cam + off.cached_ptr) =
        reinterpret_cast<std::uint64_t>(native_cam);
    const float w2c[16] = {
        -1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 0.995066f, -0.0992157f, 0.0f,
        0.0f, 0.0992157f, 0.995066f, 0.0f,
        0.0f, -5.9704f, 0.595294f, 1.0f,
    };
    std::memcpy(native_cam + off.world_to_cam, w2c, sizeof(w2c));
    float proj[16] {};
    proj[11] = -1.0f;
    proj[15] = 0.0f;
    std::memcpy(native_cam + off.proj, proj, sizeof(proj));
    *reinterpret_cast<float *>(native_cam + off.fov) = 45.0f;
    *reinterpret_cast<float *>(native_cam + off.aspect) = 1.77795f;
    *reinterpret_cast<float *>(native_cam + off.near_clip) = 0.25f;
    *reinterpret_cast<float *>(native_cam + off.far_clip) = 600.0f;

    using camera_fn = void (*)(void *, void *);
    const camera_fn cam_fn = reinterpret_cast<camera_fn>(g_camera);
    const render_fn ren_fn = reinterpret_cast<render_fn>(g_render);
    cam_fn(inst, managed_cam);
    ren_fn(inst, nullptr);
    il2cpp_callsite::CapturedParams cp {};
    CHECK(il2cpp_callsite::last_params(cp) && cp.camera.valid &&
              cp.camera.camera_id == reinterpret_cast<std::uint64_t>(native_cam) &&
              cp.camera.fov_deg == 45.0f && cp.camera.near_clip == 0.25f,
          "cam_stub: lockfree slot feeds native snapshot even when float copy disabled");
    CHECK(!il2cpp_callsite::camera_ready(),
          "cam_stub: float copy still skipped after callback");
    CHECK(il2cpp_callsite::native_camera_fault_count() == 0,
          "cam_stub: no faults reading valid native camera");

    // 已激活后二次 install_camera(..., true) 应能重新启用浮点拷贝。
    CHECK(il2cpp_callsite::install_camera(exe_base, cfg, true),
          "cam_stub: second install with capture_floats=true ok");
    cam_fn(inst, managed_cam);
    CHECK(il2cpp_callsite::camera_ready(),
          "cam_stub: second install enables float copy capture");
    il2cpp_callsite::shutdown();

    // 安装失败（无效 rva / 序言不匹配）不应污染 g_camera_copy_enabled。
    il2cpp_callsite::Config bad_cfg = cfg;
    bad_cfg.camera_rva = 0;
    CHECK(!il2cpp_callsite::install_camera(exe_base, bad_cfg, true),
          "cam_stub: bad rva install rejected");
    bad_cfg.camera_rva = 0x2000 + 0x80; // render 中间字节，非合法相机序言
    CHECK(!il2cpp_callsite::install_camera(exe_base, bad_cfg, true),
          "cam_stub: bad prologue install rejected");
    // 失败后用 capture_floats=false 正常安装并调用：若前面失败污染了标志，camera_ready 会变真。
    CHECK(il2cpp_callsite::install_camera(exe_base, cfg, false),
          "cam_stub: install false after failed installs ok");
    cam_fn(inst, managed_cam);
    CHECK(!il2cpp_callsite::camera_ready(),
          "cam_stub: failed installs did not pollute copy flag");
    il2cpp_callsite::shutdown();
}

int main()
{
    std::printf("Il2CppCallSiteHookTest\n");
    setup_pages();
    run_prologue_decoder_tests();
    run_verify_failure();
    run_install_reason_test();
    run_dynamic_offsets_and_bad_offsets_test();
    run_test(false); // observe
    run_test(true);  // skip
    run_shutdown_skip_when_overwritten_test();
    run_per_instance_test();
    run_pending_token_sentinel_test();
    run_camera_hook_test();
    run_synthetic_pe_detect_test();
    run_native_camera_offsets_and_snapshot_test();
    run_camera_stub_register_and_lockfree_test();
    VirtualFree(g_base, 0, MEM_RELEASE);
    std::printf(failures == 0 ? "ALL PASS\n" : "FAILURES: %d\n", failures);
    return failures == 0 ? 0 : 1;
}
