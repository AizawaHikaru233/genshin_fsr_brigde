// NgxDecisions.h —— NGX 决策层的**纯决策头**（header-only：零 D3D / 零日志 / 零全局 / 零 I/O）。
//
// ============================================================================
// 这一层是什么
// ============================================================================
// NgxBackend.cpp 的 ensure_init() / dispatch() 里有一批「只看输入、不问环境」的判据（HDR 两态
// 判定、输入位图 flags、CreateFeature 重试窗口、跨 key 复用、零拷贝方向 …）。它们现在内联在
// 每帧 / 每次初始化的路径上：既不能在宿主上单独跑，也没有一条「实现 == 规格」的可执行断言 ——
// 而宿主单测是本仓库唯一能在没有游戏进程时变红的东西（AGENTS.md §一.6：不许用「逻辑上正确」代替实测）。
//
// 本文件把这些判据一段一段搬出来：输入是调用点已经算好的标量 / 枚举，输出是一个只读结果 struct，
// 副作用（写 g_*、写实例字段、打日志、置放手位）**全部留在调用点**，一条都不许跟着搬。
//
// 为什么必须是 header-only（而不是 .h + .cpp）：
//   这是唯一能让「测试执行的代码」与「生产执行的代码」是**同一份源码**的形态。测试 target 与桥的
//   主 target 各自 #include 本文件；若拆成 TU，测试要么复制一份转录（oracle 与实现同源 ⇒ 等价性
//   证明失效），要么为多一个 TU 多改一处构建配置而收益为零。
//   ⇒ 代价是所有函数都必须显式 inline，见下面第 ⑦ 条。
//
// ============================================================================
// 禁令（这就是「纯」的可执行定义；NgxDecisionsTest 的 L2 扫描逐项断言 0 命中）
// ============================================================================
// ① 禁止任何 D3D / DXGI / 平台接口头（d3d11.h、dxgi.h、dxgi1_*.h、windows.h、nvsdk_ngx*.h …）。
//    为什么：本层要能在**没有 GPU、没有游戏进程、没有 NGX SDK** 的宿主上被单测直接跑，与
//    NgxParamMapTest / NgxProviderPickTest / NgxFeatureGateTest 是同一条纪律。接口头一旦进来，
//    测试目标就要链 d3d11.lib、要造真设备 —— 等于把判据的可测性抵押给实机。
//    白名单只有纯枚举 / 常量头：当前是 <cstdint>。本层不出现任何 D3D / DXGI 类型，
//    HDR 判据只用 int / bool 表达；新增头必须同一批登记（同时改本节与 NgxDecisionsTest
//    的期望集合，否则 L2 扫描立刻红）。
// ② 禁止 log_ngx 一类的日志调用。为什么：日志形状（格式串逐字节 + 同一段内相对顺序 + 触发条件）
//    是**唯一**的实机取证入口。判据搬走时若顺手把日志文本改一个字、或把 if 挡在实参求值之内，
//    验收 grep 会静默恒 0 命中而编译零告警 —— 这正是 AGENTS.md §三 #21 的形态（「检查通过」被
//    当成「内容正确」）。故日志留在调用点，本层只返回「该打哪一条」所需的枚举 / 原因串。
// ③ 禁止读全局 / static 可变状态。为什么：读全局 ⇒ 函数输出不再只由入参决定 ⇒ 宿主测试必须伪造
//    全局才能测，测试与生产之间就多出一层「这份全局在真机上是什么值」的不可验证假设，而这一层
//    在宿主上永远测不出来。需要的事实一律由调用点当参数传进来（时间同理：注入 now_ms，不吃时钟）。
// ④ 禁止 I/O、时间、随机。为什么：三者在宿主上不可复现（文件缺失 / 时钟推进 / 随机种子），会让
//    「同一组输入永远同一组输出」这条等价判据失效；而等价判据是搬家唯一的安全网。
// ⑤ 禁止抛异常。为什么：调用点在 DLL 里、在每帧路径上，异常跨 DLL 边界会崩游戏（AGENTS.md
//    §二.3）。且本层没有「表达失败」的需求：所有分支都必须返回一个确定的结果，失败语义由调用点
//    用既有的失败终态表达。
// ⑥ 禁止 <string> / <vector> / std::wstring 一类堆分配容器。为什么：调用点在逐帧路径上，容器意味着
//    每帧分配与缓存行为抖动（AGENTS.md §二.5 热路径红线：历史上每 draw 两个 QPC 就吃掉 7~8% 帧数）。
//    本层只用标量与定长小 struct，结果按值返回，编译器可以整个放进寄存器。
// ⑦ inline 纪律：**每一个函数都必须显式写 inline**，constexpr 函数也要写。为什么：C++17 起
//    constexpr 隐式内联，但「显式的那个词」才是能被文本判据钉住的东西；而 header-only 却不写
//    inline 的函数会被每个包含它的 TU 各定义一份（轻则多份拷贝，重则 ODR 冲突，且往往到链接期
//    或运行期才暴露）。显式写出之后，「非 inline 的函数定义 = 0 命中」才是一条有意义的判据。
// ⑧ 禁止在签名里出现任何 D3D / DXGI 接口类型（按值、按指针、按引用都不行）—— 同 ①，这类类型
//    只要出现在本层，纯层的「任意机器可跑」就不成立了。
//
// 形态（按候选分批追加，**每批只追加、不改前一批的函数**，批与批之间可单独 revert，AGENTS.md §一.3）：
//   ★ 本批破例：阶段 4 批次 1 是**契约变更**（NgxHdr 三态 → 两态），A-1 的两个函数签名与实现
//     必须同批改 —— 否则壳侧会留下只被单测调用的死代码。破例范围仅限 A-1，其余候选仍只追加。
//   ★ 本批破例（D-9）：修改 A-4 的 is_retry_eligible_rc 函数体 —— 把硬编码的 0xBAD00010u 换成常量
//     kRetryEligibleRc（与厂商枚举的对应由 NgxBackend.cpp 的 static_assert 钉死）。破例范围仅限该
//     函数体，其余批次仍只追加。
//   ★ 本批破例（M-1）：修改 A-5 的 ReuseFacts / ReuseAction / instance_reuse —— 6 事实扩为 7 事实、
//     四值枚举扩为五值枚举（新增 CrossReuseKeepFailLatch），防止同尺寸跨 key 切换击穿 feature_create_failed 退避。
//   ★ 本批破例（M-6）：拆分 A-6 的 zc_gate_early —— 拆成 zc_gate_config（4 个配置事实）与
//     zc_gate_pointers（3 个纯指针事实），消除调用点三个占位 false 与双次调用；A-6 总覆盖（16 + 8 + 16）不变。
//   当前已有 A-1（HDR 两态判定，2 个函数）、A-3（CreateFlags 输入位图，1 个函数 + 三个位常量）、
//   A-4（CreateFeature 重试判据，2 个函数 + 两个常量）、A-5（跨 key 复用判据，1 个函数 +
//   一个 facts 聚合体 + 一个五值枚举）与 A-6（零拷贝判定树，3 个函数 + 两个 facts 聚合体 +
//   三个枚举）。
//   每个函数落地时头注必须写清三件事：① 它替的是
//   NgxBackend.cpp 的哪一段（符号锚点 + 基线行号，行号会腐烂故必须同时给符号）；② 入参里哪些字段是
//   **日志契约**（改了就改日志）；③ 它**不**做什么。
//
// 2026-11-30（阶段 2b 脚手架）：新增。本批不含任何决策函数，NgxBackend.cpp 一行未动；
//   注册进构建的只有 NgxDecisionsTest（宿主测试，不进 DLL）。
// 2026-11-30（阶段 2b A-1）：新增 hdr_value / hdr_source_name，替 NgxBackend.cpp 的 resolve_is_hdr
//   判定；当时同批引入 <dxgiformat.h>、壳侧保留原签名与 4 处 g_hdr 回写（2026-12-01 两态化已取代，见下）。
// 2026-12-01（阶段 4 批次 1）：NgxHdr 三态 → 两态。hdr_value 收成 hdr_value(int)、hdr_source_name
//   收成 hdr_source_name(int, bool)，三个来源串的唯一产出点搬进本层；<dxgiformat.h> 随之移除
//   （本层不再出现任何 DXGI 类型）。壳侧 g_hdr 回写由 4 处收敛为 1 处（最后 1 处已于 2026-12-05 随死状态清理删除）。
// 2026-11-30（阶段 2b A-3）：新增 flags_input_bits，并把三个位常量自 NgxBackend.cpp 搬入本层。
//   壳侧两处（flags_input_bits / build_create_flags）改成引用同一份映射；两个 accessor 的读取位置、
//   次数与顺序一律不动（原 a8274c8:3064-3070 的硬边界，见下方 A-3 段）。
// 2026-11-30（阶段 2b A-4）：新增 is_retry_eligible_rc / should_retry_create，并把最小重试间隔
//   kFeatureCreateRetryMinMs 自 NgxBackend.cpp 搬入本层（全仓库唯一一份定义，减法也只在纯层做）。
//   壳侧只重排了「取 key_equal / 读时钟 / 调纯函数」三句，key_fail 与 key_retry 两条日志、
//   两处字段写入（4 写 + 5 清）逐字留在原地。
// 2026-11-30（阶段 2b A-5）：新增 ReuseFacts / ReuseAction / instance_reuse，替 NgxBackend.cpp 的
//   ensure_instance 的四条复用判据（同 key / 门控 / 六项尺寸格式 / 资源完整性）。
//   ★ 只搬判据：壳侧的 1 条 InstReuseSkip 日志（模板实参、独立限频槽）、1 条 reuse 日志、
//   4 处实例字段写、destroy + create 全部逐字留在原地。六项尺寸格式比较也留在壳侧（压成
//   geom_equal 传入），故本层矩阵覆盖不到它 —— 壳侧那一行由账本条目 + 对抗实验钉住（见下）。
// 2026-11-30（阶段 2b A-6）：新增 ZcEarlyFacts / ZcEarly / ZcDir / zc_gate_early / zc_decide_dir，
//   替 NgxBackend.cpp 的 zc_evaluate 判定树（拆两级：闸门 + 单方向）。
//   ★ 只搬判定：壳侧的 8 个 reason 宽串、17 行 inst.zc_reason_* 赋值、zc_same_device /
//   zc_texture_ok / zc_color_in_om_set 三个 D3D 函数的调用与采集成序全部逐字留在原地。
// 2026-12-06（M-6）：将 zc_gate_early 拆为 zc_gate_config（ZcConfigFacts / ZcConfigGate）与
//   zc_gate_pointers（ZcPointerFacts / ZcPointerGate），消除壳侧占位 false 与双次调用；语义逐格等价。

