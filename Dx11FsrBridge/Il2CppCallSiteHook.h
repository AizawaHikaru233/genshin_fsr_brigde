#pragma once
// Il2CppCallSiteHook.h — 游戏 il2cpp 驱动方法调用点钩子（Phase 1.5 落地）。
// 背景：7.0 的 FFX_FSR2::Render 位于 exe_base + 0x06B59670（经 g_MethodPointers
// 全量匹配 + 字段偏移字节验证，见 D:\Dump\work\fsr2-callsite-70.md）。
// 本模块对 Render 做 12 字节绝对跳转 patch（mov rax,stub; jmp rax）：
//   observe 模式：stub 计数后透传原函数（零行为改变，验证调用点 + 调用频率）；
//   skip 模式：stub 直接返回（实验性：会切断桥 Mode 2 的 jitter/触发链，勿与
//   Fsr2TranslationMode=2 同开；仅用于隔离测试）。
// 安装前验证 Render/UpdateCommandBuffer 序言字节，不匹配则放弃（回退 draw 层家族跳过）。

#include <cstddef>
#include <cstdint>
#include <vector>

namespace il2cpp_callsite
{
// 2026-12-16（跨版本语义适配）：FFX_FSR2 实例字段偏移（由语义扫描动态解析）。
struct FieldOffsets
{
    std::uint32_t jitter = 0;
    std::uint32_t frame_index = 0;
    std::uint32_t render_size = 0;
    std::uint32_t display_size = 0;
    bool valid = false;
};

// 校验 4 个字段偏移：valid 为真、互异、4 字节对齐且落在 [0x10, 0x200]。
inline bool field_offsets_valid(const FieldOffsets &offsets)
{
    if (!offsets.valid)
        return false;
    const std::uint32_t vals[4] = {
        offsets.jitter,
        offsets.frame_index,
        offsets.render_size,
        offsets.display_size,
    };
    for (int i = 0; i < 4; ++i)
    {
        if (vals[i] < 0x10u || vals[i] > 0x200u || (vals[i] % 4u) != 0u)
            return false;
        for (int j = i + 1; j < 4; ++j)
        {
            if (vals[i] == vals[j])
                return false;
        }
    }
    return true;
}

// 2026-12-16（跨版本语义适配）：语义特征定位输出。
struct SemanticCallsite
{
    std::uint32_t render_rva = 0;
    std::uint32_t ucb_rva = 0;
    std::uint32_t camera_rva = 0;
    std::uint32_t projection_setter_rva = 0;
    std::uint32_t bool_setter_rva = 0;
    FieldOffsets offsets {};
};

struct Config
{
    bool skip_render = false;
    std::uint32_t render_rva = 0;            // 2026-12-16：默认归零，仅作显式 ini 手工覆盖口
    std::uint32_t update_cmd_buffer_rva = 0; // 2026-12-16：0 时跳过 UCB 校验
    bool capture_camera = false;             // 2026-08-26：抓取游戏真实相机参数
    std::uint32_t camera_rva = 0;            // 2026-12-16：默认归零
    bool capture_projection = false;         // 只读抓取已构造的 jittered projection matrix
    std::uint32_t projection_setter_rva = 0; // 2026-12-16：默认归零
    FieldOffsets offsets {};                 // 2026-12-16：语义解析出的字段偏移
};

// 2026-12-20（FSR 4.0.2 MLFI 相机位姿）：动态解析 native GetWorldToCameraMatrix 并提取透视主相机位姿与垂直 FOV。
// 2026-12-21：新增 near_plane / far_plane，从透视投影矩阵动态反算真实近远裁剪面。
struct CameraPose
{
    float position[3] { 0.0f, 0.0f, 0.0f };
    float up[3] { 0.0f, 1.0f, 0.0f };
    float right[3] { 1.0f, 0.0f, 0.0f };
    float forward[3] { 0.0f, 0.0f, 1.0f };
    float fov_y = 0.0f;
    float near_plane = 0.0f;
    float far_plane = 0.0f;
    bool valid = false;
};

// 2026-12-22（DLSS-G 真实相机矩阵）：由语义特征动态提取的 Unity 原生相机字段偏移。
struct NativeCameraOffsets
{
    std::uint32_t cached_ptr = 0;
    std::uint32_t world_to_cam = 0;
    std::uint32_t proj = 0;
    std::uint32_t fov = 0;
    std::uint32_t aspect = 0;
    std::uint32_t near_clip = 0;
    std::uint32_t far_clip = 0;
    bool valid = false;
};

// 2026-12-22（DLSS-G 真实相机矩阵）：在 Unity 主线程 on_render_enter 读取的当帧原生相机快照。
// 注意：fov_deg 为 Unity 原生 m_FieldOfView 角度制（非弧度）；下游填充 FrameInput 时显式转换。
struct NativeCameraSnapshot
{
    bool valid = false;
    bool orthographic = false;
    std::uint64_t camera_id = 0;
    float w2c[16] {};
    float fov_deg = 0.0f;
    float aspect = 0.0f;
    float near_clip = 0.0f;
    float far_clip = 0.0f;
};

// stub 从 FFX_FSR2 实例捕获的每帧参数（字段偏移来自 6.6/6.7 dump，getter 字节已实证）
struct CapturedParams
{
    std::uint64_t instance = 0; // this 指针（区分多实例/多相机渲染）
    std::uint64_t context = 0;  // Render 第二参数（渲染上下文，可能含相机参数）
    std::uint32_t render_w = 0, render_h = 0;
    std::uint32_t display_w = 0, display_h = 0;
    std::uint32_t frame_index = 0;
    float jitter_x = 0.0f, jitter_y = 0.0f;
    CameraPose camera_pose {};
    NativeCameraSnapshot camera {};
};

// One concrete FFX_FSR2::Render invocation.  The draw hook must consume a
// token, not guess from a mutable "latest parameters" snapshot.
struct RenderToken
{
    CapturedParams params {};
    std::uint64_t generation = 0;
    std::uint64_t capture_tick = 0;
};

// 安装钩子。失败时原代码未改动（调用方应回退到 draw 层家族跳过）。
//
// ⚠️ 2026-09-23：**失败原因通过 `out_reason` 如实报出**。
// 此前 6 条失败路径一律静默 `return false`，调用点只知道"失败了"，
// **分不清是 RVA 为 0、序言不匹配（游戏更新）还是 VirtualAlloc 失败** ——
// 而这三者的处置完全不同（前者是配置问题、中者是版本问题、后者是资源问题）。
//
// 为什么不用日志：本 TU **刻意不依赖 BridgeLogger**（测试目标只编译本 cpp，
// 引入日志会破坏其链接）。记录由调用点负责，本模块只负责**如实报告原因**。
// 取值：`bad_rva` / `render_prologue_mismatch` / `ucb_relation_mismatch` /
//       `ucb_prologue_mismatch` / `protect_failed` / `alloc_failed`
bool install(std::uint64_t exe_base, const Config &cfg, const char **out_reason = nullptr);
// 还原原字节（DLL_PROCESS_DETACH 调用）。
//
// ⚠️ 2026-09-23：**不再释放 stub**（详见实现处注释：还原只能阻止"新的"跳入，
// 无法排除已有线程正执行在 stub 内；stub 仅 64 字节，泄漏远优于崩溃）。
void shutdown();
bool active();
// observe/skip 模式下 stub 累计的 Render 调用次数。
std::uint64_t render_call_count();
// 参数捕获：每次 Render 调用（stub 透传时）更新；返回捕获代数（桥据此判断新鲜度）。
std::uint64_t params_generation();
bool last_params(CapturedParams &out);
// 2026-08-25（多实例修复）：按实例存储参数——主/UI 实例的 Render 各自更新自己的
// 参数与代次，避免 UI 实例污染主实例的 dispatch（参数错用 + 代次门控阻塞 = 交替输出）。
// instance=0 时返回全局最新（兼容旧调用方）。
bool last_params_for(std::uint64_t instance, CapturedParams &out, std::uint64_t &generation);
// Return the newest unconsumed Render token for this exact instance and render
// size.  A successful SDK dispatch must subsequently retire that generation
// and every older pending token for the same instance.
bool latest_pending_render_token_for(std::uint64_t instance,
                                     std::uint32_t render_w, std::uint32_t render_h,
                                     RenderToken &out,
                                     std::uint32_t display_w = 0, std::uint32_t display_h = 0);
bool consume_render_token_for(std::uint64_t instance, std::uint64_t generation);
// 2026-09-19：pending 环形槽每实例只有 4 个，写满时**覆盖最旧** token。
// 旧实现是静默的——桥侧只会看到"某个 Render 代次永远等不到 token"，
// 却无从判断是识别失败还是被环形覆盖。此计数让该情形**可观测**：
// 非零即说明 4 槽不足（同一实例在 4 次 Render 内未被消费），应扩大环形或查消费路径。
std::uint64_t pending_overflow_count();
// 已记录的实例列表（用于 draw→实例匹配）。
void known_instances(std::uint64_t *out, std::size_t capacity, std::size_t &count);
// 上一帧 jitter 需按实例隔离：桥用 instance 区分 jdelay 状态，故提供按实例的帧代次辅助。
std::uint64_t params_generation_for(std::uint64_t instance);
// 2026-12-19（1.0/超采样最小验证）：某实例首次出现或 (render_size, display_size) 变化时
// 在锁外触发回调；通过函数指针而非直接依赖 BridgeLogger，保持 Il2CppCallSiteHookTest 独立链接。
using SizeChangeCallback = void(*)(std::uint64_t instance,
                                   std::uint32_t render_w, std::uint32_t render_h,
                                   std::uint32_t display_w, std::uint32_t display_h,
                                   std::uint64_t render_calls);
void set_size_change_callback(SizeChangeCallback cb);

// 2026-12-22（DLSS-G 真实相机矩阵）：从 camera_rva / projection_setter_rva 动态提取原生偏移。
bool extract_native_camera_offsets(std::uint64_t exe_base,
                                   std::uint32_t camera_rva,
                                   std::uint32_t proj_setter_rva,
                                   NativeCameraOffsets &out);
// 发布已验证的原生相机偏移（atomic_bool 守卫，零锁读）。
void set_native_camera_offsets(const NativeCameraOffsets &offsets);

// 2026-08-26（AA 修复）：相机参数捕获——ConfigureJitteredProjectionMatrix(camera)
// 每帧把本帧 jitter 写进相机投影矩阵（OnPreCull 调用，rdx=camera 结构体指针）。
// 抓取其结构体前 64 个 float（512B），用于确定游戏真实 near/far/FOV（RE 未确定）。
bool install_camera(std::uint64_t exe_base, const Config &cfg, bool capture_floats = true);
bool camera_ready();
std::uint64_t camera_generation();
std::size_t camera_floats(float *out, std::size_t capacity); // 拷贝捕获到的相机前段浮点
std::uint64_t camera_call_count();
std::uint64_t native_camera_fault_count();

// 在 ConfigureJitteredProjectionMatrix 的已确认 setter 入口观察最终 4x4 矩阵。
// 只复制 setter 的 rdx 入参，绝不修改 Camera 或矩阵内容。
bool install_projection_setter(std::uint64_t exe_base, const Config &cfg);
bool projection_ready();
bool projection_w2c_resolved();
std::uint32_t projection_w2c_offset();
std::uint64_t projection_generation();
std::size_t projection_matrix(float *out, std::size_t capacity, std::uint64_t *camera_ptr);
bool latest_camera_pose(CameraPose &out);

// RVA 自动识别：扫描 exe 代码段找 render 序言 + ucb 序言（固定偏移配对）的候选。
// 国际服/版本更新时 RVA 偏移不同——用序言特征对齐（输出候选 RVA 供配置/验证）。
std::vector<std::uint32_t> scan_render_candidates(std::uint64_t exe_base,
                                                  std::uint32_t render_rva, std::uint32_t ucb_rva);

// 2026-12-16（跨版本语义适配）：RIP 无关 x64 序言指令边界解码。
// 仅接受 push reg / sub rsp, imm / mov [rsp+disp], reg / mov r64, r64 (mod==3) /
// lea rbp, [rsp+disp] / movaps [rsp+disp], xmm6..15；遇未知指令、RIP 相对寻址或
// 跳转/调用指令立即停止。返回满足 [min_len, max_len] 的最小指令边界，失败返回 0。
inline std::size_t decode_safe_prologue_len(const std::uint8_t *code, std::size_t avail,
                                            std::size_t min_len, std::size_t max_len)
{
    if (code == nullptr || avail < min_len || min_len == 0 || max_len < min_len)
        return 0;

    std::size_t pos = 0;
    while (pos < avail && pos < max_len)
    {
        const std::size_t rem = avail - pos;
        const std::uint8_t b0 = code[pos];
        std::size_t insn_len = 0;

        if (b0 >= 0x50 && b0 <= 0x57)
        {
            // push r64 (rax..rdi)
            insn_len = 1;
        }
        else if (b0 == 0x41 && rem >= 2 && code[pos + 1] >= 0x50 && code[pos + 1] <= 0x57)
        {
            // push r8..r15
            insn_len = 2;
        }
        else if (b0 == 0x48 && rem >= 4 && code[pos + 1] == 0x83 && code[pos + 2] == 0xEC)
        {
            // sub rsp, imm8
            insn_len = 4;
        }
        else if (b0 == 0x48 && rem >= 7 && code[pos + 1] == 0x81 && code[pos + 2] == 0xEC)
        {
            // sub rsp, imm32
            insn_len = 7;
        }
        else if ((b0 == 0x48 || b0 == 0x49 || b0 == 0x4C || b0 == 0x4D) &&
                 rem >= 3 && code[pos + 1] == 0x89)
        {
            const std::uint8_t modrm = code[pos + 2];
            const std::uint8_t mod = (modrm >> 6) & 3u;
            const std::uint8_t rm = modrm & 7u;
            if (mod == 3u)
            {
                // mov r64, r64
                insn_len = 3;
            }
            else if ((b0 == 0x48 || b0 == 0x4C) && rm == 4u && rem >= 4 && code[pos + 3] == 0x24)
            {
                // mov [rsp+disp], reg（仅接受 SIB == 0x24）
                if (mod == 0u)
                {
                    insn_len = 4;
                }
                else if (mod == 1u && rem >= 5)
                {
                    const auto disp8 = static_cast<std::int8_t>(code[pos + 4]);
                    (void)disp8;
                    insn_len = 5;
                }
                else if (mod == 2u && rem >= 8)
                {
                    insn_len = 8;
                }
            }
        }
        else if (b0 == 0x48 && rem >= 4 && code[pos + 1] == 0x8D)
        {
            const std::uint8_t modrm = code[pos + 2];
            const std::uint8_t mod = (modrm >> 6) & 3u;
            const std::uint8_t rm = modrm & 7u;
            if (mod != 3u && rm == 4u && code[pos + 3] == 0x24)
            {
                // lea rbp/reg, [rsp+disp]
                if (mod == 0u)
                {
                    insn_len = 4;
                }
                else if (mod == 1u && rem >= 5)
                {
                    const auto disp8 = static_cast<std::int8_t>(code[pos + 4]);
                    (void)disp8;
                    insn_len = 5;
                }
                else if (mod == 2u && rem >= 8)
                {
                    insn_len = 8;
                }
            }
        }
        else if ((b0 == 0x0F && rem >= 4 && code[pos + 1] == 0x29) ||
                 (b0 == 0x44 && rem >= 5 && code[pos + 1] == 0x0F && code[pos + 2] == 0x29))
        {
            // movaps [rsp+disp], xmm6..15
            const std::size_t prefix = (b0 == 0x44) ? 1u : 0u;
            const std::uint8_t modrm = code[pos + prefix + 2];
            const std::uint8_t mod = (modrm >> 6) & 3u;
            const std::uint8_t rm = modrm & 7u;
            if (mod != 3u && rm == 4u && code[pos + prefix + 3] == 0x24)
            {
                if (mod == 0u)
                {
                    insn_len = prefix + 4;
                }
                else if (mod == 1u && rem >= prefix + 5)
                {
                    const auto disp8 = static_cast<std::int8_t>(code[pos + prefix + 4]);
                    (void)disp8;
                    insn_len = prefix + 5;
                }
                else if (mod == 2u && rem >= prefix + 8)
                {
                    insn_len = prefix + 8;
                }
            }
        }

        if (insn_len == 0 || pos + insn_len > max_len)
            break;
        pos += insn_len;
        if (pos >= min_len)
            return pos;
    }

    return (pos >= min_len && pos <= max_len) ? pos : 0;
}

// 2026-12-16：查询当前生效的字段偏移（供日志输出）。
bool active_offsets(FieldOffsets &out);

// 2026-12-16（跨版本语义适配）：基于语义签名定位 FFX_FSR2 方法与字段偏移。
bool detect_ffx12_callsite(std::uint64_t exe_base, SemanticCallsite &out);

// 特征识别（优先于硬编码 RVA）：兼容旧调用方的包装接口。
bool detect_ffx12_method_rvas(std::uint64_t exe_base,
                              std::uint32_t &render_rva,
                              std::uint32_t &ucb_rva,
                              std::uint32_t &camera_rva);
} // namespace il2cpp_callsite
