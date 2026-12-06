// NgxDiagCopyGpu.cpp —— 诊断构型专用的 GPU 拷贝计时（原 NgxBackend.cpp 的 S8 段，372 行）。
//
// 2026-12-04（阶段 6-3a）：整段外移成独立 TU。为什么外移：这 372 行只在诊断构型参与编译，
//   却一直挤在主 TU 里 —— 主 TU 的形状判据（T-19 等按行/按块的断言）必须逐个绕开它。
// 为什么不是「删掉」：它是排查零拷贝收益的唯一 GPU 侧口径（CPU 侧 qpc_us 只量提交开销）。
// 行为零变化：同一批 D3D 调用、同一批日志行、同一顺序（格式化串与实参逐字未动）。
// ★ release 构型：CMake 不把本文件放进源列表，且本文件整段包在 #if 内（双保险）⇒ 一行都不编译。
//   ⇒ 公共头 NgxDiagCopyGpu.h 在 release 下不声明任何符号，所有调用点必须留在 #if 内。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)

// 2026-12-04：这三项在旧位置由主 TU 的其它头「顺带」提供，外移后必须显式列出：
//   <atomic>（diag_zc_probe_output_uav 的 s_hits）、<wrl/client.h>（ComPtr）、
//   BridgeLogger.h（blog::Level —— 本 TU 的 sink 函数指针形参类型）。
// 2026-12-06：配对头放首位，以验证它自包含（此前它排在 BridgeLogger.h 之后，
//   即使头里漏 include 也会被 .cpp 的前置 include 掩盖）。
#include "NgxDiagCopyGpu.h"
#include <atomic>
#include <wrl/client.h>
#include "BridgeLogger.h"