#pragma once

#include <cstdint>

namespace ngx_decide
{

// 宽度自检。为什么需要它：本层将来要承载 D3D / NGX 的定长字段（DWORD / UINT / 位域），它们一律经
//   uint32_t 中转，而位掩码与期望值是按 4 字节写出并逐位比对的。若某天有人把 uint32_t 换成
//   long / unsigned long 一类「在 Windows 上是 32 位、在别的平台不是」的类型，这条断言不会替它兜底
//   （那是类型判据的活），但它能保证更基础的一件事：位运算的宽度前提本身没有被破坏。
static_assert(sizeof(std::uint32_t) == 4u,
              "纯决策层的位掩码按 32 位书写：uint32_t 必须是 4 字节，否则掩码会被静默截断/扩展");

// 日志格式串匹配自检。为什么需要它：本层的计数值最终由调用点按 %u 打印（日志形状是实机取证入口，
//   见禁令 ②），而 %u 读的是 4 字节实参。若 uint32_t 与 unsigned 不同宽，日志会打出截断值而
//   编译器对可变参数零检查（AGENTS.md §三 #9 的反面：参数与格式串对不上时不报错）。
static_assert(sizeof(std::uint32_t) == sizeof(unsigned),
              "uint32_t 必须与 unsigned 同宽，日志格式串 %u 才与实参匹配");

// ===========================================================================
// A-1：HDR 两态判定的纯函数（阶段 4 批次 1 起；原「四级判定」已同批删除）
// ===========================================================================
// 出处：NgxBackend.cpp 的 resolve_is_hdr。
// 契约：NgxHdr 只有 {0,1} 两个合法值；auto 四级探测链（swapchain color space / DisplayConfig /
//   swapchain buffer 格式 / 输入纹理格式）整段删除；取代它的是下面「决策」节的两态口径。
// 日志契约：hdr_source_name 返回的三个窄串逐字节进 ngx_hdr_decision 行，改一个字就是改日志；
//   hdr_value 只决定 CreateFlags 的 IsHDR 位，不进日志文本。
// ★ 破例说明：本文件上方形态节写「每批只追加、不改前一批的函数」。本批是契约变更，
//   A-1 的两个函数签名与实现**必须**同批改，否则壳侧会留下只被单测调用的死代码。

// 决策：hdr_mode 只有 0/1 两个合法值；2 及以外是防御性输入（返回 false）。
// ① 替的是 resolve_is_hdr 的返回值判定；② 入参无日志契约；③ 不读全局 / 无副作用 / 不产出串。
inline bool hdr_value(int hdr_mode)
{
    return hdr_mode == 1;
}

// 取证：三个窄串是**日志契约**，逐字节不许改。
// ① 替的是 resolve_is_hdr 的 *src 来源判定；
// ② 优先级：hdr_mode == 1 恒为 forced-on（无效值只可能映射到 0，此格只钉优先级）；
// ③ 不读 atomic / 不判断 hdr 值 / 不写状态。
inline const char *hdr_source_name(int hdr_mode, bool invalid_fallback)
{
    if (hdr_mode == 1)
        return "forced-on";
    return invalid_fallback ? "invalid-fallback" : "forced-off";
}

// ===========================================================================
// A-3：CreateFlags 输入位图的纯映射（阶段 2b）
// ===========================================================================
// 出处：NgxBackend.cpp 的 flags_input_bits（a8274c8:2986-2997）与 build_create_flags 的同名位图段
//   （a8274c8:3068-3070）。搬家前「三个 bool → 三个位」的映射被写了两遍（两处各一条 if |= 链），位定义
//   却共用同一套常量 ⇒ 一处漂移不会被编译器发现，而**日志只覆盖其中一部分**：
//     · bit1（DepthInverted）经 ngx_hdr_decision 的 depth_inv=%d 字段间接可见（值本身仍不打印）；
//     · bit0（IsHDR）的来源布尔 is_hdr=%d 会打印，但 bit0 自身不进日志；bit2（MVJittered）完全不进日志；
//     · 位图整数只写进 inst.feature_flags_bits（create_feature 成功后那处赋值），并在 dispatch 第 5 步
//       的 flags_changed 判据里参与比较：没有任何日志行打印它；flags=0x%X 打的是 ev.flags
//       （ngx_param_map 的 CreateFlags），**不是**这份位图。
//   ⇒ 漂移的表现是「换配置后 feature 该重建却没重建 / 不该重建却每帧重建」，不是一条明确的错日志。
//   本函数把映射收成一份，从源头消掉「两处写法互相漂移」这一整类问题。
// ★ 硬边界（两个位来源各只许读一次，读数次数不随重构变化）：本函数**只**做映射。两个位来源的**取值**
//   （ffx12::depth_inverted() / ffx12::motion_vectors_jittered()，都是跨 TU 的 ini 缓存读）仍留在壳的
//   原位置各读一次 —— 并进来会让 build_create_flags 的读次数从 2 次变 1 次，直接破原代码
//   （a8274c8:3067-3070）明文写的「读法与重构前逐字一致，不改读次数」。这条边界由宿主测试的 L1 账本
//   两条站点级计数条目机械钉住（剥注释后按整块子串计数），不靠人眼。
// 日志契约：返回值本身不进日志文本；调用点只取 bit1 打 depth_inv 字段
//   （ngx_hdr_decision 的 depth_inv 实参，取的是 ngx_decide::kFlagsInputDepthInvert 这一位），
//   故 bit1 的语义与取值是取证字段，bit0 / bit2 不是（见上方日志覆盖范围的说明）。
// ③ 不做的事：不读全局 / 不读 ini / 不打日志 / 不决定 CreateFlags 的其余位，也不判 is_hdr
//   （HDR 判定由 hdr_value 负责，本函数只接它的结果）。

// 位定义**只有这一份**（原 NgxBackend.cpp 的 enum 已搬来：fefe0e4:2977-2981；计划基线 a8274c8 里是
//   a8274c8:2974-2978）。为什么用 enum 而不是 inline constexpr 变量：① 原样搬运、零存储；
//   ② L2-6 用「inline 关键字出现次数 == 函数清单条数」钉 header-only 形态，常量若也写 inline
//   会把这把尺子的读数从 3 改成 6，判据与常量纠缠在一起。
enum : unsigned
{
    kFlagsInputIsHdr = 1u << 0,
    kFlagsInputDepthInvert = 1u << 1,
    kFlagsInputMvJittered = 1u << 2,
};

// ① 替的是 NgxBackend.cpp 的两处同形映射：flags_input_bits @ a8274c8:2986-2997 与
//    build_create_flags 位图段 @ a8274c8:3068-3070；
// ② 入参无日志契约（位值只进 create_feature 记录 / 重建比较；memory 行的 depth_inv 由调用点取位）；
// ③ 不读 accessor / 不写全局 / 不判 HDR —— 只把三个 bool 折成三位。
inline unsigned flags_input_bits(bool is_hdr, bool depth_inverted, bool mv_jittered)
{
    unsigned bits = 0;
    if (is_hdr)
        bits |= kFlagsInputIsHdr;
    if (depth_inverted)
        bits |= kFlagsInputDepthInvert;
    if (mv_jittered)
        bits |= kFlagsInputMvJittered;
    return bits;
}


// ===========================================================================
// A-4：CreateFeature 重试判据（阶段 2b）
// ===========================================================================
// 出处：NgxBackend.cpp 的两段 —— (a) create_feature 失败分支里「白名单 rc」的单行判定
//   （基线 a8274c8:4248，符号锚点 retry_eligible；动作 :4249-4254 留在原地）；
//   (b) dispatch 第 5 步之后的 key/间隔闸门（a8274c8:6353-6362，符号锚点 key_changed /
//   interval_ok；动作 = key_retry 日志与「清 5 个字段」全部留在原地）。
//
// ① is_retry_eligible_rc 替的是 (a)：只有 NVSDK_NGX_Result_FAIL_UnsupportedParameter
//   （0xBAD00010）这一个 rc 允许把失败 key 记住并在后续帧重试，其余 rc 一律 false —— 保守默认，
//   将来 NGX 新增可重试 rc 不会自动获得重试权（原 a8274c8:4242-4246 的注释就是这条理由）。
//   入参是 rc 的**数值**（调用点 static_cast<unsigned int>(rr)），故本层不引 nvsdk_ngx*.h。
// ② should_retry_create 替的是 (b) 的两条闸门，**逐值等价**（对全部 uint64 输入；原文是两个
//   bool 再 if，纯层是三个早返回，形式不同）：
//     key_valid && !key_equal（输入 key 变了） && key_valid && (now_ms - fail_tick) >= 阈值
//   两个时间戳由调用点注入、**减法在本层做**。为什么必须这样：`now_ms` / `fail_tick` 以**原始
//   宽度**同时进入纯层，无符号回绕语义与生产（`GetTickCount64() - inst.feature_fail_tick`）
//   逐位一致；若只传壳先算好的 `elapsed`，就丢掉了「两个时间戳同宽」这件原始证据 —— 以后若有
//   人把 `fail_tick` 换成 32 位来源，纯层看不见，回绕行为会静默改变（2026-11-30 审核 INFO-1）。
// ③ 不做的事：不调 ngx_param_map::same_feature_input_key（跨 TU 依赖；key_equal 由壳传入）、
//   不调 GetTickCount64、不读写 inst.feature_fail_*、不打 key_fail / key_retry 日志。
//
// 日志契约：两函数都不产出日志文本。key_fail 行的 retry_eligible=%d 由壳按 is_retry_eligible_rc
//   的结果打印（与原 `rr == 常量` 同值）；key_retry 行的字段集合与顺序完全不变。
// ★ 破例说明（D-9）：本文件上方形态节写「每批只追加、不改前一批的函数」。本次改的是 A-4 的
//   is_retry_eligible_rc 函数体（硬编码数值 → 常量 kRetryEligibleRc），签名与语义不变。

// 2026-12-06：把「可重试 rc」的数值提成常量，与厂商枚举的对应关系由壳侧 static_assert 钉死 ——
//   此前 0xBAD00010 直接写在函数体里，与 NVSDK_NGX_Result_FAIL_UnsupportedParameter 的对应只存在于注释。
inline constexpr std::uint32_t kRetryEligibleRc = 0xBAD00010u;

inline bool is_retry_eligible_rc(unsigned rc)
{
    return rc == kRetryEligibleRc;
}

// 最小重试间隔（毫秒）。原在 NgxBackend.cpp:249 的 static constexpr，A-4 搬入本层后**全仓库
//   只有这一份定义**（判据常量单一来源，AGENTS.md §五.2）；壳不再持有副本，减法也只在
//   should_retry_create 里做。
// ★ 2000 是**保守猜测值、未实机标定**（原 a8274c8:239-248 的诚实标注原样保留）：它只保证
//   「最坏情况下失败路径最多每 2 秒重试一次」，实机若测得阻塞重应上调、轻可下调。
// ★ 为什么是 inline constexpr 变量而不是 A-3 那种 enum：本常量参与 uint64 算术比较，需要就是
//   uint64 本身而不是一个枚举值；inline 保证多个 TU 只有一份定义（⑦ 条同源）。L2-6 对 inline
//   关键字的计数口径已同批扩成「函数清单条数 + 已登记的 inline 常量条数」，判据没有放松。
inline constexpr std::uint64_t kFeatureCreateRetryMinMs = 2000;

// ① 替的是 dispatch 第 5 步后 a8274c8:6356-6359 的两个 bool 表达式（key_changed / interval_ok）；
// ② 入参 key_equal 是 ngx_param_map::same_feature_input_key(now_key, inst.feature_fail_key) 的
//   结果（true = 相等），key_valid 即 inst.feature_fail_key_valid（false = 从未失败过）；
//   now_ms / fail_tick 是 uint64 毫秒时间戳，回绕语义见上方 ②。
// ③ 不做的事：不读 inst、不读时钟、不清 feature_fail_* 五个字段、不置 is_retry / retry_prev_rc。
inline bool should_retry_create(bool key_valid, bool key_equal, std::uint64_t now_ms, std::uint64_t fail_tick)
{
    if (!key_valid)
        return false;
    if (key_equal)
        return false;
    return (now_ms - fail_tick) >= kFeatureCreateRetryMinMs;
}

// ===========================================================================
// A-5：跨 key 复用判据的纯函数（阶段 2b）
// ===========================================================================
// 出处：NgxBackend.cpp 的 ensure_instance（基线 f880665:4713-4717 同 key、:4733-4736 跨 key 条件、:4748-4751 资源完整性判定；符号锚点优先于行号）。
// 为什么搬：四条判据原本焊在动作之间（同 key ⇒ 写 tick + return；跨 key ⇒ 打两条日志、写 4 个字段、销毁重建），宿主测试跑不到；搬出后可逐格断言，证据上限仍是 E1。
//
// ReuseFacts：判据**真正要读**的七个事实，全部由调用点在调用前算好（本层不碰 g_inst / 不读时钟）：
//   · geom_equal —— 尺寸/格式六项（rw / rh / dw / dh / color_fmt / output_fmt）**全等**，由壳用一个
//     && 链算成一个 bool 传进来（基线 :4735-4736）。本层**不重算**六项：那是另一件事，混进来会让
//     「比六项」与「拿比较结果做决策」焊死（且六项比较读实例字段，本层看不见实例）。
//     ⚠️ 代价：六项里漏一项 / 两个操作数接反 / == 写成 !=，本层矩阵**永远看不见** ⇒ 壳侧那条 && 链
//     必须另有整块机械判据（宿主测试的账本条目 + 对抗实验），不能只靠矩阵。
//     ⚠️ 另一个代价（E0 未测）：采 facts 每 dispatch 一次 = 6 标量读 + 5 次 ComPtr 判空 + 1 次 relaxed
//     atomic load；**基线只在同 key 快速路径未命中之后才求值** cross_key_reuse()，现在最热路径（同 key
//     命中、每帧都走）也要先求值 ⇒ 不得读成本为零。
//   · feature_ok / pool_ok —— feature 句柄非空 / 池内 5 张纹理全非空（基线 :4748-4750）。
//   · key_valid / key_equal —— 实例已建成过 / 传入 key == 实例 key（基线 :4713、:4734）。
//     ★ key_equal 只比 **uint64 instance key**；与本层 should_retry_create 的形参 key_equal **不是**同一个
//     事实（那是 10 字段 CreateFeatureInputKey 的比较结果、true 表示「不要重试」）⇒ 同名不同义，勿互相套用。
//     ★ key == 0 是合法值（原码 :4712）：不能用 key != 0 表达「已建」⇒ key_valid / key_equal 必须分开。
struct ReuseFacts
{
    bool cross_key_enabled     = false;   // NgxCrossKeyReuse 解析后的值（门控；基线 :4733 第一个子表达式）
    bool key_valid             = false;   // 实例已建成过一次（基线 :4713 / :4734）
    bool key_equal             = false;   // 传入 key == 实例 key（基线 :4713；key == 0 是合法值）
    bool geom_equal            = false;   // 六项尺寸/格式全等（基线 :4735-4736；由壳先算，见上）
    bool feature_ok            = false;   // inst.feature != nullptr（基线 :4748）
    bool pool_ok               = false;   // color/depth/motion/reactive/output 五张全非空（基线 :4749-4750）
    bool feature_create_failed = false;   // inst.feature_create_failed（CreateFeature 失败锁存态，M-1）
};

// 判据的五个出口 —— 每个值**什么时候**返回（这就是全部语义）：
//   SameKey  —— key_valid && key_equal。key 没变且实例已建：复用，**不看** cross_key_enabled
//               （门控只管「跨 key」，同 key 复用是引入该键之前就有的路径）。壳侧动作：直接
//               return true，不重建、不打日志。
//   CrossReuse —— 门控开 + key_valid + geom_equal，且 feature 与池都完整：真正复用。壳侧动作：
//               打 ngx_inst reuse 行、写 key / first / g_prev_key。
//   CrossReuseKeepFailLatch —— 门控开 + key_valid + geom_equal + pool_ok，但 feature_ok 为假且正处于
//               feature_create_failed 锁存态（M-1）：保留现有资源池与退避锁存，只承接新 key、置 first
//               并写 g_prev_key，交由同帧下游 dispatch_step_feature 执行 should_retry_create 门控。
//   CrossReuseSkipResources —— 跨 key 条件全过（含 geom_equal），但池不完整，或 feature 缺失且不处于
//               feature_create_failed 锁存态 ⇒ **放弃复用**。壳侧动作：打 InstReuseSkip 日志，
//               然后与 Rebuild 走完全相同的销毁 + 重建。
//   Rebuild  —— 一律重建。承接：① 门控关；② key_valid 为假（还没建过）；③ 尺寸/格式不等。
//               ★ 它**同时**承接 CrossReuseSkipResources 落下来的那条路（壳侧同一个 destroy + create）。
enum class ReuseAction
{
    SameKey,
    CrossReuse,
    CrossReuseKeepFailLatch,
    CrossReuseSkipResources,
    Rebuild,
};

// ① 替的是 ensure_instance 基线的四条判据（出处见上）；**先后与短路次序逐字保持**：同 key 判据在
//    最前且不经过任何门控（基线 :4713），跨 key 条件里门控是第一项（基线 :4733），geom 在 key_valid
//    之后，资源完整性最后（先判 pool_ok，再在 !feature_ok 时区分 feature_create_failed 与真正异常缺失）。
// ② 入参无日志契约：本函数不产出日志文本。CrossReuseSkipResources 对应的 InstReuseSkip 行由壳打印，
//    模板实参（独立限频槽）与格式串一律留在调用点。
// ③ 不做的事：不读写 g_inst / 不调 cross_key_reuse / 不打日志 / 不销毁不重建 / 不读时钟。
inline ReuseAction instance_reuse(const ReuseFacts &f)
{
    if (f.key_valid && f.key_equal)
        return ReuseAction::SameKey;
    if (!f.cross_key_enabled || !f.key_valid)
        return ReuseAction::Rebuild;
    if (!f.geom_equal)
        return ReuseAction::Rebuild;
    if (!f.pool_ok)
        return ReuseAction::CrossReuseSkipResources;
    if (!f.feature_ok)
        return f.feature_create_failed
                   ? ReuseAction::CrossReuseKeepFailLatch
                   : ReuseAction::CrossReuseSkipResources;
    return ReuseAction::CrossReuse;
}

// ===========================================================================
// A-6：零拷贝判定树的三级纯函数（阶段 2b + 2026-12-06 M-6 拆分）
// ===========================================================================
// 出处：NgxBackend.cpp 的 zc_evaluate（基线 1f3c563:3868-3951；符号锚点优先于行号）。
// 为什么拆三级（配置闸门 / 指针闸门 / 单方向判定，R-I 硬要求）：旧代码是「4 个廉价读 → 3 个纯指针 fact → D3D」的阶梯。
//   先填满全部 fact 再判会让 zc_same_device 的 tex->GetDevice 在 in.color == nullptr 时崩（旧代码
//   只在非空闸门之后才调它），也会让零拷贝默认关的机器每帧多出 GetDevice/Release 与
//   OMGetRenderTargets 一族（零拷贝路径明文要求「每帧零 D3D 调用」）⇒ 三个 D3D 函数的求值体一个都
//   不进本层，纯层只吃 bool；同时把配置闸门与指针闸门拆成两个独立函数，避免占位 false 与双次调用。
// 宽串禁入（R-I-2）：本层**不含任何宽串字面量**。8 个 reason 串（off/not_ngx/passthrough/null/
//   same_tex/device/om_bound/ok）逐字节留在壳里，壳只按枚举返回值选串。ZcConfigGate::off 是**两个事实
//   的合并出口**（zc_requested=false 与 zc_sticky_disabled=true 都返回它：旧代码两者都只 return、
//   reason 都停在复位写的 L"off"）—— 合并是**有意的**，不是漏了区分。
// 日志契约：三函数都不产出日志文本；返回值只决定壳写哪个 reason 串，不决定字段集合。

// ★ 2026-11-30：指定初始化器（`.field = …`）是本层与壳之间的绑定方式。MSVC 对「指示符出现在声明顺序之外」只给 warning C5337（实测 /permissive- 也不升级）；升级为 error 是必要的：否则相邻 bool 成员换序会让壳按声明顺序重新绑定、静默调包语义。
//   本 pragma 无 push/pop：从 #pragma 行起到本 TU 末尾生效（含之后 include 的第三方头）；因此本 header 之后不要 include 会越序使用指定初始化器的第三方头。
#if defined(_MSC_VER)
#pragma warning(error : 5337)
#endif
// 第 1 级配置闸门要读的 4 个事实，全 bool，由调用点算好。本层不引 <d3d11.h>、不读 g_*。
struct ZcConfigFacts
{
    bool zc_requested       = false;   // zero_copy_requested()（:3879）
    bool zc_sticky_disabled = false;   // g_zero_copy_disabled.load(relaxed)（:3884）
    bool backend_is_ngx     = false;   // ffx12::backend() == Ngx（:3887）
    bool passthrough        = false;   // g_passthrough（:3894）
};

// 第 1 级四个出口（顺序即短路次序，不许重排）：off（① 键=0 或 ② 粘滞关闭，两事实合并；壳都写 L"off"）
//   / not_ngx（③ 后端不是 ngx）/ passthrough（④ NGX 本帧不接管）/ pass（继续采集指针 fact）。
enum class ZcConfigGate { off, not_ngx, passthrough, pass };

// ① 替的是 zc_evaluate 基线 ①–④ 四条配置闸门；短路次序逐条保持。
// ② 入参无日志契约。③ 不读 g_* / 不解引用指针 / 不调 D3D。
inline ZcConfigGate zc_gate_config(const ZcConfigFacts &f)
{
    if (!f.zc_requested)
        return ZcConfigGate::off;
    if (f.zc_sticky_disabled)
        return ZcConfigGate::off;
    if (!f.backend_is_ngx)
        return ZcConfigGate::not_ngx;
    if (f.passthrough)
        return ZcConfigGate::passthrough;
    return ZcConfigGate::pass;
}

// 第 2 级指针闸门要读的 3 个纯指针事实（无 D3D、无解引用：判空 / 指针相等比较）。
struct ZcPointerFacts
{
    bool color_null  = false;   // in.color == nullptr（:3901）
    bool output_null = false;   // in.output_target == nullptr（:3901）
    bool same_tex    = false;   // 两指针相等（:3908；纯比较，无解引用）
};

// 第 2 级三个出口（顺序即短路次序，不许重排）：null_tex（⑤ 任一为空，||）/
//   same_tex（⑥ 同一资源当 SRV+UAV 是 UB）/ pass（继续走方向判定）。
enum class ZcPointerGate { null_tex, same_tex, pass };

// ① 替的是 zc_evaluate 基线 ⑤–⑥ 两条指针闸门（含 :3901 的 || 与 :3908 的早退）；短路次序保持。
// ② 入参无日志契约。③ 不读 g_* / 不解引用指针 / 不调 D3D。
inline ZcPointerGate zc_gate_pointers(const ZcPointerFacts &f)
{
    if (f.color_null || f.output_null)
        return ZcPointerGate::null_tex;
    if (f.same_tex)
        return ZcPointerGate::same_tex;
    return ZcPointerGate::pass;
}

// 单方向判定结果（每方向调用一次：颜色 :3919-3939 / 输出 :3943-3950）：device（!device_ok）/
//   desc_fail（**壳的 zc_texture_ok 已写好具体原因，不覆盖**）/ om_bound（纯层与方向无关：只要 in_om_set=true
//   就返回它；实际只有颜色方向壳调用会传 true，输出组那格是防御性输入）/ ok（壳置 inst.zc_*_ok = true 并写 L"ok"）。
enum class ZcDir { device, desc_fail, om_bound, ok };

// ① 替的是 zc_evaluate 基线两段 if/else if；先 device 再 desc 的短路保持（!device_ok 时 desc_ok /
//    in_om_set 不再被消费）。② 入参无日志契约。③ 不调 D3D / 不判 OM 集合本身。
inline ZcDir zc_decide_dir(bool device_ok, bool desc_ok, bool in_om_set)
{
    if (!device_ok)
        return ZcDir::device;
    if (!desc_ok)
        return ZcDir::desc_fail;
    if (in_om_set)
        return ZcDir::om_bound;
    return ZcDir::ok;
}
} // namespace ngx_decide
