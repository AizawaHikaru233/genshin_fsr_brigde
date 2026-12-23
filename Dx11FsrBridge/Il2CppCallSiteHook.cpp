#include "Il2CppCallSiteHook.h"
#include "PerfProbe.h"

#include <Windows.h>

#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace il2cpp_callsite
{
namespace
{

constexpr std::size_t k_max_patch_len = 24;
constexpr std::size_t k_stub_len = 96;
constexpr std::size_t k_camera_stub_len = 192;
constexpr std::size_t k_projection_patch_len = 16;
constexpr std::size_t k_projection_stub_len = 96;
constexpr std::uint8_t k_projection_head[k_projection_patch_len] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x48, 0x8B, 0xFA, 0x48, 0x8B, 0xD9,
};

// 7.0 序言期望字节（供 scan_render_candidates 与显式 UCB 校验兼容路径使用）
constexpr std::uint8_t k_render_head[12] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53};
constexpr std::uint8_t k_ucb_head[8] = {0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x28};

// ---- 2026-08-26（AA 修复）：相机参数捕获全局（声明须在 shutdown() 之前）----
std::uint8_t *g_camera_render = nullptr;
std::uint8_t g_camera_saved[k_max_patch_len] {};
std::size_t g_camera_patch_len = 0;
std::uint8_t *g_camera_stub = nullptr;
std::atomic_bool g_camera_active { false };
float g_camera_buf[64] {};
std::size_t g_camera_count = 0;
std::atomic_uint64_t g_camera_generation { 0 };
std::mutex g_camera_mutex;
// 2026-12-23（DLSS-G 相机钩子去锁与易失寄存器保存）：仅 ffx12_camera_hook 需要 256B 浮点拷贝；
// 仅 DLSS-G 相机矩阵模式跳过 try_copy_camera 与 g_camera_mutex，并记录调用/异常计数。
std::atomic_bool g_camera_copy_enabled { false };
std::atomic_uint64_t g_camera_calls { 0 };
std::atomic_uint64_t g_native_camera_faults { 0 };

std::uint8_t *g_projection_setter = nullptr;
std::uint8_t g_projection_saved[k_projection_patch_len] {};
std::uint8_t *g_projection_stub = nullptr;
std::atomic_bool g_projection_active { false };
std::atomic<std::uint32_t> g_w2c_offset { 0 };
float g_projection_matrix[16] {};
std::uint64_t g_projection_camera = 0;
void *g_last_native_cam = nullptr;
float g_last_fov_y = 0.0f;
float g_last_near = 0.0f;
float g_last_far = 0.0f;
CameraPose g_camera_pose {};
std::atomic_uint64_t g_projection_generation { 0 };
std::mutex g_projection_mutex;

std::uint8_t *g_render = nullptr;
std::uint8_t g_saved[k_max_patch_len] {};
std::size_t g_render_patch_len = 0;
std::uint8_t *g_stub = nullptr;
std::atomic_bool g_active { false };
FieldOffsets g_offsets {};
std::atomic_uint64_t g_render_calls { 0 };
std::atomic_uint64_t g_params_generation { 0 };
CapturedParams g_params {};
// 2026-08-25：按实例存储（最多 8 个实例；主/UI 各自独立代次与参数）
struct PerInstanceParams
{
    std::uint64_t instance = 0;
    std::uint64_t generation = 0;
    CapturedParams params {};
    RenderToken pending[4] {};
    std::size_t next_pending = 0;
};
PerInstanceParams g_inst_params[8] {};
std::size_t g_inst_count = 0;
std::mutex g_inst_mutex;
// 2026-12-22（DLSS-G 真实相机矩阵）：偏移结构经 atomic_bool acquire/release 发布；
// shutdown() 仅置 valid=false，不非原子抹除结构字段，防在途 stub 数据竞争。
NativeCameraOffsets g_native_camera_offsets {};
std::atomic_bool g_native_camera_valid { false };
// 2026-12-23（DLSS-G 相机钩子去锁与易失寄存器保存）：托管 Camera* 经无锁 8 槽 seqlock 原子表按实例传递，
// 避免 on_camera_enter 抢 g_inst_mutex、on_render_enter 二次加锁与渲染热路径争用。
// 单写者前提：写方为 Unity 主线程 OnPreCull 串行调用，按槽 seq CAS 仅用于与 shutdown() 互斥，
// 不提供多写者并发建槽表；inst/cam 使用 atomic（relaxed）避免 C++20 抽象内存模型数据竞争。
struct AtomicCameraSlot
{
    std::atomic_uint32_t seq { 0 }; // 偶数=稳定，奇数=写入中
    std::atomic_uint64_t inst { 0 };
    std::atomic_uint64_t cam { 0 };
};
AtomicCameraSlot g_cam_slots[8] {};
std::atomic_uint32_t g_cam_slot_rr { 0 };

void record_managed_cam_lockfree(std::uint64_t inst, std::uint64_t cam) noexcept
{
    if (inst == 0)
        return;
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        // 1) 命中已有实例：用 seq CAS 独占写入，避免并发淘汰覆盖他实例。
        for (std::size_t i = 0; i < 8; ++i)
        {
            std::uint32_t s = g_cam_slots[i].seq.load(std::memory_order_acquire);
            if ((s & 1u) != 0u ||
                g_cam_slots[i].inst.load(std::memory_order_relaxed) != inst)
                continue;
            if (!g_cam_slots[i].seq.compare_exchange_strong(
                    s, s + 1u, std::memory_order_acq_rel, std::memory_order_acquire))
                continue;
            std::atomic_thread_fence(std::memory_order_release);
            g_cam_slots[i].cam.store(cam, std::memory_order_relaxed);
            g_cam_slots[i].seq.store(s + 2u, std::memory_order_release);
            return;
        }
        // 2) 空槽写入（inst == 0），seq 发布前读者不会命中。
        for (std::size_t i = 0; i < 8; ++i)
        {
            std::uint32_t s = g_cam_slots[i].seq.load(std::memory_order_acquire);
            if ((s & 1u) != 0u ||
                g_cam_slots[i].inst.load(std::memory_order_relaxed) != 0)
                continue;
            if (!g_cam_slots[i].seq.compare_exchange_strong(
                    s, s + 1u, std::memory_order_acq_rel, std::memory_order_acquire))
                continue;
            std::atomic_thread_fence(std::memory_order_release);
            g_cam_slots[i].inst.store(inst, std::memory_order_relaxed);
            g_cam_slots[i].cam.store(cam, std::memory_order_relaxed);
            g_cam_slots[i].seq.store(s + 2u, std::memory_order_release);
            return;
        }
        // 3) 表满：轮转覆盖一个槽位。
        const std::uint32_t idx = g_cam_slot_rr.fetch_add(1u, std::memory_order_relaxed) & 7u;
        std::uint32_t s = g_cam_slots[idx].seq.load(std::memory_order_acquire);
        if ((s & 1u) == 0u &&
            g_cam_slots[idx].seq.compare_exchange_strong(
                s, s + 1u, std::memory_order_acq_rel, std::memory_order_acquire))
        {
            std::atomic_thread_fence(std::memory_order_release);
            g_cam_slots[idx].inst.store(inst, std::memory_order_relaxed);
            g_cam_slots[idx].cam.store(cam, std::memory_order_relaxed);
            g_cam_slots[idx].seq.store(s + 2u, std::memory_order_release);
            return;
        }
    }
}

std::uint64_t lookup_managed_cam_lockfree(std::uint64_t inst) noexcept
{
    if (inst == 0)
        return 0;
    for (std::size_t i = 0; i < 8; ++i)
    {
        const std::uint32_t s1 = g_cam_slots[i].seq.load(std::memory_order_acquire);
        if ((s1 & 1u) != 0u ||
            g_cam_slots[i].inst.load(std::memory_order_relaxed) != inst)
            continue;
        const std::uint64_t cam = g_cam_slots[i].cam.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        const std::uint32_t s2 = g_cam_slots[i].seq.load(std::memory_order_acquire);
        // 单写者下并发写仅来自 shutdown()：冲突时直接跳过返回 0（退回单位阵）为预期 fail-open，不自旋。
        if (s1 == s2)
            return cam;
    }
    return 0;
}
// pending 环形槽溢出计数（4 槽满时覆盖最旧 token 是静默的）。
// 每次"该槽位已有未消费 token 却被覆盖"时 +1；桥侧可据此判断环形是否不足。
std::atomic_uint64_t g_pending_overflow { 0 };
// 2026-12-19（1.0/超采样最小验证）：尺寸变化观测回调（默认空，仅桥安装时注册）。
std::atomic<SizeChangeCallback> g_size_change_cb { nullptr };

// 纯 SEH helper（无 C++ 栈展开对象，防 MSVC C2712）：从托管 Camera* 经 m_CachedPtr 读取原生快照。
static bool try_read_native_camera_snapshot(std::uint64_t managed_cam,
                                            const NativeCameraOffsets &off,
                                            NativeCameraSnapshot &out) noexcept
{
    out = NativeCameraSnapshot {};
    if (managed_cam < 0x10000ull || !off.valid)
        return false;
    __try
    {
        const auto *mc = reinterpret_cast<const std::uint8_t *>(managed_cam);
        std::uint64_t native_ptr = 0;
        std::memcpy(&native_ptr, mc + off.cached_ptr, sizeof(native_ptr));
        if (native_ptr < 0x10000ull)
            return false;
        const auto *nc = reinterpret_cast<const std::uint8_t *>(native_ptr);
        std::memcpy(out.w2c, nc + off.world_to_cam, sizeof(out.w2c));
        float p11 = 0.0f;
        float p15 = 0.0f;
        std::memcpy(&p11, nc + off.proj + 11u * sizeof(float), sizeof(p11));
        std::memcpy(&p15, nc + off.proj + 15u * sizeof(float), sizeof(p15));
        const float ap15 = (p15 < 0.0f) ? -p15 : p15;
        const float d_p11 = (p11 + 1.0f < 0.0f) ? -(p11 + 1.0f) : (p11 + 1.0f);
        // 反向比较确保 p11/p15 为 NaN 时也判为正交/不可用，fail-closed 退回单位阵。
        out.orthographic = (!(ap15 <= 0.5f) || !(d_p11 <= 0.1f));
        std::memcpy(&out.fov_deg, nc + off.fov, sizeof(out.fov_deg));
        std::memcpy(&out.aspect, nc + off.aspect, sizeof(out.aspect));
        std::memcpy(&out.near_clip, nc + off.near_clip, sizeof(out.near_clip));
        std::memcpy(&out.far_clip, nc + off.far_clip, sizeof(out.far_clip));
        out.camera_id = native_ptr;
        out.valid = true;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        g_native_camera_faults.fetch_add(1u, std::memory_order_relaxed);
        out = NativeCameraSnapshot {};
        return false;
    }
}

