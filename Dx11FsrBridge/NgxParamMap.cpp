// NgxParamMap.cpp —— NGX 参数映射的纯计算实现（零 D3D / 零 NGX / 零全局）。
//
// 本文件的每一行都是**逐字搬运**，来源见每个函数上方的「重构前原文」。
// 改这里 = 改行为。若某个公式确实要改，那是另一个任务，且必须同时更新
// NgxParamMapTest.cpp 的 oracle（否则测试会立刻红 —— 这正是它存在的意义）。
//
// 行尾：LF。

#include "NgxParamMap.h"

#include <cmath>    // std::isfinite（仅 JitterOutput::valid 诊断位用）

namespace ngx_param_map
{

// ---------------------------------------------------------------------------
// a) CreateFlags
// ---------------------------------------------------------------------------
// 重构前（NgxBackend.cpp 的 build_create_flags()，§3.8.2）：
//     ev.flags   = 0;
//     if (ev.is_hdr)                              ev.flags |= IsHDR;
//                                                 ev.flags |= MVLowRes;     // ★ 恒设
//     if (ffx12::motion_vectors_jittered())       ev.flags |= MVJittered;
//     if (ffx12::depth_inverted())                ev.flags |= DepthInverted;
//
// ★ 位顺序无关（|= 可交换），但**位的集合**必须一模一样：
//   is_hdr ⇒ bit0；恒有 bit1；mv_jittered ⇒ bit2；depth_inverted ⇒ bit3。
//   重构前那行 MVLowRes 前面**没有 if**（缩进只是排版），所以它是无条件执行。
CreateFlagsOutput map_create_flags(const CreateFlagsInput &in)
{
    CreateFlagsOutput out {};
    out.flags = 0;
    if (in.is_hdr)            out.flags |= kFlagIsHdr;
                              out.flags |= kFlagMvLowRes;   // 1<<1，恒设（与重构前那行逐字对应）
    if (in.mv_jittered)       out.flags |= kFlagMvJittered;
    if (in.depth_inverted)    out.flags |= kFlagDepthInverted;
    if (in.auto_exposure)     out.flags |= kFlagAutoExposure;
    return out;
}

// ---------------------------------------------------------------------------
// b) Jitter
// ---------------------------------------------------------------------------
// 重构前（Dx11FsrBridge.cpp 的 try_fsr2_translation_draw()，jitter switch）：
//     const float use_jx = g_config.ffx12_jitter_delay ? st->prev_jx : jit_src_x;
//     const float use_jy = g_config.ffx12_jitter_delay ? st->prev_jy : jit_src_y;
//     switch (g_config.ffx12_jitter_mode)
//     {
//         case 1: sdk_in.jitter_x = use_jx * (float)sdk_in.render_w;  ... break;
//         case 2: break;   // ★ 不写 ⇒ 保留 switch 前的值
//         case 3: sdk_in.jitter_x = -(use_jx * (float)sdk_in.render_w) + 0.5f; ... break;
//         case 4: sdk_in.jitter_x = -(use_jx * (float)sdk_in.render_w); ... break;
//         case 5: sdk_in.jitter_x = 0.0f; ... break;
//         default: sdk_in.jitter_x = use_jx * (float)sdk_in.render_w - 0.5f; ... break;
//     }
//
// ★ 表达式形状逐字保留：`use * (float)W`（先乘后加/减），以及
//   `-(use * (float)W) + 0.5f`（**不是** `0.5f - use*W`；IEEE 下两者等价，
//   但保留原形状才能让"逐位等价"在代码层面一眼可审）。
JitterOutput map_jitter(const JitterInput &in)
{
    // 重构前的 use_jx / use_jy（同一 switch 之前的两行三元表达式）
    const float use_x = in.delay_one_frame ? in.prev_norm_x : in.norm_x;
    const float use_y = in.delay_one_frame ? in.prev_norm_y : in.norm_y;

    JitterOutput out {};
    switch (in.mode)
    {
        case 1: // +norm×render（无 −0.5）
            out.px = use_x * static_cast<float>(in.render_w);
            out.py = use_y * static_cast<float>(in.render_h);
            break;
        case 2: // 原样归一化（≈0，等效关 jitter）
            // ★ 旧代码是 `break;`（不赋值）。这里显式返回"未 delay 的输入"，
            //   语义等价于"switch 前的值"。调用点据此**不回写**，见 NgxParamMap.h 的说明。
            out.px = in.norm_x;
            out.py = in.norm_y;
            break;
        case 3: // −norm×render + 0.5
            out.px = -(use_x * static_cast<float>(in.render_w)) + 0.5f;
            out.py = -(use_y * static_cast<float>(in.render_h)) + 0.5f;
            break;
        case 4: // −norm×render（默认）
            out.px = -(use_x * static_cast<float>(in.render_w));
            out.py = -(use_y * static_cast<float>(in.render_h));
            break;
        case 5: // 零 jitter（诊断）
            out.px = 0.0f;
            out.py = 0.0f;
            break;
        default: // 0: +norm×render − 0.5（旧默认；也兜住一切非法 mode）
            out.px = use_x * static_cast<float>(in.render_w) - 0.5f;
            out.py = use_y * static_cast<float>(in.render_h) - 0.5f;
            break;
    }

    // 诊断位：只描述"这次计算的输入是否可用"，**不参与决策**（调用方不得据此改行为）。
    // ★ 旧代码没有这个位；它不改变任何输出，只是把"尺寸 0 / NaN"这类病态输入
    //   在测试与日志里显式化。生产路径不使用它（保持零行为变更）。
    out.valid = (in.render_w != 0) && (in.render_h != 0) &&
                std::isfinite(out.px) && std::isfinite(out.py);
    return out;
}

// ---------------------------------------------------------------------------
// c) MV scale
// ---------------------------------------------------------------------------
// 重构前（Dx11FsrBridge.cpp 的 try_fsr2_translation_draw()，motion scale 段）：
//     const float mv_sign = g_config.fsr2_positive_motion_vector_scale ? 1.0f : -1.0f;
//     sdk_in.motion_scale_x = mv_sign * (float)sdk_in.render_w * g_config.ffx12_motion_scale;
//     sdk_in.motion_scale_y = mv_sign * (float)sdk_in.render_h * g_config.ffx12_motion_scale;
//
// ★ 结合顺序 = (mv_sign * W) * scale（左结合）。改成 mv_sign * (W * scale)
//   在极端值下可能差一个 ulp ⇒ 这里**照抄左结合**。
MvScaleOutput map_mv_scale(const MvScaleInput &in)
{
    const float mv_sign = in.positive_scale ? 1.0f : -1.0f;
    MvScaleOutput out {};
    out.x = mv_sign * static_cast<float>(in.render_w) * in.motion_scale;
    out.y = mv_sign * static_cast<float>(in.render_h) * in.motion_scale;
    return out;
}

// ---------------------------------------------------------------------------
// d) Reset
// ---------------------------------------------------------------------------
// 重构前（NgxBackend.cpp 的 ngx::dispatch() 第 10 步）：
//     const int reset_val = (in.reset || inst.first) ? 1 : 0;
// ★ 逻辑或，**短路语义保留**（两个 bool 无副作用，短路与否结果相同；照抄即可）。
bool map_reset(const ResetInput &in)
{
    return in.frame_reset || in.instance_first;
}

// ---------------------------------------------------------------------------
// e) Reactive 尺寸守卫
// ---------------------------------------------------------------------------
// 重构前（NgxBackend.cpp 的 ngx::dispatch() 第 10 步，第 13 项 reactive mask）：
//     if (g_use_reactive && inst.rw >= in.render_w && inst.rh >= in.render_h)
// ★ 关系是 >=（池尺寸 **不**小于输入渲染尺寸才允许绑 mask），不是 ==。
bool reactive_size_ok(std::uint32_t pool_w, std::uint32_t pool_h,
                      std::uint32_t render_w, std::uint32_t render_h)
{
    return pool_w >= render_w && pool_h >= render_h;
}

// ---------------------------------------------------------------------------
// f) 按 NGX 报告的合法 render 尺寸区间选档（2026-11-13 新增）
// ---------------------------------------------------------------------------
// 本段**没有**「重构前原文」可抄：它是新判据，不是搬运。依据是「档位能接受的 render
// 尺寸区间由驱动/实现决定、不是比例」这条事实，以及
// third_party/ngx/nvsdk_ngx_helpers.h:65 的 NGX_DLSS_GET_OPTIMAL_SETTINGS
// （查询侧在 NgxBackend.cpp 里照那个实现重写）。
// ⇒ 本段的行为由 NgxParamMapTest.cpp 第 [10] 节的契约断言钉住，而不是 oracle 对照。
const char *perf_quality_name(int index)
{
    switch (index)
    {
    case 0:  return "MaxPerf";
    case 1:  return "Balanced";
    case 2:  return "MaxQuality";
    case 3:  return "UltraPerformance";
    case 4:  return "UltraQuality";
    case 5:  return "DLAA";
    default: return "?";
    }
}

// 上界容差 = upper / 64（整数除法，向零取整）。
// ★ 为什么下界不给容差：render 小于该档的 min 意味着「这一档放大倍率不够」，
//   正是 0xBAD00010 那类错配；对它放宽只会把错配放进来。
// ★ 为什么上界要给容差：max 是驱动按算法算出的**上界**，尺寸相差 1~2 像素时代码
//   仍能正常出图（本项目 2560x1440 下 max=... 与 render 差几个像素是常态），
//   对亚像素级超出直接判不匹配会平白丢失一个可用档位。
std::uint32_t range_upper_tolerance(std::uint32_t upper)
{
    return upper / 64u;
}

bool render_range_contains(const RenderRange &r, std::uint32_t render_w, std::uint32_t render_h)
{
    // 区间本身不可用（查询成功但字段退化）⇒ 不包含。**不能**当成"不限制"：
    // 那会让一个根本没查到的档位被选中，等于用假证据支撑选档。
    if (r.min_w == 0 || r.min_h == 0 || r.max_w == 0 || r.max_h == 0) return false;
    if (r.min_w > r.max_w || r.min_h > r.max_h) return false;
    if (render_w == 0 || render_h == 0) return false;

    const std::uint32_t tol_w = range_upper_tolerance(r.max_w);
    const std::uint32_t tol_h = range_upper_tolerance(r.max_h);
    const bool ok_w = render_w >= r.min_w && render_w <= r.max_w + tol_w;
    const bool ok_h = render_h >= r.min_h && render_h <= r.max_h + tol_h;
    return ok_w && ok_h;
}

QualityPick pick_quality_from_ranges(const RangeQuery *ranges, int count,
                                     std::uint32_t render_w, std::uint32_t render_h)
{
    QualityPick pick {};
    if (ranges == nullptr || count <= 0)
        return pick;

    // 固定优先序：只在"到 optimal 的距离完全相等"时用于打破平局。
    // 取值理由（不是随手排的）：越靠前的档画质越好、且越不容易撞上"倍率过大"的错配；
    // UltraQuality 排在 DLAA 前，是因为 DLAA 是唯一不放大的一档，把它当兜底最危险。
    static const int kTieOrder[kPerfQualityCount] = { 2, 1, 0, 3, 4, 5 };

    std::uint64_t best_dist = 0;
    bool          have_best = false;

    for (int t = 0; t < kPerfQualityCount; ++t)
    {
        const int i = kTieOrder[t];
        // ★ 这里必须是 continue **不是** break：kTieOrder 不是升序（{2,1,0,3,4,5}），
        //   一旦 count < 6 就会在第一个越界项上停下，把后面仍然有效的档位（0/1）
        //   一起跳过 —— 单测 [10] 的 "count 截断" 用例正是踩到这个。
        if (i >= count) continue;
        const RangeQuery &q = ranges[i];
        if (!q.ok) continue;                                        // 查询失败的档位不参与
        if (!render_range_contains(q.range, render_w, render_h)) continue;

        // 距离度量：两轴到 optimal 的绝对差之和（只用相对大小，不做单位换算）。
        const std::uint64_t dw = (render_w > q.range.opt_w) ? (render_w - q.range.opt_w)
                                                            : (q.range.opt_w - render_w);
        const std::uint64_t dh = (render_h > q.range.opt_h) ? (render_h - q.range.opt_h)
                                                            : (q.range.opt_h - render_h);
        const std::uint64_t dist = dw + dh;
        // 严格小于才替换 ⇒ 距离相等时**保留先出现的**（= 优先序更靠前者），结果确定。
        if (have_best && dist >= best_dist) continue;

        have_best   = true;
        best_dist   = dist;
        pick.matched = true;
        pick.index   = i;
        pick.tol_w   = range_upper_tolerance(q.range.max_w);
        pick.tol_h   = range_upper_tolerance(q.range.max_h);
    }
    return pick;
}

// ===========================================================================
// g) CreateFeature 输入 key 的相等判据
// ===========================================================================
// ★ 逐字段比较，**不是** memcmp：结构体有 padding，memcmp 会把未初始化的填充字节
//   当成输入的一部分 ⇒ 同一个 key 有时相等有时不等（随栈内容变化）。这是最隐蔽的一类
//   "判据看似成立、结论全错"（AGENTS.md §六的形态：判据本身有缺陷）。
//   ⇒ 必须一个字段一个字段比。
// ★ 顺序无所谓，但要**全部**比到：新增字段时若漏在这里，本函数会返回"相等"⇒ 该重试的
//   不重试 ⇒ 自愈失效，且没有任何报错。这就是本条存在的理由（单测钉住它）。
bool same_feature_input_key(const CreateFeatureInputKey &a, const CreateFeatureInputKey &b)
{
    return a.render_w      == b.render_w      &&
           a.render_h      == b.render_h      &&
           a.display_w     == b.display_w     &&
           a.display_h     == b.display_h     &&
           a.perf_quality  == b.perf_quality  &&
           a.render_preset == b.render_preset &&
           a.create_flags  == b.create_flags  &&
           a.color_fmt     == b.color_fmt     &&
           a.output_fmt    == b.output_fmt    &&
           a.is_hdr        == b.is_hdr;
}

// ===========================================================================
// h) 选档链
// ===========================================================================
// ---- 以下注释块自 NgxBackend.cpp 原样搬来（2026-12-01），只改三处必假/失实的措辞 ----

// 3.8.3 六档映射。一律返回 PerfQuality 枚举名，不写整数字面量（防 Ffx12CameraNear 式静默失效）。
// 本机 3840/1920 = 2.0 => 落 MaxPerf。
// ★ 比较方向**全部**是左开右闭（如 ratio > 1.3f && ratio <= 1.5f）：改任一方向都会让
//   边界上的分辨率落到相邻档，而这类差异在 4K 下看不出来、在 1080p 下会明显变糊。
//   差分夹具（NgxParamMapTest 的 30 万例）唯一目的就是钉住这些边界。
// ★ 本段原住在 NgxBackend.cpp（2026-12-01 搬到本层）：搬它的理由是那个文件不进任何
//   测试 target，判据只能靠读代码；搬到本层后由 NgxParamMapTest 逐例钉住。
//   搬移前它在后端只有 **1 个**调用点（resolve_create_quality 的兜底 lambda）。
int quality_from_ratio(std::uint32_t render_w, std::uint32_t display_w)
{
    if (render_w == 0)
        return static_cast<int>(PerfQuality::MaxPerformance);   // 防御除零

    const float ratio = static_cast<float>(display_w) / static_cast<float>(render_w);
    if (ratio > 2.0f && ratio <= 3.0f)
        return static_cast<int>(PerfQuality::UltraPerformance);
    if (ratio > 1.7f && ratio <= 2.0f)
        return static_cast<int>(PerfQuality::MaxPerformance);      // <- 本机 2.0x
    if (ratio > 1.5f && ratio <= 1.7f)
        return static_cast<int>(PerfQuality::Balanced);
    if (ratio > 1.3f && ratio <= 1.5f)
        return static_cast<int>(PerfQuality::MaxQuality);
    if (ratio > 1.0f && ratio <= 1.3f)
        return static_cast<int>(PerfQuality::UltraQuality);
    // 2026-11-13（ratio > 3.0 的档位归属）：原本落本函数末尾的 else ⇒ DLAA（不放大），
    //   改为 UltraPerformance。
    // 为什么：渲染精度 0.2（ratio 5.0）/ 0.3（ratio 3.33）的 render 尺寸低于所有档位的
    //   optimal 区间 ⇒ 区间查询必然 no_interval ⇒ 落这条回退分支。这两个倍率对应的是
    //   "极端降采样"，语义上属于最高档的 UltraPerformance，而 DLAA 是"不放大"的档位，
    //   与 3.3x / 5x 的实际倍率不符。本改动的目的是让档位与倍率的语义一致，
    //   **不是**改善画质。
    // 实测：这两个精度声明 UltraPerformance 后 create_feature 均 ok=1；与改前声明 DLAA 相比，
    //   画面观感差异很小，未做两者的 A/B 量化对比 ⇒ **画质优劣未验证**，不要据此宣称提升。
    // ★ 一条被证伪的推断：曾认为「实际倍率超出档位名义能力时 NGX 会拒绝」（0.2 需 5x、
    //   0.3 需 3.3x，而 UltraPerformance 名义 3x）。实测两者均 ok=1 ⇒ NGX 未拒绝。
    //   证据只有这两个尺寸，不要据此断言 NGX 对所有尺寸都放宽。
    if (ratio > 3.0f)
        return static_cast<int>(PerfQuality::UltraPerformance);
    // ratio <= 1.0（render >= display：原分辨率或超采样）必须留 DLAA —— 这是唯一
    //   "不放大"的档位。若与上面合并成同一个 else，会把它错选成 UltraPerformance
    //   （放大 3x），画面对不上。当前档位表最大 0.999（ratio 1.001 > 1.0）不触发，
    //   属"碰巧安全"，不是结构安全 ⇒ 两个分支必须分开。
    return static_cast<int>(PerfQuality::Dlaa);
}

// 2026-11-13（0.8~0.999 渲染精度超分失效）：UltraQuality 兜底成 MaxQuality。
// 为什么：DLSS 的 UltraQuality 对应固定 ratio ≈ 1.30，而 quality_from_ratio 把整个
//   1.0~1.3 区间都映射到它。实测这些精度（ratio = display_w / render_w）：
//   0.9 ⇒ ratio 1.11 ⇒ CreateFeature 失败，rc=0xBAD00010
//   = NVSDK_NGX_Result_FAIL_UnsupportedParameter（nvsdk_ngx_defs.h:169）
//   —— NGX 认为「声明的档位」与「实际分辨率」不符。
//   0.7 ⇒ ratio 1.43 落 MaxQuality，故不受影响，修复前后都正常。
//   （0.8 ⇒ 1.25、0.999 ⇒ 1.0016 与本条同落 UltraQuality 分支，但**未单独实测**；
//    当时它们的失败记录在另一份环境日志里，未随仓库分发。）
// 依据：上游 OptiScaler 同样在 CreateFeature 前做这一转换
//   （upscalers/dlss/DLSSFeature.cpp:254-259，PerfQualityValue == UltraQuality 无条件改 MaxQuality）。
// ★ 调用点（搬移前住在 NgxBackend.cpp，共 **2 处**，都在 resolve_create_quality 内）：
//   出口③，以及出口①② 共用的兜底 lambda（它的返回值经 create_feature 写入 PerfQualityValue）。
//   搬到本层后由 decide_create_quality 的出口①② 与 rewrite_interval_pick 共用同一份实现。
//   ★ 注意（P1-2 之后）：出口③ 的**终值**可能不经本函数改写 —— 目标档 MaxQuality 自己的
//   区间不包含当前 render 尺寸时，rewrite_interval_pick 会放弃改写、保留 picked（可能是
//   UltraQuality）。也就是说 CreateFeature 路径上 UltraQuality **仍可能**到达 NGX，这是
//   有意行为（判据见 rewrite_interval_pick 上方）。quality_from_ratio 自己的六档表未改。
//   「MaxQuality 能接受 1.0~1.5 之间的任意 ratio」是**推断**（由 quality_from_ratio 相邻两条
//   区间 1.0~1.3 与 1.3~1.5 合并得出、并经 0.9 实机验证），不是逐档实测。
//   取舍：宁可保守选低一档，也不要 CreateFeature 失败导致整场上采样失效。
// ★ 本函数必须被所有「决定写进 PerfQualityValue 的档位」的路径共用，否则期望值与实际写入值
//   不同源 ⇒ set_mismatch 误报。
// ★ 本函数**不做区间校验**：P1-2 的校验在 rewrite_interval_pick 里。保持「只看档位」的
//   单一职责，任何区间知识都不进来。
int perf_quality_for_create(int quality)
{
    const auto pq = static_cast<PerfQuality>(quality);
    if (pq == PerfQuality::UltraQuality)
        return static_cast<int>(PerfQuality::MaxQuality);
    return quality;
}

QualityRewrite rewrite_interval_pick(int picked, const RangeQuery *ranges, int count,
                                     std::uint32_t render_w, std::uint32_t render_h)
{
    QualityRewrite out {};
    out.index = perf_quality_for_create(picked);
    if (out.index == picked)
    {
        out.rewrite = "none";   // 未经改写 => 没有「改写被否证」这回事
        return out;
    }
    out.rewrite = "max_quality";

    const int target = static_cast<int>(PerfQuality::MaxQuality);
    if (ranges == nullptr || target < 0 || target >= count)
        return out;
    if (!ranges[target].ok)
        return out;             // 不知道 => 不猜，维持基线行为

    if (!render_range_contains(ranges[target].range, render_w, render_h))
    {
        out.index   = picked;    // 目标档被它自己的区间**正向否证** => 放弃改写
        out.rewrite = "skipped_target_out_of_range";
    }
    return out;
}

QualityDecision decide_create_quality(const RangeQuery *ranges, int count, int ranges_ok,
                                      std::uint32_t render_w, std::uint32_t render_h,
                                      std::uint32_t display_w)
{
    QualityDecision d {};

    if (ranges_ok == 0)
    {
        // 出口①：区间查询不可用（含显示尺寸为 0、查询对象失败两种情形）。
        // 不能瞎猜档位：回退比例表，至少保住改动前的可用性 —— 这是硬要求。
        d.path = QualityPath::ratio_query_unavailable;
        d.pq   = perf_quality_for_create(quality_from_ratio(render_w, display_w));
        return d;
    }

    const QualityPick pick = pick_quality_from_ranges(ranges, count, render_w, render_h);
    if (!pick.matched)
    {
        // 出口②：六档区间都不包含当前 render 尺寸。同样不猜，回退比例表。
        d.path = QualityPath::ratio_no_interval;
        d.pq   = perf_quality_for_create(quality_from_ratio(render_w, display_w));
        return d;
    }

    // 出口③：命中。picked 是区间查询的原始结论，pq 是过完兜底改写（含 P1-2 校验）后的终值。
    const QualityRewrite rw = rewrite_interval_pick(pick.index, ranges, count, render_w, render_h);
    d.path    = QualityPath::interval;
    d.picked  = pick.index;
    d.tol_w   = pick.tol_w;
    d.tol_h   = pick.tol_h;
    d.pq      = rw.index;
    d.rewrite = rw.rewrite;
    return d;
}

} // namespace ngx_param_map
