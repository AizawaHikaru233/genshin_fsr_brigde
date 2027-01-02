// NgxBackend.cpp —— D3D11 NGX（DLSS Super Resolution）后端实现。
//
// 【本文件里的编号】下面这些记号都来自本后端的设计基线文档（**不随仓库分发**），
//   读者无法在仓库里查到原文，故就地给出含义；需要细节时以本文件的实现为准：
//   · `SDS §x.x` = 设计文档的章节号（如 §3.4 = 初始化链路、§3.9 = 每帧参数映射）；
//   · `T-n` = 实施任务编号（T-2 = 初始化链路、T-3 = 创建 feature、T-5 = dispatch 接线…）；
//   · `E0`–`E3` = 证据强度：E0 读源码推断未实测 / E1 独立探针实测 /
//     E2 真实游戏会话实测 / E3 外部确证；
//   · `D9` 等 `D-n` = 设计审核的发现编号。
//   ⚠️ 判断可信度看注释旁写没写具体证据，不要只看编号。
//
// 【T-2 阶段状态】本文件实现「初始化链路」（SDS §3.4 / §3.9A.1 / §3.10.2 / §3.11.3 / §3.13）：
//   ① §3.3.4.1 struct NgxInstance —— **只有字段声明**，资源池由 T-4 建（本任务不创建任何 GPU 资源）
//   ② §3.3.4.2 全局状态块 —— 除 g_release_all / g_logged_config / g_ngx_log_count 外**都是普通变量**
//      （T-1 曾把配置项写成 std::atomic，T-2 按 SDS 改回普通 bool/int）
//   ③ §3.4.1 qpc_us()（含零频守卫）+ 幂等契约 + 5 秒失败退避窗口
//   ④ §3.4.6 十个函数指针 typedef（逐字照抄）+ §3.3.4.2 的十个全局函数指针
//   ⑤ §3.4.2 ensure_init() 的十一步（第 0 步配置快照 + 第 1..10 步）
//   ⑥ §3.10.2 配置快照五行（顺序固定）+ §3.13 的 config_warn 尾行
//   ⑦ §3.9A.1 log_ngx_core / log_ngx_error / flags_to_string / warn_to_string
//   ⑧ §3.11.3 ngx_log_cb（含 200 条硬限流）
//   ⑨ §3.13 的 8 个 setter 语义（只存值；非法值回退并置 g_config_warn 位）
//
// 【T-2 时仍然不做什么】dispatch() 当时只落地 §3.7 的第 0 步与第 1 步（+ ensure_init 调用），
//   在 ensure_init 之后**一律 return false** ⇒ 调用方走原生放行（fail-open，D9）。
//   ★ T-5 已补齐第 2/2b 步与第 4-11 步（见下），本段历史说明保留以便追溯。
//
// 【T-5 阶段状态】dispatch 十二步全部接线 + shutdown_all 完整实现：
//   ① shutdown_all()（§3.9A.1 只给了签名，函数体按 §3.7 第 2 步 / §3.9.7 共同纪律逐条落地）
//   ② dispatch 的第 2 / 2b / 4-11 步（第 0 / 1 / 3 步 T-2 已有；第 3 步的 dev->Release()
//      按 SDS 挪到第 4 步末尾 —— 第 4 步建池还要用 dev；2026-12-06 M-3 改由 ComPtr RAII + 第 4 步 c.dev.Reset() 管理）
//   ③ 帧计数 g_ngx_frame_count + 三个日志闸门（§3.10.1 的 ngx_in / ngx_out / ngx_core eval）
//   ④ §4.2 第 18/19/20 行的诊断抽检（全部包在 DX11FSRBRIDGE_ENABLE_DIAGNOSTICS 内）
//
// 【T-3 阶段状态】新增四个匿名命名空间内的函数（定义顺序即依赖顺序）：
//   set_tex（§3.9.6）/ build_create_flags（§3.8.2）/
//   apply_render_preset（§3.8.3）/ create_feature（§3.8.1，含授权的偏离 1 / 2 / 3）。
//   quality_from_ratio 已搬到 ngx_param_map 的 h) 段（2026-12-01）。

// ---- ① 标准库 ----
#include <array>        // std::array（direct_out_uavs 4 槽缓存）
#include <atomic>         // std::atomic
#include <cstdarg>        // va_list / va_start / va_end（log_ngx_* 的 varargs）
#include <cstdint>        // std::uint8_t（DLSS 版本资源的读缓冲）
#include <cstdio>         // _vsnwprintf_s / std::snprintf
#include <cmath>          // fabs
#include <cstring>        // memcpy / strlen
#include <limits>         // std::numeric_limits<float>::quiet_NaN()（cb_uploaded_* 初值）
#include <mutex>          // std::once_flag / std::call_once（ngx_vt_guard armed 行只打一次，T3a）
#include <string>         // std::wstring / std::string（flags_to_string / warn_to_string）
#include <string_view>    // std::string_view（vlog_ngx 直传 blog::write，避免临时 std::string 分配）
#include <type_traits>
#include <vector>         // g_feature_dirs / g_feature_dir_ptrs

// ---- ② Windows / D3D11（必须先于 NGX 头）----
#include <d3d11.h>        // ID3D11Device / ID3D11DeviceContext / ID3D11Texture2D
#include <dxgi.h>         // IDXGIAdapter / IDXGIDevice（GetFeatureRequirements 反查）
#include <shlobj.h>       // ★ T-2 增（§3.4.4）：SHGetKnownFolderPath / FOLDERID_LocalAppData
#include <wrl/client.h>   // Microsoft::WRL::ComPtr

// ---- ③ 本项目 ----
#include "BridgeLogger.h" // ★★ blog::Level / blog::write / blog::cat（S5：漏它 ⇒ 39 条 error）
#include "FfxBackend.h" // ffx::FrameInput / ffx::backend()
#include "NgxBackend.h"
// #11 阶段 B（2026-11-29）：NGX 初始化前的准入判定（纯函数，零平台依赖，只 include <cstdint>）。
//   ensure_init 第 5c 步只调这里的 decide() / refusal_reason()，**不做任何位比较** ——
//   判据常量单一来源（AGENTS.md §五.2）；该头内没有 D3D / NGX / 全局，本 TU 引入它不增加任何依赖。
#include "NgxFeatureGate.h"
// 2026-12-03（深度输入 SRV 格式映射）：纹理格式 → 视图格式的纯映射层（零设备依赖，只 include
//   <cstddef> / <dxgiformat.h>），由 NgxDepthSrvFmtTest 逐格式钉住。为什么不放进 NgxParamMap.h：
//   那个头明文规定自己不 include dxgi.h（它要能在裁剪了 D3D 头的检出下编译），把 DXGI_FORMAT
//   拉进去会破坏那条硬约束。
#include "NgxDepthSrvFmt.h"
#include "NgxDiagCopyGpu.h"   // 2026-12-04（6-3a）：GPU 拷贝计时段已外移到 NgxDiagCopyGpu.cpp（release 不声明符号）
// ★ 2026-11-24（T3b）：NGX 参数袋 SEH 守卫的粘滞位（ngxguard::ngx_guard_tripped()）。
//   should_release_all() 的第二个输入来自这里；守卫本身（10 个包装 + 3 个计数）全在该 header 内，
//   本 TU 只用它的三个只读访问器。为什么日志不放进那个 header：它必须是 POD-only（C2712），
//   而拼串要 std::string ⇒ 日志一律留在本文件（SDS §7 / S5）。
#include "NgxParamGuard.h"
// A 阶段重构（2026-11-10）：NGX 参数映射的**纯计算层**（零 D3D / 零 NGX / 零全局）。
// 本 TU 只负责"取输入 → 调纯函数 → 写输出"；公式全部在 NgxParamMap.cpp，
// 由 NgxParamMapTest.cpp 做离线位级回归（NGX=OFF 也能构建）。
#include "NgxParamMap.h"
#include "NgxProviderPick.h"   // 实现来源选择（纯函数，零平台依赖；PR A / A2）
#include "NgxProviderProbe.h"  // Provider 探测、模块路径读取与 10 个导出入口绑定（内部 TU）
#include "MvPrecisionUpgrade.h"
#include "NgxDlssG.h"
#include "NgxShaders.h"        // 自写 CS 编译/上传/派发/生命周期（内部 TU）
#include "NgxDecisions.h"   // 纯决策层：HDR 两态判定 + CreateFlags 输入位图（A-1 / A-3）
// ★ 2026-11-13（独立审查第 1 条）：白名单 rc 失败时必须回报"累积 pass 未被替换"，
//   否则 FSR2 族预处理 pass 会继续被跳过、而这一路没有桥输出 ⇒ 冻帧到 500ms 过期。
//   为什么**可以**从这里直接调（跨模块耦合的评估结论）：
//     · 同 Dll：FbFamilyTakeover.cpp 与本文件同在 Dx11FsrBridge.dll，符号外部链接；
//     · 该模块的状态是 **std::atomic**（g_accumulate_replaced 是 atomic_bool），
//       不在 ffx::g_mutex 保护范围内也无所谓 —— 它自己的注释就写明是跨线程 atomic
//       （Dx11FsrBridge.cpp 的钩子上每 draw 读写它，这里持 g_mutex 调用只是**更严**的串行化）；
//     · 语义上是"上报一个事实"（本次累积替换失败），不是"命令对方做事" ——
//       调用方向与既有的 note_family_notify 一致（都是 Dx11FsrBridge.cpp → 本模块的
//       反向：本模块 → fb_family_takeover）。两个方向都只碰 atomic，无环、无锁序问题。
//   ★ 备选方案（评估后否决）：在 NgxBackend.h 导出一个 ngx::notify_family_...
//     再让 Dx11FsrBridge.cpp 转发 —— 那只是把同一次调用多绕一层；
//     而"复用 g_release_all"（已评估）会**改变它的全局放手语义**（0→1 不可逆，
//     置位后本实例再也回不来），远超本条要修的范围。⇒ 直接调是最小改动。
#include "FbFamilyTakeover.h"

// ---- ④ NGX（本段显式引入的两个 NGX 头）----
//   ★ 不保证「首次引入」：NgxParamGuard.h 更早被 include，且它已无条件引入 nvsdk_ngx_params.h。
#include "third_party/ngx/nvsdk_ngx_defs.h"
#include "third_party/ngx/nvsdk_ngx_params.h"

// ---- ⑤ 系统库（T-2 增）----
// 2026-11-09（PR #12 审查）：这几行只在 DX11FSRBRIDGE_ENABLE_NGX 打开时生效，不污染全局链接列表。
//   ole32 + shell32 → SHGetKnownFolderPath（§3.4.4）；advapi32 已随 RegGetValueW 迁入 NgxProviderProbe.cpp。
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")

// ★ 本项目 FfxBackend.cpp:34 有 using namespace Microsoft::WRL; 的写法，
//   本 TU 不照抄，而是显式写一行（否则裸 ComPtr 处报 C7568：
//   "ComPtr": 后面跟 "::" 的标识符必须是类或命名空间名）：
using Microsoft::WRL::ComPtr;

// ============================================================================
// A 阶段（2026-11-10）：纯映射层的位定义与 NGX 头**编译期对齐**
// ============================================================================
// NgxParamMap.h 不能 include nvsdk_ngx_defs.h（那个头虽已随仓库正式分发，但纯映射层
// 必须能在**裁剪了 third_party/ngx/ 的检出**下、以及 NGX=OFF / 无 NGX 头的机器上
// 编译），所以它自带一份常量副本。
// 副本就有漂移风险 ⇒ 在这里用 static_assert 把两边钉死：
// 一旦 NGX 升级改了位定义，**构建直接失败**，而不是运行期静默错位。
// ★ 只在 DX11FSRBRIDGE_ENABLE_NGX 打开时参与编译（本 TU 本身就在那个开关内）。
static_assert(ngx_param_map::kFlagIsHdr == NVSDK_NGX_DLSS_Feature_Flags_IsHDR,
              "NgxParamMap::kFlagIsHdr 与 NGX 头不一致");
static_assert(ngx_param_map::kFlagMvLowRes == NVSDK_NGX_DLSS_Feature_Flags_MVLowRes,
              "NgxParamMap::kFlagMvLowRes 与 NGX 头不一致");
static_assert(ngx_param_map::kFlagMvJittered == NVSDK_NGX_DLSS_Feature_Flags_MVJittered,
              "NgxParamMap::kFlagMvJittered 与 NGX 头不一致");
static_assert(ngx_param_map::kFlagDepthInverted == NVSDK_NGX_DLSS_Feature_Flags_DepthInverted,
              "NgxParamMap::kFlagDepthInverted 与 NGX 头不一致");
static_assert(ngx_param_map::kFlagAutoExposure == NVSDK_NGX_DLSS_Feature_Flags_AutoExposure,
              "NgxParamMap::kFlagAutoExposure 与 NGX 头不一致");

// 2026-12-06：纯层的可重试 rc 常量必须与厂商枚举一致 —— 此前这个对应关系只写在注释里，
//   SDK 改值时编译不报错、行为静默改变。断言放壳侧而不是纯层：纯层禁止 include nvsdk_ngx*.h。
static_assert(ngx_decide::kRetryEligibleRc ==
                  static_cast<std::uint32_t>(NVSDK_NGX_Result_FAIL_UnsupportedParameter),
              "kRetryEligibleRc 与 NVSDK_NGX_Result_FAIL_UnsupportedParameter 不一致");

// ===========================================================================
// 2026-12-02：NVSDK_NGX_Parameter::Set 的 8 个重载 —— 编译期绑定
//
// 为什么还需要这一组：typed setter 表把「名字 → kind」钉死，但 kind 最终要落到
//   params.h:55-62 的真实虚表重载上。下面 8 个别名 + 8 条 is_same 检查 + 8 条
//   static_cast 检查，保证「别名拼错 / 重载被改签名 / 厂商头少一个重载」都会在编译期报错，
//   而不是等到运行期把值写进错误的槽。
//   本块不引用 ngxguard::set_（避免被 T-1 的窄口径扫描当成调用点）。
// ===========================================================================

using NgxSetULL = void (NVSDK_NGX_Parameter::*)(const char *, unsigned long long);
using NgxSetFloat = void (NVSDK_NGX_Parameter::*)(const char *, float);
using NgxSetDouble = void (NVSDK_NGX_Parameter::*)(const char *, double);
using NgxSetU32 = void (NVSDK_NGX_Parameter::*)(const char *, unsigned int);
using NgxSetI32 = void (NVSDK_NGX_Parameter::*)(const char *, int);
using NgxSetD3D11 = void (NVSDK_NGX_Parameter::*)(const char *, ID3D11Resource *);
using NgxSetD3D12 = void (NVSDK_NGX_Parameter::*)(const char *, ID3D12Resource *);
using NgxSetVoidPtr = void (NVSDK_NGX_Parameter::*)(const char *, void *);

static_assert(std::is_same_v<NgxSetULL, void (NVSDK_NGX_Parameter::*)(const char *, unsigned long long)>,
              "NgxSetULL 必须是 Set(const char*, unsigned long long)");
static_assert(std::is_same_v<NgxSetFloat, void (NVSDK_NGX_Parameter::*)(const char *, float)>,
              "NgxSetFloat 必须是 Set(const char*, float)");
static_assert(std::is_same_v<NgxSetDouble, void (NVSDK_NGX_Parameter::*)(const char *, double)>,
              "NgxSetDouble 必须是 Set(const char*, double)");
static_assert(std::is_same_v<NgxSetU32, void (NVSDK_NGX_Parameter::*)(const char *, unsigned int)>,
              "NgxSetU32 必须是 Set(const char*, unsigned int)");
static_assert(std::is_same_v<NgxSetI32, void (NVSDK_NGX_Parameter::*)(const char *, int)>,
              "NgxSetI32 必须是 Set(const char*, int)");
static_assert(std::is_same_v<NgxSetD3D11, void (NVSDK_NGX_Parameter::*)(const char *, ID3D11Resource *)>,
              "NgxSetD3D11 必须是 Set(const char*, ID3D11Resource*)");
static_assert(std::is_same_v<NgxSetD3D12, void (NVSDK_NGX_Parameter::*)(const char *, ID3D12Resource *)>,
              "NgxSetD3D12 必须是 Set(const char*, ID3D12Resource*)");
static_assert(std::is_same_v<NgxSetVoidPtr, void (NVSDK_NGX_Parameter::*)(const char *, void *)>,
              "NgxSetVoidPtr 必须是 Set(const char*, void*)");

static_assert(static_cast<NgxSetULL>(&NVSDK_NGX_Parameter::Set) != nullptr,
              "params.h:55 的 Set(const char*, unsigned long long) 不存在或被改了参数类型");
static_assert(static_cast<NgxSetFloat>(&NVSDK_NGX_Parameter::Set) != nullptr,
              "params.h:56 的 Set(const char*, float) 不存在或被改了参数类型");
static_assert(static_cast<NgxSetDouble>(&NVSDK_NGX_Parameter::Set) != nullptr,
              "params.h:57 的 Set(const char*, double) 不存在或被改了参数类型");
static_assert(static_cast<NgxSetU32>(&NVSDK_NGX_Parameter::Set) != nullptr,
              "params.h:58 的 Set(const char*, unsigned int) 不存在或被改了参数类型");
static_assert(static_cast<NgxSetI32>(&NVSDK_NGX_Parameter::Set) != nullptr,
              "params.h:59 的 Set(const char*, int) 不存在或被改了参数类型");
static_assert(static_cast<NgxSetD3D11>(&NVSDK_NGX_Parameter::Set) != nullptr,
              "params.h:60 的 Set(const char*, ID3D11Resource*) 不存在或被改了参数类型");
static_assert(static_cast<NgxSetD3D12>(&NVSDK_NGX_Parameter::Set) != nullptr,
              "params.h:61 的 Set(const char*, ID3D12Resource*) 不存在或被改了参数类型");
static_assert(static_cast<NgxSetVoidPtr>(&NVSDK_NGX_Parameter::Set) != nullptr,
              "params.h:62 的 Set(const char*, void*) 不存在或被改了参数类型");

namespace ngx {

namespace {

// ============================================================================
// §3.4.1 的 qpc_us()：**必须在 NgxBackend.cpp 里自己定义一份**
// FfxBackend.cpp 的同名函数在匿名命名空间内（内部链接），本 TU 根本调不到
// （照抄即 C3861）。2026-12-06：Windows 保证 QPC 频率在系统启动后全局恒定，
// 改为进程内首次调用缓存一次频率；保留 c.QuadPart * 1000000.0 / k_freq 与零频
// 守卫，浮点口径与改动前及 FfxBackend 两侧逐位一致。
// ============================================================================
static std::uint64_t qpc_us()
{
    static const double k_freq = []() -> double
    {
        LARGE_INTEGER f {};
        return (QueryPerformanceFrequency(&f) && f.QuadPart > 0)
            ? static_cast<double>(f.QuadPart)
            : 0.0;
    }();
    if (k_freq == 0.0)
        return 0;   // 零频守卫，与改动前及 FfxBackend 口径一致
    LARGE_INTEGER c {};
    QueryPerformanceCounter(&c);
    return static_cast<std::uint64_t>(c.QuadPart * 1000000.0 / k_freq);
}

// ============================================================================
// 2026-11-13 增（§5 create_feature 不再"永久不重试"）：**CreateFeature 的输入 key**
//
// 为什么需要它：S-81 把 create_feature 的失败锁存成"进程内永久"，但 0xBAD00010 是
//   参数性失败 —— 玩家改回安全精度/分辨率/HDR 后本应自愈。见 NgxInstance 里
//   feature_create_failed 上方的事故日志。
//
// ★ 字段构成、逐字段比较的实现、以及"为什么不用哈希 / 不用 memcmp"的完整理由，
//   都搬到了**纯函数层** `ngx_param_map::CreateFeatureInputKey`（NgxParamMap.h/.cpp）。
//   搬家的唯一目的：让 `NgxParamMapTest` 能在无 GPU/无 NGX 头的机器上把这条判据钉住。
//   留在本文件里时，"字段加齐了没有"只能靠读代码保证，而漏字段**不报编译错** ——
//   失效形态是"自愈永远不触发"或"每帧都触发"，两者都不崩不报错。
//
// ⚠️ 2026-11-13（独立审查第 5 条）：原实现**漏了 color_fmt / output_fmt**。
//   反例成立：后缓冲由 R10G10B10A2 换成 R16G16B16A16_FLOAT 时，完全可能存在
//   create_flags 不变的组合 ⇒ 旧 key 判"相同" ⇒ 该重试的自愈被漏掉。
//   格式**确实是** CreateFeature 的输入：它决定 IsHDR 位的来源，资源池也按它建；
//   dispatch 第 5 步的**重建判据**里本来就有 cdesc.Format / odesc.Format
//   （见下方"六元组比较"），key 判据漏掉它们属同族漏项。
//   ⇒ 现在用纯函数层的结构（含 color_fmt / output_fmt，两个 DXGI_FORMAT 存成 int）。
// ============================================================================
using CreateFeatureInputKey = ngx_param_map::CreateFeatureInputKey;

// 2026-11-13（§5）：两次 CreateFeature 重试之间的最小间隔（毫秒）。
//
// ★★ 2026-11-13（独立审查第 4 条）：**本值存在的真实理由已订正，原注释方向写反了。**
//   ~~原注释："防止尺寸逐帧抖动或 HDR 反复翻转把重试变成每帧一次 CreateFeature"~~
//     —— **该理由不成立**（保留原文并标注，见下方"已推翻"）。
//   为什么不成立：key 的 10 个字段（render/display 宽高、选档结果、render preset、
//     create_flags、color_fmt/output_fmt、is_hdr）**全部是低频、事件驱动的量**：
//     尺寸随玩家改设置而变、格式随后缓冲切换而变、flags/HDR 由 ini 与 swapchain 探测决定。
//     它们都不随帧变化 ⇒ 就算没有任何间隔保护，"key 变化"本身也已经是低频事件，
//     不会退化成每帧重试。拿"尺寸抖动"当理由，等于给一个不存在的风险配保险。
//   ⇒ 真实理由（这才是 2000 该被保留的原因）：**DLSS 的 CreateFeature 在失败时会阻塞**。
//     依据见本文件 dispatch "第 5 步之后" 的注释（③）与 feature_create_failed 锁存段"每帧阻塞"的记录：
//     S-81 当初把"永久不重试"定下来的直接动因就是"相同输入重试只会每帧阻塞 + 每帧重复日志"。
//     参数性失败虽可自愈，但**自愈之前**每一次尝试仍要付这笔阻塞代价。
//     间隔保护把"最坏情况下连续阻塞"压成"每 2 秒最多一次阻塞"，
//     这是给**玩家已经改回安全设置、但驱动仍然拒绝**的那段窗口兜底。
//
// ★ 2000 这个数**怎么来的 —— 诚实标注：未实机标定，是保守猜测值**，不是测量值。
//   它只保证"自愈不会被拖慢到玩家可感知"（用户改设置的操作间隔必然远大于 2 秒，
//   见事故日志 00:18:02 → 00:18:30，间隔 28 秒），
//   以及"最坏阻塞频率 <= 1 次/2 秒"。
//   ⇒ 若将来实机测得 CreateFeature 失败阻塞很轻（例如 < 1ms），本值可下调；
//     若测得阻塞很重（例如几百 ms），应上调。两种调整都**不影响**验收判据
//     "改回安全精度后能自愈"。
//   ★ 是否保留 2000 的结论：**保留**。理由与方向无关 —— 只要 CreateFeature 失败
//     会阻塞，就需要一个频率上限；而"频率上限"正是本常量唯一的职责。
//     （审查也问了"是否该保留"：保留，但理由换成上面这条真实理由。）
// ★ 2026-11-30（阶段 2b A-4）：本常量已搬进纯决策层（ngx_decide::kFeatureCreateRetryMinMs，
//   NgxDecisions.h），全仓库只有那一份定义；减法与比较也只在 ngx_decide::should_retry_create
//   里做。上面「为什么是 2000」的整段理由随值一起有效，不再在本文件保留副本。

// key 相等判据：**直接调用纯函数层**，本文件不再自己抄一份比较、也不加同名的中转包装。
//
// ★ 2026-11-13（独立审查第 5 条）：原来这里有一份 8 字段的手写比较。抄在 TU 里的问题是
//   "两个维护点"—— 纯函数层加字段时这里若忘了加，比较就恒为"相等" ⇒ 自愈永远不触发，
//   而编译零告警（AGENTS.md §三 #21 的形态）。现在只有 NgxParamMap.cpp 一处实现，
//   NgxParamMapTest 逐字段钉住它。
// ★★ 为什么**不**在这里写一个 `static bool same_feature_input_key(...)` 中转包装
//   （第一版这么写，编译报 C2668 重载不明确 —— 实测记录）：
//   CreateFeatureInputKey 是 ngx_param_map::CreateFeatureInputKey 的别名，于是调用点
//   `same_feature_input_key(a, b)` 的实参类型是 ngx_param_map 的 ⇒ **ADL 会把
//   ngx_param_map::same_feature_input_key 一起拉进候选集**，与本文件的同名包装
//   签名完全一致 ⇒ 二义。要么改名、要么不写包装。
//   ⇒ 选择"不写包装"：中转本身不产生任何信息，反而多一个可能与纯函数层漂移的名字。
//   调用点写成限定的 ngx_param_map::same_feature_input_key(...)，读起来同样明确。

// ============================================================================
// §3.3.4.1 struct NgxInstance（本 TU 内，**不对外暴露**）
// T-2 只需要字段存在：资源池 / feature 句柄的实际创建在 T-4。
// ============================================================================
// 2026-12-20（优化 A，照上游 962a11f）：游戏输出纹理直写 typed UAV 的 4 槽 LRU 缓存项。
// 命中时 finalize_output_d11 直接写入 output_target，省去末尾全屏 CopyResource 与每实例 ~33 MB 中间纹理。
// 2026-12-20（照上游 a619fe2）：新增 valid 支持负缓存 —— 标记该槽已缓存过一次判定结果；
// src 非空且 valid=true 而 uav 为空即负缓存命中（不支持直写或建视图失败），避免每帧重复尝试。
struct DirectOutUav
{
    ComPtr<ID3D11Texture2D> src;
    ComPtr<ID3D11UnorderedAccessView> uav;
    std::uint64_t tick = 0;
    bool valid = false;
};

// 2026-12-20（照上游 a619fe2）：输入 SRV 4 槽 LRU 缓存，避免双缓冲交替时每帧重建 SRV。
// 游戏输入纹理双缓冲交替时避免每帧 Reset + GetDesc + CreateShaderResourceView；
// src 持强引用作缓存键并防止纹理释放后指针地址复用（ABA）。
struct SrcSrvSlot
{
    ComPtr<ID3D11Texture2D> src;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11ShaderResourceView> stencil_srv;
    bool stencil_tried = false;
    UINT w = 0;
    UINT h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    std::uint64_t tick = 0;
};

// 2026-12-20：输入/输出纹理描述 4 槽 LRU 缓存。
// D3D11 纹理创建后 desc 不可变；tex 持强引用防地址复用（ABA），命中时跳过每帧 GetDesc()。
struct TexDescSlot
{
    ComPtr<ID3D11Texture2D> tex;
    D3D11_TEXTURE2D_DESC desc {};
    std::uint64_t tick = 0;
};

struct NgxInstance
{
    // ---- 身份与尺寸 ----
    std::uint64_t key            = 0;      // instance_key；与传入值不同即触发切换重建。**0 是合法值**（B-7）
    std::uint32_t rw = 0, rh = 0;          // 建池时的 render 尺寸
    std::uint32_t dw = 0, dh = 0;          // 建池时的 display 尺寸
    std::uint32_t uw = 0, uh = 0;          // 超分器输出尺寸 = max(render, display)；>1.0 时用于 DLAA 1:1
    bool downsample_needed = false;        // uw != dw || uh != dh（超采样 AA 后需 Lanczos2 下采样回 dw×dh）
    DXGI_FORMAT   color_fmt  = DXGI_FORMAT_UNKNOWN;   // = in.color 的实际格式（TYPELESS）
    DXGI_FORMAT   output_fmt = DXGI_FORMAT_UNKNOWN;   // = in.output_target 的实际格式（TYPELESS）

    // ---- 自建资源池（最多 5 张纹理，全部 MiscFlags=0，见 §3.12.4）----
    // ★ T-2 只声明字段、**不创建任何资源**（资源池是 T-4 的交付物）。
    // 2026-12-20：默认 FbUseReactiveMask=0 时跳过 reactive 纹理/UAV 预分配，仅在回退到写 reactive 的 CS 变体时
    //   由 ensure_reactive_resource 按需懒建（省 rw×rh R8_UNORM 纹理与 UAV）。
    Microsoft::WRL::ComPtr<ID3D11Texture2D> color;     // render 尺寸；PQ 线性链激活时经 color_uav 由合并 PQ 变体(u3)/独立 PQ 解码(u0) 写入，其余消费者是 NGX 的 Color 参数
    Microsoft::WRL::ComPtr<ID3D11Texture2D> depth;     // render 尺寸，绑定 UAV（深度 CS 的输出）
    Microsoft::WRL::ComPtr<ID3D11Texture2D> motion;    // render 尺寸，绑定 UAV（motion CS 的 u0）
    Microsoft::WRL::ComPtr<ID3D11Texture2D> reactive;  // render 尺寸 R8_UNORM，绑定 UAV（motion CS 的 u1）
    Microsoft::WRL::ComPtr<ID3D11Texture2D> output;    // **display** 尺寸，**必须含 D3D11_BIND_UNORDERED_ACCESS**（F-47b）
                                                       // 且**保持 TYPELESS**（= output_fmt），否则 CopyResource 会失败

    // ---- 池内视图（仅供我们自己的 CS 绑定；**不进 NGX 参数**，见 §3.9.6 的 set_tex 强制）----
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> depth_uav;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> motion_uav;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> reactive_uav;
    // 2026-12-25（DLSS SR 静态世界 FP32 运动矢量去量化）：只读深度 SRV 与独立相机追踪器；
    // 仍无 output_uav / motion_srv / reactive_srv。
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> depth_srv;
    DXGI_FORMAT depth_src_fmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT motion_src_fmt = DXGI_FORMAT_UNKNOWN;
    ngx_dlssg::UpscaleCameraTracker cam_tracker;
    bool sr_mv_dequant_logged = false;
    bool sr_cloth_repair_logged = false;

    // ---- 2026-12-19：PQ ↔ FP16 线性 HDR 链（FbPqChain=1 且真实 HDR10 + R10G10B10A2 时生效）----
    bool pq_linear_active = false;
    // 2026-12-20（照上游 a619fe2）：输入 SRV 改为非拥有借用裸指针，所有权归各自 *_src_srvs 4 槽数组；
    // 调用方只读不得 Release，入口处先置空以防早退残留上一帧指针。
    ID3D11ShaderResourceView *color_src_srv = nullptr;                // 借用：游戏输入 R10G10B10A2_UNORM SRV
    std::array<SrcSrvSlot, 4> color_src_srvs;                         // 4 槽 LRU 缓存（持有 src/srv 强引用）
    std::uint64_t color_src_tick = 0;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> color_uav;      // inst.color (FP16) UAV
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> output_srv;      // inst.output (FP16) SRV
    Microsoft::WRL::ComPtr<ID3D11Texture2D> output_pq;                // display 尺寸 R10G10B10A2 编码输出
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> output_pq_uav;  // output_pq R10G10B10A2_UNORM UAV
    // 2026-12-20（本批新增）：回退纹理/UAV 持续失败锁存（上游 a619fe2 无此锁存），避免每帧反复分配/销毁 33 MB output_pq；随池重置。
    bool output_pq_fallback_failed = false;
    // 2026-12-20：reactive 回退纹理/UAV 持续失败锁存（默认关 reactive 时未预分配，回退写 reactive 变体懒建失败后不每帧重试）；随池重置。
    bool reactive_fallback_failed = false;

    // 2026-12-20（优化 A/B）：直写 UAV 4 槽 LRU 缓存、输入 SRV 4 槽 LRU 缓存与一次性日志位。
    std::array<DirectOutUav, 4> direct_out_uavs;
    std::uint64_t direct_out_tick = 0;
    bool direct_out_logged = false;      // active=0 失败行只打一次
    bool direct_out_ok_logged = false;   // active=1 成功行只打一次（失败行不掩盖后续成功）
    bool last_reactive_requested = false;
    int merged_pq_logged_variant = 0;
    UINT color_src_w = 0, color_src_h = 0;

    // 2026-12-20：输入 color / 输出纹理描述 4 槽 LRU 缓存（dispatch_step_instance 复用）。
    std::array<TexDescSlot, 4> color_desc_cache;
    std::uint64_t color_desc_tick = 0;
    std::array<TexDescSlot, 4> output_desc_cache;
    std::uint64_t output_desc_tick = 0;

    // ---- 输入侧 SRV（§3.6.4）----
    // 2026-12-20（照上游 a619fe2）：借用裸指针，所有权归各自 *_src_srvs 4 槽数组，调用方不得 Release。
    ID3D11ShaderResourceView *depth_src_srv = nullptr;    // 借用：深度 CS 的 t0，格式三分支
    std::array<SrcSrvSlot, 4> depth_src_srvs;             // 4 槽 LRU 缓存（持有 src/srv 强引用）
    std::uint64_t depth_src_tick = 0;
    ID3D11ShaderResourceView *motion_src_srv = nullptr;   // 借用：motion CS 的 t0，固定 R10G10B10A2_UNORM
    std::array<SrcSrvSlot, 4> motion_src_srvs;            // 4 槽 LRU 缓存（持有 src/srv 强引用）
    std::uint64_t motion_src_tick = 0;
    // 两条输入纹理的尺寸（建视图时记下；0 = 未知）。
    // 合并派发要求两者同尺寸：合并后两条路径共用同一个 id.xy，尺寸不同时小的一侧会被
    // 大的一侧拖着去读别处；分成两次派发时各自按自己的纹理边界，语义才等价。
    UINT depth_src_w = 0, depth_src_h = 0;
    UINT motion_src_w = 0, motion_src_h = 0;

    // ---- b0 常数缓冲（16 B，depth/merged 两条 CS 共用）----
    Microsoft::WRL::ComPtr<ID3D11Buffer> cb;
    float cb_uploaded_depth = std::numeric_limits<float>::quiet_NaN();  // 缓存判据（照 FfxBackend.cpp:1680-1683）
    float cb_uploaded_flip  = std::numeric_limits<float>::quiet_NaN();

    // ---- 2026-11-28（OPEN-ISSUES §10）：**独立 motion CS 专用**的第二份 b0 ----
    // 为什么必须单独一份：g_motion_decode_d11_hlsl 的 cbuffer MotionParams 只声明了一个实参
    //   g_flip（FbShaderSource.h:27-31，另一个成员只是 g_pad 占位）⇒ 它读的是 **b0.x**。
    //   而共享 cb 的 b0.x 是 depth_scale ⇒ 合并派发不可用、退回两次派发时，motion 矢量被乘上
    //   depth_scale（NgxDepthScale=1.0 时两者相等，症状被掩盖）。
    //   合并变体的 MergedParams 有 g_depth_scale / g_flip 两个成员、读 b0.y，不受影响，仍绑 cb。
    // 形状照 FfxBackend.cpp:254（motion_cb 字段）/ :2337（只写 {flip, 0, 0, 0}）；缓存判据与
    //   cb_uploaded_flip 同风格。
    // 与 FfxBackend.cpp 的关系（如实记录）：那边 *不是* 同样形状 —— r.motion_cb（:254）被
    //   depth 提取（约 :2312）与独立 motion（约 :2338）**共用**，两者各有独立缓存判据；
    //   于是「写方按自己的缓存跳过上传、读方拿到对方刚写的值」这一同型隐患在那边依然存在
    //   （当前不可达：ffx::set_depth_scale 无调用者 ⇒ 其 g_depth_scale 恒 1.0、与 flip 同值）。
    //   本条只在 NGX 侧修，FbUpscale 侧另记 OPEN-ISSUES。
    Microsoft::WRL::ComPtr<ID3D11Buffer> motion_cb;
    float motion_cb_uploaded_flip = std::numeric_limits<float>::quiet_NaN();

    // ---- NGX feature ----
    NVSDK_NGX_Handle *feature = nullptr;   // CreateFeature 的句柄；**实例切换销毁前必须 ReleaseFeature**（v8：无驱逐）
    // 2026-12-25（OSD DLSS 预设热切换）：记录当前 feature 创建时使用的 render_preset，变更时热重建 feature。
    int created_render_preset = 0;
    // ★ v7 改（S-81）：**同一对象生命周期内永不清除**。尺寸/格式变化只释放资源、不重试 CreateFeature。
    //   只有设备更换/丢失触发 shutdown_all() 时随实例表整体销毁 —— 那是"对象没了"，不是"清锁重试"。
    //   ⚠️ 上面这条 S-81 结论**已被部分推翻**（2026-11-13，见下方"为什么放宽"），原文保留不删。
    bool feature_create_failed = false;

    // ---- 2026-11-13 改（§5 / 推翻 S-81 的"永久"）：**失败输入 key** ----
    // 为什么放宽：S-81 的前提是"CreateFeature 失败的根因不会自愈"。该前提对
    //   PathListInfo 配错成立，但**对参数性失败不成立**。实机日志（用户提供的事故记录）：
    //     00:18:00  render_scale_written index=8 scale=0.999000
    //     00:18:02  create_feature ok=0 rc=0xBAD00010      <- UnsupportedParameter（参数性）
    //     00:18:30  selection_changed index=3 scale=0.500000   <- 用户已把精度改回安全值
    //     00:18:30  DISPATCH_FAILED ...                    <- 仍一路失败 43517 次到日志结束
    //   ⇒ 用户改回安全精度后本应自愈，却因锁存而进程内永久失败，只能重启游戏。
    // 放宽到什么程度（**必须窄**，见 create_feature() 的 retry_eligible 白名单注释中 0xBAD0000B 每帧重试教训）：
    //   ① 只有 rc == NVSDK_NGX_Result_FAIL_UnsupportedParameter 的失败**不置** g_release_all；
    //      其余一切 rc（含未知 rc、含 0xBAD0000B）维持原样置 g_release_all（白名单，不是黑名单）。
    //   ② 且只有**下列 10 个输入**中的任何一个变化才允许重试一次 —— 它们就是下面这份 key。
    //   ③ 再叠一个最小重试间隔（kFeatureCreateRetryMinMs）。
    //      ⚠️ 2026-11-13（独立审查第 4 条）：③ 的理由**已订正**。原写「防止尺寸逐帧抖动在
    //        参数持续失败时把重试变成每帧一次 CreateFeature」—— 该理由**不成立**：
    //        构成 key 的 10 个字段全是低频、事件驱动的量（没有一个是帧级量），
    //        "尺寸逐帧抖动"在本 key 上不会发生。③ 的真实理由是 **CreateFeature 失败时会
    //        阻塞**（见 dispatch 入口 feature_create_failed 锁存段"每帧阻塞"与 kFeatureCreateRetryMinMs 的注释），
    //        需要给连续失败一个频率上限。原文保留（要求：被推翻的旧注释不删，就地标注）。
    //
    // key 的字段选择依据（为什么是这几个、而不是别的）：
    //   · render / display 宽高 —— 直接进 Width/Height/OutWidth/OutHeight 与子矩形；
    //   · 选档结果 —— resolve_create_quality(...) 的返回值（= 实际写进 PerfQualityValue 的那个值）；
    //   · g_render_preset —— 六个 NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_* 的值；
    //   · HDR / create flags —— IsHDR 等位由 resolve_is_hdr 决定，见 build_create_flags；
    //   · color_fmt / output_fmt —— ★ 2026-11-13（独立审查第 5 条）补入。它们决定
    //     IsHDR 位的来源判定，也决定资源池按什么格式建（create_pool 直读这两个字段）。
    //     漏掉它们的反例：后缓冲 R10G10B10A2 → R16G16B16A16_FLOAT 而 create_flags 不变
    //     ⇒ 旧 key 判"相同" ⇒ 该重试的自愈被漏掉。
    // ★ HDR **必须**取 resolve_is_hdr 的决策（唯一决策源；历史教训：曾存在与之矛盾的
    //   回写镜像并被当 HDR 值打印，见 log_init_config_once() 的 M2 修复注释）。
    // ★ 刻意**不**把尺寸/格式之外的运行期状态（jitter、frame_index、reset）纳入 key：
    //   它们每帧都变 ⇒ key 每帧都"变化" ⇒ 等于无条件解锁，正是 §一.5 / S-81 0xBAD0000B 每帧重试的禁区。
    CreateFeatureInputKey feature_fail_key {};       // 失败时那一次的输入 key（类型见下方定义）
    bool                 feature_fail_key_valid = false;   // 区分"没记录过"与"记录过且全 0"
    std::uint32_t        feature_fail_rc = 0;        // 失败那一次的 rc，供"同一个 rc / 不同 rc"日志
    std::uint64_t        feature_fail_tick = 0;      // 失败时刻（GetTickCount64），供最小重试间隔

    // ---- T-8 修复（M4-a）：本次 CreateFeature **实际**使用的 CreateFlags 可变输入快照 ----
    // 为什么必须记录而不是每帧重算后直接用：
    //   ① Create_Flags 只在 create_feature 时写进 g_params，EvaluateFeature **不会**重算它；
    //   ② 所以「本次 feature 是按哪一组输入建的」这个事实只能由 create_feature 当场记下。
    //
    // ★ 形态选择：**打包成一个 unsigned 位图**，而不是若干个独立 bool 对。
    //   理由：比较退化成一次整数不等，且新增一个可变输入只需占用一个 bit、
    //   并在 flags_input_bits() 里加一行 —— 不会出现「加了字段却忘了加比较」的漏项。
    //   本项目最怕的正是这种静默失效（改了一处、另一处没跟上，编译期零告警）。
    //   位定义见 flags_input_bits()：bit0=IsHDR / bit1=DepthInverted(T-9) / bit2=MVJittered。
    //
    // ★ feature_flags_valid 区分「从没建过 feature」与「建过、且当时的位图是 0」——
    //   没有它，首次 dispatch 会把 bits=0 误判成"值变了"从而多走一次无意义的重建。
    unsigned feature_flags_bits  = 0;
    bool     feature_flags_valid = false;

    // ---- 运行期状态 ----
    // ★ v8 补（MAJOR-1）：key 默认 0 是合法值，无法用 key==0 表示"尚未建过"。
    bool          key_valid        = false;
    bool          first            = true; // 初值 true；尺寸变化置 true；成功 EvaluateFeature 后置 false（F-32）
    std::uint32_t eval_fail_streak = 0;    // 连续 EvaluateFeature 失败次数；达 3 置 g_release_all（D9 条件 3）
    std::uint64_t eval_fail_total  = 0;    // 累计失败次数（**只用于日志**，不参与任何判定）

    // ---- NgxZeroCopy 的**决策缓存**（每帧 dispatch 写一次，四个使用点只读）----
    // ★ 为什么放在实例里而不是 dispatch 的局部量：create_feature 的签名由 SDS 3.8.1 写死
    //   （不新增形参），它要读的「本帧是否零拷贝」只能挂在这里；而 dispatch 每帧都先重写
    //   一遍（且唯一的写点在第 5 步建池**之后**），⇒ 不存在「读到上一帧残留」的窗口。
    // ★ 为什么**不进**跨 key 复用谓词（ensure_instance 里那六个尺寸/格式比较）：
    //   zc 判定会随场景（纹理绑定变化）在帧间变化；一旦入谓词，分辨率/场景切换时的判定漂移
    //   就会触发 create_feature 重建（实测 g_release 一次 ~502 ms 卡顿，见 set_cross_key_reuse
    //   的注释）。它只是**决策缓存**，不是 feature 的输入（计划审核细则 3）。
    bool zc_in_ok  = false;   // 本帧 Color 直接指向游戏 in.color
    bool zc_out_ok = false;   // 本帧 Output 直接指向游戏 in.output_target
    // 不可用原因（指向字符串字面量，静态存储期，无需释放；取值见 zc_evaluate 的块头注）
    const wchar_t *zc_reason_in  = L"off";
    const wchar_t *zc_reason_out = L"off";

    // 2026-12-20（Stage B，NGX DLSS-G Phase 1）：池代次（每次建池/清空各递增一次，单调递增即契约）
    // 与 depth/motion 共享 0x802 失败标志（仅 NgxDlssg 开启时置位，随池清理复位）。
    std::uint64_t pool_epoch = 0;
    bool dlssg_pool_share_failed = false;
};

// ============================================================================
// §3.3.4.2 全局状态块
// ★ 形态纪律（T-2）：**跨线程共享的标量一律 std::atomic**；只在渲染线程访问的普通变量必须就地注明
//   「不是 atomic 的理由」。不在此枚举具体名单 —— 名单会随变量增删漂移，写死就会变成假话。
// ============================================================================

// ---- 进程级状态位 ----
std::atomic<bool> g_release_all { false };   // D9 全局放手；0→1 后不可逆，只读于两道 gate
// 放手后已归还过一次（见 dispatch 第 2b 步）。普通 bool，不是 atomic：只在
//   ffx::dispatch() 持 g_mutex 的调用栈内读写；同段 g_inited / g_available 与 shader 段的
//   g_shader_object_failed 都是普通 bool，原则见 g_passthrough / g_ngx_frame_count 旁的注释。
bool g_let_go_released = false;
bool g_inited    = false;   // ensure_init 成功过（**失败路径不置位**，见 §3.4.2 与 B-9 的更正）
bool g_available = false;   // SuperSampling 可用

// ---- provider / DLSS 运行时取证（2026-11-14）----
// 为什么要把 ensure_init 里的局部量搬到这里：ProviderHit（§3.4.3A）在 ensure_init 里是
//   **栈上局部量**，原先唯一消费点是紧随其后的一行 "provider resolved=" 日志；而"这局到底
//   谁在超分"现在还要写进 "ngx_core init ok=1" 行（provider= 字段），出了作用域就取不到了。
//   放在 g_inited / g_available 旁边（同为进程级事实），与 active() 那组查询
//   同级，不另起一段、也不在别处再造第二份口径（AGENTS.md §五.2）。
// ★ 只存 kind，不存 module / path：module 句柄按 §6-13 惯例不持有，
//   而 hit.path 已经打在紧邻的 "provider resolved=… module=…" 行上；再存一份**没有读取点**的
//   副本只会变成死状态（本仓库对"加了字段却没人读"的历史事故有明确记录）。
// ★ 形态纪律不变：它**不是** atomic —— 写方（ensure_init）与读方（日志）都在
//   ffx::dispatch() 持 g_mutex 的调用栈内，与 g_inited / g_available 的前提完全相同。
const wchar_t *g_provider_kind = L"unknown";   // 指向字符串字面量（静态存储期），无需持有
// 2026-11-15（谁在提供 CreateFeature 入口）：**入口模块**的完整路径。
// 为什么在"不存 path"之上又加这一份：两者不是同一个事实。hit.path 是**装载来源**
//   （注册表里 FullPath\_nvngx.dll，常见是 DriverStore 那份），而这一个是**真正被
//   GetProcAddress 绑上 10 个 NVSDK_NGX_D3D11_* 入口的那个已装载模块**。装了 OptiScaler
//   之后它劫持 LoadLibraryW 返回自己的 HMODULE ⇒ 两者指向不同文件，只看 provider 行会把
//   "这局谁在超分"判断反。它**有读取点**（init 行的 entry= 字段），不是死状态。
// 2026-12-07：g_entry_module_path 与 10 个导出入口函数指针已迁入 NgxProviderProbe.cpp。
// DLSS 运行时版本（"310.9.16" = FileVersion 前三段）；"?" = 未取到。
// 只在首次初始化成功时读一次（g_dlss_version_read 锁存）—— 读文件版本要打开文件，
// 绝不能落在每帧/每 draw 路径上（§二.5 热路径红线）。
// 宽串：唯一消费点 log_ngx_error 是宽格式串，存窄串等于每次打印都要再转一遍。
std::wstring   g_dlss_version;
// 版本取自哪条路：loaded（本进程已装载的模块）/ file（特征目录里的候选文件）/ none。
// 加它是因为两条路可能给出同一个版本号 —— 只有数值无法证明走的是哪一条。
std::wstring   g_dlss_source = L"none";
bool           g_dlss_version_read = false;

// ---- 设备与参数 ----
Microsoft::WRL::ComPtr<ID3D11Device> g_device;   // 只 AddRef 一次；与游戏设备比对用
// 2026-12-20：缓存已确认归属 g_device 的 ctx（强引用防 ABA）；随 shutdown_all 复位、退出时 Detach
Microsoft::WRL::ComPtr<ID3D11DeviceContext> g_cached_ctx;
NVSDK_NGX_Parameter *g_params = nullptr;          // 全局一份，**不调 Reset()**（§3.9.5）
std::atomic<bool>   g_logged_config { false };    // 配置快照只打一次（§3.10.2 第 0 步）
std::uint64_t       g_init_retry_after_us = 0;   // ★ 失败退避窗口（§3.4.1 / MAJ-13）；0 = 未失败过

// ---- provider 来源（2026-11-10 增，B154：NgxProvider 键）----
// 为什么单独一个状态位而不是直接看 ini：ensure_init 里要按它决定"试几条路"，
// 而 ini 解析在 Dx11FsrBridge.cpp（另一个 TU）⇒ 只能由 set_provider_mode() 送进来。
// 2026-12-06（M-2b）：直接复用 ngx_provider_pick::Mode 作为唯一事实源，消除本地枚举副本。
ngx_provider_pick::Mode g_provider_mode = ngx_provider_pick::Mode::Auto;

// ---- SEH 守卫的异常码出口（§3.4.0）----
// 守卫 wrapper 是 POD-only（MSVC 不允许它持 C++ 对象），因此异常码靠**传址出参**交回调用方，
// 调用方读完后自行决定怎么记日志。
// ★ 2026-11-17：这里曾有一个 `static thread_local unsigned long g_release_crash`，给四处
//   guarded_release 调用点复用。它与另外两个 crash 码一样**只写不读** —— 记了异常码却没人看，
//   等于没有归因能力，反而让"异常码会进日志"的说法看着像真的。现已改成各调用点自己的局部量。

// ---- 自写 CS（全局，形状与尺寸无关；只编一次，§3.5）----
// 2026-12-07：11 条 CS ComPtr 与编译/选型/派发状态已迁入内部 TU NgxShaders.cpp，
//   由 ngxshaders::ensure_shaders / ensure_pq_shaders / ensure_downsample_shaders /
//   on_device_lost / detach_on_process_exit 统一管理。

// ---- 实例表 ----
NgxInstance g_inst;   // v8（S-90）：全局唯一实例，不再是 unordered_map + LRU

// ★ v8 补（MAJOR-1）：上一次的 instance_key，**仅用于 ngx_inst switch from=… 日志**。
std::uint64_t g_prev_key = 0;

// 2026-12-20（Stage B，NGX DLSS-G Phase 1）：
// g_dlssg_shared_input 由 load_config 写入（初始化线程）、create_pool 读取（渲染线程）⇒ atomic。
// g_dlssg_pre_overlay_cb 由 load_config 注册、FfxBackend::dispatch 锁外读取。
// g_dlssg_snap 是叶子锁 g_dlssg_snap_mutex 保护的池快照（持 depth/motion 强引用）；
// 持锁期间不调外部回调、不取其他锁。
// ★ 不得插在 g_release_all 与 g_let_go_released 之间（NgxShapeGuardTest T-13 d 腿 60 行上限）。
std::atomic<bool> g_dlssg_shared_input { false };
std::atomic<PreOverlayNotifyFn> g_dlssg_pre_overlay_cb { nullptr };
std::mutex g_dlssg_snap_mutex;
DlssgPoolSnapshot g_dlssg_snap;

// ---- 配置（9 个 NGX ini 键 + NgxCrossKeyReuse 的落地变量，与 §3.13 的 8 个 setter
//      + ngx::set_cross_key_reuse + ffx::set_backend 一一对应）----
// 注意：FfxBackend 那个键**不在这里** —— 它归 ffx::set_backend()，见 §3.13.1。
unsigned long long        g_app_id        = 1337;
std::vector<std::wstring> g_feature_dirs;              // NgxFeatureDirs 的**原始输入**（空 = 自动探测）
std::vector<std::wstring> g_feature_dir_storage;       // ★ 解析后的字符串本体（PathListInfo 的持有者）
std::vector<const wchar_t *> g_feature_dir_ptrs;       // PathListInfo.Path 指向它的 data()
// ★ 类型说明：SDS §3.3.4.2 把 g_feature_dir_storage 写成 std::wstring，但 §3.4.5 的持有纪律表
//   （"字符串本体 = static std::vector<std::wstring>"）与计划 v18-r12 §D14.0-c2 都要求 vector，
//   且每个目录是一条独立字符串 ⇒ 取 vector（计划优先；§3.4.5 是同一份纪律的正文处）。
// T-8：三态与探测状态
// ★ m4（T-8 审核）：探测状态是**跨线程**的——
//   写方 = hooked_set_color_space1（在游戏的 Present/Init 线程上跑），
//   读方 = ngx::dispatch（在 ffx::g_mutex 内，但是另一个线程）。
//   裸 bool 的读写在 C++ 内存模型下是数据竞争（UB），且编译器可以把它提到循环外/合并两次读。
//   ⇒ 必须是 atomic，两端统一 memory_order_relaxed：
//     这不是同步手段（没有任何数据靠这个标志发布），只是消除 UB。
// ★★ MINOR-1（T-8 收尾）：**三态打包进单个 atomic<unsigned>**，一次 store / 一次 load。
//   原实现是「值 + known」两个独立 atomic，set 时先写值再置 known，并声称这样安全 ——
//   该论断**是错的**：两个独立的 relaxed store 之间**不构成任何顺序约束**，编译器与 CPU
//   都可以让 known=true 先对读方可见 ⇒ 读方看到「known=true + 值仍是初始 false」
//   ⇒ HDR 会话被短暂判成 SDR。合并成一个 atomic 后，读方一次 load 拿到的必然是
//   某一个**完整的**三态值，**不存在「两个变量之间被改写」的窗口**。
//   取值：0 = 从未探测到（未知）；1 = 已知且 SDR；2 = 已知且 HDR。
std::atomic<unsigned>     g_swapchain_hdr_state { 0 };   // SetColorSpace1 探测结果（三态）
// ★ m4：主动探测源（T-8 M4-b 路径 A）——swapchain 的 BufferDesc.Format。
//   它不依赖 SetColorSpace1 是否被调用过，所以对「游戏从不调 SetColorSpace1」是净收益。
//   同样跨线程（install_swapchain_hooks 写、dispatch 读）⇒ 同款 atomic。
std::atomic<unsigned>     g_swapchain_format { 0 };          // 0 = 未知（DXGI_FORMAT_UNKNOWN）

// ★ m4：g_hdr_mode **故意保持普通 int**：它只由 load_config() 在 blog::init() 之前写入，
//   之后运行期只读，配置无热重载（桥侧已核实：load_config 只在模块初始化时调一次，
//   改 ini 需重启游戏才生效；OptiScaler 亦然，但那一半不在本仓库内，未就地核实）
//   ⇒ 不存在跨线程写，加 atomic 是纯开销。
int                       g_hdr_mode      = 0;         // 0 = 强制 SDR，1 = 强制 HDR（NgxHdr 合法域 {0,1}）
std::wstring              g_hdr_raw;                    // NgxHdr 原始串（非法值取证用；空 = 未提供）
// 2026-12-25（OSD DLSS 预设热切换）：改为 atomic 支持运行期热改；记录是否写入过非 0 预设，切回 0 时显式重置。
std::atomic<int>          g_render_preset { 0 };        // P-11：默认 0 = 不设 preset，跟随 NGX 自身规则
bool                      g_preset_ever_written = false;
bool                      g_dt_enabled    = true;
// 2026-12-29（§41）：改为 atomic 支持 OSD 运行期热切；t_frame_use_reactive 为帧内三态快照（-1=帧外，0=关，1=开）。
std::atomic<bool>         g_use_reactive { false };
static thread_local std::int8_t t_frame_use_reactive = -1;

static inline bool current_use_reactive() noexcept
{
    return t_frame_use_reactive >= 0
        ? (t_frame_use_reactive != 0)
        : g_use_reactive.load(std::memory_order_acquire);
}
static std::atomic<bool>  g_cloth_depth_repair { false };
static std::atomic<bool>  g_sr_mv_dequant { false };

// 2026-12-26（OSD/FPS 浮窗 NGX D3D11 超分 GPU 耗时）：1/32 帧降采样 + 3 槽 DONOTFLUSH 非阻塞查询；
// 关闭 OSD/FPS 浮窗时仅 1 次 relaxed 读、零 D3D11 调用。
struct UpscaleTsSlot11
{
    ComPtr<ID3D11Query> disjoint;
    ComPtr<ID3D11Query> start;
    ComPtr<ID3D11Query> end;
    bool in_flight = false;
};
std::atomic<bool>  g_upscale_timing_enabled { false };
std::atomic<float> g_upscale_latest_ms { 0.0f };
std::atomic<float> g_upscale_avg_ms { 0.0f };
UpscaleTsSlot11    g_upscale_ts_slots[3] {};
bool               g_upscale_ts_init_attempted = false;
bool               g_upscale_ts_ready = false;
std::uint32_t      g_upscale_ts_write = 0;
std::uint32_t      g_upscale_ts_seq = 0;

static void reset_upscale_ts_11(bool clear_init_attempted = true) noexcept
{
    for (UpscaleTsSlot11 &s : g_upscale_ts_slots)
    {
        s.disjoint.Reset();
        s.start.Reset();
        s.end.Reset();
        s.in_flight = false;
    }
    if (clear_init_attempted)
        g_upscale_ts_init_attempted = false;
    g_upscale_ts_ready = false;
    g_upscale_ts_write = 0;
    g_upscale_ts_seq = 0;
    g_upscale_latest_ms.store(0.0f, std::memory_order_relaxed);
    g_upscale_avg_ms.store(0.0f, std::memory_order_relaxed);
}

static void detach_upscale_ts_11_on_exit() noexcept
{
    for (UpscaleTsSlot11 &s : g_upscale_ts_slots)
    {
        (void)s.disjoint.Detach();
        (void)s.start.Detach();
        (void)s.end.Detach();
        s.in_flight = false;
    }
    g_upscale_ts_init_attempted = false;
    g_upscale_ts_ready = false;
    g_upscale_ts_write = 0;
    g_upscale_ts_seq = 0;
}
// §3.6.5 深度值域归一化倍数（b0.x）。默认 1.0 = 与改动前逐字节等价（见 set_depth_scale 注释）。
float                     g_depth_scale = 1.0f;
int                       g_log_level     = 1;
bool                      g_passthrough   = false;
// ---- NgxRefuseUnsupported（#11 阶段 B；默认 false / ini 里 0）----
// 语义：ensure_init 第 5c 步按第 5b 步 GetFeatureRequirements 的答案决定「要不要在 Init_Ext
//   之前收场」。true = 厂商明确答「架构不支持 / OS 版本过低」**且**是真 NGX 在回答时收场
//   （fail-open：这一局不创建超分实例，下游照旧交回原生上采样）；false = 与阶段 A **行为等价**
//   （初始化前只观测、不参与任何判定；键=0 时只多两次 bool 判断与短路，不走任何新分支）。
// ★ 为什么是普通 bool 而不是 std::atomic：与 g_passthrough 同形 —— 写方是 load_config()
//   （初始化线程），读方只在 ffx::dispatch() 持 g_mutex 的调用栈内（见本文件 414-417 行的
//   形态纪律）。只有跨 TU **无锁**读取的量才必须是 atomic（g_release_all 是那种），配置项不是。
// ★ 默认 false 的第二个理由（除「默认值 = 改动前行为」之外）：判定所依赖的反向命题
//   「厂商答 raw∈{4,8} ⇒ Init 必然失败」在现场**零样本**；若默认开，这类机器永不再产出
//   「init ok=?」样本 ⇒ 等于把本功能自己的证伪通道抹掉。默认 0 时它们照旧产出样本。
bool                      g_refuse_unsupported { false };

// ---- NgxCrossKeyReuse（默认 true）----
// ★ 为什么是 std::atomic<bool> 而 g_passthrough 是普通 bool：
//   两者形态不同，是**按访问面**选的，不是风格不一致。g_passthrough 只在 ffx::dispatch()
//   持 g_mutex 的调用栈内被读写（§3.3.4.2 形态纪律），加 atomic 是纯开销；
//   而本键的**写**发生在 Dx11FsrBridge.cpp 的 load_config()（初始化线程），
//   **读**发生在 ensure_instance()（渲染线程，被 draw 钩子调用）。二者之间没有 g_mutex
//   同步（load_config 早于任何 draw）。实际上 load_config 早于首个 draw、读端不会真正并发，
//   但那是**时序巧合**而不是同步保证 —— 一旦将来出现配置热重载或初始化被推迟，普通 bool
//   的跨线程读写就是数据竞争（C++ 层面 UB）。一个只在 key 切换时读一次的值，
//   relaxed 语义的 atomic 开销可忽略，故取 atomic。
std::atomic<bool>         g_cross_key_reuse { true };

// ---- NgxZeroCopy（默认 false / ini 里 0）----
// 语义：NGX 的 Color 直接指向游戏的 in.color、Output 直接指向游戏的 in.output_target，
//   省掉每帧两次整纹理 CopyResource（2026-11-28 实机中位合计 64.7 µs/帧 = 153 fps 下 0.99%，
//   输入 13.3 µs @1080p / 输出 51.4 µs @4K）。
// ★ 为什么是 std::atomic<bool>：写方是 load_config()（初始化线程），读方是 dispatch() 的判据
//   （渲染线程），与 g_cross_key_reuse 逐条同理（见该段的形态说明），不重复论证。
std::atomic<bool>         g_zero_copy { false };

// 2026-12-19：FbPqChain（默认 true / ini 里 1）—— 真实 HDR10 交换链下启用 GPU ST.2084 PQ↔FP16
// scRGB（80 nit = 1.0）线性链，消除 HDR 下 DLSS 运动拖影；SDR 会话自动旁路。
// 跨线程写（load_config）→ 读（dispatch_step_pool），按 g_zero_copy 同口径使用 std::atomic<bool>。
std::atomic<bool>         g_pq_chain { true };

// ★ zc 归因失败后的**进程内粘滞关闭**（计划 D2）。刻意与 g_release_all 分成两个位：
//   - g_release_all = "NGX 整体不可用"（0→1 不可逆，会让全部 fail-open 早退）；
//   - 本位 = "零拷贝这条路不可用"，NGX 本身照旧工作，下一帧回落拷贝即可。
//   ⇒ 一条 zc 归因的失败绝不能把整个 NGX 关掉（那是用 -100% 的功能换 0.99% 的收益）。
// ★ 复位点：**无**（计划审核细则 3）。destroy_instance / release_pool_resources / 分辨率切换
//   一律不复位：一旦证实"这张游戏的纹理不能直接喂 NGX"，换分辨率不会改变这个事实，复位只会
//   让同一场故障每换一次分辨率重演一次，并把"每帧失败"变成常态。
std::atomic<bool>         g_zero_copy_disabled { false };

// ---- NgxZeroCopy 的一次性取证行（各一行，互不共用闸门）----
// ★ 计划审核细则 5：**每行一个独立的 atomic**。若四行共用一个 static + 一次 exchange，
//   首帧判据行会把后面三条的配额一起烧掉 ⇒ "used_in 首次为 1" 这类关键事实永远打不出来。
// ★ 为什么是 "首次为 1" 而不是 "每帧"：这两条是**结论证据**（真的用上了游戏纹理），
//   而键=1 的逐帧结果由 ngx_in/ngx_out 行的 copy_us=-1 体现，不需要每帧再打一遍。
// ★ 等级 Error：默认 NgxLogLevel=1 可见（E2 验收就是在这个默认档位下取证）。
std::atomic<bool>         g_zc_logged_judge { false };   // ① 首帧判据结果（不论成立与否）
std::atomic<bool>         g_zc_logged_in    { false };   // ② used_in 首次为 1
std::atomic<bool>         g_zc_logged_out   { false };   // ③ used_out 首次为 1
std::atomic<bool>         g_zc_logged_fail  { false };   // ④ zc 归因的 eval 失败

// ---- 诊断计数 ----
std::atomic<unsigned> g_ngx_log_count { 0 };   // §3.11.3 的 200 条硬限流

// ---- dispatch 帧计数（T-5，§3.10.1 三条逐帧日志共用的闸门输入）----
// ★ **不复用 g_ngx_log_count**：那是 NGX 日志回调的 200 条硬限流（§3.11.3），
//   语义（回调条数 vs 帧数）与生命周期（回调线程 vs dispatch 调用栈）都不同。
// ★ 类型：普通 std::uint64_t，**不是 atomic** —— 本文件的状态形态纪律（§3.3.4.2）是
//   「除 g_release_all / g_logged_config / g_ngx_log_count 外都是普通变量」；
//   g_ngx_log_count 之所以必须是 atomic，是因为 NGX 日志回调来自任意线程（§3.11.3），
//   而本计数器只在 ngx::dispatch 内自增/读取，dispatch 只在 ffx::g_mutex 内被调用
//   （SDS §4.4 B-8「timed_mutex 保证串行」），没有任何跨线程暴露面。
//   ⇒ 加 atomic 等于为一个不存在的竞争付一次全内存序，且破坏本文件的形态纪律。
std::uint64_t g_ngx_frame_count = 0;

// 2026-11-09（PR #12 审查次要项 1 复核）：passthrough 逐帧行的**诊断档位**计数闸门输入。
// 与 g_ngx_frame_count 同一形态纪律（普通 std::uint64_t，只在 ngx::dispatch 内自增）。
// ★ 不复用 g_ngx_frame_count：那一份的语义是「第几帧」，被 ngx_in/ngx_out/eval 三条线
//   共用；passthrough 时那三条线**全部不可达**（第 0 步就 return），复用它等于让它
//   在 passthrough 会话里只为本行服务 —— 名字与实际用途不符，下一个人一定会读错。
std::uint64_t g_ngx_passthrough_count = 0;

// ---- NGX ini 非法值位图（此处不能打日志，所以先记位）----
// backend_invalid 由 Dx11FsrBridge.cpp 的 load_config 缓存到 pending_warnings，
// 因为 Native 回退时不会进入 ngx::ensure_init()。
enum NgxConfigWarn : unsigned {
    kWarnAppIdZero      = 1u << 0,   // NgxApplicationId=0 → 强制 1337
    kWarnPresetInvalid  = 1u << 1,   // NgxRenderPreset 越界 → 回退 0
    // 2026-11-10（B154）：NgxProvider 不是 auto/nvidia/external ⇒ 回退 auto。
    //   拼错（ngx / NVIDIA / 外部 / 空值）会让人以为"已经切到外部实现"，
    //   所以必须留下一条位名，随配置快照一起打出来。
    kWarnProviderInvalid = 1u << 2,  // NgxProvider 非法值 → 回退 auto
    // 2026-11-17（NgxDepthScale 非法值静默回退）：必须留一条位名，理由与 provider 那条同理 ——
    //   1.0 恰好也是"压根没写这个键"的默认值，非法值回退 1.0 之后，用户看到的行为与
    //   "旋钮没生效"完全一样，没有位名就分不出「输入被拒」与「输入正常且等于默认」。
    kWarnDepthScaleInvalid = 1u << 3,  // NgxDepthScale 非法值 → 回退 1.0
    // 2026-12-01（NgxHdr 两态化）：auto / 空 / 无法识别 ⇒ 回退 0（强制 SDR）并留位名。
    //   理由同 provider / depth_scale：不回退成"自动"，也不静默 —— 否则用户看到的
    //   行为与"显式写 0"完全一样，分不出"输入被拒"与"输入正常"。
    kWarnHdrModeInvalid = 1u << 4,  // NgxHdr 非法值 → 回退 0
};
unsigned g_config_warn = 0;

// ============================================================================
// §3.9A.1 内部辅助函数（全部在本匿名命名空间内）
// ============================================================================

// ---- 日志：多套形态并存是**有意**的，不要合并 ----
// log_ngx_core：带级别参数，用于生命周期事件与配置快照（§3.10.1 的 ngx_core 层）
// log_ngx_error：等价于 log_ngx_core(Level::Error, …)，仅用于"失败且要置 g_release_all"的路径
//
// ★ 2026-11-09（计数闸门复核）：**上面两个函数都不做任何计数闸门**，
//   这才是「等价」二字的实际含义。上一版只给 log_ngx_error 加了计数闸门，
//   于是注释与实现互相矛盾（违反 AGENTS.md §二.2），且闸门本身是错的
//   （见下方 log_ngx_error 的「缺陷原状（已删除）」段）。
//   频次控制的责任在**调用方**，按错误性质二选一：
//     · 致命错误（置 g_release_all / 设备丢失 / 一次性事件）⇒ log_ngx_error 或
//       log_ngx_core(Level::Error, …)，**不加闸门**。它们承载的是「NGX 已全局放手」的
//       唯一解释，吞掉任何一条都会让现场无法复盘。
//     · 高频重复的**非致命**错误（建池 / 建视图 / 采样失败）⇒ log_ngx_error_throttled
//       （按调用点独立限频），或 BridgeLogger.h:152/171 的 LOG_THROTTLE / LOG_THROTTLE_COUNT。
//   ★ 改这里任何一个函数的行为，都必须同步改本段注释（§二.2：注释不得与代码矛盾）。
void log_ngx_core(blog::Level lv, const wchar_t *fmt, ...);   // 无计数闸门（频次控制归调用方）
void log_ngx_error(const wchar_t *fmt, ...);                  // 恒以 Level::Error 输出，无计数闸门

// 2026-11-09（新增）：**按调用点独立限频**的 Error 日志。
//   ★ 存在理由（缺陷原状）：上一版把计数闸门加在 log_ngx_error **内部**，所有调用点共用
//     一个 static 计数器 ⇒ 前 32 条之后的**任何新种类**错误都被静默吞掉，直到计数恰好落在
//     1024 的倍数；而其中若干条是置 g_release_all 的致命失败。当时的注释还声称
//     「首次出现的错误必然落在前 32 条里」—— 那句话是错的：计数器不区分调用点。
//     结论：闸门不能按"函数"共享，必须按"调用点"独立。
//
// ★★ 2026-11-09（槽位改为编译期模板参数）：不再对 tag 字符串做运行期哈希。上一版的槽位是在
//   **运行期**对 tag 字符串做 FNV-1a 哈希取模算出的，而 static_assert 只比较手工列出的
//   kUsedSlots[] —— 两者之间没有任何强制关联。于是"新增 tag 撞槽会被编译器拦下"是**假的**：
//   新调用点只要不把 tag 加进 kUsedSlots，编译器不会报错，撞槽被静默接受；而撞槽 = 两个调用点
//   共享同一个计数器，后出现的那个 tag 的**首现会被吞掉**。当时发现不了的原因：哈希值无法从
//   tag 名一眼看出（撞槽只能靠事后核对发现），而那条断言核对的是常量表、不是实际传入的 tag。
//   ★ 只把槽位换成模板参数仍不够：断言若只做到"传进来的值在常量表里"，**另起一个取同值的常量、
//     不登记进表**照样编译通过（slot_is_registered(17) 会因为 17 已被 InstReuse 占用而返回
//     true），两个调用点于是静默共用 count<17>，新调用点的首现被吞。
//     g++ 与 MSVC 双编译器实测复现过这条路径：新调用点首现打印次数 = 0。
//   ⇒ 现在的做法：**enum 与常量表由同一份 LOG_SLOT_LIST 展开**（见下方命名空间）。
//     ★ 能保证的只有「**经 LOG_SLOT_LIST 新增**的枚举子与表项同时产生、逐项对应」——
//       那正是本文件规定的唯一写法，不是语言层面堵死的性质：
//       枚举定义处**仍可手工追加**枚举子（g++ 16.2.0 实测：追加
//       `NewCallSite = 14` 后 slots_all_distinct() 照样通过、两个枚举子共用 count<14>）。
//       所以「不加显式转换就写不出第二处槽号」**不成立**，绕过点有两个：
//       ① 直接在 enum 花括号里追加枚举子（不受 static_assert 约束）；
//       ② 显式转换 static_cast<Slot>(n) / Slot(n) / (Slot)n / Slot{n}。
//       但显式转换仍可绕过：static_cast<Slot>(n) 只是其中一种写法，Slot(n) / (Slot)n / Slot{n}
//       同样可行（g++ 16.2.0 实测，见下方模板定义处的「残余」说明）。
//     每个枚举子是一个**独立的模板特化**，各自持有自己的 static 计数器（物理隔离）
//     ⇒ 运行期不存在哈希，也就不存在哈希冲突。
//   ★ 调用点写法：log_ngx_error_throttled<log_throttle_slot::Slot::PoolTexFail>(fmt, ...)，
//     **没有** tag 实参；模板参数是 enum，裸整数（如 <3>）不再能隐式转换进去。
//   ★ 前 8 条全打（启动/首帧可见，槽的首现必在其中），之后每 1024 条一条。
//   适用：高频重复的**非致命**错误（pool 创建失败、sample 失败等）。
//   ★ 致命错误（置 g_release_all 的）**必须**用 log_ngx_error，不要用本函数。

namespace log_throttle_slot
{
// ★★ 唯一的真值源：新增/删除/改名调用点只改这一处，enum 与常量表都由它展开。
//   格式：X(枚举子名, 槽号)。槽号是**手写常量**、只用来标识身份，不是任何哈希的结果。
// 2026-11-17：EvalCrash 是 GPU 厂商 DLL 在 EvaluateFeature 里抛出的结构化异常。
//   它发生在**每帧**的 eval 路径上（设备被打断后可连续多帧），故必须走本闸门；
//   但它同时是"NGX 运行时已经不可用"的唯一证据，同槽的"前 8 条必打"保证首现不丢。
// 2026-11-24（T3a）：VtGuardTrip 是 NGX **参数袋**（NVSDK_NGX_Parameter 虚表）
//   被 SEH 守卫接住异常时的命中行。批量写入前它落在每 dispatch 十余条守卫调用路径上
//   （守卫一旦命中，后续调用全部短路），故必须走闸门；2026-12-20 起 dispatch_step_params
//   每帧合并为 1 次 set_frame_params_batch 调用，粘滞后每帧只短路 1 次（另有非逐帧的建
//   feature / 诊断回读调用）。★ 短路（gr.skipped）**不走本槽、也不打任何行**：粘滞期间
//   批量写入每次仍只产生 1 次 skip，同样不得刷日志（AGENTS.md §五.6 防风暴纪律）。
// 2026-12-04（37a：静默失败补日志）：下面四个槽都是**每帧可能进入**的失败路径 ——
//   feature 重试闸门（锁存期内每帧走到）/ motion 输入缺失 / motion 建 SRV 失败 / 深度输入缺失。
//   按 AGENTS.md §五.6「诊断日志必须有计数闸门」全部走本闸门；motion 的两条是两个独立调用点
//   ⇒ 各占一个槽（按调用点独立限频，否则一条的首现会被另一条吞掉）。
#define LOG_SLOT_LIST(X) \
    X(PoolTexFail,       14) \
    X(UavFail,           20) \
    X(CbFail,             5) \
    X(SampleStagingFail, 26) \
    X(SampleMapFail,     15) \
    X(InstReuse,         17) \
    X(InstReuseSkip,     18) \
    X(EvalCrash,         21) \
    X(VtGuardTrip,       22) \
    X(DepthSrvFmtUnmapped, 6) \
    X(DepthSrvFail,       7) \
    X(FeatureRetryGate,  8) \
    X(MotionSrvNull,     9) \
    X(MotionSrvCreate,   10) \
    X(DepthNull,         11) \
    X(ColorSrvCreate,    12) \
    X(PqDecodeFail,      13) \
    X(PqEncodeFail,      16) \
    X(DownsampleShaderFail, 19) \
    X(OutputPostViewFail,   23)

// ① 调用点可以传的**全部**槽位（模板参数的类型就是它）。
#define LOG_SLOT_ENUM_ITEM(name, value) name = value,
enum class Slot : unsigned { LOG_SLOT_LIST(LOG_SLOT_ENUM_ITEM) };
#undef LOG_SLOT_ENUM_ITEM

// ② 常量表：由同一份列表展开 ⇒ 与 ① 逐项对应，"加了枚举子却忘了登记"不再是一个可表达的状态。
#define LOG_SLOT_TABLE_ITEM(name, value) Slot::name,
constexpr Slot kUsedSlots[] = { LOG_SLOT_LIST(LOG_SLOT_TABLE_ITEM) };
#undef LOG_SLOT_TABLE_ITEM
#undef LOG_SLOT_LIST

constexpr unsigned kSlots = 32;   // 槽号上限；LOG_SLOT_LIST 里的槽号必须 < kSlots
constexpr unsigned kUsedSlotCount = sizeof(kUsedSlots) / sizeof(kUsedSlots[0]);

// 表内两两互异。★ X-macro 只保证 enum 与表**逐项对应**，它管不住两个枚举子被显式赋成
//   **同一个槽号** —— 那等于两个调用点共用同一个计数器、后出现者的首现被吞，必须编译期拦下。
//   两两比较次数 n(n-1)/2（随表项数自动变化），编译期零成本。
constexpr bool slots_all_distinct()
{
    for (unsigned i = 0; i < kUsedSlotCount; ++i)
        for (unsigned j = i + 1; j < kUsedSlotCount; ++j)
            if (kUsedSlots[i] == kUsedSlots[j])
                return false;
    return true;
}

static_assert(slots_all_distinct(),
              "log_ngx_error_throttled：LOG_SLOT_LIST 里两个条目取了同一个槽号 ⇒ 两个调用点会共用"
              "同一个计数器，后出现者的首现会被吞掉。请换一个未占用的槽号。");
} // namespace log_throttle_slot

template <log_throttle_slot::Slot S>
void log_ngx_error_throttled(const wchar_t *fmt, ...);

// ---- flags / 配置位 转字符串：**返回 std::string**（配合 %hs 打印，见 §3.10.1）----
std::string flags_to_string(unsigned int flags);
std::string warn_to_string(unsigned int bits);

// ---- T-8：IsHDR 决策（定义在 §3.8.2 开头的 build_create_flags 之前）----
// ★ 必须在这里前置声明：§3.10.2 的配置快照第 3 行（log_config_snapshot，定义在 §3.9A.1 之后、
//   §3.8 之前）就要用它来取"与 build_create_flags 同源的 HDR 决策"（M2 修复）。
//   漏这一行 ⇒ C3861（DIAG 构型实测：NgxBackend.cpp(730) error C3861: "resolve_is_hdr"）。
//   注意：函数体的定义位置**不变**（仍在 build_create_flags 之前），此处只补声明 ——
//   不要为了消这个错把函数体搬到前面，那会打乱 §3.8 一节「定义顺序写死」的约定。
//   2026-12-01（NgxHdr 两态化）：签名收敛为只回填来源串；决策只读 g_hdr_mode。
static bool resolve_is_hdr(const char **src);

// ---- §3.10.3 的两级叠加第 1 级：NgxLogLevel 档位换算 ----
// 两把尺子的刻度不同：NgxLogLevel 是 1=error / 2=info / 3=debug，而 blog::Level 是
// Error=1 / Warn=2 / Info=3 / Debug=4 / Trace=5。**必须先换算再比较** —— 直接拿 blog::Level 的
// 数值去比 g_log_level，会在 NgxLogLevel=2 时把 info 行（数值 3）误杀 —— 2 档要放行的是
// eval 成功行与 ngx_in 逐帧；ngx_out 逐帧属 debug 档（3 档才可见，见该行的调用点注释）。
static int ngx_level_of(blog::Level lv)
{
    switch (lv)
    {
    case blog::Level::Error:
    case blog::Level::Warn:
        return 1;   // error
    case blog::Level::Info:
        return 2;   // info
    case blog::Level::Debug:
    case blog::Level::Trace:
        return 3;   // debug
    default:
        return 0;   // Off：永不出
    }
}

// 2026-12-06：合并两级日志闸门（NgxLogLevel 档位 + blog::enabled），
//   供日志入口与热路径调用点在格式化 / UTF-8 转换 / 额外 D3D 查询前早退。
static bool ngx_log_enabled(blog::Level lv)
{
    if (g_log_level <= 0)
        return false;
    const int req = ngx_level_of(lv);
    if (req <= 0 || req > g_log_level)
        return false;
    return blog::enabled(lv, blog::cat::upscale);
}

// 宽 → 窄（UTF-8）后交给 blog::write。**不手写逐字符截断**：路径里可能有中文
// （部署现场就是 ...\原神解帧FSR插件包\payload\Bridge），截断会打出乱码路径。
// 只在主线程调用（§3.9A.1 要点 5）；回调线程走 ngx_log_cb 的 const char* 直通。
static void vlog_ngx(blog::Level lv, const wchar_t *fmt, va_list args)
{
    wchar_t buf[1024] {};
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, args);   // 截断而非溢出
    // 2026-12-06：buf 最多 1023 个宽字符，UTF-8 最坏 3 字节/码元 ⇒ 需 3070 字节；2048 会让
    //   WideCharToMultiByte 返回 0，整条日志被下面的 n<=0 静默丢弃（长中文路径/消息可触发）。
    char narrow[4096] {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, buf, -1, narrow,
                                      static_cast<int>(sizeof(narrow)), nullptr, nullptr);
    if (n <= 0)
        return;   // 转换失败（缓冲不足等）：宁可不打，也不打半条
    blog::write(lv, blog::cat::upscale, std::string_view(narrow, static_cast<std::size_t>(n - 1)));
}

void log_ngx_core(blog::Level lv, const wchar_t *fmt, ...)
{
    if (!ngx_log_enabled(lv))
        return;                                    // NgxLogLevel 档位 + blog::enabled 两级前置早退
    va_list args;
    va_start(args, fmt);
    vlog_ngx(lv, fmt, args);
    va_end(args);                                  // ★ 同一 va_list 只能消费一次；再消费前必须重新 va_start，否则 CRT 以 0xC0000409 终止进程
}

void log_ngx_error(const wchar_t *fmt, ...)
{
    if (!ngx_log_enabled(blog::Level::Error))
        return;
    // ★★ 2026-11-09（计数闸门复核）：**本函数不做任何计数闸门**。
    //   缺陷原状（已删除）：这里曾有一个 static std::atomic_uint64_t，**所有**调用点共用，
    //   前 32 条全打、之后每 1024 条一条。它有两个后果：
    //     ① 计数器不区分调用点、不区分错误种类 ⇒ 第 33 条之后**任何新种类**错误都被吞掉
    //        （例如第 40 条才第一次出现的 set_mismatch），直到计数恰好落在 1024 的倍数。
    //        旧注释「首次出现的错误必然落在前 32 条里」正是这个错误的来源，已证伪并删除。
    //     ② 本函数承载若干**置 g_release_all 的致命失败**（fail_init / set_mismatch /
    //        release_all / dev_removed），它们是「NGX 已全局放手」的唯一解释 —— 吞掉任何
    //        一条都会让现场无法复盘。
    //   ⇒ 频次控制移到**调用方**（AGENTS.md §五.6 的要求仍然成立，只是责任点不同）：
    //     非致命的重复性错误请改用 log_ngx_error_throttled（按槽独立限频，见该模板的注释）。
    //   ★ 本函数与 log_ngx_core 因此在闸门语义上**重新等价**（两者都只做等级闸门）。
    va_list args;
    va_start(args, fmt);
    vlog_ngx(blog::Level::Error, fmt, args);
    va_end(args);
}

// 2026-11-09（按调用点独立限频）：非致命的高频 Error 走这个函数，每个调用点各有一份计数闸门。
//
// ★★ 槽位（2026-11-09 改为编译期模板参数）：模板参数是 log_throttle_slot::Slot，
//   **不接受裸整数**。上一版是在运行期对 tag 字符串做 FNV-1a 哈希取模来算槽，带来三个后果：
//     ① static_assert 是**假的**：它只比较常量表，与调用点实际传入的字符串毫无关联
//        ⇒ 新增调用点忘了登记就不会被编译器发现。
//     ② 撞槽**吞首现**：计数器是按槽共享的，某个 tag 打满前 8 条后，撞进同一槽的新 tag
//        首现时 n 已 >8 且通常不是 1024 的倍数 ⇒ 首现被静默丢弃（旧注释声称"首现必在
//        前 8 条里"，只在"该槽从未被别的 tag 用过"时成立，而槽是共享的，前提不成立）。
//     ③ 阈值 32→8 把"首现被吞"所需的前置次数从 32 降到 8，放大 ②。
//   ⇒ 只改成模板参数 Slot 还不够：断言若只检查"Slot 的值在常量表里"，仍留下残余路径 ——
//     另起一个**取同值**的常量、不登记进表，断言照样通过（g++ 与 MSVC 双编译器实测，
//     新调用点首现打印次数 = 0）。
//   ⇒ 现在把风险从"看不出的静默撞车"收敛为"必须显式越权"，依据如下（**不是**结构上不可能）：
//     · enum 与常量表由**同一份 LOG_SLOT_LIST** 展开 ⇒ **经该列表新增**的枚举子与表项逐项对应；
//     · 表内两两互异由 slots_all_distinct() 在编译期守 ⇒ **表内**两个条目不会取到同一槽号。
//       ★ 该断言只看 kUsedSlots[]，**看不到 enum 定义处手工追加的枚举子**（g++ 16.2.0 实测：
//         追加 `NewCallSite = 14` 后断言仍通过，count<14> 被两个枚举子共用 ⇒ 首现被吞）；
//         故「两个枚举子不可能取到同一槽号」**不成立**，改为"表内条目互异"。
//     · 模板参数的类型就是那个 enum ⇒ 传裸整数（如 <3>）不再能隐式转换进来。
//     ⇒ 每个枚举子是一个**独立的模板特化**，各自持有自己的 static 计数器（物理隔离），
//       运行期零哈希、零冲突，② 与 ③ 的存在前提被消除。
//   ★ 残余（诚实标注，不是"已完全堵死"）：以下三种写法仍会让两个调用点共享计数器 ——
//     ① 把**同一个枚举子**用在两个调用点；
//     ② 显式写 static_cast<log_throttle_slot::Slot>(n)（或 Slot(n) / (Slot)n / Slot{n}）指定槽号；
//     ③ 在 enum 定义处**手工追加**一个取同值的枚举子（绕过 LOG_SLOT_LIST ⇒ static_assert 看不到）。
//     三者都是 diff 里一眼可见的显式越权，而不是旧方案那种"看不出撞车"的静默接受。

// ★★ 槽位是模板参数，每个枚举子是**独立的模板特化** ⇒ 下面那个 static 计数器是
//   **每个特化各自一份**（C++ 标准：函数模板的静态局部变量属于该特化，不是全模板共享）。
//   这就是"物理隔离"的全部依据：枚举子不同 ⇒ 特化不同 ⇒ 计数器不同 ⇒ 不存在互相挤占，
//   也就不存在"撞槽吞首现"。反过来说，同一调用点每次必然传同一个枚举子，
//   所以它自己的计数是连续的、语义明确的。
template <log_throttle_slot::Slot S>
void log_ngx_error_throttled(const wchar_t *fmt, ...)
{
    // ① 越界：槽号 >= kSlots 说明 LOG_SLOT_LIST 里写了超范围的槽号（扩表时忘了改上限）。
    constexpr unsigned Slot = static_cast<unsigned>(S);
    static_assert(Slot < log_throttle_slot::kSlots,
                  "log_ngx_error_throttled：槽号越界（必须 < log_throttle_slot::kSlots）。"
                  "请检查 LOG_SLOT_LIST 里的槽号。");
    // ② 不再需要"是否登记"断言：S 的类型就是 log_throttle_slot::Slot，而**经 LOG_SLOT_LIST**
    //    写出来的枚举子与常量表由**同一份列表**展开 ⇒ "传进来的值不在表里"这个状态不会出现。
    //    ★ 但"枚举子一定来自 LOG_SLOT_LIST"**不成立**：enum 定义处可手工追加（见上方 ③）。
    //    ★ 但显式转换（static_cast<Slot>(n) / Slot(n) / (Slot)n / Slot{n}）可构造出任意数值
    //      （含根本不是枚举子的 7），该状态仍可表达。这是**已知残余**，见上方「残余」段；
    //      不靠断言拦，靠 code review 拦。

    if (g_log_level <= 0)
        return;

    // 本特化独有的计数器（每个枚举子一份，物理隔离）。
    static std::atomic_uint64_t count { 0 };
    const std::uint64_t n = count.fetch_add(1, std::memory_order_relaxed) + 1;

    // 前 8 条全打（启动/首帧可见 ⇒ 本槽的**首现必然打出**），之后每 1024 条一条。
    //   ★ 「首现必打」的前提（此前只写在下面第三颗 ★ 里，此处补齐）：
    //     ① 本槽的计数从 0 起（count 是该特化的静态局部变量，n 由 1 开始）；
    //     ② 该槽只被一个调用点使用 —— 撞槽（见上方"残余"）会让共享槽的第二个调用点
    //        首现时 n 已 >8 且通常不是 1024 的倍数 ⇒ 被吞；
    //     ③ 日志链路的其它闸门放行：本函数在进入 vlog_ngx 前即先判 g_log_level 与
    //        blog::enabled()，blog::write 内部亦有 enabled() 兜底；若 [Log] 分类覆盖把
    //        upscale 关掉，那种配置下"首现必打"也不成立。
    // ★ 上界是「本槽重复错误打多少条」的预算，不是「哪些错误能打」的白名单 —— 这正是
    //   旧实现弄错的地方：它把预算做成了全局的，于是新种类错误被当成"第 33 条重复"吞掉。
    // ★ 计数器是**槽级**的（每个枚举子一份），所以 n 的语义严格说是「本槽第几次」，不是
    //   「本调用点第几次」；两者只在"一个槽只被一个调用点使用"时重合，而那是本文件的常态。
    //   由此"首现必打"成立。
    if (n > 8 && (n % 1024) != 0)
        return;

    if (!blog::enabled(blog::Level::Error, blog::cat::upscale))
        return;

    va_list args;
    va_start(args, fmt);
    vlog_ngx(blog::Level::Error, fmt, args);
    va_end(args);   // ★ 同一 va_list 只能消费一次；再消费前必须重新 va_start，否则 CRT 以 0xC0000409 终止进程
}

// ============================================================================
// 2026-11-24（T3a）：NGX 参数袋 SEH 守卫的**日志**（SDS §7 的三种行）
// ============================================================================
// 【为什么宏在本文件、而不在 NgxParamGuard.h】
//   ① 那个 header 必须 POD-only：包装器体内有 __try，含 std::string 的函数在 /EHsc 下
//      直接 C2712（Debug 构型有 /EHsc）。拼串要 std::string ⇒ 不能放那边。
//   ② 本文件的两个日志函数（log_ngx_error / log_ngx_error_throttled）在**匿名 namespace** 内
//      （namespace ngx 里的 namespace { … }），独立 header 根本调不到（SDS S5）。
//   ⇒ 宏与两个报告函数都在本文件、都在包装器返回**之后**（已离开 __try）。
//
// 【三种行，职责分开，行格式逐字对齐 SDS §7】
//   ① ngx_vt_guard armed wrappers=<kGuardWrapperCount>             —— 一次性正向行（见 armed 函数）
//   ② ngx_vt_guard trip key=<键名> ex=0x%08X total=<累计> skips=<累计>  —— 命中行（限流）
//   ③ ngx_vt_guard state tripped=1 trips=<累计> skips=<累计>          —— 降级状态行（不限流）
//
// 【为什么短路（gr.skipped）**一条都不打**】
//   粘滞位一旦置位，后续每次 dispatch 的逐帧参数批量写入只剩 1 次受守卫调用被短路；给短路打行就是
//   每帧一条的日志风暴（AGENTS.md §五.6 防风暴纪律）。短路只累加到
//   g_vt_guard_skips，并通过命中行/状态行的 skips= 字段带出（SDS §7）。
//
// 【计数口径（AGENTS.md §五.6：行里每个数字都要写清窗口/累计/当前状态）】
//   · total = **累计命中次数**，不是「事故次数」：多线程同时打坏 vtable 会各进一次 __except、
//     各计一次（SDS S7 / §2.2a）。
//     ★ **回调不算「内层 +1」**（2026-11-24 订正）：`ngxguard::*` 是自由函数，
//       从未装进 `NVSDK_NGX_Parameter` 虚表 ⇒ 厂商回调内部那句 `p->Set/Get` 是**厂商自己的裸虚调**，
//       走不到我们的包装。它的 AV 一路传回 `guarded_optimal_cb` 的 `__try`，由**外层那一个**
//       `__except` 接住 ⇒ 一次事故 **total 只 +1**。旧注释写「内层与外层各计一次」是**错的**：
//       那个「内层」根本不存在。（头文件 NgxParamGuard.h 已按同一口径写明，两处必须一致。）
//   · skips = **累计短路次数**（因粘滞已置而没进 __try 的次数）。
//   两者都取自 atomic 的当前值，单调不减、进程级、不随 shutdown_all 复位。
//
// 【ex 的两种含义必须分开看】
//   · 0xE06D7363 = 厂商实现**主动抛**的 C++ 异常。生产 Release 无 /EHsc（CMakeLists.txt:250），
//     改动前这种异常没有任何人接住 ⇒ 进程直接 terminate；改动后变成一次可归因的失败（SDS S8/R7）。
//   · 0xC0000005 = 厂商实现**踩空**（vtable 被打坏、句柄失效后仍被调用）。
//   两者都是「参数袋实现已不可信」，故都置粘滞，但归因完全不同，不要混为一谈。

// ② 命中行。key 由调用点传入（逐项调用传键名字面量；批量写入传回 failed_key，兜底 "dispatch_frame_batch"），不限流以外的一切都照 SDS §7。
//   走 log_ngx_error_throttled<Slot::VtGuardTrip>：前 8 条必打、之后每 1024 条一条。
void ngx_vt_guard_report_trip(const char *key, const NgxGuardResult &gr)
{
    // 字段顺序与 SDS §7 逐字一致：key= ex= total= skips=
    log_ngx_error_throttled<log_throttle_slot::Slot::VtGuardTrip>(
        L"ngx_vt_guard trip key=%hs ex=0x%08X total=%llu skips=%llu",
        key, gr.ex_code,
        ngxguard::ngx_guard_trip_count(), ngxguard::ngx_guard_skip_count());
}

// ③ 降级状态行。**只在本局首次置位那一刻打一条**（gr.first_trip），是「本局发生过降级」的
//   唯一记录 ⇒ 绝不能走限流：被闸门吞掉就等于降级无声无息（SDS §7 ③）。
void ngx_vt_guard_report_state(const NgxGuardResult &gr)
{
    log_ngx_error(L"ngx_vt_guard state tripped=1 trips=%llu skips=%llu",
                  ngxguard::ngx_guard_trip_count(), ngxguard::ngx_guard_skip_count());
    (void)gr;   // 行内两个数字直接取 atomic（与命中行同源）；形参留着是为了让调用点两侧对称
}

// ① 一次性正向行（SDS §7 ①）：证明守卫真的接线了 —— 没有它，「trip 行 0 条」是空真
//   （V5 的原始判据正是被这一点判为不成立的）。
//
// 【为什么用进程级 std::once_flag，而不是直接写在 ensure_init 的成功路径里】
//   ensure_init 在 shutdown_all() 之后**设备重建**（设备更换 / 设备丢失两条路径）时会再跑一次
//   —— 这一点 ensure_init 第 10 步那段既有注释（entry= 字段的说明）已自述。
//   裸打就会重复，而重复的行会让「armed 出现几次」变成不可判读的读数。
//   once_flag 保证**全进程只打一次**（跨线程亦然）。
//
// 【wrappers= 为什么取常量而不是硬编码字面量】
//   AGENTS.md §五.2 常量单一来源：将来加减包装时，日志会跟着常量走；硬编码字面量就会静默对不上代码。
//
// 【为什么走 log_ngx_error（Error 级）而不是 Info】
//   与相邻的 init ok=1 行同级别、默认 NgxLogLevel=1 下也可见 —— 它的全部价值就是被看到。
void ngx_vt_guard_report_armed()
{
    static std::once_flag once;
    std::call_once(once, [] {
        log_ngx_error(L"ngx_vt_guard armed wrappers=%u", ngxguard::kGuardWrapperCount);
    });
}

// 调用点宏：**只做两件事** —— 命中打 ②、首次置位打 ③。短路（skipped）什么都不打。
//   ★ 为什么是宏而不是函数：逐项调用的 key 是调用点的键名字面量（归因用），函数参数会把它
//     变成一个运行期字符串；批量写入则用 failed_key 回传崩溃参数名（兜底 "dispatch_frame_batch"）。
//   ★ 为什么两个 if 而不是一个：state 行的条件是 first_trip，与 tripped 不是同一件事
//     （同一次命中既可能 tripped 也可能不 first_trip；短路时两者都是 false）。
#define NGX_VT_GUARD_LOG(key_literal, gr)                     \
    do                                                        \
    {                                                         \
        if ((gr).tripped)                                     \
            ngx_vt_guard_report_trip((key_literal), (gr));    \
        if ((gr).first_trip)                                  \
            ngx_vt_guard_report_state(gr);                    \
    } while (0)

// 2026-12-04（阶段 6 / B-8）：两张位名表原本各抄一遍同样的拼装逻辑（只差表与零值字面量）。
//   抽成一份实现：表驱动 + 未知位尾巴；零值由调用方给（flags 要 "None"、warn 要空串）。
namespace
{
struct BitName
{
    unsigned int bit;
    const char *name;
};

std::string bits_to_string(unsigned int bits, const BitName *names, size_t count, const char *zero_text)
{
    if (bits == 0)
        return std::string(zero_text);
    std::string out;
    unsigned int known = 0;
    for (size_t i = 0; i < count; ++i)
    {
        known |= names[i].bit;
        if ((bits & names[i].bit) == 0)
            continue;
        if (!out.empty())
            out += "|";
        out += names[i].name;
    }
    const unsigned int rest = bits & ~known;
    if (rest != 0)
    {
        char tail[32] {};
        std::snprintf(tail, sizeof(tail), "unknown(0x%X)", rest);
        if (!out.empty())
            out += "|";
        out += tail;
    }
    return out;
}
}   // namespace

// §3.9A.1：输入是 9 个 bit 的 OR 结果；输出形如 IsHDR|MVLowRes|DepthInverted（无位时为 None）。
// 位名与顺序写死（与 §3.8.2 的 bit 表同序），分隔符只有 '|'（§3.10.1 的"本表是唯一定义"）。
// ★ 不列 DoSharpening(1<<5)：SR_DEPRECATED_SHARPENING 在 MSVC 下展开成 [[deprecated]]
//   （nvsdk_ngx_defs.h:60 / :296），引用该枚举值即 C4996；且本设计恒不设该位。
std::string flags_to_string(unsigned int flags)
{
    static const BitName kNames[] = {
        { NVSDK_NGX_DLSS_Feature_Flags_IsHDR,          "IsHDR" },
        { NVSDK_NGX_DLSS_Feature_Flags_MVLowRes,       "MVLowRes" },
        { NVSDK_NGX_DLSS_Feature_Flags_MVJittered,     "MVJittered" },
        { NVSDK_NGX_DLSS_Feature_Flags_DepthInverted,  "DepthInverted" },
        { NVSDK_NGX_DLSS_Feature_Flags_AutoExposure,   "AutoExposure" },
        { NVSDK_NGX_DLSS_Feature_Flags_AlphaUpscaling, "AlphaUpscaling" },
    };
    return bits_to_string(flags, kNames, sizeof(kNames) / sizeof(kNames[0]), "None");
}

// §3.13 末：配置位 → 位名。**五位**（appid_zero / preset_invalid / provider_invalid /
// depth_scale_invalid / hdr_mode_invalid）。
// backend_invalid 不在此位图（它走 pending_warnings，因为 Native 回退后 ensure_init 不可达）。
// bits == 0 返回空串（调用方只在 g_config_warn != 0 时调，见 §3.13.2 第 2 条）。
std::string warn_to_string(unsigned int bits)
{
    static const BitName kNames[] = {
        { kWarnAppIdZero,      "appid_zero" },
        { kWarnPresetInvalid,  "preset_invalid" },
        { kWarnProviderInvalid, "provider_invalid" },
        { kWarnDepthScaleInvalid, "depth_scale_invalid" },
        { kWarnHdrModeInvalid, "hdr_mode_invalid" },
    };
    return bits_to_string(bits, kNames, sizeof(kNames) / sizeof(kNames[0]), "");
}

// ============================================================================
// §3.10.1 的三个日志闸门（T-5）
// ★ 三者的阈值**各不相同**，不要合并成一个函数 —— 合并会让"某条线的闸门调了、
//   另一条忘了调"这种事故在下一次改动时重现。
// ★ 三种形态的来源：
//   ngx_in / ngx_out  → 计数闸门（周期**故意偏离** SDS §3.10.1 的 1024，理由见下）
//   ngx_core eval 成功 → §3.10.1 表：每 1024 帧
//   ngx_core eval 失败 → §3.10.1 表：每次（前 8 次全打，之后每 256 次一次）
// ★ ngx_in / ngx_out **不再用 1024**：1024 与 FSR2 的抖动相位周期整倍共振。
//   相位周期 phaseCount = 8 × (显示/渲染)²；1920×1080 渲染 + 3840×2160 显示 ⇒ 比值 2
//   ⇒ phaseCount = 32，而 1024 = 32 × 32 ⇒ 每个采样点对 32 取模都相同 ⇒ 采样点永远
//   落在同一相位。实机取证：gen=1024 与 gen=2048 的 jitter 都是 -0.468750,0.043210
//   （反解 mode3 的 px = 0.5 - halton(n,2) 得 n=31）；gen=3072..20480 的 18 条全是
//   0.031250,0.376543（n=30，期间换过实例，帧计数偏移一帧）。
//   代价不是画面错，而是**判据错**：用 grep 'ngx_in jitter' 判断「jitter 还在不在动」
//   会得出「冻结了」的错误结论（AGENTS.md §五.1：观测源必须反映事实源头）。
//   故改用与常见 phaseCount（8/16/24/32/64/128）互质的奇素数周期
//   kNgxJitterSamplePeriod，让采样点沿相位轴铺开；日志量与原来基本持平（1021 ≈ 1024）。
// ============================================================================

// ngx_in / ngx_out 的采样周期：1021（< 1024 的最大素数）。
// 与 8/16/24/32/64/128 全部互质 ⇒ 采样点相对抖动相位不会锁死：第 n 个采样点的相位是
// (n × 1021) mod phaseCount，1021 mod 32 = 29 且 gcd(29,32) = 1 ⇒ 随 n 逐一遍历 32 个相位
// （完整排列周期 lcm(1021,32) = 32672 帧；未实测单局时长，此处只作数量级参考）。
// ★ 改这个数之前先确认它仍是素数，且与本机 phaseCount 互质（见上方注释）。
constexpr std::uint64_t kNgxJitterSamplePeriod = 1021u;

// 前 8 帧全打 + 之后每 kNgxJitterSamplePeriod 帧一次（ngx_in / ngx_out 共用）。
static bool log_gate_win8_jitter(std::uint64_t count)
{
    return count <= 8u || (count % kNgxJitterSamplePeriod) == 0u;
}

// 每 1024 帧一次（ngx_core eval 成功行，§3.10.1）。
// ★ 这里**继续用 1024**，不跟着 ngx_in / ngx_out 改成 kNgxJitterSamplePeriod：
//   eval 成功行打的是 eval_us / eval_fail_total 这类**与抖动相位无关**的量，
//   不存在「采样点与相位锁死」的问题；它也不是判断 jitter 的依据来源。
//   保留 1024 是为了让口径继续与 SDS §3.10.1 对得上，少一处无谓偏离。
static bool log_gate_every1024(std::uint64_t count)
{
    return (count % 1024u) == 0u;
}

// 前 8 次全打，之后每 256 次一次（ngx_core eval 失败行，§3.10.1）。
// ★ 入参用 eval_fail_total（累计失败次数），**不是**帧计数 —— 失败行的密度应当与
//   失败频率相关，而不是与帧数相关；否则一个每 1000 帧失败一次的瞬态问题会永远淹没在
//   每 1024 帧的采样里。SDS 原文「失败行每次（前 8 次全打，之后每 256 次一次）」的
//   "次"指的是 eval 失败次数，这也与 release_all 行的 eval_fail_streak 同源。
static bool log_gate_fail8_every256(std::uint64_t fail_total)
{
    return fail_total <= 8u || (fail_total % 256u) == 0u;
}

// ============================================================================
// §3.11.3 NGX 日志回调（**逐字照抄**，含 200 条硬限流）
// BridgeLogger.h 已提供 write(Level, string_view, string_view)：内部是异步队列
// ⇒ 天然线程安全，满足 defs.h:368-374 "可从任意线程调用"；且不做 printf 族格式化
// （那正是早期 0xC0000409 崩溃的形态，见 §3.11.5）。
// ============================================================================
static void NVSDK_CONV ngx_log_cb(const char *message,
                                  NVSDK_NGX_Logging_Level level,       // 形参名必须保留，函数体要用它
                                  NVSDK_NGX_Feature /*source*/)
{
    // 1) 硬限流（防止 NGX 刷爆日志）：前 200 条全打，之后全丢
    const unsigned n = g_ngx_log_count.fetch_add(1, std::memory_order_relaxed);
    if (n >= 200) return;

    // 2) 级别的映射：NGX 的三档 → blog 的 Level
    //    OFF 不会进回调；ON → Info；VERBOSE → Debug
    const blog::Level lv = (level == NVSDK_NGX_LOGGING_LEVEL_VERBOSE)
                               ? blog::Level::Debug
                               : blog::Level::Info;
    blog::write(lv, blog::cat::upscale, message ? message : "");
}

// ============================================================================
// 路径工具（§3.4.4 / §3.4.5）
// ============================================================================
// module_path() 已迁入 NgxProviderProbe.cpp（ngxprobe::module_path）。

// 本 DLL 所在目录（**不含**尾部分隔符）。
// ★ 必须 GetModuleHandleExW(FROM_ADDRESS)：GetModuleFileNameW(nullptr, …) 取到的是**宿主 exe**
//   （FfxBackend.cpp 里「GetModuleFileNameW(nullptr) 取到宿主 exe」那条注释是同一教训；
//   行号会漂移，按内容定位）。
static std::wstring self_module_dir()
{
    HMODULE self = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&self_module_dir), &self) == FALSE ||
        self == nullptr)
        return std::wstring {};

    const std::wstring full = ngxprobe::module_path(self);
    if (full.empty())
        return std::wstring {};
    const std::size_t slash = full.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring {} : full.substr(0, slash);
}

// 规范化：展开 ".."、去掉尾部分隔符（PathListInfo 里存整洁路径，日志也直接可读）。
static std::wstring normalize_dir(const std::wstring &dir)
{
    if (dir.empty())
        return std::wstring {};
    std::vector<wchar_t> buf(MAX_PATH * 2, L'\0');
    const DWORD n = GetFullPathNameW(dir.c_str(), static_cast<DWORD>(buf.size()), buf.data(), nullptr);
    if (n == 0 || n >= buf.size())
        return dir;
    std::wstring full(buf.data(), buf.data() + n);
    while (full.size() > 3 && (full.back() == L'\\' || full.back() == L'/'))
        full.pop_back();
    return full;
}

// §3.4.5 的判据：**目录内含 nvngx_dlss.dll**，不是"目录存在"（第 1 轮审核 MIN-5）。
// 本机反例：payload\Bridge 存在但不含该 DLL，按"存在"判据会被错误加入 ⇒ available=0。
static bool dir_has_dlss(const std::wstring &dir)
{
    if (dir.empty())
        return false;
    const std::wstring probe = dir + L"\\nvngx_dlss.dll";
    const DWORD attr = GetFileAttributesW(probe.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

// 逐个追加候选目录（含判据 + 去重）。
static void append_feature_dir(const std::wstring &dir)
{
    if (!dir_has_dlss(dir))
        return;
    const std::wstring norm = normalize_dir(dir);
    for (const std::wstring &existing : g_feature_dir_storage)
    {
        if (existing == norm)
            return;
    }
    g_feature_dir_storage.push_back(norm);
}

// 解析 PathListInfo 的目录表（§3.4.5）。
// ★ 必须在打配置快照之前调用：快照第 4 行 featuredirs=%zu first=%s 要反映真实条目数。
// ★ NgxFeatureDirs 非空时原样采用（用户指定优先）；空时按序探测三个候选目录。
static void resolve_feature_dirs()
{
    g_feature_dir_storage.clear();
    g_feature_dir_ptrs.clear();

    if (!g_feature_dirs.empty())
    {
        for (const std::wstring &d : g_feature_dirs)
        {
            if (d.empty())
                continue;
            g_feature_dir_storage.push_back(normalize_dir(d));
        }
    }
    else
    {
        const std::wstring base = self_module_dir();
        if (!base.empty())
        {
            append_feature_dir(base);                                      // 1) 本 DLL 目录本身（本机不含 ⇒ 跳过）
            append_feature_dir(base + L"\\..\\NVIDIA\\DLSS");               // 2) payload 布局（本机含 ✅）
            append_feature_dir(base + L"\\..\\OptiScaler\\Optiscaler");     // 3) OptiScaler 副本（本机含 ✅）
        }
    }

    // ★ 指针数组必须在 storage **定稿之后**建：push_back 会让先前取到的 c_str() 全部失效
    //   （§3.3.4.2 的持有纪律）。Length == 0 时调用方必须传 nullptr（§3.4.5 表最后一行）。
    g_feature_dir_ptrs.reserve(g_feature_dir_storage.size());
    for (const std::wstring &d : g_feature_dir_storage)
        g_feature_dir_ptrs.push_back(d.c_str());
}

// 从 VS_VERSION_INFO 取 FileVersion 的前三段（"310,9,16,0" → "310.9.16"）。
// 实现使用 Win32 版本 API（GetFileVersionInfoSizeW → GetFileVersionInfoW → VerQueryValueW），两处细节：
//   ① 取的是 **VS_FIXEDFILEINFO 的数值四元组**而不是 StringFileInfo 的 FileVersion 字符串 ——
//      这里只要前三段数字，数值四元组不依赖语言/代码页（字符串版要试 0804/0409 两个 key）；
//   ② 用已加载模块的实际路径，而不是"首个特征目录里的文件"（见下面 resolve_dlss_dll_path）。
// 失败返回空串，调用方按"未取到"处理。返回**宽串**：调用点走 log_ngx_error（宽格式串），
// 在这里转窄再转回宽纯属白做两次转换。
static std::wstring file_version_three_segments(const std::wstring &path)
{
    if (path.empty())
        return std::wstring {};

    DWORD handle = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &handle);
    if (size == 0)
        return std::wstring {};

    std::vector<std::uint8_t> buffer(size);
    if (GetFileVersionInfoW(path.c_str(), handle, size, buffer.data()) == FALSE)
        return std::wstring {};

    VS_FIXEDFILEINFO *info = nullptr;
    UINT info_len = 0;
    if (VerQueryValueW(buffer.data(), L"\\", reinterpret_cast<void **>(&info), &info_len) == FALSE ||
        info == nullptr || info_len < sizeof(VS_FIXEDFILEINFO))
        return std::wstring {};
    // 签名不对说明这块资源不是版本资源（防御：VerQueryValueW 已成功时极少见）
    if (info->dwSignature != 0xFEEF04BD)
        return std::wstring {};

    // 四段各 16 位：MS = (MS>>16).(MS&0xFFFF)，LS 同理 ⇒ 前三段取 MS>>16 / MS&0xFFFF / LS>>16。
    wchar_t text[64] {};
    swprintf_s(text, L"%u.%u.%u",
               static_cast<unsigned>(info->dwFileVersionMS >> 16),
               static_cast<unsigned>(info->dwFileVersionMS & 0xFFFFu),
               static_cast<unsigned>(info->dwFileVersionLS >> 16));
    return std::wstring(text);
}

// DLSS 运行时 DLL 的路径：**优先已加载模块的实际路径**，模块未加载才退回特征目录里的文件。
//
// 2026-11-14（为什么不是"首个特征目录里的文件"）：那份文件是**磁盘上的候选**，不等于本进程
//   真正在跑的那一份。OptiScaler 之类的注入器会带自己的 nvngx_dlss.dll 副本、并且可能从
//   与 PathListInfo 首项不同的目录装载 ⇒ 只看特征目录会把"实际生效的 DLSS 版本"报错。
//   GetModuleHandleW 不增加引用计数、不触发加载（模块没加载就返回 nullptr，我们才退回去看文件），
//   故这里没有"为了读版本反而把 DLL 拉起来"的副作用。
// ★ 只在 ensure_init 成功路径上调一次（g_dlss_version_read 锁存），不在每帧路径上。
// ★ 2026-11-14（审查：来源无法区分）：同时回传来源标记，供日志区分
//   loaded（本进程真正装载的那一份）与 file（特征目录里找到的候选文件）。
//   两者可能给出**同一个版本号**，所以只看 dlss= 的数值无法证明取的是哪一条路 ——
//   原提交信息用"另一副本是 310.9.1"当证据，但那不是特征目录，属旁证当结论。
static std::wstring resolve_dlss_dll_path(const wchar_t **source)
{
    if (source != nullptr) *source = L"none";

    const HMODULE loaded = GetModuleHandleW(L"nvngx_dlss.dll");
    if (loaded != nullptr)
    {
        const std::wstring path = ngxprobe::module_path(loaded);
        if (!path.empty())
        {
            if (source != nullptr) *source = L"loaded";
            return path;
        }
    }

    // 退回特征目录里的文件：首个目录（= 传给 NGX 的 PathListInfo 首项），没有就放弃。
    // 只用 GetFileAttributesW 判存在，不做任何装载。
    // ⚠️ 这条路上取到的是"磁盘候选"，可能是玩家的另一份副本，与真正生效的那份未必相同。
    for (const std::wstring &dir : g_feature_dir_storage)
    {
        const std::wstring probe = dir + L"\\nvngx_dlss.dll";
        const DWORD attr = GetFileAttributesW(probe.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0)
        {
            if (source != nullptr) *source = L"file";
            return probe;
        }
    }
    return std::wstring {};
}

// 逐级建目录（先父后子，§3.4.4）。已存在算成功。
static bool ensure_dir_tree(const std::wstring &dir)
{
    const std::wstring path = normalize_dir(dir);
    if (path.empty())
        return false;
    std::wstring cur;
    cur.reserve(path.size());
    for (std::size_t i = 0; i < path.size(); ++i)
    {
        cur.push_back(path[i]);
        const bool at_sep = (path[i] == L'\\' || path[i] == L'/');
        if (!at_sep && i + 1 != path.size())
            continue;
        if (cur.size() <= 3)   // "C:\" 这类根：必然存在
            continue;
        if (CreateDirectoryW(cur.c_str(), nullptr) == FALSE)
        {
            const DWORD err = GetLastError();
            if (err != ERROR_ALREADY_EXISTS)
                return false;
        }
    }
    return true;
}

// %LOCALAPPDATA%（**不用 GetEnvironmentVariableW**：某些启动器会清环境，§3.4.4）。
static std::wstring known_folder_localappdata()
{
    PWSTR raw = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw)) && raw != nullptr)
        out.assign(raw);
    if (raw != nullptr)
        CoTaskMemFree(raw);
    return out;
}

// §3.4.4 的 InApplicationDataPath：
//   首选 <本 DLL 目录>\ngx\；失败 → %LOCALAPPDATA%\GenshinFsrBridge\ngx\；再失败 ⇒ 调用方按 no_appdata 失败。
// ★ 返回值的持有者是**函数内 static**（进程生命周期）：NGX 可能在 Init_Ext 之后继续使用该指针，
//   函数返回后就不能是悬垂的栈对象。
static const std::wstring &resolve_appdata_path()
{
    static std::wstring cached;
    if (!cached.empty())
        return cached;

    const std::wstring base = self_module_dir();
    if (!base.empty())
    {
        std::wstring primary = base + L"\\ngx";
        if (ensure_dir_tree(primary))
        {
            cached = normalize_dir(primary);
            return cached;
        }
    }

    const std::wstring local = known_folder_localappdata();
    if (!local.empty())
    {
        std::wstring fallback = local + L"\\GenshinFsrBridge\\ngx";
        if (ensure_dir_tree(fallback))
        {
            cached = normalize_dir(fallback);
            return cached;
        }
    }

    return cached;   // 空 ⇒ 调用方 fail-open（reason=no_appdata）
}

// ============================================================================
// §3.10.2 配置快照（五行，顺序固定）+ §3.13 的 config_warn 尾行
// ★ 全部用 blog::Level::Error：§3.10.3 的硬约束要求这些判据能在**默认 NgxLogLevel=1** 下取值
//   （与 §3.10.1 把 init/create_feature/release_all/flags 定为 error(1) 是同一条理由）。
// ============================================================================
static void log_config_snapshot()
{
    // 第 1 行：三条前置的字面值（用户裁决：按 SDS 字面串打印）。
    // 到达本函数即证明三条前置成立（唯一调用链：Dx11FsrBridge.cpp 的
    // try_fb_upscale_draw() 内 if (g_config.ffx12 && il2cpp_callsite::active()) 块
    // → ffx::dispatch() 内的 ngx::dispatch 调用点 → 本函数）。
    // 行号会随其它改动漂移，故只写函数名，不写死行号。
    // fb_upscale_mode 的字面值取自 SDS §3.10.2 的固定串。
    log_ngx_error(L"ngx_core preconditions ffx12=1 fb_upscale_mode=2 callsite_active=1");

    // 第 2 行：**按 SDS 原样，不加 backend=**（用户裁决；后端状态行由桥在 blog::init() 后独立打）。
    log_ngx_error(L"ngx_core appid=%llu preset=%d loglevel=%d passthrough=%d",
                  g_app_id, g_render_preset.load(std::memory_order_relaxed), g_log_level, g_passthrough ? 1 : 0);

    // 第 3 行：HDR 取值链。
    // ★ ffx12_hdr 取 ffx::hdr_input()（SDS §3.9A.2 的两个 getter 之一）。
    //   **不能**在本 TU 里 extern 声明或直接读 g_hdr_input：后者位于 FfxBackend.cpp 的匿名
    //   命名空间内（:371），本 TU 根本读不到（照抄即 C2065）。
    //
    // ★★ M2 修复（T-8 审核）：本行的 HDR 字段**必须与 build_create_flags 同源**，
    //   即直接调用 resolve_is_hdr()，而不是打印 g_hdr。
    //   缺陷原状：桥侧 set_hdr() 已零调用点（全仓只有定义处，无任何调用）
    //   ⇒ g_hdr 恒为初始值 true；本行却把它当“HDR 取值”打印
    //   ⇒ 实测出现 hdr_flag=1 / src=ngx_hdr(1) / ffx12_hdr=0 这种自相矛盾的错误证据
    //   （ffx12_hdr=0 明明是 SDR，hdr_flag 却是 1）。这是“制造证据”，比不打印更糟。
    //   （2026-12-05：g_hdr 与 set_hdr 已作为死状态删除；本段保留为缺陷史。）
    //
    // ★★ 2026-12-01（NgxHdr 两态化）：src_kind 现在只有三个值 —— forced-on / forced-off /
    //   invalid-fallback（后者的成因是解析层把 auto/空/无法识别映射成 0，见 set_hdr_mode）。
    //   本行仍与 build_create_flags 同源（同一个 resolve_is_hdr）；color_fmt 仍打印，它
    //   只是**当前输入纹理格式**的如实反映，不再参与 HDR 判定。
    //   紧随其后的 hdr_mode 行给出「原始串 / 生效值 / 是否非法」，与位图 hdr_mode_invalid 互为佐证。
    //
    // ★ 本函数由 ensure_init() 第 0 步调用，此时 g_inst.key_valid 仍为 false、
    //   g_inst.color_fmt 仍是初值 DXGI_FORMAT_UNKNOWN(0) —— 这是**正常且应如实体现**的。
    //   真正的决策取证行是 build_create_flags 里的 ngx_hdr_decision
    //   （M1 修好后在默认 NgxLogLevel=1 下可见）。
    //
    // ★ 字段名不得删改：§7.1-8 的 grep 判据依赖 hdr_flag= / src=ngx_hdr( / ffx12_hdr=。
    //   src_ngx_hdr(%d) 里的数字现在就是同一个 is_hdr（旧字段名的语义被修正为“实际决策”）。
    {
        // color_fmt：key_valid 为假时它必然是 UNKNOWN，显式取出来而不是硬写常量，
        // 这样万一将来快照点后移，也不会静默打印过期值。
        const DXGI_FORMAT snap_fmt = g_inst.key_valid ? g_inst.color_fmt
                                                      : DXGI_FORMAT_UNKNOWN;
        const char *snap_src = "?";
        const bool snap_hdr = resolve_is_hdr(&snap_src);
        log_ngx_error(L"ngx_core hdr_flag=%d src=ngx_hdr(%d) ffx12_hdr=%d src_kind=%hs color_fmt=%d",
                      snap_hdr ? 1 : 0, snap_hdr ? 1 : 0, ffx::hdr_input() ? 1 : 0,
                      snap_src, static_cast<int>(snap_fmt));
        // 2026-12-01（NgxHdr 两态化）：非法值的三件证据一起打 —— 原始串（用户到底写了什么）、
        //   生效值（实际用了什么）、invalid 位（输入是否被拒）。缺任一件，用户看到的行为与
        //   「显式写 0」完全一样，分不出「输入被拒」与「输入正常」。
        log_ngx_error(L"ngx_core hdr_mode raw=%s effective=%d invalid=%d",
                      g_hdr_raw.empty() ? L"(none)" : g_hdr_raw.c_str(),
                      g_hdr_mode, (g_config_warn & kWarnHdrModeInvalid) ? 1 : 0);
    }

    // 第 4 行：PathListInfo 的条目数与首项（%s 在 _vsnwprintf_s 里是**宽**串）。
    log_ngx_error(L"ngx_core featuredirs=%zu first=%s",
                  g_feature_dir_storage.size(),
                  g_feature_dir_storage.empty() ? L"(none)" : g_feature_dir_storage.front().c_str());

    // 第 5 行：FrameTimeDelta、reactive 与 depth_scale（%.6g 输出生效值，供调参正向取证）。
    log_ngx_error(L"ngx_core dt_flag=%d reactive=%d depth_scale=%.6g",
                  g_dt_enabled ? 1 : 0, g_use_reactive.load(std::memory_order_relaxed) ? 1 : 0,
                  static_cast<double>(g_depth_scale));

    // 2026-11-10（B154）：provider 来源（NgxProvider）。与成功时的 "provider resolved=" 分开命名：
    //   这一行说"配置要什么"，那一行说"实际用了谁" —— 两行一起才能区分"配置没生效"与"来源没找到"。
    log_ngx_error(L"ngx_core provider_mode=%hs", ngx_provider_pick::mode_name(g_provider_mode));

    // §3.13 末：非法值位图（只在非零时打；warn_to_string 返回窄串 ⇒ %hs）。
    if (g_config_warn != 0)
        log_ngx_error(L"ngx_core config_warn bits=%hs", warn_to_string(g_config_warn).c_str());
}

// ============================================================================
// §3.4.3A provider 解析（2026-12-07 迁入 NgxProviderProbe.cpp）
// 保留 provider_stage_reason 于本 TU（复用 ngx_provider_pick::RegistryStage 单一来源）。
// ============================================================================
const wchar_t *provider_stage_reason(ngx_provider_pick::RegistryStage stage)
{
    switch (stage)
    {
    case ngx_provider_pick::RegistryStage::NoRegistry:   return L"no_registry";
    case ngx_provider_pick::RegistryStage::LoadFailed:   return L"load_failed";
    case ngx_provider_pick::RegistryStage::MissingEntry: return L"missing_entry";
    default:                                             return L"unknown";
    }
}

// ============================================================================
// §3.4.2 每条失败路径的统一收尾
//   ① 打 init ok=0 available=0 rc=0x%X reason=<why>（§3.10.1 的 ngx_core 形态）
//   ② 置 g_release_all —— §4.2 矩阵里 ensure_init 的 8 条失败（第 1-8 行）全是**确定性**的
//      （注册表/装载/入口/目录/目录创建/Init_Ext/取参数/可用性），重试不会好，让原生接手（§4.3）
//      ★ 退避窗口不再由本函数设置（2026-12-04）：g_release_all 置位后 should_release_all() 恒真，
//        下一次 dispatch 在第 2b 步就早退，窗口永远读不到。**不设 g_inited** 的语义不变。
// ★ 2026-11-10（B154）：只有 external provider 走**软失败** soft_fail_init()（不置 g_release_all、
//   可重试 12 次）；其余失败路径的语义不变 —— 「provider 尚未就绪」（软）≠「provider 根本不存在」（硬）。
// ============================================================================
static bool fail_init(const wchar_t *reason, unsigned rc)
{
    log_ngx_error(L"ngx_core init ok=0 available=0 rc=0x%X reason=%s", rc, reason);
    g_release_all.store(true, std::memory_order_relaxed);
    return false;
}

// ============================================================================
// §3.4.2A 软失败（2026-11-10 增，B154）
//   外部 provider（OptiScaler）何时被加载**不由桥决定**：桥可能先于它初始化，
//   也可能这一帧它还没装钩子。一次判死（fail_init 置不可逆的 g_release_all）会把
//   "先初始化"变成永久失效 —— 那是把加载顺序当成能力判定。
//   所以 external 走这里的**可重试**收尾：只做 5 秒退避、不置 g_release_all，最多
//   kSoftInitRetries 次；用尽后才按确定性失败收尾（reason=provider_missing）。
// ★ 计数器是普通 unsigned（与 g_init_retry_after_us 同形态纪律：只在
//   ffx::dispatch() 持 g_mutex 的调用栈内访问）；shutdown_all **不清**它 ——
//   清掉会让换设备时把窗口计数重置，等于允许无限重试。
// ============================================================================
constexpr unsigned kSoftInitRetries = 12;   // 12 × 5 s ≈ 60 s 窗口
unsigned g_init_soft_attempts = 0;

static bool soft_fail_init(const std::wstring &detail)
{
    ++g_init_soft_attempts;
    const bool exhausted = (g_init_soft_attempts >= kSoftInitRetries);
    // retry 字段写进行内：读日志的人不必自己算"还剩几次"（AGENTS.md §五.6 日志口径自洽）
    log_ngx_error(L"ngx_core init soft_fail attempt=%u/%u reason=provider_missing detail=%s retry=%d",
                  g_init_soft_attempts, kSoftInitRetries, detail.c_str(), exhausted ? 0 : 1);
    if (exhausted)
        return fail_init(L"provider_missing", 0);
    g_init_retry_after_us = qpc_us() + 5000000ull;
    return false;
}

// ============================================================================
// §3.4 ensure_init()：十一步，**顺序写死，不得调整**（§3.4.2）
// 唯一调用点：ngx::dispatch() 内部、GetDevice 之后（§3.4.1）。**没有公开 init()**。
// 幂等；只在首次成功时 AddRef 存 g_device；失败路径不设 g_inited。
// ============================================================================
// 2026-11-13：第 10b 步要用到独立的查询参数对象，而它的定义在
//   "§3.8.1 辅助函数"段（本函数之后）—— 直接调即 C3861（本项目已因"定义在后"烧过两次）。
//   这里只放声明；理由写在此处，免得下一个人把它当成可以随意挪动的顺序。
static bool ensure_query_params(const char **why);
// ============================================================================
// §3.4.0 SEH 守卫（2026-11-17，2026-11-18 补 get_caps / destroy）
//
// 【为什么需要】本后端要调六个**第三方函数指针**（GPU 厂商 DLL 里的实现）：
//   g_init_ext / g_release / g_create / g_eval / g_get_caps / g_destroy。
//   这些实现不在本进程控制之下 —— 版本不匹配、模块被提前卸载、驱动层 vtable
//   未就绪，任何一种都可能在调用点触发 ACCESS_VIOLATION。桥是注入型 DLL：
//   **一次 AV 就是整个游戏进程被带走**，而不是 fail-open。
//
// 【此前状态】本文件 `__try` 出现次数为 0（2026-11-17 复核）。也就是说上面
//   这些调用点一旦 Fault，症状是「游戏直接消失、日志 0 字节」—— 没有可归因的
//   现场。这与本项目其它钩子点「__try 一律 fail-open」的纪律不一致。
//   ★ 2026-11-18：当时只覆盖了 4 个（init/release/create/eval），g_get_caps 与
//     g_destroy 的 3 处调用仍是裸调用；本次补齐，故本段统一写成「这些调用点」。
//
// 【做法】为每个调用点包一层 `__declspec(noinline)` 的**独立**函数，`__try`
//   只放在 wrapper 内部：
//     · 必须 noinline：MSVC 不允许在含 C++ 对象（std::wstring / ComPtr 等）
//       需要展开的函数里混用 SEH（C2712）。把 SEH 隔离到只含 POD 的 wrapper
//       里，调用方可以照常持对象。
//     · wrapper 只接受/返回 POD，**不持任何 C++ 对象**。
//     · 接住异常后返回失败 + 写出异常码，由调用方走既有失败路径
//       （fail_init / eval 失败计数 / handle 置空），**不改变正常路径语义**。
//
// 【crash 码出参的初始化约定】（2026-11-18 补，两套写法并存的原因）
//   · 既有 4 个 wrapper（init_ext / release / create / eval）**不清零**，由调用方
//     在自己的局部量声明处清零（见各调用点的 "unsigned long xxx_crash = 0;"）。
//   · 2026-11-18 新增的 get_caps / destroy 两个 wrapper **额外在入口先清零**。
//   ⇒ 为什么允许并存：四个旧 wrapper 的调用点都已经显式清零，改动它们属于无收益的
//     扰动（§一.3 一次改动只做一件事）；而清零的收益是"调用方忘了初始化时不会把栈上
//     垃圾值误读成崩溃"（方向相反的假警报）。新 wrapper 直接把这个保护内建，
//     旧 wrapper 保持原状。
//   ⇒ **写新调用点时的规则**：无论用哪个 wrapper，局部量都按本文件的既有形态
//     "unsigned long xxx_crash = 0;" 声明。对新增的两个 wrapper 这是冗余保险，
//     对既有的四个则是**必需**。不要因为"wrapper 里清了"就省掉声明处的清零。
//
// 【边界】这层只负责「不让进程死」，不负责「让失败被修复」。
//
// 【异常码去哪了】（2026-11-17 补：此前四个码只写不读，本条注释却在声称"会进日志"）
//   每个调用点各持一个**局部** crash 码，按性质分别在下列位置被消费 ——
//     · init      → reason=init_crash 的 init ok=0 行（rc= 字段就是异常码）
//     · create    → create_feature 的 reason=create_crash 行（失败分支，非热路径，不闸门）
//     · eval      → "ngx_core eval crash" 行（**每帧路径 ⇒ 走 log_ngx_error_throttled 槽
//                   EvalCrash**，前 8 条必打、之后每 1024 条一条）
//     · release   → 释放路径上"进程没死就继续"是既定语义，故只在真接住异常时打一条
//                   release_crash 行（释放本身不在每帧路径上）；rc 不入失败计数 ——
//                   那个计数（eval_fail_streak）的语义是"eval 连续失败"，混入释放失败会让
//                   连续 3 次放手的判据提前触发。
//     · get_caps① → reason=get_caps_crash 的 init ok=0 行（2026-11-18 补，ensure_init 第 7 步）
//     · get_caps② → 两条：① 数值直接进 "ngx_core get_caps_crash where=query_params ex=0x%08X"
//                   行（每进程至多一条，紧随其后就置粘滞位）；
//                   ② g_query_params_fail = "get_caps_crash"，经 ensure_query_params 的
//                   粘滞分支交回调用方，由第 10b 步的 pq_query_params ok=0 reason=%hs 行打印
//                   （2026-11-18 补，数值那一条按审核 MINOR-1 补；走既有回退路径，
//                   选档回退比例表，不降级可用性）
//     · destroy   → release_crash 行 where=destroy_query_params（2026-11-18 补；释放失败
//                   照样清指针 —— "进程没死就继续"的既定语义）
//   ⇒ 判据：**没有读取点的异常码一律不留**。写进全局再没人看，比不记更糟 ——
//     它让下一个人以为现场有归因能力。
// ============================================================================

// 必须 noinline 且不含需要 C++ 展开的对象（MSVC C2712）。
__declspec(noinline) static NVSDK_NGX_Result guarded_init_ext(unsigned long long app_id, const wchar_t *appdata,
                                                             ID3D11Device *dev, NVSDK_NGX_Version sdk_version,
                                                             const NVSDK_NGX_FeatureCommonInfo *common_info,
                                                             unsigned long *crash_code)
{
    const auto fn = ngxprobe::entries().init_ext;
    if (fn == nullptr)
    {
        *crash_code = 0;
        return NVSDK_NGX_Result_Fail;
    }
    __try
    {
        return fn(app_id, appdata, dev, sdk_version, common_info);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *crash_code = static_cast<unsigned long>(GetExceptionCode());
        return NVSDK_NGX_Result_Fail;
    }
}

// Release 的返回值本来就被调用方丢弃（handle 已失效时 NGX 返回失败，不影响后续），
// 这里只关心「有没有把进程炸掉」。
__declspec(noinline) static bool guarded_release(ngxprobe::PFN_NGX_ReleaseFeature release,
                                                 NVSDK_NGX_Handle *feature,
                                                 unsigned long *crash_code)
{
    __try
    {
        if (release != nullptr && feature != nullptr)
            (void)release(feature);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *crash_code = static_cast<unsigned long>(GetExceptionCode());
        return false;
    }
}

// 2026-12-06（M-4b）：收拢四处完全同构的 feature SEH 释放 + 异常日志 + 置空逻辑。
//   不入 eval_fail_streak：释放异常不能与 eval 连续失败混用口径（§五.6）。
static void release_feature_guarded(NVSDK_NGX_Handle *&feature, const wchar_t *where)
{
    if (feature == nullptr)
        return;
    const auto release_fn = ngxprobe::entries().release;
    if (release_fn != nullptr)
    {
        unsigned long release_crash = 0;
        (void)guarded_release(release_fn, feature, &release_crash);
        if (release_crash != 0)
            log_ngx_error(L"ngx_core release_crash where=%s ex=0x%08X",
                          where ? where : L"unknown", static_cast<unsigned>(release_crash));
    }
    feature = nullptr;
}

__declspec(noinline) static NVSDK_NGX_Result guarded_create(ID3D11DeviceContext *ctx, NVSDK_NGX_Feature feature_id,
                                                            NVSDK_NGX_Parameter *params,
                                                            NVSDK_NGX_Handle **out_handle, unsigned long *crash_code)
{
    const auto fn = ngxprobe::entries().create;
    if (fn == nullptr)
    {
        *crash_code = 0;
        return NVSDK_NGX_Result_Fail;
    }
    __try
    {
        return fn(ctx, feature_id, params, out_handle);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *crash_code = static_cast<unsigned long>(GetExceptionCode());
        return NVSDK_NGX_Result_Fail;
    }
}

__declspec(noinline) static NVSDK_NGX_Result guarded_eval(ID3D11DeviceContext *ctx, NVSDK_NGX_Handle *feature,
                                                          NVSDK_NGX_Parameter *params,
                                                          PFN_NVSDK_NGX_ProgressCallback progress,
                                                          unsigned long *crash_code)
{
    const auto fn = ngxprobe::entries().eval;
    if (fn == nullptr)
    {
        *crash_code = 0;
        return NVSDK_NGX_Result_Fail;
    }
    __try
    {
        return fn(ctx, feature, params, progress);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *crash_code = static_cast<unsigned long>(GetExceptionCode());
        return NVSDK_NGX_Result_Fail;
    }
}

// 2026-11-18：GetCapabilityParameters 的 SEH 守卫（此前是裸调用）。
//   证据：厂商 DLL 是第三方实现（本文件 §3.4.3A：注册表的 _nvngx.dll 或 OptiScaler 一类
//   外部实现，都不在本进程控制之下），AV 会带走整进程；而发布构建**无 /EHsc**
//   （Dx11FsrBridge/CMakeLists.txt 的 target_compile_options 只在 Debug 加 /EHsc），
//   异常不会被任何人接住 —— 症状是"游戏直接消失、日志 0 字节"。
//
// ★ 为什么**判空放在 wrapper 内**（而不是留给两个调用点各自判）：
//   ① 两个调用点对"入口非空"的保证强度**不同**：ensure_init 第 7 步依赖的是
//      bind_entries_from 的不变式"十项全有或全清"（见该函数头注释），它自己**不**判空；
//      而 ensure_query_params 有一处更早的显式判空（"no_entry" 分支）。后者保留 ——
//      那条分支给出的原因比"no_params"精确，删掉会让日志退化。
//      所以 wrapper 内的判空不是替代它们，而是**兜住那条只有一层保证的路径**：
//      即使日后 bind_entries_from 的"全清"不变式被改坏，这里也只会返回失败，
//      不会拿空指针进 __try。
//   ② 更重要的是**异常码的语义**：入口为空根本不是"厂商实现崩了"，它是一种**确定的**
//      能力缺失。若让它拿空指针进 __try，crash_code 会变成 0xC0000005，于是日志把它
//      报成"厂商 DLL AV" —— 那是**错误归因**，会把排查引到驱动上去。
//      故空入口在这里直接返回 NVSDK_NGX_Result_Fail 且 crash_code 保持 0，
//      由既有失败分支（no_params / 粘滞 no_params）接手。
//      ★ 这里是一次**行为改善**，不是"与改动前逐字一致"（2026-11-18 审核 MINOR-2 更正）：
//        改动前入口为空时是**裸调用空指针 ⇒ AV ⇒ 进程直接消失、日志 0 字节**，
//        根本不存在任何 no_params 行；现在它变成一条可归因的失败日志。
//        逐字未变的只有**正常路径**（入口非空、厂商实现不抛异常那一条）。
// ★ crash_code **无条件先置 0**：调用方的局部量若忘记初始化，读到栈上垃圾值就会把
//   "成功"误判成"崩溃"（方向相反的假警报）。统一在这里清零，调用方只需判 != 0。
__declspec(noinline) static NVSDK_NGX_Result guarded_get_caps(NVSDK_NGX_Parameter **out_params,
                                                             unsigned long *crash_code)
{
    *crash_code = 0;
    const auto fn = ngxprobe::entries().get_caps;
    if (fn == nullptr)
        return NVSDK_NGX_Result_Fail;
    __try
    {
        return fn(out_params);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *crash_code = static_cast<unsigned long>(GetExceptionCode());
        return NVSDK_NGX_Result_Fail;
    }
}

// 2026-11-29（#11）：GetFeatureRequirements 的 SEH 守卫（此前该入口**一次都没被调用过**）。
//   证据（M0 探针，产物 probe/ngx_feature_req/）：真 NGX 的该入口在**未初始化**状态下就会被调用，
//   且 ApplicationDataPath 传 nullptr 时**直接 AV（ex=0xC0000005）**；而发布构建无 /EHsc
//   （Dx11FsrBridge/CMakeLists.txt 的 target_compile_options 只在 Debug 加 /EHsc），
//   异常不会被任何人接住 ⇒ "游戏直接消失、日志 0 字节"。故与 guarded_init_ext / guarded_get_caps 同形。
//
// ★ 为什么 noinline 且体内**恰好一次**函数指针调用、**不含** C++ 展开对象：MSVC C2712
//   （__try 与需要析构的对象不能同帧）。出参 req 由调用方持有，本函数只透传指针。
// ★ crash_code **无条件先置 0**：与 guarded_get_caps 同一教训 —— 调用方局部量若忘记初始化，
//   读到栈上垃圾值就会把"成功"误判成"崩溃"（方向相反的假警报）。
// ★ 判空放在 wrapper 内、且**不进 __try**：入口为空是"确定的能力缺失"，不是"厂商实现崩了"；
//   若拿空指针进 __try，crash_code 会变成 0xC0000005，日志就把它报成"厂商 DLL AV"——错误归因。
//   ★ 这条保护是**防御性**的：调用点所在的 ensure_init 位于 bind_entries_from 之后，
//     而该函数的不变式是"十项全有或全清"（见其函数头注释），正常路径上 g_req 必非空。
//   ★ 注意 crash_code 用**独立局部量**接，异常码必须由调用点打印（与 §3.4.0 的"每个码都要有读取点"一致）。
__declspec(noinline) static NVSDK_NGX_Result guarded_get_req(IDXGIAdapter *adapter,
                                                             const NVSDK_NGX_FeatureDiscoveryInfo *info,
                                                             NVSDK_NGX_FeatureRequirement *req,
                                                             unsigned long *crash_code)
{
    *crash_code = 0;
    const auto fn = ngxprobe::entries().req;
    if (fn == nullptr)
        return NVSDK_NGX_Result_Fail;
    __try
    {
        return fn(adapter, info, req);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *crash_code = static_cast<unsigned long>(GetExceptionCode());
        return NVSDK_NGX_Result_Fail;
    }
}

// 2026-11-18：DestroyParameters 的 SEH 守卫（此前是裸调用，见 release_query_params）。
//   与 guarded_release 同形：返回值本来就被调用方丢弃，这里只关心"有没有把进程炸掉"。
// ★ 判空后返回 true：g_destroy / params 任一为空即**无事可做**，不是失败 ——
//   与 guarded_release 的语义保持一致（它也对空句柄返回 true），否则调用方会把
//   "本来就不需要释放"当成一次异常去记日志。
__declspec(noinline) static bool guarded_destroy(NVSDK_NGX_Parameter *params, unsigned long *crash_code)
{
    *crash_code = 0;
    const auto fn = ngxprobe::entries().destroy;
    if (fn == nullptr || params == nullptr)
        return true;
    __try
    {
        (void)fn(params);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *crash_code = static_cast<unsigned long>(GetExceptionCode());
        return false;
    }
}

// ============================================================================
// 2026-12-04（阶段 5a）：ensure_init 的 764 行拆成 6 个顶层函数 + 6 个叶子 helper。
//   为什么拆：原函数 764 行 / 12 个 return，任何一个失败都只能靠日志行反推走到哪一步；
//   拆分后每段一个名字、一个出口语义，冷启动 golden 日志可逐段对账（SDS_STAGE5A §2）。
//   ★ 拆分**不改行为**：控制流、条件表达式、求值顺序、Sleep 参数、key 比对全部逐行照搬；
//     各段之间的「是否继续」仍由 wrapper 里原文的同一个条件决定，不许拿返回值/obs 当跳过依据。
//   定义顺序写死（SDS §2.0）：FeatureReqObservation → InitContext → 6 个叶子 helper → F1..F6 → wrapper。
// ============================================================================

// 第 5b 步的观测结果（13 个字段）。只做打包：字段类型 / 初值 / 写入条件 / 写入顺序与拆分前的
//   13 行局部量声明逐字一致（原文 2332–2344）。
// ★ 初值必须写成**默认成员初始化器**（NSDMI），**禁止**改成 `FeatureReqObservation obs {};` 这种
//   聚合零初始化：那样会把 3 个 std::string 变空串、why 变 nullptr（%hs 打 (null)）、
//   supported/proxy 变 0 ——「不可判定 / 不知道」两个语义会静默消失，日志与判据同时变形。
// ★ raw_str 必须是**定长数组** char[16] {}：它的 sizeof 被下面两次 snprintf 使用，改类型即越界或语义变。
// ★ why 只写不读：唯一读取点是 F3 末尾那条日志（%hs）。helper 不得据它跳过任何代码。
struct FeatureReqObservation
{
    int         ok        = 0;
    unsigned    rc        = 0;
    unsigned    ex        = 0;
    const char *why       = "adapter_unavailable";   // 窄串，日志用 %hs；初值即适配器失败分支的取值，其余分支都会覆盖它
    int         supported = -1;          // -1 = ok==0 ⇒ 不可判定（**不是**"不支持"）
    unsigned    raw       = 0;
    char        raw_str[16] {};          // "n/a" 或 "0x%X" 的**字符串**形态（M2-1，见下方打印处）
    std::string flags_str = "-";         // 逗号拼接（§5-g）；未知位按位或后只打一个 other=0x%X
    unsigned    min_arch  = 0;
    std::string min_os_str = "-";        // 有界拷贝 + 可打印性检查（§5-g 的 min_os 处理）
    unsigned    min_os_len = 0;          // strnlen(源,255)：与显示长度分离 ⇒ 截断可辨（MINOR-5）
    std::string pci_str   = "none";      // 取不到时打 none，**不打 0000:0000**（§5-b）
    int         proxy     = -1;          // 1=非 _nvngx.dll、0=是、-1=取不到（§5-g / M2-3）
};

// 拆分后跨越多个顶层函数的**唯一**状态载体：wrapper 在栈上持有，各段只收引用。
// ★ 为什么不用全局变量：原文这些量全是 ensure_init 的栈局部量，生命周期 = 一次调用；
//   改成全局会让「每次重新初始化」变成「沿用上一轮的值」（失败重试 / 设备重建都会读到旧值）。
// ★ 字段顺序无关语义（每个都有 NSDMI 或由 F1/F2/F5 显式赋值）；dev 由 wrapper 最先写入。
struct InitContext
{
    ID3D11Device *dev = nullptr;             // wrapper 写入（原文的入参 dev）
    ngxprobe::ProviderHit hit;               // F2 填充（原文是局部量，靠 ProviderHit 自己的 NSDMI）
    NVSDK_NGX_FeatureCommonInfo fc {};       // F2 填充（第 4 步；F3 取 &ctx.fc，F5 传 &ctx.fc）
    // ★ 只能是**指针**（2026-12-04 代码审核指出：值成员会把路径复制进 ctx，而 ctx 是栈局部量）：
    //   绑的是它函数内的 **static**（1483，进程级生命周期；1479–1480 的注释就是这条不变式）。
    //   改成值成员 = 把路径复制进 ctx，而 ctx 是 ensure_init 的栈局部量 ⇒ 交给 NGX 的 `c_str()`
    //   在 ensure_init 返回之后悬垂（NGX 可能在 Init_Ext 之后继续使用该路径）。
    const std::wstring *appdata = nullptr;   // F2 填入那个 static 的地址（第 5 步）；F3/F5 解引用
    unsigned long long init_t0 = 0;          // F1 产出（首初始化计时起点），F6 读
    unsigned sleep_ms = 0;                   // F5 产出（settle_wait_ms；0 = 不 Sleep），F6 读
    FeatureReqObservation obs;               // F3 填充（靠上面的 NSDMI），F4/F5 读
};

// F1 的两个出口：Backoff = 5 秒退避窗口内，直接放弃；Proceed = 继续第 0 步之后的各步。
// ★ 没有 AlreadyInited：`g_inited` 短路是 wrapper 的第一句（原文 2104–2105），F1 根本不会被调到。
enum class PreludeResult { Backoff, Proceed };

// ============================================================================
// 6 个叶子 helper（SDS §2.4）：只把原文的**叶子赋值块**搬过来，不参与任何判定。
//   ★ 判据（SDS V4④）：helper 的 return 只结束自己，F3 不得用它的返回值/obs.why 决定是否跳过后续段；
//     因此入口判空 / adapter / requirements 的**控制流骨架仍留在 F3**，只有纯赋值叶子在这里。
// ============================================================================

// ②-b 的叶子：PCI id 从物理 adapter 取（原文 2380–2391）。控制流仍留在 F3 的 else 分支里。
// ★ 实参用 adapter.Get()：原文对 ComPtr 写的是 `adapter->GetDesc`，传裸指针后的
//   `adapter->GetDesc` 是同一次调用、同一个指针（不改语义）。
static void observe_pci(FeatureReqObservation &obs, IDXGIAdapter *adapter)
{
    // pci= 的取值点就在这里：厂商实现自己也会去 GetDesc，日志里同一份事实
    // 用同一来源（DXGI_ADAPTER_DESC），可与"用户报的显卡型号"直接对表。
    DXGI_ADAPTER_DESC desc {};
    if (SUCCEEDED(adapter->GetDesc(&desc)))
    {
        char tmp[32] {};
        std::snprintf(tmp, sizeof(tmp), "%04X:%04X",
                      static_cast<unsigned>(desc.VendorId),
                      static_cast<unsigned>(desc.DeviceId));
        obs.pci_str = tmp;
    }
    // GetDesc 失败 ⇒ pci 保持初值 none（**不写 0000:0000**：那是一个看起来像真值的假事实）
}

// ④ 成功支的标量叶子（原文 2424–2432）。
// ★ 写入顺序不动：raw 必须**先**落 obs，supported 才是由它派生的。
static void observe_success_scalars(FeatureReqObservation &obs, const NVSDK_NGX_FeatureRequirement &req)
{
    obs.ok  = 1;
    obs.why = "ok";
    obs.raw       = static_cast<unsigned>(req.FeatureSupported);
    obs.min_arch  = static_cast<unsigned>(req.MinHWArchitecture);

    // ---- supported：由 raw 派生（M3-1 的交叉一致性由这三行结构保证）----
    //   0 = 支持 ⇒ 1；非 0 = 不支持 ⇒ 0。`ok==0` 那一支的 -1 在下方专门给，
    //   **不能**在这里用一个"else -1"顺手带过 —— 那会把"没答上来"混进"支持/不支持"。
    obs.supported = (obs.raw == 0) ? 1 : 0;
}

// ④a flags 拼接（原文 2434–2473，35 代码行）。控制流（raw==0 的早分叉）本来就是原文自带的。
static void observe_flags(FeatureReqObservation &obs)
{
    // ---- flags：raw 是位域（NVSDK_NGX_Feature_Support_Result）----
    //   Supported(0) / CheckNotPresent(1) / DriverVersionUnsupported(2) /
    //   AdapterUnsupported(4) / OSVersionBelowMinimumSupported(8) / NotImplemented(16)。
    //   已知位给名字，**全部未知位按位或后只打一个** other=0x%X（不逐位重复输出）。
    //   ★ 驱动版本维度（raw==2）本批**不拒绝**，只为后人留样本（§16-M4-1）。
    if (obs.raw == 0)
    {
        obs.flags_str = "-";
    }
    else
    {
        struct ReqBit { unsigned bit; const char *name; };
        const ReqBit bits[] = {
            { NVSDK_NGX_FeatureSupportResult_CheckNotPresent,                "check_not_present" },
            { NVSDK_NGX_FeatureSupportResult_DriverVersionUnsupported,      "driver_ver" },
            { NVSDK_NGX_FeatureSupportResult_AdapterUnsupported,            "adapter" },
            { NVSDK_NGX_FeatureSupportResult_OSVersionBelowMinimumSupported,"os_below_min" },
            { NVSDK_NGX_FeatureSupportResult_NotImplemented,                "not_impl" },
        };
        unsigned known = 0;
        obs.flags_str.clear();
        for (const ReqBit &b : bits)
        {
            known |= b.bit;
            if ((obs.raw & b.bit) == 0)
                continue;
            if (!obs.flags_str.empty())
                obs.flags_str += ",";
            obs.flags_str += b.name;
        }
        const unsigned rest = obs.raw & ~known;
        if (rest != 0)
        {
            char tail[32] {};
            std::snprintf(tail, sizeof(tail), "other=0x%X", rest);
            if (!obs.flags_str.empty())
                obs.flags_str += ",";
            obs.flags_str += tail;
        }
    }
}

// ④b min_os 派生（原文 2475–2543，39 代码行）。实参就是 req.MinOSVersion。
// ★ 判定条件与界内证明见函数内原注释（审核 r1 MAJOR 的结论），本批只搬不改。
static void observe_min_os(FeatureReqObservation &obs, const char *min_os_src)
{
    // ---- min_os：有界拷贝 + 可打印性检查（§5-g「min_os 处理」/ MINOR-4②、MINOR-5）----
    //   MinOSVersion 是 `char[255]`，**不保证** NUL 结尾（失败/截断都见过）⇒
    //     ① min_os_len 用 strnlen(源,255)：它报的是"源里的真实长度"，
    //        与显示长度分离 ⇒ 被截断时可辨（MINOR-5：memchr 判不了截断）；
    //     ② 拷贝到 char[65] 并**每一位**校验 0x20..0x7E：控制字符 / 非 ASCII 本来就等价于
    //        "这串不是可读的版本号"，照抄进日志只会让现场多一行没法引用的乱码；
    //     ③ 任一位不合法或 64 字节内没有 NUL ⇒ 改打 min_os=0x + 前 8 字节 hex，
    //        既有界、又保留了"里面到底是什么"的线索。
    //   ★ 空串 ⇒ `-`（M2-2）：已支持的 feature 很可能返回空 MinOSVersion，
    //     打一个空字段会让日志形态断言误红。
    obs.min_os_len = static_cast<unsigned>(strnlen(min_os_src, 255));
    if (obs.min_os_len == 0)
    {
        obs.min_os_str = "-";
    }
    else
    {
        const unsigned n = (obs.min_os_len < 64) ? obs.min_os_len : 64;
        bool printable = true;
        for (unsigned i = 0; i < n; ++i)
        {
            const unsigned char c = static_cast<unsigned char>(min_os_src[i]);
            if (c < 0x20 || c > 0x7E)
            {
                printable = false;
                break;
            }
        }
        // ★★ 2026-11-29（审核 r1 MAJOR）：判定条件只有 `min_os_len <= 64`，**不要**再
        //   加 `|| req.MinOSVersion[n] == '\0'`（上一版正是这么写的，条件写反了）。
        //   ① 语义：`min_os_len = strnlen(源,255)` 就是"首个 NUL 的下标"（255 = 255 字节内无 NUL）
        //      ⇒ `min_os_len <= 64` **当且仅当** NUL 的下标 ≤ 64，也就是"连同终止符
        //      正好放得进 char[65]、一个字节都不用丢"。
        //      而 `min_os_len > 64` 恰恰是"会被截断"的那一侧 —— 上一版把它放进了
        //      "当正常版本串拷贝"的分支，等于把超长脏串静默截成 64 字符、当正常版本号
        //      打印出来，让"形如 ^\d+\.\d+"的形态断言**假绿**（§三 #21：旁证成立≠内容正确）。
        //   ② 安全：`min_os_len <= 64` 成立时 `n == min_os_len`，`dst[n]` 落在 char[65]
        //      的最后一格；不成立时 `n == 64`。两种情形 `memcpy(dst, 源, n)` 都界内。
        //      上一版那个下标读取 `req.MinOSVersion[n]` 在 `n == 64` 时读的是源的第 65 字节，
        //      虽然仍界内（源是 char[255]），但它**不能**证明"有 NUL"（只证明第 65 字节是 0），
        //      是一次既多余又误导的读取 —— 已删。
        //   ③ 于是"看见 hex 形态"严格等价于"这串不是一个 ≤64 字节的可读版本号"。
        if (printable && obs.min_os_len <= 64)
        {
            char dst[65] {};
            memcpy(dst, min_os_src, n);
            dst[n] = '\0';
            obs.min_os_str = dst;
        }
        else
        {
            // ★ 2026-11-29（审核 r1 追加）：上界必须是 `i < min_os_len`，**不能**只写 `i < 8`。
            //   源是 char[255]、`req {}` 已零初始化 ⇒ 只写 `i < 8` 也**界内**，但当
            //   `min_os_len < 8`（如一个 6 字节的脏串）时，第 7、8 字节是**零填充**、
            //   **不是这串的内容**；把它打进日志等于凭空多出两个不存在的字节，
            //   读者会据此以为这串有 8 字节（§二.2「日志不许撒谎」）。
            //   故按**真实长度**取：`i < 8 && i < min_os_len`。
            char hex[32] {};
            int used = std::snprintf(hex, sizeof(hex), "0x");
            for (unsigned i = 0; i < 8 && i < obs.min_os_len
                           && used > 0 && used < static_cast<int>(sizeof(hex)); ++i)
            {
                used += std::snprintf(hex + used, sizeof(hex) - static_cast<std::size_t>(used),
                                      "%02X",
                                      static_cast<unsigned char>(min_os_src[i]));
            }
            obs.min_os_str = hex;
        }
    }
}

// ⑤ proxy 归因的叶子（原文 2561–2581，9 代码行）。
// ★ 控制流仍由 F3 **顶层无条件调用**决定：原文这两段在 if/else 之外（缩进 4），
//   这里只把 if 判断体搬进来；helper 自身**不得**依据 obs.ok/obs.why 提前返回。
static void observe_proxy(FeatureReqObservation &obs, const ngxprobe::ProviderHit &hit)
{
    // ---- ③ 归因：proxy 由**完整**入口路径派生（§5-g / M2-3）----
    //   ★ 必须用完整的 g_entry_module_path，**不能**用下面日志里 %.260s 截断后的显示串：
    //     截断可能正好切掉 "_nvngx.dll" 这个基名，proxy 就会变成一个随路径长度变化的假值。
    //   ★ 合取 `kind != nvngx_load`：`nvngx_load` 是"按裸名 LoadLibrary 装载成功"，
    //     它并不保证被装载的就是真 NGX（DLL 搜索顺序会把同名文件解析到别处）。
    //   ★ 2026-11-29（审核 r1 MINOR-2）：`hit.kind` 有**四**个取值（见 ProviderHit 的初值），
    //     第四个是 `unknown` —— 它表示"不知道是谁在回答"。结构上走不到（ensure_init 早前
    //     已对 is_failure 早退），但一旦走到，用路径名硬判 0/1 就是在**没有证据**的情况下
    //     断言"这就是真 NGX / 这就是代理"。故同样排除 ⇒ proxy 落到 -1（不知道），
    //     与"取不到入口路径"合并成同一个含义：**信息不足，不下结论**。
    //   ★ 1 = 由非 _nvngx.dll 的名字在回答（OptiScaler 一类代理）；0 = 真 NGX；
    //     -1 = 取不到入口路径 / kind 为 nvngx_load 或 unknown ⇒ **不知道**，不是"真 NGX"。
    const std::wstring &entry_path = ngxprobe::entry_module_path();
    if (!entry_path.empty() && _wcsicmp(hit.kind, L"nvngx_load") != 0
        && _wcsicmp(hit.kind, L"unknown") != 0)
    {
        const std::size_t slash = entry_path.find_last_of(L"\\/");
        const wchar_t *base_name = (slash == std::wstring::npos)
                                       ? entry_path.c_str()
                                       : entry_path.c_str() + slash + 1;
        obs.proxy = (_wcsicmp(base_name, L"_nvngx.dll") == 0) ? 0 : 1;
    }
}

// ⑥ raw_str 显示形态的叶子（原文 2583–2594，4 代码行）。内部的 if (ok==1) 是原文自带的。
// ★ sizeof(obs.raw_str) 仍是 16（定长数组成员，不是指针）：改成 std::string 会让两次 snprintf 语义变。
static void observe_raw_str(FeatureReqObservation &obs)
{
    // ---- ④ raw 的**显示形态**：ok==0 一律打字面 `n/a`（§16-M2-1，对 §5-g 的加严）----
    //   ★ 为什么不能统一打 `0x0`：`raw=0x0` 正是 "Supported" 的指纹（M0 实测 17-3：成功路径
    //     就是 raw=0x0）。查询没成功时打 `raw=0x0`，等于给现场发了一个**和"本机支持"
    //     一模一样**的值；同行的 `ok=0` 只在**同一行内**消歧，挡不住"抄一行出去"——
    //     把 `raw=0x0` 单独抄进报告、没带 `ok=0`，结论就变成"本机支持"。
    //   ★ 故 ok==0 打字面 `n/a`：它不可能被误读成任何取值，跨行抄录也安全。
    //   ★ 仍是**一个**格式串：只把数值位换成字符串位，实参是 char[] ⇒ 宽格式里必须用 **%hs**
    //     （用 %s 会把窄串当宽串读，打出乱码）；`raw_str` 因此只放 "n/a" / "0x…" 两种形态。
    if (obs.ok == 1)
        std::snprintf(obs.raw_str, sizeof(obs.raw_str), "0x%X", obs.raw);
    else
        std::snprintf(obs.raw_str, sizeof(obs.raw_str), "n/a");
}

// ============================================================================
// F1 ensure_init_prelude：入口闸门 + 第 0 步（原文 2103–2147）。
//   出口只有两种：Backoff（5 秒退避窗口内，直接放弃，不做任何工作）/ Proceed（继续向下）。
//   ★ `g_inited` 短路**不在这里**：它是 wrapper 的第一句（原文 2104–2105）⇒ AlreadyInited 路径
//     不进本函数、也不打本段的进入日志；每帧只付那一次判断（§二.5 热路径红线）。
//   ★ ngx_vt_guard_report_armed() 必须在退避判断**之前**（原文 2120）：它要覆盖全部早退路径。
// ============================================================================
// ★ 只收 `init_t0` 一个出参（2026-12-04 代码审核指出：退避窗口内每帧构造 ctx 与本注矛盾）：本函数是唯一会在 5 秒退避窗口内被调到的段，
//   窗口内的工作量必须只有一次 qpc_us() 比较（原文 2123–2129）⇒ 它不持有 InitContext。
static PreludeResult ensure_init_prelude(unsigned long long &init_t0)
{
    // 2026-11-24（T3a，修正发射位置）：NGX 参数袋 SEH 守卫的**一次性正向行**
    //   ngx_vt_guard armed wrappers=<kGuardWrapperCount>
    // ★ 为什么在**这里**（ensure_init 入口、且在所有早退之前）：
    //   ① SDS §7① 要求「在首次真正走下受守卫路径**前**」打印 —— 本行之后才可能走到
    //      `ngxguard::get_i32(...SuperSampling_Available...)`（本函数第一处虚表守卫）；
    //   ② 不能放在函数后半段（原先在 `init ok=1` 旁边）：那样任何一条早退（no_appdata /
    //      init_crash / get_caps_crash / no_params / unavailable）都会让本行**整局消失**，
    //      而 trip/state 行照旧可能出现在其它路径上 ⇒ V5 会把「接线正常」误判成「没接线」（空真）。
    // ★ 为什么包一层 once_flag：`ensure_init` 在 shutdown_all() 之后的设备重建
    //   （设备更换 / 设备丢失）会再跑一次（第 10 步的既有注释已自述），裸打会重复；
    //   once_flag 保证全进程只打一次（8 线程并发下也只一次，已由 T3a 探针实测）。
    // ★ 为什么与 `init ok=1` 分开：两行生命周期不同 —— `init ok=1` 每重建一次打一条，
    //   本行全进程一条；并在一起就没法用「本行的行数」判「守卫接线了几次」。
    ngx_vt_guard_report_armed();

    // ---- 失败退避窗口（§3.4.1 / MAJ-13）：窗口内直接放弃，不重读注册表、不重打 error 行 ----
    if (g_init_retry_after_us != 0)
    {
        const std::uint64_t now = qpc_us();
        if (now < g_init_retry_after_us)
            return PreludeResult::Backoff;
        g_init_retry_after_us = 0;   // 窗口过期：允许重试一次
    }

    log_ngx_core(blog::Level::Info, L"ngx_core stage=enter fn=ensure_init_prelude app_id=%llu", g_app_id);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t0 = qpc_us();
#endif

    // ---- 首初始化计时（2026-11-09，PR #12 审查次要项 8）----
    // 为什么在这里：本函数在 draw 钩子内首次被调到（dispatch 第 3 步），
    //   第 2 步的 LoadLibraryW 与第 9 步的 Sleep(500) 都发生在**渲染线程**上
    //   ⇒ 首次进游戏会出现一次可见卡顿。本计时就是为了把这个卡顿变成**数字**，
    //   而不是靠"应该会卡一下"的推断（AGENTS.md §一.6 / §二.5）。
    // ★ 起点取在退避窗口之后：窗口内的早退不做任何工作，计它会把"没初始化"算成"初始化很慢"。
    // ★ 本计时**只在首次初始化路径上**（g_inited 短路 + 5 秒退避窗口之外），
    //   不是每帧探针 ⇒ 不触犯 §二.5 的热路径红线。
    init_t0 = qpc_us();

    // ---- 第 0 步：配置快照（只打一次，由 g_logged_config 保证）----
    if (!g_logged_config.exchange(true, std::memory_order_relaxed))
    {
        // ★ 目录表必须先解析：第 4 行要打真实的条目数，而 §3.4.2 要求快照在 LoadLibrary **之前**。
        resolve_feature_dirs();
        log_config_snapshot();
    }

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    log_ngx_core(blog::Level::Info, L"ngx_core stage=exit fn=ensure_init_prelude dur_us=%.1f",
                 static_cast<double>(qpc_us() - t0));
#endif
    return PreludeResult::Proceed;
}

// ============================================================================
// F2 ensure_init_prepare：第 1–5 步（原文 2149–2290）。
//   解析 provider（两轮决策）→ provider resolved 取证 → 组装 fc（第 4 步）→ appdata（第 5 步）。
//   ★ 失败语义全部照搬：fail_init（硬失败，置不可逆 g_release_all）/ soft_fail_init（可重试 12 次）。
//   ★ hit / fc / appdata 的**存储**在 wrapper 的 ctx 上（原文它们本来就是 ensure_init 的局部量，
//     生命周期一致）；本函数只往 ctx 里写，不额外持有第二份。
// ============================================================================
static bool ensure_init_prepare(InitContext &ctx)
{
    log_ngx_core(blog::Level::Info, L"ngx_core stage=enter fn=ensure_init_prepare mode=%hs",
                 ngx_provider_pick::mode_name(g_provider_mode));
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t0 = qpc_us();
#endif
    // ---- 第 1..3 步：解析 provider 并绑定 10 个入口（2026-11-10 起有两条来源，B154）----
    // 来源由 NgxProvider 决定（g_provider_mode）：nvidia / external / auto（2026-12-28 Issue #36 起：
    //   auto 若进程内已加载外部 NGX 代理且未显式关闭 EnableDlssInputs 则优先直绑，否则先 nvidia 再 external）。
    // ★ 绑定之后的第 4..10 步与 v1 **逐字相同** —— 本改动只换「谁是 NGX 实现」，不换流程。
    // ---- 2026-11-17：选择顺序抽成纯函数，探测调用留在原地 ----
    //
    // 为什么这么切：**探测**（读注册表 / LoadLibrary / 扫模块）必须碰平台，
    // **选择**（哪条命中用哪个、什么情况硬失败、什么情况继续找）不该碰。
    // 后者才是"为什么这次没用上 OptiScaler"这类问题的所在，而它此前只能靠
    // 实机凑环境验证。现在 `ngx_provider_pick::pick()` 把顺序钉死并单测。
    //
    // ★★ 决策**问两轮**，第二轮才是最终裁决（曾经只问一轮，外部半边永远不可达）：
    //   缺陷原状：pick() 在任何探测之前只被调一次，此后 `try_external()` 是否命中由调用方
    //   直接置位 —— 于是调用当时 external_load_ok / external_scan_ok 恒为 false，
    //   Decision::UseExternal 这条分支在生产里**永远不可能返回**，只有单测能构造出来。
    //   （同一处缺陷的另一半：ProbeResults 曾把外部拆成 load / scan 两个字段，而 try_external()
    //    只交回一个 bool ⇒ external_scan_ok 同样恒为 false。现合并成 external_found。）
    //   现在把探测结果回填后**再问一次**，由第二轮 decision 决定「用外部 / 软失败」。
    //
    // ★★★ 2026-12-28（Issue #36）接线说明：
    //   auto 模式会先尝试直绑已加载外部代理，若命中则第一轮 probes.external_found 已为 true，
    //   pick(Auto, probes) 直接返回 UseExternal 并跳过注册表与二次 try_external()；
    //   否则仍按既有顺序（注册表 → 第一轮 pick → 必要时 try_external → 第二轮 pick）裁决。
    if (ngxprobe::is_bound())
    {
        // 2026-12-06（M-5a）：设备重建（shutdown_all 后再调 ensure_init）时十个函数指针与入口模块
        //   仍有效且未卸载（§6-13），直接复用首次绑定的 provider，跳过重复探测与 LoadLibraryW；
        //   因此本路径有意不重打 `ngx_core provider pick`，下方 `provider resolved=` 照常输出。
        ctx.hit = ngxprobe::cached_hit();
    }
    else
    {
        std::wstring fallback_detail;   // auto/external 失败时的诊断（只出现在 soft_fail 行里）
        ngx_provider_pick::ProbeResults probes {};
        unsigned nvidia_rc = 0;
        std::wstring ext_detail;
        bool tried_registry = false;

        // 2026-12-28（Issue #36）：auto 模式下若进程内已加载外部 NGX 代理（OptiScaler 或改名代理），
        // 优先直接绑定该模块，避免依赖 LoadLibraryW("<DriverStore>\\_nvngx.dll") 劫持。
        if (g_provider_mode == ngx_provider_pick::Mode::Auto)
        {
            if (ngxprobe::try_loaded_external_proxy(&ctx.hit, &log_ngx_error))
            {
                probes.external_found = true;
            }
            else
            {
                tried_registry = true;
                probes.registry = ngxprobe::try_nvidia_registry(&ctx.hit, &nvidia_rc, &log_ngx_error);
            }
        }
        else if (g_provider_mode == ngx_provider_pick::Mode::Nvidia)
        {
            tried_registry = true;
            probes.registry = ngxprobe::try_nvidia_registry(&ctx.hit, &nvidia_rc, &log_ngx_error);
        }

        const ngx_provider_pick::Mode pick_mode = g_provider_mode;

        // 第一轮：外部探测**还没跑**（或 auto 已直绑外部代理），回答「注册表命中 / 硬失败 / 继续或用外部」。
        const ngx_provider_pick::PickOutcome first = ngx_provider_pick::pick(pick_mode, probes);

        // 判据走 is_failure / is_soft_failure，而不是直接比枚举：这两个谓词就是为
        //   "调用方据此决定走 fail_init 还是继续"而导出的（见 NgxProviderPick.h 的声明处）。
        if (is_failure(first.decision) && !is_soft_failure(first.decision))
        {
            // 显式 nvidia：与 v1 逐条相同（三条 reason + rc 原样），不重试、不换来源。
            return fail_init(provider_stage_reason(probes.registry), nvidia_rc);
        }

        if (tried_registry && first.record_registry_detail)
        {
            // 与重构前同一条格式：reason(0xRC)
            wchar_t buf[64] {};
            swprintf_s(buf, L"%s(0x%X)",
                       provider_stage_reason(probes.registry), nvidia_rc);
            fallback_detail = buf;
        }

        // ---- 外部探测：只在注册表那条路**没**命中且尚未直绑外部代理时才跑 ----
        // 回填的是 try_external() 的真实结局，它同时是"load 与 scan 的先后顺序"的唯一出处
        // （见该函数内部）；决策层只关心"命中 / 未命中"，不复制它的优先级。
        if (first.decision != ngx_provider_pick::Decision::UseRegistry && !probes.external_found)
            probes.external_found = ngxprobe::try_external(&ctx.hit, &ext_detail, &log_ngx_error);

        // 第二轮：带外部结果重新裁决 —— **这一轮才是最终结局**。
        const ngx_provider_pick::PickOutcome outcome = ngx_provider_pick::pick(pick_mode, probes);

        // 决策取证行：把「要什么来源 / 注册表走到哪一档 / 外部有没有命中 / 最终怎么裁决」放在一行。
        // 为什么值得单独一行：`FbBackend=ngx` 只说用户要 ngx，provider resolved= 只说最终用了谁，
        //   而"为什么没用上外部实现"恰恰要靠**中间这一档**才能回答 —— 那正是这套纯函数抽出来的目的。
        // ★ 频次：每次 ensure_init 一条（首初始化 + 5 秒退避后的重试），不在每帧路径上。
        //   ⚠️ soft_fail 的 12 次重试会各打一条 —— 与既有的 soft_fail 行同频，不额外刷屏。
        // ★ registry= 必须区分「探过但没命中」与「压根没探」：Mode::External 或 auto 直绑外部代理时
        //   不探注册表，此时 ProbeResults::registry 仍是默认值，照直打会读出假事实，所以没探就写 "-"。
        const char *const reg_field = tried_registry
                                          ? ngx_provider_pick::stage_reason(probes.registry)
                                          : "-";
        log_ngx_core(blog::Level::Error, L"ngx_core provider pick mode=%hs registry=%hs external=%d decision=%hs",
                     ngx_provider_pick::mode_name(pick_mode), reg_field,
                     probes.external_found ? 1 : 0,
                     ngx_provider_pick::decision_name(outcome.decision));

        // ★★ 判据必须是 is_failure，**不能**写 `!= UseExternal`：后者对 UseRegistry 也成立，
        //   会把"注册表命中"当失败打进 soft_fail_init —— 等于把默认路径整个关掉。
        //   is_failure 覆盖 HardFailRegistry + SoftFailNoProvider；而 HardFailRegistry 只在
        //   Mode::Nvidia 出现，那种情况第一轮就已经 fail_init 早退了，到不了这里。
        //   ⇒ 本分支实际只剩 SoftFailNoProvider，与改动前的 soft_fail_init 逐字对应。
        if (is_failure(outcome.decision))
        {
            // 注册表与外部都没命中 ⇒ 与重构前完全一致的收尾。
            if (ext_detail.empty())
                ext_detail = L"unknown";
            if (!fallback_detail.empty())
                fallback_detail += L" external=";
            fallback_detail += ext_detail;
            // ★ 不置 g_release_all：OptiScaler 可能还没加载完（§3.4.2A）
            return soft_fail_init(fallback_detail);
        }

        ngxprobe::mark_bound(ctx.hit);
    }
    // 走到这里 ⇒ 最终裁决为 UseRegistry 或 UseExternal，两条都意味着"来源已经绑定好"：
    //   UseRegistry 时 hit 由 try_nvidia_registry() 填好；
    //   UseExternal 时由 try_loaded_external_proxy() 或 try_external() 填好。
    //   ⇒ 与改动前一样，下面一行 provider resolved= 一定打得出真实的 kind/path。

    // ---- 第 3 步收尾：来源取证（Error 级 ⇒ 默认 NgxLogLevel=1 就可见）----
    // 为什么要单独一行：`FbBackend=ngx` 只说明"用户要 ngx"，这一行才说明"实际用的是谁"。
    log_ngx_error(L"ngx_core provider resolved=%s module=%s",
                  ctx.hit.kind, ctx.hit.path.empty() ? L"(unknown)" : ctx.hit.path.c_str());
    // 2026-11-14：同一份事实**另存一份到全局**，供第 10 步的 init 行打印 provider= 字段。
    //   为什么不能只靠上面那行：init 行与它相隔 50 行、中间还有 6 条失败早退路径，
    //   排查时要同时看到"谁在超分 + 运行时版本 + 初始化成功"才够一次定位；而 hit 是局部量。
    //   存的是同一份数据（不重新解析），故不产生第二套口径。
    g_provider_kind = ctx.hit.kind;

    // ---- 第 4 步：组装 NVSDK_NGX_FeatureCommonInfo（§3.4.5）----
    ctx.fc.PathListInfo.Path   = g_feature_dir_ptrs.empty() ? nullptr : g_feature_dir_ptrs.data();
    ctx.fc.PathListInfo.Length = static_cast<unsigned int>(g_feature_dir_ptrs.size());
    ctx.fc.InternalData        = nullptr;
    ctx.fc.LoggingInfo.LoggingCallback        = (g_log_level > 0) ? &ngx_log_cb : nullptr;
    ctx.fc.LoggingInfo.MinimumLoggingLevel    = (g_log_level > 0) ? NVSDK_NGX_LOGGING_LEVEL_ON
                                                                  : NVSDK_NGX_LOGGING_LEVEL_OFF;
    ctx.fc.LoggingInfo.DisableOtherLoggingSinks = false;   // 保持 false：让 NGX 自己的 nvngx.log 也继续写

    // ---- 第 5 步：InApplicationDataPath（§3.4.4）+ CreateDirectoryW ----
    ctx.appdata = &resolve_appdata_path();   // ★ 存地址：持有者是该函数内的 static（见 InitContext 注释）
    if (ctx.appdata->empty())
        return fail_init(L"no_appdata", static_cast<unsigned>(GetLastError()));
    log_ngx_error(L"ngx_core appdata=%s", ctx.appdata->c_str());

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    log_ngx_core(blog::Level::Info, L"ngx_core stage=exit fn=ensure_init_prepare dur_us=%.1f",
                 static_cast<double>(qpc_us() - t0));
#endif
    return true;
}

// ============================================================================
// F3 ensure_init_observe_feature_req：第 5b 步（原文 2292–2637，346 行）。
//   结构不变式（原文 2596–2624 的注释 + 2632–2637 的日志就是这条）：**全段只有一处 log_ngx_error、只有一个末尾 return、
//   任何分支都不早退** —— 「每次 ensure_init 恰好一条 feature_req 行」由这个形状保证。
//   ★ 控制流骨架（入口判空 / adapter / requirements / 分支链）留在本函数：它们的条件用量
//     （g_req / hr / adapter / req_crash / req_rc）**产生在本函数内**，做成 helper 就只能拿返回值或
//     obs.why 当跳过依据 ⇒ 违反计划 V4④ 与 R5（把归因串变成控制量）。
//   ★ 只有 6 个**叶子赋值块**在 helper 里（⑥ 个 observe_*），它们不参与任何判定。
//   ★ observe_proxy / observe_raw_str 必须**顶层无条件调用**（原文 2559 关闭 if/else 之后的两条
//     顶层语句，缩进 4）：放进任何 if、或用 obs.ok/obs.why 前置跳过都会改行为。
// ============================================================================
static void ensure_init_observe_feature_req(InitContext &ctx)
{
    log_ngx_core(blog::Level::Info, L"ngx_core stage=enter fn=ensure_init_observe_feature_req at=preinit");
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t0 = qpc_us();
#endif
    // ========================================================================
    // 2026-11-29（#11）：第 5b 步 —— NGX **初始化之前**的能力查询（只观测，不参与任何判定）
    // ========================================================================
    // 【为什么要有这一步】
    //   排查"开了 DLSS 但没效果"时，现有全部日志只能说"NGX 初始化成功了"，
    //   说不出"这个 feature 在本机到底支不支持"。`NVSDK_NGX_D3D11_GetFeatureRequirements`
    //   是官方提供的、**在 Init 之前就能问**的那个答案（M0 探针实证：未初始化状态下可调用，
    //   rc=0x1），而桥此前**一次都没调过它**（`g_req` 只被绑定、零调用点）。
    //
    // 【为什么刚好放在这里】
    //   · 晚于全部必要输入：`hit`（第 1..3 步）、`fc`（第 4 步）、`appdata`（第 5 步）；
    //     而 `appdata.empty()` 已经在上一行之前早退 —— 这不是可选项：M0 实证
    //     `ApplicationDataPath=nullptr` 会让厂商实现**直接 AV**（17-6），本行就是那道安全阀。
    //   · 早于第 6/7/8 步的全部失败路径（init_crash / init / get_caps_crash / no_params /
    //     unavailable）—— 那些路径本来就问不出"支不支持"，**不是**本步的观测对象。
    //   · 放在 Init_Ext **之前**才能保证答案与 Init 成功后实际走的那条路径用的是同一组入参。
    //
    // 【本步不改变任何行为分支】（阶段 B 的准入规则 B1–B9 全部未实施）
    //   全部失败结局（入口缺失 / 适配器取不到 / 非成功码 / 厂商实现 AV）都**只写日志**，
    //   随后照常落到 `guarded_init_ext(...)` —— 与改动前逐字相同，fail-open。
    //
    // ★ 2026-11-29（#11 阶段 B，本行是**追加**）：上面那句「阶段 B 的准入规则全部未实施」只对第 5b 步
    //   **自身**成立 —— 阶段 B 已落地下方第 5c 步（键 NgxRefuseUnsupported，默认 0）。键=1 且判据命中
    //   （proxy==0 ∧ ok==1 ∧ raw 精确等于 4 或 8）时，本段之后**不会**落到 guarded_init_ext：那一局
    //   在 5c 就收场（交回原生上采样）。键=0（默认）时本段与阶段 A 逐字相同。改本段时必须同时读 5c。
    //
    // 【"每次 ensure_init 至多一条"的上界】（不加计数闸门，§五.6 要求先给上界）
    //   ① 本函数入口的 `g_inited` 短路 + 5 秒退避窗口 ⇒ 同一进程里至多几次；
    //   ② 失败退避窗口内直接早退（不走进本段），`g_release_all` 置位后也不再进 init；
    //   ③ 与相邻的 `provider pick` / `appdata=` 两行**同频** ⇒ 正常一局只有 1–2 条。
    //   故不需要 log_ngx_error_throttled 的槽位（§五.6 的"计数闸门"针对的是每帧路径）。

    // 2026-11-29（#11）：只赋初值，每个 if 分支**只改局部量**，不让任何分支自己打日志。
    //   ★ 为什么必须这样组织（第 3 轮 MINOR-1："恰好一条"不能是结果，必须是结构）：
    //     唯一调用点 + 分支只赋值 + 末尾**无条件**打印 ⇒ "段内恰好一个 log_ngx_error"
    //     由代码形状保证，而不是靠后来者自觉。`return` 只允许出现在打印**之后**
    //     （本步根本没有 return）。
    //   ★ 也不许出现提前退出本段的跳转（return / goto / 跳出本段的外层 continue）：
    //     任何一个都会让那一行凭空消失，而"少了一行"在日志里看起来和"这次没走到这一步"
    //     一模一样。（上面 flags 循环里的 `continue` 只是跳过本趟迭代，不跳出本段，不受此限。）

    FeatureReqObservation &obs = ctx.obs;

    // ---- ① 入口判空：最便宜的检查最先做（它一旦成立，adapter / DiscoveryInfo 全都不必算）----
    //   **正常路径不可达**：本段在 bind_entries_from 之后，而它的不变式是"十项全有或全清"
    //   （缺任一项就整套清空并早退，见该函数头注释）；且 shutdown_all() 只清 g_inited / 参数袋，
    //   **不清这些函数指针**。留这条分支是为了让"万一"有个名字：此时 wrapper 返回的是通用 Fail
    //   （0xBAD00000），与"厂商实现真的返回了 Fail"**同值** —— 只靠 rc 分不开，故必须单独给
    //   why=no_entry。
    //   ★ 判空放在调用方而不是只在 wrapper 内：wrapper 里的判空只保证"不拿空指针进 __try"，
    //     它返回的 rc 仍是通用 Fail；区分"入口没了"与"实现返回 Fail"需要调用方这一处判断。
    if (ngxprobe::entries().req == nullptr)
    {
        obs.why = "no_entry";
    }
    else
    {
        // ---- ①b 适配器：从当前设备反查它所在的那块物理 adapter（§5-b）----
        //   官方要求传"创建该设备的那块物理 adapter"；本机 _nvngx.dll 的反汇编在非空校验后
        //   直接 GetDesc1，故空指针必然 AV —— 所以两条失败都必须早于调用**判掉**。
        //   ★ 不加 `dev == nullptr` 判空：device 由 dispatch 的不变式保证非空，
        //     在这里再判一次只会制造一条永不成立的"防御性分支"，掩盖真正的责任点。
        //   ★ ComPtr：两条早退（QI 失败 / GetAdapter 失败）由析构自动 Release，
        //     不需要手写配对的 `->Release()`（§三 #12：失败路径漏 Release 是本仓库抓到过的缺陷）。
        Microsoft::WRL::ComPtr<IDXGIDevice>  dxgi_dev;
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        HRESULT hr = ctx.dev->QueryInterface(IID_PPV_ARGS(dxgi_dev.GetAddressOf()));
        if (SUCCEEDED(hr))
            hr = dxgi_dev->GetAdapter(adapter.GetAddressOf());
        if (FAILED(hr) || adapter.Get() == nullptr)
        {
            // 连 adapter 都没有 ⇒ 后面两个必填参数（adapter / pci）都无从谈起，
            // 直接落到末尾那一行打印（why=adapter_unavailable，其余字段保持初值）。
            obs.why = "adapter_unavailable";
        }
        else
        {
            observe_pci(obs, adapter.Get());

            // ---- ② 组装 DiscoveryInfo（§5-c，六个字段与 Init 同源）----
            //   ★ 是 `Identifier.v.ApplicationId`（union v），不是 Identifier.ApplicationId。
            //   ★ IdentifierType 必须是 Application_Id：M0 实测 Project_Id 被拒（0xBAD00005，17-5）。
            //   ★ FeatureInfo 必须给：M0 实测 PathListInfo 里没有可解析目录时厂商实现返回
            //     0xBAD00012（NotImplemented，17-8）—— 那是**环境**问题，不是硬件不支持。
            NVSDK_NGX_FeatureDiscoveryInfo di {};
            di.SDKVersion               = NVSDK_NGX_Version_API;
            di.FeatureID                = NVSDK_NGX_Feature_SuperSampling;
            di.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Application_Id;
            di.Identifier.v.ApplicationId = g_app_id;
            di.ApplicationDataPath      = ctx.appdata->c_str();
            di.FeatureInfo              = &ctx.fc;

            // 出参：值初始化。成功路径上厂商实现会写，失败路径上**一个字节都不写**
            //   （M0 实测 17-2：失败时 written_bytes=0）⇒ 若不初始化，读到的就是栈上垃圾值。
            //   ★ 不用 memset：`NVSDK_NGX_FeatureRequirement req {};` 已经零初始化全部 264 字节。
            NVSDK_NGX_FeatureRequirement req {};
            unsigned long req_crash = 0;
            const NVSDK_NGX_Result req_rc = guarded_get_req(adapter.Get(), &di, &req, &req_crash);

            // rc 与 ex **无条件**先落到局部量：成功路径也要打（ex=0x0），否则
            //   "这一行到底跑没跑"就没法用同一形状比对（§5-g：ex 恒打印）。
            obs.rc = static_cast<unsigned>(req_rc);
            obs.ex = static_cast<unsigned>(req_crash);
            if (req_crash != 0)
            {
                // 厂商实现接住的是异常 ⇒ 答案完全不可判定（不是"不支持"）。
                obs.why = "crash";
            }
            else if (req_rc == NVSDK_NGX_Result_Success)   // ★ 成功码是 0x1，**不是** 0
            {
                observe_success_scalars(obs, req);

                observe_flags(obs);

                observe_min_os(obs, req.MinOSVersion);
            }
            else if (req_rc == NVSDK_NGX_Result_FAIL_NotImplemented)   // 0xBAD00012
            {
                // M0 实证（17-8）：PathListInfo 里没有任何一个目录真的含 nvngx_dlss.dll 时，
                //   厂商实现返回 NotImplemented，且**一个字节都不写结构体**。
                //   ⇒ 这是**运行环境**问题（feature DLL 找不到），不是"硬件不支持"。
                //   单独起一个 why 值，就是为了不让它被读成"不支持"。
                obs.why = "no_feature_dll";
            }
            else
            {
                // 其余失败码（0xBAD0000x 系列 / 通用 Fail）：只记 rc，不解释。
                obs.why = "rc_failed";
            }
        }
    }

    observe_proxy(obs, ctx.hit);     // 原文 2573–2581：顶层无条件（不在任何 if 内）
    observe_raw_str(obs);            // 原文 2591–2594：顶层无条件（内部的 if 是原文自带的）

    // ★★ 结构不变式（§3-2 / MINOR-1）：下面**是**本段唯一的 log_ngx_error 调用点，
    //   **是**唯一格式串，且**无条件**执行 —— 上面每个分支只给局部量赋值，没有一个分支
    //   自己打日志、也没有一个分支 return。"每次 ensure_init 恰好一条"因此是代码形状的
    //   推论，而不是靠后面维护者的自觉。改这一段时请保住这两条：① 不新增调用点；
    //   ② 不让任何分支提前 return。
    //
    // 【日志缓冲上界 ≈632 宽字符】（vlog_ngx 的 buf 是 wchar_t[1024] = _TRUNCATE 截断）
    //   前缀 · 固定部分 ≈60（"ngx_core feature_req at=preinit " 等）
    //   + ok/rc/ex/why ≈ 48 + supported/raw ≈ 22 + flags ≈ 40 + min_arch ≈ 16
    //   + min_os ≈ 24 + min_os_len ≈ 16 + pci ≈ 16 + kind ≈ 24（四值之一）
    //   + entry ≈ 260（%.260s 上限）+ proxy ≈ 10 + 字段间 ≈ 96 ⇒ 合计 ≈632
    //   ⇒ 余量 ≈390 宽字符。
    //
    // ★★ 2026-11-29（审核 r1 MINOR-1）：**溢出时的真实后果是"尾部字段被吃掉"，不是"整行消失"**。
    //   上一版这里写的是"buf 为空 ⇒ 整行丢失"，与 MSVC 行为相反 —— 已实测证伪：
    //   `_vsnwprintf_s(buf, 1024, _TRUNCATE, L"%s", 1299 个 x)` 返回 -1，但 buf 里**保留前 1023
    //   个宽字符**（wcslen=1023；另测 `_vsnwprintf_s` 传 cap=32 时同样只保留 31 个）。
    //   所以行还在，被静默截掉的是**尾部字段**，本行最后一个是 `proxy=`。
    //   ⇒ ① entry 封顶 %.260s、flags 只留一个 other= 的目的应读作"**保住尾部字段**"，
    //        不是"保住整行"；
    //     ② 这种截断**不增加** BridgeLogger 的 `dropped=` 计数（那是队列满时丢最旧条目的计数，
    //        见 BridgeLogger.cpp 的 writer_stopped 行），所以它比"整行丢失"更隐蔽 ——
    //        现场看到一行缺了尾巴，**不能**据此断定"没丢日志"。
    //   ★ 上式的 raw 一项按数值形态（≤10 字符）算；改成 "n/a" 后只会更短，上界仍然成立。
    //
    // 【为什么归因用 hit.kind / entry，而不是"命中来自哪条发现路径"】
    //   注册表命中只说明"这条路找到了模块"，**不表示谁在回答**：本机实测日志里
    //   `provider=nvidia_registry` 而 `entry=...OptiScaler.dll` —— 用发现路径归因会把
    //   代理合成的答案标成真 NGX。
    //   ★ 2026-12-01：原先这里写的是 `hit.nvidia`（该字段已删）；第 9 步的 500 ms 判据
    //     同样改为读 `proxy`，两条判据从此共用"谁在回答"这一个口径。
    //
    // 【ok=0 与 raw 的 NotImplemented 位（0x10）是两件不同的事，永不可混为一谈（§17.9-3）】
    //   `ok=0` = **这次查询没成功**（厂商实现没答，或答了但我们不敢读）⇒ supported=-1 不可判定；
    //   `raw` 的 0x10 = **厂商实现明确答了"这个 feature 没实现"** ⇒ supported=0（确定不支持）。
    //   把前者读成"不支持"会让"明明支持、只是这次没问到"被误判成硬件不行（§五.1）。
    const std::wstring &entry_path = ngxprobe::entry_module_path();
    log_ngx_error(L"ngx_core feature_req at=preinit ok=%d rc=0x%X ex=0x%X why=%hs supported=%d "
                  L"raw=%hs flags=%hs min_arch=%u min_os=%hs min_os_len=%u pci=%hs kind=%s "
                  L"entry=%.260s proxy=%d",
                  obs.ok, obs.rc, obs.ex, obs.why, obs.supported, obs.raw_str, obs.flags_str.c_str(), obs.min_arch,
                  obs.min_os_str.c_str(), obs.min_os_len, obs.pci_str.c_str(), ctx.hit.kind,
                  entry_path.empty() ? L"(unknown)" : entry_path.c_str(), obs.proxy);

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    log_ngx_core(blog::Level::Info, L"ngx_core stage=exit fn=ensure_init_observe_feature_req dur_us=%.1f",
                 static_cast<double>(qpc_us() - t0));
#endif
    return;
}

// ============================================================================
// F4 ensure_init_admission：第 5c 步（原文 2639–2687）。
//   用 F3 已算出的三个观测值（proxy / ok / raw）问「这一局要不要在 Init_Ext 之前收场」。
//   判定本身不在本文件：全部在 NgxFeatureGate.h 的 ngx_gate::decide()（纯函数，判据常量单一来源）。
//   ★ 拒绝路径要复刻 fail_init 的收尾语义（一条日志 + 置不可逆 g_release_all + return false；
//     退避不在此列 —— fail_init 自 2026-12-04 起不再设退避窗口，设窗口的是 soft_fail_init），
//     但格式串带 reason= 而不带 rc=（拒绝没有厂商 rc 可打，写 rc=0x0 等于伪造成功码形态的事实）。
//   ★ 放行出口返回 true；只有拒绝那一条 return false —— wrapper 据此决定是否继续。
// ============================================================================
static bool ensure_init_admission(InitContext &ctx)
{
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t0 = qpc_us();
#endif
    const FeatureReqObservation &obs = ctx.obs;   // 只读视图（F3 已填好）
    // ========================================================================
    // 2026-11-29（#11 阶段 B）：第 5c 步 —— 准入判定（键 NgxRefuseUnsupported，默认 0）
    // ========================================================================
    // 【它在做什么】
    //   用上一步**已经算出来**的三个观测值（proxy / ok / raw）问一句「这一局要不要在 Init_Ext
    //   之前收场」。判定本身**不在这里**：全部在 NgxFeatureGate.h 的 ngx_gate::decide()（纯函数）。
    //   本文件因此不做**判定用**位比较（AGENTS.md §五.2 判据常量单一来源）—— `raw == 4` 一类判据
    //   常量只许出现在那个头里；两处各写一份，改一处忘一处就是两套口径，失败形态是「该拒的不拒」
    //   这种静默偏差。
    //   ★ 本文对 raw 仍有位读（`supported = (raw == 0)` 与 `flags=` 的位名拼装，见下面的派生函数）——
    //     那是**日志取证**，不参与准入判定。别按字面把取证位读当成违规删掉，也别在这里新增判定用位比较。
    // 【为什么拒绝必须上 proxy==0 锁】
    //   代理（OptiScaler 一类）会**硬编码**答「支持」：2026-11-29 01:16 实测同字段但 min_arch=0、
    //   entry=…\OptiScaler.dll、proxy=1 —— 它的答案不是 NGX 的事实。只按 raw 判会让代理用户的机器
    //   被一个空答案关掉功能，而他们正是靠代理兜底。proxy=-1（不知道谁在回答）同样不放行：
    //   无证据不下结论（§五.1，动作强度必须匹配证据强度）。
    // 【为什么 raw==2（DriverVersionUnsupported）本批不拒绝】
    //   驱动维度**零样本**，属已知未覆盖项（不是遗漏）；拒绝它同样需要一条未经验证的前提
    //   「驱动不支持 ⇒ Init 必失败」。raw==16（NotImplemented：找不到 feature DLL，环境问题）同理。
    // 【一次性正向行：为什么必须有】
    //   没有它，「日志里没有 refused 行」是一个**空真**（§三 #24）：既可能是判据放行，也可能是
    //   键没读到、或本步根本没执行。这一行只写「开关已开、块已执行」这一件由结构保证的事实，
    //   **不写判据形状**（判定规则将来若变，这一行不会跟着撒谎）；拒绝行自己带 reason= 才是判据。
    // ★ 形态与 ngx_vt_guard_report_armed()（本文件 1083-1089 行）逐字同形：函数内
    //   static std::once_flag + std::call_once ⇒ 全进程至多一条（不因 shutdown_all 之后的设备重建
    //   重复），且不新增任何全局计数器。
    log_ngx_core(blog::Level::Info, L"ngx_core stage=enter fn=ensure_init_admission refuse=%d",
                 g_refuse_unsupported ? 1 : 0);
    if (g_refuse_unsupported)
    {
        static std::once_flag once;
        std::call_once(once, [] { log_ngx_error(L"ngx_core gate armed at=preinit enable=1"); });
    }
    // ★ 键=0 时两段都不执行 ⇒ 与阶段 A（初始化前只观测、不判定）逐字相同。
    // ★ 拒绝行至多一条（§5.2 第 4 条，结构保证）：本分支置 g_release_all，而它**全文件没有
    //   store(false)**、shutdown_all 也故意不清 ⇒ 置位后 dispatch 的第 2b 步就在第 3 步 ensure_init
    //   之前早退，不会再走到这里。
    if (g_refuse_unsupported && ngx_gate::decide(obs.proxy, obs.ok, obs.raw) == ngx_gate::Decision::Refuse)
    {
        // ★★ 同步锚点（改一处必须改两处）：下面**三行**的语义与 fail_init() 逐条等价 ——
        //    一条日志行 + 置不可逆的全局放手位 + return false（两处都不再设 5 s 退避窗口，见 fail_init 头注释）。
        // ★ 为什么不复用 fail_init()：它的格式串带 rc=（语义是「厂商调用失败」），而拒绝是
        //    「我们按证据选择**不调**那次 Init_Ext」—— 没有厂商 rc 可打，写 rc=0x0 等于伪造一个
        //    「成功码形态」的事实。两条行的 reason= 取值域也**不相交**（这里只有 adapter_unsupported
        //    与 os_below_min），现场据此能一眼区分「拒绝」与「厂商调用失败」。
        log_ngx_error(L"ngx_core init refused at=preinit reason=%hs raw=0x%X min_arch=%u "
                      L"min_os=%hs pci=%hs proxy=%d",
                      ngx_gate::refusal_reason(obs.raw), obs.raw, obs.min_arch,
                      obs.min_os_str.c_str(), obs.pci_str.c_str(), obs.proxy);
        g_release_all.store(true, std::memory_order_relaxed);
        return false;
    }

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    log_ngx_core(blog::Level::Info, L"ngx_core stage=exit fn=ensure_init_admission dur_us=%.1f",
                 static_cast<double>(qpc_us() - t0));
#endif
    return true;
}

// ============================================================================
// F5 ensure_init_call_vendor：第 6–9 步（原文 2689–2756）。
//   Init_Ext → 编译期绑定（static_assert）→ GetCapabilityParameters → SuperSampling.Available → Sleep。
//   ★ 5 条 fail_init 全部照搬；Sleep 的 500 ms 只在 proxy==0（真 NGX）时付，判据来自 F3 的 obs.proxy。
//   ★ sleep_ms 落 ctx：第 10 步的 init_slow 行要打印它（原文是同一作用域的局部量）。
// ============================================================================
static bool ensure_init_call_vendor(InitContext &ctx)
{
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t0 = qpc_us();
#endif
    // ---- 第 6 步：Init_Ext(app_id, appdata, dev, NVSDK_NGX_Version_API, &fc) ← 第 5 参是 fc ----
    // 2026-11-17：改走 SEH 守卫（§3.4.0）。g_init_ext 是厂商 DLL 实现，AV 会带走整进程。
    log_ngx_core(blog::Level::Info, L"ngx_core stage=enter fn=ensure_init_call_vendor proxy=%d",
                 ctx.obs.proxy);
    unsigned long init_crash = 0;
    const NVSDK_NGX_Result init_rc =
        guarded_init_ext(g_app_id, ctx.appdata->c_str(), ctx.dev, NVSDK_NGX_Version_API, &ctx.fc, &init_crash);
    if (init_crash != 0)
        return fail_init(L"init_crash", init_crash);
    if (init_rc != NVSDK_NGX_Result_Success)
        return fail_init(L"init", static_cast<unsigned>(init_rc));

    // ------------------------------------------------------------------
    // 编译期绑定（#11 阶段 B，2026-11-29）：5c 步用的两个判据常量必须**恒等于** SDK 枚举。
    // ★ 为什么放在 NgxBackend.cpp 而不是 NgxFeatureGate.h：那个头是零依赖的纯决策层，不能
    //   include NGX 头（否则就失去「任意机器可跑单测」这个唯一优势）；而本 TU 两个头都有。
    // ★ 为什么位置在这里：放在第 6 步 `Init_Ext` 的两条失败返回**之后**。static_assert 是**编译期**
    //   声明，放在这里只要求本 TU 被编译，不会被任何 `return` 跳过 —— 位置上没有语义，只有可读性。
    // ★ 为什么必须有它：SDK 若改了这两位（或头里的常量被改错），拒绝位会静默指向别的含义，
    //   那正是「判据看着成立、结论却全错」的形态（AGENTS.md §五）。
    // ------------------------------------------------------------------
    static_assert(ngx_gate::kAdapterUnsupported
                      == static_cast<unsigned>(NVSDK_NGX_FeatureSupportResult_AdapterUnsupported),
                  "gate constant drift");
    static_assert(ngx_gate::kOsBelowMin
                      == static_cast<unsigned>(
                             NVSDK_NGX_FeatureSupportResult_OSVersionBelowMinimumSupported),
                  "gate constant drift");

    // ---- 第 7 步：GetCapabilityParameters（全局一份，**不调 Reset()**）----
    // 2026-11-18：改走 SEH 守卫（§3.4.0）。厂商 DLL 是第三方实现，AV 会带走整进程；
    //   发布构建无 /EHsc ⇒ 异常无人接住。异常码的**读取点**就是下面这一行 fail_init：
    //   它打出 reason=get_caps_crash 与 rc=0x<异常码>（Error 级，一次初始化至多一条，
    //   不在每帧路径上，故不加闸门）。
    NVSDK_NGX_Parameter *params = nullptr;
    unsigned long caps_crash = 0;
    const NVSDK_NGX_Result caps_rc = guarded_get_caps(&params, &caps_crash);
    if (caps_crash != 0)
        return fail_init(L"get_caps_crash", static_cast<unsigned>(caps_crash));
    if (caps_rc != NVSDK_NGX_Result_Success || params == nullptr)
        return fail_init(L"no_params", static_cast<unsigned>(caps_rc));
    g_params = params;

    // ---- 第 8 步：SuperSampling.Available ----
    // 2026-11-24（T2a）：改走 SEH 守卫。键名、出参、判据都不动 ——
    //   avail 是 int，故只能是 get_i32（params.h:68 Get(const char*, int*)）；
    //   写成 get_u32 会静默调到另一个重载，且编译零告警（SDS §2.2b）。
    //   一个函数体只声明一个出参局部量，本批改写共用它（SDS §2.4）。
    NgxGuardResult gr {};
    int avail = 0;
    const NVSDK_NGX_Result avail_rc =
        ngxguard::get_i32(g_params, NVSDK_NGX_Parameter_SuperSampling_Available, &avail, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_SuperSampling_Available, gr);
    if (avail_rc != NVSDK_NGX_Result_Success || avail == 0)
        return fail_init(L"unavailable", static_cast<unsigned>(avail_rc));
    // ---- 第 9 步：Sleep(500)（E1：Sleep(500) 后 CreateFeature 才有效；只在首次初始化付一次）----
    // ★ 2026-11-10（B154）：只在**真 NGX** 上付这 500 ms。E1 说的是 NVIDIA 运行时在校验/
    //   落盘之后才让 CreateFeature 有效；当时认为外部 provider（OptiScaler）没有这个延迟，
    //   在 draw 钩子内付 500 ms 只换来一次可见卡顿 —— 该判断**没有测量样本**（见下一条）。
    // ★ 2026-12-01（判据修正）：上面那句"真 NGX"此前判的是 `hit.nvidia`（= 走的是注册表
    //   发现路径），与本函数 feature_req 行上方的注释自相矛盾 —— 注册表命中只说明路径找到了
    //   模块，不说明谁在回答。本机 26 局 `init ok=1` 的日志里，10 局是
    //   `provider=nvidia_registry` + `entry=...\OptiScaler\OptiScaler.dll`，10/10 都是
    //   `sleep_ms=500`。现判据改为 `proxy`（③ 归因：0 = 真 NGX / 1 = 代理 / -1 = 不知道）；
    //   0 付、1 与 -1 不付。⚠️ 「代理不需要这 500 ms」本机 **0 正向样本**（10 局都是付了才成功）
    //   ⇒ 这是**取舍**不是推导，后果不对称：rc 不在白名单会置**不可逆**的 `g_release_all`，只能靠真机实测放行。
    ctx.sleep_ms = static_cast<unsigned>(ngx_provider_pick::settle_wait_ms(ctx.obs.proxy));
    if (ctx.sleep_ms > 0)
        Sleep(static_cast<DWORD>(ctx.sleep_ms));

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    log_ngx_core(blog::Level::Info, L"ngx_core stage=exit fn=ensure_init_call_vendor dur_us=%.1f",
                 static_cast<double>(qpc_us() - t0));
#endif
    return true;
}

// ============================================================================
// F6 ensure_init_publish：第 10–10b 步 + 收尾（原文 2758–2863）。
//   ★ 唯一的失败语义是「10b 的建不出查询参数对象」—— 它**只记日志、不返回失败**（硬要求：不影响可用性）。
//   ★ 原 `return true;` 已上移到 wrapper：本函数只有成功路径，返回 void。
// ============================================================================
static void ensure_init_publish(InitContext &ctx)
{
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    const std::uint64_t t0 = qpc_us();
#endif
    // ---- 第 10 步：成功 ----
    log_ngx_core(blog::Level::Info, L"ngx_core stage=enter fn=ensure_init_publish preset=%d",
                 g_render_preset.load(std::memory_order_relaxed));
    g_inited    = true;
    g_available = true;
    g_device    = ctx.dev;   // ComPtr::operator= 即 AddRef；只在首次成功时走到这里（g_inited 短路）
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    ngxdiag::copy_gpu_bind(g_device.Get(), &log_ngx_core, &log_ngx_error);   // 6-3a：设备+日志 sink（必须在 g_device 赋值之后）
#endif
    // 2026-11-14（焦点块在 ngx 模式下把 AMD SDK 当成当前实现）：这一行原本只报 rc，
    //   排查者从它看不出"实际在跑哪个 DLSS、由谁提供"。补 dlss= 与 provider= 两个字段，
    //   与 provider resolved= 行同源（provider 直接取上一步存下的全局），不新增判据。
    // ★ 版本只在**首次初始化成功**时读一次（g_dlss_version_read 锁存）：读版本要打开文件，
    //   而 ensure_init 虽只在首次（及退避重试）调用，仍不应在可能被重试的路径上重复付 I/O。
    //   读不到就打 dlss=?（不猜、不省略字段，保持行格式稳定便于脚本比对）。
    // ★ 2026-11-14（审查：锁存顺序）：原实现在**读之前**就置 g_dlss_version_read=true，
    //   若首次读失败（例如 nvngx_dlss.dll 尚未被 NGX 装载、特征目录里也没有），
    //   就会把 "?" 永久锁存 —— 之后再成功也刷不回来。改成**取到非空才锁存**。
    // ⚠️ 必须说清这个修复的可观测范围（2026-11-14 审查指出，勿再写成"下次 init 会重试"）：
    //   本段代码在 g_inited = true **之后**，而 ensure_init 首行是 if (g_inited) return
    //   g_available —— 一旦成功就再不会走到这里。所以「失败后再试」在**本会话内不可观测**：
    //   退避窗口只用于**失败**的 init，那条路根本到不了这里。
    //   真正会重读的只有 shutdown_all() 之后重建的情形。
    //   保留这个改法的理由：它让"读不到"不再变成一个不可恢复的终态，且逻辑上更正确；
    //   但**不要**据此声称"下次 init 会自动重试"。
    if (!g_dlss_version_read)
    {
        const wchar_t *src = L"none";
        const std::wstring version = file_version_three_segments(resolve_dlss_dll_path(&src));
        if (!version.empty())
        {
            g_dlss_version = version;
            g_dlss_source  = src;
            g_dlss_version_read = true;
        }
    }
    // 2026-11-15（谁在提供 CreateFeature 入口）：补 entry= 字段，即真正被绑上 10 个
    //   NVSDK_NGX_D3D11_* 导出的**已装载模块**的完整路径。
    //   为什么并进本行而不是另起一行：这一行已经是"初始化成功"的唯一快照，排查时需要
    //   「运行时版本 + 来源 + provider + 入口模块」同时在场才够一次定位；拆成两行会让
    //   只抓 error 级的用户拿到半截事实。
    //   为什么**不做成配置开关**：本行只在**初始化成功**时打印，含 shutdown_all() 清掉
    //   g_inited 之后的设备重建（设备更换 / 设备丢失两条路径），不在每帧/每 draw 路径上
    //   （§二.5 热路径红线不适用），代价只是一次 GetModuleFileNameW；而它要解决的是一个
    //   已经发生过的真实误判（OptiScaler 场景下 provider 行指向 DriverStore 那份）。
    //   做成开关只会让需要它的那一次恰好是关着的 —— 诊断默认常开、且不影响任何行为分支。
    //   ★ 与 provider= 的差别：provider= 说"从哪条路找来的"，entry= 说"最终绑的是哪个文件"。
    const std::wstring &entry_path = ngxprobe::entry_module_path();
    log_ngx_error(L"ngx_core init ok=1 available=1 rc=0x%X dlss=%s source=%s provider=%s entry=%s",
                  static_cast<unsigned>(NVSDK_NGX_Result_Success),
                  g_dlss_version.empty() ? L"?" : g_dlss_version.c_str(),
                  g_dlss_source.empty() ? L"none" : g_dlss_source.c_str(),
                  g_provider_kind,
                  entry_path.empty() ? L"(unknown)" : entry_path.c_str());
    // 2026-11-24（T3a）：`armed` 一次性正向行的发射点**已从本段移到 ensure_init 入口**。
    // ★ 为什么移走（2026-11-24 代码审核，**功能缺陷**不是风格问题）：
    //   放在这里时，本函数内**在 armed 之后**还有 **7 条**早退（reason ≈ provider 阶段判定 / no_appdata /
    //   init_crash / init / get_caps_crash / no_params / unavailable）——**任一条命中，armed 永不出现**。
    //   （`provider_missing` **不在**这 7 条里：那个判定在进本函数之前就做完了。）
    //   ★ 这里刻意**只写 reason 名、不写行号**：本次把 armed 移到入口时插入的行数已让原先
    //     写下的行号整体偏小（2026-11-24 复核 N1 指出）。要定位请搜 `fail_init(L"<reason>"`。
    //   后果：V5 判据「armed ≥1 次 且 trip/state = 0 条」会被读成「守卫没接线」，
    //   而真相是「守卫接线了，只是没走到这里」，**空真**（§五.4）。
    //   这正是 SDS §7① 明写「**不能用 ensure_init 成功路径**」的原因。

    // ---- 第 10b 步（2026-11-13）：为选档准备**独立的**查询参数对象 ----
    // 为什么放在这里、而不是第一次选档时懒建：
    //   ① 建这个对象要多调一次 GetCapabilityParameters，SDK 文档明说它"预置能力项"因而
    //      有开销（nvsdk_ngx.h:394-396）；放在初始化路径上，代价只付一次、且不落在
    //      CreateFeature 之前那一瞬间（那里已经是尺寸刚变、正要重建的时刻）。
    //   ② 失败无害：建不出来只是选档回退到比例表，**不影响可用性** —— 这是硬要求。
    //      ⇒ 这里只记日志，不返回失败、不置任何锁存。
    // ★ 失败原因写进行内（no_entry / no_params / shared_singleton），便于验收时区分
    //   "查询不可用所以走的比例表"与"区间查了但都不包含"。
    {
        const char *why = "ok";
        if (!ensure_query_params(&why))
        {
            log_ngx_error(L"ngx_core pq_query_params ok=0 reason=%hs（选档回退比例表）", why);
        }
        else
        {
            // 判据：这一行出现 ⇒ 后续 pq_range / pq_select 的查询路径是真实生效的。
            log_ngx_error(L"ngx_core pq_query_params ok=1（选档将优先使用 NGX 区间查询）");
        }
    }
    // 2026-11-09（PR #12 审查次要项 8）：首次初始化的**实测**耗时（含 LoadLibraryW
    // 与第 9 步的 Sleep(500)）。这一行是**固定一次**的（不是条件触发）——
    // 判据是 first_init_us 的**值**，不是这行出不出现；名字里的 slow 指
    // 「它量的是那次卡顿」，不指「只有卡顿才打」。
    // ★ 为什么走 log_ngx_error（Error 级）而不是 Info：NgxLogLevel 默认 = 1（error），
    //   用 Info 的话默认配置下**这条永远看不到** —— 而它的全部价值就是被看到。
    //   与相邻的 init ok=1 行同级别，两行一起出现便于对账。
    // ★ 为什么方案选 C（接受现状 + 计时）而不是 A/B：见变更日志的评估。
    // ★ 失败路径不走到这里（fail_init 早退），但那些路径**也到不了**第 9 步的 Sleep(500)，
    //   所以漏掉的只是"初始化失败时的耗时"，不影响本行要量的那个卡顿。
    // ★ 2026-11-10（B154）：追加 sleep_ms 字段 —— 外部 provider 跳过 500 ms 后，
    //   两个构型的 first_init_us 不再可直接对比；写明这一段睡了多少才谈得上对比。
    log_ngx_error(L"ngx_core init_slow first_init_us=%.1f sleep_ms=%d",
                  static_cast<double>(qpc_us() - ctx.init_t0), static_cast<int>(ctx.sleep_ms));
#if defined(DX11FSRBRIDGE_FORCE_NGX_RELEASE)
    // 2026-12-01（#28）：诊断构建专用（默认 OFF，发布构建整块不参与编译）。
    //   首个 ensure_init 成功后置全局放手，使**下一帧**的 dispatch 第 2b 步走真实归还路径：
    //   本帧第 4/5 步仍会建出真实 pool 与 feature ⇒ 下一帧销毁的是真实资源，不是空实例。
    //   若改在 load_config 里置位：首帧 2b 就早退，ensure_init/建池/建 feature 从未执行，
    //   destroy_instance() 只是空 no-op，取不到任何证据。
    //   必须用 g_release_all（0→1 不可逆）：改用参数袋粘滞位会让 10 个参数袋包装全部短路，
    //   且 create_feature 走 feature_create_failed 路径，污染本开关要取的那份证据。
    g_release_all.store(true, std::memory_order_relaxed);
#endif

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    log_ngx_core(blog::Level::Info, L"ngx_core stage=exit fn=ensure_init_publish dur_us=%.1f",
                 static_cast<double>(qpc_us() - t0));
#endif
}

// ============================================================================
// §3.4 ensure_init()：十一步，**顺序写死，不得调整**（§3.4.2）
// 唯一调用点：ngx::dispatch() 内部、GetDevice 之后（§3.4.1）。**没有公开 init()**。
// 幂等；只在首次成功时 AddRef 存 g_device；失败路径不设 g_inited。
// ============================================================================
// 2026-12-04（阶段 5a）：本函数从 764 行拆成上面 6 个顶层函数 + 6 个叶子 helper，只剩这条调用链。
//   ★ 「是否继续」全部由原文的同一条件表达式决定（各段返回 bool / PreludeResult）；
//     F3 无返回值：它不参与任何判定（只观测），第 5b 步原本就没有失败出口。
//   ★ 每帧只付第一句的 g_inited 判断；退避窗口内的帧再多付一次 qpc_us() 比较（InitContext 的
//     构造已推迟到「确定要继续」之后，见函数内注释）；6 次调用只在首次初始化 / 窗口过期后的
//     那一次重试时执行。
static bool ensure_init(ID3D11Device *dev)
{
    // ---- 幂等契约（§3.4.1 第一行）----
    if (g_inited)
        return g_available;

    // 2026-12-04（代码审核指出：退避窗口内不该每帧构造 InitContext）：**推迟到确定要继续之后**。
    //   原文在退避窗口内只做一次 qpc_us() 比较就 return（2123–2129），`ProviderHit hit;` 也是
    //   退避门之后才声明（2152）⇒ 这里照原样：先只带 init_t0 进 F1，Proceed 之后再构造 ctx。
    unsigned long long init_t0 = 0;
    const PreludeResult pr = ensure_init_prelude(init_t0);
    if (pr == PreludeResult::Backoff)
        return false;

    InitContext ctx;
    ctx.dev = dev;
    ctx.init_t0 = init_t0;
    if (!ensure_init_prepare(ctx))
        return false;
    ensure_init_observe_feature_req(ctx);
    if (!ensure_init_admission(ctx))
        return false;
    if (!ensure_init_call_vendor(ctx))
        return false;
    ensure_init_publish(ctx);
    return true;
}

// ============================================================================
// §3.8.1 / §3.8.2 / §3.8.3 / §3.9.6 的四个辅助函数（T-3）
// ★ 定义顺序写死：set_tex -> build_create_flags ->
//   apply_render_preset -> create_feature。后者调用前三个，顺序颠倒必 C3861
//   （SDS §3.8 开头的 v7 修复 D3 警告）。
//   quality_from_ratio 已搬到 ngx_param_map 的 h) 段（2026-12-01）。
// ============================================================================

// 3.9.6 唯一的资源参数写法：传 SRV/UAV 会在这里编译失败（无隐式转换），
// 而不是悄悄落到 void* 重载上（FbCameraNear 那类教训：NGX 参数表里根本没有
// FFX12 时代的那些名字，Set 时被静默丢弃，而 Set 返回 void，无从检测）。
//
// 2026-11-24（T2a，SDS §2.4）：签名加出参 NgxGuardResult *gr。
//   ★ 为什么必须加：守卫命中时调用方若拿不到失败信息，就无法归因、也无从知道 sticky
//     置位的那一次是哪一处引起的 —— 等于静默丢失失败信息（SDS §2.4）。
//   ★ 为什么外壳保持 inline 且**不写 __try**：外壳只做类型转换 + 转发，体内没有需要栈展开
//     的对象；真正的虚表调用已下沉到 noinline 的 ngxguard::set_tex（NgxParamGuard.h；dispatch 侧已并入 set_frame_params_batch）。
//     inline 体内混 __try 有 C2712 风险，故按 SDS §2.4 定死的做法只做转发。
//   ★ 为什么第 4 参**没有**默认值（2026-11-24 主会话裁决）：曾经给它 `= nullptr` 让 T2a 单独
//     可编译（当时 dispatch 内 5 处按旧批次划分归 T2c），但那会制造一条**静默未接线**的路径 ——
//     漏传实参时编译不报错、日志一行没有、计数也没有痕迹，正是本项目反复吃亏的形态。
//     现改为 create_feature 4 处调用显式传 &gr（dispatch 侧已并入 set_frame_params_batch），签名与 SDS §2.4 冻结
//     形态一致：4 参、无默认值。⇒ 新增调用点若无 gr 可用会**编译失败**而非静默降级；参数名与 kind 只来自表项：写错宏不可能，同 kind 换表项只能由 T-15 语义通道兜住。
template <ngxguard::ParamSpec Spec>
inline void set_tex(NVSDK_NGX_Parameter *p, ID3D11Texture2D *t, NgxGuardResult *gr)
{
    static_assert(Spec.kind == ngxguard::ParamKind::tex, "set_tex: 表项 kind 不是 tex");
    ngxguard::set_tex(p, Spec.name, static_cast<ID3D11Resource *>(t), gr);
}

// T-8：决定 IsHDR 标志。返回 true 表示置 IsHDR。
// 2026-12-01（NgxHdr 两态化）：判据只剩 g_hdr_mode —— 1 = 强制 HDR，0 = 强制 SDR（默认 0）。
//   原 auto 四级探测链（swapchain color space / Windows 显示配置 API / swapchain buffer 格式 /
//   输入纹理格式）已整段删除：它的读数在装了 OptiScaler 的机器上不可靠，同一场景会出现
//   IsHDR 时 1 时 0 的抖动；两态化把选择权交回用户，NgxHdr=1 的输出与改动前逐字节相同。
// （2026-12-05：原「回写镜像 + set_hdr 旧接口」已作为死状态删除 —— 全仓零读取，死写清理完成。）
// 三个来源串的唯一产出点是纯层 ngx_decide::hdr_source_name；本文件不再产出这些字面量。
// 热路径（src == nullptr，即 flags_input_bits 的每帧调用）只读 g_hdr_mode 与 g_config_warn
//   的一个位 —— **零 atomic load**，比改动前（1 次）更省。
static bool resolve_is_hdr(const char **src)
{
    const bool invalid = (g_config_warn & kWarnHdrModeInvalid) != 0;
    const bool is_hdr = ngx_decide::hdr_value(g_hdr_mode);
    if (src)
        *src = ngx_decide::hdr_source_name(g_hdr_mode, invalid);
    return is_hdr;
}

// T-8 M4-a：把 CreateFlags 的**全部可变输入**压成一个位图，供 create_feature 记录、
// dispatch 第 5 步比对。新增一个可变输入时：在 ngx_decide 里加一个 bit，再改本文件的位图构造点
// （记录/比较点只比整数，不用动）。
// ★★ 阶段 2b A-3：位定义（kFlagsInput*）与「三个 bool → 三个位」的映射**都已搬进纯层**
//   NgxDecisions.h（宿主单测 8 格穷举）。本文件只引用，不再定义 —— 原先那套 enum 已删除
//   （两份并存 = 两处漂移，正是本次搬家要消除的东西）。
//   bit0 = IsHDR（resolve_is_hdr 的决策；T-8）/ bit1 = DepthInverted（T-9 接线：不纳入判据则
//   换 FbDepthInverted 后不会重建 feature）/ bit2 = MVJittered。
//
// M4-a 的热路径取值器：**只算位图，不打日志、不碰 NGX 参数袋**。
// ★ 为什么不能直接调用 build_create_flags() 来比较：那个函数会打 ngx_hdr_decision（Error 级），
//   在 dispatch 第 5 步这种每帧路径上调它等于每帧一条日志 ⇒ 日志洪水 + 每帧格式化开销。
//   本函数是纯计算（resolve_is_hdr 以 src=nullptr 调用时零副作用），可以安全每帧调用。
static bool is_r10_color_format(DXGI_FORMAT fmt) noexcept
{
    return fmt == DXGI_FORMAT_R10G10B10A2_TYPELESS || fmt == DXGI_FORMAT_R10G10B10A2_UNORM;
}

// 2026-12-19：与 FfxBackend.cpp 同口径 —— UAV/SRV 视图对 TYPELESS 纹理必须给出 typed 格式；
// 资源本体保持游戏的 TYPELESS，确保最终 CopyResource 与游戏目标格式完全一致。
static DXGI_FORMAT output_enc_format_for(DXGI_FORMAT fmt) noexcept
{
    if (fmt == DXGI_FORMAT_R10G10B10A2_TYPELESS)
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    if (fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS)
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    if (fmt == DXGI_FORMAT_B8G8R8A8_TYPELESS)
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    return fmt;
}

// 2026-12-19：PQ 线性链激活判据 —— 先做全部 4 项廉价判断（开关、HDR10/G2084、输入/输出均为
// R10G10B10A2），全真后才懒编译 PQ 编解码 CS，确保建池前即可决定是否走 PQ 链（避免先建 0xA
// 再重建 0x4B），且 SDR / NgxPqChain=0 路径零编译开销。
static bool want_pq_linear_chain(ID3D11Device *dev, DXGI_FORMAT color_fmt, DXGI_FORMAT output_fmt)
{
    return g_pq_chain.load(std::memory_order_relaxed) &&
           g_swapchain_hdr_state.load(std::memory_order_acquire) == 2u &&
           (is_r10_color_format(color_fmt) || color_fmt == DXGI_FORMAT_R16G16B16A16_UNORM) &&
           is_r10_color_format(output_fmt) &&
           ngxshaders::ensure_pq_shaders(dev, current_use_reactive(), &log_ngx_error);
}

static unsigned flags_input_bits(bool pq_linear = false)
{
    // ★ 不取探测状态快照：本函数只算位图、不打日志。两个 ini 缓存 accessor **仍各读一次**（次数与重构前
    //   一致），各进一个临时量后再传参 —— 与重构前的三句依次执行同形。
    // ★★ 2026-12-01（NgxHdr 两态化）：这是**每帧**路径（dispatch 第 5 步）。resolve_is_hdr 现在只读
    //   g_hdr_mode（普通 int，配置期写入、运行期只读）与 g_config_warn 的一个位 —— **零 atomic load**；
    //   src == nullptr ⇒ 不做来源取证。auto 四级探测链已整段删除，本路径不再有缓存/探测读。
    const bool is_hdr = pq_linear || resolve_is_hdr(nullptr);
    const bool depth_inv = ffx::depth_inverted();
    const bool mv_jit = ffx::motion_vectors_jittered();
    return ngx_decide::flags_input_bits(is_hdr, depth_inv, mv_jit);
}

// flags_input_bits / build_create_flags 共用的一次求值结果。
// ★ 为什么要"一次求值、多处取用"，而不是让每个调用点各自调 resolve_is_hdr：
//   resolve_is_hdr 每次调用都按**当时的** g_hdr_mode / g_config_warn 取值；同一个函数里调两次，
//   两次之间配置状态若变化 ⇒ 会出现"日志说 A、实际写进 NGX 的是 B"。
//   本次审核的 M2 正是"日志与决策不同源"这一类缺陷，不能再用同样的形态修它。
struct CreateFlagsEval
{
    unsigned int flags = 0;          // 真正写进 NGX 的 CreateFlags
    unsigned     bits  = 0;          // 同一组可变输入的位图（M4-a 的重建判据）
    bool         is_hdr = false;     // flags 里 IsHDR 位的来源，供日志取用
    const char  *hdr_src = "?";      // resolve_is_hdr 给出的决策来源
};

// 3.8.2：九 bit 常规路径只设四个；绝不设 DoSharpening（SR_DEPRECATED_SHARPENING 在 MSVC 下
// 展开为 [[deprecated]]，引用即 C4996）。2026-12-19：PQ 线性链（pq_linear == true）无曝光纹理，
// 额外置 AutoExposure（1<<6）。
// ★ 这是 **CreateFlags 的唯一构造点**：flags 与 bits 在同一个函数体内、对同一组输入求值一次。
//   （flags_input_bits() 是它的「只算位图」精简版，只给每帧的重建判据用；
//     两者必须对同一组输入给出同一个 bits —— 见 flags_input_bits 的注释。）
// ★★ 2026-11-13（独立审查第 3 条）：新增 log_decision 形参，默认 true。
//   缺陷原状：本函数**无条件**打一条 Error 级 ngx_hdr_decision。而 dispatch 在
//   inst.feature_create_failed && inst.feature_fail_key_valid（= 白名单 rc 的失败）时，
//   **每帧**都会调 make_feature_input_key() → 本函数 ⇒ 每帧一条 Error 日志 + 每帧格式化。
//   这与本文件 flags_input_bits() 上方"不能每帧调 build_create_flags，因为它会打日志"的注释直接矛盾
//   —— 那条注释描述的规避手法只用在 flags_input_bits 那一路，而失败判据那一路没躲开。
//   AGENTS.md §二.5 热路径红线 + 错误 #9（日志参数在等级过滤之前求值）。
//
//   ★ 方案选择（三个候选，选 B）：
//     A) 在 dispatch 侧缓存 key（只在 key 变化时重算）—— **不可行**：判据本身就是
//        "key 变没变"，缓存会让它退化成"永远认为没变"（自循环）。
//     B) 加一个 bool 形参，失败判据那一路传 false ⇒ **只跳过日志，不跳过计算**。
//        计算仍每次重算 ⇒ 绝不漏判 flags 变化（那才是本 key 存在的意义）。
//     C) 复用 inst 里已有的 feature_flags_bits 快照 —— **不可行**：那份快照只在
//        create_feature **成功**后写（见 create_feature() 写入 inst.feature_flags_bits 的注释），失败路径上它是旧值/全 0，
//        用它当 key 的 create_flags 会得到一个**与本次失败无关**的数。
//   ⇒ B 是唯一既满足"热路径不刷日志"、又不削弱判据的选项。
//
//   ★ 为什么加形参而不是把日志挪出去：日志要打印 ev 的五个中间量（is_hdr/hdr_src/
//     sw_state/...），挪出去就得把它们再传一次 ⇒ 两个出参口径可能分叉（M2 同族缺陷）。
//     留在这里、用一个开关控制"要不要说"，是单点真相。
//   ★ 默认值 true ⇒ 既有调用点（create_feature 的 Set 路径）**逐字不动**，
//     它们的日志行为与改动前完全相同。
static CreateFlagsEval build_create_flags(DXGI_FORMAT color_fmt, bool log_decision = true,
                                          bool pq_linear = false)
{
    CreateFlagsEval ev;
    ev.is_hdr = resolve_is_hdr(&ev.hdr_src);
    // 2026-12-19：PQ 线性链激活时输入已是线性 FP16 scRGB（值域 > 1.0），
    // 必须强制置 IsHDR 并开启 AutoExposure（本路径无 ExposureTexture）。
    if (pq_linear)
    {
        ev.is_hdr  = true;
        ev.hdr_src = "pq-linear";
    }
    // ---- A 阶段（2026-11-10）：flags 的决策部分搬进纯函数 NgxParamMap.cpp ----
    // ★ 逐位等价：同一组输入（is_hdr / depth_inverted / mv_jittered），输出与
    //   重构前的四行 `|=` **完全相同**，包括那行**恒设**的 MVLowRes。
    //   对照 oracle（重构前原代码另抄一份）在 NgxParamMapTest.cpp 第 [1] 节。
    // ★ 这里只搬"计算"，不搬"取值来源"：is_hdr 仍来自 resolve_is_hdr（本 TU 的
    //   全局探测），另两位仍来自 ffx::（ini 配置）—— 纯函数不读全局。
    ngx_param_map::CreateFlagsInput cf {};
    cf.is_hdr         = ev.is_hdr;
    cf.auto_exposure  = pq_linear;
    cf.depth_inverted = ffx::depth_inverted();
    cf.mv_jittered    = ffx::motion_vectors_jittered();
    ev.flags = ngx_param_map::map_create_flags(cf).flags;
    // ---- 同一组输入的位图（M4-a）----
    // ★ 位图是日志/重建判据，不属于 NGX 参数映射；映射已搬进 ngx_decide::flags_input_bits
    //   （与上面 flags_input_bits 同一份，防两处漂移）。
    //   ★ 唯一不许搬的是**读数**：下面两个 accessor 仍在这里各读一次（各进一个临时量），与重构前
    //   逐字同次数、同顺序；并进纯函数 = 少读两次 = 直接破硬边界（两个 accessor 各只许读一次，读数次数不随重构变化）。
    //   ★ 赋值为什么等价于旧的三条 |=：CreateFlagsEval::bits 的默认成员初始化是 `= 0`（见结构体定义），
    //   ev 是刚构造的局部量 ⇒ ev.bits 从 0 起，赋值 == 从 0 起 OR。这里**不需要**再加清零。
    const bool depth_inv = ffx::depth_inverted();
    const bool mv_jit = ffx::motion_vectors_jittered();
    ev.bits = ngx_decide::flags_input_bits(ev.is_hdr, depth_inv, mv_jit);
    // 1<<4 Reserved_0 / 1<<5 DoSharpening / 1<<7 AlphaUpscaling / 1<<8 Reserved_8 一律不设；
    // 1<<6 AutoExposure 仅在 PQ 线性链（pq_linear == true）时置位。
    // T-8：把决策来源打进日志（便于实机排查）。
    // ★★ M1 修复：**必须是 blog::Level::Error**。NgxLogLevel 默认 1 = error，而
    //   ngx_level_of(Info) = 2 ⇒ Info 档位在默认配置下**永不打印**，本行等于不存在，
    //   本轮改动也就无法验收。依据是本文件 log_ngx_core / NgxLogLevel 档位说明注释的明文约定
    //   「取证行必须用 Error，才能在默认 NgxLogLevel=1 下取值」。
    // ★★ 2026-12-01（NgxHdr 两态化）：删 sw_known= / sw_hdr= 两个字段 —— 它们的观测源
    //   （swapchain 与显示器探测两个三态原子）已随 auto 四级探测链删除。
    //   src 现在只有三个值（forced-on / forced-off / invalid-fallback），mode 只打 0/1；
    //   sw_fmt 保留（它来自 g_swapchain_format，该全局按契约 §1.2 不动）。
    // ★★ 2026-11-13（独立审查第 3 条）：**只有 log_decision 为真才格式化并打印**。
    //   失败判据那一路（dispatch 的 feature_create_failed 分支）传 false ⇒
    //   一旦锁存就不再每帧刷这条 Error 日志。
    //   ★ 注意判据的位置：log_decision 挡在**整条 log_ngx_core 调用**外面，
    //     而不是在函数内部靠等级过滤漏掉 —— 后者仍会先求值那 10 个实参
    //     （含一次 g_swapchain_format 的 atomic load 与 %hs 的字符串解引用），
    //     正是错误 #9 的形态（日志参数在等级过滤之前求值）。
    if (log_decision)
    {
        log_ngx_core(blog::Level::Error,
                     L"ngx_hdr_decision is_hdr=%d src=%hs mode=%d sw_fmt=%u color_fmt=%d "
                     L"depth_inv=%d flags=0x%X",
                     ev.is_hdr ? 1 : 0, ev.hdr_src, g_hdr_mode,
                     g_swapchain_format.load(std::memory_order_relaxed),
                     static_cast<int>(color_fmt),
                     (ev.bits & ngx_decide::kFlagsInputDepthInvert) ? 1 : 0, ev.flags);
    }
    return ev;
}

// ============================================================================
// 2026-11-13（治本）：DLSS 选档改由 NGX 报告的合法尺寸区间决定
// ============================================================================
// 背景（为什么改判据，而不是继续加兜底）：
//   quality_from_ratio() 假设「档位 = 固定 display/render 比例」（1.3/1.5/1.7/2.0/3.0）。
//   实际上每个档位能接受的 render 尺寸区间由驱动与模型决定，**不是比例**。已发生的事故：
//   渲染精度 0.999（ratio≈1.0016）被比例表判成 UltraQuality ⇒ CreateFeature 返回
//   0xBAD00010（NVSDK_NGX_Result_FAIL_UnsupportedParameter，nvsdk_ngx_defs.h:169）。
//   perf_quality_for_create() 是 b632cc5 的临时兜底：只改结果、不改判据 —— 换个档位
//   错配就照样失败。本段把判据换成"问驱动：这一档接受哪些 render 尺寸"。
//
// ★★ 本段最大的风险：参数对象污染（**这里的选择就是本次改动最关键的一处**）
//   区间查询必须往参数对象上 Set(Width/Height/PerfQualityValue/RTXValue) 四项。
//   如果直接在全局 g_params 上做：
//     ① Width/Height 会被改成 display 尺寸，而 create_feature 之后要用它们**创建** feature
//        （若查询发生在 Set 之后，CreateFeature 拿到的 render 尺寸就是错的）；
//     ② 即便顺序上"查询在前、Set 在后"，GetCapabilityParameters 返回的对象里还留着
//        CreateFeature/EvaluateFeature 依赖的其它键，反复覆盖是**隐式共享状态**，
//        下一个改这里的看不到这层耦合；
//     ③ g_params 不能 Reset()（§3.9.5 的原注释：会清掉 CreateFeature 设的 7 项），
//        所以"改完再恢复"要么手工逐键缓存旧值（漏一个键就污染），要么无解。
//   ⇒ 选 **独立的参数对象**：另调一次 NVSDK_NGX_D3D11_GetCapabilityParameters()，
//     把它当作**只读能力表 + 可写查询暂存区**，与 g_params 完全分开。
//     为什么不是 NVSDK_NGX_D3D11_AllocateParameters()：SDK 文档（nvsdk_ngx.h:356-359）
//     明说 AllocateParameters 分配的表 **不预置 NGX 能力项**；而
//     NGX_DLSS_GET_OPTIMAL_SETTINGS 自己的注释（nvsdk_ngx_helpers.h:83-84）写着
//     "callback 取不到时，可能是用了 AllocateParameters —— 改用 GetCapabilityParameters"。
//     ⇒ 用 GetCapabilityParameters 才是 SDK 指定的用法。
//     生命周期：与 g_params 一样由 NGX 管理（nvsdk_ngx.h:27-30「allocated and released
//     by SDK, no memory management on client side」）。SDK 同时说明这两种来源的表
//     "must be freed using NVSDK_NGX_DestroyParameters"（nvsdk_ngx.h:398-401）⇒
//     在 shutdown_all() 里对**我们自己要来的那一份**调 g_destroy，且只调一次。
//     ★ 为什么 g_params 仍然不 Destroy：那是既有契约（§3.9.5「由进程回收」），改动它
//       属于本次范围外；新对象只是"我们多要了一份"，按 SDK 文档释放即可。
//   ★ 防御：若实现返回**同一个指针**（OptiScaler 之类的单例实现可能如此），直接在
//     g_params 上查询就会污染 ⇒ 判为"查询不可用"，走回退路径，行为与改动前一致。
//
// ★ 调用频率（AGENTS.md §二.5 热路径红线）：
//   create_feature() 只在 dispatch 第 5 步"尺寸/格式/flags 变化或还没建 feature"时调用
//   （NgxBackend.cpp 的 dispatch 第 5 步之后「feature 的建与不建」段），**不是每帧**。
//   diag_check_create_params() 紧跟 create_feature 成功之后，同样不是每帧。
//   ★ 但真实的最坏路径比上面两条都糟，而且它**确实每帧**（2026-11-13 补记）：dispatch 在
//     inst.feature_create_failed 为真、且已记下失败输入 key（= 白名单 rc 的失败）时，
//     每帧都会调 make_feature_input_key() → build_create_flags()，而后者**无条件**打
//     一条 Error 级 ngx_hdr_decision（见 build_create_flags() 末尾日志点）⇒ 一旦锁存，就是每帧一条 Error 日志、
//     外加每帧一次格式化，与"尺寸是否抖动"无关。
//     ★ 本段**不修**那条（它属 §5 的失败分支与 build_create_flags 的调用点，另案处理），
//       缓存也治不了它 —— 缓存能省的只是它顺带调到的选档（见下）。写在这里是要让读者知道
//       "为什么这里必须缓存"，同时知道**还有一个缓存覆盖不到的每帧成本**。
//   但"是不是每帧"是调用方保证，不是本段能保证的 ⇒ 仍**必须**加缓存：
//   六次回调 + 每次若干次 Set/Get 不该在尺寸抖动时重复做。缓存键 = display 宽高
//   （查询的输入只有 display 尺寸与档位；render 尺寸只用于"挑哪一档"，不进查询输入）。
//   ⇒ 同一 (dw, dh) 下六档区间只查一次，之后每次选档只是一次整数比较。

// 独立查询对象（不与 g_params 共用，见上）。
NVSDK_NGX_Parameter *g_query_params = nullptr;
// 本对象是不是**我们自己要来的独立对象**（决定 shutdown_all 里要不要 Destroy）。
// ★ 单独一个标志而不是"g_query_params != g_params"：后者在两者都为 nullptr 时恒等，
//   把"还没建"错当成"共用"，随后就可能对 g_params 调 Destroy。
bool g_query_params_owned = false;
// 查询对象**确定性地建不起来**的原因（non-null ⇒ 不再尝试）。为什么需要这个粘滞位：
//   选档链不只在建 feature 时被调 —— dispatch 的 feature_create_failed 分支里，
//   make_feature_input_key 会**每帧**调一次 resolve_create_quality（那时本来就要
//   return false，但仍然是每帧）。若失败时每帧都重调一次 g_get_caps，就把一个纯查找
//   变成了每帧一次 NGX 入口调用 —— AGENTS.md §二.5 的形态。
//   ⇒ 失败一次即记下原因、永不再试，直到 shutdown_all 把整套状态清掉（换设备/换 provider
//     是唯一值得重试的时机）。
// 2026-11-18：新增 "get_caps_crash"（厂商入口抛异常，见 ensure_query_params 的 SEH 守卫）。
const char *g_query_params_fail = nullptr;   // "no_entry" / "no_params" / "shared_singleton" / "get_caps_crash"

// 六档区间的缓存。key 只用 display 宽高：查询输入 = (Width=display, Height=display, 档位)，
// 与 render 尺寸无关（render 只决定"选哪档"）。尺寸变化才重查。
//
// ★★ render 不进键，因为**它不是查询输入**（2026-11-13 补记，防后人"好心修坏"）：
//    区间只随 display 尺寸与档位变化；render 变了不需要重查，也不会因此拿到过期选档 ——
//    resolve_create_quality 每次都拿**当前** render 尺寸重新跑一遍 pick_quality_from_ranges，
//    所以 render 一变，选档结果当场就变。
//    ⚠️ 因此**不要**把键改成四元组 (rw, rh, dw, dh)：那会让每次渲染精度变化（含逐帧抖动）
//       都使整批缓存失效、六档回调重查一遍 —— 正是本缓存要消除的成本。
//
// ★★ 本文件里有两级**不同**的"粘滞失败"，不要混为一谈（2026-11-13 补记）：
//    ① 本结构的 q[]/fails = **半粘滞**：refresh_optimal_ranges 里 c.valid 是**无条件**置 true
//       （不看成功性），fails 同时用于缓存命中路径反算 ranges_ok ⇒ 一旦首查六档全失败，只要
//       display 尺寸不变，就一直命中缓存、一直回退比例表，**不会重试**；直到尺寸再变才重查一次。
//    ② g_query_params_fail（下方）= **真粘滞**：查询对象本身建不起来（入口缺失 / 返回空 /
//       单例共享），记下原因后全局永久放弃，直到 shutdown_all 才清。
//    ⇒ 两者后果不同：①是"这一组 display 尺寸下没有区间可用"（换尺寸即可恢复），
//      ②是"本进程内彻底不查了"（换尺寸也没用）。
struct OptimalRangeCache
{
    bool          valid = false;
    std::uint32_t dw = 0, dh = 0;
    int           fails = 0;                       // 本批查询里失败的档位数（日志 + 反算 ranges_ok 用）
    ngx_param_map::RangeQuery q[ngx_param_map::kPerfQualityCount] {};
};
OptimalRangeCache g_pq_range_cache;

// 档位枚举与纯映射层的对齐（编译期）。ngx_param_map::PerfQuality 是一份副本，
// 一旦 NGX 头升级改了枚举顺序/取值，构建直接失败而不是运行期静默错位。
static_assert(static_cast<int>(ngx_param_map::PerfQuality::MaxPerformance)
                  == NVSDK_NGX_PerfQuality_Value_MaxPerf, "PerfQuality 整数值与 NGX 头不一致");
static_assert(static_cast<int>(ngx_param_map::PerfQuality::Balanced)
                  == NVSDK_NGX_PerfQuality_Value_Balanced, "PerfQuality 整数值与 NGX 头不一致");
static_assert(static_cast<int>(ngx_param_map::PerfQuality::MaxQuality)
                  == NVSDK_NGX_PerfQuality_Value_MaxQuality, "PerfQuality 整数值与 NGX 头不一致");
static_assert(static_cast<int>(ngx_param_map::PerfQuality::UltraPerformance)
                  == NVSDK_NGX_PerfQuality_Value_UltraPerformance, "PerfQuality 整数值与 NGX 头不一致");
static_assert(static_cast<int>(ngx_param_map::PerfQuality::UltraQuality)
                  == NVSDK_NGX_PerfQuality_Value_UltraQuality, "PerfQuality 整数值与 NGX 头不一致");
static_assert(static_cast<int>(ngx_param_map::PerfQuality::Dlaa)
                  == NVSDK_NGX_PerfQuality_Value_DLAA, "PerfQuality 整数值与 NGX 头不一致");

// 归还独立查询对象。幂等。
static void release_query_params()
{
    // ★ 顺序：先判 owned 再 Destroy，最后清标志。任何一条路径漏清标志都会导致
    //   下一次 shutdown_all 对已释放的指针再 Destroy 一次。
    //
    // 2026-11-18：改走 SEH 守卫（§3.4.0）。厂商 DLL 是第三方实现，AV 会带走整进程；
    //   发布构建无 /EHsc ⇒ 异常无人接住。（shutdown_all 里那条"2026-11-13 残余风险"
    //   已记：外部 provider 的 DestroyParameters 在设备刚丢失的时刻未实测过。）
    // ★ 异常码的**读取点**在下面那个 if 里：真接住异常时打一条 release_crash，与另外四处
    //   guarded_release 的 where= 写法同形。释放不在每帧路径上（只在 shutdown_all 里调），
    //   故不加闸门；rc 也不进任何失败计数（见 §3.4.0 的「异常码去哪了」）。
    // ★★ 接住异常后**继续往下清指针**：释放失败不得影响状态机 —— 若因为"释放崩了"就
    //   保留 g_query_params，下一个使用点会拿着一个已失效的对象去查询，而 shutdown_all
    //   的幂等契约也会被破坏（下一次还会再 Destroy 一次同一个指针）。
    //   这与既有的"进程没死就继续"语义一致。
    if (g_query_params != nullptr && g_query_params_owned)
    {
        unsigned long destroy_crash = 0;
        (void)guarded_destroy(g_query_params, &destroy_crash);
        if (destroy_crash != 0)
            log_ngx_error(L"ngx_core release_crash where=destroy_query_params ex=0x%08X",
                          static_cast<unsigned>(destroy_crash));
    }
    g_query_params = nullptr;
    g_query_params_owned = false;
    // ★ 粘滞失败原因也一并清：本函数只在 shutdown_all 里调用（设备级关停），
    //   而换设备/换 provider 正是唯一值得重新尝试建立查询对象的时机。
    g_query_params_fail = nullptr;
}

// 确保独立查询对象就绪。返回 false ⇒ 本次选档走回退路径（**不降级可用性**）。
// 失败原因一次性记在 *why 里（只在调用点需要日志时传，避免热路径构造字符串）。
static bool ensure_query_params(const char **why)
{
    if (g_query_params != nullptr)
        return true;
    // ★ 粘滞失败：一次失败之后不再重试（见 g_query_params_fail 的注释）。
    //   本分支是**每帧**可能走到的路径，所以必须是"读一个指针然后返回"。
    if (g_query_params_fail != nullptr)
    {
        if (why) *why = g_query_params_fail;
        return false;
    }
    if (ngxprobe::entries().get_caps == nullptr)
    {
        g_query_params_fail = "no_entry";
        if (why) *why = g_query_params_fail;
        return false;
    }

    // 2026-11-18：改走 SEH 守卫（§3.4.0）。这是**选档路径**上的厂商调用 —— 首帧
    //   （以及设备重建后第一次选档）就会走到，同样是"AV 带走整进程 + 发布构建无 /EHsc"。
    // ★ 异常码的**读取点**有两处，各管一件事，缺一不可：
    //   ① 数值：下面 if 里直接打一条带 ex=0x%08X 的行（2026-11-18 审核 MINOR-1 补）。
    //      为什么不能只靠 ②："get_caps_crash" 这个字符串只有**布尔语义**，
    //      从日志里分不清 0xC0000005（AV）与其它异常码，而两者的处置完全不同。
    //      代价可控：紧接其后就置粘滞位 ⇒ 每进程至多一条，不是每帧日志。
    //   ② 原因：同时记成粘滞失败原因（与上面 "no_entry" 分支同一形态），
    //      经本函数的 *why 出参交回调用方，落点在 ensure_init 第 10b 步的
    //      ngx_core pq_query_params ok=0 reason=%hs 行（Error 级）。
    //      保留它的理由：选档回退的**决策依据**要与另外三个粘滞原因同口径（§五.6），
    //      否则读日志的人无法判断本次回退是哪一类建不起来。
    // ★ 粘滞失败 ⇒ 之后每帧只读一个指针就返回，不会每帧重调到会崩的入口
    //   （§二.5 热路径红线；理由同 g_query_params_fail 的注释）。
    // ★ 走既有回退路径：返回 false ⇒ refresh_optimal_ranges 返 0 ⇒ 选档回退比例表，
    //   **不降级可用性**。
    NVSDK_NGX_Parameter *qs = nullptr;
    unsigned long caps_crash = 0;
    const NVSDK_NGX_Result rc = guarded_get_caps(&qs, &caps_crash);
    if (caps_crash != 0)
    {
        // 2026-11-18（审核 MINOR-1）：把**异常码数值**打出来，而不是只留一个布尔语义。
        //   理由：另外 5 处 crash 码都带 ex=0x%08X，只有这里退化成字符串原因，
        //   排查时就分不清 0xC0000005（AV）与其它异常码 —— 而两者的处置完全不同。
        // ★ 紧接其后就置粘滞位 ⇒ 本行**每个进程至多一条**，不违反 §二.5 热路径红线：
        //   之后每次 ensure_query_params 都在上头那个粘滞分支直接返回，走不到这里。
        log_ngx_error(L"ngx_core get_caps_crash where=query_params ex=0x%08X",
                      static_cast<unsigned>(caps_crash));
        g_query_params_fail = "get_caps_crash";
        if (why) *why = g_query_params_fail;
        return false;
    }
    if (rc != NVSDK_NGX_Result_Success || qs == nullptr)
    {
        g_query_params_fail = "no_params";
        if (why) *why = g_query_params_fail;
        return false;
    }
    // ★★ 单例实现（返回的就是 g_params）⇒ 在它上面查询会污染 CreateFeature 的
    //    Width/Height。判为不可用、走回退，**绝不**为了拿到区间去改共享对象。
    if (qs == g_params)
    {
        g_query_params_fail = "shared_singleton";
        if (why) *why = g_query_params_fail;
        return false;
    }
    g_query_params = qs;
    g_query_params_owned = true;
    return true;
}

// 照抄 NVSDK_NGX_DLSS_GET_OPTIMAL_SETTINGS 的逻辑（third_party/ngx/nvsdk_ngx_helpers.h:65-114）。
// 为什么自己重写而不 include 那个头：它末尾 include 了 nvsdk_ngx_helpers_d3d.h /
// _cuda.h，这两个文件不在本仓库的 third_party/ngx/ 里（tools/Fetch-NgxHeaders.ps1 只取
// defs/params），vendor 进来会连带一串编译错误。逻辑只有 ~40 行，照抄即可。
//
// 与上游的**唯一差异**（逐条声明，便于日后对照）：
//   ① 上游用 NVSDK_NGX_Parameter_GetVoidPointer / SetUI / SetI 这些 C 导出；本仓库
//      不链 NVSDK_NGX_*.lib（只用 GetProcAddress 拿 D3D11_* 十个入口），调 C 导出会
//      变成 __imp_ 未解析 ⇒ 改用 NVSDK_NGX_Parameter 的**虚函数**：
//      Get(name, void**) / Set(name, unsigned) / Set(name, int) / Get(name, unsigned*) /
//      Get(name, float*)。语义一一对应（见 nvsdk_ngx_params.h:53-74 的接口定义）。
//   ② 上游不检查每次 Get 的返回值；这里记录最后一次的 rc 并在退化区间上返回失败
//      （宁可不选该档，也不要拿 0 当区间 —— 那会被判成"不包含"，等价于静默降档）。
//   ③ 不再取回 Sharpness：原实现取回后也不使用（出参恒为 nullptr），2026-12-04 连同出参一起删除。
static bool query_dlss_optimal_range(NVSDK_NGX_Parameter *p,
                                     std::uint32_t display_w, std::uint32_t display_h,
                                     int perf_quality,
                                     ngx_param_map::RenderRange *out)
{
    if (p == nullptr || out == nullptr)
        return false;

    // 2026-11-24（T2a）：本函数的 12 处虚表调用 + 1 处厂商回调共用这一个出参。
    //   SDS §2.4：必须复用同一个局部量，不要每个调用点各声明一个。
    NgxGuardResult gr {};

    // Get(void**) ⇒ get_ptr（params.h:71）。键名与出参逐字不动。
    void *callback = nullptr;
    const NVSDK_NGX_Result cb_rc =
        ngxguard::get_ptr(p, NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &callback, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, gr);
    if (cb_rc != NVSDK_NGX_Result_Success)
        return false;
    // 空指针 = DLSS 运行时过旧 / 用错了参数对象来源（上游注释：改用 GetCapabilityParameters）。
    if (callback == nullptr)
        return false;

    // 用户选择的输出尺寸（= 游戏 display 尺寸），不是 render 尺寸。
    // display_w/display_h 的 kind 是 u32（表项 kParamWidth / kParamHeight）；值类型由表项决定，不符即编译期被 static_assert 拦住。
    ngxguard::set_typed<ngxguard::kParamWidth>(p, display_w, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_Width, gr);
    ngxguard::set_typed<ngxguard::kParamHeight>(p, display_h, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_Height, gr);
    // perf_quality 是本函数的形参 `int perf_quality`；表项 kParamPerfQualityValue 的 kind 是 i32 ⇒ 值类型必须是 int。
    //   迁前写错值类型只会静默隐式转换成另一个槽且编译零告警；现在值类型必须是 int，写成 unsigned 编译期即报错。
    ngxguard::set_typed<ngxguard::kParamPerfQualityValue>(p, perf_quality, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_PerfQualityValue, gr);
    // 老版本 DLSS DLL 仍会读这个键（上游注释原文：Some older DLSS dlls still expect this value），故不能省。
    // 字面量 0 的类型是 int，与表项 kParamRtxValue 的 i32 一致（与改动前的 Set(int) 同一槽）。
    ngxguard::set_typed<ngxguard::kParamRtxValue>(p, 0, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_RTXValue, gr);

    const auto cb = reinterpret_cast<PFN_NVSDK_NGX_DLSS_GetOptimalSettingsCallback>(callback);
    // 2026-11-24（T2a / B1）：cb(p) 是**厂商函数指针**，它自己还会回头调 p 的 Set/Get，
    //   与虚表调用同类 ⇒ 必须走 guarded_optimal_cb（SDS §2.2a）。
    //   键名取「回调是从哪个键取回来的」，用于把命中行归因到本调用点。
    const NVSDK_NGX_Result rc = ngxguard::guarded_optimal_cb(cb, p, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, gr);
    if (rc != NVSDK_NGX_Result_Success)
        return false;

    // optimal：先取值，再作为 max/min 的默认值（兼容不带 Dynamic.* 的老 DLL）。
    unsigned int ow = 0, oh = 0;
    // ow/oh 走表项 kParamOutWidth/kParamOutHeight（kind u32）；mx*/mn* 是非表名键、仍手写 get_u32。
    // ★ 原先是同一个 if 的两个短路条件，这里拆成两条独立语句：每个包装入口都会先把 gr
    //   清零（NgxParamGuard.h:157-163），共用一处语句时前一个调用的 trip 证据会被后一个
    //   抹掉，而 state 行是「本局发生过降级」的唯一记录（SDS §7③），不能丢。
    //   判据与顺序逐字保留：第一条失败即 return、第二条不会被调用 —— 与原短路语义相同。
    const NVSDK_NGX_Result ow_rc = ngxguard::get_typed<ngxguard::kParamOutWidth>(p, &ow, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_OutWidth, gr);
    if (ow_rc != NVSDK_NGX_Result_Success)
        return false;
    const NVSDK_NGX_Result oh_rc = ngxguard::get_typed<ngxguard::kParamOutHeight>(p, &oh, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_OutHeight, gr);
    if (oh_rc != NVSDK_NGX_Result_Success)
        return false;

    unsigned int mxw = ow, mxh = oh, mnw = ow, mnh = oh;
    (void)ngxguard::get_u32(p, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Width,  &mxw, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Width, gr);
    (void)ngxguard::get_u32(p, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Height, &mxh, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Height, gr);
    (void)ngxguard::get_u32(p, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Width,  &mnw, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Width, gr);
    (void)ngxguard::get_u32(p, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Height, &mnh, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Height, gr);
    // ★ 老 DLL 没有这四个键时 Get 返回失败，上面的初始化让 max=min=optimal（与上游同口径）。

    out->opt_w = ow; out->opt_h = oh;
    out->min_w = mnw; out->min_h = mnh;
    out->max_w = mxw; out->max_h = mxh;
    // 退化（任一维为 0 或 min>max）⇒ 判失败，让调用方回退而不是拿它当区间。
    if (out->opt_w == 0 || out->opt_h == 0 || out->min_w == 0 || out->min_h == 0 ||
        out->max_w == 0 || out->max_h == 0 ||
        out->min_w > out->max_w || out->min_h > out->max_h)
        return false;
    return true;
}

// 刷新六档区间缓存（只在 display 尺寸变化时真正查询）。
// 返回值 = 成功查到的档位数（0~6）；0 表示本次查询全失败 ⇒ 调用方必须回退。
static int refresh_optimal_ranges(std::uint32_t display_w, std::uint32_t display_h)
{
    OptimalRangeCache &c = g_pq_range_cache;
    if (c.valid && c.dw == display_w && c.dh == display_h)
        return ngx_param_map::kPerfQualityCount - c.fails;

    // 先把缓存置为不可用：查询期间任何提前返回都不会留下"上一次尺寸的区间"。
    c.valid = false;
    c.dw = display_w;
    c.dh = display_h;
    c.fails = ngx_param_map::kPerfQualityCount;
    for (int i = 0; i < ngx_param_map::kPerfQualityCount; ++i)
        c.q[i] = ngx_param_map::RangeQuery {};

    if (display_w == 0 || display_h == 0)
        return 0;
    // ★ 本行在查询对象**粘滞失败**后仍然每次都走到，但它已经退化成"读一个指针然后返回"
    //   （见 g_query_params_fail 的注释）—— 这是刻意的：把"要不要重试"的判据放在
    //   ensure_query_params 内部，调用方不必各自再记一遍状态。
    //   仍然成立的代价约束：区间缓存命中时**不会**走到这里（上方首行即返回）。
    if (!ensure_query_params(nullptr))
        return 0;

    int ok_count = 0;
    for (int i = 0; i < ngx_param_map::kPerfQualityCount; ++i)
    {
        ngx_param_map::RenderRange r {};
        if (!query_dlss_optimal_range(g_query_params, display_w, display_h, i, &r))
            continue;                        // 该档查询失败：q[i].ok 保持 false
        c.q[i].ok = true;
        c.q[i].range = r;
        ++ok_count;
        // 取证行：六档各一条，含区间与容差。Error 级（NgxLogLevel 默认 1 才看得到，
        // 本文件 §3.10.2 的约定：要验收的证据必须用 Error 级）。
        log_ngx_core(blog::Level::Error,
                     L"ngx_core pq_range pq=%d name=%hs dw=%u dh=%u "
                     L"opt=%ux%u min=%ux%u max=%ux%u tol=%ux%u",
                     i, ngx_param_map::perf_quality_name(i), display_w, display_h,
                     r.opt_w, r.opt_h, r.min_w, r.min_h, r.max_w, r.max_h,
                     ngx_param_map::range_upper_tolerance(r.max_w),
                     ngx_param_map::range_upper_tolerance(r.max_h));
    }
    c.fails = ngx_param_map::kPerfQualityCount - ok_count;
    // ★ 半粘滞（见 OptimalRangeCache 的注释）：本行**无条件**置位，即使上面六档全部失败也一样
    //   ⇒ 同一 display 尺寸下不再重试，一直回退比例表；尺寸一变才重来。
    //   fails 同时用于缓存命中路径反算 ranges_ok（kPerfQualityCount - fails），因此**参与判据**；
    //   改它等于改出口①的判据。
    c.valid = true;                          // ★ 只缓存"已经查过"这个事实，不缓存成功性
    return ok_count;
}

// 选档链：区间查询优先，任何异常都回退到既有的比例表 + 兜底。
// 形参顺序刻意与 NgxInstance 的字段顺序一致（rw, rh, dw, dh）—— 四个尺寸都是
// std::uint32_t，传反了编译器不报错，只能用命名与顺序来防。
// ★ 三个调用点（make_feature_input_key_from、create_feature 的 Set、diag_check_create_params
//   的回读校验）**必须**都调本函数，否则期望值与实际写入值不同源 => set_mismatch 误报。
//   本函数是**纯函数式**的：不写 g_params、不改实例、不碰资源与生命周期；
//   三条出口的判据全在 ngx_param_map::decide_create_quality（纯函数层，有单测）。
static int resolve_create_quality(std::uint32_t render_w, std::uint32_t render_h,
                                  std::uint32_t display_w, std::uint32_t display_h,
                                  bool log_decision)
{
    const int ranges_ok = refresh_optimal_ranges(display_w, display_h);
    const ngx_param_map::QualityDecision d = ngx_param_map::decide_create_quality(
        g_pq_range_cache.q, ngx_param_map::kPerfQualityCount, ranges_ok, render_w, render_h,
        display_w);

    if (!log_decision)
        return d.pq;

    switch (d.path)
    {
    case ngx_param_map::QualityPath::ratio_query_unavailable:
        log_ngx_core(blog::Level::Error,
                     L"ngx_core pq_select mode=ratio pq=%d r=%ux%u d=%ux%u reason=query_unavailable",
                     d.pq, render_w, render_h, display_w, display_h);
        break;
    case ngx_param_map::QualityPath::ratio_no_interval:
        log_ngx_core(blog::Level::Error,
                     L"ngx_core pq_select mode=ratio pq=%d r=%ux%u d=%ux%u "
                     L"reason=no_interval ranges_ok=%d",
                     d.pq, render_w, render_h, display_w, display_h, ranges_ok);
        break;
    case ngx_param_map::QualityPath::interval:
        // pq= 是验收字段（必须与写进参数袋的值一致）；picked= 是区间查询的原始结论，
        // 两者不同即说明被兜底改写；rewrite= 说明改写是「做了」还是「被区间否证后放弃」。
        // ★ rewrite=skipped_target_out_of_range 时 pq= 会等于 picked=，这不是漏改写。
        log_ngx_core(blog::Level::Error,
                     L"ngx_core pq_select mode=interval picked=%d picked_name=%hs pq=%d pq_name=%hs "
                     L"r=%ux%u d=%ux%u tol=%ux%u ranges_ok=%d rewrite=%hs",
                     d.picked, ngx_param_map::perf_quality_name(d.picked),
                     d.pq, ngx_param_map::perf_quality_name(d.pq),
                     render_w, render_h, display_w, display_h, d.tol_w, d.tol_h, ranges_ok,
                     d.rewrite);
        break;
    }
    return d.pq;
}

// 3.8.3：v1 六档全设同一值（等价于 OptiScaler 的 RenderPresetForAll）。
// v <= 0 直接 return，六个键一个都不设 —— 语义是「交给 NGX」，不是「默认预设」。
// ⚠️ 2026-11-14（专项审查：早退是否该跳过副作用）：这里**不需要**像
//   resolve_backend_auto 那样加 resolved 出参。理由：
//   · g_params 是进程级单例且从不 Reset()（§3.9.5），所以从 v=12 改成 v=0 时旧键值会残留；
//   · 但 g_render_preset 只在 load_config 读一次、进程内不变 ⇒ 「运行期改值」不可达；
//   · 若将来支持热重载，必须改成「v<=0 时显式 Set 回 0」而不是 return，否则会残留。
//   这里只留说明，不改代码（§一.3：不混入无关改动）。
// 2026-12-25（OSD DLSS 预设热切换）：若此前写入过非 0 预设，v<=0 时显式写回 0（NVSDK_NGX_DLSS_Hint_Render_Preset_Default），
// 防止进程级单例 g_params 残留旧预设。
static void apply_render_preset(int v)
{
    if (v <= 0 && !g_preset_ever_written)
        return;
    g_preset_ever_written = true;
    const int val = (v > 0) ? v : 0;
    NgxGuardResult gr {};
    ngxguard::set_typed<ngxguard::kParamPresetDLAA>(g_params, val, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, gr);
    ngxguard::set_typed<ngxguard::kParamPresetQuality>(g_params, val, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, gr);
    ngxguard::set_typed<ngxguard::kParamPresetBalanced>(g_params, val, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, gr);
    ngxguard::set_typed<ngxguard::kParamPresetPerformance>(g_params, val, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, gr);
    ngxguard::set_typed<ngxguard::kParamPresetUltraPerformance>(g_params, val, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, gr);
    ngxguard::set_typed<ngxguard::kParamPresetUltraQuality>(g_params, val, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, gr);
}

// 2026-11-13 增（§5）：算出"这一次 CreateFeature 用的输入 key"。
//
// ★ 调用点只有两处，且都在**已经注定要失败/已经在失败状态**的路径上：
//   ① create_feature 失败时（记录 key）；
//   ② dispatch 里 feature_create_failed 为真时（比较 key）。
//   正常成功路径（每帧建好 feature 后继续）**不调用本函数** —— 这是刻意的：
//   build_create_flags 会打一条 Error 级 ngx_hdr_decision 行，放在每帧路径上
//   就是日志洪水 + 每帧格式化开销（AGENTS.md §二.5，错误 #9）。
//
// ★ 这里的取值口径必须与 create_feature 里真正 Set() 进 NGX 的那些值**逐项同源**，
//   否则会出现"key 没变但参数变了"或反之 ⇒ 重试判据失效：
//   · perf_quality：就是 create_feature 第 4 项那个表达式（先 render 后 display）；
//   · create_flags / is_hdr：取自**同一次** build_create_flags(color_fmt) 求值，
//     保证两字段互相一致（见 CreateFlagsEval 的"一次求值、多处取用"注释）；
//   · color_fmt 用调用方传进来的 inst.color_fmt（= 本帧实际参与 Set 的那份）。

// 从**已有的**一次 CreateFlagsEval 求值构造 key —— 供 create_feature 失败路径复用：
//   那里已经为 Set() 调过一次 build_create_flags（存进 flag_eval），再调一次会多打一条
//   ngx_hdr_decision（Error 级）、且两次求值之间 g_hdr_mode / g_config_warn 若被配置重读
//   改写（CreateFlagsEval 的注释记过这个"M2 同族"的撕裂风险），两份结果就会不同。
//   所以失败路径必须走本重载，**不要**在那里另调一次。
static CreateFeatureInputKey make_feature_input_key_from(const NgxInstance &inst,
                                                         const CreateFlagsEval &ev)
{
    CreateFeatureInputKey k;
    k.render_w      = inst.rw;
    k.render_h      = inst.rh;
    k.display_w     = inst.dw;
    k.display_h     = inst.dh;
    // 2026-11-13：本字段的口径 = "create_feature 实际 Set 进 NGX 的那个值"。
    //   本次改动把选档换成 resolve_create_quality（区间查询 → 回退比例表 → 兜底），
    //   这里若继续用旧的 perf_quality_for_create(quality_from_ratio(...))，key 里记的
    //   pq 就**不是**实际写进去的那个 ⇒ 区间查询选了别的档时 key 判据看不到变化
    //   （key 相同 ⇒ 不重试）。⇒ 与 create_feature 走同一个函数。
    // ★ log_decision=false：失败路径不重复打 pq_select（决策已在 create_feature 里打过），
    //   且区间查询有缓存 ⇒ 这里通常不触发任何 NGX 调用。
    k.perf_quality  = resolve_create_quality(inst.rw, inst.rh, inst.uw, inst.uh, false);
    k.render_preset = g_render_preset.load(std::memory_order_acquire);
    k.create_flags  = ev.flags;
    // 2026-11-13（独立审查第 5 条）：**格式也是 CreateFeature 的输入**，必须进 key。
    //   反例：后缓冲 R10G10B10A2 → R16G16B16A16_FLOAT。两态化后 IsHDR 只由 NgxHdr 决定，
    //   格式怎么变它都不动（NgxHdr=0 时两个格式都是 SDR），create_flags 也就不变
    //   ⇒ 旧 key 判"相同"⇒ 该重试的自愈被漏掉。
    //   格式另外还决定资源池按什么建（create_pool 直接读 inst.color_fmt/output_fmt），
    //   所以它对本判据是"实打实的输入"，不是旁证。
    //   ★ 取 inst 的字段而不是形参：与 create_feature 里 Set() 的取值来源同源
    //     （那里也是 inst.color_fmt）。DXGI_FORMAT 在这里转 int，保持本 key 零 D3D 依赖。
    k.color_fmt     = static_cast<int>(inst.color_fmt);
    k.output_fmt    = static_cast<int>(inst.output_fmt);
    k.is_hdr        = ev.is_hdr;     // ★ 取 resolve_is_hdr 的决策（ev.is_hdr 与 build_create_flags 同源）
    return k;
}

static CreateFeatureInputKey make_feature_input_key(const NgxInstance &inst,
                                                    DXGI_FORMAT color_fmt)
{
    // 只在失败判据路径（dispatch 的 feature_create_failed 分支）调用 ——**每帧一次**。
    //
    // ★★ 2026-11-13（独立审查第 3 条）：log_decision=false **必须**传。
    //   本函数在"白名单 rc 已锁存"状态下每帧被调一次（dispatch 的
    //   feature_create_failed && feature_fail_key_valid 分支），而 build_create_flags
    //   原先无条件打一条 Error 级 ngx_hdr_decision ⇒ 一旦锁存就是每帧一条 Error 日志
    //   外加每帧一次格式化（AGENTS.md §二.5 热路径红线、错误 #9）。
    //   ⇒ 只关日志、**不关计算**：flags 仍每次重算，所以绝不可能漏判 flags 变化
    //     （那正是本 key 存在的意义）。
    //
    // ★ 取值来源与 create_feature 的 Set 路径**同源**：两边都走 build_create_flags，
    //   只是这一路静默。两处若哪天改成"一处走 flags_input_bits、一处走 build_create_flags"，
    //   就会重新引入 M2 那类"判据与决策不同源"的缺陷 —— 不要那样改。
    return make_feature_input_key_from(inst, build_create_flags(color_fmt, false, inst.pq_linear_active));
}

// ============================================================================
// 2026-11-28（NgxZeroCopy / 计划 v2 判据）：NGX 输入与输出的**零拷贝判据**
//
// 目的：把每帧两条整纹理 CopyResource（实机 E2 中位合计 64.7 µs/帧 = 153 fps 下 0.99%，
//   输入 13.3 µs @1080p / 输出 51.4 µs @4K）换成「NGX 的 Color 直接读游戏 in.color、
//   Output 直接写游戏 in.output_target」。收益上限就是这两个数，所以本函数只做判据：
//   任何一条不成立 ⇒ **该方向**退回池纹理 + 拷贝（fail-open，绝不让 NGX 失效）。
//
// ★★ 判据单源（计划 R-7）：本函数**每帧只在 dispatch 里调用一次**，结果写进
//   NgxInstance 的 zc_in_ok / zc_out_ok / zc_reason_*，四个使用点只读不判：
//     ① 第 7 步输入拷贝是否跳过；② 第 10 步输出回写是否跳过；
//     ③ create_feature 的 Color/Output 两个 set_tex；④ eval 的 Color/Output 两个 set_tex
//     （D1：两处一起切，用同一份决策 —— 否则两处指向不同纹理必然错图）。
//   禁止在任何使用点再判一次：两套判据必然漂移，而漂移的形态是**静默错图** ——
//   「拷贝跳过了但 NGX 用的是池纹理」⇒ 黑帧；「NGX 用游戏纹理但拷贝也做了」⇒ 白做 65 µs。
//
// ★★ 键=0 时**零新增 D3D 调用**（计划 R-11 是「零 D3D 调用」，不是「零日志」）：首行直接
//   return，OMGetRenderTargets / GetDevice 全部不发生。审核会 grep 每个 OMGetRenderTargets
//   调用点确认都在条件内，故下面那一处前面有 zero_copy_requested() 早退 + 逐方向条件。
//
// 判据（计划 v2 的 13 条，逐条对应）：
//   ① 键=1（zero_copy_requested）；② 解析后的后端 = ngx（ffx::backend()，**不是** ini 原文）；
//   ③ 非 passthrough；④ 两张纹理非空；⑤ GetDevice() == g_device（NGX 的 feature 绑在它上面）；
//   ⑥ 两张不是同一张资源（同一资源同时当 Color 与 Output 是 UB）；
//   ⑦ Usage=DEFAULT / CPUAccessFlags=0 / MiscFlags ∈ {0, 0x802}；
//   ⑧ MipLevels=1 / ArraySize=1 / SampleDesc.Count=1 / SampleDesc.Quality=0；
//   ⑨ 尺寸 == 池纹理尺寸（颜色用 inst.rw/rh，输出用 inst.dw/dh）；
//   ⑩ 逐字段与池纹理等价（格式 == inst.color_fmt / inst.output_fmt）；
//   ⑪ 颜色需要 SRV 位；⑫ 输出需要 UAV 位（BindFlags 允许超集）；
//   ⑬ 颜色不在当前 OM 绑定集合里（见下）。
//
// ★★ 判据 ⑬ 只对**颜色**方向成立（计划修订：原稿对输出也要求「不在 OM 集合」，那条有致命
//   冲突，已删）。实测事实：in.output_target 的**来源就是本 draw 绑定的那张 RTV** ——
//   Dx11FsrBridge.cpp 的 try_fb_upscale_draw 里 OMGetRenderTargets(4, bound_rtvs, …)
//   → bound_rtvs[output_rtv_slot] 的 GetResource 就是 sdk_in.output_target，从那里到
//   ffx::dispatch 之间没有任何 OMSetRenderTargets（NgxBackend.cpp 全文件此前零 OM 调用）。
//   若对输出也要求「不在 OM 集合」，这条判据在正常帧上**恒不成立** ⇒ used_out 永远 0、功能
//   零帧生效；而「在 OM 集合才解绑」的保护分支也就永远进不去 = 死代码。
//   ⇒ 输出方向**不做** OM 判据，改为 eval 前**每帧无条件**保存/解绑/恢复（见 dispatch 第 10b 步）。
//   颜色方向保留：颜色是 SRV 输入，正常情况下不该同时是 RTV；假拒绝只损失一半收益，方向安全。
//
// ★ 为什么颜色方向的 OM 查询**每帧**做（不做「指针变化才查」的缓存）：一次
//   OMGetRenderTargets(8)+9×Release 的实测量级是 ns 级（Dx11FsrBridge.cpp:9723 对
//   OMGetRenderTargets(2)+Release 的记录是 2.4 ns），相对省掉的 13.3 µs 有数千倍余量；
//   而缓存会带来「指针没变但绑定变了」的静默误判 —— 用 ns 换一个不可复现的错误不划算。
//   计划原文的缓存优化针对的是**输出保护**，该处已按修订改为每帧无条件执行。
//
// ★ 关于 MiscFlags 允许 0x802（计划修订，与 FfxZeroCopy 的交互）：FfxZeroCopy=1 时
//   桥在**创建期**给游戏纹理注入 D3D11_RESOURCE_MISC_SHARED | SHARED_NTHANDLE(= 0x802)，
//   见 Dx11FsrBridge.cpp 的 zc 注入分支。原判据写「MiscFlags==0」会让「两个键同开」这个
//   组合一律以 desc 理由拒绝零拷贝。注入只加共享标志、不改 BindFlags、不改内容，而 NGX 作为
//   **同设备 D3D11 消费者**不需要关心纹理是否 NT 共享 ⇒ 允许 0 或恰好 0x802，其余任何位仍拒绝。
// ============================================================================

// MiscFlags 判据：只允许 0 或恰好 0x802（理由见上段「与 FfxZeroCopy 的交互」）。
// 用「等于」而不是「是子集」：其它任何 MiscFlags（GENERATE_MIPS / TEXTURECUBE / BUFFER …）
//   都意味着这张纹理不是「普通 2D 单采样 RT」，语义上已经越界，放行只会把问题推到 NGX 内部。
static bool zc_misc_flags_ok(UINT misc)
{
    const UINT kInjected = static_cast<UINT>(D3D11_RESOURCE_MISC_SHARED |
                                             D3D11_RESOURCE_MISC_SHARED_NTHANDLE);
    return misc == 0u || misc == kInjected;
}

// 单方向判据（颜色/输出共用一个实现，差异全部由形参表达 ⇒ 两边不可能漂移）。
// 返回值：true = 该方向可用；false 时 *reason 写入原因（顺序即判据顺序）。
// ★ 检查顺序（与计划的原因清单同序）：desc → bind → format → size。
//   顺序固定是为了让同一帧的日志**可复现**：同样的输入必得同样的 reason。
static bool zc_texture_ok(const D3D11_TEXTURE2D_DESC &d,
                          std::uint32_t want_w, std::uint32_t want_h, DXGI_FORMAT want_fmt,
                          UINT need_bind, const wchar_t **reason)
{
    // ⑦：必须是普通 DEFAULT 纹理 + 无 CPU 访问 + MiscFlags ∈ {0, 0x802}
    if (d.Usage != D3D11_USAGE_DEFAULT || d.CPUAccessFlags != 0u || !zc_misc_flags_ok(d.MiscFlags))
    {
        *reason = L"desc";
        return false;
    }
    // ⑧：单 mip / 单 array / 单采样且 Quality==0（NGX 不接受 MSAA；池纹理也是这个形状）
    if (d.MipLevels != 1u || d.ArraySize != 1u || d.SampleDesc.Count != 1u ||
        d.SampleDesc.Quality != 0u)
    {
        *reason = L"desc";
        return false;
    }
    // ⑪ / ⑫：该方向需要的绑定位（**允许超集**：游戏纹理常同时是 RTV，那不影响）
    if ((d.BindFlags & need_bind) != need_bind)
    {
        *reason = L"bind";
        return false;
    }
    // ⑩：格式必须与池纹理逐字段等价（池纹理就是按它建的 ⇒ 这是「同一形状」的直接证据）。
    // ★ 注意：本分支目前**不可达** —— 第 5 步的重建判据已强制池纹理格式与游戏 desc 相同
    //   （相同则不重建、重建则按 desc 建），故这里的 format 判据只是防御，不要把它当活证据
    //   写进验收报告（§三 #11 精神：不可达分支不能充当「已验证」）。
    if (d.Format != want_fmt)
    {
        *reason = L"format";
        return false;
    }
    // ⑨：尺寸必须与池纹理一致。用 inst.*（池纹理的真实尺寸）而不是 in.render_*/display_*：
    //   后者是**请求**，前者是**已建成的事实**，两者在动态分辨率边界上可能不同。
    if (d.Width != want_w || d.Height != want_h)
    {
        *reason = L"size";
        return false;
    }
    return true;
}

// ⑤：纹理必须属于本后端初始化时记下的**同一个**设备。
// 为什么必须单独查：NGX 的 feature 与 g_params 都绑在 g_device 上，把另一台设备的纹理塞进
//   参数袋是 UB，而失败形态是「静默错图」而不是报错（CreateFeature 连 nullptr 都不校验，
//   见 create_feature 的「偏离 2」）。本函数只多一次 GetDevice/Release（ns 级，且只在键=1 时）。
static bool zc_same_device(ID3D11Texture2D *tex)
{
    ID3D11Device *dev = nullptr;
    tex->GetDevice(&dev);
    const bool same = (dev != nullptr && dev == g_device.Get());
    if (dev != nullptr)
        dev->Release();
    return same;
}

// 颜色方向是否落在当前 OM 绑定集合里（判据 ⑬，**只对颜色**；理由见该块头注）。
// ★ 成对 Release：OMGetRenderTargets 给每个返回的视图都 AddRef 一次，漏一次就是每帧泄漏。
// ★ dsv 允许为 nullptr，只在非空时 Release。
static bool zc_color_in_om_set(ID3D11DeviceContext *ctx, ID3D11Texture2D *color)
{
    ID3D11RenderTargetView *rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] {};
    ID3D11DepthStencilView *dsv = nullptr;
    ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
    bool bound = false;
    for (ID3D11RenderTargetView *rtv : rtvs)
    {
        if (rtv == nullptr)
            continue;
        ID3D11Resource *res = nullptr;
        rtv->GetResource(&res);
        if (res != nullptr)
        {
            if (res == static_cast<ID3D11Resource *>(color))
                bound = true;
            res->Release();
        }
    }
    for (ID3D11RenderTargetView *rtv : rtvs)
    {
        if (rtv != nullptr)
            rtv->Release();
    }
    if (dsv != nullptr)
        dsv->Release();
    return bound;
}

// 判据求值：每帧一次，结果**写进实例**（决策缓存），四个使用点只读。
// 2026-11-30（阶段 2b A-6）+ 2026-12-06（M-6 拆分）：判定树已搬进 ngx_decide::zc_gate_config /
//   zc_gate_pointers / zc_decide_dir，本函数只剩
//   ① 采集事实（纯 bool）② 调纯函数 ③ 按返回值写实例字段（8 个宽串字面量逐字节不变）。
//   ★ 采集成序是硬约束，不是风格：zc_same_device 解引用纹理指针，只能在非空闸门之后调用；
//   zc_texture_ok / zc_color_in_om_set 是逐帧 D3D 调用：配置/指针闸门语义不变，不提前把返回值算好
//   当实参（仅输出侧在 downsample_needed 时短路跳过 zc_same_device 与 zc_texture_ok）。
static void zc_evaluate(const ffx::FrameInput &in, ID3D11DeviceContext *ctx,
                        const D3D11_TEXTURE2D_DESC &cdesc, const D3D11_TEXTURE2D_DESC &odesc,
                        NgxInstance &inst)
{
    // 步 1：先复位：任何一条不成立都必须留下与事实一致的原因，不允许残留上一帧的 ok/reason。
    inst.zc_in_ok      = false;
    inst.zc_out_ok     = false;
    inst.zc_reason_in  = L"off";
    inst.zc_reason_out = L"off";

    // 步 2：四个廉价读取各恰好一次（纯层不读任何 g_*）。★ 诚实标注（计划 v2.2/N-5）：零拷贝关闭时
    //   旧代码在第一条 return 就返回、不会读后三个；改成无条件读 = 净新增 1 次 relaxed atomic load +
    //   1 次跨 TU 调用 + 1 次 bool 读（三者都不含 D3D 调用，不违反零拷贝路径「每帧不新增 D3D 查询」的既有约束），但**未实机测量**。
    const bool zc_req         = zero_copy_requested();
    const bool zc_sticky      = g_zero_copy_disabled.load(std::memory_order_relaxed);
    const bool backend_is_ngx = (ffx::backend() == ffx::BackendKind::Ngx);
    const bool passthrough    = g_passthrough;

    // 步 3：第一级配置闸门（①–④）。off 同时承接「键=0」与「粘滞关闭」（旧代码两者都只 return、都不写
    //   reason ⇒ 复位四行写的 off 就是它们的最终值；合并是有意的，见头注）。
    const ngx_decide::ZcConfigFacts cfg_facts {
        .zc_requested       = zc_req,
        .zc_sticky_disabled = zc_sticky,
        .backend_is_ngx     = backend_is_ngx,
        .passthrough        = passthrough,
    };  // ★ 指定初始化器；成员换序 ⇒ error C5337（NgxDecisions.h 里已升级，见该处 #pragma）。
    const ngx_decide::ZcConfigGate cfg_gate = ngx_decide::zc_gate_config(cfg_facts);
    if (cfg_gate != ngx_decide::ZcConfigGate::pass)
    {
        if (cfg_gate == ngx_decide::ZcConfigGate::not_ngx)
        {
            inst.zc_reason_in  = L"not_ngx";
            inst.zc_reason_out = L"not_ngx";
        }
        else if (cfg_gate == ngx_decide::ZcConfigGate::passthrough)
        {
            inst.zc_reason_in  = L"passthrough";
            inst.zc_reason_out = L"passthrough";
        }
        return;
    }

    // 步 4：第二级纯指针闸门（⑤–⑥，判空 / 比较，无 D3D、无解引用）—— 只在配置闸门 pass 之后采集
    //   （2026-12-06 M-6：拆出独立纯函数，消除占位 false 与对配置闸门的重复求值）。
    const ngx_decide::ZcPointerFacts ptr_facts {
        .color_null  = (in.color == nullptr),
        .output_null = (in.output_target == nullptr),
        .same_tex    = (static_cast<const void *>(in.color) == static_cast<const void *>(in.output_target)),
    };
    const ngx_decide::ZcPointerGate ptr_gate = ngx_decide::zc_gate_pointers(ptr_facts);
    if (ptr_gate == ngx_decide::ZcPointerGate::null_tex)
    {
        inst.zc_reason_in  = L"null";
        inst.zc_reason_out = L"null";
        return;
    }
    if (ptr_gate == ngx_decide::ZcPointerGate::same_tex)
    {
        inst.zc_reason_in  = L"same_tex";
        inst.zc_reason_out = L"same_tex";
        return;
    }

    // 步 5：设备一致（逐方向：失败侧写 device；downsample_needed 时输出侧瞬态 device 随后被调用点覆写为 downsample）。
    // 2026-12-20：zc_same_device 会解引用纹理指针 ⇒ 必须排在非空闸门之后；downsample_needed 时短路跳过输出侧查询。
    const bool color_dev = zc_same_device(in.color);
    const bool out_dev   = !inst.downsample_needed && zc_same_device(in.output_target);

    // 步 6 颜色方向（⑦–⑬）：两行 && 短路保留原调用条件 —— zc_texture_ok 只在 color_dev 为真时才调；
    //   zc_color_in_om_set 只在 color_dev && desc_ok_in 时才调（OM 查询逐帧 D3D，多调一次就是多一组
    //   查询）。★ 不要改成「先算三个结果再传参」。
    const bool desc_ok_in = color_dev &&
        zc_texture_ok(cdesc, inst.rw, inst.rh, inst.color_fmt, D3D11_BIND_SHADER_RESOURCE,
                      &inst.zc_reason_in);
    const bool om_in = desc_ok_in && zc_color_in_om_set(ctx, in.color);
    const ngx_decide::ZcDir dir_in = ngx_decide::zc_decide_dir(color_dev, desc_ok_in, om_in);
    if (dir_in == ngx_decide::ZcDir::device)
        inst.zc_reason_in = L"device";
    else if (dir_in == ngx_decide::ZcDir::om_bound)
    {
        // ⑬ 颜色在 OM 集合里：拒绝。此时这张纹理正被当作 RTV 写，
        //   而 NGX 会把它当 SRV 读 —— 假拒绝只损失一半收益，方向安全。
        // ★ 已知未覆盖（与输出方向同理）：这里只查 OM，不查「是否同时被绑成 UAV」。若游戏
        //   把同一张纹理也绑成 UAV，NGX 的 SRV 读与那个 UAV 写并发属于未定义读。诊断构建有
        //   一条只记录不处置的取证行覆盖**输出**方向（`ngx_zero_copy uav_hit`）；颜色方向
        //   目前只有本行注释作为已知风险登记（本项未验证、无修复计划）。
        inst.zc_reason_in = L"om_bound";
    }
    else if (dir_in == ngx_decide::ZcDir::ok)
    {
        inst.zc_in_ok     = true;
        inst.zc_reason_in = L"ok";
    }
    // (dir_in == desc_fail：zc_texture_ok 失败时它已写好具体原因 desc/bind/format/size，此处不覆盖)

    // 步 6 输出方向（⑦–⑫；★ 没有 OM 判据：输出在 OM 集合里是常态，由第 10b 步解绑保护）。
    //   in_om_set 恒传 false —— 全文件 zc_color_in_om_set 只有颜色方向一处调用（账本按调用计数钉住）。
    const bool desc_ok_out = out_dev &&
        zc_texture_ok(odesc, inst.dw, inst.dh, inst.output_fmt, D3D11_BIND_UNORDERED_ACCESS,
                      &inst.zc_reason_out);
    const ngx_decide::ZcDir dir_out = ngx_decide::zc_decide_dir(out_dev, desc_ok_out, false);
    if (dir_out == ngx_decide::ZcDir::device)
        inst.zc_reason_out = L"device";
    else if (dir_out == ngx_decide::ZcDir::ok)
    {
        inst.zc_out_ok     = true;
        inst.zc_reason_out = L"ok";
    }
}

// 四个使用点共用的取纹理函数（D1）：create_feature 与 eval 的 Color/Output 必须取**同一个**
// 函数的结果，否则两处指向不同纹理 = 静默错图。把「用哪张」收敛到这两个函数，是判据单源
// （R-7）的最后一道结构保证 —— 使用点想"顺手判一下"都没有入口。
static ID3D11Texture2D *zc_color_tex(const NgxInstance &inst, const ffx::FrameInput &in)
{
    return inst.zc_in_ok ? in.color : inst.color.Get();
}

static ID3D11Texture2D *zc_output_tex(const NgxInstance &inst, const ffx::FrameInput &in)
{
    return inst.zc_out_ok ? in.output_target : inst.output.Get();
}
// 2026-11-13 增（§5）：CreateFeature 因**参数性 rc** 失败时，记录本次输入 key。
//
// ★ 唯一调用点：create_feature 的 rr != Success 分支、且 rr 命中白名单时。
//   另外两个置位点（no_params / null_resource）**刻意不调用** —— 见各自注释：
//   它们没有"输入 key"可言，记一份全 0 的 key 会在日志里制造假证据。
//   ⇒ 因此"是否允许重试"**状态**由 feature_fail_key_valid 单一表达（本函数恒置 true，
//     其余路径从不置位）。
//   ⚠️ 2026-11-13（独立审查第 2 条）：上面这句原写"不必再叠一个 retry_eligible 形参"
//      —— 该结论**只对状态成立、对日志不成立**，已部分推翻（原文保留，见下）。
//      · 状态侧**确实**不需要额外标志：feature_fail_key_valid 已经是唯一事实源，
//        再存一个 bool 就是两个可能漂移的副本。这条不变。
//      · 但**日志侧**需要它：docs/OPEN-ISSUES.md 的验收判据要求日志里能 grep 到
//        retry_eligible=1，而原代码没打这个字段 ⇒ 验收 grep 恒 0 命中。
//      ⇒ 现在把它作为**形参**传入，只用于日志；不参与任何判据，也**不**与
//        feature_fail_key_valid 并存为两个状态 —— 值由调用点按同一个条件算出来，
//        传进来的就是这个条件的真值，不是第二份存储。
//
// ★ 结构化字段，不拼长字符串：日志要能逐字段对账，且本条只在失败路径上打。
// ★ 本函数**不**决定是否置 g_release_all —— 那是调用点的事（白名单外的 rc 才置）。
//
// ⚠️ 2026-11-13（独立审查第 2 条）：**必须打 retry_eligible 字段**。
//   原实现没有这个字段，而验收步骤写着
//   「确认日志出现 create_feature key_fail … retry_eligible=1」—— 那条 grep 恒为 0 命中，
//   验收步骤永远"不通过"。这正是 AGENTS.md §三 #21 的形态：文档里的验收判据
//   与代码实际打出的字段对不上，而两边各自看都"没问题"。
//   ⇒ 修在代码侧（文档已按这个字段名写死了验收口径，改文档等于改验收标准）。
//
// ★ 为什么把 retry_eligible 做成**形参**而不是在格式串里写死 1：
//   本函数目前只有白名单那一个调用点（值恒 1），但"恒 1"是**调用点的性质**、
//   不是本函数的性质。写成形参后，将来若有第二个调用点（例如把某个环境性失败
//   也接进来观察），它必须显式说明自己是 0 还是 1 ⇒ 不会打出一行撒谎的日志。
//   这与本文件"单一事实源"的纪律一致：值从**做判据的那一处**传进来，不在这里猜。
static void record_feature_create_failure(NgxInstance &inst, const CreateFeatureInputKey &key,
                                          unsigned int rc, bool retry_eligible)
{
    inst.feature_fail_key       = key;
    inst.feature_fail_key_valid = true;
    inst.feature_fail_rc        = rc;
    inst.feature_fail_tick      = GetTickCount64();
    // ★ retry_eligible 放在行尾：docs 里的 grep 判据写成 "key_fail … retry_eligible=1"，
    //   中点号是通配语义 ⇒ 位置不敏感；但放在行尾更便于人眼对账（先看 key，再看判定）。
    // ★ 同时补 color_fmt / output_fmt（第 5 条新增的两个 key 字段）——
    //   "日志里能逐字段对账"是这条日志存在的理由，key 加了字段而日志不加
    //   就等于验收时看不见那个字段。
    log_ngx_error(L"ngx_core create_feature key_fail rw=%u rh=%u dw=%u dh=%u pq=%d preset=%d "
                  L"flags=0x%X hdr=%d cfmt=%d ofmt=%d rc=0x%X retry_eligible=%d",
                  key.render_w, key.render_h, key.display_w, key.display_h,
                  key.perf_quality, key.render_preset, key.create_flags,
                  key.is_hdr ? 1 : 0, key.color_fmt, key.output_fmt, rc,
                  retry_eligible ? 1 : 0);
}

// 3.8.1 七项参数 + create flags + 六个 preset 键。
// 签名保持 SDS 原样；资源一律从 inst 读（T-4 建池、T-5 保证调用时已就位）。
// 2026-11-13（独立审查第二轮 · 建议 6）：`create_feature` 的**出参 rc 哨兵值**。
//
// 为什么需要它：调用方要打"本次尝试真实的失败 rc"，而 `create_feature` 有两条**根本没
//   调用 NGX** 的失败路径（no_params / null_resource）—— 那时没有任何 rc 可言。
//   若让出参保持 0，日志里的 `new_rc=0x0` 会被读成"NGX 返回了 0"，那是**假证据**。
//   0xFFFFFFFF 不是合法的 NVSDK_NGX_Result（成功是 0x1，失败是 0xBAD0xxxx / 0xE*******），
//   因此可以无歧义地表示"本次没有走到 NGX 调用"。
static constexpr unsigned int kCreateFeatureRcNgxNotCalled = 0xFFFFFFFFu;

// ★ 2026-11-13（独立审查第二轮 · 建议 6）给 create_feature 增加**出参** `out_rc`（可为 nullptr）。
//   语义变化仅限于"多给调用方一个事实"：返回 bool 与全部既有分支**逐字不变**。
//   存在理由（缺陷原状）：dispatch 的重试结果日志曾取 `inst.feature_fail_rc`，而那个字段
//   **只有白名单 rc 才写**（见 record_feature_create_failure 的唯一调用点）⇒ 若重试那次
//   改成**非白名单** rc 失败，字段仍是上一次的旧值 ⇒ 日志里 `same=1` 恒真 ⇒
//   **描述了一种压根没发生的情况**（AGENTS.md §二.2：禁止日志/注释撒谎）。
//   要让日志说实话，只能由本函数把本次的真实 rc 交出来。
static bool create_feature(NgxInstance &inst, const ffx::FrameInput &in,
                           ID3D11DeviceContext *ctx, unsigned int *out_rc = nullptr)
{
    // 出参初值 = "NGX 没有被调用"。下面**只有**在 g_create 真正返回之后才覆盖它
    //   ⇒ no_params / null_resource 两条早退路径自动保持哨兵值，不需要各自再写一遍
    //   （少一个写入点就少一处会漏的地方）。
    if (out_rc != nullptr)
        *out_rc = kCreateFeatureRcNgxNotCalled;

    // 释放旧 handle。返回值【不处理】：handle 已失效时 NGX 返回失败，不影响后续 CreateFeature。
    // 不调 g_params->Reset()（3.9.5）—— 那会清掉 CreateFeature 设的 7 项。
    //
    // 2026-11-17（异常码此前只写到 thread_local 全局、无人读取）：改成局部量并在**接住异常时**
    //   打一条。不进失败计数 —— eval_fail_streak 的语义是"eval 连续失败"，混入释放失败会让
    //   "连续 3 次放手"的判据提前触发（§五.6：口径不能混）。释放不在每帧路径上，不闸门。
    release_feature_guarded(inst.feature, L"create_feature");

    // 偏离 1（防御，不改变正常路径）：g_params / g_create 为 null 只可能是 ensure_init
    //   从未成功（T-5 的接线前提不成立）=> 直接失败，不空指针崩溃。
    if (g_params == nullptr || ngxprobe::entries().create == nullptr)
    {
        log_ngx_error(L"ngx_core create_feature ok=0 preset=%d reason=no_params", g_render_preset.load(std::memory_order_relaxed));
        inst.feature_create_failed = true;
        // 2026-11-13（§5）：**本置位点不记录 key、也不参与 key 变化重试**。
        //   理由：no_params 的根因是 ensure_init 从未成功（g_params/g_create 为空），
        //   那是**环境性**失败、与本节说的"输入 key"无关；写一份 key 只会误导后续排查
        //   （看起来像"参数性问题可自愈"）。retry_eligible 因此恒为 0。
        //   g_release_all 照旧置位 ⇒ 维持 S-81 原语义。
        // ★ 刻意**不**调 record_feature_create_failure：本路径没有"输入 key"可言
        //   （g_params/g_create 为空，CreateFeature 根本没被调用）。若为了日志整齐
        //   记一份全 0 的 key，日志里会出现 rw=0 rh=0 dh=0 这种**看起来像真 key** 的行
        //   —— 那正是 AGENTS.md §二.2 禁止的"制造错误证据"。上面的 ok=0 行已经
        //   用 reason=no_params 说明了原因，信息不缺。
        //   ⇒ feature_fail_key_valid 保持 false ⇒ dispatch 的 key_changed 恒假 ⇒ 不重试。
        g_release_all.store(true, std::memory_order_relaxed);
        return false;
    }

    // 偏离 2（T-3 强制要求，E1 实测）：NGX 的 CreateFeature 完全不校验 resource 参数 ——
    //   四个纹理全传 nullptr 仍返回 0x1 Success 并给出有效 handle。若 T-5 接线出错，
    //   本函数会打出一条 ok=1 的假成功日志，而后续 EvaluateFeature 的失败码无法区分
    //   「参数错」还是「资源空」（同源证据：EvaluateFeature 对这两类失败共用同一个失败码，无法据码反推）。
    //   => 四资源各做一次显式空判；缺哪个就把名字打出来，且与 ok=1 行可区分。
    {
        std::string missing;
        auto note = [&missing](bool present, const char *name)
        {
            if (present)
                return;
            if (!missing.empty())
                missing += ",";
            missing += name;
        };
        note(inst.color.Get()  != nullptr, "color");
        note(inst.depth.Get()  != nullptr, "depth");
        note(inst.motion.Get() != nullptr, "motion");
        note(inst.output.Get() != nullptr, "output");
        if (!missing.empty())
        {
            // 与 ok=1 行的区别：无 rc= 字段、带 reason=null_resource 与具体缺哪个资源名。
            log_ngx_error(L"ngx_core create_feature ok=0 preset=%d reason=null_resource missing=%hs",
                          g_render_preset.load(std::memory_order_relaxed), missing.c_str());
            // S-81：同一对象生命周期内永不清锁
            inst.feature_create_failed = true;
            // 2026-11-13（§5）：与 no_params 同一处置 —— **不记录 key、不参与重试**。
            //   缺资源是接线/建池缺陷，不是"输入参数换一个就能建起来"那一类；
            //   把它纳入重试会让建池失败反复重跑 CreateFeature。
            //   同理不记全 0 的假 key（见 no_params 处的说明）。
            //   g_release_all 照旧置位 ⇒ 维持 S-81 原语义。
            g_release_all.store(true, std::memory_order_relaxed);
            return false;
        }
    }

    // 2026-11-24（T2a）：本函数所有参数袋写入共用一个出参（SDS §2.4：复用同一
    //   个局部量）。T2a 只接了下面 4 处 set_tex；T2b 的 8 处 Set 会继续复用这一个 gr。
    NgxGuardResult gr {};

    // 1. Width / Height
    // 2026-11-24（T2b）：本函数剩余的 8 处虚表写入改走 SEH 守卫。
    //   inst.rw/rh/dw/dh 都是 std::uint32_t（struct NgxInstance 字段声明）；对应表项 kind 是 u32，
    //   值类型不符会在编译期被 set_typed 的 static_assert 拦住，不再有静默换槽（SDS §2.2b）。
    ngxguard::set_typed<ngxguard::kParamWidth>(g_params, inst.rw, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_Width, gr);
    ngxguard::set_typed<ngxguard::kParamHeight>(g_params, inst.rh, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_Height, gr);
    // 2. OutWidth / OutHeight（>=1.0 超采样时为 uw/uh = max(render, display)，由后续 Lanczos2 缩回 dw×dh）
    ngxguard::set_typed<ngxguard::kParamOutWidth>(g_params, inst.uw, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_OutWidth, gr);
    ngxguard::set_typed<ngxguard::kParamOutHeight>(g_params, inst.uh, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_OutHeight, gr);
    // 3. Render.Subrect.Dimensions（= 无动态分辨率时的全屏子矩形）
    ngxguard::set_typed<ngxguard::kParamSubrectWidth>(g_params, inst.rw, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, gr);
    ngxguard::set_typed<ngxguard::kParamSubrectHeight>(g_params, inst.rh, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, gr);
    // 4. PerfQualityValue
    // 2026-11-13（治本）：选档改走 resolve_create_quality ——
    //   ① 先向 NGX 查询六个档位各自的合法 render 尺寸区间，挑区间包含当前 render 尺寸的那档；
    //   ② 查询不可用 / 六档都不包含 ⇒ 回退 quality_from_ratio + perf_quality_for_create
    //      （= 改动前的行为，逐字不变）；
    //   ③ 仍然过 `perf_quality_for_create`（UltraQuality → MaxQuality 的兜底），但目标档自己的
    //   区间不包含当前 render 尺寸时放弃改写（见 `rewrite=` 字段）。
    // ★ 参数顺序 `(rw, rh, dw, dh)` 见该函数的声明处；
    //   `quality_from_ratio`（现住 `ngx_param_map`）的形参序是 `(render_w, display_w)` —— 调用它时不要弄反。
    // ★★ 本函数**只决定"选哪个档"**：create flags、资源、实例生命周期一律不动。
    // ★★★ 必须与 diag_check_create_params 的回读校验同源，否则 set_mismatch 误报。
    const int perf_quality = resolve_create_quality(inst.rw, inst.rh, inst.uw, inst.uh, true);
    // perf_quality 是局部 const int，表项 kParamPerfQualityValue 的 kind 是 i32。★ 必须与
    //   diag_check_create_params 的回读（get_typed<同一表项>）同源，否则回读会比出假 mismatch。
    ngxguard::set_typed<ngxguard::kParamPerfQualityValue>(g_params, perf_quality, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_PerfQualityValue, gr);
    // 5. Create.Flags（3.8.2）
    // ★ T-8：同一份求值结果既用于 Set()、也用于日志与快照（见 CreateFlagsEval 的注释）。
    const CreateFlagsEval flag_eval = build_create_flags(inst.color_fmt, true, inst.pq_linear_active);
    const unsigned int flags = flag_eval.flags;
    // flags 是 const unsigned int，表项 kParamCreateFlags 的 kind 是 u32。
    ngxguard::set_typed<ngxguard::kParamCreateFlags>(g_params, flags, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, gr);
    // 6. 四个纹理（走 set_tex，杜绝传视图）
    // 2026-11-24（T2a）：4 处调用补 &gr。外壳只做类型转换 + 转发，虚表调用在
    //   ngxguard::set_tex 里被 __try 包住（SDS §2.4）；日志放在调用点侧、__try 之外。
    // ★ 2026-11-28（NgxZeroCopy / D1）：Color 与 Output 改走 zc_color_tex / zc_output_tex ——
    //   create_feature 与 eval **两处必须一起切**，且必须取同一个函数的结果。只切一处是
    //   最典型的静默错图形态：CreateFeature 按游戏纹理记录形状、Evaluate 却喂池纹理
    //   （或反之），NGX 不报错、只出错帧。判据本身不在这里重算（判据单源，R-7）。
    set_tex<ngxguard::kParamColor>(g_params, zc_color_tex(inst, in), &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_Color, gr);
    set_tex<ngxguard::kParamDepth>(g_params, inst.depth.Get(), &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_Depth, gr);
    set_tex<ngxguard::kParamMotionVectors>(g_params, inst.motion.Get(), &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_MotionVectors, gr);
    set_tex<ngxguard::kParamOutput>(g_params, zc_output_tex(inst, in), &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_Output, gr);
    // 7. 六个 preset 键（v1 全设同一值）
    const int cur_preset = g_render_preset.load(std::memory_order_acquire);
    apply_render_preset(cur_preset);

    // 2026-11-24（T3c / S11 同帧闭合）：到这里参数袋已写完（8 处 set_typed +
    //   4 处 set_tex + apply_render_preset 的 6 处）。若**同一帧内**某个守卫已经命中，
    //   粘滞位已置 ⇒ 后面的写入全被短路，这个参数袋只剩**半套**。
    //   此时再调 guarded_create 就是拿半套参数喂 NGX，后果有两条：
    //     ① 多一次**必然失败**的厂商 CreateFeature 调用（重路径，本函数不在每帧路径上，
    //        但它是唯一会真正召唤 NGX 建 feature 的地方）；
    //     ② 可能在 CreateFeature 内部触发**第二个**异常 ⇒ trips 涨到 2、state 行归因到
    //        错误的位置（把"参数袋已坏"说成"CreateFeature 又崩了一次"）。
    //   ⇒ 在此闭合：本帧不再进 CreateFeature。整体放手仍由 should_release_all() 在
    //     下一次 dispatch 入口完成（T3b 已让它读粘滞位）。
    // ★ 必须置 feature_create_failed 再 return：dispatch 里那句「create_feature 返回 false
    //   ⇒ feature_create_failed 必已置位」的注释依赖它，裸 return false 会让那条注释变成
    //   假话（AGENTS.md §二.2）。
    // ★ 刻意**不**置 g_release_all：守卫命中不等于"这份输入建不起来"，放手判据已由
    //   should_release_all() 的粘滞位分支承担；这里顺手置位会让"0→1 不可逆"的既有语义
    //   被一条无关路径提前触发。
    if (ngxguard::ngx_guard_tripped())
    {
        inst.feature_create_failed = true;   // 维持「返回 false 必已置位」的既有不变式
        return false;
    }

    // 2026-11-17：改走 SEH 守卫（§3.4.0）。g_create 是厂商 DLL 实现，AV 会带走整进程。
    unsigned long create_crash = 0;
    const NVSDK_NGX_Result rr =
        guarded_create(ctx, NVSDK_NGX_Feature_SuperSampling, g_params, &inst.feature, &create_crash);

    // 2026-11-17（异常码此前只写不读）：守卫接住 AV 时 rr 只会是笼统的 Fail，单看 rc 无法与
    //   "NGX 自己返回失败"区分 —— 归因全靠这一行。放在既有 create_feature 行**之前**：
    //   那一行说的是"结果"，这一行说的是"结果为什么长这样"。
    // ★ 不走闸门：CreateFeature 只在建 feature 时调用（尺寸/格式变化或白名单 rc 重试），
    //   不在每帧路径上；且此处的失败会直接置 g_release_all 或进白名单重试，次数本就有限。
    if (create_crash != 0)
        log_ngx_error(L"ngx_core create_feature reason=create_crash ex=0x%08X rw=%u rh=%u dw=%u dh=%u",
                      static_cast<unsigned>(create_crash), inst.rw, inst.rh, inst.dw, inst.dh);

    // 2026-11-13（独立审查第二轮 · 建议 6）：**成功与失败都写出真实 rc**。
    //   放在这里（g_create 之后、日志之前）而不是各 return 点各写一遍：本函数的结局
    //   全部由 rr 决定 ⇒ 一处写入即可覆盖 rr != Success 的白名单 / 非白名单两条分支与成功分支。
    if (out_rc != nullptr)
        *out_rc = static_cast<unsigned int>(rr);

    log_ngx_core(blog::Level::Error, L"ngx_core create_feature ok=%d preset=%d rc=0x%X",
                 rr == NVSDK_NGX_Result_Success ? 1 : 0, cur_preset, rr);
    if (rr != NVSDK_NGX_Result_Success)
    {
        inst.feature = nullptr;
        inst.feature_create_failed = true;
        // 偏离 3：SDS 3.8.1 的代码块漏了下面这一行，但 4.2 第 10 行与 3.9.7 明文要求
        //   置 g_release_all（确定性失败，重试不会好，让原生接手）。
        //
        // ⚠️ 2026-11-13（§5）起，这一行**有条件的**——不是无条件置位了。原因见下。
        //
        // ---- 为什么对 UnsupportedParameter 破例：白名单，不是黑名单 ----
        // 0xBAD00010 = NVSDK_NGX_Result_FAIL_UnsupportedParameter
        //   （third_party/ngx/nvsdk_ngx_defs.h:169，注释原文「A parameter supplied to the
        //    feature is either unsupported by the current version or has an unsupported value」）
        //   —— 它是**参数性**失败：换一组参数就可能建得起来，与"根因不会自愈"的前提不符。
        //   实机证据（用户提供的事故日志）：
        //     create_feature ok=0 rc=0xBAD00010  ⇒ 用户把渲染精度从 0.999 改回 0.5
        //     ⇒ 仍 DISPATCH_FAILED 一路失败；本应自愈，却因锁存 + g_release_all 只能重启游戏。
        // 判据写成**只认这一个常量**，而不是"排除某些 rc"：
        //   将来 NGX 新增任何 rc 时，默认落回 else 分支 ⇒ 仍是保守的"放手让原生接手"
        //   （AGENTS.md §一.6：默认行为要保守；新增量不能自动获得重试权）。
        //   特别是 S-81 记录过的 0xBAD0000B（PathListInfo 配错）**不在白名单**里 ⇒
        //   它照旧置 g_release_all ⇒ 仍然不会每帧重试（S-81 的 0xBAD0000B 每帧重试教训不受影响）。
        // 判据已搬进纯层（ngx_decide::is_retry_eligible_rc）：本行只做 rc 的数值化，输出与原
        //   `rr == 常量` 逐值相同（0xBAD00010 = NVSDK_NGX_Result_FAIL_UnsupportedParameter）。
        const bool retry_eligible = ngx_decide::is_retry_eligible_rc(static_cast<unsigned int>(rr));
        if (retry_eligible)
        {
            // 只有白名单 rc 才记 key（= 才允许 dispatch 里那个"key 变化则重试"的判据生效）。
            record_feature_create_failure(
                inst, make_feature_input_key_from(inst, flag_eval), static_cast<unsigned int>(rr),
                retry_eligible);
            // 不置 g_release_all：让 dispatch 能继续走到"key 变化才重试"那一步。
            // ★ 这是本次唯一的语义放宽点，代价与止损见 dispatch 里对应注释。
            //
            // ---- 2026-11-13（独立审查第 1 条）：必须在这里回报"累积 pass 未被替换" ----
            // 缺陷：白名单 rc 是**唯一**不置 g_release_all 的失败路径。而 g_release_all 原本
            //   承担了双重职责 —— 除了"让原生接手"，它还顺带关掉了「跳过原生 FSR2 预处理
            //   pass」的许可（见 Dx11FsrBridge.cpp 的 fb_family_should_skip_draw：
            //   那里有一句 if (ngx::should_release_all()) return false;）。
            //   ⇒ 本次不置位后，那道 gate 不再关闭，而 fb_family_takeover 里的
            //     g_accumulate_replaced 可能**仍是上次成功时的 true**。
            //   后果：后续帧的原生 3-draw 预处理 pass 被继续跳过，可这一路此刻**没有**
            //   桥产出的输出（feature 没建起来）⇒ 原生 FSR2 拿不到输入 ⇒ 画面冻在最后一帧。
            //   冻帧窗口最长 = fb_family_expire_ms（默认 500ms），之后 should_skip_pre
            //   因超时才自行放手。
            //
            // 为什么在这里显式回报 false、而不是只依赖 Dx11FsrBridge.cpp 的 note_family_notify：
            //   note_family_notify 确实会在**本次累积 draw** 结尾回报 false —— 但那次回报发生在
            //   try_fb_upscale_draw 返回**之后**，而本帧的原生预处理 pass 在它**之前**
            //   就已经被判过要不要跳过了。且若该帧根本没走到累积 draw（视图/场景切换、
            //   游戏停派发），回报就根本不会发生，跳过许可会一直留到过期。
            //   ⇒ 在这里（= 确定失败的当场）回报，把窗口从"最长 500ms + 若干帧"
            //     压到"本次失败立刻失效"。这与"失败要立刻、无延迟地交还原生路径"的
            //     既有纪律一致（见 notify_takeover_leave 的注释：立刻、无条件）。
            //
            // 为什么**不**顺手清 g_accumulate_tick、也不调 notify_takeover_leave：
            //   notify_accumulate_result(false, …) 只置 g_accumulate_replaced=false，
            //   不清 tick、不动计数 —— 这正是需要的语义（只解除许可）。
            //   notify_takeover_leave() 会额外递增 leave 计数，那个计数专用于
            //   "单实例接管交棒"，在本路径上递增会污染它的统计口径（§五.6 日志口径自洽）。
            //
            // 为什么放在 record_… **之后**：先记录失败事实（key/rc/tick），再解除许可。
            //   顺序反了也不会错，但"先记事实"让日志行的时序与机制发生的时序一致。
            //
            // ⚠️ 诚实标注：本调用**未实机验证**（无游戏进程条件）。可达性已由静态分析确认：
            //   本 TU 与 FbFamilyTakeover.cpp 同在 Dx11FsrBridge.dll 内，
            //   fb_family_takeover 的符号是外部链接（该文件无匿名命名空间包裹）。
            fb_family_takeover::notify_accumulate_result(false, GetTickCount64());
            // 2026-11-13（独立审查第二轮 · 建议 5）：把"这行调用真的执行了"留成一条**只打一次**的
            //   证据行，并带上进程级累计次数（accumulate_cleared_count() 在**同一行**之后读，
            //   因此本行的 cleared= 至少为 1 —— 它同时是"计数接线正确"的自检）。
            //   ★ 为什么不用"每次打印"：这里是失败路径，参数持续失败时每 2 秒一次 ⇒ 若每次
            //     都打，等于给失败路径加日志洪水（AGENTS.md §五.6 要求诊断日志有计数闸门）。
            //   ★ 为什么用 std::atomic 而不是普通 static bool：本函数在渲染线程上，但"首次"
            //     本身不需要严格性；用 atomic 是为了不给将来的并发读取留数据竞争（§二.4）。
            //   ★ 热路径：本行**只在白名单 rc 失败时**执行，成功路径一次都不走（§二.5）。
            //   ⚠️ 诚实标注：本行与整条白名单路径**未实机验证**（无游戏进程条件）。
            static std::atomic_bool g_family_release_logged { false };
            if (!g_family_release_logged.exchange(true, std::memory_order_relaxed))
            {
                log_ngx_error(L"ngx_core family_release reason=create_feature_rc reason_rc=0x%X "
                              L"cleared=%llu",
                              static_cast<unsigned int>(rr),
                              static_cast<unsigned long long>(
                                  fb_family_takeover::accumulate_cleared_count()));
            }
            return false;
        }
        g_release_all.store(true, std::memory_order_relaxed);
        return false;                          // 其余一切 rc：不重试（3.9.7 / S-81）
    }

    // ---- T-8 M4-a：记录本次 CreateFeature 实际使用的 CreateFlags 可变输入快照 ----
    // ★ 写入点唯一：只有这里（create_feature 成功之后）。dispatch 第 5 步只**比较**，不改写。
    // ★ 必须放在 rr == Success 之后：失败时 feature 没建起来，记快照毫无意义，
    //   而且会在 S-81 的锁存路径上留下一个"看着像已建"的假状态。
    inst.feature_flags_bits  = flag_eval.bits;
    inst.feature_flags_valid = true;
    inst.created_render_preset = cur_preset;

    // flags 取证行（3.10.1 第 5 层）。注意：本行与 3.10.2 的配置快照第 3 行
    //   （ngx_core hdr_flag=1 src=ngx_hdr(1) ffx12_hdr=0）是两条不同的行、两套格式串，
    //   必须各自能 grep -F 到，不得合并。
    //
    // ★★ M2 修复（T-8 审核）：hdr_flag= 与 src_ngx_hdr= **必须与 flags 里的 IsHDR 位同源**。
    //   缺陷原状：本行打的是 g_hdr，而 g_hdr 恒 true（set_hdr 已零调用点）
    //   ⇒ SDR 会话打出 hdr_flag=1 而 create_flags 含 IsHDR，等于用日志给错误决策背书。
    //   （2026-12-05：g_hdr 与 set_hdr 已作为死状态删除；本段保留为缺陷史。）
    //   现在：hdr_flag 直接取 flags 的 IsHDR 位（= build_create_flags 实际写进 NGX 的那一位），
    //   src_ngx_hdr 取同一次 resolve_is_hdr 的决策（与 M1 的 ngx_hdr_decision 行严格一致）。
    //   ⇒ 二者同源于**本函数里 build_create_flags(inst.color_fmt) 的那一次调用**：
    //     hdr_flag 是 flag_eval.flags 的 IsHDR 位，src_ngx_hdr 是同一个 flag_eval.is_hdr，
    //     而 ev.flags 的 IsHDR 位在 build_create_flags 内就是由 ev.is_hdr 置的。
    //   ★ 这保证的是「**本函数的单次求值内**二者一致」，不是「永远不会矛盾」：
    //     若将来把这两处拆成两次 build_create_flags 调用、或在 build_create_flags 里改用
    //     别的输入置 IsHDR 位而不同步 is_hdr，二者就会分叉。改动上述任一处时须一并复核本行。
    // ★ 字段名一个都不删：§7.1-8 的 grep 判据依赖 hdr_flag= / src_ngx_hdr= / ffx12_hdr=。
    log_ngx_core(blog::Level::Error,
        L"ngx_core create_flags=0x%X bits=%hs autoexposure=%d "
        L"src=%hs hdr_flag=%d src_ngx_hdr=%d ffx12_hdr=%d src_kind=%hs",
        flags, flags_to_string(flags).c_str(),
        (flags & NVSDK_NGX_DLSS_Feature_Flags_AutoExposure) ? 1 : 0,
        (flags & NVSDK_NGX_DLSS_Feature_Flags_AutoExposure) ? "pq_linear_autoexp" : "ngx_no_exposure_texture",
        (flags & NVSDK_NGX_DLSS_Feature_Flags_IsHDR) ? 1 : 0,
        flag_eval.is_hdr ? 1 : 0, ffx::hdr_input() ? 1 : 0, flag_eval.hdr_src);
    return true;
}

// §3.10.1 实例层日志。格式串必须与 §3.10.1 逐字相同，否则 §7.1-8 的 grep 判据失效。
static void log_ngx_inst_switch(std::uint64_t from, std::uint64_t to, std::uint64_t rebuild_us)
{
    log_ngx_core(blog::Level::Error,
                 L"ngx_inst switch from=0x%llX to=0x%llX rebuild_us=%d",
                 static_cast<unsigned long long>(from),
                 static_cast<unsigned long long>(to),
                 static_cast<int>(rebuild_us));
}

// 跨 key 复用（NgxCrossKeyReuse）：key 变了但尺寸/格式全等时复用现有实例，
//   不销毁、不重建 feature。标签固定为 "ngx_inst reuse"，与上面的 "ngx_inst switch"
//   在 grep 时严格可区分（两者分别 grep -c 统计次数）。rebuild_us 恒为 0 是刻意保留的：
//   与 switch 行的字段集合一致，便于并排比对，同时明示「本次没有花时间重建」。
//
// ★★ 为什么走 log_ngx_error_throttled（槽 InstReuse）而不是 log_ngx_error：
//   本行**每次 key 变化**打一条。角色界面来回切一次就 2 条，一次会话几十上百条，
//   用 Error 级无限频会把日志刷满（这正是引入限频前的实机现象）。
//   本文件对「高频重复的非致命事件」的既定惯例就是**按槽独立限频**（见 LOG_SLOT_LIST
//   上方的长篇说明与 make_pool_texture 的调用点），本条与之同族：非致命、可能高频、
//   且需要**首现可见**（首现正是取证要的那一条）。限频模板的前 8 条全打 ⇒ 首现必在
//   前 8 条里，取证不受影响。
// ★ 为什么**不**改成「只在 NgxLogLevel>=2 时打」：那会让默认档位（1=error）下**一条都看不到**，
//   而本键的验收证据正是靠这条行（grep -c 'ngx_inst reuse'）取得的。把取证行藏到非默认
//   档位后面，等于要求取证时必须先改 ini —— 与 §3.10.3「取证行按 error 打、默认 1 就能看到」
//   的既定纪律直接冲突。限频既保住默认档位下的可见性，又把量压到可接受。
static void log_ngx_inst_reuse(std::uint64_t from, std::uint64_t to)
{
    log_ngx_error_throttled<log_throttle_slot::Slot::InstReuse>(
        L"ngx_inst reuse from=0x%llX to=0x%llX rebuild_us=0",
        static_cast<unsigned long long>(from),
        static_cast<unsigned long long>(to));
}

// 五张纹理的 desc 差异全部用这张表表达，不要每个字段手抄一遍
struct PoolDesc { DXGI_FORMAT fmt; UINT bind; const char *name; };

static bool make_pool_texture(ID3D11Device *dev, const PoolDesc &d,
                              UINT w, UINT h, ComPtr<ID3D11Texture2D> &out, int inst_id,
                              bool allow_share = false, bool *out_share_failed = nullptr)
{
    if (out_share_failed != nullptr)
        *out_share_failed = false;
    D3D11_TEXTURE2D_DESC td {};
    td.Width            = w;
    td.Height           = h;
    td.MipLevels        = 1;
    td.ArraySize        = 1;
    td.Format           = d.fmt;
    td.SampleDesc.Count = 1;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = d.bind;
    td.CPUAccessFlags   = 0;
    td.MiscFlags        = 0;          // ★ §3.12.4：默认不要 SHARED / NT 共享
    if (allow_share)
    {
        // 2026-12-20（Stage B，SDS §3.3）：NgxDlssg=on 时 depth/motion 先尝试 0x802
        // （SHARED | SHARED_NTHANDLE）供 D3D12 OpenSharedHandle 喂给 Streamline DLSS-G；
        // 失败则置 shared_fallback 并以 MiscFlags=0 重建（保证 NGX 超分主链不中断）。
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        const HRESULT share_hr = dev->CreateTexture2D(&td, nullptr, out.GetAddressOf());
        if (SUCCEEDED(share_hr) && out)
            return true;
        out.Reset();
        if (out_share_failed != nullptr)
            *out_share_failed = true;
        // 复用既有 PoolTexFail 限频槽（不新增 Slot 枚举、不撞 kLogMarkers 20 前缀）。
        log_ngx_error_throttled<log_throttle_slot::Slot::PoolTexFail>(
            L"ngx_inst pool tex shared_fallback name=%hs w=%u h=%u hr=0x%08X",
            d.name, w, h, static_cast<unsigned>(share_hr));
        td.MiscFlags = 0;
    }
    const HRESULT hr = dev->CreateTexture2D(&td, nullptr, out.GetAddressOf());
    if (FAILED(hr))
    {
        // 非致命重复性错误（每帧重试建池）⇒ 按槽独立限频，见 log_ngx_error_throttled 的注释。
        // ★ 为什么不是致命：create_pool 失败只让本帧放弃，不置 g_release_all（S-81 的锁存由
        //   调用方按尺寸/格式变化决定），因此高频重复是可能的、也必须限频。
        log_ngx_error_throttled<log_throttle_slot::Slot::PoolTexFail>(
            L"ngx_inst pool tex fail inst=%d name=%hs w=%u h=%u fmt=%d hr=0x%08X",
            inst_id, d.name, w, h, static_cast<int>(d.fmt),
            static_cast<unsigned>(hr));
        return false;
    }
    return true;
}

// ============================================================================
// ★★ T-4 第 2 轮修复（MAJOR-1）：create_pool / destroy_instance 共用的「清本池资源」段。
//
// 为什么要抽出来：create_pool 现在要满足「先清后建」契约（可从任意状态调用），而
// destroy_instance 里本来就有同一段清理。两处共用一份，避免下一次改动只改一边。
//
// ★★ 本函数**只清资源**，绝不碰 feature_create_failed / key_valid / feature 句柄：
//   create_pool 在已建池实例上重入时会调用它，而 S-81 规定「尺寸/格式变化**不清锁、不重试**」。
//   若这里顺手把 feature_create_failed 置 false，0xBAD0000B 就会每帧重试 ——
//   这是本次修复最容易写错的地方。锁存与 key_valid 归 destroy_instance() 管，
//   feature 是裸 handle 也归 destroy_instance() 手工 Release。
//
// ★ 定义位置必须早于 create_pool 与 destroy_instance（否则 C3861）。
// ============================================================================
static void release_pool_resources(NgxInstance &inst)
{
    // ---- 5 张纹理（§3.12.3 规则 2 要求 Reset 的全部 5 张）----
    inst.color.Reset();  inst.depth.Reset();  inst.motion.Reset();
    inst.reactive.Reset(); inst.output.Reset();

    // ---- 池内视图 + cb：3 UAV + 只读 depth_srv + 2 cb（共享 b0 + 独立 motion 专用 b0）----
    // ★ 只 Reset 真实存在的字段；仍无 output_uav / motion_srv / reactive_srv。
    inst.depth_uav.Reset(); inst.motion_uav.Reset();
    inst.reactive_uav.Reset(); inst.depth_srv.Reset(); inst.cb.Reset();
    inst.motion_cb.Reset();   // 2026-11-28（§10）：独立 motion CS 的专用 b0，与 cb 同生共死
    inst.depth_src_fmt = DXGI_FORMAT_UNKNOWN;
    inst.motion_src_fmt = DXGI_FORMAT_UNKNOWN;
    inst.cam_tracker.reset();
    inst.sr_mv_dequant_logged = false;
    inst.sr_cloth_repair_logged = false;

    // ---- 2026-12-20（照上游 a619fe2）：输入侧 SRV 4 槽 LRU 缓存与借用指针 ----
    // 槽数组持有 src/srv 强引用；借用指针仅指向槽内 srv、不拥有引用，直接置空即可（不 Release）。
    for (SrcSrvSlot &slot : inst.depth_src_srvs)
    {
        slot.srv.Reset();
        slot.stencil_srv.Reset();
        slot.stencil_tried = false;
        slot.src.Reset();
        slot.w = 0;
        slot.h = 0;
        slot.fmt = DXGI_FORMAT_UNKNOWN;
        slot.tick = 0;
    }
    for (SrcSrvSlot &slot : inst.motion_src_srvs)
    {
        slot.srv.Reset();
        slot.src.Reset();
        slot.w = 0;
        slot.h = 0;
        slot.fmt = DXGI_FORMAT_UNKNOWN;
        slot.tick = 0;
    }
    inst.depth_src_tick = 0;
    inst.motion_src_tick = 0;
    inst.depth_src_srv = nullptr;
    inst.motion_src_srv = nullptr;
    // 尺寸缓存与 4 槽 LRU 缓存同生命周期：0 = 未知 ⇒ 合并派发在视图重建前一律拒绝合并
    inst.depth_src_w = inst.depth_src_h = 0;
    inst.motion_src_w = inst.motion_src_h = 0;

    // ★★ 必须同步复位 cb 的缓存判据（SDS §3.12.3 规则 2 明文要求「cb + 3 UAV + 2 SRV」——
    //   输入 SRV 现由 depth/motion/color 三组 4 槽 LRU 缓存持有（每组每槽 src+srv 两个 ComPtr），
    //   而 cb 的缓存判据是 cb 状态的一部分）。否则陷阱 1 / 1b 会在两条路径上复活：
    //     ① 实例重建路径（make/destroy 之间）；
    //     ② 已建池实例上的 create_pool 重入路径（T-5 §3.7 第 5 步）。
    //   create_pool 每次新建 cb（内容 = D3D11 零值），但 cb_uploaded_* 若是旧值，
    //   upload_cb 会判定「值没变」直接 return ⇒ 新 cb 保持全 0 ⇒ 深度 CS 写出全 0
    //   （表现：静止还行、一动就糊）。
    //   （E1 实测：实例切换后 cb.b0.x = 0.0，期望 1.0；重入路径同理）
    //   纪律：cb 缓存的生命周期 == cb 对象的生命周期。
    inst.cb_uploaded_depth = std::numeric_limits<float>::quiet_NaN();
    inst.cb_uploaded_flip  = std::numeric_limits<float>::quiet_NaN();
    // 2026-11-28（§10）：motion_cb 的判据同理 —— 漏这一行，重建后 upload_motion_cb 会被短路，
    //   新 motion_cb 保持全 0 ⇒ g_flip = 0 ⇒ 运动矢量全 0（比旧错位更彻底的失效）。
    inst.motion_cb_uploaded_flip = std::numeric_limits<float>::quiet_NaN();

    // ---- 2026-12-19：PQ 线性链与超采样下采样资源与状态（随池同生共死）----
    inst.uw = inst.uh = 0;
    inst.downsample_needed = false;
    inst.pq_linear_active = false;
    // 2026-12-20（照上游 a619fe2）：color 输入 SRV 4 槽 LRU 缓存与借用指针（所有权归槽数组）。
    for (SrcSrvSlot &slot : inst.color_src_srvs)
    {
        slot.srv.Reset();
        slot.src.Reset();
        slot.w = 0;
        slot.h = 0;
        slot.tick = 0;
    }
    inst.color_src_tick = 0;
    inst.color_src_srv = nullptr;
    inst.color_uav.Reset();
    inst.output_srv.Reset();
    inst.output_pq.Reset();
    inst.output_pq_uav.Reset();
    inst.output_pq_fallback_failed = false;
    inst.reactive_fallback_failed = false;
    inst.color_src_w = inst.color_src_h = 0;
    // 2026-12-20（优化 A/B）：直写 UAV 缓存与一次性日志位随池同生共死。
    for (DirectOutUav &entry : inst.direct_out_uavs)
    {
        entry.src.Reset();
        entry.uav.Reset();
        entry.tick = 0;
        entry.valid = false;
    }
    inst.direct_out_tick = 0;
    inst.direct_out_logged = false;
    inst.direct_out_ok_logged = false;
    inst.last_reactive_requested = false;
    inst.merged_pq_logged_variant = 0;

    // 2026-12-20：输入/输出纹理描述 4 槽 LRU 缓存随池同生共死。
    for (TexDescSlot &slot : inst.color_desc_cache)
    {
        slot.tex.Reset();
        slot.desc = {};
        slot.tick = 0;
    }
    for (TexDescSlot &slot : inst.output_desc_cache)
    {
        slot.tex.Reset();
        slot.desc = {};
        slot.tick = 0;
    }
    inst.color_desc_tick = 0;
    inst.output_desc_tick = 0;

    // ---- NgxZeroCopy 的**观测状态**（计划 R-6）----
    // 为什么放在这里：本函数是"池资源全清"的唯一出口，zc 的判据结论与池纹理的描述是
    //   一一对应的（判据的一半就是"与池纹理逐字段等价"）⇒ 池没了，结论必须跟着作废，
    //   否则下一次建池后可能沿用上一份池形状得出的 ok。
    // ★ 只复位**观测/决策缓存**：进程级粘滞位 g_zero_copy_disabled **绝不**在这里复位
    //   （计划审核细则 3）。它是"这条路在本进程不可用"的事实，与池的重建无关；
    //   若在这里复位，换一次分辨率就会把同一场失败重演一遍，并把"每帧失败"变成常态。
    inst.zc_in_ok      = false;
    inst.zc_out_ok     = false;
    inst.zc_reason_in  = L"off";
    inst.zc_reason_out = L"off";

    // 2026-12-20（Stage B，SDS §3.3）：配合 create_pool 末尾再 ++inst.pool_epoch，
    // 每次建池/清空各递增一次，单调递增即契约；共享失败标志随池清理复位。
    ++inst.pool_epoch;
    inst.dlssg_pool_share_failed = false;
}

// 2026-12-20（Stage B）：建池成功后发布 DLSS-G 池快照（叶子锁只做指针/标量拷贝，
// 旧强引用 Detach 后在锁外析构，避免持锁做 COM Release）。
static void publish_dlssg_pool_snapshot(const NgxInstance &inst)
{
    ComPtr<ID3D11Texture2D> old_depth;
    ComPtr<ID3D11Texture2D> old_motion;
    {
        std::lock_guard<std::mutex> lock(g_dlssg_snap_mutex);
        old_depth.Attach(g_dlssg_snap.depth.Detach());
        old_motion.Attach(g_dlssg_snap.motion.Detach());
        g_dlssg_snap.depth = inst.depth;
        g_dlssg_snap.motion = inst.motion;
        g_dlssg_snap.render_w = inst.rw;
        g_dlssg_snap.render_h = inst.rh;
        g_dlssg_snap.display_w = inst.dw;
        g_dlssg_snap.display_h = inst.dh;
        g_dlssg_snap.output_format = static_cast<std::uint32_t>(inst.output_fmt);
        g_dlssg_snap.pool_epoch = inst.pool_epoch;
        g_dlssg_snap.pool_valid = true;
        g_dlssg_snap.pool_share_failed = inst.dlssg_pool_share_failed;
    }
    // old_depth / old_motion 在锁外析构释放。
}

// 2026-12-20（Stage B）：实例销毁后清空快照并释放旧纹理强引用（防销毁后仍持旧引用 / ABA）。
static void clear_dlssg_pool_snapshot(std::uint64_t epoch)
{
    ComPtr<ID3D11Texture2D> old_depth;
    ComPtr<ID3D11Texture2D> old_motion;
    {
        std::lock_guard<std::mutex> lock(g_dlssg_snap_mutex);
        old_depth.Attach(g_dlssg_snap.depth.Detach());
        old_motion.Attach(g_dlssg_snap.motion.Detach());
        g_dlssg_snap.render_w = 0;
        g_dlssg_snap.render_h = 0;
        g_dlssg_snap.display_w = 0;
        g_dlssg_snap.display_h = 0;
        g_dlssg_snap.output_format = 0;
        g_dlssg_snap.pool_epoch = epoch;
        g_dlssg_snap.pool_valid = false;
        g_dlssg_snap.pool_share_failed = false;
    }
    // old_depth / old_motion 在锁外析构释放。
}

// ★★ T-4 第 2 轮修复（MAJOR-1）：「create_pool 可从任意状态调用」是本函数的契约。
//   旧实现在已建池实例上重入时用 GetAddressOf() 直接覆盖指针（不 Release）⇒
//   每次重入泄漏 5 张纹理 + 4 个视图 + 1 个 cb；且 cb_uploaded_* 不复位 ⇒
//   新 cb 全 0 且 upload_cb 被短路 ⇒ 陷阱 1b 复活。
//   T-5 §3.7 第 5 步（尺寸/格式变化）直接再调一次本函数，不需要自己清理。
static bool create_pool(ID3D11Device *dev, NgxInstance &inst,
                        std::uint32_t rw, std::uint32_t rh,
                        std::uint32_t dw, std::uint32_t dh,
                        std::uint64_t key)
{
    // ---- 「先清后建」：必须在读 inst.color_fmt / inst.output_fmt **之前**完成 ----
    // ★ 这里**只清资源**，绝不调用 destroy_instance()：那会把 feature_create_failed
    //   置 false，而 S-81 规定「尺寸/格式变化不清锁、不重试」⇒ 0xBAD0000B 每帧重试。
    release_pool_resources(inst);

    // ---- 失败路径统一回滚 ----
    // 契约的另一半：**返回 false 时 inst 上不留半成品**。
    // 以前这条由 create_instance() 的 destroy_instance() 兜住，但那条兜底路径顺带清锁
    // （feature_create_failed = false / key_valid = false），不是 create_pool 该管的事；
    // 直接调用 create_pool 的路径（§3.7 第 5 步重入）则完全没人收尾。
    // 这里只调 release_pool_resources：**不碰 feature / feature_create_failed / key_valid**。
    const auto fail = [&inst]() { release_pool_resources(inst); return false; };

    // 颜色/输出沿用游戏侧格式（§3.12.1 规则②：output 保持 TYPELESS）；
    // 2026-12-19：PQ 线性链激活时，color/output 改为线性 FP16（SRV|UAV），额外建 output_pq 转码回写。
    // 2026-12-20（优化 A）：output_pq 仅在无直写 UAV 回退路径懒建。
    // 2026-12-20：默认 NgxUseReactiveMask=0 时不预分配 reactive 纹理/UAV，回退写 reactive 变体时按需懒建。
    const DXGI_FORMAT color_fmt  = inst.color_fmt;    // = in.color 的 desc.Format
    const DXGI_FORMAT output_fmt = inst.output_fmt;   // = in.output_target 的 desc.Format
    const bool use_pq = want_pq_linear_chain(dev, color_fmt, output_fmt);
    const bool use_reactive = current_use_reactive();
    const std::uint32_t uw = (rw > dw) ? rw : dw;
    const std::uint32_t uh = (rh > dh) ? rh : dh;
    const bool want_downsample = (uw != dw || uh != dh);

    // 2026-12-19：超采样 AA（>1.0）在分配 texs[5] 前先懒编译对应变体的下采样 CS；
    // 失败时限频记日志并直接回滚，避免白建纹理池与每帧日志风暴。
    if (want_downsample && !ngxshaders::ensure_downsample_shaders(dev, use_pq, &log_ngx_error))
    {
        log_ngx_error_throttled<log_throttle_slot::Slot::DownsampleShaderFail>(
            L"ngx_core supersample_aa_chain fail stage=shader pq=%d %ux%u->%ux%u",
            use_pq ? 1 : 0, rw, rh, dw, dh);
        return fail();
    }

    // 2026-12-20：texs[3]（reactive）默认 NgxUseReactiveMask=0 时跳过分配，回退写 reactive 变体时由 ensure_reactive_resource 懒建。
    const PoolDesc texs[5] = {
        { use_pq ? DXGI_FORMAT_R16G16B16A16_FLOAT : color_fmt,
          use_pq ? static_cast<UINT>(D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE)
                 : static_cast<UINT>(D3D11_BIND_SHADER_RESOURCE),
          "color"    },
        { DXGI_FORMAT_R32_FLOAT,     D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, "depth"    },
        { DXGI_FORMAT_R16G16_FLOAT,  D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, "motion"   },
        { DXGI_FORMAT_R8_UNORM,      D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, "reactive" },
        { use_pq ? DXGI_FORMAT_R16G16B16A16_FLOAT : output_fmt,
          D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
          "output"   },
    };
    // ★★ 必须用 std::addressof，**不能用 &inst.X** ——
    //   ComPtr 重载了 operator&（返回 ComPtrRef，其 operator T*() 的副作用是把 ptr_ 置空），
    //   写 { &inst.color, ... } 会把刚建好的 5 张纹理**全部置空**（E1 实测：AFTER a=0x0 b=0x0），
    //   随后 CreateUnorderedAccessView(nullptr) 返回 E_INVALIDARG 0x80070057 ⇒ create_pool 恒 false
    //   ⇒ NGX 永远不出图，而日志只有一行 uav fail，极易误判为显卡不支持。
    //   ★ 编译期零 warning，只能靠运行期抓。
    ComPtr<ID3D11Texture2D> *dst[5] = {
        std::addressof(inst.color),   std::addressof(inst.depth),
        std::addressof(inst.motion),  std::addressof(inst.reactive),
        std::addressof(inst.output)
    };

    int id = static_cast<int>(key & 0xFFFF);   // 仅用于失败日志定位是哪次建池
    for (int k = 0; k < 5; ++k)
    {
        // 2026-12-20：默认 NgxUseReactiveMask=0 且无 reactive 变体可用时不预分配 reactive 纹理/UAV，
        // 仅当回退到写 reactive 的 CS 变体时由 ensure_reactive_resource 按需懒建。
        if (k == 3 && !use_reactive)
            continue;
        const bool render_size = (k == 0 || k == 1 || k == 2 || k == 3);
        const UINT w = render_size ? rw : uw;
        const UINT h = render_size ? rh : uh;
        bool share_failed = false;
        const bool allow_share = (k == 1 || k == 2) && dlssg_shared_input_enabled();
        if (!make_pool_texture(dev, texs[k], w, h, *dst[k], id, allow_share, &share_failed))
            return fail();
        if (share_failed)
            inst.dlssg_pool_share_failed = true;
    }

    HRESULT hr = S_OK;   // 2026-12-04：本声明供下方 UAV / cb / motion_cb 三次 Create 共用（原 color SRV 段已删）

    // 三个 UAV（默认 NgxUseReactiveMask=0 时不建 reactive UAV k=2，留待 ensure_reactive_resource 懒建）：
    // TYPELESS 资源必须显式给 typed 格式（D3D11 规定）；output 不建 UAV（NGX 按 typed 孪生自建）
    // ★★ 同上：std::addressof，不要 &inst.X（否则三个 UAV 源纹理被置空 ⇒ E_INVALIDARG）
    ComPtr<ID3D11Texture2D> *uav_tex[3] = {
        std::addressof(inst.depth), std::addressof(inst.motion), std::addressof(inst.reactive)
    };
    ComPtr<ID3D11UnorderedAccessView> *uav_out[3] = {
        std::addressof(inst.depth_uav), std::addressof(inst.motion_uav), std::addressof(inst.reactive_uav)
    };
    const DXGI_FORMAT uav_fmt[3] = { DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R8_UNORM };
    for (int k = 0; k < 3; ++k)
    {
        if (k == 2 && !use_reactive)
            continue;
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud {};
        ud.Format        = uav_fmt[k];
        ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        ud.Texture2D.MipSlice = 0;
        hr = dev->CreateUnorderedAccessView(uav_tex[k]->Get(), &ud, uav_out[k]->GetAddressOf());
        if (FAILED(hr))
        {
            // 非致命重复性错误 ⇒ 按槽独立限频。
            log_ngx_error_throttled<log_throttle_slot::Slot::UavFail>(
                L"ngx_inst uav fail k=%d hr=0x%08X", k, static_cast<unsigned>(hr));
            return fail();
        }
    }

    // 2026-12-25（DLSS SR 静态世界 FP32 运动矢量去量化）：只读深度 SRV 非致命，
    // 创建失败仅停用 SR 去量化，不影响超分建池与主链。
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC dsd {};
        dsd.Format = DXGI_FORMAT_R32_FLOAT;
        dsd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        dsd.Texture2D.MipLevels = 1;
        if (FAILED(dev->CreateShaderResourceView(inst.depth.Get(), &dsd,
                                                 inst.depth_srv.ReleaseAndGetAddressOf())) ||
            !inst.depth_srv)
        {
            inst.depth_srv.Reset();
        }
    }

    // 16 B 常量缓冲（§3.6.5：b0 由 upload_cb 填）
    D3D11_BUFFER_DESC bd {};
    bd.ByteWidth      = 16;
    bd.Usage          = D3D11_USAGE_DEFAULT;
    bd.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = 0;
    hr = dev->CreateBuffer(&bd, nullptr, inst.cb.GetAddressOf());
    // 非致命重复性错误 ⇒ 按槽独立限频。
    if (FAILED(hr))
    {
        log_ngx_error_throttled<log_throttle_slot::Slot::CbFail>(
            L"ngx_inst cb fail hr=0x%08X", static_cast<unsigned>(hr));
        return fail();
    }

    // 2026-11-28（OPEN-ISSUES §10）：独立 motion CS 专用的第二份 16 B cb（复用同一个 desc）。
    //   为什么需要两份见 struct NgxInstance 里 motion_cb 的说明 —— 那份 CS 读 b0.x = g_flip，
    //   而共享 cb 的 b0.x 是 depth_scale；两份各写各的，谁也不用将就对方的槽位。
    // ★ 失败沿用 cb 的限频槽（同一条 CreateBuffer 路径、同一种非致命重复性错误），不新增槽。
    hr = dev->CreateBuffer(&bd, nullptr, inst.motion_cb.GetAddressOf());
    if (FAILED(hr))
    {
        log_ngx_error_throttled<log_throttle_slot::Slot::CbFail>(
            L"ngx_inst motion_cb fail hr=0x%08X", static_cast<unsigned>(hr));
        return fail();
    }

    const DXGI_FORMAT out_typed_fmt = output_enc_format_for(output_fmt);
    if (use_pq)
    {
        D3D11_UNORDERED_ACCESS_VIEW_DESC cud {};
        cud.Format             = DXGI_FORMAT_R16G16B16A16_FLOAT;
        cud.ViewDimension      = D3D11_UAV_DIMENSION_TEXTURE2D;
        cud.Texture2D.MipSlice = 0;
        hr = dev->CreateUnorderedAccessView(inst.color.Get(), &cud, inst.color_uav.GetAddressOf());
        if (FAILED(hr) || !inst.color_uav)
        {
            log_ngx_error_throttled<log_throttle_slot::Slot::OutputPostViewFail>(
                L"ngx_core output_post fail stage=color_uav hr=0x%08X pq=%d ds=%d",
                static_cast<unsigned>(hr), use_pq ? 1 : 0, want_downsample ? 1 : 0);
            return fail();
        }
    }

    if (use_pq || want_downsample)
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC osd {};
        osd.Format              = use_pq ? DXGI_FORMAT_R16G16B16A16_FLOAT : out_typed_fmt;
        osd.ViewDimension       = D3D11_SRV_DIMENSION_TEXTURE2D;
        osd.Texture2D.MipLevels = 1;
        hr = dev->CreateShaderResourceView(inst.output.Get(), &osd, inst.output_srv.GetAddressOf());
        if (FAILED(hr) || !inst.output_srv)
        {
            log_ngx_error_throttled<log_throttle_slot::Slot::OutputPostViewFail>(
                L"ngx_core output_post fail stage=output_srv hr=0x%08X pq=%d ds=%d",
                static_cast<unsigned>(hr), use_pq ? 1 : 0, want_downsample ? 1 : 0);
            return fail();
        }

        // 2026-12-20（优化 A）：output_pq / output_pq_uav 不再急切预分配 —— 正常路径由
        //   finalize_output_d11 直写游戏 output_target 的 typed UAV，仅无 UAV 标志或建视图
        //   失败时在 ensure_output_pq_fallback 里按需懒建（每实例省 ~33 MB 显存）。
    }

    inst.uw = uw;
    inst.uh = uh;
    inst.pq_linear_active = use_pq;
    inst.downsample_needed = want_downsample;
    if (want_downsample)
    {
        log_ngx_error(L"ngx_core supersample_aa_chain active=1 %ux%u->%ux%u->%ux%u pq=%d",
                      rw, rh, uw, uh, dw, dh, use_pq ? 1 : 0);
    }
    if (use_pq)
    {
        log_ngx_error(L"ngx_core pq_linear_chain active=1 %ux%u->%ux%u", rw, rh, dw, dh);
    }

    // 2026-12-20（Stage B，SDS §3.3）：成功建池后递增 pool_epoch 并发布 DLSS-G 池快照。
    ++inst.pool_epoch;
    publish_dlssg_pool_snapshot(inst);

    return true;
}

// 2026-12-20：默认关 reactive 时跳过预分配；仅当回退到写 reactive 的 CS 变体（3-UAV/2-UAV）
// 且池内未预分配 inst.reactive / inst.reactive_uav 时按需懒建一次。
// 失败锁存 reactive_fallback_failed（随 release_pool_resources 复位），避免每帧重复 CreateTexture2D/CreateUAV。
static bool ensure_reactive_resource(ID3D11Device *dev, NgxInstance &inst)
{
    if (inst.reactive && inst.reactive_uav)
        return true;
    if (dev == nullptr || inst.reactive_fallback_failed || inst.rw == 0 || inst.rh == 0)
        return false;
    // 防御半成品态：若遗留单边纹理/视图，先成对释放再重建，避免 GetAddressOf() 覆写既有指针泄漏。
    if (inst.reactive || inst.reactive_uav)
    {
        inst.reactive_uav.Reset();
        inst.reactive.Reset();
    }
    const PoolDesc desc = { DXGI_FORMAT_R8_UNORM,
                            D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
                            "reactive" };
    const int id = static_cast<int>(inst.key & 0xFFFF);
    if (!make_pool_texture(dev, desc, inst.rw, inst.rh, inst.reactive, id))
    {
        inst.reactive.Reset();
        inst.reactive_fallback_failed = true;
        return false;
    }
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud {};
    ud.Format             = DXGI_FORMAT_R8_UNORM;
    ud.ViewDimension      = D3D11_UAV_DIMENSION_TEXTURE2D;
    ud.Texture2D.MipSlice = 0;
    const HRESULT hr = dev->CreateUnorderedAccessView(inst.reactive.Get(), &ud,
                                                      inst.reactive_uav.GetAddressOf());
    if (FAILED(hr) || !inst.reactive_uav)
    {
        log_ngx_error_throttled<log_throttle_slot::Slot::UavFail>(
            L"ngx_inst uav fail k=2 hr=0x%08X", static_cast<unsigned>(hr));
        inst.reactive_uav.Reset();
        inst.reactive.Reset();
        inst.reactive_fallback_failed = true;
        return false;
    }
    return true;
}

// destroy_instance：幂等，未创建时调用安全。
// ★ T-4 第 2 轮修复（MAJOR-1）：资源清理段抽到 release_pool_resources()，与 create_pool 共用。
//   **对外行为完全不变**：仍 g_release(feature)、仍 feature_create_failed = false、
//   仍 key_valid = false。create_pool 不能承担这三件事（见 release_pool_resources 上方注释）。
// 2026-12-06（M-4b）：destroy_instance() 与 shutdown_all() 共用唯一实例全量清理实现，
//   避免后续在 NgxInstance 新增随对象消亡的状态字段时只清一边、漏清另一边。
//   destroy_instance() 保留无参壳子，shutdown_all() 传入 L"shutdown_all" 以保持原有 where= 日志口径。
static void destroy_instance_with_reason(const wchar_t *where)
{
    // ★ feature 是裸 handle，ComPtr 管不到，必须经 SEH 包装手工释放
    release_feature_guarded(g_inst.feature, where);
    g_inst.feature_create_failed = false;   // 对象销毁 ⇒ 锁存随对象消失（不是「清锁重试」）
    // 2026-11-13（§5）：失败 key 与锁存同寿。**必须一起清** —— 否则换了设备/尺寸后
    //   新实例会拿旧实例的 key 作比较，key_changed 可能恒假 ⇒ 白丢一次重试机会；
    //   更糟的是 feature_fail_key_valid 残留时，间隔判据会以旧 tick 为起点。
    g_inst.feature_fail_key       = CreateFeatureInputKey {};
    g_inst.feature_fail_key_valid = false;
    g_inst.feature_fail_rc        = 0;
    g_inst.feature_fail_tick      = 0;
    // T-8 M4-a：feature 句柄没了 ⇒ 那份「本次 CreateFlags 输入」快照也就不再描述任何活对象。
    // ★ 必须一起清：否则 key 切换后（destroy + create_instance）旧快照会残留，
    //   若此时位图恰好不同，第 5 步会判定 flags_changed 再白重建一次刚建好的资源池。
    g_inst.feature_flags_bits  = 0;
    g_inst.feature_flags_valid = false;
    // 6 纹理 + 2 cb + 5 UAV + 1 SRV + 4 槽直写×2 + 3×4 槽输入 SRV×2 + 2×4 槽纹理 desc 缓存×1 全是 ComPtr，置空即自动 Release
    // （★ 含 cb_uploaded_* 复位、输入 SRV 4 槽 LRU 清空/借用指针置空、直写与回退锁存复位、color/output desc 缓存清空）
    release_pool_resources(g_inst);
    g_inst.key_valid = false;
    // 2026-12-20（Stage B，SDS §3.3）：销毁结束后清空 DLSS-G 池快照（释放旧纹理强引用）。
    clear_dlssg_pool_snapshot(g_inst.pool_epoch);
}

static void destroy_instance()
{
    destroy_instance_with_reason(L"destroy_instance");
}

// create_instance：写 key/尺寸/格式 → 建池。失败时自己回滚。
static bool create_instance(std::uint64_t key, ID3D11Device *dev,
                            std::uint32_t rw, std::uint32_t rh,
                            std::uint32_t dw, std::uint32_t dh,
                            DXGI_FORMAT color_fmt, DXGI_FORMAT output_fmt)
{
    // 先把尺寸/格式写回 inst —— create_pool() 直接读 inst.color_fmt/output_fmt
    g_inst.key        = key;
    g_inst.rw = rw;  g_inst.rh = rh;
    g_inst.dw = dw;  g_inst.dh = dh;
    g_inst.color_fmt  = color_fmt;
    g_inst.output_fmt = output_fmt;
    g_inst.first      = true;
    g_inst.eval_fail_streak = 0;

    if (!create_pool(dev, g_inst, rw, rh, dw, dh, key))
    {
        destroy_instance();     // ★ 自己回滚：半成品资源不能留
        return false;
    }
    g_inst.key_valid = true;
    return true;
}

// ensure_instance：对外唯一入口。key 未变则直接返回；变了则 destroy + create。
// **失败返回 false，调用方 return false；不置 g_release_all**（建池失败可能是瞬时的）。
static bool ensure_instance(std::uint64_t key, ID3D11Device *dev,
                            std::uint32_t rw, std::uint32_t rh,
                            std::uint32_t dw, std::uint32_t dh,
                            DXGI_FORMAT color_fmt, DXGI_FORMAT output_fmt)
{
    // ★ 2026-11-30（阶段 2b A-5）：四条复用判据已收进 ngx_decide::instance_reuse（纯层）。
    //   本函数只做两件事：① 采 facts（一次填完，不拆成多次调用）；② 按返回的 ReuseAction 分派动作。
    //   判据/动作的分界就是下面的 switch：每个 case 里的语句全是动作（写实例字段 / 打日志 / 重建），
    //   纯层一行都没有。账本条目见 NgxDecisionsTest 的 kSideEffects（A-5 段）。
    //
    // ★★ 顺序纪律（本批最容易写错的一处）：同 key 判据（key_valid && key_equal）**不经过任何门控**，
    //    必须先于 cross_key_enabled 判定 —— 倒过来，NgxCrossKeyReuse=0 的机器上「key 没变」也会落到
    //    重建分支，即每帧 destroy_instance() + create_instance()（原来是一条 return true 的快速路径）。
    //
    // ★★ 危险边界（本批不消除，只登记）：六项尺寸/格式比较仍在壳侧压成一个 geom_equal 传入 ——
    //    纯层不重算（那是另一件事）。⇒ 纯层矩阵**永远看不见**六项里漏一项 / 两边接反 / == 写成 !=；
    //    这三类由 NgxDecisionsTest 的 L1 账本整块子串条目 + 六条对抗实验钉住。
    //
    // 事实采集代价（2026-12-20 更正）：同 key 顶层快路径已在入口提前返回（稳态每帧只做 key_valid 与
    //   64 位 key 比较）；仅当 key 变化 / 重建时才计算 geom_equal、pool_ok、reuse_facts 与
    //   cross_key_reuse()（一次 6 个标量读 + ComPtr 判空 + 1 次 relaxed atomic load）。
    //   它不是探针 / I/O / 字符串拼接（AGENTS.md §二.5 三条禁令都不触发），真实代价未测。
    //
    // ★★ 跨 key 复用（配置键 NgxCrossKeyReuse，默认开）：key 变了，但建池/建 feature 真正
    //    依赖的「尺寸 + 格式」全等 ⇒ 现有池与 feature 描述的仍是同一个东西，销毁再建纯属浪费。
    //    实机 E2 证据：6 次 ngx_inst switch 的 sw_fmt/color_fmt/depth_inv/flags 完全相同，
    //    却每次都花 ~502ms 在 destroy_instance() 的 g_release(feature) 上；
    //    无 feature 可释放的那次只用 520us。E1 日志：switch 1 次 / reuse 13 次 / rebuild_us=0。
    //    ★ 只放行「尺寸与格式全等」：任一项不同都落到下面的 destroy + create，行为不变。
    //    ★ 必须把 key 写回 g_inst.key：否则同 key 分支永远不命中，每帧都会重新进跨 key 分支。
    //    ★ 配置门控放在条件最前面：门控关时整条跨 key 分支不可达，控制流直接落到
    //      destroy_instance() + create_instance()，与引入本键之前的路径逐字节一致
    //      （唯一的差别是求值了一次 atomic relaxed load）。
    // 2026-12-20：同 key 热路径快速返回 —— 与 ngx_decide::instance_reuse 的首条 SameKey 判据
    // （key_valid && key == g_inst.key）逐字等价，不经 cross_key_reuse() 门控；命中时跳过 6 项几何比较、
    // 池纹理判空与 relaxed atomic 读。下方 reuse_facts / switch 保留 SameKey 兜底分支与纯层语义一致。
    if (g_inst.key_valid && g_inst.key == key)
        return true;
    const bool geom_equal = g_inst.rw == rw && g_inst.rh == rh && g_inst.dw == dw && g_inst.dh == dh &&
                            g_inst.color_fmt == color_fmt && g_inst.output_fmt == output_fmt;
    // ★★ 安全校验（宁可慢也不出错）：尺寸/格式全等**只说明 key 背后的语义等价**，
    //    并不证明现有资源仍然可用。以下两类东西可能在别处被释放/半成品化：
    //      · feature 句柄（裸 handle，不归 ComPtr 管）；
    //      · 池内 5 张纹理（ComPtr，理论上 key_valid 为真时非空，但 key_valid 只是一个
    //        bool，任何一处漏置位都会让它与真实状态脱钩；默认关 reactive 时允许 g_inst.reactive 为空，
    //        由 ensure_reactive_resource 在回退写 reactive 变体时按需懒建，pool_ok 条件化判非空）。
    //    复用一份半成品资源去 EvaluateFeature，后果是**画面错误或驱动崩溃**，
    //    且远比起一次重建难排查 ⇒ 任一不满足就**放弃复用**，落到 destroy + create。
    const bool feature_ok = (g_inst.feature != nullptr);
    const bool pool_ok    = (g_inst.color && g_inst.depth && g_inst.motion &&
                             (!g_use_reactive || g_inst.reactive) && g_inst.output);
    // 六个事实按**声明顺序**逐字段点名（不用位置初始化：六个字段全是 bool，位置写反不会报错，只会把
    //   语义悄悄调包 —— 正是本批要防的那类错误）。
    // ★ 同 key 且已建好 ⇒ 直接复用；key == 0 是合法值（§4.4 B-7），**不能**用 key != 0 判断「已建」。
    const ngx_decide::ReuseFacts reuse_facts = {
        .cross_key_enabled = cross_key_reuse(),
        .key_valid         = g_inst.key_valid,
        .key_equal         = g_inst.key == key,
        .geom_equal        = geom_equal,
        .feature_ok        = feature_ok,
        .pool_ok           = pool_ok,
        .feature_create_failed = g_inst.feature_create_failed,
    };
    switch (ngx_decide::instance_reuse(reuse_facts))
    {
    case ngx_decide::ReuseAction::SameKey:
        return true;

    case ngx_decide::ReuseAction::CrossReuseSkipResources:
        // 用限频槽打：这条在"资源真出问题"时会**每次 key 变化都命中**，与 reuse 行同族，
        //   必须限频；同样保证首现可见（前 8 条全打）。
        // ★ 必须用**独立槽** InstReuseSkip：与上面的 InstReuse 共用槽号会让两个调用点
        //   共享同一个计数器 ⇒ 后出现者的首现被吞（见 LOG_SLOT_LIST 上方"残余 ①"）。
        // ★ 注意这不是"静默降级"：下面这条 warn 行说明是哪一项不满足，而且这条路径与
        //   cross_key_reuse=0 时的路径**完全相同**（都会重建），所以最坏情况就是退回到
        //   引入本键之前的性能，不会更差，也不会每帧重复降级。
        log_ngx_error_throttled<log_throttle_slot::Slot::InstReuseSkip>(
            L"ngx_inst reuse skip reason=resources_invalid feature=%d pool=%d "
            L"from=0x%llX to=0x%llX",
            feature_ok ? 1 : 0, pool_ok ? 1 : 0,
            static_cast<unsigned long long>(g_inst.key),
            static_cast<unsigned long long>(key));
        break;

    case ngx_decide::ReuseAction::CrossReuse:
        log_ngx_inst_reuse(g_inst.key, key);
        g_inst.key            = key;
        // ★ 2026-11-10（独立审核 MINOR-1）：复用**必须**补一次 Reset。
        //   改动前 key 变化走 destroy+create，create_instance 置 first=true ⇒ 下一帧 Reset=1
        //   ⇒ NGX 时域历史归零。复用路径不重建 feature，若不置 first，就会让新 key
        //   继承旧 key 的历史（两个不同视图的时域累积互相污染）。
        //   成本可忽略：只多一次 Reset 标志，不重建 feature。
        g_inst.first          = true;
        g_prev_key            = key;
        return true;

    case ngx_decide::ReuseAction::CrossReuseKeepFailLatch:
        // 2026-12-06（M-1）：同尺寸跨 key 切换时若仅处于 CreateFeature 失败锁存态且池完整，
        // 保留现有资源池与 feature_create_failed / feature_fail_* 退避锁存，只承接新 key 并重置 first，
        // 交由同帧下游 dispatch_step_feature 正常执行 should_retry_create 门控；不销毁重建、不绕过 2s 退避。
        g_inst.key   = key;
        g_inst.first = true;
        g_prev_key   = key;
        return true;

    case ngx_decide::ReuseAction::Rebuild:
        break;
    }

    // ---- 切换：先释放，再重建 ----
    const std::uint64_t t0 = qpc_us();
    destroy_instance();                  // ReleaseFeature + ComPtr 自动放纹理/UAV/SRV/cb
    if (!create_instance(key, dev, rw, rh, dw, dh, color_fmt, output_fmt))
    {
        return false;                    // 建池失败：本帧放弃（create_instance 已回滚）
    }
    const std::uint64_t dt = qpc_us() - t0;
    log_ngx_inst_switch(g_prev_key, key, dt);
    g_prev_key = key;
    return true;
}

// 2026-12-20（照上游 a619fe2）：输入 SRV 4 槽 LRU 查找/分配；命中刷新 tick。
static SrcSrvSlot *find_or_alloc_src_srv_slot(std::array<SrcSrvSlot, 4> &slots,
                                              ID3D11Texture2D *tex, std::uint64_t &tick)
{
    if (tex == nullptr)
        return nullptr;
    for (SrcSrvSlot &slot : slots)
    {
        if (slot.src.Get() == tex)
        {
            slot.tick = ++tick;
            return &slot;
        }
    }
    SrcSrvSlot *evict = &slots[0];
    for (SrcSrvSlot &slot : slots)
    {
        if (!slot.src)
        {
            evict = &slot;
            break;
        }
        if (slot.tick < evict->tick)
            evict = &slot;
    }
    evict->srv.Reset();
    evict->stencil_srv.Reset();
    evict->stencil_tried = false;
    evict->src = tex;
    evict->w = 0;
    evict->h = 0;
    evict->fmt = DXGI_FORMAT_UNKNOWN;
    evict->tick = ++tick;
    return evict;
}

// 2026-12-20：4 槽 LRU 纹理 desc 查询，命中直接复制缓存 desc 并刷新 tick，未命中才调 GetDesc()。
static void lookup_tex_desc(std::array<TexDescSlot, 4> &slots, std::uint64_t &tick,
                            ID3D11Texture2D *tex, D3D11_TEXTURE2D_DESC &out_desc)
{
    out_desc = {};
    if (tex == nullptr)
        return;
    for (TexDescSlot &slot : slots)
    {
        if (slot.tex.Get() == tex)
        {
            slot.tick = ++tick;
            out_desc = slot.desc;
            return;
        }
    }
    TexDescSlot *evict = &slots[0];
    for (TexDescSlot &slot : slots)
    {
        if (!slot.tex)
        {
            evict = &slot;
            break;
        }
        if (slot.tick < evict->tick)
            evict = &slot;
    }
    D3D11_TEXTURE2D_DESC d {};
    tex->GetDesc(&d);
    evict->tex = tex;
    evict->desc = d;
    evict->tick = ++tick;
    out_desc = d;
}

// 深度 CS 的 t0：格式三分支 + 4 槽 LRU 缓存。
// ★ 必须走 GetDesc(&td) 出参形式 —— ID3D11Texture2D 没有无参 GetDesc() 重载，
//   写 GetDesc().Format 会 C2660。
static bool ensure_depth_src_srv(const ffx::FrameInput &in, NgxInstance &inst)
{
    // 2026-12-20（照上游 a619fe2）：入口先清空借用指针与尺寸，确保任何早退/失败不残留上一帧值。
    inst.depth_src_srv = nullptr;
    inst.depth_src_w = inst.depth_src_h = 0;
    inst.depth_src_fmt = DXGI_FORMAT_UNKNOWN;

    // ★★ T-4 第 2 轮修复（MAJOR-2）：入口判空。旧代码直接 in.depth->GetDesc(&dtd)，
    //   **E0 推断**（空指针解引用；未做崩溃复现归档故不标 E1，见 SDS §0 的 S-109）：注入型 DLL 里是游戏进程崩溃而非 fail-open。
    //   契约与函数尾部一致：false ⇒ 本帧放弃（fail-open，调用方走原生放行）。
    //   ★ 必须在 GetDesc 之前 —— 挪到后面等于没修。
    // 2026-12-04（37a）：这条早退是 T-4 修的崩溃点，但修完仍**无痕** —— 深度输入缺失与
    //   「格式不在映射表里」（已有 depth_srv_fmt_unmapped）是两件不同的事实，不能靠后者推断。
    if (in.depth == nullptr)
    {
        log_ngx_error_throttled<log_throttle_slot::Slot::DepthNull>(
            L"ngx_core depth_srv_skip reason=depth_null");
        return false;
    }
    if (!g_device)
        return false;

    // 2026-12-03（深度输入 SRV 格式映射）：格式选择搬到 NgxDepthSrvFmt.h 的纯函数里（零依赖、
    //   由 NgxDepthSrvFmtTest 逐格式钉住）。这里只做接线：
    //   · mapped == false ⇒ 这个族不在表里，走了保底 R32_FLOAT。保底对 R32_TYPELESS(39) /
    //     R32_FLOAT(41) 恰好正确，对其余族会被 D3D 拒绝并落到下面那条 depth_srv_fail ——
    //     两种情况都要留痕，否则「超分没生效」永远没有日志可查。
    // 2026-12-06：GetDesc 已移入重建分支（原「每帧内省」的等价类改动，见文末「已解决」的
    //   ensure_depth_src_srv 条目）。同一 ID3D11Texture2D 对象 ⇒ 同一份 desc（D3D11 资源创建后
    //   尺寸与格式不可变，无 resize 接口）；2026-12-20（照上游 a619fe2）起升级 4 槽 LRU 缓存，
    //   命中时零 GetDesc / 零 CreateShaderResourceView。

    SrcSrvSlot *slot = find_or_alloc_src_srv_slot(inst.depth_src_srvs, in.depth, inst.depth_src_tick);
    if (slot->srv != nullptr)
    {
        inst.depth_src_srv = slot->srv.Get();
        inst.depth_src_w = slot->w;
        inst.depth_src_h = slot->h;
        inst.depth_src_fmt = slot->fmt;
        return true;
    }

    D3D11_TEXTURE2D_DESC dtd {};
    in.depth->GetDesc(&dtd);
    bool fmt_mapped = false;
    const DXGI_FORMAT srv_fmt = ngx_depth_srv::depth_srv_format(dtd.Format, &fmt_mapped);
    // ★ 本行的节奏因此由「每帧（限流后）」变为「每次重建一次」：格式是纹理属性而非每帧事实，
    //   重建时记一次足够定位（见文末「已解决」的 ensure_depth_src_srv 条目）。
    if (!fmt_mapped)
    {
        log_ngx_error_throttled<log_throttle_slot::Slot::DepthSrvFmtUnmapped>(
            L"ngx_core depth_srv_fmt_unmapped fmt=0x%03X w=%u h=%u",
            static_cast<unsigned>(dtd.Format), dtd.Width, dtd.Height);
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srv {};
    srv.Format = srv_fmt;
    srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;
    // ★ 失败必须留痕：本函数的 false 只让调用方 fail-open 到原生，玩家侧没有任何提示。
    const HRESULT srv_hr = g_device->CreateShaderResourceView(in.depth, &srv, slot->srv.GetAddressOf());
    if (FAILED(srv_hr) || !slot->srv)
    {
        log_ngx_error_throttled<log_throttle_slot::Slot::DepthSrvFail>(
            L"ngx_core depth_srv_fail fmt=0x%03X hr=0x%08X w=%u h=%u",
            static_cast<unsigned>(dtd.Format), static_cast<unsigned>(srv_hr), dtd.Width, dtd.Height);
        // 2026-12-20（照上游 a619fe2）：失败清槽，不占槽、不钉住失败纹理。
        slot->srv.Reset();
        slot->stencil_srv.Reset();
        slot->stencil_tried = false;
        slot->src.Reset();
        slot->w = 0;
        slot->h = 0;
        slot->fmt = DXGI_FORMAT_UNKNOWN;
        slot->tick = 0;
        return false;
    }
    // 尺寸在重建时随 desc 一并缓存，供合并判据用。
    slot->w = dtd.Width;
    slot->h = dtd.Height;
    slot->fmt = dtd.Format;
    inst.depth_src_srv = slot->srv.Get();
    inst.depth_src_w = slot->w;
    inst.depth_src_h = slot->h;
    inst.depth_src_fmt = slot->fmt;
    return true;
}

// motion CS 的 t0：格式固定 R10G10B10A2_UNORM（没有三分支）。
// ★ 不能照 in.motion 的实际格式：游戏 motion 是 R10G10B10A2_TYPELESS(23)，
//   TYPELESS 不能直接建 SRV（E_INVALIDARG），且解码公式假定 rg 是 UNORM [0,1]。
static bool ensure_motion_src_srv(const ffx::FrameInput &in, NgxInstance &inst)
{
    // 2026-12-20（照上游 a619fe2）：入口先清空借用指针与尺寸，确保任何早退/失败不残留上一帧值。
    inst.motion_src_srv = nullptr;
    inst.motion_src_w = inst.motion_src_h = 0;
    inst.motion_src_fmt = DXGI_FORMAT_UNKNOWN;

    // ★★ T-4 第 2 轮修复（MAJOR-2）：与 ensure_depth_src_srv 对齐的显式判空。
    //   本函数当前不会崩（不调 GetDesc），但不判空时 CreateShaderResourceView(nullptr)
    //   只是碰巧失败并被下面的 FAILED 分支吃掉 —— 依赖"碰巧"是缺陷，显式判空。
    //   同族函数行为必须对称（审核 MAJOR-2 的原始意见）。
    // 2026-12-04（37a）：这条早退此前**无痕** —— 日志里「motion 视图没建出来」与「建视图失败」
    //   是同一种症状（都只表现为 motion_src_srv 为空），无法归因；补一条独立槽位的日志。
    if (in.motion == nullptr)
    {
        log_ngx_error_throttled<log_throttle_slot::Slot::MotionSrvNull>(
            L"ngx_core motion_srv_fail reason=null");
        return false;
    }
    if (!g_device)
        return false;

    SrcSrvSlot *slot = find_or_alloc_src_srv_slot(inst.motion_src_srvs, in.motion, inst.motion_src_tick);
    if (slot->srv != nullptr)
    {
        inst.motion_src_srv = slot->srv.Get();
        inst.motion_src_w = slot->w;
        inst.motion_src_h = slot->h;
        inst.motion_src_fmt = slot->fmt;
        return true;
    }

    // 尺寸供合并判据用（只在纹理未命中重建时取一次 desc）
    D3D11_TEXTURE2D_DESC mdd {};
    in.motion->GetDesc(&mdd);
    D3D11_SHADER_RESOURCE_VIEW_DESC srv {};
    srv.Format        = (mdd.Format == DXGI_FORMAT_R16G16B16A16_UNORM)
        ? DXGI_FORMAT_R16G16B16A16_UNORM
        : DXGI_FORMAT_R10G10B10A2_UNORM;
    srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;
    // 2026-12-04（37a）：hr 是区分「格式/族不支持」与「设备/资源状态异常」的唯一线索，此前
    //   只有静默 Reset；写法照 ensure_depth_src_srv（先存 HRESULT 再判 FAILED）。
    const HRESULT srv_hr = g_device->CreateShaderResourceView(in.motion, &srv, slot->srv.GetAddressOf());
    if (FAILED(srv_hr) || !slot->srv)
    {
        log_ngx_error_throttled<log_throttle_slot::Slot::MotionSrvCreate>(
            L"ngx_core motion_srv_fail reason=srv hr=0x%08X",
            static_cast<unsigned>(srv_hr));
        // 2026-12-20（照上游 a619fe2）：失败清槽，不占槽、不钉住失败纹理。
        slot->srv.Reset();
        slot->src.Reset();
        slot->w = 0;
        slot->h = 0;
        slot->fmt = DXGI_FORMAT_UNKNOWN;
        slot->tick = 0;
        return false;
    }
    slot->w = mdd.Width;
    slot->h = mdd.Height;
    slot->fmt = mdd.Format;
    inst.motion_src_srv = slot->srv.Get();
    inst.motion_src_w = slot->w;
    inst.motion_src_h = slot->h;
    inst.motion_src_fmt = slot->fmt;
    return true;
}

// 2026-12-19：PQ 解码 CS 的 t0（固定 R10G10B10A2_UNORM，与 ensure_motion_src_srv 同口径 4 槽 LRU 缓存）。
static bool ensure_color_src_srv(ID3D11Texture2D *color, const D3D11_TEXTURE2D_DESC &cdesc, NgxInstance &inst)
{
    // 2026-12-20（照上游 a619fe2）：入口先清空借用指针与尺寸，确保任何早退/失败不残留上一帧值。
    inst.color_src_srv = nullptr;
    inst.color_src_w = inst.color_src_h = 0;
    // 保持原有无日志行为：color 为空或设备缺失直接返回 false。
    if (color == nullptr || !g_device)
        return false;

    SrcSrvSlot *slot = find_or_alloc_src_srv_slot(inst.color_src_srvs, color, inst.color_src_tick);
    if (slot->srv != nullptr)
    {
        inst.color_src_srv = slot->srv.Get();
        inst.color_src_w = slot->w;
        inst.color_src_h = slot->h;
        return true;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srv {};
    srv.Format              = (cdesc.Format == DXGI_FORMAT_R16G16B16A16_UNORM)
        ? DXGI_FORMAT_R16G16B16A16_UNORM
        : DXGI_FORMAT_R10G10B10A2_UNORM;
    srv.ViewDimension       = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;
    const HRESULT srv_hr = g_device->CreateShaderResourceView(color, &srv, slot->srv.GetAddressOf());
    if (FAILED(srv_hr) || !slot->srv)
    {
        // 失败冷路径复用参数 cdesc（省去重复 GetDesc），便于日志区分格式/BindFlags 不支持与设备/资源异常。
        log_ngx_error_throttled<log_throttle_slot::Slot::ColorSrvCreate>(
            L"ngx_core color_srv_fail reason=srv hr=0x%08X fmt=%d bind=0x%X",
            static_cast<unsigned>(srv_hr), static_cast<int>(cdesc.Format),
            static_cast<unsigned>(cdesc.BindFlags));
        // 2026-12-20（照上游 a619fe2）：失败清槽，不占槽、不钉住失败纹理。
        slot->srv.Reset();
        slot->src.Reset();
        slot->w = 0;
        slot->h = 0;
        slot->tick = 0;
        return false;
    }
    slot->w = cdesc.Width;
    slot->h = cdesc.Height;
    inst.color_src_srv = slot->srv.Get();
    inst.color_src_w = slot->w;
    inst.color_src_h = slot->h;
    return true;
}

static bool decode_pq_color_d11(ID3D11DeviceContext *ctx, ID3D11Texture2D *color,
                                const D3D11_TEXTURE2D_DESC &cdesc, NgxInstance &inst)
{
    if (ctx == nullptr || color == nullptr || !inst.color_uav)
    {
        log_ngx_error_throttled<log_throttle_slot::Slot::PqDecodeFail>(
            L"ngx_core pq_decode_fail reason=ptr ctx=%d color=%d uav=%d",
            ctx != nullptr ? 1 : 0, color != nullptr ? 1 : 0, inst.color_uav ? 1 : 0);
        return false;
    }
    if (cdesc.Width < inst.rw || cdesc.Height < inst.rh)
    {
        log_ngx_error_throttled<log_throttle_slot::Slot::PqDecodeFail>(
            L"ngx_core pq_decode_fail reason=size src=%ux%u need=%ux%u",
            cdesc.Width, cdesc.Height, inst.rw, inst.rh);
        return false;
    }
    if (!ensure_color_src_srv(color, cdesc, inst))
    {
        log_ngx_error_throttled<log_throttle_slot::Slot::PqDecodeFail>(
            L"ngx_core pq_decode_fail reason=srv");
        return false;
    }
    if (!ngxshaders::dispatch_pq_decode_cs(ctx, inst.color_src_srv, inst.color_uav.Get(), inst.rw, inst.rh))
    {
        log_ngx_error_throttled<log_throttle_slot::Slot::PqDecodeFail>(
            L"ngx_core pq_decode_fail reason=dispatch size=%ux%u", inst.rw, inst.rh);
        return false;
    }
    return true;
}

// ============================================================================
// 2026-11-28（NgxZeroCopy / P0-2）：EvaluateFeature / 直写分支期间的 OM 绑定保护
//
// 为什么必须有它：zc 出向生效时 NGX 要把游戏的 in.output_target 当 UAV 写，而**同一张
//   纹理此刻正被绑成 RTV**（in.output_target 的来源就是本 draw 的 output_rtv_slot，见
//   zc_evaluate 的块头注）。D3D11 规定同一资源不能同时被绑成 RTV 与 UAV ⇒ eval 前保存
//   整组 OM（8 个 RTV + 1 个 DSV）并解绑，eval 后**原样**恢复（含 depth-stencil）。
//
// ★ 恢复这一步本身就是保护动作，不能因为「这次判过输出不在 OM 集合」就跳过
//   （计划审核细则 2 已明确禁止「只在指针变化时查 / 只在命中时处理」的优化）：
//     ① 绑定状态每帧都可能变，「缓存出来的没绑」是不可复现错误的分母；
//     ② 恢复 OMSetRenderTargets 同时把 NGX 内部可能残留的 UAV 绑定挤掉 ⇒ 游戏拿回的 OM
//        状态与进来时逐位等价。
//
// ★★ 为什么用 RAII（审核细则 1）：eval 之后到函数末尾有多条 return 出口，逐一在 return
//   前补恢复迟早漏一处，而漏一次的后果是把游戏的 OM 状态**永久留空**（黑屏/错帧，且下一
//   次 dispatch 只会继续错下去）。析构在**任何**出口都会跑；同时提供 restore() 让调用方在
//   eval 返回后立刻恢复，不把游戏的状态拖到后面的日志/采样之后。
// ★ 键=0 / 非 zc 帧：整块（含 OMGetRenderTargets 本身）被 if (inst.zc_out_ok) 短路 ⇒
//   一次 D3D 调用都不多（R-11 是「零新增 D3D 调用」，不是「零新增日志」）。
// ★ 2026-12-20（优化 A）：finalize_output_d11 的直写分支（direct_uav != nullptr）同样依赖本类
//   的 RAII 析构兜底恢复 OM —— 派发失败提前 return false 时也必恢复（保存解绑 / 原样恢复成对）。
// ============================================================================
class OmBindGuard
{
public:
    OmBindGuard() = default;
    OmBindGuard(const OmBindGuard &) = delete;
    OmBindGuard &operator=(const OmBindGuard &) = delete;
    ~OmBindGuard()
    {
        restore();
    }

    // 保存当前 OM 绑定并解绑。**只允许在两个需要临时解绑 OM 的分支调用**：dispatch_step_eval 的
    //   zc_out_ok 块、finalize_output_d11 的直写分支（见类头注）。
    void save_and_unbind(ID3D11DeviceContext *ctx)
    {
        if (ctx == nullptr || ctx_ != nullptr)
            return;
        ctx_ = ctx;
        ctx_->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs_, &dsv_);
        // 无条件解绑（不是「命中了才解绑」）：理由见类头注 ★。
        ctx_->OMSetRenderTargets(0, nullptr, nullptr);
    }

    // 原样恢复 + 逐个 Release。幂等：RAII 析构再调一次是空操作。
    void restore()
    {
        if (ctx_ == nullptr)
            return;
        ctx_->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs_, dsv_);
        for (auto &rtv : rtvs_)
        {
            if (rtv != nullptr)
            {
                rtv->Release();   // OMGetRenderTargets 逐个 AddRef 过 ⇒ 必须成对释放
                rtv = nullptr;
            }
        }
        if (dsv_ != nullptr)
        {
            dsv_->Release();   // 同上：OMGetRenderTargets 对非空 DSV 也 AddRef 过
            dsv_ = nullptr;
        }
        ctx_ = nullptr;
    }

private:
    ID3D11DeviceContext *ctx_ = nullptr;   // 非空 = 已保存且尚未恢复
    ID3D11RenderTargetView *rtvs_[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] {};
    ID3D11DepthStencilView *dsv_ = nullptr;
};

// 2026-12-20（优化 A，照上游 962a11f）：为游戏输出纹理懒建/复用 typed UAV（4 槽 LRU 缓存）。
// 命中返回借用指针（归 inst 所有，调用方不得 Release）；无 UAV 标志或建视图失败返回 nullptr，
// 由调用方回退懒建 output_pq + CopyResource。odesc 为 finalize 已取到的 output_target desc。
// 2026-12-20（照上游 a619fe2）：增加负缓存（valid=true 且 uav 为空）—— 同一纹理不支持直写或
// 建视图失败时也记入槽，再次查询直接返回 nullptr，避免每帧重复判定 / 重复建视图。
static ID3D11UnorderedAccessView *resolve_direct_output_uav(NgxInstance &inst,
                                                            ID3D11Texture2D *output_target,
                                                            const D3D11_TEXTURE2D_DESC &odesc)
{
    if (output_target == nullptr || !g_device)
        return nullptr;
    for (DirectOutUav &entry : inst.direct_out_uavs)
    {
        if (entry.src.Get() == output_target)
        {
            if (entry.uav != nullptr)
            {
                entry.tick = ++inst.direct_out_tick;
                return entry.uav.Get();
            }
            if (entry.valid)
            {
                entry.tick = ++inst.direct_out_tick;
                return nullptr;
            }
        }
    }
    auto pick_slot = [&inst]() -> DirectOutUav *
    {
        DirectOutUav *slot = &inst.direct_out_uavs[0];
        for (DirectOutUav &candidate : inst.direct_out_uavs)
        {
            if (!candidate.src)
            {
                slot = &candidate;
                break;
            }
            if (candidate.tick < slot->tick)
                slot = &candidate;
        }
        return slot;
    };
    const bool can_direct = (odesc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0 &&
                            odesc.Width == inst.dw && odesc.Height == inst.dh &&
                            odesc.MipLevels == 1 && odesc.ArraySize == 1 &&
                            odesc.SampleDesc.Count == 1 && odesc.Format != DXGI_FORMAT_UNKNOWN;
    if (!can_direct)
    {
        if (!inst.direct_out_logged)
        {
            inst.direct_out_logged = true;
            log_ngx_error(L"ngx_core pq_direct_uav_output active=0 fmt=%u bind=0x%X",
                          static_cast<unsigned>(odesc.Format), static_cast<unsigned>(odesc.BindFlags));
        }
        // 2026-12-20（照上游 a619fe2）：负缓存写入放在一次性日志块外，确保所有不支持直写的纹理都记录。
        DirectOutUav *neg_slot = pick_slot();
        neg_slot->uav.Reset();
        neg_slot->src = output_target;
        neg_slot->valid = true;
        neg_slot->tick = ++inst.direct_out_tick;
        return nullptr;
    }
    DirectOutUav *slot = pick_slot();
    slot->src.Reset();
    slot->uav.Reset();
    slot->valid = false;
    slot->tick = 0;
    D3D11_UNORDERED_ACCESS_VIEW_DESC uav {};
    uav.Format = output_enc_format_for(odesc.Format);
    uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11UnorderedAccessView> view;
    if (FAILED(g_device->CreateUnorderedAccessView(output_target, &uav, view.GetAddressOf())) || !view)
    {
        if (!inst.direct_out_logged)
        {
            inst.direct_out_logged = true;
            log_ngx_error(L"ngx_core pq_direct_uav_output active=0 fmt=%u bind=0x%X create_failed=1",
                          static_cast<unsigned>(odesc.Format), static_cast<unsigned>(odesc.BindFlags));
        }
        // 2026-12-20（照上游 a619fe2）：负缓存写入放在一次性日志块外，记录建视图失败避免每帧重试。
        slot->uav.Reset();
        slot->src = output_target;
        slot->valid = true;
        slot->tick = ++inst.direct_out_tick;
        return nullptr;
    }
    slot->src = output_target;
    slot->uav = view;
    slot->valid = true;
    slot->tick = ++inst.direct_out_tick;
    if (!inst.direct_out_ok_logged)
    {
        inst.direct_out_ok_logged = true;
        log_ngx_error(L"ngx_core pq_direct_uav_output active=1 fmt=%u bind=0x%X",
                      static_cast<unsigned>(odesc.Format), static_cast<unsigned>(odesc.BindFlags));
    }
    return slot->uav.Get();
}

// 2026-12-20（优化 A）：无直写 UAV 时的 fail-open 回退 —— 按需懒建 output_pq 中间纹理 + typed UAV
// （纹理规格与改前 create_pool 急切创建块逐字段一致）；任一步失败成对回滚，绝不留下半初始化资源。
// 2026-12-20（本批新增）：纹理/UAV 创建失败后置 output_pq_fallback_failed 锁存（上游 a619fe2 无此锁存），后续帧直接返回 false，
// 避免每帧反复分配/销毁 ~33 MB 纹理；仅随池重置（release_pool_resources）或进程退出复位。
static bool ensure_output_pq_fallback(NgxInstance &inst)
{
    if (inst.output_pq && inst.output_pq_uav)
        return true;
    if (inst.output_pq_fallback_failed)
        return false;
    if (!g_device)
    {
        log_ngx_error_throttled<log_throttle_slot::Slot::PqEncodeFail>(
            L"ngx_core pq_encode_fail reason=fallback_dev");
        return false;
    }
    if (!inst.output_pq)
    {
        D3D11_TEXTURE2D_DESC td {};
        td.Width            = inst.dw;
        td.Height           = inst.dh;
        td.MipLevels        = 1;
        td.ArraySize        = 1;
        td.Format           = inst.output_fmt;
        td.SampleDesc.Count = 1;
        td.Usage            = D3D11_USAGE_DEFAULT;
        td.BindFlags        = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags   = 0;
        td.MiscFlags        = 0;
        const HRESULT hr = g_device->CreateTexture2D(&td, nullptr, inst.output_pq.GetAddressOf());
        if (FAILED(hr) || !inst.output_pq)
        {
            inst.output_pq.Reset();
            inst.output_pq_fallback_failed = true;
            log_ngx_error_throttled<log_throttle_slot::Slot::PqEncodeFail>(
                L"ngx_core pq_encode_fail reason=fallback_tex hr=0x%08X size=%ux%u",
                static_cast<unsigned>(hr), inst.dw, inst.dh);
            return false;
        }
    }
    if (!inst.output_pq_uav)
    {
        D3D11_UNORDERED_ACCESS_VIEW_DESC uav {};
        uav.Format = output_enc_format_for(inst.output_fmt);
        uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        const HRESULT hr = g_device->CreateUnorderedAccessView(inst.output_pq.Get(), &uav,
                                                               inst.output_pq_uav.GetAddressOf());
        if (FAILED(hr) || !inst.output_pq_uav)
        {
            // 2026-12-20（优化 A）：UAV 失败成对回滚，绝不留下半初始化的 output_pq。
            // 2026-12-20（本批新增）：同时锁存失败，避免每帧重建 33 MB 纹理。
            inst.output_pq_uav.Reset();
            inst.output_pq.Reset();
            inst.output_pq_fallback_failed = true;
            log_ngx_error_throttled<log_throttle_slot::Slot::PqEncodeFail>(
                L"ngx_core pq_encode_fail reason=fallback_uav hr=0x%08X",
                static_cast<unsigned>(hr));
            return false;
        }
    }
    return true;
}

// 2026-12-27（消除非 OptiScaler 场景的中帧 Q0<->Q1 拆分）：
// 仅在 dispatch_fused() 同步调用期间非空（T-19 扫描区间之外，不改 DispatchContext）。
static thread_local DispatchFusionArgs *t_active_fusion = nullptr;

// 2026-12-20（优化 A，照上游 962a11f）：输出后处理（ST.2084 PQ 编码 / Lanczos2 超采样下采样 / 二者合一）。
// 优先直写游戏 output_target 的 typed UAV（临时解绑 OM RTV/DSV 避冲突，OmBindGuard RAII 兜底恢复）；
// 无 UAV 标志或建视图失败时回退懒建 output_pq + CopyResource。任一分支失败均限频记日志并返 false，
// 绝不继续 CopyResource（直写分支失败时由 OmBindGuard 析构恢复 OM）。
static bool finalize_output_d11(ID3D11DeviceContext *ctx, ID3D11Texture2D *output_target,
                                const D3D11_TEXTURE2D_DESC &odesc, NgxInstance &inst)
{
    const bool use_pq = inst.pq_linear_active;
    const bool use_ds = inst.downsample_needed;
    if (ctx == nullptr || output_target == nullptr || !inst.output_srv)
    {
        log_ngx_error_throttled<log_throttle_slot::Slot::PqEncodeFail>(
            L"ngx_core pq_encode_fail reason=ptr ctx=%d out=%d srv=%d pq=%d ds=%d",
            ctx != nullptr ? 1 : 0, output_target != nullptr ? 1 : 0,
            inst.output_srv ? 1 : 0, use_pq ? 1 : 0, use_ds ? 1 : 0);
        return false;
    }
    if (odesc.Width != inst.dw || odesc.Height != inst.dh)
    {
        log_ngx_error_throttled<log_throttle_slot::Slot::PqEncodeFail>(
            L"ngx_core pq_encode_fail reason=size dst=%ux%u expected=%ux%u pq=%d ds=%d",
            odesc.Width, odesc.Height, inst.dw, inst.dh,
            use_pq ? 1 : 0, use_ds ? 1 : 0);
        return false;
    }
    ID3D11UnorderedAccessView *direct_uav = resolve_direct_output_uav(inst, output_target, odesc);
    OmBindGuard om_guard;
    if (direct_uav != nullptr)
        om_guard.save_and_unbind(ctx);
    ID3D11UnorderedAccessView *target_uav = direct_uav;
    if (target_uav == nullptr)
    {
        if (!ensure_output_pq_fallback(inst))
            return false;
        target_uav = inst.output_pq_uav.Get();
    }
    // 2026-12-27（D3D11 路径 HUDLess 双 UAV 融合，与 Ngx12Backend 同口径）：
    // 仅直接输出 UAV 路径且目标全匹配时启用；失配/失败回退原单 UAV 派发。
    ID3D11UnorderedAccessView *hudless_flip_uav = nullptr;
    if (direct_uav != nullptr && t_active_fusion != nullptr &&
        t_active_fusion->hudless_uav != nullptr &&
        t_active_fusion->hudless_dev == g_device.Get() &&
        t_active_fusion->hudless_epoch == inst.pool_epoch &&
        t_active_fusion->hudless_w == inst.dw &&
        t_active_fusion->hudless_h == inst.dh &&
        t_active_fusion->hudless_fmt != 0u &&
        t_active_fusion->hudless_fmt ==
            ngx_dlssg::hudless_typed_format(static_cast<std::uint32_t>(inst.output_fmt)))
    {
        hudless_flip_uav = t_active_fusion->hudless_uav;
    }
    // CS 派发失败时严禁继续 CopyResource（否则会把陈旧或未初始化的输出覆盖到游戏输出）。
    bool dispatched = false;
    bool hudless_fused = false;
    if (hudless_flip_uav != nullptr)
    {
        if (use_pq && use_ds)
            dispatched = ngxshaders::dispatch_downsample_pq_encode_cs(
                ctx, inst.output_srv.Get(), target_uav, inst.dw, inst.dh, hudless_flip_uav);
        else if (use_pq)
            dispatched = ngxshaders::dispatch_pq_encode_cs(
                ctx, inst.output_srv.Get(), target_uav, inst.dw, inst.dh, hudless_flip_uav);
        else if (use_ds)
            dispatched = ngxshaders::dispatch_downsample_cs(
                ctx, inst.output_srv.Get(), target_uav, inst.dw, inst.dh, hudless_flip_uav);
        hudless_fused = dispatched;
    }
    if (!dispatched)
    {
        if (use_pq && use_ds)
            dispatched = ngxshaders::dispatch_downsample_pq_encode_cs(
                ctx, inst.output_srv.Get(), target_uav, inst.dw, inst.dh);
        else if (use_pq)
            dispatched = ngxshaders::dispatch_pq_encode_cs(
                ctx, inst.output_srv.Get(), target_uav, inst.dw, inst.dh);
        else if (use_ds)
            dispatched = ngxshaders::dispatch_downsample_cs(
                ctx, inst.output_srv.Get(), target_uav, inst.dw, inst.dh);
    }
    if (!dispatched)
    {
        // 直写分支的 OM 恢复由 OmBindGuard 析构兜底；绝不 CopyResource。
        log_ngx_error_throttled<log_throttle_slot::Slot::PqEncodeFail>(
            L"ngx_core pq_encode_fail reason=dispatch size=%ux%u pq=%d ds=%d",
            inst.dw, inst.dh, use_pq ? 1 : 0, use_ds ? 1 : 0);
        return false;
    }
    if (hudless_fused && t_active_fusion != nullptr)
        t_active_fusion->hudless_written = true;
    if (direct_uav != nullptr)
    {
        om_guard.restore();
        return true;
    }
    ctx->CopyResource(output_target, inst.output_pq.Get());
    return true;
}

// 2026-12-25（DLSS SR 共享深度 1/4 JFA 前景布料深度补全）：置于 T-19 12 步扫描区间之外。
// 在同一 depth_src_srvs LRU 槽内懒创建只读 stencil SRV（每槽仅尝试一次），失败则静默跳过。
static ID3D11ShaderResourceView *ensure_depth_stencil_src_srv(ID3D11Texture2D *depth,
                                                              NgxInstance &inst)
{
    if (depth == nullptr || !g_device)
        return nullptr;
    for (SrcSrvSlot &slot : inst.depth_src_srvs)
    {
        if (slot.src.Get() == depth && slot.srv != nullptr)
        {
            if (slot.stencil_tried)
                return slot.stencil_srv.Get();
            slot.stencil_tried = true;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd {};
            sd.Format = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = 1;
            const HRESULT hr =
                g_device->CreateShaderResourceView(depth, &sd, slot.stencil_srv.GetAddressOf());
            if (FAILED(hr) || !slot.stencil_srv)
                slot.stencil_srv.Reset();
            return slot.stencil_srv.Get();
        }
    }
    return nullptr;
}

// 2026-12-25（DLSS SR 共享深度 1/4 JFA 前景布料深度补全）：置于 maybe_dequant_sr_mv 与
// T-19 12 步扫描区间之外。必须在运动矢量去量化之前执行，使去量化直接读取补全后的前景深度。
static void maybe_repair_sr_cloth_depth(ID3D11DeviceContext *ctx, const ffx::FrameInput &in,
                                        NgxInstance &inst)
{
    if (!g_cloth_depth_repair.load(std::memory_order_relaxed))
        return;
    // 2027-01-02（CO-LIVE-DSV-DEPTH-01）：实时场景 DSV 已包含真实前景深度，跳过 JFA 补全。
    if (in.live_dsv_depth_active)
        return;
    if (!(g_depth_scale > 0.0f) || !g_device || in.depth == nullptr ||
        !inst.depth_srv || !inst.depth_uav || !inst.motion_src_srv)
        return;
    if (inst.depth_src_w != inst.rw || inst.depth_src_h != inst.rh ||
        inst.motion_src_w != inst.rw || inst.motion_src_h != inst.rh)
        return;
    if (!ngx_dlssg::is_cloth_supported_depth_format(static_cast<std::uint32_t>(inst.depth_src_fmt)) ||
        !ngx_dlssg::is_cloth_supported_motion_format(static_cast<std::uint32_t>(inst.motion_src_fmt)))
        return;
    ID3D11ShaderResourceView *stencil_srv = ensure_depth_stencil_src_srv(in.depth, inst);
    if (stencil_srv == nullptr)
        return;
    ID3D11UnorderedAccessView *flip_depth_uav = nullptr;
    if (t_active_fusion != nullptr && t_active_fusion->did_flip &&
        t_active_fusion->flip_depth_uav != nullptr)
    {
        flip_depth_uav = t_active_fusion->flip_depth_uav;
    }
    bool wrote_flip = false;
    if (ngxshaders::dispatch_cloth_depth_repair_cs(
            ctx, g_device.Get(), inst.depth_srv.Get(), stencil_srv, inst.motion_src_srv,
            inst.depth_uav.Get(), inst.rw, inst.rh, flip_depth_uav, &wrote_flip, &log_ngx_error))
    {
        const bool did_flip = (t_active_fusion != nullptr && t_active_fusion->did_flip);
        const bool shared =
            ngx_dlssg::should_skip_dlssg_cloth_repair(true, did_flip, wrote_flip);
        if (t_active_fusion != nullptr)
            t_active_fusion->did_cloth_repair = shared;
        if (!inst.sr_cloth_repair_logged)
        {
            inst.sr_cloth_repair_logged = true;
            log_ngx_core(blog::Level::Info,
                         L"ngx_core sr_cloth_depth_repair_active w=%u h=%u flip_shared=%d",
                         inst.rw, inst.rh, shared ? 1 : 0);
        }
    }
}

// 2026-12-25（DLSS SR 静态世界 FP32 运动矢量去量化）：置于 T-19 12 步扫描区间之外。
// 仅在非升格 10-bit MV、depth_scale==1 且相机有效运动时原地去量化共享 inst.motion；
// 若条件不满足则清空相机历史，避免模式切换时沿用旧位姿。
static void maybe_dequant_sr_mv(ID3D11DeviceContext *ctx, const ffx::FrameInput &in,
                                NgxInstance &inst)
{
    if (g_sr_mv_dequant.load(std::memory_order_relaxed) &&
        ngx_dlssg::is_cloth_supported_motion_format(static_cast<std::uint32_t>(inst.motion_src_fmt)) &&
        !mv_precision::is_upgraded_motion_format(static_cast<std::uint32_t>(inst.motion_src_fmt)) &&
        std::fabs(g_depth_scale - 1.0f) < 1e-6f &&
        inst.depth_srv && inst.motion_uav && inst.motion_src_srv != nullptr && g_device &&
        inst.depth_src_w == inst.rw && inst.depth_src_h == inst.rh &&
        inst.motion_src_w == inst.rw && inst.motion_src_h == inst.rh)
    {
        ngx_dlssg::CameraPoseInput cam_in {};
        cam_in.valid = in.camera_pose.valid;
        cam_in.orthographic = in.camera_pose.orthographic;
        cam_in.camera_id = in.camera_pose.camera_id;
        std::memcpy(cam_in.w2c, in.camera_pose.w2c, sizeof(cam_in.w2c));
        cam_in.fov_v_rad = in.camera_pose.fov_v_rad;
        cam_in.aspect = in.camera_pose.aspect;
        cam_in.near_z = in.camera_pose.near_z;
        cam_in.far_z = in.camera_pose.far_z;
        float clip_to_prev[16] {};
        if (inst.cam_tracker.step(cam_in, inst.rw, inst.rh, inst.key,
                                  in.reset || inst.first, clip_to_prev) &&
            ngxshaders::dispatch_dequant_upscale_mv_cs(
                ctx, g_device.Get(), inst.depth_srv.Get(), inst.motion_src_srv,
                inst.motion_uav.Get(), clip_to_prev, inst.rw, inst.rh, &log_ngx_error))
        {
            if (!inst.sr_mv_dequant_logged)
            {
                inst.sr_mv_dequant_logged = true;
                log_ngx_core(blog::Level::Info,
                             L"ngx_core sr_mv_dequant_active w=%u h=%u", inst.rw, inst.rh);
            }
        }
    }
    else
    {
        inst.cam_tracker.reset();
    }
}

// 2026-12-20（优化 B，照上游 962a11f）：depth + motion (+ reactive?) + 可选 PQ 解码合并派发。
// 返回 true 表示本帧颜色已由合并 PQ 变体解码进 inst.color（调用方跳过独立 decode_pq_color_d11）。
// ★ 定义位置必须在 dispatch_step_passthrough 之前（T-19 扫描区间之外）：内部有 log_ngx_error，
//   落进 12 个步骤函数区间会让 T-19 g 腿的 log_ngx_error( 计数 14→15 变红。
// ★ 局部名用 decoded_in_merged；代码里不得再出现与该局部名组合相同的独立 if 判断（A-6-M19 要求对应字面量全文件唯一）。
static bool dispatch_depth_motion_and_opt_pq(ID3D11DeviceContext *ctx, const ffx::FrameInput &in,
                                             const D3D11_TEXTURE2D_DESC &cdesc, NgxInstance &inst,
                                             bool use_reactive, bool *out_wrote_reactive = nullptr)
{
    if (out_wrote_reactive != nullptr)
        *out_wrote_reactive = false;
    bool wrote_reactive = false;
    // 2026-12-29（§41）：关→开热切边沿清失败锁存，允许重新尝试一次懒建；稳态开启仍锁存防重试风暴。
    if (use_reactive && !inst.last_reactive_requested)
        inst.reactive_fallback_failed = false;
    inst.last_reactive_requested = use_reactive;

    const bool same_dm = inst.depth_src_w != 0 && inst.depth_src_w == inst.motion_src_w &&
                         inst.depth_src_h == inst.motion_src_h;
    const bool flip_fusion =
        t_active_fusion != nullptr &&
        t_active_fusion->flip_depth_uav != nullptr &&
        t_active_fusion->flip_mv_uav != nullptr &&
        t_active_fusion->flip_dev == g_device.Get() &&
        t_active_fusion->flip_epoch == inst.pool_epoch &&
        t_active_fusion->flip_w == inst.rw &&
        t_active_fusion->flip_h == inst.rh;
    bool decoded_in_merged = false;

    // 2026-12-20（优化 B）：合并 PQ 变体命中判据 —— PQ 链激活、非零拷贝输入、color UAV / cb 就绪、
    //   合并 PQ 变体可用（独立于基础合并 CS，与上游同口径）、depth/motion 同尺寸，
    //   且 color 尺寸满足 decode_pq_color_d11 的尺寸闸门并与 depth/motion 同尺寸。
    if (inst.pq_linear_active && !inst.zc_in_ok && inst.color_uav && inst.cb &&
        same_dm && ngxshaders::merged_pq_available() &&
        in.color != nullptr && cdesc.Width >= inst.rw && cdesc.Height >= inst.rh &&
        ensure_color_src_srv(in.color, cdesc, inst))
    {
        const bool same_color = inst.color_src_srv != nullptr &&
                                inst.color_src_w != 0 && inst.color_src_h != 0 &&
                                inst.color_src_w == inst.depth_src_w &&
                                inst.color_src_h == inst.depth_src_h;
        if (same_color)
        {
            // 2026-12-20：2-UAV 合并 PQ 变体不写 reactive，无需确保 reactive 资源；仅 3-UAV 变体按需懒建。
            const bool merged_pq_writes_reactive = !ngxshaders::merged_pq_is_2uav();
            const bool reactive_ok_pq =
                !merged_pq_writes_reactive || ensure_reactive_resource(g_device.Get(), inst);
            if (reactive_ok_pq)
            {
                bool flip_dispatched = false;
                if (flip_fusion)
                {
                    flip_dispatched = ngxshaders::dispatch_merged_pq_cs(
                        ctx, inst.depth_src_srv, inst.motion_src_srv,
                        inst.color_src_srv, inst.cb.Get(),
                        inst.depth_uav.Get(), inst.motion_uav.Get(),
                        inst.reactive_uav.Get(), inst.color_uav.Get(),
                        inst.rw, inst.rh,
                        t_active_fusion->flip_depth_uav, t_active_fusion->flip_mv_uav);
                }
                bool merged_dispatched = flip_dispatched;
                if (!flip_dispatched)
                {
                    merged_dispatched = ngxshaders::dispatch_merged_pq_cs(
                        ctx, inst.depth_src_srv, inst.motion_src_srv,
                        inst.color_src_srv, inst.cb.Get(),
                        inst.depth_uav.Get(), inst.motion_uav.Get(),
                        inst.reactive_uav.Get(), inst.color_uav.Get(),
                        inst.rw, inst.rh);
                }
                if (merged_dispatched)
                {
                    decoded_in_merged = true;
                    wrote_reactive = merged_pq_writes_reactive && inst.reactive && inst.reactive_uav;
                    if (flip_dispatched)
                        t_active_fusion->did_flip = true;
                    const int pq_variant = merged_pq_writes_reactive ? 3 : 2;
                    if (inst.merged_pq_logged_variant != pq_variant)
                    {
                        inst.merged_pq_logged_variant = pq_variant;
                        log_ngx_error(L"ngx_core pq_merged_input active=1 variant=%d", pq_variant);
                    }
                }
            }
        }
    }

    if (decoded_in_merged)
    {
        maybe_repair_sr_cloth_depth(ctx, in, inst);
        maybe_dequant_sr_mv(ctx, in, inst);
        if (out_wrote_reactive != nullptr)
            *out_wrote_reactive = wrote_reactive;
        return true;
    }

    // 未命中或派发失败：回退原 dispatch_merged_cs / 独立 depth + motion 派发。
    bool merged_ok = false;
    if (ngxshaders::merged_available() && inst.cb && same_dm)
    {
        // 2026-12-20：仅当选中写 reactive 的合并变体时确保 reactive 资源就绪；2-UAV 变体不读不写 inst.reactive。
        // 若此处懒建失败，reactive_uav 为空：D3D11 对未绑定 UAV 的写入直接丢弃，depth/motion 仍正常输出，
        // 且 wrote_reactive=false 使本帧 BiasCurrentColorMask 显式写 nullptr。
        const bool merged_writes_reactive = !ngxshaders::merged_is_2uav();
        if (merged_writes_reactive)
            (void)ensure_reactive_resource(g_device.Get(), inst);
        bool flip_dispatched = false;
        if (flip_fusion)
        {
            flip_dispatched = ngxshaders::dispatch_merged_cs(
                ctx, inst.depth_src_srv, inst.motion_src_srv,
                inst.cb.Get(), inst.depth_uav.Get(), inst.motion_uav.Get(),
                inst.reactive_uav.Get(), inst.rw, inst.rh,
                t_active_fusion->flip_depth_uav, t_active_fusion->flip_mv_uav);
        }
        if (flip_dispatched)
        {
            t_active_fusion->did_flip = true;
            merged_ok = true;
        }
        else
        {
            merged_ok = ngxshaders::dispatch_merged_cs(
                ctx, inst.depth_src_srv, inst.motion_src_srv,
                inst.cb.Get(), inst.depth_uav.Get(), inst.motion_uav.Get(),
                inst.reactive_uav.Get(), inst.rw, inst.rh);
        }
        if (merged_ok)
            wrote_reactive = merged_writes_reactive && inst.reactive && inst.reactive_uav;
    }
    if (!merged_ok && inst.cb && inst.motion_cb)
    {
        ngxshaders::dispatch_depth_cs(ctx, inst.depth_src_srv, inst.cb.Get(),
                                      inst.depth_uav.Get(), inst.rw, inst.rh);
        ngxshaders::upload_motion_cb(ctx, inst.motion_cb.Get(), inst.motion_cb_uploaded_flip, 1.0f);
        // 2026-12-20：1-UAV motion 变体不读写 inst.reactive；回退到 2-UAV 时按需懒建。
        const bool motion_writes_reactive = !ngxshaders::motion_is_1uav();
        if (motion_writes_reactive)
            (void)ensure_reactive_resource(g_device.Get(), inst);
        ngxshaders::dispatch_motion_cs(ctx, inst.motion_src_srv, inst.motion_cb.Get(),
                                       inst.motion_uav.Get(), inst.reactive_uav.Get(),
                                       inst.rw, inst.rh);
        wrote_reactive = motion_writes_reactive && inst.reactive && inst.reactive_uav;
    }
    maybe_repair_sr_cloth_depth(ctx, in, inst);
    maybe_dequant_sr_mv(ctx, in, inst);
    if (out_wrote_reactive != nullptr)
        *out_wrote_reactive = wrote_reactive;
    return false;
}

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
// ============================================================================
// §4.2 第 18/19/20 行的诊断抽检（**只在诊断构建里编译**；发布构建一个符号都不进产物）
// ★ 为什么整块包在 #if 里：第 18/20 行要 Map 一张 DEFAULT 纹理读回 —— Release 下
//   一次 Map 会 stall 整条 GPU 队列（SDS §4.2 第 20 行原文「Release 下 Map 会 stall」）。
//   第 19 行的 5 次 Get 回读每实例只做一次、代价可忽略，但为「发布构建不新增诊断符号」
//   这条纪律（§6）也一并包住。
// ============================================================================

// 2026-12-06：按格式求单像素字节数 —— 写死 4 字节会让 RGBA16F（8 B/像素）只查前 4 字节，
//   纯蓝或仅 B/A 非零的像素被误判成全黑（首帧 all_black 会置不可逆的 g_release_all）；
//   而对 R8 这类 1 B 格式，多读的 3 字节是行内 padding，内容未定义。
//   未知格式回落 4：保持改动前行为，不引入新语义。
static std::size_t pixel_bytes_for(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_UINT:  case DXGI_FORMAT_R8_SINT:
        return 1;
    case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_UINT:  case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_FLOAT:  case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:   case DXGI_FORMAT_R16_SNORM:
        return 2;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:  case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
        return 8;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        return 16;
    default:
        return 4;   // R10G10B10A2 / R8G8B8A8 / B8G8R8A8 / R11G11B10 / R16G16 / R32 等
    }
}

// 采样一个像素，判定它是否"四字节全零"。
// 路径：1×1 CopySubresourceRegion → Map。★ **不做整张 staging 拷贝**：
//   SDS §4.2 第 18/20 行的原文就是"Map … 1×1 … 三点"，整张力度的拷贝在 4K 输出上
//   是 33 MB/次的带宽，诊断构建也不该付这个代价。
// 返回 false = **采样本身失败**（已打 error 行）。调用方必须把"读不回来"与"全黑"
//   区分开，否则一次 Map 失败就会被误判成 NGX 输出全黑并触发 g_release_all。
static bool sample_1x1_zero(ID3D11DeviceContext *ctx, ID3D11Texture2D *src,
                            UINT x, UINT y, bool &is_zero)
{
    is_zero = false;
    if (ctx == nullptr || src == nullptr)
        return false;

    D3D11_TEXTURE2D_DESC sd {};
    src->GetDesc(&sd);
    if (sd.Width == 0 || sd.Height == 0)
        return false;

    ComPtr<ID3D11Texture2D> staging;
    D3D11_TEXTURE2D_DESC st {};
    st.Width            = 1;
    st.Height           = 1;
    st.MipLevels        = 1;
    st.ArraySize        = 1;
    st.Format           = sd.Format;          // 必须同格式；TYPELESS→TYPELESS 合法
    st.SampleDesc.Count = 1;
    st.Usage            = D3D11_USAGE_STAGING;
    st.BindFlags        = 0;
    st.CPUAccessFlags   = D3D11_CPU_ACCESS_READ;
    st.MiscFlags        = 0;
    if (FAILED(g_device->CreateTexture2D(&st, nullptr, staging.GetAddressOf())) || !staging)
    {
        // 非致命重复性错误（诊断路径每 600 帧抽检一次，同一失败会反复出现）⇒ 按槽独立限频。
        // ★ 调用方必须能区分「采样失败」与「全黑」，所以这行**不能**改成不打（见本函数头注释）。
        log_ngx_error_throttled<log_throttle_slot::Slot::SampleStagingFail>(
            L"ngx_out sample staging fail fmt=%d", static_cast<int>(sd.Format));
        return false;
    }

    if (x >= sd.Width)  x = sd.Width - 1;     // 越界保护（右下角坐标由调用方按尺寸算）
    if (y >= sd.Height) y = sd.Height - 1;
    const D3D11_BOX box { x, y, 0, x + 1u, y + 1u, 1 };
    ctx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, src, 0, &box);

    D3D11_MAPPED_SUBRESOURCE ms {};
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &ms)) || ms.pData == nullptr)
    {
        // 非致命重复性错误 ⇒ 按槽独立限频。
        log_ngx_error_throttled<log_throttle_slot::Slot::SampleMapFail>(
            L"ngx_out sample map fail x=%u y=%u", x, y);
        return false;
    }
    const std::uint8_t *px = static_cast<const std::uint8_t *>(ms.pData);
    // ★ 上界必须同时受「单像素字节数」与 RowPitch 约束：写死 4 会让 RGBA16F 漏检 B/A，
    //   而对 R8 这类 1 B 格式多读的字节是行内 padding（内容未定义）。
    const std::size_t want = pixel_bytes_for(sd.Format);
    const std::size_t n = (ms.RowPitch < want) ? static_cast<std::size_t>(ms.RowPitch) : want;
    bool zero = true;
    for (std::size_t i = 0; i < n; ++i)
    {
        if (px[i] != 0)
        {
            zero = false;
            break;
        }
    }
    is_zero = zero;
    ctx->Unmap(staging.Get(), 0);
    return true;
}

// 第 19 行：Set() 返回 void（nvsdk_ngx_params.h:55-62，物理上无法检测），
// 所以只能 Get 回读抽检五个可回读项。任一不等（含 Get 本身失败）⇒ 说明 Set 被静默丢弃，
// 正是 FbCameraNear 教训在 NGX 参数袋上的形态：那些名字在 NGX 参数表里不存在，
// Set 时被静默丢弃（不是拼写错误 —— 名字看起来完全合理，但 NGX 未定义它）
// ⇒ 打 set_mismatch 并置 g_release_all。
static void diag_check_create_params(const NgxInstance &inst)
{
    // 2026-11-24（T3c / S11 同帧闭合）：守卫一旦置位，参数袋的所有 Get 都会被短路成失败。
    //   若不在这里早退，下面的回读会走进 mismatch() —— 打出 set_mismatch 并置 g_release_all，
    //   把「守卫短路」**错误归因**成「厂商参数对不上」。回读在短路下无意义。
    // ★ 本函数只做诊断，早退不改变任何控制流语义：调用方 dispatch 紧接着就返回 false。
    if (ngxguard::ngx_guard_tripped())
        return;

    auto mismatch = [](const char *name)
    {
        log_ngx_error(L"ngx_core set_mismatch name=%hs", name);
        g_release_all.store(true, std::memory_order_relaxed);
    };

    // 2026-11-24（T2b）：5 处回读改走 SEH 守卫，共用一个出参（SDS §2.4）。
    // 2026-12-03（§29 第 2 件）：5 处 Get 改走 typed 表项（get_typed<kParamXxx>）——
    //   名字与 kind 都只来自 NgxParamGuard.h 的 28 条表项，不再手写宏名、也不再手选 get_u32/get_i32
    //   重载；w/h/ow/oh 的表项 kind 是 u32、pq 的是 i32，由表项决定选哪个重载。
    //   调用序列与参数一字不变（get_typed 只是编译期转发到同一个 get_u32/get_i32）。
    // ★ 判据与返回行为**一字不动**：原先是「Get 失败 || 值不等」两条件同处一个 if 的短路，
    //   这里只是把 Get 提到 if 之前取回 rc，条件表达式与短路顺序保持原样。
    //   为什么不写成一个 if 里调包装：每次包装入口都会先清零 gr，两处调用挤进同一条语句时
    //   前一次的 trip 证据会被后一次抹掉（与 T2a 在 query_dlss_optimal_range 的做法同因）。
    NgxGuardResult gr {};
    unsigned int w = 0, h = 0, ow = 0, oh = 0;
    int pq = -1;
    const NVSDK_NGX_Result w_rc = ngxguard::get_typed<ngxguard::kParamWidth>(g_params, &w, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_Width, gr);
    if (w_rc != NVSDK_NGX_Result_Success ||
        w != inst.rw)            { mismatch("Width");  return; }
    const NVSDK_NGX_Result h_rc = ngxguard::get_typed<ngxguard::kParamHeight>(g_params, &h, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_Height, gr);
    if (h_rc != NVSDK_NGX_Result_Success ||
        h != inst.rh)            { mismatch("Height"); return; }
    const NVSDK_NGX_Result ow_rc = ngxguard::get_typed<ngxguard::kParamOutWidth>(g_params, &ow, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_OutWidth, gr);
    if (ow_rc != NVSDK_NGX_Result_Success ||
        ow != inst.uw)           { mismatch("OutWidth");  return; }
    const NVSDK_NGX_Result oh_rc = ngxguard::get_typed<ngxguard::kParamOutHeight>(g_params, &oh, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_OutHeight, gr);
    if (oh_rc != NVSDK_NGX_Result_Success ||
        oh != inst.uh)           { mismatch("OutHeight"); return; }
    // PerfQualityValue 是 CreateFeature 时写进去的，值来自 resolve_create_quality
    // （NGX 区间查询 → 回退 quality_from_ratio → 再经 perf_quality_for_create 兜底）。
    // ★★ 期望值必须**同样走这条链**，否则误报 set_mismatch。
    //   本次改动（2026-11-13）把这一行从"直接算比例表"改成调同一个函数 —— 这正是
    //   这是硬要求：两个调用点必须同源。
    // ★ 下面传 log_decision=false：本函数在统计口径上不是"决策点" —— 决策已在 create_feature
    //   里打过一条 pq_select。本函数传 log_decision=false，故不会重复打 pq= 行；否则日志里
    //   会出现两条 pq= 行，验收时无法判断哪条对应 CreateFeature。区间查询本身有缓存 ⇒ 这里
    //   不走查询、只取缓存。
    // pq 的表项 kParamPerfQualityValue 的 kind 是 i32 ⇒ get_typed 在编译期选到 get_i32 重载。
    //   ★ 必须与 create_feature 里写的是同一个表项（值类型同为 int）：
    //   两边若指向不同槽，回读就拿不到 Set 进去的那一格，会比出**假** mismatch（SDS §2.2b 末段）。
    const NVSDK_NGX_Result pq_rc = ngxguard::get_typed<ngxguard::kParamPerfQualityValue>(g_params, &pq, &gr);
    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_PerfQualityValue, gr);
    if (pq_rc != NVSDK_NGX_Result_Success ||
        pq != resolve_create_quality(inst.rw, inst.rh, inst.uw, inst.uh, false))
    {
        mismatch("PerfQualityValue");
        return;
    }
}

// 第 20 行：首帧 Evaluate 全黑检测。**每个进程只做一次**（g_diag_first_eval_done）。
static bool g_diag_first_eval_done = false;
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS

// ============================================================================
// shutdown_all()：整体关停（SDS §3.9A.1 只给了签名，函数体按 §3.7 第 2 步 /
// §3.9.7「共同纪律」逐条落地）
//
// ★★ **必须定义在 dispatch() 之前**：dispatch 第 2 步与第 11 步（设备丢失）都调它，
//    定义在后即 C3861（本项目 C3861 已烧过两次，见 SDS §3.9A.1 的长注）。
//
// 「该清什么 / 该留什么」是本函数唯一的规格来源，逐条对齐 §3.7 第 2 步与 §3.9.7：
//   清：feature / 全部实例资源 / key_valid / feature_create_failed / 两个 shader 对象 /
//       g_shaders_ready / g_shader_object_failed / g_device / g_cached_ctx / g_params / g_inited / g_available
//   留：g_shader_compile_failed（进程级锁存，§3.5.4）
//       g_release_all（0→1 不可逆的全局放手信号，§4.3）
//       g_logged_config（配置快照只打一次，§3.10.2）
//       十个函数指针（指向已加载 DLL 的导出，DLL 与进程同寿，§6-13）
//
// ★ 幂等：未初始化时调用安全；连调多次安全（全部动作要么判空、要么是幂等的 Reset）。
// ★ 不调 NVSDK_NGX_D3D11_Shutdown（§6-13 明确不做）；不调 DestroyParameters（§3.9.5：
//   g_params 由 NGX 内部分配，v1 不释放，由进程回收）。
// ============================================================================
void shutdown_all()
{
    // ---- 1-2. 释放 feature + 全部实例资源与随对象消失的锁存（与 destroy_instance 共用唯一实现）----
    destroy_instance_with_reason(L"shutdown_all");

    // ---- 3. 清 shader 对象（设备级；内部保留进程级编译失败锁存）----
    ngxshaders::on_device_lost();

    // ---- 4. 清设备与参数 ----
    // ★ 不调 DestroyParameters：g_params 是 NGX 内部分配的，v1 不释放（§3.9.5）。
    //
    // 2026-11-13：独立查询对象**要释放**，且必须在这里（设备级关停）释放。
    //   为什么这里释放、而 g_params 不释放：两者来源相同（都是 GetCapabilityParameters），
    //   但 g_params 的"不释放"是既有契约（§3.9.5，本次不改它）；查询对象是本次改动
    //   **新多要来的一份**，按 SDK 文档（nvsdk_ngx.h:398-401）应由调用方 DestroyParameters。
    //   漏了它就是每次设备重建泄漏一个参数表。
    // ★★ 顺序：先释放查询对象、再清 g_query_params/g_params —— release_query_params 内部
    //   只读自己的指针，不读 g_params，所以先清哪个都不影响；但必须在**同一段**里，
    //   否则下一次 ensure_init 重建 g_params 后，缓存里还留着上一个设备的区间。
    // ★ 区间缓存必须一起清：换设备 = 换驱动/换 DLSS 运行时，旧区间不再可信。
    // ⚠️ 残余风险（诚实标注，未实机验证）：这里调 DestroyParameters 与 §3.9.5「v1 不释放
    //   g_params、交给进程回收」的既有纪律**不一致** —— 理由是「这份是我们多要的、按 SDK
    //   文档该由调用方释放」，但**没有实测过**外部 provider（OptiScaler）的
    //   NVSDK_NGX_D3D11_DestroyParameters 在设备刚丢失的时刻是否安全。
    //   若实机在 dev_removed 之后出现崩溃，第一嫌疑就是这一行：届时把它删掉即可
    //   （代价只是每次设备重建泄漏一个参数表，设备重建在本项目里是低频事件）。
    release_query_params();
    g_pq_range_cache = OptimalRangeCache {};
    // 2026-11-28：诊断用的 GPU 计时 query 也归设备所有 —— 必须随设备一起释放，否则换设备/
    //   设备丢失后旧 query 留在全局，下一次 dispatch 会拿旧设备的 query 去新设备上 Begin
    //   （未定义行为）。位置：g_device.Reset() **之前**（query 是由这个设备创建的）。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    ngxdiag::copy_gpu_on_device_lost();
#endif
    // 2026-12-26：D3D11 上采样耗时 query 同样归设备所有，须在 g_device.Reset() 前释放。
    reset_upscale_ts_11();
    // 2026-12-20：设备关停/切换时同步清空 ctx 缓存，避免下次 dispatch 持有旧设备归属。
    g_cached_ctx.Reset();
    g_device.Reset();
    g_params = nullptr;
    // ★★ 陷阱 3（T-5 任务书）：**漏清 g_inited ⇒ 下次 dispatch 以为已初始化、直接拿空表 ⇒ 崩溃**。
    //    与 g_device / g_params / 实例表必须一起清，一个都不能少。
    g_inited    = false;
    g_available = false;

    // ---- 以下**故意不清**（每一条都有明文依据，改任何一条都是设计变更）----
    //   g_release_all          —— 0→1 不可逆的全局放手信号（§4.3「转换：只能 0→1，不可逆」）
    //   g_logged_config        —— 配置快照只打一次（§3.10.2）
    //   g_init_retry_after_us  —— 失败退避窗口（§3.4.1）；shutdown_all 不是"初始化失败"，
    //                             清它会让 init 失败后的 5 秒退避在换设备时被绕过。
    //   NgxProviderProbe 内的十个函数指针与绑定元数据 —— 指向已加载 DLL，从不卸载（§6-13）
}

} // namespace

// ============================================================================
// 配置 setter（SDS §3.13：全部幂等，**只存值、不打日志**）
// 理由：这些函数由 load_config() 调用，此时 blog::init() 尚未执行，任何 LOG_* 都会被丢弃
// （Dx11FsrBridge.cpp:140-143 注释自证）⇒ 非法值只记位，等 ensure_init 输出。
// ============================================================================
void set_application_id(unsigned long long id)
{
    if (id == 0)
    {
        // appId=0 ⇒ available=0、CreateFeature 必失败（独立探针实测）⇒ 强制 1337 并记位
        g_app_id = 1337;
        g_config_warn |= kWarnAppIdZero;
        return;
    }
    g_app_id = id;
}

void set_feature_dirs(const std::vector<std::wstring> &d)
{
    g_feature_dirs = d;   // 解析/探测在 ensure_init 的第 0 步（resolve_feature_dirs）
}

void set_hdr_mode(int mode, const wchar_t *raw, bool invalid)
{
    // 2026-12-01（NgxHdr 两态化）：合法域 {0,1}；auto / 空 / 无法识别由解析层映射成 0 + invalid。
    //   raw 必须在这里拷贝 —— load_config 的局部串在本函数返回后就析构了。
    g_hdr_mode = (mode == 1) ? 1 : 0;
    g_hdr_raw = (raw != nullptr) ? raw : L"";
    if (invalid)
        g_config_warn |= kWarnHdrModeInvalid;
    else
        g_config_warn &= ~static_cast<unsigned>(kWarnHdrModeInvalid);
}

void set_swapchain_hdr(bool hdr)
{
    // m4：跨线程写（hooked_set_color_space1 在游戏线程）⇒ 使用 release store 与读侧 acquire 配对。
    // ★★ MINOR-1（T-8 收尾）：**一次 store 写入完整三态**（1 = 已知且 SDR，2 = 已知且 HDR）。
    //   旧写法是「先 store 值、再 store known=true」并声称先值后 known 就安全 ——
    //   **该论断是错的**：两个独立的 relaxed store 之间**不构成任何顺序约束**，
    //   编译器/CPU 完全可以让 known 先对读方可见，读方于是看到「已知 + 旧值」
    //   ⇒ HDR 会话被短暂判成 SDR。打包成一个 atomic 后，读方一次 load 只能看到
    //   某一个完整的旧三态或新三态，**不存在中间态**。
    g_swapchain_hdr_state.store(hdr ? 2u : 1u, std::memory_order_release);
}

// T-8 M4-b（路径 A）：swapchain 后缓冲格式。由 install_swapchain_hooks() 在第一次
// 装 hook 时主动调用 —— 不依赖 SetColorSpace1 是否被调用过。
// ★ 为什么这是"能力级"而非"状态级"信号：DXGI 没有 GetColorSpace，读不回当前 color space；
//   BufferDesc.Format 只说明"后缓冲是什么格式"。
//   2026-12-01（NgxHdr 两态化）：四级判据已删，本函数的写入**只写不读** —— 保留它是因为
//   is_hdr10_color_space() 仍要读这个值判断「G10 色空间 + FP16 后缓冲」；
//   不得以"没人读 HDR 判据"为由删除（契约 §1.2/§1.3）。
// ★ DXGI_FORMAT_UNKNOWN(0) = 未知，is_hdr10_color_space 会跳过它。
void set_swapchain_format(DXGI_FORMAT f)
{
    g_swapchain_format.store(static_cast<unsigned>(f), std::memory_order_relaxed);
}

// 读回后缓冲格式，供 Dx11FsrBridge 的 is_hdr10_color_space 判断
// 「G10 色空间 + FP16 后缓冲」这一组合。单独 G10 不足以判 HDR
// （ACM + SDR 显示器也用 G10），详见 Dx11FsrBridge.cpp 该函数的注释。
DXGI_FORMAT swapchain_format()
{
    return static_cast<DXGI_FORMAT>(g_swapchain_format.load(std::memory_order_relaxed));
}

void set_render_preset(int v)
{
    // §3.13：不在 (0 或 5..15) → 回退 0 并记位。0 的语义是"跟随 NGX"。
    if (v == 0 || (v >= 5 && v <= 15))
    {
        g_render_preset.store(v, std::memory_order_release);
        return;
    }
    g_render_preset.store(0, std::memory_order_release);
    g_config_warn |= kWarnPresetInvalid;
}

void set_frame_time_delta(bool on)
{
    g_dt_enabled = on;
}

void set_use_reactive_mask(bool on)
{
    g_use_reactive.store(on, std::memory_order_release);
}

void set_cloth_depth_repair(bool on)
{
    g_cloth_depth_repair.store(on, std::memory_order_release);
}

void set_sr_mv_dequant(bool on)
{
    g_sr_mv_dequant.store(on, std::memory_order_release);
}

void set_upscale_timing_enabled(bool enabled) noexcept
{
    g_upscale_timing_enabled.store(enabled, std::memory_order_relaxed);
}

void get_upscale_time_ms(float &latest_ms, float &avg_ms) noexcept
{
    latest_ms = g_upscale_latest_ms.load(std::memory_order_relaxed);
    avg_ms = g_upscale_avg_ms.load(std::memory_order_relaxed);
}

void set_depth_scale(float scale)
{
    // §3.13 的纪律：非法值回退并记录，不静默。0 / 负 / NaN 都无物理意义。
    // 上限 64：原神 reverse-z 值域约 [0, 0.03]，32 已足够映满 [0,1]，留一档余量。
    //
    // ★ 为什么这里**只记位、不打日志**：本函数由 load_config() 调用，而 blog::init() 在其**之后**
    //   执行（见本文件上方配置 setter 段的理由）。此时 BridgeLogger 的 g_active 仍为 false，
    //   enabled() 返回 false，write() 直接把整条记录丢弃 —— 在这里调 log_ngx_error，
    //   得到的是一条**永远打不出来**的告警，而不是一次失败（正是此前那条
    //   "ngx_depth_scale_invalid" 的实际处境）。
    // ★ 告警实际从哪里出来：ensure_init 的配置快照尾行
    //   "ngx_core config_warn bits=depth_scale_invalid"，由 log_config_snapshot 经
    //   warn_to_string(g_config_warn) 拼出；那一行在 blog::init() 之后才产生，是真正可见的。
    if (!(scale > 0.0f) || scale > 64.0f)
    {
        scale = 1.0f;
        g_config_warn |= kWarnDepthScaleInvalid;
    }
    g_depth_scale = scale;
}
void set_log_level(int lv)
{
    if (lv < 0 || lv > 3)
        lv = 1;   // §3.13：越界回退 1
    g_log_level = lv;
}

void set_passthrough(bool on)
{
    g_passthrough = on;
}

// NgxRefuseUnsupported（#11 阶段 B，默认 false / ini 里 0）。只存值：判定全在 NgxFeatureGate.h
//   （纯函数），本函数不做任何「顺手校验」——例如「不是真 NGX 就提前关掉」会造出第二套口径，
//   而 proxy 是 ensure_init 第 5b 步**当场算出来**的观测值，在读取 ini 的那一刻还不存在。
void set_refuse_unsupported(bool on)
{
    g_refuse_unsupported = on;
}

// 2026-11-10（B154）：NgxProvider 三态。越界（含 load_config 送来的 -1）静默回 auto，
// 但**记位** —— provider 拼错（ngx / NVIDIA / 外部 / 空值）会让人以为"已经切到外部实现"。
// 2026-12-01（NgxHdr 两态化）：Hdr 侧此后也记位（hdr_mode_invalid），两条的处理已一致；
// 差别只在回退目标：provider 回 auto，NgxHdr 回 0（强制 SDR）。
void set_provider_mode(int mode)
{
    const auto raw = static_cast<std::int32_t>(mode);
    const ngx_provider_pick::Mode clamped = ngx_provider_pick::clamp_mode(raw);
    g_provider_mode = clamped;
    if (raw != static_cast<std::int32_t>(clamped))
        g_config_warn |= kWarnProviderInvalid;
}

// NgxCrossKeyReuse（默认 true）。只存值，非法值不在此处纠正（int -> bool 已在读取点折叠）。
void set_cross_key_reuse(bool on)
{
    g_cross_key_reuse.store(on, std::memory_order_relaxed);
}

// NgxZeroCopy（默认 false / ini 里 0）。只存值：判据在 zc_evaluate 里一次算清，
//   本函数不做任何"顺手校验"（例如"后端不是 ngx 就提前关掉"）—— 那样会造出第二套口径，
//   而判据读的是解析后的后端（ffx::backend()），ini 原文在那里不可见也不该可见。
void set_zero_copy(bool on)
{
    g_zero_copy.store(on, std::memory_order_relaxed);
}

// ============================================================================
// 查询
// ============================================================================
// T-1 审核 MINOR-2：SDS §3.2 的语义是"已成功初始化 **且** 当前可用 **且** 没有全局放手"。
bool active()
{
    return g_inited && g_available && !g_release_all.load(std::memory_order_relaxed);
}

bool passthrough()
{
    return g_passthrough;
}

// 返回下游消费者（ensure_instance）读到的**同一个值**，避免"门控按 ini 判、消费者按全局判"的两套口径。
bool cross_key_reuse()
{
    return g_cross_key_reuse.load(std::memory_order_relaxed);
}

// NgxZeroCopy 的请求值（ini）。判据（zc_evaluate）与三条取证行都读这一个函数 ——
//   不在任何地方直接读 g_zero_copy，避免"有的地方按 ini 判、有的地方按全局判"的两套口径。
bool zero_copy_requested()
{
    return g_zero_copy.load(std::memory_order_relaxed);
}

void set_pq_chain(bool on)
{
    g_pq_chain.store(on, std::memory_order_relaxed);
}

bool pq_chain_requested()
{
    return g_pq_chain.load(std::memory_order_relaxed);
}

// 2026-12-20：OmBindGuard 已上移至 finalize_output_d11 之前（直写分支同样需要 OM 保护）。
// ============================================================================
// 每帧（唯一入口）
// ============================================================================
// §3.7 的十二步（第 0 步 + 11 步）全部在此落地。**顺序写死，不得调整**（§3.7.1 三条硬约束）。
//
// ★★ 三条最容易写错、且都**不报编译错**的地方（每条都是本项目真实烧过时间的坑）：
//   ① 第 3 步成功路径**不能**提前 Reset c.dev —— 第 4 步 ensure_instance 使用 c.dev_ptr（命中 g_cached_ctx
//      时指向 g_device，未命中时指向 c.dev.Get()）；未命中路径的显式早释点在 dispatch_step_instance 末尾
//      c.dev.Reset()。
//   ② 第 7-9 步（写资源**内容**）必须早于第 10 步（把资源**绑定**进参数袋）——
//      顺序颠倒的形态是「静止正常、一动就糊」，零错误码（§3.7.1 约束 2 / 陷阱 1）。
//   ③ DispatchContext::dev 为 ComPtr<ID3D11Device>（RAII 托管；未命中 g_cached_ctx 时第 1 步通过
//      ReleaseAndGetAddressOf 直接接管 GetDevice 的唯一引用计数，不触发二次 AddRef；命中时跳过 GetDevice；
//      所有早退 Stop 路径由析构自动释放）。
enum class StepResult { Proceed, Stop };

// dispatch 的跨步状态。★ in 是引用成员（结构体因此不可赋值，只就地构造一次）；
//   dev 由 ComPtr RAII 托管并在第 4 步末尾显式 c.dev.Reset() 早释（命中缓存时为空、Reset 为空操作）；
//   dev_ptr 为非拥有设备指针（命中 g_cached_ctx 时指向 g_device，未命中时指向 c.dev），inst 指向进程级唯一实例。
// 2026-12-29（§41）：RAII 恢复 t_frame_use_reactive；不声明拷贝/移动构造以保持 DispatchContext 的 aggregate 属性。
struct FrameReactiveScope
{
    std::int8_t prev = t_frame_use_reactive;
    ~FrameReactiveScope() noexcept
    {
        t_frame_use_reactive = prev;
    }
};

struct DispatchContext
{
    const ffx::FrameInput &in;
    ID3D11DeviceContext *ctx;
    std::uint64_t instance_key;
    ComPtr<ID3D11Device> dev;
    ID3D11Device *dev_ptr = nullptr;   // 非拥有设备指针：命中 g_cached_ctx 时指向 g_device，未命中时指向 c.dev
    std::uint64_t frame_count = 0;
    D3D11_TEXTURE2D_DESC cdesc {};
    D3D11_TEXTURE2D_DESC odesc {};
    NgxInstance *inst = nullptr;
    std::int64_t in_copy_us = -1;   // 第 7 步写（仅诊断构型），第 10 步读
    bool gate_win8_jitter = false;   // 第 7 步求值，第 7 步（诊断）与第 10 步共用
    bool frame_use_reactive = false;
    bool frame_reactive_written = false;
    FrameReactiveScope reactive_scope {};
};

using DispatchStepFn = StepResult (*)(DispatchContext &c);

static StepResult dispatch_step_passthrough(DispatchContext &c)
{
    // ---- 第 0 步（§3.7）：passthrough 时不建池、不编 CS、不 CopyResource，成本必须是 0 ----
    // 位置硬约束：必须在 ensure_init 之前、且不持任何锁；这一行由 dispatch 入口自己打
    // （ensure_init 不在 passthrough 路径上）。
    if (g_passthrough)
    {
        // 2026-11-09（PR #12 审查次要项 1 复核）：**按档位分流**，兼顾两条互相拉扯的要求。
        //
        // 原报告意见：「passthrough 每帧写一条 Level::Error；log_ngx_core 只有级别闸门，
        //   没有计数闸门，诊断模式下会刷屏」。
        // 当时的判断是不加闸门，理由是 SDS 判据 14 要求这一行与 ngx_in **同帧对应**。
        // 复核后改为两者共存 —— 判据 14 是**验收时**的需求，不是常态：
        //   · g_log_level <= 2（error / info，即**验收与常规档位**）：**不限频**。
        //     判据 14 的取证（grep -c 计数、与 ngx_in 同帧对应）在这一档成立。
        //   · g_log_level == 3（debug，**诊断档位**）：前 8 条全打 + 之后每 256 条一条。
        //     ★ 为什么保留"前 8 条全打"而不是纯 %256：纯 %256 会让**全新一次运行的首条
        //       永不出现**（count=1 时 1%256≠0），而那正是判据 14 的 grep 对象
        //       ⇒ 在 debug 档跑验收会得到假阴性。前 8 条全打 + 计数从 1 起 ⇒
        //       「本次运行的首条」（n=1）一定在 <=8 内，不被本闸门吞掉；
        //       （注意这只管本闸门；blog::write 的 enabled() 仍可能按分类覆盖丢行。）
        //       阈值口径与本文件既有的 log_gate_fail8_every256（<=8 或 %256==0）一致。
        //   · g_log_level <= 0（全关）：log_ngx_core 自己第一行就 return，本处不必再判。
        // 成本：一次自增 + 一次比较，均在**已经要打日志**的分支内，无格式化、无字符串拼接。
        const std::uint64_t pt_count = ++g_ngx_passthrough_count;
        if (g_log_level < 3 || pt_count <= 8u || (pt_count % 256u) == 0u)
            log_ngx_core(blog::Level::Error, L"ngx_core passthrough=1 backend=ngx");
        return StepResult::Stop;
    }
    return StepResult::Proceed;
}

static StepResult dispatch_step_prologue(DispatchContext &c)
{
    ID3D11DeviceContext *ctx = c.ctx;
    const ffx::FrameInput &in = c.in;
    // ---- 第 1 步：取设备（GetDevice 返回 void，失败时仍是 nullptr）----
    if (ctx == nullptr)
        return StepResult::Stop;   // 防御：调用方保证非空；不改变正常路径行为

    // ★ 输入判空与尺寸判零前移到此处（而非第 4 步）：第 4 步一进来就 in.color->GetDesc()，
    //   空指针解引用在注入型 DLL 里是**游戏进程崩溃**，不是 fail-open。
    //   T-6 的分流点还会再判一遍（§3.3.2 复刻 native 的两道判空），这里判是自保，不是重复。
    //   B-1：四个尺寸任一为 0 ⇒ CopyResource / CreateTexture2D 都不接受。
    if (in.color == nullptr || in.output_target == nullptr)
        return StepResult::Stop;
    if (in.render_w == 0 || in.render_h == 0 || in.display_w == 0 || in.display_h == 0)
        return StepResult::Stop;

    if (g_cached_ctx.Get() == ctx && g_device)
    {
        // 2026-12-20：同一 ctx 永久绑定同一 device；命中强引用缓存时跳过每帧 GetDevice/AddRef/Release。
        c.dev_ptr = g_device.Get();
    }
    else
    {
        // 2026-12-06（M-3）：ReleaseAndGetAddressOf 直接接管 GetDevice 返回的唯一引用计数（不触发二次 AddRef）。
        ctx->GetDevice(c.dev.ReleaseAndGetAddressOf());
        if (!c.dev)
            return StepResult::Stop;
        c.dev_ptr = c.dev.Get();
        // ---- 第 2 步：设备变化 ⇒ 整体关停（多设备 / 设备重建，§3.9.7 / D14.0-b2）----
        // ★ 必须在 ensure_init **之前**：设备换了，旧 NGX 绑定的是旧设备，不清就是 UB。
        //   g_device / g_cached_ctx / g_params / 实例表 / g_inited 必须一起清（shutdown_all 的契约）。
        if (c.dev.Get() != g_device.Get())
            shutdown_all();
    }

    // 帧计数（§3.10.1 三条逐帧日志的闸门输入）。放在第 1 步之后：passthrough / 判空失败的
    // 调用不构成"一帧"，不能挤占前 8 帧的全量日志额度。
    c.frame_count = ++g_ngx_frame_count;
    // 2026-12-29（§41）：采集单帧一致的 reactive 开关快照，确保本帧选型/建池/派发/绑定同源。
    c.frame_use_reactive = g_use_reactive.load(std::memory_order_acquire);
    t_frame_use_reactive = c.frame_use_reactive ? 1 : 0;
    return StepResult::Proceed;
}

static StepResult dispatch_step_release_gate(DispatchContext &c)
{
    const std::uint64_t instance_key = c.instance_key;
    // ---- 第 2b 步：全局放手 **或** 参数袋不可用 ⇒ 本帧什么都不做（S-84 / 计划 D14.4 第 1b 步）----
    // ★ 判据是 should_release_all()，它在 2026-11-24（T3b / 决策：粘滞位独立、不置 g_release_all）由「只有全局放手」
    //   扩展为「全局放手 **或** NGX 守卫粘滞位已置位（参数袋不可用）」。两种情形对**本帧**的
    //   含义相同：不要再让 NGX 接管，放行原生上采样。
    //   ★ 注意这不是「唯一的早退判据」—— 第 3 步的 ensure_init 失败、第 4 步的建实例失败
    //   同样 return false；本条只是**全局性**的那一个（不看本帧输入，看进程级状态）。
    // ★★ 2026-12-06（M-3）：c.dev 由 ComPtr RAII 托管，未命中路径返回 StepResult::Stop 退出 dispatch() 时自动 Release（命中路径 c.dev 为空）。
    // ★ 位置：第 2 步之后（设备更换仍需先清理）、ensure_init 与建实例之前（成本为 0）。
    if (should_release_all())
    {
        // 2026-11-30：放手后归还一次。两个源（g_release_all 与参数袋粘滞位）与
        //   全部 9 个置位点都汇到这一步 ⇒ 这里是唯一的归还点。
        // ★ 一次性闸门：脱手后每帧都会走到这里，没有它就是每帧重复 Reset 一遍 ComPtr。
        if (!g_let_go_released)
        {
            // 2026-12-01（#29）：归还动作此前没有独立日志行 —— 上面的 release_all 行只证明
            //   「放手条件成立」，不证明「归还真的执行」。had_* 是归还**之前**的快照：
            //   destroy_instance() 幂等、空实例调用也是 no-op，不记快照就无法区分「对着真实
            //   资源调了一次」与「对着一个空实例空转」。
            const int had_feature = (g_inst.feature != nullptr) ? 1 : 0;
            const int had_pool    = g_inst.key_valid ? 1 : 0;
            g_let_go_released = true;
            destroy_instance();
            log_ngx_error(L"ngx_core let_go destroy_called=1 inst=0x%llX had_feature=%d had_pool=%d",
                          static_cast<unsigned long long>(instance_key), had_feature, had_pool);
        }
        return StepResult::Stop;
    }
    return StepResult::Proceed;
}

static StepResult dispatch_step_init(DispatchContext &c)
{
    // ---- 第 3 步：ensure_init（幂等；首次成功才 AddRef）----
    // ★ 2026-12-06（M-3）：失败路径返回 Stop 时由 DispatchContext 析构（ComPtr RAII）自动 Release；
    //   成功路径的显式早释在第 4 步末尾 c.dev.Reset()（见 ①）。
    // 2026-12-20：使用 c.dev_ptr（命中 g_cached_ctx 时指向 g_device，未命中时指向 c.dev.Get()）；
    //   仅当 ensure_init 成功且尚未命中缓存时写入 g_cached_ctx（首次 / 设备重建触发一次 AddRef）。
    if (!ensure_init(c.dev_ptr))
        return StepResult::Stop;
    if (g_cached_ctx.Get() != c.ctx && g_device.Get() == c.dev_ptr)
        g_cached_ctx = c.ctx;
    return StepResult::Proceed;
}

static StepResult dispatch_step_instance(DispatchContext &c)
{
    const ffx::FrameInput &in = c.in;
    const std::uint64_t instance_key = c.instance_key;
    // ---- 第 4 步：单实例取/建（形参显式传入，§3.12.2 骨架）----
    // 先读出实际格式：create_pool 要用，且必须先于 ensure_instance（它是形参）。
    D3D11_TEXTURE2D_DESC cdesc {}, odesc {};
    lookup_tex_desc(g_inst.color_desc_cache, g_inst.color_desc_tick, in.color, cdesc);
    lookup_tex_desc(g_inst.output_desc_cache, g_inst.output_desc_tick, in.output_target, odesc);
    c.cdesc = cdesc;
    c.odesc = odesc;
    const bool inst_ok = ensure_instance(instance_key, c.dev_ptr, in.render_w, in.render_h,
                                         in.display_w, in.display_h,
                                         cdesc.Format, odesc.Format);
    // ★★ 2026-12-06（M-3）：未命中路径下 dev 已用完，在此主动 Reset 提前归还引用；
    //    命中缓存的路径 c.dev 为空，Reset 为空操作；早退路径由 ComPtr RAII 析构兜底。
    c.dev.Reset();
    c.inst = &g_inst;
    if (!inst_ok)
        return StepResult::Stop;
    NgxInstance &inst = g_inst;   // 全局唯一实例：无 map、无 LRU、无驱逐（v8 / S-90）
    return StepResult::Proceed;
}

static StepResult dispatch_step_pool(DispatchContext &c)
{
    const ffx::FrameInput &in = c.in;
    const std::uint64_t instance_key = c.instance_key;
    NgxInstance &inst = *c.inst;
    const D3D11_TEXTURE2D_DESC &cdesc = c.cdesc;
    const D3D11_TEXTURE2D_DESC &odesc = c.odesc;
    // ---- 第 5 步：尺寸/格式六元组变化 **或 CreateFlags 输入变化** ⇒ 重建资源池 + feature（§3.12.3）----
    // ★★ T-8 M4-a（T-8 审核 MAJOR）：判据里**必须**含 CreateFlags 的可变输入（见 flags_input_bits）。
    //   缺陷原状：Create_Flags 只在 create_feature 时写进 g_params，EvaluateFeature 不重算；
    //   而重建判据只有尺寸/格式六元组 ⇒ 若 SetColorSpace1 钩子在首个 CreateFeature 之后才被调用，
    //   IsHDR 就**永久**是错的（直到尺寸/格式变化或换设备），且日志看不出来。
    //
    // ★ 为什么"值变化才重建"是安全的（不会每帧重建）：
    //   feature_flags_bits 只在 create_feature 成功后写入，判据是"当前位图 != 已记录的位图"。
    //   位图不变 ⇒ 条件恒假 ⇒ 零开销一次整数比较；位图变了 ⇒ 只重建**一次**，
    //   重建后记录被更新成当前值，下一帧条件又变假。
    //
    // ★ 与 S-81 的取舍（明确写出，因为这是本步最容易踩雷的地方）：
    //   S-81 的契约是"尺寸/格式变化**不清 feature_create_failed、不重试**"。本条**不破坏**它：
    //     ① 本 if 块里**没有**任何对 feature_create_failed 的写；
    //     ② CreateFlags 输入变化属于**新的输入变化**（HDR 状态本来就会在运行期改变，
    //        例如玩家切 HDR / 游戏调 SetColorSpace1），与"同一份输入重试"不是同一件事；
    //     ③ 且 flags_changed 自身就带 !feature_create_failed 门（见下方三前提），
    //        锁存为真时 HDR 变化**不会**触发重建；尺寸/格式变化照旧走本 if 的其余项。
    //   ⇒ HDR/DepthInverted 变化会且只会触发**一次**资源池 + feature 重建，不会形成重试风暴。
    //
    // ★ 一条已知的边界（记录，不在本轮修）：本 if 块同时承担"重建资源池"。
    //   若 HDR 在**同一尺寸**下反复翻转，会连带重建最多 5 张纹理（默认关 reactive 时 4 张，约几十 MB 的分配）。
    //   实际上 HDR 由注册表在启动时决定、运行期极少切换（见 hooked_set_color_space1 的注释），
    //   因此按"简单优先"处理；若将来出现运行期频繁切换，应把池重建与 feature 重建拆成两个判据。
    // ★★ 三条硬纪律（照 SDS §3.7 第 5 步 v17 修订版）：
    //   ① **禁止**自己写 ComPtr::Reset()：create_pool 自持「先清后建」契约，从任意已建池
    //      状态重入都安全。在这里再清一遍会让资源清理出现两个维护点，下次加字段必漏改一处。
    //   ② 建池失败要 inst.key_valid = false 回滚 —— 六元组已被本步写回，下一帧判据相等
    //      ⇒ 本步不会再进，池保持空 ⇒ 必须让下一帧经 ensure_instance 重建。
    //   ③ **不写** inst.feature_create_failed = false（S-81：尺寸/格式变化不清锁、不重试）。
    // ★ flags_changed：三个前提缺一不可。
    //   ① !inst.feature_create_failed —— S-81 的锁存优先：已经判定"这份输入的 feature 建不起来"
    //      就不再重建（否则 0xBAD0000B 会每帧重建一次池 + 每帧阻塞，正是 S-81 要防的）。
    //   ② inst.feature_flags_valid —— 还没建过 feature 时没有可比对的基准；
    //      若在这里恒为 true，则首帧就进重建分支，白建一次池。
    //   ③ 位图不等 —— 值没变 ⇒ 一次整数比较就短路，零开销、不重建。
    //   ★ 用 flags_input_bits()（纯计算、不打日志）而不是 build_create_flags()：
    //     后者会打一条 Error 级日志，放在这里就是每帧一条（日志洪水 + 每帧格式化开销）。
    const bool want_pq = want_pq_linear_chain(g_device.Get(), cdesc.Format, odesc.Format);
    // S-81 门控：feature 创建已失败锁存时不再因 PQ 切换反复重建资源池。
    const bool pq_changed = !inst.feature_create_failed && (want_pq != inst.pq_linear_active);
    const bool flags_changed = !inst.feature_create_failed &&
                               inst.feature_flags_valid &&
                               (flags_input_bits(want_pq) != inst.feature_flags_bits);
    // 2026-12-25（OSD DLSS 预设热切换）：复用唯一 feature 重建闸门（遵循 S-81 与 T-19 约束）。
    const bool preset_changed = !inst.feature_create_failed &&
                                inst.feature_flags_valid &&
                                (inst.created_render_preset != g_render_preset.load(std::memory_order_acquire));
    if (in.render_w != inst.rw || in.render_h != inst.rh ||
        in.display_w != inst.dw || in.display_h != inst.dh ||
        cdesc.Format != inst.color_fmt || odesc.Format != inst.output_fmt ||
        flags_changed || pq_changed || preset_changed)
    {
        // 2026-11-17：异常码改局部量并消费（见 §3.4.0 的「异常码去哪了」）。不进失败计数。
        release_feature_guarded(inst.feature, L"key_changed");

        // ★ 建池之前必须先把新尺寸与新格式写回 inst：create_pool 直接读 inst.color_fmt /
        //   inst.output_fmt，漏写会拿 DXGI_FORMAT_UNKNOWN 去 CreateTexture2D ⇒
        //   E_INVALIDARG ⇒ 每次建池都失败、NGX 永远不出图，而日志只有一行 pool tex fail。
        inst.rw = in.render_w;  inst.rh = in.render_h;
        inst.dw = in.display_w; inst.dh = in.display_h;
        inst.color_fmt  = cdesc.Format;    // 游戏实际格式（本机实测 R10G10B10A2_TYPELESS = 23）
        inst.output_fmt = odesc.Format;

        if (!create_pool(g_device.Get(), inst, inst.rw, inst.rh, inst.dw, inst.dh, instance_key))
        {
            inst.key_valid = false;        // 见 ②：让下一帧经 ensure_instance 重建
            return StepResult::Stop;                  // 建池失败：本帧放弃（create_pool 已自行清干净）
        }
        inst.first = true;                 // 尺寸变化 ⇒ 历史失效 ⇒ 下一帧 Reset
    }
    return StepResult::Proceed;
}

static StepResult dispatch_step_zerocopy(DispatchContext &c)
{
    ID3D11DeviceContext *ctx = c.ctx;
    const ffx::FrameInput &in = c.in;
    const std::uint64_t instance_key = c.instance_key;
    const std::uint64_t frame_count = c.frame_count;
    NgxInstance &inst = *c.inst;
    const D3D11_TEXTURE2D_DESC &cdesc = c.cdesc;
    const D3D11_TEXTURE2D_DESC &odesc = c.odesc;
    // ---- 第 5b 步：NgxZeroCopy 判据（每帧一次；结果写进实例，四个使用点只读）----
    // ★ 为什么放在第 5 步**之后**：第 5 步可能重建资源池并改写 inst.rw/rh/dw/dh/color_fmt/
    //   output_fmt，而判据的第 ⑨ ⑩ 条正是拿这几个字段做比较 —— 只有放在这里才用到本帧的
    //   最终值。它仍在第 6 步（两条 CS）与第 7 步（输入拷贝）之前 ⇒ 本帧的拷贝与 set_tex
    //   都能读到同一份决策。
    // ★ 为什么不是第 4 步：第 4 步只取到 cdesc/odesc（本函数**复用**这两个 desc，不新增
    //   GetDesc），而实例尺寸/格式在第 5 步还可能变；判据只要落在"取 desc 之后、用 desc 之前"
    //   这个区间即可。
    // ★ create_pool 的重入会经 release_pool_resources 清掉 zc 观测状态（R-6）⇒ 判据必须在其后。
    // 2026-12-19：PQ 线性链生效时必须经由 FP16 编解码纹理，禁止直喂游戏 R10G10B10A2。
    // 2026-12-20：调用 zc_evaluate 前先短路：PQ 线性链避免每帧白做 GetDevice / OMGetRenderTargets(8) / GetResource
    //   探测后再整块覆写；未请求零拷贝则省去 zc_evaluate 内部的配置读取（旧路径本就不做 D3D 探测）。
    if (inst.pq_linear_active)
    {
        inst.zc_in_ok      = false;
        inst.zc_out_ok     = false;
        inst.zc_reason_in  = L"pq_chain";
        inst.zc_reason_out = L"pq_chain";
    }
    else if (!zero_copy_requested())
    {
        inst.zc_in_ok      = false;
        inst.zc_out_ok     = false;
        inst.zc_reason_in  = L"off";
        inst.zc_reason_out = inst.downsample_needed ? L"downsample" : L"off";
    }
    else
    {
        zc_evaluate(in, ctx, cdesc, odesc, inst);
        if (inst.downsample_needed)
        {
            inst.zc_out_ok     = false;
            inst.zc_reason_out = L"downsample";
        }
    }

    // ---- NgxZeroCopy 的三条**一次性**取证行 ----
    // 为什么是三条而不是一条：首帧判据常常落在加载画面里（纹理还没到最终形状）⇒ 只打首帧
    //   的话，E2 会把"首帧不成立"读成"这局从不成立"。故拆成：
    //     ① 首帧判据结果（含 reason / fmt / 尺寸 / misc，不论成立与否）；
    //     ② used_in 首次为 1；③ used_out 首次为 1。
    // ★ 三个闸门各自独立（计划审核细则 5）：共用一个 static + 一次 exchange 会把 ②③ 的
    //   配额一起烧掉。等级 Error ⇒ 默认 NgxLogLevel=1 可见（E2 就在默认档位下取证）。
    if (zero_copy_requested())
    {
        if (!g_zc_logged_judge.load(std::memory_order_relaxed) &&
            !g_zc_logged_judge.exchange(true, std::memory_order_relaxed))
        {
            log_ngx_error(L"ngx_zero_copy used_in=%d used_out=%d reason_in=%s reason_out=%s "
                          L"color_fmt=%d out_fmt=%d color_misc=0x%X out_misc=0x%X "
                          L"rw=%u rh=%u dw=%u dh=%u frame=%llu",
                          inst.zc_in_ok ? 1 : 0, inst.zc_out_ok ? 1 : 0,
                          inst.zc_reason_in, inst.zc_reason_out,
                          static_cast<int>(cdesc.Format), static_cast<int>(odesc.Format),
                          static_cast<unsigned>(cdesc.MiscFlags),
                          static_cast<unsigned>(odesc.MiscFlags),
                          inst.rw, inst.rh, inst.dw, inst.dh,
                          static_cast<unsigned long long>(frame_count));
        }
        if (inst.zc_in_ok && !g_zc_logged_in.load(std::memory_order_relaxed) &&
            !g_zc_logged_in.exchange(true, std::memory_order_relaxed))
        {
            log_ngx_error(L"ngx_zero_copy used_in_first frame=%llu color_fmt=%d color_misc=0x%X "
                          L"rw=%u rh=%u inst=0x%llX",
                          static_cast<unsigned long long>(frame_count),
                          static_cast<int>(cdesc.Format), static_cast<unsigned>(cdesc.MiscFlags),
                          inst.rw, inst.rh, static_cast<unsigned long long>(instance_key));
        }
        if (inst.zc_out_ok && !g_zc_logged_out.load(std::memory_order_relaxed) &&
            !g_zc_logged_out.exchange(true, std::memory_order_relaxed))
        {
            log_ngx_error(L"ngx_zero_copy used_out_first frame=%llu out_fmt=%d out_misc=0x%X "
                          L"dw=%u dh=%u inst=0x%llX",
                          static_cast<unsigned long long>(frame_count),
                          static_cast<int>(odesc.Format), static_cast<unsigned>(odesc.MiscFlags),
                          inst.dw, inst.dh, static_cast<unsigned long long>(instance_key));
        }
    }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    // 2026-11-28（NgxZeroCopy）：可选取证 —— 输出纹理是否已被游戏绑成 UAV（只记录、不处置，
    //   理由见 diag_zc_probe_output_uav 的头注）。只在键=1 且未粘滞关闭时进入 ⇒ 键=0 时保持零
    //   新增 D3D 调用；粘滞关闭后本进程已不再尝试零拷贝，再探也只会浪费取回开销。
    if (zero_copy_requested() && !g_zero_copy_disabled.load(std::memory_order_relaxed))
        ngxdiag::diag_zc_probe_output_uav(ctx, in.output_target, instance_key);
#endif
    return StepResult::Proceed;
}

static StepResult dispatch_step_feature(DispatchContext &c)
{
    ID3D11DeviceContext *ctx = c.ctx;
    const ffx::FrameInput &in = c.in;
    NgxInstance &inst = *c.inst;
    const D3D11_TEXTURE2D_DESC &cdesc = c.cdesc;
    // ---- 第 5 步之后：feature 的建与不建 ----
    // 永久不重试（§3.9.7 / S-81）：CreateFeature 失败的根因（PathListInfo 配错）不会自愈，
    // 相同输入重试只会每帧阻塞 + 每帧重复日志。锁存只在对象销毁时随对象消失。
    //
    // ⚠️ 2026-11-13（§5）起不再"永久"：**输入 key 变化允许重试一次**。S-81 的原始理由
    //   仍然成立，所以放宽被限制成三重窄门（任何一条不满足都回到"不重试"）：
    //     ① 失败必须是**白名单 rc**（0xBAD00010）—— 由 create_feature 决定是否记录 key，
    //        并在此用 feature_fail_key_valid 体现；其余 rc 早已置 g_release_all、
    //        在更早的 gate 就返回了，根本到不了这里；
    //     ② 当前 key 必须与失败时记录的 key **不同**（逐字段整数比较，10 个字段，见
    //        same_feature_input_key）；相同 ⇒ 原样 return false，行为与改前一致；
    //     ③ 距离上次失败必须 >= kFeatureCreateRetryMinMs。
    //   ★★ 2026-11-13（独立审查第 4 条）：③ 的**理由已订正**（原文方向写反，保留在下方）。
    //     已推翻的旧说法：「②保证输入变了才重试，但输入可以每帧都变（例如尺寸在
    //       1920x1080 / 1919x1080 间抖动、或 HDR 探测反复翻转）」—— **不成立**：
    //       构成 key 的 10 个字段全是低频、事件驱动的量（尺寸随玩家改设置、格式随后缓冲
    //       切换、flags/HDR 由 ini 与 swapchain 探测决定），没有一个随帧变化。
    //       "尺寸逐帧抖动"在本 key 上压根不会发生 ⇒ 无间隔保护也不会退化成每帧重试。
    //     真实理由：**DLSS CreateFeature 在失败时会阻塞**（见 kFeatureCreateRetryMinMs 常量注释"每帧阻塞"的记录，
    //       也正是 S-81 当初定"永久不重试"的直接动因）。参数性失败虽可自愈，但自愈之前
    //       每一次尝试都要付这笔阻塞代价 ⇒ 需要给"连续失败"一个频率上限。
    //       ③ 的职责就是那个上限：最坏情况下每 2 秒最多阻塞一次。
    //     ★ 2000 是**保守猜测值，未实机标定**（诚实标注）：它只保证自愈不会被拖慢到
    //       玩家可感知（用户改设置的间隔必然 >> 2 秒，见事故日志 00:18:02 -> 00:18:30），
    //       以及"最坏阻塞频率 <= 1 次/2 秒"。实机若测得阻塞很轻可下调、很重应上调；
    //       两种调整都不影响"用户改回安全精度后能自愈"这一验收判据。
    //     ★ 是否保留 2000 的结论：**保留** —— 只要失败会阻塞，就需要频率上限，
    //       而这正是本常量唯一的职责（与"输入会不会抖动"无关）。
    //
    // ★ 热路径开销（AGENTS.md §二.5）：这些比较**只在 feature_create_failed 为真时**才做
    //   ——此时本次 dispatch 本来就要 return false，计算成本被吞掉；成功路径上是**一次
    //   bool 判断**，与改前完全相同（改前那一行也是 if (inst.feature_create_failed)）。
    // ★ 重试簿记：只在下面的 feature_create_failed 分支里置 is_retry=true。
    //   放在 if 之外是因为"重试结果"要在**建完之后**才打（成功行与失败行共用 prev_rc）。
    bool         is_retry     = false;
    unsigned int retry_prev_rc = 0;
    if (inst.feature_create_failed)
    {
        // ★ 第 1-5 步已核对**无昂贵操作**（静态分析结论，未实机测帧数）：
        //   第 1 步 GetDevice（COM，AddRef + 随后的 Release）；第 2 步设备指针比较；
        //   第 2b 步一次 atomic load；第 3 步 ensure_init —— g_inited 为真时**首行短路**
        //   （ensure_init() 首行短路，只有首次调用会走注册表/LoadLibrary）；第 4 步两次 GetDesc + 一次
        //   ensure_instance（key 未变时**首行短路**）；第 5 步六元组比较 + 一次
        //   flags_input_bits（1 次 atomic load）。⇒ **create_pool 在 key 未变时不会被调用**，
        //   没有每帧重复分配。真正会被重跑的是第 5 步的建池判据与下面的 key 比较，都是常数级。
        //   ⚠️ 诚实标注：以上为**读代码得出的结论**，未在实机测帧数（无游戏进程条件）。
        CreateFeatureInputKey now_key;
        if (inst.feature_fail_key_valid)
            now_key = make_feature_input_key(inst, cdesc.Format);
        // ★ 只在 key 确实变化且过了最小间隔时才重试；否则与改前**逐字相同**地放弃。
        // 组合判据已搬进纯层（ngx_decide::should_retry_create）。★ 下面「各一次」只指两处**函数调用**：
        //   same_feature_input_key 与 GetTickCount64 在 key_valid 为真时各调用一次、位置不变（原两句
        //   && 的短路口径逐次相同）；**不**指 inst.feature_fail_* 字段的读取次数（feature_fail_key_valid
        //   由 2 次变 4 次等属普通标量读：有默认初始化、同线程、无原子无副作用，2026-11-30 审核
        //   INFO-2 已裁决接受）。now_ms 的 0 只是占位 —— key_valid 为假时纯层在减法之前就返回 false。
        const bool key_equal = inst.feature_fail_key_valid &&
                               ngx_param_map::same_feature_input_key(now_key, inst.feature_fail_key);
        const std::uint64_t now_ms = inst.feature_fail_key_valid ? GetTickCount64() : 0;
        // 2026-12-04（37a）：这条闸门在 feature 创建失败**锁存期内每帧**都会被走到；它为假有三类
        //   原因（未记录 key / key 未变 / 间隔不足 2000ms），此前一律静默 return —— 日志里只会缺掉
        //   本帧的 `ngx_core eval ok=` 行，分不出"还在等间隔"与"key 没变、永远不会再重试"。判据与返回值不变。
        if (!ngx_decide::should_retry_create(inst.feature_fail_key_valid, key_equal, now_ms,
                                             inst.feature_fail_tick))
        {
            log_ngx_error_throttled<log_throttle_slot::Slot::FeatureRetryGate>(
                L"ngx_core create_feature retry_gate key_valid=%d key_equal=%d since_ms=%llu prev_rc=0x%X",
                inst.feature_fail_key_valid ? 1 : 0, key_equal ? 1 : 0,
                static_cast<unsigned long long>(now_ms >= inst.feature_fail_tick
                                                    ? now_ms - inst.feature_fail_tick
                                                    : 0),
                inst.feature_fail_rc);
            return StepResult::Stop;
        }
        // ---- 到这里：白名单 rc 失败 + 输入 key 变化 + 间隔足够 ⇒ 清锁重试一次 ----
        // ★ 为什么三个字段要一起清：任何一项残留都会让下一帧重新进入本分支
        //   （key_valid 残留 ⇒ key_equal 恒真 ⇒ 永远不重试；tick 残留 ⇒ 间隔判据错）。
        // ★ 2026-11-13（独立审查第 5 条）：补 cfmt=/ofmt= —— key 新增了这两个字段，
        //   日志不同步就会出现"判据用了格式、验收时看不见格式"的取证缺口。
        log_ngx_error(L"ngx_core create_feature key_retry rw=%u rh=%u dw=%u dh=%u pq=%d preset=%d "
                      L"flags=0x%X hdr=%d cfmt=%d ofmt=%d prev_rc=0x%X",
                      now_key.render_w, now_key.render_h, now_key.display_w, now_key.display_h,
                      now_key.perf_quality, now_key.render_preset, now_key.create_flags,
                      now_key.is_hdr ? 1 : 0, now_key.color_fmt, now_key.output_fmt,
                      inst.feature_fail_rc);
        is_retry      = true;
        retry_prev_rc = inst.feature_fail_rc;
        inst.feature_create_failed = false;
        inst.feature_fail_key_valid = false;
        inst.feature_fail_key       = CreateFeatureInputKey {};
        inst.feature_fail_rc        = 0;
        inst.feature_fail_tick      = 0;
        // ★ 清锁后**不 return**：直接落进下面的 if (!inst.feature) 建 feature，
        //   复用同一条创建路径（含诊断回读）。重试成功后必须继续走第 6-11 步，
        //   在这里 return 会让本帧白丢一次派发 —— 那是把修复写成"自愈了但仍不出图"。
    }
    if (!inst.feature)
    {
        // ★ 2026-11-13（独立审查第二轮 · 建议 6）：本次真实的 rc 由 create_feature 交出。
        //   缺陷原状：下面曾读 `inst.feature_fail_rc`，而它**只在白名单 rc 时**被写
        //   （record_feature_create_failure 的唯一调用点）⇒ 重试若改成非白名单 rc 失败，
        //   读到的是**上一次**的旧值 ⇒ `same=` 恒 1 ⇒ 日志把"rc 变了"说成"rc 没变"。
        //   现在取的是本次调用的返回值，与 NGX 实际给的一致。
        unsigned int new_rc = kCreateFeatureRcNgxNotCalled;
        if (!create_feature(inst, in, ctx, &new_rc))
        {
            // ---- 重试结果日志：区分"参数问题自愈"与"环境问题" ----
            // 同一个 rc ⇒ 与参数无关，更像是环境性问题（驱动/特征目录/显存）；
            // 不同 rc ⇒ 参数确实影响到了失败类型，需要看新 rc 的含义。
            // ★ new_rc=0xFFFFFFFF ⇒ 本次**没走到 NGX 调用**。成因有**三个**（2026-11-24 补全）：
            //   ① create_feature 里的 `no_params` / `null_resource` 两条早退（入口判空，未调 NGX）；
            //   ② **T3c 同帧闭合早退**（create_feature 内、参数段之后）：粘滞位已置 ⇒ 直接
            //      return false，**不写** *out_rc ⇒ 出参保持 create_feature 入口预置的
            //      `kCreateFeatureRcNgxNotCalled`（= 0xFFFFFFFF）。
            //      可达路径（三步，2026-11-24 实核）：create_feature → resolve_create_quality
            //      → refresh_optimal_ranges → query_dlss_optimal_range；**最后这个函数体里有
            //      13 处受守卫调用（12 处虚表 + 1 处厂商回调）**（`resolve_create_quality`
            //      自己体内是 **0 处**，守卫不在它身上）。任一处命中即置粘滞位 ⇒ 控制流回到
            //      create_feature 后走到 ② 的早退 ⇒ 返回 false 且 rc 仍是 0xFFFFFFFF
            //      ⇒ 只按 ① 归因会把「守卫已命中」误判成「参数缺失」；
            //   ③ 其余「未调 NGX 就失败」的分支。
            //   故本行注释**不可**只列 no_params / null_resource —— 那会让 ② 被读成参数缺失。
            //   ★ 本段刻意不写行号：本文件行号随任何插入漂移，已多次导致引用失效。
            //     要定位按函数名搜（resolve_create_quality / refresh_optimal_ranges /
            //     query_dlss_optimal_range）。
            //   此时 same= 的比较无意义，单独用 rc_known=0 标出来，避免被读成"NGX 返回了 -1"。
            if (is_retry)
            {
                const bool rc_known = (new_rc != kCreateFeatureRcNgxNotCalled);
                log_ngx_error(L"ngx_core create_feature key_retry_result ok=0 prev_rc=0x%X "
                              L"new_rc=0x%X same=%d rc_known=%d",
                              retry_prev_rc, new_rc,
                              (rc_known && new_rc == retry_prev_rc) ? 1 : 0, rc_known ? 1 : 0);
            }
            // 2026-11-24（T3c）：本行原先的尾注是「内部已置位 feature_create_failed 与
            //   g_release_all」。T3c 加入同帧闭合早退后，这条不变式**由两处共同保证**：
            //     ① create_feature 内原有的 4 条失败路径（no_params / null_resource /
            //        白名单 rc / 其余 rc）—— 各自在 return 前成对置位；
            //     ② T3c 新增的守卫早退（参数段之后、guarded_create 之前）—— 只置
            //        feature_create_failed，**不置** g_release_all。
            //   ⇒ feature_create_failed 仍然恒真（这正是本行依赖的那一半）；
            //     而 g_release_all **视失败类型而定**（白名单 rc 与守卫早退都不置它，
            //     整体放手由 should_release_all() 的粘滞位分支承担）。
            //   原句把两者并列，在 T3c 之后对路径 ② 而言会变成假话（AGENTS.md §二.2）。
            return StepResult::Stop;
        }
        if (is_retry)
        {
            log_ngx_error(L"ngx_core create_feature key_retry_result ok=1 prev_rc=0x%X rw=%u rh=%u dw=%u dh=%u",
                          retry_prev_rc, inst.rw, inst.rh, inst.dw, inst.dh);
        }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
        // §4.2 第 19 行：Set() 返回 void，只能 Get 回读抽检。不等 ⇒ set_mismatch + 置位。
        diag_check_create_params(inst);
#endif
    }
    return StepResult::Proceed;
}

static StepResult dispatch_step_shaders(DispatchContext &c)
{
    const std::uint64_t instance_key = c.instance_key;
    NgxInstance &inst = *c.inst;
    // ---- 第 6 步：两个自写 CS（§3.5.4）----
    // ★ 置位是**调用方**的责任：ensure_shaders 自己只返回 false（它还要区分进程级/设备级锁存）。
    // ★ 只在 g_release_all **首次 0→1** 时打 release_all 行（exchange 的返回值即旧值）。
    // ★ 本行与第 11 步 eval 路径的 release_all 行**字段完全一致**（plan D10 的
    //   `release_all reason=%s inst=0x%llX fail_streak=%d`），因此
    //   `grep "release_all reason="` 得到的每一行形状统一、可直接横向比较。
    //   fail_streak 在本路径上通常为 0 —— 那正是它应有的含义：「本次放手不是 eval 失败引起的」。
    if (!ngxshaders::ensure_shaders(g_device.Get(), c.frame_use_reactive, &log_ngx_error))
    {
        const bool already_released = g_release_all.exchange(true, std::memory_order_relaxed);
        if (!already_released)
            log_ngx_error(L"ngx_core release_all reason=%s inst=0x%llX fail_streak=%d",
                          L"shader_failure",
                          static_cast<unsigned long long>(instance_key),
                          static_cast<int>(inst.eval_fail_streak));
        return StepResult::Stop;
    }
    return StepResult::Proceed;
}

static StepResult dispatch_step_inputs(DispatchContext &c)
{
    ID3D11DeviceContext *ctx = c.ctx;
    const ffx::FrameInput &in = c.in;
    NgxInstance &inst = *c.inst;
    c.gate_win8_jitter = log_gate_win8_jitter(c.frame_count);
    // ★ CopyResource 返回 void，**无法检测失败**；正确性靠建池时的同 desc 构造性约束。
    // ★ 2026-12-20（优化 B）：原注释「inst.color 在整条 CS 路径上没有任何绑定点」已按当前
    //   代码事实改写（AGENTS.md §二.2：注释与代码不一致就改注释）：
    //     · 两条提取 CS（depth / motion）仍只读**游戏的** in.depth / in.motion（经
    //       ensure_depth_src_srv / ensure_motion_src_srv 建的两个 SRV 绑在 t0）；
    //     · 但合并 PQ 变体激活时 inst.color（经 inst.color_uav）作为 u3 = out_lin 写入，
    //       独立 decode_pq_color_d11 同样写它（u0 = color_uav）；
    //     · inst.color 的其余消费者是 NGX（CreateFeature/Evaluate 的 Color 参数）；
    //   ⇒ depth/motion 的输入 SRV 准备与派发已提前到颜色解码之前（合并 PQ 需要三路
    //     同尺寸，一次派发同时写 depth/motion/reactive 与解码后的线性 color）；颜色侧仍未
    //     解码的帧再由下方诊断/Release 分支按需执行独立 PQ 解码或 CopyResource。
    //   ⇒ 本步仍在第 10/11 步（参数袋 + Evaluate）之前，因为 Color 参数指向它。
    // 2026-11-28（NgxZeroCopy）：整段改为**成对跳过** —— zc_in_ok 时既不调 begin/end，
    //   也不调 CopyResource（计划审核细则 2：零新增 D3D 调用，不只是零新增日志）。
    //   跳过的帧记一次 copy_gpu_skip，供 ngx_copy_gpu 行的 in_skip 字段取证（R-9）。
    // 2026-11-28（输入拷贝成本无出口）：本步是**输入侧整纹理拷贝**；与之对称的输出侧回写
    //   拷贝早就有 copy_us（ngx_out 行），输入侧却没有任何计时 ⇒ 日志无法回答「Stage 1
    //   省掉的那条输入拷贝究竟值多少」，只能按字节数推算（§一.6 不许用推算代替测量）。
    //   故在此取样，值作为 ngx_in 行**尾部**新增字段 copy_us 输出（既有字段与顺序不动），
    //   两侧因此可以直接横向比较。
    // ★ 为什么这里放 QPC 不违反 §二.5「给纳秒级函数加微秒级探针，测到的是探针」：
    //   那条红线的实测反例是「探针报 avg_ns=2583、被测逻辑约 1 ns」——**探针比被测对象大**
    //   3 个数量级，读到的全是探针。本处方向相反：实测（2026-11-28 实机诊断构建，4K/1080p、
    //   153 fps，窗口均值取中位）输入 13.3 µs / 输出 51.4 µs，与一次 QPC（约 50 ns，量级估计）
    //   仍差 2~3 个数量级 ⇒ 探针比被测对象**小**，探针误差不改变读数，不构成「测到的是探针」。
    // ★ 2026-11-28（审查 P2-4，按 §一.5 标注更正）：本段旧稿写「D3D11 侧是数百 µs 量级 ⇒
    //   两者差 4 个数量级」，该估计**已被上述实测推翻**（真实值 13.3 / 51.4 µs，只差 2~3 个
    //   数量级）。结论（探针不改变读数）不变，只更正数字与量级；旧稿是按字节数推算的，正是
    //   §一.6 所禁的「用推算代替测量」，留此记录以防再被当作事实引用。
    // ★ 即便如此仍按 §二.5「诊断默认关」只在 DX11FSRBRIDGE_ENABLE_DIAGNOSTICS 下编译：
    //   发布构建里下面两段与 ngx_in 的 copy_us 字段整段不参与编译，热路径零新增操作。
    // 2026-11-28（NgxZeroCopy）：跳过条件读的是第 5b 步的**唯一决策**（判据单源 R-7），
    //   此处不做任何再判。zc 生效时这条 13.3 µs（实测中位）的整纹理拷贝整条消失。
    // ---- 第 8 步：深度提取 + motion 解码（§3.6.1 / §3.6.2 / §3.6.3）----
    // 2026-12-20（优化 B）：先准备 depth/motion 输入并派发（命中时合并 PQ 变体一并解码颜色），
    //   再由下方按需执行独立 PQ 解码或 CopyResource。
    if (!ensure_depth_src_srv(in, inst))
        return StepResult::Stop;
    // 2026-11-17（PR A / A3）：depth_scale 不再硬编码 —— 接 g_depth_scale（默认 1.0，
    //   与改动前等价）。原神 reverse-z 值域约 [0, 0.03]，是否要放大需实机 A/B。
    //   flip 仍恒 1.0（写在 b0.y；合并变体读 b0.y）。
    //   2026-11-28（OPEN-ISSUES §10 已修）：独立的 motion CS 读 b0.x，所以它改绑自己的
    //   motion_cb（b0.x = flip）；共享的 inst.cb 仍只服务 depth / 合并。
    //   2026-12-20：upload_motion_cb 已下沉到 dispatch_depth_motion_and_opt_pq 的未合并回退分支；
    //   合并 CS 不读 motion_cb。两处上传的 flip 均恒 1.0f ⇒ 每实例首次上传后缓存早退。
    ngxshaders::upload_cb(ctx, inst.cb.Get(), inst.cb_uploaded_depth, inst.cb_uploaded_flip,
                          g_depth_scale, 1.0f);
    if (!ensure_motion_src_srv(in, inst))
        return StepResult::Stop;
    const bool pq_decoded_in_merged = dispatch_depth_motion_and_opt_pq(
        ctx, in, c.cdesc, inst, c.frame_use_reactive, &c.frame_reactive_written);
    bool pq_decode_ok = true;
    // ---- 第 7 步：color 用游戏原格式 TYPELESS 原样拷（§4.2 第 17 行）----
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    // ★ CPU 侧计时：跳过时与非采样帧均保持默认 -1（非采样帧不打印，所有输出行上
    //   **-1 仍严格代表本帧未拷贝**，与输出侧同口径）—— 绝不让"未拷贝"以 0.0 混入样本。
    if (!inst.zc_in_ok && !pq_decoded_in_merged)
    {
        const bool measure_in_copy = c.gate_win8_jitter && ngx_log_enabled(blog::Level::Info);
        const std::uint64_t in_copy_t0 = measure_in_copy ? qpc_us() : 0;
        ngxdiag::copy_gpu_begin_input(ctx);   // GPU 侧：起始时间戳（异步结果，不阻塞）
        if (inst.pq_linear_active)
            pq_decode_ok = decode_pq_color_d11(ctx, in.color, c.cdesc, inst);
        else
            ctx->CopyResource(inst.color.Get(), in.color);
        ngxdiag::copy_gpu_end_input(ctx);     // GPU 侧：结束时间戳 + 结束 disjoint 区间
        // 2026-11-28（审查 P2-1）：取样点必须与输出侧**同口径** —— 输出侧 copy_us 在
        //   copy_gpu_end 之后取，故这里也放到 copy_gpu_end 之后：两个方向的 CPU 计时都包含
        //   「结束时间戳入队」这一步，否则输入侧会少算一次 End 提交，两个数不可直接对照。
        if (measure_in_copy)
            c.in_copy_us = static_cast<std::int64_t>(qpc_us() - in_copy_t0);
    }
    else
    {
        // zc 零拷贝帧或合并 PQ 解码帧：本帧无独立输入拷贝/解码派发，记一次 skip（成对跳过 begin/end）。
        ngxdiag::copy_gpu_skip_input();
    }
#else
    if (!inst.zc_in_ok)
    {
        if (inst.pq_linear_active)
        {
            if (!pq_decoded_in_merged)
                pq_decode_ok = decode_pq_color_d11(ctx, in.color, c.cdesc, inst);
        }
        else
            ctx->CopyResource(inst.color.Get(), in.color);
    }
#endif
    if (!pq_decode_ok)
        return StepResult::Stop;
    return StepResult::Proceed;
}

static StepResult dispatch_step_params(DispatchContext &c)
{
    const ffx::FrameInput &in = c.in;
    NgxInstance &inst = *c.inst;
    const D3D11_TEXTURE2D_DESC &cdesc = c.cdesc;
    // ---- 第 10 步：写 §3.9.1 的 16–18 项逐帧参数（协议 A：**不重写创建期七项**，§3.9.1a）----
    // ★★ 顺序硬约束（§3.7.1 约束 2）：本步绑的是 inst.* 的**资源**，第 7-9 步写入的是这些
    //    资源的**内容**。颠倒不报错，但 NGX 读到上一帧/未初始化内容 ⇒「静止正常、一动就糊」。
    // ★★ 第 1-4 项一律经 set_frame_params_batch 内的 set_raw_checked<表项> 以 ID3D11Resource * 写入
    //    （§3.9.6）：Set() 没有 SRV/UAV 重载，传视图会隐式转 void* ⇒ 编译通过、无警告、运行时静默错误。
    // ★ 第 14 项 ExposureTexture **明确不设**（桥从不提供曝光纹理，F-21）。
    if (g_params == nullptr)
        return StepResult::Stop;   // 防御：ensure_init 成功即非空，但不拿空指针去解引用（同陷阱 2 的纪律）

    // A 阶段（2026-11-10）：判定搬进纯函数（零行为变更）。
    // ★ 重构前原文：const int reset_val = (in.reset || inst.first) ? 1 : 0;
    //   现在只把"或"搬走，1/0 的整数化与变量名/类型保持原样。
    ngx_param_map::ResetInput ri {};
    ri.frame_reset    = in.reset;
    ri.instance_first = inst.first;
    const int reset_val = ngx_param_map::map_reset(ri) ? 1 : 0;

    // ---- ngx_in 行（§3.10.1 输入侧；info；闸门 count <= 8 || count % kNgxJitterSamplePeriod）----
    // ★ fmt 的三个值取自**实际输入纹理的 GetDesc()**，不得凭空构造。
    // ★ 本行是**逐帧**行，绝不与一次性快照的 ngx_core 混用（§3.10.2 末尾的硬约束）。
    // ★ 采样周期用 kNgxJitterSamplePeriod 而非 1024：1024 与抖动相位周期整倍共振，
    //   会让「jitter 在不在动」这个判断永远看到同一个相位（见闸门定义处的实机数字）。
    // ★ 2026-11-28：尾部字段 copy_us = 第 7 步输入颜色整纹理拷贝的耗时（µs，同一 qpc_us()），
    //   与 ngx_out 行同口径；**只在诊断构建存在**（发布构建连这段字面量都不编译）⇒ 既有字段
    //   与其顺序逐字未动，`grep 'ngx_in jitter'` 的前缀与形状仍可解析。
    // ★ 2026-12-06：ngx_in 属 Info 档，前置 ngx_log_enabled(blog::Level::Info) 可在默认
    //   NgxLogLevel=1 或日志关闭时跳过块内 2 次只读 GetDesc()。
    if (c.gate_win8_jitter && ngx_log_enabled(blog::Level::Info))
    {
        D3D11_TEXTURE2D_DESC ddesc {}, mdesc {};
        in.depth->GetDesc(&ddesc);
        in.motion->GetDesc(&mdesc);
        log_ngx_core(blog::Level::Info,
                     L"ngx_in jitter=%.6f,%.6f mvscale=%.1f,%.1f reset=%d dt=%.2f fmt=%d/%d/%d"
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                     L" copy_us=%.1f"
#endif
                     ,   // 分隔逗号必须留在 #if 外：两个构建都要有它
                     static_cast<double>(in.jitter_x), static_cast<double>(in.jitter_y),
                     static_cast<double>(in.motion_scale_x), static_cast<double>(in.motion_scale_y),
                     reset_val,
                     static_cast<double>(in.frame_time_delta_ms),
                     static_cast<int>(cdesc.Format), static_cast<int>(ddesc.Format),
                     static_cast<int>(mdesc.Format)
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                     , static_cast<double>(c.in_copy_us)
#endif
                     );
    }

    // 2026-12-20：将本帧 16–18 项参数写入合并为单次 noinline 批量 SEH 包装调用，
    // 消除每帧十余次独立包装调用、gr 清零、粘滞位原子读与宏判断；编译期表项类型校验与
    // 异常键名归因（failed_key）保留在 NgxParamGuard.h::set_frame_params_batch 内。
    // 值口径与原条款一致：jitter 为像素单位直接透传；reset 由 map_reset 求得；几何尺寸取当前实例
    // inst.rw/rh；Exposure_Scale 恒 1.0f，Pre_Exposure 透传 in.pre_exposure；FrameTimeDelta 仅
    // g_dt_enabled 时写入；BiasCurrentColorMask 仅 g_use_reactive 且过 reactive_size_ok 时写入。
    NgxGuardResult gr {};
    const char *failed_key = nullptr;
    const bool use_reactive_param =
        c.frame_use_reactive && c.frame_reactive_written && inst.reactive &&
        ngx_param_map::reactive_size_ok(inst.rw, inst.rh, in.render_w, in.render_h);
    const ngxguard::FrameParamBatch batch {
        static_cast<ID3D11Resource *>(zc_color_tex(inst, in)),
        static_cast<ID3D11Resource *>(inst.depth.Get()),
        static_cast<ID3D11Resource *>(inst.motion.Get()),
        static_cast<ID3D11Resource *>(zc_output_tex(inst, in)),
        in.jitter_x,
        in.jitter_y,
        in.motion_scale_x,
        in.motion_scale_y,
        reset_val,
        inst.rw,
        inst.rh,
        inst.rw,
        inst.rh,
        1.0f,
        in.pre_exposure,
        // 2026-12-20（DLSS 超分指示器垂直翻转）：原神离屏 RT 相对 SwapChain BackBuffer 上下镜像。
        1,
        g_dt_enabled,
        in.frame_time_delta_ms,
        use_reactive_param,
        use_reactive_param ? static_cast<ID3D11Resource *>(inst.reactive.Get()) : nullptr,
    };
    ngxguard::set_frame_params_batch(g_params, &batch, &gr, &failed_key);
    NGX_VT_GUARD_LOG(failed_key != nullptr ? failed_key : "dispatch_frame_batch", gr);

    // 2026-12-06：守卫置位后参数袋的所有 Get/Set 都会被短路成失败，残缺参数不该再进 eval。
    //   与 create_feature 的同帧闭合同口径；Stop 由驱动循环直接返回 false，不丢任何清理。
    if (ngxguard::ngx_guard_tripped())
        return StepResult::Stop;
    return StepResult::Proceed;
}

static StepResult dispatch_step_eval(DispatchContext &c)
{
    ID3D11DeviceContext *ctx = c.ctx;
    const ffx::FrameInput &in = c.in;
    const std::uint64_t instance_key = c.instance_key;
    const std::uint64_t frame_count = c.frame_count;
    NgxInstance &inst = *c.inst;
    const D3D11_TEXTURE2D_DESC &odesc = c.odesc;
    // ---- 第 11 步：EvaluateFeature（含 eval_us 计时，§3.10.1）----
    // ★★ 陷阱 2：g_eval 是**函数指针**，nullptr 时直接调用 = 空指针崩溃
    //    （注入型 DLL 里是整个游戏进程崩，不是 fail-open）。
    if (ngxprobe::entries().eval == nullptr)
        return StepResult::Stop;

    // ---- 第 10b 步：OM 绑定保护（P0-2；机制与理由见 OmBindGuard 的头注）----
    // ★ 整块（**含 OMGetRenderTargets 本身**）被 inst.zc_out_ok 短路 ⇒ 键=0 / 非 zc 帧
    //   一次 D3D 调用都不多（R-11 是零 D3D 调用，不只是零日志）。
    OmBindGuard om_guard;
    if (inst.zc_out_ok)
        om_guard.save_and_unbind(ctx);

    // 2026-12-20：仅在 Info 采样帧（want_eval_ok_log）取 qpc_us()，移除默认 NgxLogLevel=1 稳态零失败下
    //   每帧无条件的 QueryPerformanceCounter；失败帧恰逢该采样帧时同样输出真实耗时，其余记 eval_us=-1.0
    //   （同 copy_us 的未采样口径；此前 eval_us 每次打印均为实测值）。
    const bool gate_eval_ok = log_gate_every1024(frame_count);
    const bool want_eval_ok_log = gate_eval_ok && ngx_log_enabled(blog::Level::Info);
    const std::uint64_t eval_t0 = want_eval_ok_log ? qpc_us() : 0;
    // 2026-12-26（OSD/FPS 浮窗 NGX D3D11 超分 GPU 耗时）：1/32 帧降采样 + 3 槽 DONOTFLUSH 非阻塞轮询。
    // 关闭 OSD 时仅 1 次 relaxed 读、零 D3D11 调用。
    UpscaleTsSlot11 *ts_slot = nullptr;
    if (g_upscale_timing_enabled.load(std::memory_order_relaxed))
    {
        if (!g_upscale_ts_init_attempted && g_device)
        {
            g_upscale_ts_init_attempted = true;
            D3D11_QUERY_DESC dq {};
            dq.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
            D3D11_QUERY_DESC tq {};
            tq.Query = D3D11_QUERY_TIMESTAMP;
            bool all_ok = true;
            for (UpscaleTsSlot11 &s : g_upscale_ts_slots)
            {
                if (FAILED(g_device->CreateQuery(&dq, s.disjoint.ReleaseAndGetAddressOf())) || !s.disjoint ||
                    FAILED(g_device->CreateQuery(&tq, s.start.ReleaseAndGetAddressOf())) || !s.start ||
                    FAILED(g_device->CreateQuery(&tq, s.end.ReleaseAndGetAddressOf())) || !s.end)
                {
                    all_ok = false;
                    break;
                }
            }
            if (all_ok)
                g_upscale_ts_ready = true;
            else
                reset_upscale_ts_11(false);
        }
        if (g_upscale_ts_ready)
        {
            for (UpscaleTsSlot11 &s : g_upscale_ts_slots)
            {
                if (!s.in_flight)
                    continue;
                D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disj {};
                const HRESULT hd = ctx->GetData(s.disjoint.Get(), &disj, sizeof(disj),
                                                D3D11_ASYNC_GETDATA_DONOTFLUSH);
                if (FAILED(hd))
                {
                    s.in_flight = false;
                    continue;
                }
                if (hd != S_OK)
                    continue;
                UINT64 t0 = 0;
                UINT64 t1 = 0;
                const HRESULT h0 = ctx->GetData(s.start.Get(), &t0, sizeof(t0),
                                                D3D11_ASYNC_GETDATA_DONOTFLUSH);
                const HRESULT h1 = ctx->GetData(s.end.Get(), &t1, sizeof(t1),
                                                D3D11_ASYNC_GETDATA_DONOTFLUSH);
                if (FAILED(h0) || FAILED(h1))
                {
                    s.in_flight = false;
                    continue;
                }
                if (h0 == S_OK && h1 == S_OK)
                {
                    s.in_flight = false;
                    if (!disj.Disjoint && disj.Frequency > 0 && t1 > t0)
                    {
                        const float ms = static_cast<float>(
                            static_cast<double>(t1 - t0) * 1000.0 /
                            static_cast<double>(disj.Frequency));
                        if (ms > 0.01f && ms < 200.0f)
                        {
                            g_upscale_latest_ms.store(ms, std::memory_order_relaxed);
                            const float prev_avg = g_upscale_avg_ms.load(std::memory_order_relaxed);
                            const float next_avg =
                                (prev_avg <= 0.0f) ? ms : (prev_avg * 0.85f + ms * 0.15f);
                            g_upscale_avg_ms.store(next_avg, std::memory_order_relaxed);
                        }
                    }
                }
            }
            if ((g_upscale_ts_seq++ & 31u) == 0u)
            {
                UpscaleTsSlot11 &cand = g_upscale_ts_slots[g_upscale_ts_write % 3u];
                if (!cand.in_flight)
                {
                    ctx->Begin(cand.disjoint.Get());
                    ctx->End(cand.start.Get());
                    ts_slot = &cand;
                }
            }
        }
    }

    // 2026-11-17：改走 SEH 守卫（§3.4.0）。g_eval 是厂商 DLL 实现，AV 会带走整进程；
    // 接住后返回 Fail，走下方既有的失败计数/设备丢失判定路径，不改正常语义。
    unsigned long eval_crash = 0;
    const NVSDK_NGX_Result rr = guarded_eval(ctx, inst.feature, g_params, nullptr, &eval_crash);
    if (ts_slot != nullptr)
    {
        ctx->End(ts_slot->end.Get());
        ctx->End(ts_slot->disjoint.Get());
        if (rr == NVSDK_NGX_Result_Success)
        {
            ts_slot->in_flight = true;
            ++g_upscale_ts_write;
        }
    }
    const std::uint64_t eval_us = want_eval_ok_log ? (qpc_us() - eval_t0) : 0;

    // eval 一返回就恢复 OM：成功/失败/异常三条路径都经过这里，恢复不依赖任何分支判断。
    //   （RAII 的析构仍是兜底：万一将来有人在下面加一条更早的 return，也不会把游戏的 OM
    //   状态永久留空 —— 那正是审核细则 1 点名要防的形态。）
    om_guard.restore();

    if (rr != NVSDK_NGX_Result_Success)
    {
        // ★★ 设备丢失的检测**不能**拿 rr 去比 DXGI 码：NVSDK_NGX_Result 的值域里没有 DXGI 码
        //    （nvsdk_ngx_defs.h:96+ 全是 0xBAD000xx），那样写会编译通过、判定恒不成立 ⇒
        //    设备丢失被当成普通 eval 失败，连 3 次后置 g_release_all 而不是重建。
        //    唯一可靠出处是 ID3D11Device::GetDeviceRemovedReason()。
        //    ★ 用 g_device.Get() 而不是局部 dev：dev 已在第 4 步 Release（不得先放后用）。
        const HRESULT drr = g_device ? g_device->GetDeviceRemovedReason() : E_FAIL;
        const bool device_removed = FAILED(drr);

        // 2026-11-28（NgxZeroCopy / D2）：本帧是否用了零拷贝 —— 读第 5b 步写下的决策缓存
        //   （之后到 eval 之间无人改动它，故这里读到的就是本帧实际喂给 NGX 的那一套）。
        const bool zc_frame = (inst.zc_in_ok || inst.zc_out_ok);

        ++inst.eval_fail_total;   // ★ 照旧自增（审核细则 4）：log_gate_fail8_every256 那条
                                  //   「ngx_core eval ok=0」取证行靠它才可观测；zc 归因只影响 streak。
        if (!device_removed && !zc_frame)
            ++inst.eval_fail_streak;   // §4.2 第 12 行 / §3.9.7：设备丢失**不累加** streak

        // ★★ D2：zc 帧的 eval 失败**除设备丢失外**一律进程内粘滞关 zc，且不计 streak（避免 3 次
        //   后锁到原生上采样）。为什么「除设备丢失外一律」而不是按 rc 分类：失败码无法区分「NGX 拒绝这张
        //   游戏纹理」与其它原因，而重试的代价是每帧失败 + 每帧一条 Error；反过来「关掉 zc、
        //   回落拷贝」只丢掉 65 µs 的收益，功能仍然在。归因信息由 rc + 当帧两个 reason 一起进日志。
        //   ★ 设备丢失必须排除：TDR 是设备/驱动层事件，与「这张纹理能不能直接喂 NGX」无关；
        //     而 g_zero_copy_disabled 是进程级粘滞位、建池与设备重建都不复位 ⇒ 让 TDR 置位等于
        //     把一次可自愈的故障升级成整进程永久关闭零拷贝。上面的 streak 判据同样已排除设备丢失。
        //   ★ 本帧**不重试**（下面直接 return false）：同帧用池纹理重放 eval 会把「失败码」
        //     与「哪套参数失败」两个变量绑在一起，下一帧回落拷贝才是单变量（§一.4）。
        if (zc_frame && !device_removed)
        {
            g_zero_copy_disabled.store(true, std::memory_order_relaxed);
            if (!g_zc_logged_fail.exchange(true, std::memory_order_relaxed))
            {
                log_ngx_error(L"ngx_zero_copy fail rc=0x%X drr=0x%08X used_in=%d used_out=%d "
                              L"reason_in=%s reason_out=%s sticky_off=1 frame=%llu inst=0x%llX",
                              static_cast<unsigned>(rr), static_cast<unsigned>(drr),
                              inst.zc_in_ok ? 1 : 0, inst.zc_out_ok ? 1 : 0,
                              inst.zc_reason_in, inst.zc_reason_out,
                              static_cast<unsigned long long>(frame_count),
                              static_cast<unsigned long long>(instance_key));
            }
        }

        // 2026-11-17（异常码此前只写不读）：守卫接住 AV 时 rr 恒为 Result_Fail，与"NGX 自己
        //   返回 Fail"在日志里**无法区分** —— 而两者处置不同（前者的运行时已经不可用，后者
        //   可能只是本帧参数问题）。故单独留一条带**原始异常码**的行。
        // ★★ 必须走计数闸门：本行在**每帧**的 eval 路径上，设备被打断后可连续多帧抛异常，
        //   不闸门就是每帧一条（AGENTS.md §五.6）。槽 EvalCrash 是独立特化 ⇒ "前 8 条必打"
        //   保证首现一定留在日志里，之后每 1024 条一条。
        // ★ 位置：在 eval_fail_total 自增**之后**、下面那条 eval 失败行**之前** ——
        //   两个数字必须同源（§五.6 日志口径自洽：本行的 eval_fail_total 含本次失败，
        //   与紧邻的 eval ok=0 行是同一个值，不是"上一帧的数"）。
        if (eval_crash != 0)
            log_ngx_error_throttled<log_throttle_slot::Slot::EvalCrash>(
                L"ngx_core eval crash ex=0x%08X rc=0x%X eval_fail_total=%llu inst=0x%llX",
                static_cast<unsigned>(eval_crash), static_cast<unsigned>(rr),
                static_cast<unsigned long long>(inst.eval_fail_total),
                static_cast<unsigned long long>(instance_key));

        // 2026-12-20：失败门控下沉到冷路径（无锁前置保留）；非采样帧 eval_us 输出 -1.0（未采样，同 copy_us 口径）。
        const bool gate_eval_fail = log_gate_fail8_every256(inst.eval_fail_total);
        if (gate_eval_fail && g_log_level >= 1 && blog::active())
        {
            log_ngx_core(blog::Level::Error,
                         L"ngx_core eval ok=%d rc=0x%X eval_fail_total=%llu "
                         L"eval_fail_streak=%u eval_us=%.1f",
                         0, static_cast<unsigned>(rr),
                         static_cast<unsigned long long>(inst.eval_fail_total),
                         static_cast<unsigned>(inst.eval_fail_streak),
                         want_eval_ok_log ? static_cast<double>(eval_us) : -1.0);
        }

        if (device_removed)
        {
            // 设备没了：整体关停（保留进程级编译失败锁存），下一帧换新设备重建。
            // ★★ **绝不置 g_release_all**（§4.2 第 12 行「是否置位」列 = 否）。
            //    "设备没了"不是"NGX 用不了"：换新设备后 NGX 完全可以继续工作，此时放手
            //    等于永久退回原生，而设备重建本来就能自愈（先例 FfxBackend.cpp:2886 的
            //    recover_device_removed_locked()）。
            // ★★ **前缀不能写 release_all**：验收判据是「release_all 行出现后，日志中不得
            //    再出现 ngx_core eval 成功行 / ngx_out 行」（计划 §9.1-12）。在一条**没有**
            //    置位的路径上打 release_all，会让该判据误判成"已经放手却还在出图"。
            //    故本行用 ngx_core 的独立事件名 dev_removed，不进 release_all 的计数。
            // ★ 已知偏离：本行**不置 g_release_all**、且
            //   **可重复**（设备再次丢失时会再打），按"非致命 + 可重复 ⇒ 应改限频"的判据本该用
            //   log_ngx_error_throttled。此处**有意保留** log_ngx_error 不闸门，理由如下 ——
            //   ★ 旧注释写的"其频次已由外层限频"**不成立**，已删除：本分支没有任何计数或时间
            //     闸门；上面那条 eval 行的 log_gate_fail8_every256 只闸 eval 行，**不含本行**。
            //     实际约束只有一条：shutdown_all() 之后的下一次 ensure_init 若 Init_Ext 失败，
            //     fail_init() 会置 g_release_all，之后本路径不再进入；若重建成功，设备再丢就再打。
            //   ★ 旧注释写的"shutdown_all 会重建设备"也不准：shutdown_all() 只清
            //     g_device / g_params / g_inited（"清设备与参数"段），**不重建**；重建发生在
            //     下一次 dispatch 的 ensure_init（第 3 步）。
            //   ⇒ 保留不闸门的真实理由：设备反复丢失的**次数**本身就是要看的证据，闸门会把这个
            //     次数抹成"每 1024 次一条"。
            log_ngx_error(L"ngx_core dev_removed shutdown drr=0x%08X inst=0x%llX",
                          static_cast<unsigned>(drr),
                          static_cast<unsigned long long>(instance_key));
            shutdown_all();
            return StepResult::Stop;
        }

        // 连续 3 次才放手（§4.2 第 11 行）：过滤偶发单帧抖动。
        // ★ 用 >= 而非 ==：streak 目前步长恒 1，两者等价；但 >= 不依赖「一次只加一」这个隐含前提。
        if (inst.eval_fail_streak >= 3)
        {
            const bool already_released = g_release_all.exchange(true, std::memory_order_relaxed);
            if (!already_released)
                log_ngx_error(L"ngx_core release_all reason=%s inst=0x%llX fail_streak=%d",
                              L"eval",
                              static_cast<unsigned long long>(instance_key),
                              static_cast<int>(inst.eval_fail_streak));
        }
        return StepResult::Stop;
    }

    // ---- 成功：清零 streak、清 first、回写游戏 ----
    inst.eval_fail_streak = 0;   // 成功后只清 streak，**不清 total**（§3.12.2 计数器表）
    inst.first = false;

    // 2026-11-28（NgxZeroCopy）：zc 出向生效时 NGX **直接写进了 in.output_target** ⇒ 这条
    //   51.4 µs（实测中位，4K）的整纹理回写必须整条跳过。跳过不只是省时间，它还是**正确性**：
    //   池纹理这一帧根本没被写过内容，照旧拷回去等于用上一帧的旧图覆盖 NGX 刚写好的结果。
    //   ★ 成对跳过（begin/end 也不调用）；跳过的帧记一次 copy_gpu_skip，供 ngx_copy_gpu 行取证。
    // 2026-12-06：此处保持独立求值而不复用 c.gate_win8_jitter，既令本步骤自包含，也保持
    //   NgxShapeGuardTest T-19 g 腿对 dispatch 组内 log_gate_（4 处）的形态契约。
    const bool gate_out_log = log_gate_win8_jitter(frame_count);
    // -1 = 本帧未拷贝；非采样帧或低日志档位下亦保持默认 -1（不打印，输出行上 -1 仍严格代表未拷贝）。
    std::int64_t copy_us = -1;
    bool pq_encode_ok = true;
    if (!inst.zc_out_ok)
    {
        const bool measure_out_copy = gate_out_log && ngx_log_enabled(blog::Level::Debug);
        const std::uint64_t copy_t0 = measure_out_copy ? qpc_us() : 0;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
        ngxdiag::copy_gpu_begin_output(ctx);   // GPU 侧：起始时间戳（异步结果，不阻塞）
#endif
        if (inst.pq_linear_active || inst.downsample_needed)
            pq_encode_ok = finalize_output_d11(ctx, in.output_target, odesc, inst);
        else
            ctx->CopyResource(in.output_target, inst.output.Get());
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
        ngxdiag::copy_gpu_end_output(ctx);     // GPU 侧：结束时间戳 + 结束 disjoint 区间
#endif
        if (measure_out_copy)
            copy_us = static_cast<std::int64_t>(qpc_us() - copy_t0);
    }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    else
    {
        ngxdiag::copy_gpu_skip_output();
    }
#endif
    if (!pq_encode_ok)
        return StepResult::Stop;

    // ngx_out 行（§3.10.1 输出侧；逐帧 = **debug**；失败才用 error）
    // 采样周期同 ngx_in（kNgxJitterSamplePeriod），不复用 1024 闸门。
    if (gate_out_log)
    {
        log_ngx_core(blog::Level::Debug, L"ngx_out copy out=%dx%d fmt=%d copy_us=%.1f",
                     static_cast<int>(inst.dw), static_cast<int>(inst.dh),
                     static_cast<int>(odesc.Format), static_cast<double>(copy_us));
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
        // 2026-11-28：两条整纹理拷贝的 **GPU 侧**成本。CPU 侧 copy_us 只量到提交开销
        //   （实机 p50=0.0 µs），真实带宽成本只能由 timestamp query 给出；样本有 1~2 帧
        //   延迟（异步取回，绝不阻塞）。字段口径见 copy_gpu_* 块的说明。
        ngxdiag::copy_gpu_log(frame_count);
#endif
    }

    // ngx_core eval 成功行（**info**；每 1024 帧一次，与抖动相位无关，故不跟随 kNgxJitterSamplePeriod）
    if (want_eval_ok_log)
    {
        log_ngx_core(blog::Level::Info,
                     L"ngx_core eval ok=%d rc=0x%X eval_fail_total=%llu "
                     L"eval_fail_streak=%u eval_us=%.1f",
                     1, static_cast<unsigned>(rr),
                     static_cast<unsigned long long>(inst.eval_fail_total),
                     static_cast<unsigned>(inst.eval_fail_streak),
                     static_cast<double>(eval_us));
    }

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    // ---- §4.2 第 18 行：每 600 帧抽检输出纹理的两个角（左上 + 右下）----
    // ★ 两角皆全零 ⇒ 疑似 CopyResource 无声失败。**不置 g_release_all**（可能是场景本身全黑，
    //   §4.2 第 18 行的「是否置位」列明确为「否」）。
    if ((frame_count % 600u) == 0u)
    {
        // 2026-11-28（NgxZeroCopy）：采样对象改为**本帧真正被写的输出纹理** —— zc 出向时是
        //   in.output_target，否则是池纹理 inst.output。不这样改，zc 帧会去采一张本帧压根
        //   没被写过的池纹理，得到"全零"再把结论扣在 NGX 头上（错误证据）。
        ID3D11Texture2D *out_tex = zc_output_tex(inst, in);
        const UINT sample_w = inst.zc_out_ok ? inst.dw : inst.uw;
        const UINT sample_h = inst.zc_out_ok ? inst.dh : inst.uh;
        bool tl_zero = false, br_zero = false;
        const bool tl_ok = sample_1x1_zero(ctx, out_tex, 0, 0, tl_zero);
        const bool br_ok = sample_1x1_zero(ctx, out_tex, sample_w - 1u, sample_h - 1u, br_zero);
        if (tl_ok && br_ok && tl_zero && br_zero)
        {
            // ★ 已知偏离：本行同样**不置 g_release_all**、且**可重复**
            //   （场景本身持续全黑时每 600 帧都会命中），按判据本该改 log_ngx_error_throttled。
            //   此处**有意保留** log_ngx_error 不闸门：外层已有 600 帧（约 10 秒）的天然限频，
            //   且这条是"输出无声失败"的唯一线索，排障时需要看到它是否
            //   与画面异常同步出现 —— 再叠一层计数闸门只会让因果对齐变难。
            if (inst.zc_out_ok)
            {
                // ★ zc 帧没有 CopyResource ⇒ 措辞必须换（保留 "copy fail suspect" 会把
                //   "NGX 写出了全零"说成"拷贝失败"，那是日志撒谎，§二.2）。copy=none 显式
                //   标明本帧没有拷贝这一步，避免读者按旧口径解读。
                log_ngx_error(L"ngx_out zc_zero suspect inst=0x%llX out=%ux%u fmt=%d frame=%llu copy=none",
                              static_cast<unsigned long long>(instance_key),
                              sample_w, sample_h, static_cast<int>(odesc.Format),
                              static_cast<unsigned long long>(frame_count));
            }
            else
            {
                log_ngx_error(L"ngx_out copy fail suspect inst=0x%llX out=%ux%u fmt=%d frame=%llu",
                              static_cast<unsigned long long>(instance_key),
                              sample_w, sample_h, static_cast<int>(odesc.Format),
                              static_cast<unsigned long long>(frame_count));
            }
        }
    }

    // ---- §4.2 第 20 行：首帧全黑检测（三点采样，输出 vs 输入）----
    // ★ 判据：**输出三点全零 且 输入不是三点全零** ⇒ NGX 静默降级（Success 但没出图）。
    //   只做一次（首帧），因为它要 6 次 Map，代价远超一次 Evaluate。
    if (!g_diag_first_eval_done)
    {
        g_diag_first_eval_done = true;   // 无论采样成败都只做一次，避免采样失败后每帧重试
        const UINT sample_w = inst.zc_out_ok ? inst.dw : inst.uw;
        const UINT sample_h = inst.zc_out_ok ? inst.dh : inst.uh;
        const UINT cx = sample_w / 2u, cy = sample_h / 2u;
        // 2026-11-28（NgxZeroCopy）：采样对象同上 —— 必须是本帧真正被写的那张输出纹理。
        ID3D11Texture2D *out_tex = zc_output_tex(inst, in);
        bool o1 = false, o2 = false, o3 = false;
        bool i1 = false, i2 = false, i3 = false;
        const bool out_ok = sample_1x1_zero(ctx, out_tex, 0, 0, o1)
                         && sample_1x1_zero(ctx, out_tex, cx, cy, o2)
                         && sample_1x1_zero(ctx, out_tex, sample_w - 1u, sample_h - 1u, o3);
        const bool in_ok  = sample_1x1_zero(ctx, in.color, 0, 0, i1)
                         && sample_1x1_zero(ctx, in.color, in.render_w / 2u, in.render_h / 2u, i2)
                         && sample_1x1_zero(ctx, in.color, in.render_w - 1u, in.render_h - 1u, i3);
        if (out_ok && in_ok && o1 && o2 && o3 && !(i1 && i2 && i3))
        {
            // ★ 尾部新增 zc_out=%d：判据（输出三点全零、输入不全零 ⇒ NGX 静默降级）与动作
            //   （置 g_release_all）都与 zc 无关、一字未动；加这个字段只是让复盘时能区分
            //   「NGX 写进池纹理后被我方拷丢」与「NGX 直接写进游戏纹理就是黑的」。
            log_ngx_error(L"ngx_out all_black inst=0x%llX out=%ux%u in=%ux%u zc_out=%d",
                          static_cast<unsigned long long>(instance_key),
                          sample_w, sample_h, in.render_w, in.render_h,
                          inst.zc_out_ok ? 1 : 0);
            g_release_all.store(true, std::memory_order_relaxed);
        }
    }
#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS
    return StepResult::Proceed;
}

static constexpr DispatchStepFn kDispatchSteps[] = {
    dispatch_step_passthrough, dispatch_step_prologue, dispatch_step_release_gate,
    dispatch_step_init, dispatch_step_instance, dispatch_step_pool,
    dispatch_step_zerocopy, dispatch_step_feature, dispatch_step_shaders,
    dispatch_step_inputs, dispatch_step_params, dispatch_step_eval,
};

bool dispatch(const ffx::FrameInput &in, ID3D11DeviceContext *ctx,
              std::uint64_t instance_key)
{
    DispatchContext c { in, ctx, instance_key };
    for (const DispatchStepFn fn : kDispatchSteps)
        if (fn(c) == StepResult::Stop)
            return false;
    return true;
}

// ============================================================================
// fail-open 信号（D9 两道拦截共用）
// ============================================================================
// 只读两个 std::atomic<bool>；不碰容器、不取任何锁（硬约束，见 SDS §3.3.3）。
//
// ★ 2026-11-24（T3b，决策：粘滞位独立、不置 g_release_all）：本谓词原先只表示「全局放手（g_release_all）」，
//   现在扩展为「全局放手 **或** NGX 参数袋已被证实不可用（ngxguard 的粘滞位）」。
//   两者对**调用方**的含义相同：不要再让 NGX 接管，放行原生上采样。
//
// 为什么只改这一个函数体：它是全仓**唯一**的「是否已放弃本后端」早退判断入口，
//   3 个调用点（本文件 dispatch 的第 2b 步、Dx11FsrBridge.cpp 的两道 fail-open gate）全部自动生效
//   —— 改这一处 = 三处早退同时成立，不需要（也不应该）在调用点各判一次。
//
// 为什么**不**在守卫命中时直接置 g_release_all（那是已被否决的 A 方案）：
//   ① 那会让两处 release_all reason=… 归因行**永久静默**（那两处 exchange 只在首次 0→1
//      时打印），将来真发生 shader 失败时现场就没有解释了；
//   ② 全文件 g_release_all 的 store(false) **0 处** ⇒ 0→1 不可逆，等于新增一个不可恢复的全局位；
//   ③ 本文件顶部的 include 段已有先例注释明写「复用 g_release_all 会改变它的全局放手语义」。
//   粘滞位是**独立**的 atomic（ngxguard::g_vt_guard_tripped），与全局放手语义解耦：
//   将来若要为「参数袋」加恢复能力，清一个位即可，不用碰不可逆的放手信号。
//
// 已知限制（如实记录，SDS §0.1）：粘滞位进程级、不可恢复 ⇒ 一次瞬时的厂商 DLL 异常
//   会让本进程本局永久退回原生上采样；这与 g_release_all 的既有语义一致，不是新引入的缺陷。
bool should_release_all()
{
    return g_release_all.load(std::memory_order_relaxed) || ngxguard::ngx_guard_tripped();
}

// ============================================================================
// NGX DLSS-G 共享输入 / 池快照 / pre-overlay 通知（2026-12-20 Stage B）
// ============================================================================
void set_dlssg_shared_input(bool on)
{
    g_dlssg_shared_input.store(on, std::memory_order_release);
}

bool dlssg_shared_input_enabled()
{
    return g_dlssg_shared_input.load(std::memory_order_acquire);
}

void set_dlssg_pre_overlay_notify(PreOverlayNotifyFn fn)
{
    g_dlssg_pre_overlay_cb.store(fn, std::memory_order_release);
}

bool export_pool_snapshot(DlssgPoolSnapshot &out)
{
    ComPtr<ID3D11Texture2D> old_depth;
    ComPtr<ID3D11Texture2D> old_motion;
    old_depth.Attach(out.depth.Detach());
    old_motion.Attach(out.motion.Detach());
    bool valid = false;
    {
        std::lock_guard<std::mutex> lock(g_dlssg_snap_mutex);
        out = g_dlssg_snap;
        valid = out.pool_valid;
    }
    return valid;
}

bool copy_dlssg_pool_meta(std::uint64_t &out_epoch, std::uint32_t &out_rw,
                          std::uint32_t &out_rh) noexcept
{
    std::lock_guard<std::mutex> lock(g_dlssg_snap_mutex);
    if (!g_dlssg_snap.pool_valid)
        return false;
    out_epoch = g_dlssg_snap.pool_epoch;
    out_rw = g_dlssg_snap.render_w;
    out_rh = g_dlssg_snap.render_h;
    return true;
}

bool dispatch_fused(const ffx::FrameInput &in, ID3D11DeviceContext *ctx,
                    std::uint64_t instance_key, DispatchFusionArgs *fusion)
{
    if (fusion != nullptr)
    {
        fusion->did_flip = false;
        fusion->hudless_written = false;
        fusion->did_cloth_repair = false;
    }
    struct FusionScope
    {
        DispatchFusionArgs *prev = nullptr;
        explicit FusionScope(DispatchFusionArgs *cur) noexcept
            : prev(t_active_fusion)
        {
            t_active_fusion = cur;
        }
        ~FusionScope() noexcept
        {
            t_active_fusion = prev;
        }
    } scope(fusion);
    return ngx::dispatch(in, ctx, instance_key);
}

void notify_post_dispatch_pre_overlay(ID3D11DeviceContext *context,
                                      ID3D11Texture2D *output_target)
{
    // 零开销路径：未开启 DLSS-G 共享输入时仅一次原子读早退（不取锁、不调回调）。
    if (!g_dlssg_shared_input.load(std::memory_order_acquire))
        return;
    const PreOverlayNotifyFn cb = g_dlssg_pre_overlay_cb.load(std::memory_order_acquire);
    if (cb == nullptr)
        return;
    cb(context, output_target);
}

// ============================================================================
// 进程退出期静态 ComPtr 保护（2026-12-06 M-5b）
// ============================================================================
// 由 DllMain(DLL_PROCESS_DETACH, reserved != nullptr) 调用，执行时机严格早于 MSVC CRT
// 运行文件级静态对象析构函数（~NgxInstance / ~ComPtr）。无锁、零 I/O、零 COM 调用：
// 仅将本 TU 56 个文件级 ComPtr（含 g_device 与 g_cached_ctx），NgxShaders TU 11 个 CS ComPtr（合 67 个）置空剥离
// （另含诊断 TU 13 个），由 OS 随进程退出统一回收，避免在 Loader Lock 下调用已卸载或被强停
// 线程持锁的 D3D11/驱动 Release() 引发退出挂死或崩溃。
// 不碰 g_release_all；reserved == nullptr（动态 FreeLibrary）不调用本函数，静态析构照常释放。
void detach_on_process_exit() noexcept
{
    // 1) g_inst 内 55 个 ComPtr
    //    （6 纹理 + 5 UAV + 2 SRV + 2 CB + 4 槽直写×2 + 3×4 槽输入 SRV×2 + 2×4 槽纹理 desc 缓存×1）
    (void)g_inst.color.Detach();
    (void)g_inst.depth.Detach();
    (void)g_inst.motion.Detach();
    (void)g_inst.reactive.Detach();
    (void)g_inst.output.Detach();
    (void)g_inst.color_uav.Detach();
    (void)g_inst.depth_uav.Detach();
    (void)g_inst.motion_uav.Detach();
    (void)g_inst.reactive_uav.Detach();
    (void)g_inst.depth_srv.Detach();
    (void)g_inst.output_srv.Detach();
    g_inst.depth_src_fmt = DXGI_FORMAT_UNKNOWN;
    g_inst.motion_src_fmt = DXGI_FORMAT_UNKNOWN;
    g_inst.cam_tracker.reset();
    g_inst.sr_mv_dequant_logged = false;
    g_inst.sr_cloth_repair_logged = false;
    (void)g_inst.output_pq.Detach();
    (void)g_inst.output_pq_uav.Detach();
    (void)g_inst.cb.Detach();
    (void)g_inst.motion_cb.Detach();
    // 2026-12-20（优化 A）：直写 UAV 4 槽缓存（Loader Lock 下零 COM Release，仅 Detach 剥离）
    for (DirectOutUav &entry : g_inst.direct_out_uavs)
    {
        (void)entry.src.Detach();
        (void)entry.uav.Detach();
        entry.tick = 0;
        entry.valid = false;
    }
    // 2026-12-20（照上游 a619fe2）：输入 SRV 3 组 4 槽 LRU 缓存（Loader Lock 下零 COM Release，仅 Detach 剥离）
    for (SrcSrvSlot &slot : g_inst.depth_src_srvs)
    {
        (void)slot.src.Detach();
        (void)slot.srv.Detach();
        (void)slot.stencil_srv.Detach();
        slot.stencil_tried = false;
        slot.w = 0;
        slot.h = 0;
        slot.fmt = DXGI_FORMAT_UNKNOWN;
        slot.tick = 0;
    }
    for (SrcSrvSlot &slot : g_inst.motion_src_srvs)
    {
        (void)slot.src.Detach();
        (void)slot.srv.Detach();
        slot.w = 0;
        slot.h = 0;
        slot.fmt = DXGI_FORMAT_UNKNOWN;
        slot.tick = 0;
    }
    for (SrcSrvSlot &slot : g_inst.color_src_srvs)
    {
        (void)slot.src.Detach();
        (void)slot.srv.Detach();
        slot.w = 0;
        slot.h = 0;
        slot.tick = 0;
    }
    // 2026-12-20：输入/输出纹理描述 4 槽 LRU 缓存（Loader Lock 下零 COM Release，仅 Detach 剥离）
    for (TexDescSlot &slot : g_inst.color_desc_cache)
    {
        (void)slot.tex.Detach();
        slot.desc = {};
        slot.tick = 0;
    }
    for (TexDescSlot &slot : g_inst.output_desc_cache)
    {
        (void)slot.tex.Detach();
        slot.desc = {};
        slot.tick = 0;
    }
    g_inst.color_desc_tick = 0;
    g_inst.output_desc_tick = 0;
    g_inst.depth_src_srv = nullptr;
    g_inst.motion_src_srv = nullptr;
    g_inst.color_src_srv = nullptr;
    g_inst.depth_src_tick = 0;
    g_inst.motion_src_tick = 0;
    g_inst.color_src_tick = 0;
    g_inst.depth_src_w = 0;
    g_inst.depth_src_h = 0;
    g_inst.motion_src_w = 0;
    g_inst.motion_src_h = 0;
    g_inst.color_src_w = 0;
    g_inst.color_src_h = 0;
    g_inst.output_pq_fallback_failed = false;
    g_inst.reactive_fallback_failed = false;
    g_inst.direct_out_tick = 0;
    g_inst.direct_out_logged = false;
    g_inst.direct_out_ok_logged = false;
    g_inst.last_reactive_requested = false;
    g_inst.merged_pq_logged_variant = 0;
    g_inst.uw                = 0;
    g_inst.uh                = 0;
    g_inst.downsample_needed = false;
    g_inst.pq_linear_active  = false;
    g_inst.feature           = nullptr;
    g_inst.key_valid         = false;

    // 2) NgxShaders TU 的 11 个全局 ComputeShader ComPtr
    ngxshaders::detach_on_process_exit();

    // 3) 诊断构型 GPU 计时 TU 的 13 个静态 ComPtr
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
    ngxdiag::copy_gpu_detach_on_process_exit();
#endif
    detach_upscale_ts_11_on_exit();

    // 4) 设备 ComPtr 与裸参数指针（不做任何 NGX/COM 释放调用）
    // 2026-12-20：ctx 缓存随退出仅 Detach（Loader Lock 下零 COM Release）
    (void)g_cached_ctx.Detach();
    (void)g_device.Detach();
    g_params             = nullptr;
    g_query_params       = nullptr;
    g_query_params_owned = false;
    g_inited             = false;
    g_available          = false;

    // 2026-12-20（Stage B）：DLSS-G 池快照持有的强引用（Loader Lock 下零 COM Release，仅 Detach 剥离）。
    (void)g_dlssg_snap.depth.Detach();
    (void)g_dlssg_snap.motion.Detach();
    g_dlssg_snap.pool_valid = false;
    g_dlssg_snap.pool_share_failed = false;
}

} // namespace ngx