// 由 stub 调用的计数 + 参数捕获入口（rcx=this, rdx=context）。
// 字段偏移（7.0，getter 字节实证）：jitter Vector2@0x24, m_FrameIndex int@0x50,
// m_RenderSize Vector2Int@0x58, m_DisplaySize Vector2Int@0x68。
__declspec(noinline) void on_render_enter(void *this_ptr, void *context_ptr)
{
    // 【诊断】PerfProbe：il2cpp render 入口观察者整体（每帧级，2×QPC 可忽略）。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    perf_probe::Scope perf_scope(perf_probe::Segment::il2cpp_observer);
#endif
    const std::uint64_t calls =
        g_render_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (this_ptr != nullptr && g_offsets.valid)
    {
        const auto *p = static_cast<const std::uint8_t *>(this_ptr);
        CapturedParams cp {};
        cp.instance = reinterpret_cast<std::uint64_t>(this_ptr);
        cp.context = reinterpret_cast<std::uint64_t>(context_ptr);
        std::memcpy(&cp.render_w, p + g_offsets.render_size, 4);
        std::memcpy(&cp.render_h, p + g_offsets.render_size + 4, 4);
        std::memcpy(&cp.display_w, p + g_offsets.display_size, 4);
        std::memcpy(&cp.display_h, p + g_offsets.display_size + 4, 4);
        std::memcpy(&cp.frame_index, p + g_offsets.frame_index, 4);
        std::memcpy(&cp.jitter_x, p + g_offsets.jitter, 4);
        std::memcpy(&cp.jitter_y, p + g_offsets.jitter + 4, 4);
        // 2026-12-21（修复 MLFI 跨线程相机位姿失步）：在 Unity 主线程 FFX_FSR2::Render 入口当场快照
        // CameraPose（含实时 [native_cam + w2c_off] 与投影 near/far/fov）并随 RenderToken 传递，
        // 避免渲染线程滞后 1~2 帧读取主线程下一帧矩阵或遭遇跨线程撕裂读。
        // 锁序：必须在取 g_inst_mutex 之前完成，绝不与 g_projection_mutex 嵌套。
        (void)il2cpp_callsite::latest_camera_pose(cp.camera_pose);
        // 2026-12-22（DLSS-G 真实相机矩阵）：实测 OnPreCull 时 m_WorldToCameraMatrix 仍是上一帧，
        // 到 FFX_FSR2::Render 才刷新为当帧最新值。managed_cam 经无锁 8 槽原子表读取（不抢 g_inst_mutex），
        // 原生快照在锁外经纯 SEH 读取。
        if (g_native_camera_valid.load(std::memory_order_acquire))
        {
            const NativeCameraOffsets cam_off = g_native_camera_offsets;
            const std::uint64_t managed_cam = lookup_managed_cam_lockfree(cp.instance);
            if (managed_cam != 0u)
                (void)try_read_native_camera_snapshot(managed_cam, cam_off, cp.camera);
        }
        // 按实例记录（保持全局兼容 + 每实例代次）
        //
        // ⚠️ 数据竞争修复（2026-09-19）：
        // 旧实现把 `g_params = cp` 与代次自增放在**锁外**（本行之前），而读方
        // last_params() / last_params_for() 在锁外读 `g_params` → 撕裂读
        // （读到一半新一半旧的 CapturedParams，导致 render/display 尺寸与
        // jitter 来自不同帧）。现在**统一在 g_inst_mutex 内**写全局快照。
        //
        // 为什么复用 g_inst_mutex 而不是新开 g_params_mutex：本函数**先**持
        // g_inst_mutex，读方 last_params_for() 也在 g_inst_mutex 内读全局快照。
        // 若为全局快照另开一把锁，就会出现"读方持 A 求 B、写方持 B 求 A"的
        // **锁序反转**。共用一把锁可保证锁序唯一。
        bool notify_size_change = false;
        {
            std::lock_guard lock(g_inst_mutex);
            const std::uint64_t generation =
                g_params_generation.fetch_add(1, std::memory_order_release) + 1;
            g_params = cp;
            const std::uint64_t inst = cp.instance;
            std::size_t slot = g_inst_count;
            for (std::size_t i = 0; i < g_inst_count; ++i)
            {
                if (g_inst_params[i].instance == inst)
                {
                    slot = i;
                    break;
                }
            }
            if (slot >= 8)
            {
                // 超过容量：LRU 覆盖最旧的（用 generation 最小者）
                std::size_t oldest = 0;
                for (std::size_t i = 1; i < 8; ++i)
                    if (g_inst_params[i].generation < g_inst_params[oldest].generation)
                        oldest = i;
                slot = oldest;
            }
            else if (slot == g_inst_count)
            {
                ++g_inst_count;
            }
            const bool is_new_inst = (g_inst_params[slot].instance != inst);
            if (is_new_inst)
                g_inst_params[slot] = PerInstanceParams {};
            PerInstanceParams &entry = g_inst_params[slot];
            notify_size_change = is_new_inst ||
                entry.params.render_w != cp.render_w ||
                entry.params.render_h != cp.render_h ||
                entry.params.display_w != cp.display_w ||
                entry.params.display_h != cp.display_h;
            entry.instance = inst;
            entry.generation = generation;
            entry.params = cp;
            RenderToken &token = entry.pending[entry.next_pending];
            // 溢出可观测：该槽位若已存在未消费的 token（generation != 0
            // 且非本次），说明 4 槽环形不足，旧实现会静默覆盖 → 桥侧表现为
            // "某代次永远等不到 token"。这里计数，让情形可诊断而非静默。
            if (token.generation != 0 && token.generation != generation)
                g_pending_overflow.fetch_add(1, std::memory_order_relaxed);
            token.params = cp;
            token.generation = generation;
            token.capture_tick = GetTickCount64();
            entry.next_pending = (entry.next_pending + 1u) % 4u;
        }
        // 锁外触发回调：绝不在持锁期间做日志 I/O。
        if (notify_size_change)
        {
            const SizeChangeCallback cb = g_size_change_cb.load(std::memory_order_acquire);
            if (cb != nullptr)
                cb(cp.instance, cp.render_w, cp.render_h, cp.display_w, cp.display_h, calls);
        }
    }
}

void write_u64(std::uint8_t *dst, std::uint64_t value)
{
    std::memcpy(dst, &value, 8);
}

// 构建 observe/skip 两种 stub。
//
// 2026-09-19：旧签名 `bool build_stub(...)` **恒 return true** ——
// 唯一的调用点也忽略返回值，失败分支不可达。但"恒成功"并非事实：stub 长度是
// 按序言长度算出来的，若 k_patch_len 或指令序列变化而 k_stub_len 未同步，
// 下面的 `while (p < k_stub_len)` 填充循环**不会**报错，反而会静默写出界。
//
// 因此改为 void + **编译期断言**（比运行时 bool 更强，且零运行时成本）：
// 让"stub 放不下"在**编译期**就失败，而不是留一个永远为 true 的返回值。
void build_stub(bool skip_render, std::uint8_t *render, std::uint8_t *stub, std::size_t patch_len)
{
    // 逐项长度（与下方指令序列一一对应，改动时编译器会强制同步）
    constexpr std::size_t k_prologue = 4 + 5 + 5 + 10 + 2;   // sub rsp / 两次 save / mov rax+call rax
    constexpr std::size_t k_observe_extra_max = 5 + 5 + 4 + k_max_patch_len + 10 + 2;
    constexpr std::size_t k_skip_extra = 4 + 1;
    static_assert(k_prologue + k_observe_extra_max <= k_stub_len,
                  "observe stub 超出 k_stub_len —— 同步调整 k_stub_len");
    static_assert(k_prologue + k_skip_extra <= k_stub_len,
                  "skip stub 超出 k_stub_len —— 同步调整 k_stub_len");
    const std::uint64_t counter = reinterpret_cast<std::uint64_t>(&on_render_enter);
    std::size_t p = 0;
    // Reserve shadow space plus two private save slots.  The earlier +0x18
    // slot sat inside the callee's shadow space and could be overwritten by
    // on_render_enter once token bookkeeping added further calls.
    // sub rsp, 0x38
    stub[p++] = 0x48; stub[p++] = 0x83; stub[p++] = 0xEC; stub[p++] = 0x38;
    // mov [rsp+0x20], rcx  (private save slot after 32-byte shadow space)
    stub[p++] = 0x48; stub[p++] = 0x89; stub[p++] = 0x4C; stub[p++] = 0x24; stub[p++] = 0x20;
    // mov [rsp+0x28], rdx
    stub[p++] = 0x48; stub[p++] = 0x89; stub[p++] = 0x54; stub[p++] = 0x24; stub[p++] = 0x28;
    // mov rax, on_render_enter; call rax
    stub[p++] = 0x48; stub[p++] = 0xB8; write_u64(stub + p, counter); p += 8;
    stub[p++] = 0xFF; stub[p++] = 0xD0;
    if (!skip_render)
    {
        // mov rcx, [rsp+0x20]; mov rdx, [rsp+0x28]
        stub[p++] = 0x48; stub[p++] = 0x8B; stub[p++] = 0x4C; stub[p++] = 0x24; stub[p++] = 0x20;
        stub[p++] = 0x48; stub[p++] = 0x8B; stub[p++] = 0x54; stub[p++] = 0x24; stub[p++] = 0x28;
        // add rsp, 0x38
        stub[p++] = 0x48; stub[p++] = 0x83; stub[p++] = 0xC4; stub[p++] = 0x38;
        // 原序言
        std::memcpy(stub + p, g_saved, patch_len);
        p += patch_len;
        // mov rax, render+patch_len; jmp rax
        stub[p++] = 0x48; stub[p++] = 0xB8;
        write_u64(stub + p, reinterpret_cast<std::uint64_t>(render) + patch_len);
        p += 8;
        stub[p++] = 0xFF; stub[p++] = 0xE0;
    }
    else
    {
        // add rsp, 0x38; ret（void 方法，直接返回）
        stub[p++] = 0x48; stub[p++] = 0x83; stub[p++] = 0xC4; stub[p++] = 0x38;
        stub[p++] = 0xC3;
    }
    while (p < k_stub_len)
        stub[p++] = 0x90; // nop 填充
}

} // namespace