namespace ngxdiag
{
namespace
{
// 2026-12-06：以下变量原先分别是 copy_gpu_log_impl / diag_zc_probe_output_uav_impl 的函数内 static
//   （s_window_base_stale 为本次新增），提到命名空间作用域是为了让设备级关停能把它们复位
//   （见 copy_gpu_on_device_lost_impl）。线程模型不变：这些变量只在渲染线程的 dispatch 内访问
//   （s_hits 本就是 atomic）。
std::uint64_t s_last_window_frame = 0;
bool s_window_base_stale = false;   // 设备丢失后置位：下一个窗口没有可比帧跨度，诚实报 0
const void *s_cache[4] = {nullptr, nullptr, nullptr, nullptr};
std::uint32_t s_next = 0;
std::atomic<unsigned> s_hits { 0 };

// ============================================================================
// 2026-11-28（task-22 二轮）：两条整纹理 CopyResource 的 **GPU 侧**耗时（timestamp query）
//
// ★ 为什么必须上 GPU 计时：CPU 侧 qpc_us() 量到的只是「提交命令的耗时」—— CopyResource 是
//   异步 GPU 命令，调用立即返回。同机实机实测（2026-11-28 16:36；4K 输出拷贝、153 fps
//   场景）38 个 CPU 样本 p50=0.0 µs、mean=0.76 µs、max=13 µs —— 这些数字描述的是驱动/
//   运行时的提交开销，**不是**拷贝在 GPU 上占用的时间 ⇒ 不能用它回答「这条拷贝值不值得
//   消除」。CPU 提交开销留在 ngx_in / ngx_out 的 copy_us，本行给 GPU 侧成本（带宽代价），
//   两者口径不同、不可互相替代。
//
// 设计要点（评审关注项逐条对应）：
//   ① **绝不阻塞渲染线程**：只用 D3D11_ASYNC_GETDATA_DONOTFLUSH 取结果，拿不到（S_FALSE）就
//      留到下一帧再取；不 Flush、不等待、不轮询 ⇒ 计时不会把 GPU 队列拉直。
//   ② **Disjoint 必须丢**：D3D11_QUERY_DATA_TIMESTAMP_DISJOINT.Disjoint=TRUE 表示该区间内
//      GPU 时基被重置/切换（驱动降频、设备丢失、休眠唤醒）⇒ 两个时间戳之差无意义。这类样本
//      整段丢弃并单独计数（in_disjoint/out_disjoint），不进 avg/max —— 否则一次时钟复位就能
//      把均值拉成荒谬的数。
//   ③ **不覆盖未读结果**：2 组 query 轮转；某组结果还没取回就不复用它（记 in_busy/out_busy），
//      绝不在同一组上重新 Begin（那会丢掉上一条结果）。帧率再高也只是少采几帧，不会算错。
//      ★ 判读方法：`samples` 恒 0 且 `busy` 持续增长 ⇒ 这台设备/驱动根本没把 query 跑完
//      （例如 ctx 是延迟上下文、或该划线的设备不支持时间戳）⇒ 本行不可用，不代表拷贝为 0。
//   ④ **只有诊断构建编译**：query 对象、字段名、格式串、每帧三处调用在发布构建里全部不存在。
//   ⑤ **建一次、失败即粘性放弃**：CreateQuery 在不支持时间戳的设备上会失败 ⇒ 打一条原因行
//      后彻底放弃；拷贝路径本身完全不受影响（诊断设施不许把功能带下水）。
//   ⑥ **生命周期跟设备走**：query 由设备创建，随 shutdown_all()（换设备 / 设备丢失）一起
//      Reset，绝不让旧设备的 query 到新设备上 Begin。
// ============================================================================

constexpr int kCopyGpuSets = 2;   // 每组 = TIMESTAMP_DISJOINT + 2×TIMESTAMP；2 组轮转

struct CopyGpuQuerySet
{
    Microsoft::WRL::ComPtr<ID3D11Query> disjoint;
    Microsoft::WRL::ComPtr<ID3D11Query> begin;
    Microsoft::WRL::ComPtr<ID3D11Query> end;
    bool pending = false;   // 已 End、结果还没取回；pending 期间禁止复用本组
};

// 一个方向（输入 / 输出）的计时器 + **窗口**统计（窗口 = 上一条本行到本条之间的帧数）
struct CopyGpuTimer
{
    CopyGpuQuerySet sets[kCopyGpuSets];
    int cur = -1;                          // 本帧正在写哪一组；-1 = 本帧没测
    unsigned long long win_samples  = 0;   // 窗口内**有效**样本数
    unsigned long long win_disjoint = 0;   // 窗口内因 Disjoint=TRUE 丢弃的样本数
    unsigned long long win_busy     = 0;   // 窗口内因两组都在飞而放弃测量的次数
    // 2026-11-28（NgxZeroCopy）：窗口内**跳过拷贝**的帧数。为什么必须单独计数：零拷贝生效
    //   时本方向的样本数会掉到 0，若只看 samples=0，读者要么以为"拷贝耗时降到 0"，要么以为
    //   "计时设施坏了"；有了 skip 就能直接对上"这一窗口里有多少帧压根没拷贝"（§五.6）。
    unsigned long long win_skip     = 0;
    double win_sum_us = 0.0;               // 窗口内有效样本 µs 累加（打印时才求 avg）
    double win_max_us = 0.0;               // 窗口内最大 µs
};

CopyGpuTimer g_copy_gpu_in;
CopyGpuTimer g_copy_gpu_out;
bool g_copy_gpu_ready = false;               // 12 个 query 已建好
bool g_copy_gpu_failed = false;              // 建失败/不支持 ⇒ 粘性放弃
bool g_copy_gpu_fail_logged = false;         // 原因行只打一条（进程级）
unsigned long long g_copy_gpu_freq_hz = 0;   // 最近一次读到的 GPU 时基（Hz）；换设备即清
// 2026-12-04（阶段 6-3a）：设备与日志 sink 由 ngxdiag::copy_gpu_bind 注入（设备创建成功后绑一次）。
//   为什么不直接调主 TU 的日志函数：它们在 NgxBackend.cpp 的匿名命名空间里是内部链接符号，
//   跨 TU 取不到 ⇒ 只能由调用方把函数指针传进来（sink）。
Microsoft::WRL::ComPtr<ID3D11Device> s_device;
LogCoreFn s_log_core = nullptr;
LogErrorFn s_log_err = nullptr;

// 只丢弃 query 对象与在途状态（不动「是否放弃」的粘性位、不动窗口统计）。
void copy_gpu_drop_queries()
{
    CopyGpuTimer *timers[2] = { &g_copy_gpu_in, &g_copy_gpu_out };
    for (CopyGpuTimer *t : timers)
    {
        for (int i = 0; i < kCopyGpuSets; ++i)
        {
            t->sets[i].disjoint.Reset();
            t->sets[i].begin.Reset();
            t->sets[i].end.Reset();
            t->sets[i].pending = false;
        }
        // cur 必须一起清：关停时若停在「已 Begin 未 End」的半个区间上，残留的 cur 会让下一次
        // dispatch 拿新设备的 query 去收尾旧区间（未定义行为）。
        t->cur = -1;
    }
}

// 设备级关停（shutdown_all 的「清设备」段调用）：释放 query + 复位全部设备级读数。
void copy_gpu_on_device_lost_impl()
{
    copy_gpu_drop_queries();
    g_copy_gpu_ready = false;
    g_copy_gpu_failed = false;   // 新设备值得重试一次（旧设备不支持不代表新设备不支持）
    g_copy_gpu_freq_hz = 0;      // 时基随设备/驱动变，必须清
    CopyGpuTimer *timers[2] = { &g_copy_gpu_in, &g_copy_gpu_out };
    for (CopyGpuTimer *t : timers)
    {
        // 窗口统计是设备级读数：换设备后旧样本既不可比也取不回来 ⇒ 一起清。
        t->win_samples  = 0;
        t->win_disjoint = 0;
        t->win_busy     = 0;
        t->win_skip     = 0;   // 设备级读数，随窗口统计一起清（理由同上）
        t->win_sum_us   = 0.0;
        t->win_max_us   = 0.0;
    }
    // g_copy_gpu_fail_logged 故意不清：进程级，避免每次设备重建再刷一条同样的原因行。
    // 2026-12-06：探测缓存存的是**旧设备**的纹理裸指针 —— 新设备很可能分配到同一地址，
    //   不清就会假命中并直接跳过探测，等于换设备后这条取证静默失效。
    for (const void *&slot : s_cache)
        slot = nullptr;
    s_next = 0;
    // 2026-12-06：win_* 是本函数清的（设备级），而 s_last_window_frame 是进程级 ⇒ 两者生命周期
    //   不一致，下一个窗口会把「样本已被清掉的那段帧」也算进分母。置标志让首窗口诚实报 0。
    //   ★ 这里**不**把 s_last_window_frame 清零，理由见 copy_gpu_log_impl 里的注释。
    s_window_base_stale = true;
    // s_hits 故意不清：进程级日志闸门（只打前 2 条命中），复位会让换设备后再刷一轮同类行。
    // 2026-12-04（阶段 6-3a）：设备引用也归设备级关停 —— 下次 ensure_init 成功后由 copy_gpu_bind 重绑。
    s_device.Reset();
}

// 2026-12-06（M-5b）：进程终止期（DLL_PROCESS_DETACH 且 reserved != nullptr）在 Loader Lock 下
//   无锁剥离 13 个文件级 ComPtr，避免后续静态析构触发 D3D11 IUnknown::Release()。
void copy_gpu_detach_on_process_exit_impl() noexcept
{
    CopyGpuTimer *timers[2] = { &g_copy_gpu_in, &g_copy_gpu_out };
    for (CopyGpuTimer *t : timers)
    {
        for (int i = 0; i < kCopyGpuSets; ++i)
        {
            (void)t->sets[i].disjoint.Detach();
            (void)t->sets[i].begin.Detach();
            (void)t->sets[i].end.Detach();
            t->sets[i].pending = false;
        }
        t->cur = -1;
    }
    (void)s_device.Detach();
    g_copy_gpu_ready = false;
    s_log_core = nullptr;
    s_log_err  = nullptr;
}

// 懒创建：首次进入计时路径时建 12 个 query。为什么不放进 ensure_init：query 只是诊断设施，
// 创建失败必须**只影响诊断**，绝不能牵进初始化成功判据（那会把诊断故障变成功能性故障）。
void copy_gpu_create(ID3D11Device *dev)
{
    if (g_copy_gpu_ready || g_copy_gpu_failed)
        return;
    if (dev == nullptr)
    {
        g_copy_gpu_failed = true;   // 没有设备对象就没法建 query；粘性放弃直到换设备
        return;
    }

    const D3D11_QUERY_DESC ts_desc { D3D11_QUERY_TIMESTAMP, 0 };
    const D3D11_QUERY_DESC dj_desc { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
    CopyGpuTimer *timers[2] = { &g_copy_gpu_in, &g_copy_gpu_out };
    bool ok = true;
    for (CopyGpuTimer *t : timers)
    {
        for (int i = 0; i < kCopyGpuSets && ok; ++i)
        {
            CopyGpuQuerySet &s = t->sets[i];
            ok = SUCCEEDED(dev->CreateQuery(&dj_desc, s.disjoint.GetAddressOf())) &&
                 SUCCEEDED(dev->CreateQuery(&ts_desc, s.begin.GetAddressOf())) &&
                 SUCCEEDED(dev->CreateQuery(&ts_desc, s.end.GetAddressOf()));
        }
    }
    if (!ok)
    {
        g_copy_gpu_failed = true;
        copy_gpu_drop_queries();   // 已建好的几组也一并放掉，不留半套
        if (!g_copy_gpu_fail_logged)
        {
            g_copy_gpu_fail_logged = true;
            // 2026-12-04（阶段 6-3a）：sink 未绑定（设备创建链路没走到 copy_gpu_bind）⇒ 只记状态、不打日志。
            if (s_log_core != nullptr)
                s_log_core(blog::Level::Info,
                           L"ngx_copy_gpu available=0 reason=create_query "
                           L"(正常设备上不会出现本条；拷贝路径不受影响)");
        }
        return;
    }
    g_copy_gpu_ready = true;
}

// 取回一组结果（异步、绝不阻塞）。返回 true = 这一组已经取完，可以复用。
bool copy_gpu_harvest(ID3D11DeviceContext *ctx, CopyGpuQuerySet &s, CopyGpuTimer &t)
{
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj {};
    if (ctx->GetData(s.disjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
        return false;   // GPU 还没算到 disjoint 的 End：保持 pending，下一帧再取（不丢、不覆盖）
    // Disjoint=TRUE / Frequency=0 ⇒ 该区间时基不可信 ⇒ 整段丢弃，只计数，不进 avg/max。
    if (dj.Disjoint != FALSE || dj.Frequency == 0)
    {
        ++t.win_disjoint;
        return true;
    }
    std::uint64_t t0 = 0;
    std::uint64_t t1 = 0;
    if (ctx->GetData(s.begin.Get(), &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
        ctx->GetData(s.end.Get(), &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
        return false;   // disjoint 已就绪但时间戳还没好（少见）：继续挂着，下一帧再取
    if (t1 < t0)
    {
        ++t.win_disjoint;   // 计数器回绕/异常：按不可用处理，绝不产生负值样本
        return true;
    }
    const double us = static_cast<double>(t1 - t0) * 1000000.0 / static_cast<double>(dj.Frequency);
    t.win_sum_us += us;
    if (us > t.win_max_us)
        t.win_max_us = us;
    ++t.win_samples;
    g_copy_gpu_freq_hz = dj.Frequency;
    return true;
}

// 拷贝**之前**调用：先收割上一轮结果，再挑一组空闲 query 打 Begin(disjoint) + 起始时间戳。
void copy_gpu_begin(ID3D11DeviceContext *ctx, CopyGpuTimer &t)
{
    t.cur = -1;
    if (ctx == nullptr)
        return;
    copy_gpu_create(s_device.Get());
    if (!g_copy_gpu_ready)
        return;

    for (int i = 0; i < kCopyGpuSets; ++i)
    {
        if (t.sets[i].pending && copy_gpu_harvest(ctx, t.sets[i], t))
            t.sets[i].pending = false;
    }

    int pick = -1;
    for (int i = 0; i < kCopyGpuSets; ++i)
    {
        if (!t.sets[i].pending)
        {
            pick = i;
            break;
        }
    }
    if (pick < 0)
    {
        ++t.win_busy;   // 两组都还没取回：本帧不测（绝不在未取回的组上重新 Begin）
        return;
    }
    CopyGpuQuerySet &s = t.sets[pick];
    ctx->Begin(s.disjoint.Get());
    ctx->End(s.begin.Get());   // D3D11_QUERY_TIMESTAMP 的打点方式是 End()
    t.cur = pick;
}

// 拷贝**之后**调用：打结束时间戳、结束 disjoint 区间。只在 begin 成功时配对调用。
void copy_gpu_end(ID3D11DeviceContext *ctx, CopyGpuTimer &t)
{
    if (t.cur < 0)
        return;
    CopyGpuQuerySet &s = t.sets[t.cur];
    ctx->End(s.end.Get());
    ctx->End(s.disjoint.Get());   // 顺序硬约束：disjoint 必须最后 End，否则它盖不住结束时间戳
    s.pending = true;
    t.cur = -1;
}

// 2026-11-28（NgxZeroCopy）：本帧**跳过**了整条拷贝时调用（与 begin/end 成对跳过，三者
// 不会同时出现）。只计数、**不碰 query**：没有 Begin 就没有结果可言，凭空 Begin 一组只会
// 制造"未配对区间"（那是计时设施的故障形态，不是本功能的形态）。
// ★ 本函数是 ngx_copy_gpu 行 in_skip/out_skip 的唯一来源：跳过帧的 GPU 成本**就是零**，
//   而样本数下降本身有歧义（"拷贝变快"还是"没拷"），必须有显式字段说明跳过了多少帧。
void copy_gpu_skip(CopyGpuTimer &t)
{
    ++t.win_skip;
}

// 打印窗口统计并清零（窗口 = 上一条本行到本条之间的帧数；首条 = 第 1 帧到本条）。
// ★ 口径（§五.6）：in_*/out_* 全是**窗口**计数；freq_hz 是**当前**时基；
//   samples=0 时 avg_us 无意义（打 0.0，不代表「耗时为 0」）。
// ★ 样本有 1~2 帧延迟：结果在**下一次**拷贝前才异步取回（不阻塞的代价）。
// ★ 可见性前提：本行是 Info 级 ⇒ 需 NgxLogLevel>=2 才可见（实机诊断一般用 3）；默认值 1（error）
//   时**不会**出现在日志里 —— 这是 §3.10.3 的等级口径，不是本行失效。
void copy_gpu_log_impl(std::uint64_t frame_count)
{
    // 2026-12-04（阶段 6-3a）：sink 未绑定 ⇒ 本行没有出口，直接返回（与「未初始化就不打」同口径）。
    if (s_log_core == nullptr)
        return;
    // 2026-11-28（NgxZeroCopy）：原来的守卫是 !g_copy_gpu_ready 就 return，而 query 是在
    //   **拷贝路径**上懒创建的 ⇒ 若本局从头到尾都跳过拷贝（zc 两个方向全生效），ready 永远
    //   为假、本行永远不打 ⇒ in_skip/out_skip **没有任何可观测出口**，E2 验收判据恒 0 命中。
    //   ⇒ 守卫放宽为"没有样本也没有跳过才 return"；此时 samples=0 / freq_hz=0 是诚实读数
    //   （本方向这一窗口没测过拷贝），skip 字段照常给出跳过的帧数。
    const bool any_skip = g_copy_gpu_in.win_skip != 0 || g_copy_gpu_out.win_skip != 0;
    if (!g_copy_gpu_ready && !any_skip)
        return;
    // 2026-12-06：设备丢失后 win_* 被清零，而 frame_count 是进程级（只增不减），
    //   ⇒ 本窗口没有可比帧跨度，诚实报 0 并把基线对齐到当前帧。
    //   ★ 不要改成「设备丢失时把 s_last_window_frame 清零」：那样首个窗口会等于
    //     自进程启动的总帧数，分母极大、分子极小，样本率被严重低估。
    std::uint64_t window = 0;
    if (s_window_base_stale)
    {
        // 设备丢失后：win_* 已被清零，本窗口没有可比帧跨度 ⇒ 诚实报 0（见下方 ★）。
        // 若本次因早退闸门没打出，标志保持置位，顺延到下一条真正打出的行。
        // ★ 重建后到本条日志之间若已积累异步收割样本，会出现一次性「window=0 但 in_samples>0」，
        //   属预期：说明本窗口有样本但无可比帧跨度。
        window = 0;
    }
    else if (s_last_window_frame == 0)
        window = frame_count;   // 进程首次：与改动前逐字节一致（无基线时用总帧数当窗口）
    else
        window = frame_count - s_last_window_frame;
    s_window_base_stale = false;
    s_last_window_frame = frame_count;

    double in_avg_us = 0.0;
    double out_avg_us = 0.0;
    if (g_copy_gpu_in.win_samples != 0)
        in_avg_us = g_copy_gpu_in.win_sum_us / static_cast<double>(g_copy_gpu_in.win_samples);
    if (g_copy_gpu_out.win_samples != 0)
        out_avg_us = g_copy_gpu_out.win_sum_us / static_cast<double>(g_copy_gpu_out.win_samples);

    s_log_core(blog::Level::Info,
               L"ngx_copy_gpu window=%llu in_samples=%llu in_avg_us=%.1f in_max_us=%.1f "
               L"in_disjoint=%llu in_busy=%llu out_samples=%llu out_avg_us=%.1f "
               L"out_max_us=%.1f out_disjoint=%llu out_busy=%llu in_skip=%llu "
               L"out_skip=%llu freq_hz=%llu",
               static_cast<unsigned long long>(window),
               static_cast<unsigned long long>(g_copy_gpu_in.win_samples),
               in_avg_us, g_copy_gpu_in.win_max_us,
               static_cast<unsigned long long>(g_copy_gpu_in.win_disjoint),
               static_cast<unsigned long long>(g_copy_gpu_in.win_busy),
               static_cast<unsigned long long>(g_copy_gpu_out.win_samples),
               out_avg_us, g_copy_gpu_out.win_max_us,
               static_cast<unsigned long long>(g_copy_gpu_out.win_disjoint),
               static_cast<unsigned long long>(g_copy_gpu_out.win_busy),
               static_cast<unsigned long long>(g_copy_gpu_in.win_skip),
               static_cast<unsigned long long>(g_copy_gpu_out.win_skip),
               static_cast<unsigned long long>(g_copy_gpu_freq_hz));

    CopyGpuTimer *timers[2] = { &g_copy_gpu_in, &g_copy_gpu_out };
    for (CopyGpuTimer *t : timers)
    {
        t->win_samples  = 0;
        t->win_disjoint = 0;
        t->win_busy     = 0;
        t->win_skip     = 0;
        t->win_sum_us   = 0.0;
        t->win_max_us   = 0.0;
    }
}

// 2026-11-28（NgxZeroCopy，**诊断专用取证，不改任何行为**）：输出纹理是否躺在 UAV 槽里。
// 为什么要有这条：本功能的写向保护只解除 OM（RTV/DSV）。UAV 槽是另一处绑定点 —— 若游戏在
//   dispatch 时把 in.output_target 同时绑成 UAV，NGX 再把它当 UAV 写就与游戏是两个写者写
//   同一张图（D3D11 允许同一 UAV 绑多处，但结果未定义）。目前**没有任何证据**说明会发生，
//   故这里只**记录**、不做处置：命中就说明保护范围将来可能需要扩到 UAV 槽。
// ★ D3D11 只有两个取回 UAV 绑定的入口（没有 PSGetUnorderedAccessViews，这点在首版写错、
//   由诊断构建的编译错误当场纠正）：CS 侧 CSGetUnorderedAccessViews；PS 侧的 UAV 是
//   通过 OMSetRenderTargetsAndUnorderedAccessViews 绑的，对偶取回是
//   OMGetRenderTargetsAndUnorderedAccessViews（UAV 槽从 1 开始，槽 0 与 RTV 共用）。
// ★ 只在键=1、未粘滞关闭、且该指针**最近没探过**时进入：它比 OM 查询贵（每个槽一次 GetResource），
//   不该逐帧做；而「指针变化」正是绑定集合可能变化的时刻。只探前 8 个槽（CS/OM 各有 64 个 UAV
//   槽位，探满会让这条纯取证项变贵；游戏的常用槽在低序号，命中就足以说明问题）。
// ★★ 为什么要「最近 4 个指针」而不是一个：输出纹理可能是双/多缓冲，指针每帧都变 ⇒ 单槽缓存
//   会退化成「每帧都探」。4 槽环形足以覆盖常见的双缓冲 + 偶尔切换，仍保持 O(1)。
// ★★ 命中日志必须**有计数闸门**（AGENTS.md §五.6）：命中若发生在多缓冲上会是每帧一条 Error。
//   这里只打前 2 条（`s_hits`），其余记数不打 —— 命中本身已足够说明保护范围需要扩展。
void diag_zc_probe_output_uav_impl(ID3D11DeviceContext *ctx, ID3D11Texture2D *tex,
                                   std::uint64_t instance_key)
{
    const void *probed = static_cast<const void *>(tex);
    if (ctx == nullptr || tex == nullptr)
        return;
    for (const void *seen : s_cache)
    {
        if (seen == probed)
            return;
    }
    s_cache[s_next] = probed;
    s_next = (s_next + 1u) % 4u;

    // 命中判定的小工具：数一个视图数组里指向 tex 的项数，并**全部 Release**（取回接口
    //   给每个返回的视图都 AddRef 一次；漏一个就是每次探测泄漏一个引用计数）。
    const auto count_hits = [tex](ID3D11UnorderedAccessView *const *views, UINT n) -> UINT
    {
        UINT hits = 0;
        for (UINT i = 0; i < n; ++i)
        {
            ID3D11UnorderedAccessView *v = views[i];
            if (v == nullptr)
                continue;
            ID3D11Resource *res = nullptr;
            v->GetResource(&res);
            if (res != nullptr && res == static_cast<ID3D11Resource *>(tex))
                ++hits;
            if (res != nullptr)
                res->Release();
            v->Release();
        }
        return hits;
    };

    // CS 侧：UAV 槽 0..7
    ID3D11UnorderedAccessView *cs_views[8] {};
    ctx->CSGetUnorderedAccessViews(0, 8, cs_views);
    const UINT hit_cs = count_hits(cs_views, 8);

    // OM（PS）侧：UAV 槽从 1 开始 ⇒ 取 1..7 共 7 个；同时取回 RTV 槽 0 与 DSV（必须逐个 Release）。
    ID3D11RenderTargetView *rtv0[1] {};
    ID3D11DepthStencilView *dsv = nullptr;
    ID3D11UnorderedAccessView *om_views[7] {};
    ctx->OMGetRenderTargetsAndUnorderedAccessViews(1, rtv0, &dsv, 1, 7, om_views);
    const UINT hit_ps = count_hits(om_views, 7);
    if (rtv0[0] != nullptr)
        rtv0[0]->Release();
    if (dsv != nullptr)
        dsv->Release();

    if (hit_cs != 0 || hit_ps != 0)
    {
        // 前 2 条必打（首现留证），之后只计数不打（§五.6：诊断行不能逐帧刷屏）。
        if (s_hits.fetch_add(1, std::memory_order_relaxed) < 2u)
        {
            if (s_log_err != nullptr)
                s_log_err(L"ngx_zero_copy uav_hit cs=%u om=%u inst=0x%llX", hit_cs, hit_ps,
                          static_cast<unsigned long long>(instance_key));
        }
    }
}
} // namespace

// ============================================================================
// 公开接口（NgxDiagCopyGpu.h）：主 TU 只调这一层，实现全在本 TU 的匿名命名空间里。
//   copy_gpu_bind 必须在设备创建成功、g_device 赋值**之后**调用（见 NgxBackend.cpp）。
// ============================================================================
void copy_gpu_bind(ID3D11Device *dev, LogCoreFn core, LogErrorFn err)
{
    s_device = dev;   // ComPtr::operator= 即 AddRef；设备丢失时由 copy_gpu_on_device_lost 释放
    s_log_core = core;
    s_log_err = err;
}

void copy_gpu_on_device_lost()
{
    copy_gpu_on_device_lost_impl();
}

void copy_gpu_begin_input(ID3D11DeviceContext *ctx)
{
    copy_gpu_begin(ctx, g_copy_gpu_in);
}

void copy_gpu_end_input(ID3D11DeviceContext *ctx)
{
    copy_gpu_end(ctx, g_copy_gpu_in);
}

void copy_gpu_skip_input()
{
    copy_gpu_skip(g_copy_gpu_in);
}

void copy_gpu_begin_output(ID3D11DeviceContext *ctx)
{
    copy_gpu_begin(ctx, g_copy_gpu_out);
}

void copy_gpu_end_output(ID3D11DeviceContext *ctx)
{
    copy_gpu_end(ctx, g_copy_gpu_out);
}

void copy_gpu_skip_output()
{
    copy_gpu_skip(g_copy_gpu_out);
}

void copy_gpu_log(std::uint64_t frame_count)
{
    copy_gpu_log_impl(frame_count);
}

void diag_zc_probe_output_uav(ID3D11DeviceContext *ctx, ID3D11Texture2D *tex,
                              std::uint64_t instance_key)
{
    diag_zc_probe_output_uav_impl(ctx, tex, instance_key);
}

void copy_gpu_detach_on_process_exit() noexcept
{
    copy_gpu_detach_on_process_exit_impl();
}
} // namespace ngxdiag

#endif // DX11FSRBRIDGE_ENABLE_DIAGNOSTICS