// RVA 自动识别：扫描 exe 代码段（BaseOfCode..SizeOfCode）找 render 序言
// （k_render_head）且在 render_rva - ucb_rva 偏移处为 ucb 序言（k_ucb_head）的候选。
// 返回候选 RVA（供配置对齐——国际服/版本更新偏移不同）。
std::vector<std::uint32_t> scan_render_candidates(std::uint64_t exe_base,
                                                  std::uint32_t render_rva, std::uint32_t ucb_rva)
{
    std::vector<std::uint32_t> candidates;
    if (exe_base == 0 || render_rva <= ucb_rva)
        return candidates;
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(exe_base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return candidates;
    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(exe_base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return candidates;
    const std::size_t text_size = nt->OptionalHeader.SizeOfCode;
    if (text_size == 0 || text_size > (1u << 30))
        return candidates;
    const std::uint8_t *text = reinterpret_cast<const std::uint8_t *>(exe_base + nt->OptionalHeader.BaseOfCode);
    const std::ptrdiff_t ucb_delta = static_cast<std::ptrdiff_t>(render_rva) - static_cast<std::ptrdiff_t>(ucb_rva);
    for (std::size_t i = 0; i + sizeof(k_render_head) <= text_size; ++i)
    {
        if (std::memcmp(text + i, k_render_head, sizeof(k_render_head)) != 0)
            continue;
        // ucb 在 render 上方 ucb_delta 处（text 偏移 = i - ucb_delta）
        if (i < static_cast<std::size_t>(ucb_delta))
            continue;
        const std::size_t ucb_off = i - static_cast<std::size_t>(ucb_delta);
        if (ucb_off + sizeof(k_ucb_head) > text_size)
            continue;
        if (std::memcmp(text + ucb_off, k_ucb_head, sizeof(k_ucb_head)) != 0)
            continue;
        // 配对命中：render 在 ucb 上方 ucb_delta 处（与国服相对布局一致）
        candidates.push_back(static_cast<std::uint32_t>(nt->OptionalHeader.BaseOfCode + i));
        if (candidates.size() >= 8)
            break;
    }
    return candidates;
}

// 失败路径统一出口（2026-09-23）：
// 记录原因供调用点如实上报，并保证 `false` 的语义不变。
// 本 TU 不依赖 BridgeLogger（测试目标只编译本 cpp），故只写 out 参数、不记日志。
namespace
{
bool fail_install(const char *reason, const char **out_reason)
{
    if (out_reason != nullptr)
        *out_reason = reason;
    return false;
}

// 无 C++ 栈展开对象的 SEH 读取与解码 helper（避免 MSVC C2712）
bool safe_copy_bytes(const void *src, void *dst, std::size_t len)
{
    if (src == nullptr || dst == nullptr || len == 0)
        return false;
    __try
    {
        std::memcpy(dst, src, len);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool safe_head_match(const std::uint8_t *p, const std::uint8_t *expected, std::size_t n)
{
    if (p == nullptr || expected == nullptr || n == 0)
        return false;
    __try
    {
        return std::memcmp(p, expected, n) == 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

std::size_t safe_decode_prologue_len(const std::uint8_t *code, std::size_t avail,
                                     std::size_t min_len, std::size_t max_len)
{
    if (code == nullptr)
        return 0;
    __try
    {
        return decode_safe_prologue_len(code, avail, min_len, max_len);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}

bool safe_scan_rvas_chunk(const std::uint64_t *ptrs, std::size_t count,
                          std::uint64_t il2_lo_va, std::uint64_t il2_hi_va,
                          std::uint64_t exe_base,
                          std::uint32_t *out_rvas, std::size_t out_cap, std::size_t &out_count)
{
    out_count = 0;
    __try
    {
        for (std::size_t i = 0; i < count; ++i)
        {
            const std::uint64_t v = ptrs[i];
            if (v >= il2_lo_va && v < il2_hi_va && out_count < out_cap)
                out_rvas[out_count++] = static_cast<std::uint32_t>(v - exe_base);
        }
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool is_readable_range(std::uintptr_t addr, std::size_t len, bool require_exec)
{
    if (addr == 0 || len == 0)
        return false;
    std::uintptr_t cur = addr;
    const std::uintptr_t end = addr + len;
    if (end < addr)
        return false;
    while (cur < end)
    {
        MEMORY_BASIC_INFORMATION mbi {};
        if (VirtualQuery(reinterpret_cast<const void *>(cur), &mbi, sizeof(mbi)) != sizeof(mbi) ||
            mbi.RegionSize == 0)
            return false;
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0)
            return false;
        const DWORD mask = require_exec
            ? (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)
            : (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
               PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY);
        if ((mbi.Protect & mask) == 0)
            return false;
        const std::uintptr_t region_end =
            reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (region_end <= cur)
            return false;
        cur = region_end;
    }
    return true;
}

bool read_committed_range(std::uint64_t exe_base, std::uint32_t rva, std::size_t size,
                          bool require_exec, std::vector<std::uint8_t> &out)
{
    out.clear();
    if (exe_base == 0 || size == 0)
        return false;
    const std::uintptr_t addr = static_cast<std::uintptr_t>(exe_base + rva);
    if (!is_readable_range(addr, size, require_exec))
        return false;
    out.resize(size);
    if (!safe_copy_bytes(reinterpret_cast<const void *>(addr), out.data(), size))
    {
        out.clear();
        return false;
    }
    return true;
}

// 解析 ModR/M 内存操作数 [reg+disp8/disp32]（排除 rsp/rbp 与 RIP 相对）
bool decode_disp_mem_operand(const std::uint8_t *code, std::size_t len, std::size_t modrm_pos,
                             std::uint8_t rex, std::uint8_t &out_base_reg,
                             std::uint32_t &out_disp, std::size_t &out_after_pos)
{
    if (modrm_pos >= len)
        return false;
    const std::uint8_t modrm = code[modrm_pos];
    const std::uint8_t mod = (modrm >> 6) & 3u;
    const std::uint8_t rm = modrm & 7u;
    if (mod != 1u && mod != 2u)
        return false;
    // rm == 4 是 SIB（rsp/r12），排除；非 REX.B 时的 rm == 5 是 rbp，排除
    if (rm == 4u)
        return false;
    const std::uint8_t rex_b = (rex & 0x01u);
    if (rex_b == 0u && rm == 5u)
        return false;

    std::int32_t disp = 0;
    if (mod == 1u)
    {
        if (modrm_pos + 1 >= len)
            return false;
        disp = static_cast<std::int8_t>(code[modrm_pos + 1]);
        out_after_pos = modrm_pos + 2;
    }
    else
    {
        if (modrm_pos + 4 >= len)
            return false;
        std::memcpy(&disp, code + modrm_pos + 1, 4);
        out_after_pos = modrm_pos + 5;
    }
    if (disp < 0x10 || disp > 0x200 || (disp % 4) != 0)
        return false;
    out_base_reg = static_cast<std::uint8_t>(rm | (rex_b << 3));
    out_disp = static_cast<std::uint32_t>(disp);
    return true;
}

int parse_callsite_imm(const std::uint8_t *code, std::size_t call_offset)
{
    if (call_offset >= 2 && (code[call_offset - 2] == 0x31 || code[call_offset - 2] == 0x33) &&
        code[call_offset - 1] == 0xD2)
        return 0;
    if (call_offset >= 2 && code[call_offset - 2] == 0xB2)
        return static_cast<int>(code[call_offset - 1]);
    if (call_offset >= 5 && code[call_offset - 5] == 0xBA)
    {
        std::int32_t imm = 0;
        std::memcpy(&imm, code + call_offset - 4, 4);
        return static_cast<int>(imm);
    }
    return -1;
}

// 从 ConfigureJitteredProjectionMatrix 函数体动态提取 m_FrameIndex / m_RenderSize / jitter
bool extract_camera_offsets(const std::vector<std::uint8_t> &code,
                            std::uint32_t &out_frame_index,
                            std::uint32_t &out_render_size,
                            std::uint32_t &out_jitter)
{
    out_frame_index = 0;
    out_render_size = 0;
    out_jitter = 0;
    const std::size_t n = code.size();
    if (n < 16)
        return false;

    // 1) m_FrameIndex：同一偏移在函数内同时出现 32 位 load (8B) 与 32 位 store (89，非 REX.W)
    std::vector<std::uint32_t> loads;
    std::vector<std::uint32_t> stores;
    for (std::size_t i = 0; i + 2 < n; ++i)
    {
        std::uint8_t rex = 0;
        std::size_t op_pos = i;
        if ((code[i] & 0xF0u) == 0x40u)
        {
            rex = code[i];
            op_pos = i + 1;
        }
        if (op_pos + 1 >= n)
            continue;
        const std::uint8_t op = code[op_pos];
        if (op != 0x8B && op != 0x89)
            continue;
        if (op == 0x89 && (rex & 0x08u) != 0u)
            continue; // 64 位写（如 jitter 整体写入），不是 int32 store
        std::uint8_t base_reg = 0;
        std::uint32_t disp = 0;
        std::size_t after = 0;
        if (!decode_disp_mem_operand(code.data(), n, op_pos + 1, rex, base_reg, disp, after))
            continue;
        if (op == 0x8B)
            loads.push_back(disp);
        else
            stores.push_back(disp);
    }
    std::vector<std::uint32_t> frame_hits;
    for (const std::uint32_t d : loads)
    {
        if (std::find(stores.begin(), stores.end(), d) != stores.end() &&
            std::find(frame_hits.begin(), frame_hits.end(), d) == frame_hits.end())
            frame_hits.push_back(d);
    }
    if (frame_hits.size() != 1)
        return false;
    out_frame_index = frame_hits[0];

    // 2) m_RenderSize 与 jitter：定位 cvtdq2ps (0F 5B) + divps (0F 5E)
    std::vector<std::uint32_t> render_size_hits;
    std::vector<std::uint32_t> jitter_hits;
    for (std::size_t i = 0; i + 2 < n; ++i)
    {
        if (code[i] != 0x0F || code[i + 1] != 0x5B)
            continue;
        // 往后 64B 内找 divps (0F 5E)
        std::size_t divps_pos = 0;
        for (std::size_t j = i + 2; j + 2 < n && j <= i + 64; ++j)
        {
            if (code[j] == 0x0F && code[j + 1] == 0x5E)
            {
                divps_pos = j;
                break;
            }
        }
        if (divps_pos == 0)
            continue;

        // 往前 48B 内找 movsd (F2 [REX] 0F 10) 或 movq (F3 [REX] 0F 7E)
        const std::size_t rs_lo = (i >= 48) ? (i - 48) : 0;
        for (std::size_t j = rs_lo; j + 4 < i; ++j)
        {
            const std::uint8_t pfx = code[j];
            if (pfx != 0xF2 && pfx != 0xF3)
                continue;
            std::uint8_t rex = 0;
            std::size_t k = j + 1;
            if ((code[k] & 0xF0u) == 0x40u)
            {
                rex = code[k];
                ++k;
            }
            if (k + 2 >= i)
                continue;
            const bool is_movsd = (pfx == 0xF2 && code[k] == 0x0F && code[k + 1] == 0x10);
            const bool is_movq = (pfx == 0xF3 && code[k] == 0x0F && code[k + 1] == 0x7E);
            if (!is_movsd && !is_movq)
                continue;
            std::uint8_t base_reg = 0;
            std::uint32_t disp = 0;
            std::size_t after = 0;
            if (decode_disp_mem_operand(code.data(), n, k + 2, rex, base_reg, disp, after))
            {
                if (std::find(render_size_hits.begin(), render_size_hits.end(), disp) == render_size_hits.end())
                    render_size_hits.push_back(disp);
            }
        }

        // divps 后 48B 内找 mov [this+disp], r64 (48/49/4C/4D 89 /r) 或 movsd/movq [this+disp], xmm
        const std::size_t jit_hi = (divps_pos + 48 < n) ? (divps_pos + 48) : n;
        for (std::size_t j = divps_pos + 2; j + 3 < jit_hi; ++j)
        {
            if ((code[j] == 0x48 || code[j] == 0x49 || code[j] == 0x4C || code[j] == 0x4D) &&
                code[j + 1] == 0x89)
            {
                std::uint8_t base_reg = 0;
                std::uint32_t disp = 0;
                std::size_t after = 0;
                if (decode_disp_mem_operand(code.data(), n, j + 2, code[j], base_reg, disp, after))
                {
                    if (std::find(jitter_hits.begin(), jitter_hits.end(), disp) == jitter_hits.end())
                        jitter_hits.push_back(disp);
                }
            }
            else if (code[j] == 0xF2 || code[j] == 0x66)
            {
                std::uint8_t rex = 0;
                std::size_t k = j + 1;
                if (k < jit_hi && (code[k] & 0xF0u) == 0x40u)
                {
                    rex = code[k];
                    ++k;
                }
                if (k + 2 >= jit_hi)
                    continue;
                const bool is_movsd_st = (code[j] == 0xF2 && code[k] == 0x0F && code[k + 1] == 0x11);
                const bool is_movq_st = (code[j] == 0x66 && code[k] == 0x0F && code[k + 1] == 0xD6);
                if (!is_movsd_st && !is_movq_st)
                    continue;
                std::uint8_t base_reg = 0;
                std::uint32_t disp = 0;
                std::size_t after = 0;
                if (decode_disp_mem_operand(code.data(), n, k + 2, rex, base_reg, disp, after))
                {
                    if (std::find(jitter_hits.begin(), jitter_hits.end(), disp) == jitter_hits.end())
                        jitter_hits.push_back(disp);
                }
            }
        }
    }
    if (render_size_hits.size() != 1 || jitter_hits.size() != 1)
        return false;
    out_render_size = render_size_hits[0];
    out_jitter = jitter_hits[0];
    return true;
}

// 从 FFX_FSR2::Render 函数体匹配 mov r32, 0x19 + cmove 并动态提取 m_DisplaySize
bool match_render_and_display_size(const std::vector<std::uint8_t> &code,
                                   std::uint32_t frame_index_off,
                                   std::uint32_t render_size_off,
                                   std::uint32_t jitter_off,
                                   std::uint32_t &out_display_size)
{
    out_display_size = 0;
    const std::size_t n = code.size();
    if (n < 16)
        return false;

    bool has_mov19_cmove = false;
    for (std::size_t i = 0; i + 6 < n; ++i)
    {
        std::size_t mov_end = 0;
        if (code[i] >= 0xB8 && code[i] <= 0xBF &&
            code[i + 1] == 0x19 && code[i + 2] == 0x00 && code[i + 3] == 0x00 && code[i + 4] == 0x00)
        {
            mov_end = i + 5;
        }
        else if (i + 7 < n && code[i] == 0x41 && code[i + 1] >= 0xB8 && code[i + 1] <= 0xBF &&
                 code[i + 2] == 0x19 && code[i + 3] == 0x00 && code[i + 4] == 0x00 && code[i + 5] == 0x00)
        {
            mov_end = i + 6;
        }
        if (mov_end == 0)
            continue;
        for (std::size_t j = mov_end; j + 2 < n && j <= mov_end + 32; ++j)
        {
            if (code[j] == 0x0F && code[j + 1] == 0x44)
            {
                has_mov19_cmove = true;
                break;
            }
        }
        if (has_mov19_cmove)
            break;
    }
    if (!has_mov19_cmove)
        return false;

    // 匹配成对连续 32 位加载 [reg+disp] / [reg+disp+4]（同基址寄存器，排除 rsp/rbp 与已知偏移）
    struct LoadSite
    {
        std::size_t pos;
        std::uint8_t base_reg;
        std::uint32_t disp;
    };
    std::vector<LoadSite> load_sites;
    for (std::size_t i = 0; i + 2 < n; ++i)
    {
        std::uint8_t rex = 0;
        std::size_t op_pos = i;
        if ((code[i] & 0xF0u) == 0x40u)
        {
            rex = code[i];
            op_pos = i + 1;
        }
        if (op_pos + 1 >= n || code[op_pos] != 0x8B || (rex & 0x08u) != 0u)
            continue;
        std::uint8_t base_reg = 0;
        std::uint32_t disp = 0;
        std::size_t after = 0;
        if (!decode_disp_mem_operand(code.data(), n, op_pos + 1, rex, base_reg, disp, after))
            continue;
        load_sites.push_back({i, base_reg, disp});
    }

    std::vector<std::uint32_t> display_hits;
    for (std::size_t a = 0; a < load_sites.size(); ++a)
    {
        const LoadSite &s1 = load_sites[a];
        if (s1.disp == frame_index_off || s1.disp == render_size_off || s1.disp == jitter_off)
            continue;
        for (std::size_t b = a + 1; b < load_sites.size(); ++b)
        {
            const LoadSite &s2 = load_sites[b];
            if (s2.pos - s1.pos > 64)
                break;
            if (s2.base_reg == s1.base_reg && s2.disp == s1.disp + 4u)
            {
                if (std::find(display_hits.begin(), display_hits.end(), s1.disp) == display_hits.end())
                    display_hits.push_back(s1.disp);
            }
        }
    }
    if (display_hits.size() != 1)
        return false;
    out_display_size = display_hits[0];
    return true;
}

bool collect_il2cpp_rvas(std::uint64_t exe_base, std::uint64_t &out_il2_va,
                         std::uint64_t &out_il2_end, std::vector<std::uint32_t> &out_rvas,
                         std::uint64_t *out_image_size = nullptr)
{
    out_il2_va = 0;
    out_il2_end = 0;
    if (out_image_size != nullptr)
        *out_image_size = 0;
    out_rvas.clear();
    if (exe_base == 0)
        return false;

    IMAGE_DOS_HEADER dos {};
    if (!safe_copy_bytes(reinterpret_cast<const void *>(exe_base), &dos, sizeof(dos)) ||
        dos.e_magic != IMAGE_DOS_SIGNATURE)
        return false;
    IMAGE_NT_HEADERS64 nt {};
    if (!safe_copy_bytes(reinterpret_cast<const void *>(exe_base + dos.e_lfanew), &nt, sizeof(nt)) ||
        nt.Signature != IMAGE_NT_SIGNATURE || nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt.OptionalHeader.SizeOfImage == 0)
        return false;
    if (out_image_size != nullptr)
        *out_image_size = nt.OptionalHeader.SizeOfImage;

    const std::uint16_t num_sec = nt.FileHeader.NumberOfSections;
    if (num_sec == 0 || num_sec > 96)
        return false;
    const std::uint64_t sec_off =
        static_cast<std::uint64_t>(dos.e_lfanew) + FIELD_OFFSET(IMAGE_NT_HEADERS64, OptionalHeader) +
        nt.FileHeader.SizeOfOptionalHeader;
    std::vector<IMAGE_SECTION_HEADER> secs(num_sec);
    if (!safe_copy_bytes(reinterpret_cast<const void *>(exe_base + sec_off),
                         secs.data(), num_sec * sizeof(IMAGE_SECTION_HEADER)))
        return false;

    struct DataSec { std::uint64_t va, size; };
    std::vector<DataSec> data_secs;
    for (const IMAGE_SECTION_HEADER &s : secs)
    {
        char name[9] {};
        std::memcpy(name, s.Name, 8);
        if (std::strcmp(name, "il2cpp") == 0)
        {
            out_il2_va = s.VirtualAddress;
            out_il2_end = out_il2_va + s.Misc.VirtualSize;
        }
        else if ((s.Characteristics & IMAGE_SCN_MEM_READ) != 0 &&
                 !(s.Characteristics & IMAGE_SCN_MEM_EXECUTE) &&
                 (std::strcmp(name, ".rdata") == 0 || std::strcmp(name, ".data") == 0))
        {
            data_secs.push_back({s.VirtualAddress, s.Misc.VirtualSize});
        }
    }
    if (out_il2_va == 0 || out_il2_end <= out_il2_va || data_secs.empty())
        return false;

    const std::uint64_t il2_lo_va = exe_base + out_il2_va;
    const std::uint64_t il2_hi_va = exe_base + out_il2_end;
    constexpr std::size_t k_chunk_u64 = 4096;
    std::uint32_t chunk_rvas[k_chunk_u64] {};

    for (const DataSec &ds : data_secs)
    {
        std::uintptr_t cur = static_cast<std::uintptr_t>(exe_base + ds.va);
        const std::uintptr_t end = cur + static_cast<std::size_t>(ds.size);
        while (cur < end)
        {
            MEMORY_BASIC_INFORMATION mbi {};
            if (VirtualQuery(reinterpret_cast<const void *>(cur), &mbi, sizeof(mbi)) != sizeof(mbi) ||
                mbi.RegionSize == 0)
                break;
            const std::uintptr_t reg_lo = (std::max)(cur, reinterpret_cast<std::uintptr_t>(mbi.BaseAddress));
            const std::uintptr_t reg_hi = (std::min)(
                end, reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize);
            cur = reg_hi;
            const bool readable = (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
            if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0 ||
                !readable || reg_hi <= reg_lo)
                continue;

            const std::size_t total_u64 = static_cast<std::size_t>(reg_hi - reg_lo) / 8u;
            const auto *ptrs = reinterpret_cast<const std::uint64_t *>(reg_lo);
            for (std::size_t off = 0; off < total_u64; off += k_chunk_u64)
            {
                const std::size_t n = (std::min)(k_chunk_u64, total_u64 - off);
                std::size_t found = 0;
                if (safe_scan_rvas_chunk(ptrs + off, n, il2_lo_va, il2_hi_va, exe_base,
                                         chunk_rvas, k_chunk_u64, found) && found > 0)
                {
                    out_rvas.insert(out_rvas.end(), chunk_rvas, chunk_rvas + found);
                }
            }
        }
    }

    if (out_rvas.size() < 64)
        return false;
    std::sort(out_rvas.begin(), out_rvas.end());
    out_rvas.erase(std::unique(out_rvas.begin(), out_rvas.end()), out_rvas.end());
    return out_rvas.size() >= 64;
}

// 当 cfg.offsets 未填写时，尝试从已知 camera_rva / render_rva 在安全边界内动态解析偏移
bool try_resolve_offsets_from_rvas(std::uint64_t exe_base, std::uint32_t camera_rva,
                                   std::uint32_t render_rva, FieldOffsets &out)
{
    if (exe_base == 0 || camera_rva == 0 || render_rva == 0)
        return false;

    std::uint32_t cam_size = 0x1000;
    std::uint32_t ren_size = 0x2000;
    std::uint64_t il2_va = 0, il2_end = 0;
    std::vector<std::uint32_t> rvas;
    if (collect_il2cpp_rvas(exe_base, il2_va, il2_end, rvas))
    {
        auto find_size = [&](std::uint32_t rva, std::uint32_t fallback) -> std::uint32_t
        {
            const auto it = std::lower_bound(rvas.begin(), rvas.end(), rva);
            if (it == rvas.end() || *it != rva)
                return fallback;
            const std::uint32_t next_rva = (it + 1 != rvas.end())
                ? *(it + 1)
                : static_cast<std::uint32_t>(il2_end);
            const std::uint32_t sz = next_rva > rva ? (next_rva - rva) : fallback;
            return sz <= 0x10000u ? sz : fallback;
        };
        cam_size = find_size(camera_rva, cam_size);
        ren_size = find_size(render_rva, ren_size);
    }

    std::vector<std::uint8_t> cam_code;
    std::vector<std::uint8_t> ren_code;
    if (!read_committed_range(exe_base, camera_rva, cam_size, true, cam_code) ||
        !read_committed_range(exe_base, render_rva, ren_size, true, ren_code))
        return false;

    FieldOffsets parsed {};
    if (!extract_camera_offsets(cam_code, parsed.frame_index, parsed.render_size, parsed.jitter))
        return false;
    if (!match_render_and_display_size(ren_code, parsed.frame_index, parsed.render_size,
                                       parsed.jitter, parsed.display_size))
        return false;
    parsed.valid = true;
    if (!field_offsets_valid(parsed))
        return false;
    out = parsed;
    return true;
}

// 构造写入目标的绝对跳转：`48 B8 <stub u64> FF E0`，余下用 `0x90` 填充。
//
// ⚠️ 三处 install（render / camera / projection）与 shutdown 的校验**必须共用本函数**。
// 若两边的构造方式漂移，shutdown 的"校验后还原"会**永远判定不匹配** →
// 静默跳过还原 → 原字节留在被 patch 状态，比不校验更糟。
void build_jmp_patch(std::uint8_t *patch, std::size_t len, const std::uint8_t *stub)
{
    std::memset(patch, 0x90, len);
    patch[0] = 0x48;
    patch[1] = 0xB8;
    write_u64(patch + 2, reinterpret_cast<std::uint64_t>(stub));
    patch[10] = 0xFF;
    patch[11] = 0xE0;
}
} // namespace

bool install(std::uint64_t exe_base, const Config &cfg, const char **out_reason)
{
    if (out_reason != nullptr)
        *out_reason = nullptr;
    if (g_active.load(std::memory_order_relaxed))
        return true;
    if (exe_base == 0 || cfg.render_rva == 0)
        return fail_install("bad_rva", out_reason);

    // 2026-12-16：校验字段偏移。若调用方未显式传入有效 offsets，则尝试在安全边界内动态解析。
    FieldOffsets resolved_offsets = cfg.offsets;
    if (!field_offsets_valid(resolved_offsets))
    {
        if (!try_resolve_offsets_from_rvas(exe_base, cfg.camera_rva, cfg.render_rva, resolved_offsets))
            return fail_install("bad_field_offsets", out_reason);
    }

    std::uint8_t *render = reinterpret_cast<std::uint8_t *>(exe_base + cfg.render_rva);
    const std::size_t patch_len = safe_decode_prologue_len(render, 64, 12, k_max_patch_len);
    if (patch_len == 0)
        return fail_install("render_prologue_mismatch", out_reason);

    // 2026-12-16：语义模式下 update_cmd_buffer_rva == 0 时跳过 UCB 校验；非零时保留兼容校验。
    if (cfg.update_cmd_buffer_rva != 0)
    {
        std::uint8_t *ucb = reinterpret_cast<std::uint8_t *>(exe_base + cfg.update_cmd_buffer_rva);
        if (ucb >= render || render - ucb != static_cast<std::ptrdiff_t>(cfg.render_rva - cfg.update_cmd_buffer_rva))
            return fail_install("ucb_relation_mismatch", out_reason);
        if (!safe_head_match(ucb, k_ucb_head, sizeof(k_ucb_head)))
            return fail_install("ucb_prologue_mismatch", out_reason);
    }

    // 保存原字节
    DWORD old_protect = 0;
    if (!perf_probe::virtual_protect_counted(render, patch_len, PAGE_EXECUTE_READWRITE, &old_protect))
        return fail_install("protect_failed", out_reason);
    std::memcpy(g_saved, render, patch_len);

    // 分配可执行 stub
    g_stub = static_cast<std::uint8_t *>(
        VirtualAlloc(nullptr, k_stub_len, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (g_stub == nullptr)
    {
        perf_probe::virtual_protect_counted(render, patch_len, old_protect, &old_protect);
        return fail_install("alloc_failed", out_reason);
    }
    build_stub(cfg.skip_render, render, g_stub, patch_len);

    // 写绝对跳转: 48 B8 <stub> FF E0 + 0x90 填充至 patch_len
    std::uint8_t patch[k_max_patch_len] {};
    build_jmp_patch(patch, patch_len, g_stub);
    std::memcpy(render, patch, patch_len);
    perf_probe::virtual_protect_counted(render, patch_len, old_protect, &old_protect);
    perf_probe::flush_instruction_cache_counted(GetCurrentProcess(), render, patch_len);

    g_render_patch_len = patch_len;
    g_offsets = resolved_offsets;
    g_render = render;
    g_active.store(true, std::memory_order_release);
    return true;
}

// MSVC SEH 隔离：目标页可能在运行期被卸载/改写；restore_if_ours 内不能用析构对象，
// 拆成独立 C 风格 helper 在 __try 中做字节比对。
static bool safe_memcmp_equal(const void *a, const void *b, std::size_t len) noexcept
{
    __try
    {
        return std::memcmp(a, b, len) == 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

void shutdown()
{
    g_size_change_cb.store(nullptr, std::memory_order_release);
    g_camera_copy_enabled.store(false, std::memory_order_release);
    // 2026-12-22（DLSS-G 真实相机矩阵）：先阻断新读取，再清槽与非原子偏移，避免在途 stub 数据竞争。
    g_native_camera_valid.store(false, std::memory_order_release);
    for (std::size_t i = 0; i < 8; ++i)
    {
        std::uint32_t s = g_cam_slots[i].seq.load(std::memory_order_acquire);
        if ((s & 1u) == 0u &&
            g_cam_slots[i].seq.compare_exchange_strong(
                s, s + 1u, std::memory_order_acq_rel, std::memory_order_acquire))
        {
            std::atomic_thread_fence(std::memory_order_release);
            g_cam_slots[i].inst.store(0u, std::memory_order_relaxed);
            g_cam_slots[i].cam.store(0u, std::memory_order_relaxed);
            g_cam_slots[i].seq.store(s + 2u, std::memory_order_release);
        }
        // 槽位正被在途写方占用：不阻塞等待，进程即将终止由系统回收。
    }
    g_cam_slot_rr.store(0u, std::memory_order_relaxed);
    // 释放期同样不阻塞：拿不到 g_camera_mutex 就放弃清零（进程即将终止）。
    {
        std::unique_lock<std::mutex> lock(g_camera_mutex, std::defer_lock);
        if (lock.try_lock())
            g_camera_count = 0;
    }
    const bool render_active = g_active.exchange(false, std::memory_order_acq_rel);
    const bool camera_active = g_camera_active.exchange(false, std::memory_order_acq_rel);
    const bool projection_active = g_projection_active.exchange(false, std::memory_order_acq_rel);
    if (!render_active && !camera_active && !projection_active)
        return;

    // ---------------------------------------------------------------------
    // ⚠️ 2026-09-23：**校验后还原**，不再盲目 `memcpy(g_saved)`。
    // ---------------------------------------------------------------------
    const auto restore_if_ours = [](std::uint8_t *target, std::size_t len,
                                    const std::uint8_t *stub, const std::uint8_t *saved) -> bool
    {
        if (target == nullptr || len == 0 || len > k_max_patch_len)
            return false;
        static_assert(k_projection_patch_len <= k_max_patch_len,
                      "expected buffer must cover k_projection_patch_len");
        std::uint8_t expected[k_max_patch_len] {};
        build_jmp_patch(expected, len, stub);
        if (!safe_memcmp_equal(target, expected, len))
            return false; // 已被他人改写或不可读 → 不动
        DWORD old_protect = 0;
        if (!perf_probe::virtual_protect_counted(target, len, PAGE_EXECUTE_READWRITE, &old_protect))
            return false;
        std::memcpy(target, saved, len);
        perf_probe::virtual_protect_counted(target, len, old_protect, &old_protect);
        perf_probe::flush_instruction_cache_counted(GetCurrentProcess(), target, len);
        return true;
    };

    if (render_active && g_render != nullptr)
    {
        restore_if_ours(g_render, g_render_patch_len, g_stub, g_saved);
        g_render = nullptr;
        g_render_patch_len = 0;
        g_offsets = FieldOffsets {};
    }
    if (camera_active && g_camera_render != nullptr)
    {
        restore_if_ours(g_camera_render, g_camera_patch_len, g_camera_stub, g_camera_saved);
        g_camera_render = nullptr;
        g_camera_patch_len = 0;
    }
    if (projection_active && g_projection_setter != nullptr)
    {
        restore_if_ours(g_projection_setter, k_projection_patch_len, g_projection_stub, g_projection_saved);
        g_projection_setter = nullptr;
    }

    // ---------------------------------------------------------------------
    // ⚠️ 2026-09-23：**刻意不 `VirtualFree` 三个 stub**。
    //
    // 原实现无条件释放。但还原原字节只能阻止**新的**跳入，**无法排除此刻已有线程
    // 正执行在 stub 内** —— `FreeLibrary` 并不终止其他线程（只有 `TerminateProcess` 会），
    // 于是那些线程会跳进已解除映射的内存 → **崩溃**。
    //
    // stub 各仅 64/… 字节，**泄漏它们远优于崩溃**；这里把指针置空，
    // 故不存在重复释放，重新 install 也会重新分配。
    // ---------------------------------------------------------------------
    g_stub = nullptr;
    g_camera_stub = nullptr;
    g_projection_stub = nullptr;
    g_w2c_offset.store(0, std::memory_order_release);
    {
        std::lock_guard lock(g_projection_mutex);
        g_camera_pose = CameraPose {};
        g_projection_camera = 0;
        g_last_native_cam = nullptr;
        g_last_fov_y = 0.0f;
        g_last_near = 0.0f;
        g_last_far = 0.0f;
        std::memset(g_projection_matrix, 0, sizeof(g_projection_matrix));
        g_projection_generation.store(0, std::memory_order_release);
    }

    // 清空 per-instance 表（2026-09-19：接入测试后实测发现的缺陷）。
    //
    // 为什么必须清：`g_inst_params[i].instance` 保存的是**游戏实例的裸指针**
    // （FFX_FSR2 实例地址）。游戏重建实例后旧地址会失效；若表不清空，
    // 这些**已失效的指针会残留到下一次 install()**：
    //   - `known_instances()` 会把它们当作"仍在的实例"报出去
    //     → 上层据此查 token/代次，拿到的是别的对象的陈旧数据
    //   - `params_generation_for()` 命中陈旧槽位 → 返回过期代次
    // 而实例地址可能被**复用**（栈/堆分配器），复用后就是"把新对象误判为旧实例"。
    //
    // 实测证据：`Il2CppCallSiteHookTest` 的 `run_test()` 用**栈上**实例调用一次后，
    // 该地址即被登记；随后 `run_per_instance_test()` 期望 `known_instances` 返回 2 个，
    // 实际返回 3 个（多出前一次测试留下的失效栈地址）。此前该测试未接入 CMake，
    // 所以这个缺陷一直不可见。
    //
    // ⚠️ 2026-09-20（实机回归：游戏窗口已关但进程残留）：
    // 本函数由 `DllMain(DLL_PROCESS_DETACH)` 调用（见 Dx11FsrBridge.cpp 的 DETACH 分支，
    // 那里写着"只做 loader-lock 安全的事"）—— **在 loader lock 持有期间**。
    // 而 `g_inst_mutex` 的写方是 `on_render_enter`，那是游戏**每次**
    // `FFX_FSR2::Render` 都走的热点路径，持锁期间做参数快照。
    // 若退出瞬间渲染线程正在锁内，DETACH 就会**永久阻塞** → loader lock 永不释放
    // → 进程退不掉（窗口已关、进程残留）。
    //
    // 修法：**不阻塞**。`try_lock` 拿不到就放弃清理 —— 进程即将终止，
    // 这张表的内存随进程回收，没有清理也不会有任何后果（它只在进程内使用）。
    // 这与 `BridgeLogger::shutdown` 对 `g_file_mutex` 用 `try_lock_for` 是同一处理
    //（那里的注释已经写明："阻塞等待就等于把主线程钉死在 loader lock 里"）。
    {
        std::unique_lock<std::mutex> lock(g_inst_mutex, std::defer_lock);
        if (lock.try_lock())
        {
            for (std::size_t i = 0; i < g_inst_count; ++i)
                g_inst_params[i] = PerInstanceParams {};
            g_inst_count = 0;
        }
        // 拿不到锁：直接返回。表内容由进程终止回收，不影响正确性。
    }
}

bool active()
{
    return g_active.load(std::memory_order_relaxed);
}

std::uint64_t render_call_count()
{
    return g_render_calls.load(std::memory_order_relaxed);
}

std::uint64_t params_generation()
{
    return g_params_generation.load(std::memory_order_acquire);
}

std::uint64_t pending_overflow_count()
{
    return g_pending_overflow.load(std::memory_order_relaxed);
}

bool last_params(CapturedParams &out)
{
    // ⚠️ 必须持锁读：写方在 g_inst_mutex 内写 g_params（见 on_render_enter）。
    // 锁外读会撕裂（读到的 render/display 尺寸与 jitter 可能来自不同帧）。
    std::lock_guard lock(g_inst_mutex);
    out = g_params;
    return out.render_w != 0 && out.render_h != 0 && out.display_w != 0 && out.display_h != 0;
}

bool last_params_for(std::uint64_t instance, CapturedParams &out, std::uint64_t &generation)
{
    std::lock_guard lock(g_inst_mutex);
    if (instance == 0)
    {
        // 兼容旧调用方：返回全局最新（已在 g_inst_mutex 内，读到的是一致快照）
        out = g_params;
        generation = g_params_generation.load(std::memory_order_relaxed);
        return out.render_w != 0 && out.render_h != 0 && out.display_w != 0 && out.display_h != 0;
    }
    for (std::size_t i = 0; i < g_inst_count; ++i)
    {
        if (g_inst_params[i].instance == instance)
        {
            out = g_inst_params[i].params;
            generation = g_inst_params[i].generation;
            return true;
        }
    }
    return false;
}

bool latest_pending_render_token_for(std::uint64_t instance,
                                     std::uint32_t render_w, std::uint32_t render_h,
                                     RenderToken &out,
                                     std::uint32_t display_w, std::uint32_t display_h)
{
    std::lock_guard lock(g_inst_mutex);
    if (instance == 0 || render_w == 0 || render_h == 0)
        return false;
    const std::uint64_t now = GetTickCount64();
    for (std::size_t i = 0; i < g_inst_count; ++i)
    {
        const PerInstanceParams &entry = g_inst_params[i];
        if (entry.instance != instance)
            continue;
        // Render 可能在渲染线程 draw 之前连续记录多个 token。按“最新”选择
        // 会把较早 token 一起淘汰，造成 gen/frame 跳号；时域 AA 尤其在局部
        // 动态时会短暂失效。按 generation 顺序消费最早的有效 token。
        std::uint64_t best_generation = UINT64_MAX;
        for (const RenderToken &token : entry.pending)
        {
            if (token.generation != 0 && token.generation < best_generation &&
                token.capture_tick <= now && now - token.capture_tick <= 250 &&
                token.params.render_w == render_w && token.params.render_h == render_h &&
                (display_w == 0 || display_h == 0 ||
                 token.params.display_w == 0 || token.params.display_h == 0 ||
                 (token.params.display_w == display_w && token.params.display_h == display_h)))
            {
                best_generation = token.generation;
                out = token;
            }
        }
        // 2026-12-17（哨兵判错修复）：best_generation 初值为 UINT64_MAX；此前判 != 0 导致空 pending/过期/尺寸不匹配均误返 true。
        return best_generation != UINT64_MAX;
    }
    return false;
}

bool consume_render_token_for(std::uint64_t instance, std::uint64_t generation)
{
    std::lock_guard lock(g_inst_mutex);
    if (instance == 0 || generation == 0)
        return false;
    for (std::size_t i = 0; i < g_inst_count; ++i)
    {
        PerInstanceParams &entry = g_inst_params[i];
        if (entry.instance != instance)
            continue;
        bool consumed = false;
        for (RenderToken &token : entry.pending)
        {
            if (token.generation != 0 && token.generation <= generation)
            {
                token = RenderToken {};
                consumed = true;
            }
        }
        return consumed;
    }
    return false;
}

void known_instances(std::uint64_t *out, std::size_t capacity, std::size_t &count)
{
    std::lock_guard lock(g_inst_mutex);
    count = 0;
    for (std::size_t i = 0; i < g_inst_count && count < capacity; ++i)
        out[count++] = g_inst_params[i].instance;
}

std::uint64_t params_generation_for(std::uint64_t instance)
{
    std::lock_guard lock(g_inst_mutex);
    if (instance == 0)
        return g_params_generation.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < g_inst_count; ++i)
    {
        if (g_inst_params[i].instance == instance)
            return g_inst_params[i].generation;
    }
    return 0;
}

void set_size_change_callback(SizeChangeCallback cb)
{
    g_size_change_cb.store(cb, std::memory_order_release);
}

// ---- 2026-08-26（AA 修复）：相机参数捕获 ----
// ConfigureJitteredProjectionMatrix(camera) @0x06B558D0 每帧被 OnPreCull 调用（7.0 实证：
// Prepare 已内联，此函数是每帧携带 camera 指针的稳定调用点）。抓取相机结构体前 64 个
// float（512B），用于确定游戏真实 near/far/FOV（全部 RE 资料未确定；桥此前硬编码占位）。
// （全局变量 g_camera_* 声明在文件顶部。）

// MSVC 不允许同一函数同时含有 SEH 和需要 C++ 展开的对象（下面的 mutex lock）。
// 将不可信指针读取隔离在无析构对象的 helper 内，随后再进入 C++ 同步区。
static bool try_copy_camera(void *camera_ptr, float out[64])
{
    __try
    {
        std::memcpy(out, camera_ptr, sizeof(float) * 64u);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

static bool try_copy_projection(const void *matrix_ptr, float out[16])
{
    __try
    {
        std::memcpy(out, matrix_ptr, sizeof(float) * 16u);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// 2026-12-20（FSR 4.0.2 MLFI 相机位姿）：从 proj_setter 尾跳进 native SetProjectionMatrix，
// 扫描 movups [rdi + disp32], xmm* 及其后 +0x10 写入定位 m_ProjectionMatrix 偏移，
// 并按 Unity::Camera 布局 w2c_offset = proj_offset - 0x40 计算 m_WorldToCameraMatrix 偏移。
// 证据：YuanShen.exe SetProjectionMatrix (0x015172B7) 写 [rdi + 0x8D8]，
// 前序 SetWorldToCameraMatrix (0x015171C0) 写 [rcx + 0x898]；
// 而 fcb0379 曾误把 0x0152B0A0（stereo 辅助函数）当成 GetWorldToCameraMatrix，导致恒返回单位矩阵。
// 全程 SEH 保护，合成测试缓冲或布局变更时安全返回 0（fail-open）。
static std::uint32_t try_resolve_w2c_offset_from_proj_setter(const std::uint8_t *target)
{
    if (target == nullptr)
        return 0;
    __try
    {
        const std::uint8_t *native_set_proj = nullptr;
        for (std::size_t i = 0x18; i <= 0x38; ++i)
        {
            if (target[i] == 0xE9)
            {
                std::int32_t rel = 0;
                std::memcpy(&rel, target + i + 1, sizeof(rel));
                native_set_proj = target + i + 5 + rel;
                break;
            }
        }
        if (native_set_proj == nullptr)
            return 0;

        for (std::size_t j = 0x60; j <= 0x160; ++j)
        {
            if (native_set_proj[j] != 0x0F || native_set_proj[j + 1] != 0x11)
                continue;
            // movups [rdi + disp32], xmm*：mod==2, rm==7 => (modrm & 0xC7) == 0x87
            if ((native_set_proj[j + 2] & 0xC7u) != 0x87u)
                continue;
            std::uint32_t proj_offset = 0;
            std::memcpy(&proj_offset, native_set_proj + j + 3, sizeof(proj_offset));
            if (proj_offset < 0x100u || proj_offset > 0x2000u || (proj_offset % 4u) != 0u)
                continue;
            const std::size_t k_end = j + 0x60u;
            for (std::size_t k = j + 7u; k <= k_end; ++k)
            {
                if (native_set_proj[k] != 0x0F || native_set_proj[k + 1] != 0x11)
                    continue;
                if ((native_set_proj[k + 2] & 0xC7u) != 0x87u)
                    continue;
                std::uint32_t next_offset = 0;
                std::memcpy(&next_offset, native_set_proj + k + 3, sizeof(next_offset));
                if (next_offset == proj_offset + 0x10u)
                    return proj_offset - 0x40u;
            }
        }
        return 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}

static bool try_read_native_cam(void *managed_camera, void *&out_native_cam)
{
    out_native_cam = nullptr;
    if (managed_camera == nullptr)
        return false;
    __try
    {
        void *native_cam = *reinterpret_cast<void *const *>(
            reinterpret_cast<const std::uint8_t *>(managed_camera) + 0x10);
        if (native_cam == nullptr)
            return false;
        out_native_cam = native_cam;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

static bool try_read_matrix_at_offset(const void *native_cam, std::uint32_t offset, float out_mat[16])
{
    if (native_cam == nullptr || offset == 0 || out_mat == nullptr)
        return false;
    __try
    {
        std::memcpy(out_mat,
                    reinterpret_cast<const std::uint8_t *>(native_cam) + offset,
                    sizeof(float) * 16u);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

static bool extract_near_far_from_proj(const float matrix[16], float &out_near, float &out_far)
{
    out_near = 0.0f;
    out_far = 0.0f;
    // 2026-12-21（真实近远裁剪面）：Unity 透视投影矩阵在 OpenGL 约定下 m[11]≈-1、m[15]≈0，
    // m[10]=-(F+N)/(F-N)、m[14]=-2FN/(F-N)，反解得 N=B/(A-1)、F=B/(A+1)。
    // 实测原神投影矩阵 m[5]=2.414213（fov=45°）、m[10]=-1.000083、m[14]=-0.500021 ⇒ N=0.250000、F=6000.0。
    const float A = matrix[10];
    const float B = matrix[14];
    if (!std::isfinite(A) || !std::isfinite(B) || A >= -1.0f - 1e-6f || B >= -1e-6f)
        return false;
    const float near_v = B / (A - 1.0f);
    const float far_v = B / (A + 1.0f);
    if (!std::isfinite(near_v) || !std::isfinite(far_v) ||
        near_v < 0.01f || near_v > 100.0f ||
        far_v <= near_v * 2.0f || far_v > 1000000.0f)
        return false;
    out_near = near_v;
    out_far = far_v;
    return true;
}

static bool extract_pose_from_w2c(const float w2c[16], float fov_y, float near_plane, float far_plane, CameraPose &out)
{
    // 校验刚体变换矩阵末行 (0, 0, 0, 1)，避免读取到未初始化或已释放对象内存。
    if (!std::isfinite(fov_y) ||
        !std::isfinite(w2c[3]) || !std::isfinite(w2c[7]) ||
        !std::isfinite(w2c[11]) || !std::isfinite(w2c[15]) ||
        std::fabs(w2c[3]) >= 1e-3f || std::fabs(w2c[7]) >= 1e-3f ||
        std::fabs(w2c[11]) >= 1e-3f || std::fabs(w2c[15] - 1.0f) >= 1e-3f)
        return false;

    const float rx = w2c[0], ry = w2c[4], rz = w2c[8];
    const float ux = w2c[1], uy = w2c[5], uz = w2c[9];
    // Unity 视图空间 -Z 为前向。
    const float fx = -w2c[2], fy = -w2c[6], fz = -w2c[10];
    const float tx = w2c[12], ty = w2c[13], tz = w2c[14];
    const float px = -(w2c[0] * tx + w2c[1] * ty + w2c[2] * tz);
    const float py = -(w2c[4] * tx + w2c[5] * ty + w2c[6] * tz);
    const float pz = -(w2c[8] * tx + w2c[9] * ty + w2c[10] * tz);

    const float all[12] = { rx, ry, rz, ux, uy, uz, fx, fy, fz, px, py, pz };
    for (float v : all)
    {
        if (!std::isfinite(v))
            return false;
    }
    const float r_len = std::sqrt(rx * rx + ry * ry + rz * rz);
    const float u_len = std::sqrt(ux * ux + uy * uy + uz * uz);
    const float f_len = std::sqrt(fx * fx + fy * fy + fz * fz);
    const float ru = std::fabs(rx * ux + ry * uy + rz * uz);
    const float rf = std::fabs(rx * fx + ry * fy + rz * fz);
    const float uf = std::fabs(ux * fx + uy * fy + uz * fz);
    if (r_len < 0.95f || r_len > 1.05f ||
        u_len < 0.95f || u_len > 1.05f ||
        f_len < 0.95f || f_len > 1.05f ||
        ru >= 0.05f || rf >= 0.05f || uf >= 0.05f)
        return false;

    out.right[0] = rx / r_len;
    out.right[1] = ry / r_len;
    out.right[2] = rz / r_len;
    out.up[0] = ux / u_len;
    out.up[1] = uy / u_len;
    out.up[2] = uz / u_len;
    out.forward[0] = fx / f_len;
    out.forward[1] = fy / f_len;
    out.forward[2] = fz / f_len;
    out.position[0] = px;
    out.position[1] = py;
    out.position[2] = pz;
    out.fov_y = fov_y;
    out.near_plane = near_plane;
    out.far_plane = far_plane;
    out.valid = true;
    return true;
}

__declspec(noinline) void on_projection_setter_enter(void *camera_ptr, const void *matrix_ptr)
{
    if (matrix_ptr == nullptr)
        return;
    float matrix[16] {};
    if (!try_copy_projection(matrix_ptr, matrix))
        return;

    // 2026-12-20：仅透视 3D 主相机更新 g_last_native_cam / g_camera_pose，避免 UI/正交/阴影相机覆盖。
    float fov_y = 0.0f;
    float near_v = 0.0f;
    float far_v = 0.0f;
    void *native_cam = nullptr;
    CameraPose new_pose {};
    bool pose_ok = false;
    const bool is_persp = (std::fabs(matrix[15]) < 1e-4f &&
                           std::fabs(matrix[11] + 1.0f) < 0.05f &&
                           std::fabs(matrix[5]) > 0.3f &&
                           std::fabs(matrix[5]) < 10.0f);
    if (is_persp && camera_ptr != nullptr)
    {
        fov_y = std::clamp(2.0f * std::atan(1.0f / std::fabs(matrix[5])), 0.15f, 2.5f);
        (void)extract_near_far_from_proj(matrix, near_v, far_v);
        if (try_read_native_cam(camera_ptr, native_cam))
        {
            const std::uint32_t w2c_off = g_w2c_offset.load(std::memory_order_acquire);
            float w2c[16] {};
            if (w2c_off != 0 && try_read_matrix_at_offset(native_cam, w2c_off, w2c))
                pose_ok = extract_pose_from_w2c(w2c, fov_y, near_v, far_v, new_pose);
        }
    }

    std::lock_guard lock(g_projection_mutex);
    std::memcpy(g_projection_matrix, matrix, sizeof(matrix));
    g_projection_camera = reinterpret_cast<std::uint64_t>(camera_ptr);
    if (is_persp && native_cam != nullptr)
    {
        g_last_native_cam = native_cam;
        g_last_fov_y = fov_y;
        g_last_near = near_v;
        g_last_far = far_v;
    }
    if (pose_ok)
        g_camera_pose = new_pose;
    g_projection_generation.fetch_add(1, std::memory_order_release);
}

// 由 stub 调用（rcx=this, rdx=camera）。SEH 保护：camera 指针可能非法/越界。
__declspec(noinline) void on_camera_enter(void *this_ptr, void *camera_ptr)
{
    g_camera_calls.fetch_add(1u, std::memory_order_relaxed);
    if (camera_ptr == nullptr)
        return;
    // 仅 ffx12_camera_hook 需要前 64 个 float；仅 DLSS-G 相机矩阵时跳过 256B SEH 拷贝与 g_camera_mutex。
    if (g_camera_copy_enabled.load(std::memory_order_acquire))
    {
        float buf[64] {};
        if (try_copy_camera(camera_ptr, buf))
        {
            std::lock_guard lock(g_camera_mutex);
            std::memcpy(g_camera_buf, buf, sizeof(buf));
            g_camera_count = 64;
            g_camera_generation.fetch_add(1, std::memory_order_release);
        }
    }
    if (this_ptr != nullptr && g_native_camera_valid.load(std::memory_order_acquire))
    {
        record_managed_cam_lockfree(reinterpret_cast<std::uint64_t>(this_ptr),
                                    reinterpret_cast<std::uint64_t>(camera_ptr));
    }
}

namespace
{
bool resolve_rel32_rva(std::uint32_t base_rva, std::size_t op_off, const std::uint8_t *code,
                       std::size_t code_len, std::uint32_t &out_rva)
{
    if (op_off + 5u > code_len)
        return false;
    std::int32_t rel = 0;
    std::memcpy(&rel, code + op_off + 1u, 4);
    const std::int64_t target =
        static_cast<std::int64_t>(base_rva) + static_cast<std::int64_t>(op_off) + 5 + rel;
    if (target <= 0 || target > 0x7FFFFFFFll)
        return false;
    out_rva = static_cast<std::uint32_t>(target);
    return true;
}

bool find_movups_mat4_run(const std::vector<std::uint8_t> &code, std::uint32_t required_proj,
                          std::uint32_t &out_base)
{
    out_base = 0;
    std::vector<std::uint32_t> disps;
    for (std::size_t i = 0; i + 7u <= code.size(); ++i)
    {
        if (code[i] != 0x0Fu || code[i + 1u] != 0x11u)
            continue;
        // 排除带标量/双精度前缀的 movss/movsd/movupd（含可选 REX 字节）。
        if (i > 0u)
        {
            const std::uint8_t p1 = code[i - 1u];
            if (p1 == 0xF3u || p1 == 0xF2u || p1 == 0x66u)
                continue;
            if ((p1 & 0xF0u) == 0x40u && i >= 2u)
            {
                const std::uint8_t p2 = code[i - 2u];
                if (p2 == 0xF3u || p2 == 0xF2u || p2 == 0x66u)
                    continue;
            }
        }
        const std::uint8_t modrm = code[i + 2u];
        const std::uint8_t mod = (modrm >> 6) & 3u;
        const std::uint8_t rm = modrm & 7u;
        if (mod != 2u || rm == 4u)
            continue;
        std::int32_t disp = 0;
        std::memcpy(&disp, code.data() + i + 3u, 4);
        if (disp < 0x100 || disp > 0x4000)
            continue;
        disps.push_back(static_cast<std::uint32_t>(disp));
    }
    if (disps.size() < 4u)
        return false;
    std::sort(disps.begin(), disps.end());
    disps.erase(std::unique(disps.begin(), disps.end()), disps.end());
    for (const std::uint32_t d : disps)
    {
        if (required_proj != 0u && d + 0x40u != required_proj)
            continue;
        if (std::binary_search(disps.begin(), disps.end(), d + 0x10u) &&
            std::binary_search(disps.begin(), disps.end(), d + 0x20u) &&
            std::binary_search(disps.begin(), disps.end(), d + 0x30u))
        {
            out_base = d;
            return true;
        }
    }
    return false;
}

bool follow_first_jmp_rel32(std::uint64_t exe_base, std::uint32_t icall_rva, std::uint32_t &out_rva)
{
    out_rva = 0;
    std::vector<std::uint8_t> code;
    if (!read_committed_range(exe_base, icall_rva, 64u, true, code))
        return false;
    for (std::size_t i = 0; i + 5u <= code.size(); ++i)
    {
        if (code[i] == 0xE9u && resolve_rel32_rva(icall_rva, i, code.data(), code.size(), out_rva))
            return true;
    }
    return false;
}

bool extract_float_getter_offset(std::uint64_t exe_base, std::uint32_t getter_rva,
                                 std::size_t scan_len, bool take_last, bool any_base_reg,
                                 std::uint32_t &out_disp)
{
    out_disp = 0;
    std::vector<std::uint8_t> code;
    if (!read_committed_range(exe_base, getter_rva, scan_len, true, code))
        return false;
    bool found = false;
    for (std::size_t i = 0; i + 8u <= code.size(); ++i)
    {
        if (code[i] != 0xF3u || code[i + 1u] != 0x0Fu || code[i + 2u] != 0x10u)
            continue;
        const std::uint8_t modrm = code[i + 3u];
        if (any_base_reg)
        {
            if (modrm < 0x80u || modrm > 0x87u || modrm == 0x84u)
                continue;
        }
        else if (modrm != 0x81u)
        {
            continue;
        }
        std::int32_t disp = 0;
        std::memcpy(&disp, code.data() + i + 4u, 4);
        if (disp < 0x100 || disp > 0x4000)
            continue;
        out_disp = static_cast<std::uint32_t>(disp);
        found = true;
        if (!take_last)
            return true;
    }
    return found;
}
} // namespace

// 2026-12-22（DLSS-G 真实相机矩阵）：从语义定位出的 camera_rva 与 projection_setter_rva
// 沿 icall/jmp 链动态解析 m_CachedPtr 及原生 Camera 结构体字段偏移，严禁硬编码版本偏移。
bool extract_native_camera_offsets(std::uint64_t exe_base,
                                   std::uint32_t camera_rva,
                                   std::uint32_t proj_setter_rva,
                                   NativeCameraOffsets &out)
{
    out = NativeCameraOffsets {};
    if (exe_base == 0u || camera_rva == 0u || proj_setter_rva == 0u)
        return false;

    // 1) proj_setter_rva(64B)：首个 E8 得 to_obj_rva；其后首个 E9 得 set_proj_rva。
    std::vector<std::uint8_t> ps_code;
    if (!read_committed_range(exe_base, proj_setter_rva, 64u, true, ps_code))
        return false;
    std::uint32_t to_obj_rva = 0;
    std::size_t call_pos = 0;
    bool got_to_obj = false;
    for (std::size_t i = 0; i + 5u <= ps_code.size(); ++i)
    {
        if (ps_code[i] == 0xE8u &&
            resolve_rel32_rva(proj_setter_rva, i, ps_code.data(), ps_code.size(), to_obj_rva))
        {
            call_pos = i;
            got_to_obj = true;
            break;
        }
    }
    if (!got_to_obj)
        return false;

    std::vector<std::uint8_t> to_obj_code;
    if (!read_committed_range(exe_base, to_obj_rva, 32u, true, to_obj_code))
        return false;
    std::uint32_t cached_ptr = 0;
    for (std::size_t i = 0; i + 4u <= to_obj_code.size(); ++i)
    {
        if (to_obj_code[i] == 0x48u && to_obj_code[i + 1u] == 0x8Bu && to_obj_code[i + 2u] == 0x41u)
        {
            const std::uint32_t imm = to_obj_code[i + 3u];
            if (imm != 0u && imm <= 0x100u)
            {
                cached_ptr = imm;
                break;
            }
        }
    }
    if (cached_ptr == 0u)
        return false;

    std::uint32_t set_proj_rva = 0;
    bool got_set_proj = false;
    for (std::size_t i = call_pos + 5u; i + 5u <= ps_code.size(); ++i)
    {
        if (ps_code[i] == 0xE9u &&
            resolve_rel32_rva(proj_setter_rva, i, ps_code.data(), ps_code.size(), set_proj_rva))
        {
            got_set_proj = true;
            break;
        }
    }
    if (!got_set_proj || set_proj_rva < 0x60u)
        return false;

    // 2) set_proj_rva(768B) 解析 proj；[set_proj_rva-0x60, set_proj_rva) 解析 world_to_cam。
    std::vector<std::uint8_t> set_proj_code;
    if (!read_committed_range(exe_base, set_proj_rva, 768u, true, set_proj_code))
        return false;
    std::uint32_t proj_off = 0;
    if (!find_movups_mat4_run(set_proj_code, 0u, proj_off))
        return false;

    std::vector<std::uint8_t> w2c_code;
    if (!read_committed_range(exe_base, set_proj_rva - 0x60u, 0x60u, true, w2c_code))
        return false;
    std::uint32_t w2c_off = 0;
    if (!find_movups_mat4_run(w2c_code, proj_off, w2c_off))
        return false;

    // 3) camera_rva(768B)：定位 divps(0F 5E) 后收集前 4 个调用 to_obj_rva 的 icall（跳过 proj_setter_rva）。
    std::vector<std::uint8_t> cam_code;
    if (!read_committed_range(exe_base, camera_rva, 768u, true, cam_code))
        return false;
    std::size_t divps_pos = 0;
    bool got_divps = false;
    for (std::size_t i = 0; i + 2u <= cam_code.size(); ++i)
    {
        if (cam_code[i] == 0x0Fu && cam_code[i + 1u] == 0x5Eu)
        {
            divps_pos = i;
            got_divps = true;
            break;
        }
    }
    if (!got_divps)
        return false;

    std::vector<std::uint32_t> icalls;
    std::vector<std::uint8_t> icall_head;
    for (std::size_t i = divps_pos + 2u; i + 5u <= cam_code.size() && icalls.size() < 4u; ++i)
    {
        if (cam_code[i] != 0xE8u)
            continue;
        std::uint32_t target_rva = 0;
        if (!resolve_rel32_rva(camera_rva, i, cam_code.data(), cam_code.size(), target_rva))
            continue;
        if (target_rva == proj_setter_rva)
        {
            i += 4u;
            continue;
        }
        if (!read_committed_range(exe_base, target_rva, 48u, true, icall_head))
            continue;
        bool calls_to_obj = false;
        for (std::size_t j = 0; j + 5u <= icall_head.size(); ++j)
        {
            std::uint32_t sub_target = 0;
            if (icall_head[j] == 0xE8u &&
                resolve_rel32_rva(target_rva, j, icall_head.data(), icall_head.size(), sub_target) &&
                sub_target == to_obj_rva)
            {
                calls_to_obj = true;
                break;
            }
        }
        if (calls_to_obj)
        {
            icalls.push_back(target_rva);
            i += 4u;
        }
    }
    if (icalls.size() != 4u)
        return false;

    std::uint32_t native_getters[4] {};
    for (std::size_t k = 0; k < 4u; ++k)
    {
        if (!follow_first_jmp_rel32(exe_base, icalls[k], native_getters[k]))
            return false;
    }

    NativeCameraOffsets parsed {};
    parsed.cached_ptr = cached_ptr;
    parsed.world_to_cam = w2c_off;
    parsed.proj = proj_off;
    if (!extract_float_getter_offset(exe_base, native_getters[0], 176u, true, true, parsed.fov) ||
        !extract_float_getter_offset(exe_base, native_getters[1], 32u, false, false, parsed.aspect) ||
        !extract_float_getter_offset(exe_base, native_getters[2], 32u, false, false, parsed.near_clip) ||
        !extract_float_getter_offset(exe_base, native_getters[3], 32u, false, false, parsed.far_clip))
        return false;

    if (parsed.cached_ptr == 0u || parsed.cached_ptr > 0x100u ||
        parsed.world_to_cam == 0u || parsed.proj == 0u ||
        parsed.fov == 0u || parsed.aspect == 0u ||
        parsed.near_clip == 0u || parsed.far_clip == 0u ||
        parsed.world_to_cam + 0x40u != parsed.proj)
        return false;

    parsed.valid = true;
    out = parsed;
    return true;
}

void set_native_camera_offsets(const NativeCameraOffsets &offsets)
{
    g_native_camera_valid.store(false, std::memory_order_release);
    if (offsets.valid &&
        offsets.cached_ptr != 0u && offsets.cached_ptr <= 0x100u &&
        offsets.world_to_cam != 0u && offsets.proj != 0u &&
        offsets.fov != 0u && offsets.aspect != 0u &&
        offsets.near_clip != 0u && offsets.far_clip != 0u &&
        offsets.world_to_cam + 0x40u == offsets.proj)
    {
        g_native_camera_offsets = offsets;
        g_native_camera_valid.store(true, std::memory_order_release);
    }
}

// 构建相机捕获 stub：保存 rcx/rdx/r8/r9 与 xmm0..xmm3 → 调 on_camera_enter → 恢复 → 透传原函数。
bool build_camera_stub(std::uint8_t *target, std::uint8_t *stub, std::size_t patch_len)
{
    // 7 + 20（4 GPR 保存）+ 20（4 XMM 保存）+ 12（call）+ 20（XMM 恢复）+ 20（GPR 恢复）+ 7 + 24 + 12
    constexpr std::size_t k_needed_max =
        7 + 20 + 20 + 12 + 20 + 20 + 7 + k_max_patch_len + 12;
    static_assert(k_needed_max <= k_camera_stub_len,
                  "camera stub 超出 k_camera_stub_len —— 同步调整 k_camera_stub_len");
    const std::uint64_t observer = reinterpret_cast<std::uint64_t>(&on_camera_enter);
    std::size_t p = 0;
    // 2026-12-23（DLSS-G 相机钩子去锁与易失寄存器保存）：相机函数是通用 x64 序言，调用方可能把参数放在
    // r8/r9 与 xmm0..xmm3；只保存 rcx/rdx 会让观察者调用破坏这些易失寄存器。
    // Windows x64 约定：入口 rsp % 16 == 8，sub rsp, 0x88 后 rsp % 16 == 0，
    // [rsp..rsp+0x1F] 是 on_camera_enter 的 shadow space，保存槽位在其之上。
    // sub rsp, 0x88
    stub[p++] = 0x48; stub[p++] = 0x81; stub[p++] = 0xEC;
    stub[p++] = 0x88; stub[p++] = 0x00; stub[p++] = 0x00; stub[p++] = 0x00;
    // mov [rsp+0x20], rcx（this）; mov [rsp+0x28], rdx（camera）
    stub[p++] = 0x48; stub[p++] = 0x89; stub[p++] = 0x4C; stub[p++] = 0x24; stub[p++] = 0x20;
    stub[p++] = 0x48; stub[p++] = 0x89; stub[p++] = 0x54; stub[p++] = 0x24; stub[p++] = 0x28;
    // mov [rsp+0x30], r8 ; mov [rsp+0x38], r9
    stub[p++] = 0x4C; stub[p++] = 0x89; stub[p++] = 0x44; stub[p++] = 0x24; stub[p++] = 0x30;
    stub[p++] = 0x4C; stub[p++] = 0x89; stub[p++] = 0x4C; stub[p++] = 0x24; stub[p++] = 0x38;
    // movups [rsp+0x40..0x70], xmm0..xmm3
    stub[p++] = 0x0F; stub[p++] = 0x11; stub[p++] = 0x44; stub[p++] = 0x24; stub[p++] = 0x40;
    stub[p++] = 0x0F; stub[p++] = 0x11; stub[p++] = 0x4C; stub[p++] = 0x24; stub[p++] = 0x50;
    stub[p++] = 0x0F; stub[p++] = 0x11; stub[p++] = 0x54; stub[p++] = 0x24; stub[p++] = 0x60;
    stub[p++] = 0x0F; stub[p++] = 0x11; stub[p++] = 0x5C; stub[p++] = 0x24; stub[p++] = 0x70;
    // mov rax, on_camera_enter; call rax
    stub[p++] = 0x48; stub[p++] = 0xB8; write_u64(stub + p, observer); p += 8;
    stub[p++] = 0xFF; stub[p++] = 0xD0;
    // 恢复 xmm0..xmm3
    stub[p++] = 0x0F; stub[p++] = 0x10; stub[p++] = 0x44; stub[p++] = 0x24; stub[p++] = 0x40;
    stub[p++] = 0x0F; stub[p++] = 0x10; stub[p++] = 0x4C; stub[p++] = 0x24; stub[p++] = 0x50;
    stub[p++] = 0x0F; stub[p++] = 0x10; stub[p++] = 0x54; stub[p++] = 0x24; stub[p++] = 0x60;
    stub[p++] = 0x0F; stub[p++] = 0x10; stub[p++] = 0x5C; stub[p++] = 0x24; stub[p++] = 0x70;
    // 恢复 rcx/rdx/r8/r9
    stub[p++] = 0x48; stub[p++] = 0x8B; stub[p++] = 0x4C; stub[p++] = 0x24; stub[p++] = 0x20;
    stub[p++] = 0x48; stub[p++] = 0x8B; stub[p++] = 0x54; stub[p++] = 0x24; stub[p++] = 0x28;
    stub[p++] = 0x4C; stub[p++] = 0x8B; stub[p++] = 0x44; stub[p++] = 0x24; stub[p++] = 0x30;
    stub[p++] = 0x4C; stub[p++] = 0x8B; stub[p++] = 0x4C; stub[p++] = 0x24; stub[p++] = 0x38;
    // add rsp, 0x88
    stub[p++] = 0x48; stub[p++] = 0x81; stub[p++] = 0xC4;
    stub[p++] = 0x88; stub[p++] = 0x00; stub[p++] = 0x00; stub[p++] = 0x00;
    // 原序言
    std::memcpy(stub + p, g_camera_saved, patch_len);
    p += patch_len;
    // mov rax, target+patch_len; jmp rax
    stub[p++] = 0x48; stub[p++] = 0xB8;
    write_u64(stub + p, reinterpret_cast<std::uint64_t>(target) + patch_len);
    p += 8;
    stub[p++] = 0xFF; stub[p++] = 0xE0;
    while (p < k_camera_stub_len)
        stub[p++] = 0x90;
    return true;
}

bool install_camera(std::uint64_t exe_base, const Config &cfg, bool capture_floats)
{
    if (g_camera_active.load(std::memory_order_relaxed))
    {
        if (capture_floats)
            g_camera_copy_enabled.store(true, std::memory_order_release);
        return true;
    }
    if (exe_base == 0 || cfg.camera_rva == 0)
        return false;

    std::uint8_t *target = reinterpret_cast<std::uint8_t *>(exe_base + cfg.camera_rva);
    const std::size_t patch_len = safe_decode_prologue_len(target, 64, 12, k_max_patch_len);
    if (patch_len == 0)
        return false;

    DWORD old_protect = 0;
    if (!perf_probe::virtual_protect_counted(target, patch_len, PAGE_EXECUTE_READWRITE, &old_protect))
        return false;
    std::memcpy(g_camera_saved, target, patch_len);

    g_camera_stub = static_cast<std::uint8_t *>(
        VirtualAlloc(nullptr, k_camera_stub_len, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (g_camera_stub == nullptr)
    {
        DWORD ignored = 0;
        perf_probe::virtual_protect_counted(target, patch_len, old_protect, &ignored);
        return false;
    }
    build_camera_stub(target, g_camera_stub, patch_len);

    std::uint8_t patch[k_max_patch_len] {};
    build_jmp_patch(patch, patch_len, g_camera_stub);
    std::memcpy(target, patch, patch_len);
    perf_probe::virtual_protect_counted(target, patch_len, old_protect, &old_protect);
    perf_probe::flush_instruction_cache_counted(GetCurrentProcess(), target, patch_len);

    g_camera_patch_len = patch_len;
    g_camera_render = target;
    if (capture_floats)
        g_camera_copy_enabled.store(true, std::memory_order_release);
    g_camera_active.store(true, std::memory_order_release);
    return true;
}

bool camera_ready()
{
    return g_camera_active.load(std::memory_order_relaxed) &&
           g_camera_copy_enabled.load(std::memory_order_acquire) &&
           g_camera_count > 0;
}

std::uint64_t camera_generation()
{
    return g_camera_generation.load(std::memory_order_acquire);
}

std::size_t camera_floats(float *out, std::size_t capacity)
{
    std::lock_guard lock(g_camera_mutex);
    const std::size_t n = g_camera_count < capacity ? g_camera_count : capacity;
    std::memcpy(out, g_camera_buf, n * sizeof(float));
    return n;
}

std::uint64_t camera_call_count()
{
    return g_camera_calls.load(std::memory_order_relaxed);
}

std::uint64_t native_camera_fault_count()
{
    return g_native_camera_faults.load(std::memory_order_relaxed);
}

bool build_projection_stub(std::uint8_t *target, std::uint8_t *stub)
{
    const std::uint64_t observer = reinterpret_cast<std::uint64_t>(&on_projection_setter_enter);
    std::size_t p = 0;
    // Shadow space plus two private saved argument slots.
    stub[p++] = 0x48; stub[p++] = 0x83; stub[p++] = 0xEC; stub[p++] = 0x38;
    stub[p++] = 0x48; stub[p++] = 0x89; stub[p++] = 0x4C; stub[p++] = 0x24; stub[p++] = 0x20;
    stub[p++] = 0x48; stub[p++] = 0x89; stub[p++] = 0x54; stub[p++] = 0x24; stub[p++] = 0x28;
    stub[p++] = 0x48; stub[p++] = 0xB8; write_u64(stub + p, observer); p += 8;
    stub[p++] = 0xFF; stub[p++] = 0xD0;
    stub[p++] = 0x48; stub[p++] = 0x8B; stub[p++] = 0x4C; stub[p++] = 0x24; stub[p++] = 0x20;
    stub[p++] = 0x48; stub[p++] = 0x8B; stub[p++] = 0x54; stub[p++] = 0x24; stub[p++] = 0x28;
    stub[p++] = 0x48; stub[p++] = 0x83; stub[p++] = 0xC4; stub[p++] = 0x38;
    std::memcpy(stub + p, g_projection_saved, k_projection_patch_len);
    p += k_projection_patch_len;
    stub[p++] = 0x48; stub[p++] = 0xB8;
    write_u64(stub + p, reinterpret_cast<std::uint64_t>(target) + k_projection_patch_len);
    p += 8;
    stub[p++] = 0xFF; stub[p++] = 0xE0;
    while (p < k_projection_stub_len)
        stub[p++] = 0x90;
    return true;
}

bool install_projection_setter(std::uint64_t exe_base, const Config &cfg)
{
    if (g_projection_active.load(std::memory_order_relaxed))
        return true;
    if (exe_base == 0 || cfg.projection_setter_rva == 0)
        return false;
    std::uint8_t *target = reinterpret_cast<std::uint8_t *>(exe_base + cfg.projection_setter_rva);
    if (std::memcmp(target, k_projection_head, k_projection_patch_len) != 0)
        return false;
    DWORD old_protect = 0;
    if (!perf_probe::virtual_protect_counted(target, k_projection_patch_len, PAGE_EXECUTE_READWRITE, &old_protect))
        return false;
    std::memcpy(g_projection_saved, target, k_projection_patch_len);
    g_projection_stub = static_cast<std::uint8_t *>(
        VirtualAlloc(nullptr, k_projection_stub_len, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (g_projection_stub == nullptr)
    {
        std::memcpy(target, g_projection_saved, k_projection_patch_len);
        perf_probe::virtual_protect_counted(target, k_projection_patch_len, old_protect, &old_protect);
        return false;
    }
    build_projection_stub(target, g_projection_stub);
    std::uint8_t patch[k_projection_patch_len] {};
    build_jmp_patch(patch, k_projection_patch_len, g_projection_stub);
    std::memcpy(target, patch, k_projection_patch_len);
    perf_probe::virtual_protect_counted(target, k_projection_patch_len, old_protect, &old_protect);
    perf_probe::flush_instruction_cache_counted(GetCurrentProcess(), target, k_projection_patch_len);
    g_projection_setter = target;
    g_w2c_offset.store(try_resolve_w2c_offset_from_proj_setter(target), std::memory_order_release);
    g_projection_active.store(true, std::memory_order_release);
    return true;
}

bool projection_ready()
{
    return g_projection_active.load(std::memory_order_relaxed) &&
        g_projection_generation.load(std::memory_order_acquire) != 0;
}

bool projection_w2c_resolved()
{
    return g_w2c_offset.load(std::memory_order_acquire) != 0;
}

std::uint32_t projection_w2c_offset()
{
    return g_w2c_offset.load(std::memory_order_acquire);
}

std::uint64_t projection_generation()
{
    return g_projection_generation.load(std::memory_order_acquire);
}

std::size_t projection_matrix(float *out, std::size_t capacity, std::uint64_t *camera_ptr)
{
    if (out == nullptr || capacity < 16)
        return 0;
    std::lock_guard lock(g_projection_mutex);
    std::memcpy(out, g_projection_matrix, sizeof(g_projection_matrix));
    if (camera_ptr != nullptr)
        *camera_ptr = g_projection_camera;
    return 16;
}

bool latest_camera_pose(CameraPose &out)
{
    void *native_cam = nullptr;
    float fov_y = 0.0f;
    float near_v = 0.0f;
    float far_v = 0.0f;
    CameraPose cached {};
    {
        std::lock_guard lock(g_projection_mutex);
        native_cam = g_last_native_cam;
        fov_y = g_last_fov_y;
        near_v = g_last_near;
        far_v = g_last_far;
        cached = g_camera_pose;
    }
    // 2026-12-20：在锁外直读实时 [native_cam + w2c_offset]，避免 OnPreCull 时序滞后或持锁读取游戏内存。
    const std::uint32_t w2c_off = g_w2c_offset.load(std::memory_order_acquire);
    if (native_cam != nullptr && w2c_off != 0 && fov_y > 0.0f)
    {
        float w2c[16] {};
        CameraPose live {};
        if (try_read_matrix_at_offset(native_cam, w2c_off, w2c) &&
            extract_pose_from_w2c(w2c, fov_y, near_v, far_v, live))
        {
            out = live;
            return true;
        }
    }
    if (!cached.valid)
        return false;
    out = cached;
    return true;
}

bool active_offsets(FieldOffsets &out)
{
    if (!g_offsets.valid)
        return false;
    out = g_offsets;
    return true;
}

// 2026-12-16（跨版本语义适配）：基于跨版本语义签名定位 FFX_FSR2 方法与字段偏移。
bool detect_ffx12_callsite(std::uint64_t exe_base, SemanticCallsite &out)
{
    out = SemanticCallsite {};
    std::uint64_t il2_va = 0, il2_end = 0, image_size = 0;
    std::vector<std::uint32_t> rvas;
    if (!collect_il2cpp_rvas(exe_base, il2_va, il2_end, rvas, &image_size) || image_size == 0)
        return false;

    static constexpr std::uint8_t k_halton_cmp[6] = {0x81, 0xFA, 0xFE, 0xFF, 0xFF, 0x7F};
    static constexpr std::uint8_t k_matrix_head[16] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
        0xEC, 0x20, 0x48, 0x8B, 0xFA, 0x48, 0x8B, 0xD9,
    };
    static constexpr std::uint8_t k_bool_head[19] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20,
        0x0F, 0xB6, 0xFA, 0x48, 0x8B, 0xD9, 0x48, 0x85, 0xC9,
    };

    // 1) 在 il2cpp 段通过 VirtualQuery + SEH 分块扫描 Halton 常量 81 FA FE FF FF 7F
    std::vector<std::size_t> cam_candidates;
    constexpr std::size_t k_chunk = 64 * 1024;
    std::vector<std::uint8_t> buf(k_chunk + 5);
    std::uintptr_t cur = static_cast<std::uintptr_t>(exe_base + il2_va);
    const std::uintptr_t il2_end_ptr = static_cast<std::uintptr_t>(exe_base + il2_end);
    while (cur < il2_end_ptr)
    {
        MEMORY_BASIC_INFORMATION mbi {};
        if (VirtualQuery(reinterpret_cast<const void *>(cur), &mbi, sizeof(mbi)) != sizeof(mbi) ||
            mbi.RegionSize == 0)
            break;
        const std::uintptr_t reg_lo = (std::max)(cur, reinterpret_cast<std::uintptr_t>(mbi.BaseAddress));
        const std::uintptr_t reg_hi = (std::min)(
            il2_end_ptr, reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize);
        cur = reg_hi;
        const bool exec = (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ |
            PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0 ||
            !exec || reg_hi <= reg_lo || reg_hi - reg_lo < sizeof(k_halton_cmp))
            continue;

        const std::size_t reg_len = static_cast<std::size_t>(reg_hi - reg_lo);
        for (std::size_t off = 0; off + sizeof(k_halton_cmp) <= reg_len; off += k_chunk)
        {
            const std::size_t to_copy = (std::min)(k_chunk + 5, reg_len - off);
            if (to_copy < sizeof(k_halton_cmp))
                break;
            if (!safe_copy_bytes(reinterpret_cast<const void *>(reg_lo + off), buf.data(), to_copy))
                continue;
            const std::size_t scan_end = (off + k_chunk < reg_len) ? k_chunk : (to_copy - sizeof(k_halton_cmp) + 1);
            for (std::size_t j = 0; j < scan_end && j + sizeof(k_halton_cmp) <= to_copy; ++j)
            {
                if (std::memcmp(buf.data() + j, k_halton_cmp, sizeof(k_halton_cmp)) != 0)
                    continue;
                const std::uint32_t hit_rva =
                    static_cast<std::uint32_t>(reg_lo + off + j - static_cast<std::uintptr_t>(exe_base));
                const auto it = std::upper_bound(rvas.begin(), rvas.end(), hit_rva);
                if (it == rvas.begin())
                    continue;
                const std::size_t fn_idx = static_cast<std::size_t>((it - rvas.begin()) - 1);
                if (std::find(cam_candidates.begin(), cam_candidates.end(), fn_idx) == cam_candidates.end())
                    cam_candidates.push_back(fn_idx);
            }
        }
    }

    // 2) 在 Halton 候选中匹配 MatrixSetter(16B) + <=24B + imm==0 + BoolSetter(19B)
    struct CameraMatch
    {
        std::size_t cam_idx = 0;
        std::uint32_t cam_rva = 0;
        std::uint32_t proj_rva = 0;
        std::uint32_t bool_rva = 0;
        std::vector<std::uint8_t> code;
    };
    std::vector<CameraMatch> cam_matches;
    std::vector<std::uint8_t> target_head;
    target_head.reserve(sizeof(k_bool_head));
    for (const std::size_t fn_idx : cam_candidates)
    {
        const std::uint32_t fn_rva = rvas[fn_idx];
        const std::uint32_t next_rva = (fn_idx + 1 < rvas.size())
            ? rvas[fn_idx + 1]
            : static_cast<std::uint32_t>(il2_end);
        if (next_rva <= fn_rva || next_rva - fn_rva < 32u || next_rva - fn_rva > 0x10000u)
            continue;
        std::vector<std::uint8_t> code;
        if (!read_committed_range(exe_base, fn_rva, next_rva - fn_rva, true, code))
            continue;

        struct Site { std::size_t off; std::uint32_t target; bool is_matrix; bool is_bool; int imm; };
        std::vector<Site> sites;
        for (std::size_t i = 0; i + 5 <= code.size(); ++i)
        {
            if (code[i] != 0xE8)
                continue;
            std::int32_t rel = 0;
            std::memcpy(&rel, code.data() + i + 1, 4);
            const std::int64_t target =
                static_cast<std::int64_t>(fn_rva) + static_cast<std::int64_t>(i) + 5 + rel;
            // 2026-12-16（跨段目标范围修正）：MatrixSetter/BoolSetter 位于 .text 节（VA 小于 il2cpp 节），
            // 仅限定在 PE 镜像 SizeOfImage 内并通过 read_committed_range 校验可执行非保护页后读取 19 字节序言。
            if (target <= 0 ||
                static_cast<std::uint64_t>(target) + sizeof(k_bool_head) > image_size)
                continue;
            if (!read_committed_range(exe_base, static_cast<std::uint32_t>(target),
                                      sizeof(k_bool_head), true, target_head) ||
                target_head.size() < sizeof(k_bool_head))
                continue;
            const bool is_bool = (std::memcmp(target_head.data(), k_bool_head, sizeof(k_bool_head)) == 0);
            const bool is_matrix = !is_bool &&
                (std::memcmp(target_head.data(), k_matrix_head, sizeof(k_matrix_head)) == 0);
            if (!is_bool && !is_matrix)
                continue;
            sites.push_back({i, static_cast<std::uint32_t>(target), is_matrix, is_bool,
                             parse_callsite_imm(code.data(), i)});
        }

        std::uint32_t matched_proj = 0;
        std::uint32_t matched_bool = 0;
        std::size_t pair_hits = 0;
        for (std::size_t a = 0; a < sites.size(); ++a)
        {
            if (!sites[a].is_matrix)
                continue;
            for (std::size_t b = a + 1; b < sites.size(); ++b)
            {
                if (sites[b].off - sites[a].off > 24u)
                    break;
                if (sites[b].is_bool && sites[b].imm == 0)
                {
                    matched_proj = sites[a].target;
                    matched_bool = sites[b].target;
                    ++pair_hits;
                }
            }
        }
        if (pair_hits == 1)
            cam_matches.push_back({fn_idx, fn_rva, matched_proj, matched_bool, std::move(code)});
    }
    if (cam_matches.size() != 1)
        return false;

    const CameraMatch &cam = cam_matches[0];
    FieldOffsets offsets {};
    if (!extract_camera_offsets(cam.code, offsets.frame_index, offsets.render_size, offsets.jitter))
        return false;

    // 3) 在 [cam_idx + 1 .. cam_idx + 40] 搜索唯一 FFX_FSR2::Render 与 m_DisplaySize
    const std::size_t win_end = (std::min)(cam.cam_idx + 41u, rvas.size());
    struct RenderMatch
    {
        std::uint32_t render_rva = 0;
        std::uint32_t display_size = 0;
    };
    std::vector<RenderMatch> render_matches;
    for (std::size_t idx = cam.cam_idx + 1; idx < win_end; ++idx)
    {
        const std::uint32_t fn_rva = rvas[idx];
        const std::uint32_t next_rva = (idx + 1 < rvas.size())
            ? rvas[idx + 1]
            : static_cast<std::uint32_t>(il2_end);
        if (next_rva <= fn_rva || next_rva - fn_rva < 32u || next_rva - fn_rva > 0x10000u)
            continue;
        std::vector<std::uint8_t> code;
        if (!read_committed_range(exe_base, fn_rva, next_rva - fn_rva, true, code))
            continue;
        std::uint32_t disp_sz = 0;
        if (match_render_and_display_size(code, offsets.frame_index, offsets.render_size,
                                          offsets.jitter, disp_sz))
        {
            render_matches.push_back({fn_rva, disp_sz});
        }
    }
    if (render_matches.size() != 1)
        return false;

    offsets.display_size = render_matches[0].display_size;
    offsets.valid = true;
    if (!field_offsets_valid(offsets))
        return false;

    out.render_rva = render_matches[0].render_rva;
    out.ucb_rva = 0;
    out.camera_rva = cam.cam_rva;
    out.projection_setter_rva = cam.proj_rva;
    out.bool_setter_rva = cam.bool_rva;
    out.offsets = offsets;
    return true;
}

// 兼容旧调用方的包装接口
bool detect_ffx12_method_rvas(std::uint64_t exe_base,
                              std::uint32_t &render_rva,
                              std::uint32_t &ucb_rva,
                              std::uint32_t &camera_rva)
{
    render_rva = 0;
    ucb_rva = 0;
    camera_rva = 0;
    SemanticCallsite cs {};
    if (!detect_ffx12_callsite(exe_base, cs))
        return false;
    render_rva = cs.render_rva;
    ucb_rva = cs.ucb_rva;
    camera_rva = cs.camera_rva;
    return true;
}

} // namespace il2cpp_callsite
