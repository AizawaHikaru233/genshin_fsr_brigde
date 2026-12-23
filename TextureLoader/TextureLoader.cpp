// SPDX-License-Identifier: GPL-3.0-or-later
// TextureLoader.cpp — 独立轻量 D3D11 纹理替换 DLL。
//
// 设计目标（相对完整 3DMigoto proxy 的精简重实现）：
//   * 不包装整个 ID3D11Device/Context vtable，只 hook 两个点：
//       - ID3D11Device::CreateTexture2D            → 用 3DMigoto 兼容哈希算出纹理 hash
//       - ID3D11DeviceContext::PSSetShaderResources → 绑定时按 hash 匹配 [TextureOverride]
//   * 因此与 ReShade / Dx11FsrBridge（各自 hook 渲染链/FSR）可共存。
//   * 哈希算法与 GIMI(texture_hash=0) 逐字一致，可匹配 Texture++ 自带的
//     [TextureOverride] hash= 与 [Resource] filename= 映射表。
//
// 许可证：GPL-3.0-or-later。哈希算法移植自 bo3b/3Dmigoto (GPL-3.0)，
// 见 LICENSE.GPL.txt 与 NOTICE.md；crc32c 为 Mark Adler / Robert Vazan 作品。

#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_4.h>
#include <cstdint>
#include <cstdio>
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "log.h"
#include "texture_hash.h"
#include "mod_ini.h"
#include "dds_loader.h"
#include "gdds_interop.h"

#include "detours.h"
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

namespace
{

// ---------------------------------------------------------------------------
// 全局状态
// ---------------------------------------------------------------------------

std::mutex g_lock;                  // 写锁：登记/释放/建 SRV（低频）
ID3D11Device *g_device = nullptr;
ID3D11DeviceContext *g_context = nullptr;

// 渲染线程延迟释放队列：所有非渲染线程（替换跟踪回调/显存监控/异步加载）
// 不得直接 Release D3D11 对象——AMD 驱动 worker 可能在对象释放后仍引用
// （快速切换角色时崩溃现场 amdxx64 + RIP=垃圾地址 = 驱动内 UAF）。统一入队，
// 由渲染线程在 SetShaderResources hook 入口批量释放（与游戏提交串行）。
//
// ⚠️ 竞态修复：旧实现用 `g_pendingCount` 与队列**分离**维护——
//   QueueRelease：{ 加锁 push_back } 解锁；然后 InterlockedIncrement(count)
//   FlushPendingRelease：先读 count，为 0 就 return；否则锁内 swap、再 count=0
// 中间那段"解锁之后、自增之前"的窗口里，Flush 可能：
//   - 读到 count==0 直接返回（刚 push 的对象留在队列里，本次不释放，尚可等下次）
//   - 更糟：读到非 0 → swap 拿到队列 → 把 count 置 0；此时并发的 QueueRelease
//     已 push 完但**还没自增** → 该对象被 swap 走却没计入任何计数，而随后那次
//     InterlockedIncrement 让 count 变成 1 而队列**实际为空** → 计数与队列永久失配，
//     后续 Flush 反复进入却拿到空 batch，对象**永不释放**（泄漏）。
//
// 修复分两层：
// 1) **计数器移除**，队列本身成为唯一真相（判空与取走在同一把锁内，不可能失配）。
// 2) `g_pendingMaybe` 只做**无锁门闩**，用于恢复热路径快速返回：
//    FlushPendingRelease 由 SetShaderResources 钩子入口**每次调用**，若每次都加解锁
//    会带来可测开销（实测约 2~3%）。门闩的语义是"**可能**有排队项"——
//    producer 在**入队之前**先置位（exchange），consumer 在锁内 swap 后才清位，
//    因此不存在"漏看"：只要队列里真有东西，门闩必然已置位。
//    代价仅是偶尔多进一次锁拿到空 batch（无害）。这与旧实现"计数器可能与队列失配"
//    有本质区别：门闩是**保守方向**的近似（宁可真、不可漏），不会导致泄漏。
std::mutex g_pendingMutex;
std::deque<IUnknown *> g_pendingRelease;
std::atomic<bool> g_pendingMaybe{false};

static void QueueRelease(IUnknown *obj)
{
    if (!obj)
        return;
    // 先置门闩再入队：保证 consumer 只要能看到队列非空，就一定也能看到门闩。
    g_pendingMaybe.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lk(g_pendingMutex);
    g_pendingRelease.push_back(obj);
}

// 渲染线程调用：释放所有排队对象。判空与取走在同一锁内，无失配窗口。
static void FlushPendingRelease()
{
    // 快速路径：门闩未置位 ⇒ 队列必空（见上方语义说明），零成本返回。
    if (!g_pendingMaybe.load(std::memory_order_acquire))
        return;
    std::deque<IUnknown *> batch;
    {
        std::lock_guard<std::mutex> lk(g_pendingMutex);
        if (g_pendingRelease.empty())
            return;
        batch.swap(g_pendingRelease);
        // swap 之后队列已空 → 清门闩（在锁内，避免与 producer 的置位交错）
        g_pendingMaybe.store(false, std::memory_order_release);
    }
    // 锁外释放：Release 可能回调进 D3D/驱动，持锁会放大争用。
    for (IUnknown *obj : batch)
        obj->Release();
}

// 快速命中表已由 g_replacements 本身承担（find 即判定"是否有替换"），
// 无需独立集合——慢路径一次 g_lock find 同时完成"有无条目/是否需重载/取缓存"。

// 活跃替换资源：紧凑数组（写低频：纹理创建/销毁；读高频：绑定热路径）。
// 用固定数组替代 unordered_set：读时无锁线性扫 [0, count)，count = 实际存活数
// （几十~几百项 ~20ns），消除共享锁开销和 unordered_set 并发读写 UB。
// 写方（ActiveAdd/ActiveRemove）用专用互斥锁串行，读方无锁：
//   - 追加：先写槽位再发布 count（读者可能短暂漏看新项 → 走慢路径，无害）
//   - 移除：swap-remove 保持紧凑，再递减 count（读者最多多扫一个旧槽，只比
//     指针不解引用，无害）
// 纹理销毁后指针残留无害：销毁的 res 不会被游戏再绑定；地址被复用时慢路径
// 会因 GetResourceHash 查不到而跳过（只多走慢路径，不产生错误替换）。
const int kMaxActiveResources = 4096;
std::atomic<ID3D11Resource *> g_activeArr[kMaxActiveResources] = {};
std::atomic<long> g_activeCount{0}; // 存活条目数（写方持锁更新；读方 acquire 读）
std::mutex g_activeMutex;           // 写互斥（低频）；读方不取锁

// 满员丢弃计数（2026-09-22）：原实现在写满时**静默 return** ——
// 一旦真的写满，新资源再也无法登记，替换会**静默失效而日志毫无痕迹**。
// 这是最难查的一类故障，必须留下证据。
std::atomic<long> g_activeOverflow{0};
std::atomic<long> g_repSrvOverflow{0};

// 私有数据写入失败计数（2026-11-23）：与 g_activeOverflow 同型 —— 都是「静默失效」的取证点。
//   g_hashSetFail      = SetResourceHash() 的 SetPrivateData(TL_HASH_GUID) 失败次数【累计】
//   g_trackerAttachFail = SetPrivateDataInterface(TL_TRACKER_GUID) 失败次数【累计】
// 正常机器上两者恒为 0；一旦非 0，说明该纹理的替换会失效（后果见 HookCreateTexture2D 内两处分支），
// 而在此之前这类失败**不打任何日志**、[stat] 里也没有痕迹。
// 打日志一律走「首次 + 每 1024 次」限流（同 ActiveAdd）：热路径每行 fflush 会拖住渲染线程。
std::atomic<long> g_hashSetFail{0};
std::atomic<long> g_trackerAttachFail{0};

static void ActiveAdd(ID3D11Resource *res)
{
    if (!res)
        return;
    std::lock_guard<std::mutex> lk(g_activeMutex);
    long n = g_activeCount.load(std::memory_order_relaxed);
    if (n >= kMaxActiveResources)
    {
        // 满：计数 + 限流告警（首次与每 1024 次）—— 见 g_activeOverflow 的说明
        const long dropped = ++g_activeOverflow;
        if (dropped == 1 || (dropped % 1024) == 0)
            TL_LOG(L"[warn] activeArr full (%d) — replacement silently misses; dropped=%ld",
                   kMaxActiveResources, dropped);
        return;
    }
    g_activeArr[n].store(res, std::memory_order_release); // 先写槽位
    g_activeCount.store(n + 1, std::memory_order_release); // 后发布 count
}

// 原纹理销毁时移除（swap-remove 保持紧凑；比较不解引用，同地址复用由慢路径兜底）
static void ActiveRemove(ID3D11Resource *res)
{
    if (!res)
        return;
    // 2026-12-22（docs/OPEN-ISSUES.md §22，对应 GitHub issue #29）：终态槽位在混合批次里每次绑定都会再走一次移除路径；
    // 活跃集已空时用 acquire 读直接返回，避免为已移除的 slot 反复取 g_activeMutex。
    if (g_activeCount.load(std::memory_order_acquire) <= 0)
        return;
    std::lock_guard<std::mutex> lk(g_activeMutex);
    long n = g_activeCount.load(std::memory_order_relaxed);
    if (n <= 0)
        return;
    for (long i = 0; i < n; i++) {
        if (g_activeArr[i].load(std::memory_order_relaxed) == res) {
            g_activeArr[i].store(g_activeArr[n - 1].load(std::memory_order_relaxed),
                                 std::memory_order_relaxed);
            g_activeArr[n - 1].store(nullptr, std::memory_order_relaxed);
            g_activeCount.store(n - 1, std::memory_order_release);
            return;
        }
    }
}
static bool ActiveContains(ID3D11Resource *res)
{
    long n = g_activeCount.load(std::memory_order_acquire);
    if (n > kMaxActiveResources)
        n = kMaxActiveResources;
    for (long i = 0; i < n; i++) {
        if (g_activeArr[i].load(std::memory_order_acquire) == res)
            return true;
    }
    return false;
}

// 替换 SRV 快速判定数组：绑定热路径先比 SRV 指针——命中说明该视图就是
// 替换视图（其资源不在 activeArr），无需 GetResource/ActiveContains，直接透传。
// 与 g_activeArr 同模式：写低频（SRV 创建/释放）互斥串行，读高频无锁扫。
const int kMaxReplacementSrvs = 4096;
std::atomic<ID3D11ShaderResourceView *> g_repSrvArr[kMaxReplacementSrvs] = {};
std::atomic<long> g_repSrvCount{0};
std::mutex g_repSrvMutex;

static void RepSrvAdd(ID3D11ShaderResourceView *srv)
{
    if (!srv)
        return;
    std::lock_guard<std::mutex> lk(g_repSrvMutex);
    long n = g_repSrvCount.load(std::memory_order_relaxed);
    if (n >= kMaxReplacementSrvs)
    {
        // 满：计数 + 限流告警（同 ActiveAdd —— 静默丢弃会让替换无声失效）
        const long dropped = ++g_repSrvOverflow;
        if (dropped == 1 || (dropped % 1024) == 0)
            TL_LOG(L"[warn] repSrvArr full (%d) — bound-SRV fast path degrades; dropped=%ld",
                   kMaxReplacementSrvs, dropped);
        return;
    }
    g_repSrvArr[n].store(srv, std::memory_order_release);
    g_repSrvCount.store(n + 1, std::memory_order_release);
}
static void RepSrvRemove(ID3D11ShaderResourceView *srv)
{
    if (!srv)
        return;
    std::lock_guard<std::mutex> lk(g_repSrvMutex);
    long n = g_repSrvCount.load(std::memory_order_relaxed);
    for (long i = 0; i < n; i++) {
        if (g_repSrvArr[i].load(std::memory_order_relaxed) == srv) {
            g_repSrvArr[i].store(g_repSrvArr[n - 1].load(std::memory_order_relaxed),
                                 std::memory_order_relaxed);
            g_repSrvArr[n - 1].store(nullptr, std::memory_order_relaxed);
            g_repSrvCount.store(n - 1, std::memory_order_release);
            return;
        }
    }
}
static bool RepSrvContains(ID3D11ShaderResourceView *srv)
{
    long n = g_repSrvCount.load(std::memory_order_acquire);
    if (n > kMaxReplacementSrvs)
        n = kMaxReplacementSrvs;
    for (long i = 0; i < n; i++) {
        if (g_repSrvArr[i].load(std::memory_order_acquire) == srv)
            return true;
    }
    return false;
}

// 异步替换纹理加载：切换角色/加载场景时会瞬间命中大量纹理，若在渲染线程
// 同步加载（磁盘 IO + 建纹理）会造成帧时间尖峰。D3D11 device 方法线程安全，
// 因此把加载丢给后台线程，渲染线程只做轻量登记。
//
// 双队列 + 双线程（GDDS / DDS 互不干扰）：
//   - GDDS 加载走 DirectStorage GPU 解压（大纹理 8-128MB，单任务耗时高）
//   - DDS 走 CPU 磁盘加载（小纹理，低延迟）
//   两者各自独立消费，大 GDDS 任务不再阻塞 DDS 小纹理；登记/淘汰仍共享 g_lock。
struct AsyncLoadTask {
    uint32_t hash;
    std::wstring path;
    const TextureLoaderEntry *loader = nullptr; // 入队时选定（替代消费时扩展名判断）
    ID3D11Device *device = nullptr;             // 目标 D3D11 设备（入队 AddRef，消费/退出 Release）
};
std::mutex g_loadMutex;
std::condition_variable g_loadCv[2];
std::deque<AsyncLoadTask> g_loadQueue[2];
std::unordered_set<uint32_t> g_inflight; // 已出队正在加载的 hash（防在途重复加载）

// ---- 停机协作 ----------------------------------------------------------
// ⚠️ 旧实现的两个后台线程（AsyncLoadThread / VramMonitorThread）**没有退出条件**，
// 且 DLL_PROCESS_DETACH 既不停线程也不 DetourDetach —— 卸载时它们可能仍在
// ExecuteLoadTask 里访问已释放的替换缓存（下面的 detach 会清空 g_replacements），
// 属于 use-after-free。这里加显式停机信号 + 线程句柄，detach 时先停后清。
std::atomic<bool> g_shutdownRequested{ false };
HANDLE g_loadThread[2] = { nullptr, nullptr };
HANDLE g_vramThread = nullptr;
HANDLE g_bootstrapThread = nullptr;
bool g_loadThreadRunning[2] = {false, false};
// 协作退出计数：线程离开工作循环即递增，不等线程完成 loader detach。DllMain 持 loader lock
// 等待 CreateThread 的句柄会被其他 DLL 的 THREAD_DETACH 阻塞（集成测试实测每个等满 3s）。
std::atomic<int> g_workerExited{ 0 };

// 前置声明（定义在 HookCreateTexture2D 之后，同步/异步共用）
static void ExecuteLoadTask(const AsyncLoadTask &task);

// 2026-12-22：async_load=2 两阶段流水线（定义见 ExecuteLoadTask 前）。
struct PipelineTask;
static void EnqueuePipelineLoad(AsyncLoadTask &&task, ID3D11Device *device, bool gpu_wanted);
static void PumpPipelineOnRenderThread();

// 加载器注册表（扩展名 → 实现；nullptr 条目为默认 DDS 兜底）
static const TextureLoaderEntry g_loaders[] = {
    {L"gdds", ::tloader_gdds::LoadGddsTextureEntry},
    {L"dds", LoadDdsTexture},
    {nullptr, LoadDdsTexture}, // 默认兜底：未注册扩展名走 CPU DDS
};

// ⚠️ 2026-09-22：判断"是不是 GDDS 加载器"必须按**加载器函数**，
// 不能按 `&g_loaders[0]` 下标。
//
// 原实现两处都用下标 0 认 GDDS。一旦调整注册表顺序、或在 GDDS 之前插入
// 新加载器，判定就会**静默错位** —— 把 DDS 当成 GDDS（于是 DDS 被
// `gdds_enabled=0`/`Failed()` 误拦，替换整体失效），或反之（GDDS 任务
// 投进 DDS 队列）。两种都很难从日志看出来。
// 按函数指针判定与顺序无关：默认兜底项用的也是 LoadDdsTexture，所以
// `load == LoadGddsTextureEntry` 唯一标识 GDDS。
static bool IsGddsLoader(const TextureLoaderEntry *entry)
{
    return entry != nullptr && entry->load == ::tloader_gdds::LoadGddsTextureEntry;
}

// 入队：选定加载器并按类型投递到对应队列
static void EnqueueLoad(uint32_t hash, std::wstring path, ID3D11Device *device,
                        bool gpu_wanted = true)
{
    if (!device)
        device = g_device;
    if (!device)
        return;
    AsyncLoadTask lt;
    lt.hash = hash;
    lt.path = std::move(path);
    lt.loader = SelectTextureLoader(lt.path.c_str(), g_loaders,
                                    _countof(g_loaders));
    if (!lt.loader)
        return; // 无匹配且无默认（注册表为空）——不可能，兜底恒存在
    // GDDS 失败终态隔离：DirectStorage 不可用时 GDDS 任务不再入队，
    // 避免队列堆积与 [fail] 刷屏——DDS 路径完全不受影响。
    // gdds_enabled=0：配置禁用 GDDS（N 卡驱动缺陷规避等场景），.gdds 直接跳过。
    // 2026-09-22：改用 IsGddsLoader 判定，不再依赖注册表下标。
    const bool is_gdds = IsGddsLoader(lt.loader);
    if (is_gdds &&
        (!::tloader::g_gdds_enabled || ::tloader_gdds::Failed()))
        return;
    // 2026-12-22：两阶段流水线。创建时 gpu_wanted=false（DDS 仅后台预取，GDDS 只登记）；
    // 首次绑定以 gpu_wanted=true 再入，才启动 GPU 上传/解压。
    if (::tloader::g_async_load == 2) {
        EnqueuePipelineLoad(std::move(lt), device, gpu_wanted);
        return;
    }
    // 同步模式（async_load=0）：渲染线程直接执行加载——与 3DMigoto/旧版一致，
    // D3D11 纹理创建在渲染线程（规避 NVIDIA 驱动对后台线程建纹理的缺陷）。
    if (!::tloader::g_async_load) {
        lt.device = device;
        lt.device->AddRef();
        ExecuteLoadTask(lt);
        lt.device->Release();
        return;
    }
    int q = is_gdds ? 0 : 1; // 0=GDDS 1=DDS
    {
        std::lock_guard<std::mutex> lk(g_loadMutex);
        // 去重（含在途）：同 hash 已在队列（未消费）或正在加载（已出队）时
        // 不再入队——快速切角色时同一纹理被反复创建，避免队列堆积、重复
        // 唤醒与重复加载（消费端/登记端仍有兜底检查）。
        if (g_inflight.count(hash))
            return;
        for (const auto &t : g_loadQueue[q]) {
            if (t.hash == hash)
                return;
        }
        lt.device = device;
        lt.device->AddRef();
        g_loadQueue[q].push_back(std::move(lt));
    }
    g_loadCv[q].notify_one();
}

// resource -> 3DMigoto 兼容 hash（CreateTexture2D 时填充）
// 注意：不用裸指针 map（资源销毁后地址可能被复用导致错误替换），
// 改为通过 ID3D11Resource::SetPrivateData 把 hash 挂在资源本身上，随资源消亡。
// 替换纹理/SRV 缓存**全局持久化**（与 3DMigoto CustomResource 同策略）：
// 原纹理销毁只减 refcount，不释放替换缓存——同 hash 再创建直接复用，避免
// 反复重载与释放（NVIDIA 驱动对释放路径敏感）。显存压力时由 VramMonitor
// 淘汰（释放 texture/srv 保留条目，命中时重新加载），进程退出时统一释放。
// ---------------------------------------------------------------------------
// 2026-12-21（issue #29）：加载失败 / max_texture_side 跳过的设备级终态
// ---------------------------------------------------------------------------
// 本机复现（E2）：3345 个 .dds 临时改名 .gdds 后 48.704 秒 230,308 条 [fail]
// hr=0x80070002（27 个 hash，均 4,728.7/s，峰 6,715/s，日志 41,461,212 B），
// [HIT]=0、[srv]=0。失败只打日志、texture 仍为 nullptr ⇒ need_load / need_reload
// 每次都再 EnqueueLoad（当时 NVIDIA 下 async_load 自动改为 0 → 渲染线程同步重试；本 PR 后默认 2 流水线）。
// 终态按 (hash, device) 记：一台设备的失败不能挡住另一台；成功/无状态即无条目。
// 裸指针只做身份比较（同 owner_device：不 AddRef、不解引用）；设备销毁后地址被复用
// 可能误挡新设备，属已知风险，沿用既有约定。
enum class LoadState : uint8_t
{
    None = 0,
    Failed = 1,
    Skipped = 2,
};
struct DeviceLoadState
{
    ID3D11Device *device;
    LoadState state;
};
struct ReplacementEntry {
    ID3D11Texture2D *texture = nullptr;          // 替换纹理（缓存持有）
    ID3D11ShaderResourceView *srv = nullptr;     // 替换 SRV（缓存持有）
    ID3D11Device *owner_device = nullptr;        // 创建 texture/srv 所属设备（指针身份比对，防跨设备绑定）
    uint32_t refcount = 0;                        // 活跃原纹理数
    uint64_t last_used = 0;                       // 最近绑定命中时间（GetTickCount64）
    uint64_t mem_bytes = 0;                       // 估算显存占用（纹理大小）
    uint64_t ready_fence = 0;                      // GDDS 完成 fence 值（0=非 GDDS/已等待）
    DXGI_FORMAT original_format = DXGI_FORMAT_UNKNOWN; // 游戏原纹理格式（CreateTexture2D 时记录）
    DXGI_FORMAT concrete_format = DXGI_FORMAT_UNKNOWN; // 替换纹理原始具体格式（供 TYPELESS 纹理回退视图用）
    UINT original_mips = 0;                       // 游戏原纹理 mip 数（0=未知）
    std::vector<DeviceLoadState> load_states;    // 只记非 None 的 (hash, device) 终态（2026-12-21 issue #29）
};
std::unordered_map<uint32_t, ReplacementEntry> g_replacements;

// 以下 helper 只做指针比较（同 owner_device：不 AddRef、不解引用）。
// dev == nullptr 表示无法识别设备：Find 返回 None、Blocked 返回 false，让原逻辑照走
// （EnqueueLoad 用 g_device 兜底，ExecuteLoadTask 再按实际 dev 判）。
static LoadState FindLoadState(const ReplacementEntry &e, ID3D11Device *dev)
{
    if (!dev)
        return LoadState::None;
    for (const auto &ls : e.load_states)
    {
        if (ls.device == dev)
            return ls.state;
    }
    return LoadState::None;
}
static bool LoadStateBlocksDevice(const ReplacementEntry &e, ID3D11Device *dev)
{
    return FindLoadState(e, dev) != LoadState::None;
}
// state == None → 删除该 dev 的条目（只清当前设备，不抹掉别的设备）；
// 否则更新/插入该 dev 的 state。无状态/成功即无条目。
static void SetLoadState(ReplacementEntry &e, ID3D11Device *dev, LoadState state)
{
    if (!dev)
        return;
    for (auto it = e.load_states.begin(); it != e.load_states.end(); ++it)
    {
        if (it->device == dev)
        {
            if (state == LoadState::None)
                e.load_states.erase(it);
            else
                it->state = state;
            return;
        }
    }
    if (state != LoadState::None)
        e.load_states.push_back({dev, state});
}
// 2026-12-22：两阶段流水线状态。所有队列与 gpu_wanted 均由 g_pipeMutex 保护；
// D3D11 纹理创建/上传只在渲染线程 Pump 中执行，后台线程只读文件/等待 DS 完成。
const size_t kPipelineDdsPrefetchMax = 4;
const size_t kPipelineGddsMaxInFlight = 2;
struct PipelineTask
{
    AsyncLoadTask base;
    bool is_gdds = false;
    bool gpu_wanted = false;
    bool dds_queued = false;
    bool worker_done = false;
    HRESULT read_hr = E_FAIL;
    double read_ms = 0.0;
    double submit_ms = 0.0;
    double wait_ms = 0.0;
    std::vector<uint8_t> bytes;
    tloader_gdds::GddsJob *job = nullptr;
};
struct PipelineKey
{
    uint32_t hash = 0;
    ID3D11Device *device = nullptr;
    bool operator==(const PipelineKey &o) const noexcept
    {
        return hash == o.hash && device == o.device;
    }
};
struct PipelineKeyHash
{
    size_t operator()(const PipelineKey &k) const noexcept
    {
        const size_t h = std::hash<uint32_t>{}(k.hash);
        const size_t d = std::hash<uintptr_t>{}(reinterpret_cast<uintptr_t>(k.device));
        return h ^ (d + 0x9e3779b9u + (h << 6) + (h >> 2));
    }
};
std::mutex g_pipeMutex;
std::condition_variable g_pipeDdsCv;
std::condition_variable g_pipeGddsCv;
// 2026-12-23：流水线任务按 (hash, device) 隔离，避免第二台 D3D11 设备复用另一台设备的
// 在途任务/纹理；与 g_replacements 的 owner_device 语义对齐。
std::unordered_map<PipelineKey, std::shared_ptr<PipelineTask>, PipelineKeyHash> g_pipeTasks;
std::deque<std::shared_ptr<PipelineTask>> g_pipeDdsInput;
std::deque<std::shared_ptr<PipelineTask>> g_pipeDdsReady;
std::deque<std::shared_ptr<PipelineTask>> g_pipeGddsPending;
std::deque<std::shared_ptr<PipelineTask>> g_pipeGddsWait;
std::deque<std::shared_ptr<PipelineTask>> g_pipeGddsDone;
std::atomic<bool> g_pipeMaybe{ false };
size_t g_pipeDdsBuffered = 0;
size_t g_pipeGddsActive = 0;

// 2026-12-23（Review 2）：预取配额满时按 FIFO 丢弃最老的「未被绑定请求」DDS 预取缓冲，
// 优先回收已完成（g_pipeDdsReady）的字节，其次回收尚未出队（g_pipeDdsInput）的任务；
// 在途读取中的任务不在这里驱逐。被驱逐任务从 g_pipeTasks 删除并释放 device 引用，
// 之后首次绑定会重新创建 wanted 任务并补投。必须在持 g_pipeMutex 时调用。
static std::shared_ptr<PipelineTask> EvictOldestUnwantedDdsLocked()
{
    auto erase_task = [](std::shared_ptr<PipelineTask> &task) {
        if (!task)
            return;
        PipelineKey key{task->base.hash, task->base.device};
        auto it = g_pipeTasks.find(key);
        if (it != g_pipeTasks.end() && it->second == task)
            g_pipeTasks.erase(it);
        if (g_pipeDdsBuffered > 0)
            --g_pipeDdsBuffered;
        task->dds_queued = false;
        task->worker_done = false;
    };
    for (auto it = g_pipeDdsReady.begin(); it != g_pipeDdsReady.end(); ++it)
    {
        if ((*it)->gpu_wanted)
            continue;
        auto task = *it;
        g_pipeDdsReady.erase(it);
        erase_task(task);
        return task;
    }
    for (auto it = g_pipeDdsInput.begin(); it != g_pipeDdsInput.end(); ++it)
    {
        if ((*it)->gpu_wanted)
            continue;
        auto task = *it;
        g_pipeDdsInput.erase(it);
        erase_task(task);
        return task;
    }
    return nullptr;
}

static void ReleaseEvictedPipelineTasks(std::vector<std::shared_ptr<PipelineTask>> &evicted)
{
    for (auto &task : evicted)
    {
        std::vector<uint8_t>().swap(task->bytes);
        ID3D11Device *dev = task->base.device;
        task->base.device = nullptr;
        if (dev)
            dev->Release();
    }
}

static void EnqueuePipelineLoad(AsyncLoadTask &&task, ID3D11Device *device, bool gpu_wanted)
{
    std::vector<std::shared_ptr<PipelineTask>> evicted;
    uint32_t evicted_hash = 0;
    {
        std::lock_guard<std::mutex> lk(g_pipeMutex);
        const PipelineKey key{task.hash, device};
        auto it = g_pipeTasks.find(key);
        if (it != g_pipeTasks.end())
        {
            if (gpu_wanted && !it->second->gpu_wanted)
            {
                PipelineTask *t = it->second.get();
                t->gpu_wanted = true;
                if (!t->is_gdds && !t->dds_queued && !t->worker_done)
                {
                    // 创建时因预取预算未入队的 DDS：首次绑定必须补投，否则永远不加载。
                    if (g_pipeDdsBuffered >= kPipelineDdsPrefetchMax)
                    {
                        auto victim = EvictOldestUnwantedDdsLocked();
                        if (victim)
                        {
                            evicted_hash = victim->base.hash;
                            evicted.push_back(std::move(victim));
                        }
                    }
                    g_pipeDdsInput.push_back(it->second);
                    t->dds_queued = true;
                    ++g_pipeDdsBuffered;
                    g_pipeDdsCv.notify_one();
                }
                else if (t->is_gdds || t->worker_done)
                    g_pipeMaybe.store(true, std::memory_order_release);
            }
        }
        else
        {
            auto pt = std::make_shared<PipelineTask>();
            pt->base = std::move(task);
            pt->base.device = device;
            if (device)
                device->AddRef();
            pt->is_gdds = IsGddsLoader(pt->base.loader);
            pt->gpu_wanted = gpu_wanted;
            g_pipeTasks[key] = pt;
            if (pt->is_gdds)
            {
                g_pipeGddsPending.push_back(pt);
                if (gpu_wanted)
                    g_pipeMaybe.store(true, std::memory_order_release);
            }
            else
            {
                if (g_pipeDdsBuffered >= kPipelineDdsPrefetchMax)
                {
                    auto victim = EvictOldestUnwantedDdsLocked();
                    if (victim)
                    {
                        evicted_hash = victim->base.hash;
                        evicted.push_back(std::move(victim));
                    }
                }
                if (gpu_wanted || g_pipeDdsBuffered < kPipelineDdsPrefetchMax)
                {
                    g_pipeDdsInput.push_back(pt);
                    pt->dds_queued = true;
                    ++g_pipeDdsBuffered;
                    g_pipeDdsCv.notify_one();
                }
            }
        }
    }
    if (!evicted.empty())
    {
        // 锁外释放 device 引用（D3D Release 可能回调进本 DLL）。
        ReleaseEvictedPipelineTasks(evicted);
        TL_LOG_IF(2, L"[pipe] evict unbound DDS prefetch hash=0x%08X", evicted_hash);
    }
}

// 从 Mods 解析出的 [TextureOverride] hash -> dds
std::unordered_map<uint32_t, TextureOverrideEntry> g_overrides;

// 显存感知缓存控制
IDXGIAdapter3 *g_dxgi_adapter3 = nullptr;        // 查询显存的适配器
uint64_t g_total_vram = 0;                       // 物理显存字节（DXGI_ADAPTER_DESC.DedicatedVideoMemory）
uint32_t g_gpu_vendor = 0;                       // GPU 厂商 ID（0x10DE=NVIDIA 0x1002=AMD 0x8086=Intel）
volatile long g_vramMonitorRunning = 0;

// ---------------------------------------------------------------------------
// 闲置候选索引（显存回收的低开销数据源）
// 监控线程不再每轮全表扫描——维护"可淘汰候选"增量索引：
//   g_idleSet:      std::set<{last_used, hash}>，按 last_used 升序（最久未用在前）
//   g_idleLastUsed: hash → 索引内 last_used（惰性修正定位旧键）
// 维护点全部低频（登记/tracker 归零/淘汰/豁免到期），在 g_lock 内调用；
// 绑定热路径更新 last_used 不碰索引（零开销），由监控巡检验证时惰性修正。
// 以下函数必须在持有 g_lock 时调用。
// ---------------------------------------------------------------------------
static std::set<std::pair<uint64_t, uint32_t>> g_idleSet;
static std::unordered_map<uint32_t, uint64_t> g_idleLastUsed;

static void IdleIndexUpdate(uint32_t hash, uint64_t last_used)
{
    auto it = g_idleLastUsed.find(hash);
    if (it != g_idleLastUsed.end()) {
        g_idleSet.erase({it->second, hash});
        g_idleLastUsed.erase(it);
    }
    g_idleSet.insert({last_used, hash});
    g_idleLastUsed[hash] = last_used;
}
static void IdleIndexRemove(uint32_t hash)
{
    auto it = g_idleLastUsed.find(hash);
    if (it != g_idleLastUsed.end()) {
        g_idleSet.erase({it->second, hash});
        g_idleLastUsed.erase(it);
    }
}

// 缓存总占用（原子维护：登记 += mem，淘汰 -= mem；监控线程 O(1) 读）
static std::atomic<uint64_t> g_cacheBytesTotal{0};

// 资源私有数据 GUID（用于存储纹理 hash、释放跟踪器）
// 2026-11-23：原「动态」标记 GUID 已删除 —— 见下方 HookUpdateSubresource 的
// 「为什么不标记」注释。本文件不再有任何代码写这类标记，故无需保留该符号。
static const GUID TL_HASH_GUID = {0x8a2f6d4e, 0x7c31, 0x4a9b, {0x9e, 0x1c, 0x2d, 0x5f, 0x8a, 0x0b, 0x3c, 0x71}};
static const GUID TL_TRACKER_GUID = {0x2c4a8e60, 0x1d53, 0x4f9a, {0xb8, 0x4e, 0x7a, 0x2f, 0x6c, 0x09, 0xd5, 0x33}};

// 释放跟踪器：经 SetPrivateDataInterface 挂到原纹理上，原纹理被销毁时
// D3D 回调本对象 Release；ref 归零时把替换缓存引用计数 -1，归零则释放替换资源。
class ReplacementTracker : public IUnknown
{
    std::atomic_ulong ref;
    uint32_t hash;
    ID3D11Resource *resource; // 被跟踪的原纹理
public:
    ReplacementTracker(uint32_t h, ID3D11Resource *r) : hash(h), resource(r) { ref = 0; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override
    {
        if (ppvObject && IsEqualIID(riid, IID_IUnknown)) {
            AddRef();
            *ppvObject = this;
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        // ⚠️ 2026-09-23：下溢防护。
        //
        // `ref` 初值为 0，本对象能否正确触发**完全依赖** `SetPrivateDataInterface`
        // 按 COM 约定 AddRef。若它没有 AddRef（或 D3D 内部多调一次 Release），
        // 原来的 `--ref` 会**回绕到 ULONG_MAX**，`r == 0` 永不成立
        // ⇒ tracker 永不触发 ⇒ `g_replacements[hash].refcount` 永不递减
        // ⇒ 该条目**永不可淘汰**（静默显存泄漏，且现象与"缓存策略正常"无法区分）。
        //
        // 改用 CAS：归零后再 Release 只返回 0，既不下溢也不重复触发。
        ULONG prev = ref.load(std::memory_order_relaxed);
        for (;;)
        {
            if (prev == 0)
                return 0; // 已归零：不再下溢，也不再触发
            if (ref.compare_exchange_weak(prev, prev - 1,
                                          std::memory_order_acq_rel,
                                          std::memory_order_relaxed))
                break;
        }
        const ULONG r = prev - 1;
        if (r == 0) {
            // 原纹理销毁：替换缓存引用计数 -1。
            // 缓存全局持久化（与 3DMigoto CustomResource 同策略）：原纹理销毁
            // 不释放替换纹理/SRV、不删除条目——同 hash 再创建时直接复用缓存
            // （need_load 判定 texture!=nullptr 即跳过加载）。替换纹理仅在
            // 显存压力淘汰（VramMonitorThread）或进程退出时释放，避免频繁
            // 创建/销毁替换资源（NVIDIA 驱动对释放路径也敏感，且切角色时
            // 反复重载浪费 IO）。
            // 注意：D3D 调用本函数时已持有其内部锁（AB-BA 死锁风险），
            // 因此锁内只操作 map，锁外不触碰 D3D 对象（缓存继续持有）。
            {
                std::lock_guard<std::mutex> lk(g_lock);
                auto it = g_replacements.find(hash);
                if (it != g_replacements.end()) {
                    if (it->second.refcount > 0)
                        it->second.refcount--;
                    // refcount 归零 → 重新可淘汰：加入闲置索引（若已有则更新）
                    if (it->second.refcount == 0 && it->second.texture)
                        IdleIndexUpdate(hash, it->second.last_used);
                }
                // 活跃资源数组：本原纹理已销毁，清空其槽位供复用
                ActiveRemove(resource);
            }
            delete this;
        }
        return r;
    }
};

// 通过 SetPrivateData 存储/读取纹理 hash（随资源消亡，杜绝裸指针复用误替换）
// 2026-11-23（私有数据失败可见性）：返回值改为 HRESULT 并**由调用方检查**。
// 为什么现在才检查：原实现丢弃 SetPrivateData 的结果 —— 一旦它失败，该资源上就没有
// TL_HASH_GUID，绑定慢路径 GetResourceHash 返回 false ⇒ hash=0 ⇒ 该纹理**永不替换**，
// 而日志、[stat] 都没有任何痕迹（与 g_activeOverflow 注释里那类「静默失效」同型）。
static HRESULT SetResourceHash(ID3D11Resource *res, uint32_t hash)
{
    if (!res)
        return E_POINTER;
    return res->SetPrivateData(TL_HASH_GUID, sizeof(hash), &hash);
}
static bool GetResourceHash(ID3D11Resource *res, uint32_t *out)
{
    if (!res)
        return false;
    UINT size = sizeof(uint32_t);
    uint32_t h = 0;
    HRESULT hr = res->GetPrivateData(TL_HASH_GUID, &size, &h);
    if (SUCCEEDED(hr) && size == sizeof(uint32_t)) {
        *out = h;
        return true;
    }
    return false;
}
// ---------------------------------------------------------------------------
// 「被 UpdateSubresource 更新过」这件事已经不记在任何地方（2026-11-23）
// ---------------------------------------------------------------------------
// 这里曾经有两代实现，均已删除，留记录是因为它们各自出过事：
//   · <= 2.5.0.0：写 4 字节常量 1 =「永久动态」，绑定慢路径的 IsDynamic() 一读到就
//     **永久**跳过该纹理的替换 —— D3D11 私有数据没有删除语义（SetPrivateData 只能
//     覆盖），所以这个标记**不可撤销**。后果是「这张贴图的 mod 从此不生效」，且日志里
//     没有任何痕迹（标记本身不打日志、绑定热路径又是无日志快速判定）。
//     E1 证据：独立探针两例（同一探针、两个构建，唯一变量是被测 DLL），
//     更新后中心像素由绿变蓝 `(0,255,0,255)` → `(0,0,255,255)`，
//     私有数据 `dynamic=(none)` → `dynamic=1`。探针不随仓库分发，结论以本文件内
//     的代码事实为准：`IsDynamic` 在本次改动后已无任何写入点，故本路径不可能再被标记。
//   · 2026-11-22 曾试过一版「TTL 抑制窗口」（把最后更新时间戳写进私有数据，窗口内
//     跳过替换）。**该实现从未进入本仓库历史**，在本地构型上实机测得命中 0 次后即回滚，
//     ⇒ 本文件不存在其残留代码，也不需要为它保留任何兼容分支。回滚的实测依据见
//     HookUpdateSubresource 上方注释（已标注为仓库外证据）。
//
// CopyResource 钩子已于 2026-11-23 删除（依据见原 HookCopyResource 位置留下的说明），
// 现在只剩一条 UpdateSubresource 钩子（2026-11-23 起）：它同样**不写任何私有数据**，
// 只做计数转发。因此本文件不需要时间戳读写/窗口判定这组辅助函数，也不需要 NowMs()。

std::atomic<long> g_hook_ready{0};   // 双检锁用；必须严格原子（旧为 volatile long，非原子读）
volatile long g_stats_created = 0;   // 已哈希的纹理数（**所有**带初始数据的纹理）
volatile long g_stats_matched = 0;   // 命中的替换数（g_stats_created 的子集）
volatile long g_stats_bound = 0;     // 替换 SRV 被绑定次数
volatile bool g_observe_only = true; // 1=只记录匹配，0=真正替换
// ⚠️ 2026-09-22：`g_stats_created` 原在 matched 分支内自增，
// 与 `g_stats_matched` **恒等** —— 是日志说谎（"created" 从未反映哈希量）。
// 已移到哈希之后、判定之前。`created - matched` = 哈希了但未命中。

// UpdateSubresource 钩子的【总调用次数】（2026-11-23 新增；**保留**，见其用途）。
// 口径：【累计】、与 dst 是否在活跃集无关（计数在钩子第一行、无条件）。
// 为什么值得留这一个整数：它是「这个 API 被调用了吗」的唯一直接答案，而这个问题在
// 2026-11-23 的实机实测里一锤定音 —— `upd_calls=166018`（107 秒）而命中替换集 0 次
// ⇒ 证明 UpdateSubresource 与可替换纹理是两个不相交的集合，TTL 抑制功能因此被回滚。
// 没有 upd_calls 这个数，只看到「命中 0 次」就无法区分
//   ① 游戏从不调用 UpdateSubresource；
//   ② 游戏频繁调用，但目标纹理都不在替换集。
// 两者对「要不要保留这个钩子」给出相反结论，所以这个计数必须留着。
// ⚠️ 代价**未量化**：实测该 API 约 1550 次/秒，每次一个 relaxed 原子自增；若需要
// 具体帧数影响，必须用无诊断构建 + 外部帧时间工具（AGENTS.md §二.5 禁止热路径计时探针）。
std::atomic<long> g_update_subresource_calls{0};

// ---------------------------------------------------------------------------
// 原始函数指针
// ---------------------------------------------------------------------------

typedef HRESULT(STDMETHODCALLTYPE *CreateTexture2D_t)(ID3D11Device *,
    const D3D11_TEXTURE2D_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Texture2D **);

CreateTexture2D_t RealCreateTexture2D = nullptr;

// ---------------------------------------------------------------------------
// 工具：用替换纹理创建 SRV（复用原 SRV 的视图描述结构，格式取替换纹理）
// ---------------------------------------------------------------------------

// 格式家族判定：视图格式必须与纹理实际数据格式同家族，否则 GPU 会按错误
// 的块压缩格式解码（如 Finale 4K 的 GDDS 数据是 BC3(78) 而游戏原纹理是
// BC7(99)——用 99 建视图 hr 成功但解码错乱 → 颜色/模糊错误）。
static int BlockFamily(DXGI_FORMAT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB: return 1;
    case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB: return 2;
    case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB: return 3;
    case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: return 4;
    case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: return 5;
    case DXGI_FORMAT_BC6H_TYPELESS: case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16: return 6;
    case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM: case DXGI_FORMAT_BC7_UNORM_SRGB: return 7;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return 10;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_FLOAT: return 20;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: return 30;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: return 40;
    default: return 100;
    }
}

// 估算纹理显存占用（字节）：BC 块压缩按 4x4 块计，其余按每像素字节，
// 含完整 mip 链与数组切片（用于淘汰策略按大小排序）。
static uint64_t EstimateTextureMemory(DXGI_FORMAT fmt, UINT w, UINT h,
                                      UINT mips, UINT array)
{
    uint64_t blockBytes = 0; // BC：每 4x4 块字节（0=非块压缩）
    uint64_t bpp = 0;        // 非 BC：每像素字节
    switch (BlockFamily(fmt)) {
        case 1: case 4:                       blockBytes = 8;  break; // BC1/BC4
        case 2: case 3: case 5: case 6: case 7: blockBytes = 16; break; // BC2/3/5/6/7
        case 10:                              bpp = 4;  break; // R8G8B8A8/B8G8R8A8
        case 20:                              bpp = 8;  break; // R16G16B16A16
        case 30:                              bpp = 4;  break; // R10G10B10A2
        case 40:                              bpp = 16; break; // R32G32B32A32
        default:
            switch (fmt) {
                case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_TYPELESS:
                case DXGI_FORMAT_R8_UINT:   case DXGI_FORMAT_R8_SNORM:      bpp = 1;  break;
                case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_TYPELESS:
                case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_SNORM:     bpp = 2;  break;
                case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_FLOAT: bpp = 4; break;
                case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_UINT:
                case DXGI_FORMAT_R32_TYPELESS:                              bpp = 4;  break;
                case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT: bpp = 8; break;
                default:                                                    bpp = 4;  break;
            }
            break;
    }
    if (mips == 0) mips = 1;
    if (array == 0) array = 1;
    uint64_t total = 0;
    for (UINT m = 0; m < mips; ++m) {
        UINT mw = w >> m; if (mw == 0) mw = 1;
        UINT mh = h >> m; if (mh == 0) mh = 1;
        if (blockBytes) {
            uint64_t blocks = ((uint64_t)(mw + 3) / 4) * ((uint64_t)(mh + 3) / 4);
            total += blocks * blockBytes;
        } else {
            total += (uint64_t)mw * mh * bpp;
        }
    }
    return total * array;
}

// 用替换纹理创建 SRV：保留原 SRV 的视图描述（格式/mip/数组切片），
// 只在原格式为 TYPELESS/UNKNOWN 或与替换纹理不兼容时改用替换纹理格式。
// 严格在 targetDev 上创建，且拒绝跨设备绑定（owner_device != targetDev）。
ID3D11ShaderResourceView *CreateReplacementSRV(uint32_t hash,
    const D3D11_SHADER_RESOURCE_VIEW_DESC *origDesc,
    ID3D11Device *targetDev,
    ID3D11DeviceContext *targetCtx)
{
    ID3D11Device *dev = targetDev ? targetDev : g_device;
    ID3D11DeviceContext *ctx = targetCtx ? targetCtx : g_context;
    ID3D11Texture2D *tex = nullptr;
    ID3D11Device *xdev_owner = nullptr;
    DXGI_FORMAT concreteFmt = DXGI_FORMAT_UNKNOWN;
    uint64_t gdds_fence = 0; // GDDS 完成 fence（渲染线程等待——立即上下文非线程安全）
    {
        std::lock_guard<std::mutex> lk(g_lock);
        auto it = g_replacements.find(hash);
        if (it == g_replacements.end())
            return nullptr;
        tex = it->second.texture;
        if (!tex)
            return nullptr;
        if (it->second.owner_device && dev && it->second.owner_device != dev) {
            xdev_owner = it->second.owner_device;
            tex = nullptr;
        } else {
            concreteFmt = it->second.concrete_format;
            it->second.last_used = GetTickCount64(); // 更新 LRU 时间戳
            if (it->second.srv) {
                it->second.srv->AddRef();
                return it->second.srv;
            }
            // GDDS 纹理：DS 完成后 Signal 共享 fence，须在渲染线程（本函数由
            // SetShaderResources hook 调用，即游戏渲染线程）等待一次建立可见性。
            // 严禁在后台加载线程调用立即上下文 Wait——与游戏提交竞态会损坏
            // GPU 命令流导致 TDR/全暗。
            gdds_fence = it->second.ready_fence;
            it->second.ready_fence = 0; // 只等待一次
            tex->AddRef(); // 锁外使用安全：防止后台加载线程/销毁同时释放
        }
    }
    if (xdev_owner) {
        // 锁外记日志（log_write 会 fflush，避免持 g_lock 写盘）
        static std::atomic<long> s_xdevSkip{0};
        const long n = ++s_xdevSkip;
        if (n == 1 || (n % 256) == 0) {
            TL_LOG(L"[dev ] skip cross-device SRV bind hash=0x%08X owner=%p ctxDev=%p (count=%ld)",
                   hash, xdev_owner, dev, n);
        }
        return nullptr;
    }
    if (!dev) {
        // ⚠️ 必须释放上面（锁内）为"锁外使用安全"而取的 AddRef：
        // 旧实现此处直接 return，是唯一一条漏掉 Release 的返回路径 →
        // 每次走到这里都泄漏一个替换纹理引用，导致替换缓存**永远无法被淘汰**
        // （淘汰要求 refcount 归零，见 VramMonitorThread 的"绝不淘汰使用中"约束）。
        tex->Release();
        return nullptr;
    }

    // 渲染线程：等待 GDDS GPU 解压完成（fence 通常已 Signal——立即返回）
    if (gdds_fence != 0 && ctx != nullptr)
        ::tloader_gdds::WaitOnRenderThread(ctx, gdds_fence);

    ID3D11ShaderResourceView *srv = nullptr;
    HRESULT hr = E_FAIL;

    if (origDesc) {
        // 复制原视图描述，仅修正格式字段
        D3D11_SHADER_RESOURCE_VIEW_DESC desc = *origDesc;
        D3D11_TEXTURE2D_DESC tdesc;
        tex->GetDesc(&tdesc);
        const DXGI_FORMAT fallbackConcrete =
            (concreteFmt != DXGI_FORMAT_UNKNOWN) ? concreteFmt : tdesc.Format;
        // 原格式是 TYPELESS / UNKNOWN 或与替换纹理不兼容时，用替换纹理的实际具体格式
        DXGI_FORMAT viewFmt = desc.Format;
        if (viewFmt == DXGI_FORMAT_UNKNOWN)
            viewFmt = fallbackConcrete;
        else if (viewFmt == DXGI_FORMAT_R8G8B8A8_TYPELESS) viewFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        else if (viewFmt == DXGI_FORMAT_B8G8R8A8_TYPELESS) viewFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
        else if (viewFmt == DXGI_FORMAT_BC1_TYPELESS) viewFmt = DXGI_FORMAT_BC1_UNORM;
        else if (viewFmt == DXGI_FORMAT_BC2_TYPELESS) viewFmt = DXGI_FORMAT_BC2_UNORM;
        else if (viewFmt == DXGI_FORMAT_BC3_TYPELESS) viewFmt = DXGI_FORMAT_BC3_UNORM;
        else if (viewFmt == DXGI_FORMAT_BC4_TYPELESS) viewFmt = DXGI_FORMAT_BC4_UNORM;
        else if (viewFmt == DXGI_FORMAT_BC5_TYPELESS) viewFmt = DXGI_FORMAT_BC5_UNORM;
        else if (viewFmt == DXGI_FORMAT_BC7_TYPELESS) viewFmt = DXGI_FORMAT_BC7_UNORM;
        else if (viewFmt == DXGI_FORMAT_R16G16B16A16_TYPELESS) viewFmt = DXGI_FORMAT_R16G16B16A16_UNORM;
        else if (viewFmt == DXGI_FORMAT_R10G10B10A2_TYPELESS) viewFmt = DXGI_FORMAT_R10G10B10A2_UNORM;
        // 格式家族预检：原 SRV 格式与替换纹理实际数据格式家族不同（如 BC7(99)
        // 原纹理 vs BC3(78) GDDS 数据）时，视图必须用纹理实际具体格式——否则 GPU
        // 按错误块压缩格式解码（CreateShaderResourceView 对 BC 家族不校验，hr
        // 成功但颜色/模糊错误）。
        if (BlockFamily(viewFmt) != BlockFamily(tdesc.Format))
            viewFmt = fallbackConcrete;
        // 修正 mip/数组切片越界（替换纹理可能 mip 更少）
        switch (desc.ViewDimension) {
            case D3D11_SRV_DIMENSION_TEXTURE2D:
                desc.Texture2D.MipLevels = std::min(desc.Texture2D.MipLevels,
                    std::max(1u, tdesc.MipLevels) - desc.Texture2D.MostDetailedMip);
                break;
            case D3D11_SRV_DIMENSION_TEXTURE2DARRAY:
                desc.Texture2DArray.MipLevels = std::min(desc.Texture2DArray.MipLevels,
                    std::max(1u, tdesc.MipLevels) - desc.Texture2DArray.MostDetailedMip);
                desc.Texture2DArray.ArraySize = std::min(desc.Texture2DArray.ArraySize,
                    std::max(1u, tdesc.ArraySize) - desc.Texture2DArray.FirstArraySlice);
                break;
            case D3D11_SRV_DIMENSION_TEXTURECUBE:
                desc.TextureCube.MipLevels = std::min(desc.TextureCube.MipLevels,
                    std::max(1u, tdesc.MipLevels) - desc.TextureCube.MostDetailedMip);
                break;
            default:
                break;
        }
        desc.Format = viewFmt;
        hr = dev->CreateShaderResourceView(tex, &desc, &srv);
        if (FAILED(hr) && fallbackConcrete != viewFmt) {
            // 格式视图仍不兼容时先退回替换纹理自身的具体格式（TYPELESS 纹理传 nullptr 会报 E_INVALIDARG）
            desc.Format = fallbackConcrete;
            viewFmt = fallbackConcrete;
            hr = dev->CreateShaderResourceView(tex, &desc, &srv);
        }
        if (FAILED(hr)) {
            // 最终兜底默认全视图（非 TYPELESS 纹理有效）
            hr = dev->CreateShaderResourceView(tex, nullptr, &srv);
        }
        // 诊断：记录原视图格式 vs 替换纹理格式 vs 最终视图格式（定位颜色/格式不匹配）
        TL_LOG_IF(1, L"[srv ] hash=0x%08X origFmt=%d texFmt=%d viewFmt=%d hr=0x%08X mips=%u/%u dev=%p",
               hash, (int)origDesc->Format, (int)tdesc.Format, (int)viewFmt, (unsigned)hr,
               origDesc->Texture2D.MipLevels, tdesc.MipLevels, dev);
    } else {
        // **不可达分支**，保留仅为防御：唯一调用点（SetShaderResources 绑定路径）始终传
        // `&origDesc`（栈上局部变量的地址），故 `if (origDesc)` 恒为真。
        // ⚠️ 2026-11-23 曾在这里加过一行 [srv] 诊断日志，一次都没打印出来 —— 因为本支根本
        // 走不到；当时还据此推断「[srv] 比 [HIT] 少几行是因为走了这支」，结论是错的
        // （真实原因是 [HIT] 在加载完成时打、[srv] 在绑定时打，见 ARCHITECTURE.md §6）。
        // 要动这里，先确认还有第二个调用点。
        if (concreteFmt != DXGI_FORMAT_UNKNOWN) {
            D3D11_TEXTURE2D_DESC tdesc;
            tex->GetDesc(&tdesc);
            D3D11_SHADER_RESOURCE_VIEW_DESC desc = {};
            desc.Format = concreteFmt;
            if (tdesc.ArraySize > 1) {
                desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
                desc.Texture2DArray.MipLevels = tdesc.MipLevels;
                desc.Texture2DArray.ArraySize = tdesc.ArraySize;
            } else {
                desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                desc.Texture2D.MipLevels = tdesc.MipLevels;
            }
            hr = dev->CreateShaderResourceView(tex, &desc, &srv);
        }
        if (FAILED(hr))
            hr = dev->CreateShaderResourceView(tex, nullptr, &srv);
    }

    if (FAILED(hr)) {
        tex->Release();
        return nullptr;
    }

    // 双重检查：可能另一线程已创建，或原纹理已在期间被淘汰/设备切换重建；缓存由替换条目持有，随原纹理销毁释放
    {
        std::lock_guard<std::mutex> lk(g_lock);
        auto it = g_replacements.find(hash);
        if (it == g_replacements.end() || it->second.texture != tex) {
            srv->Release();
            tex->Release();
            return nullptr;
        }
        if (it->second.srv) {
            srv->Release();
            srv = it->second.srv;
            srv->AddRef();
            tex->Release();
            return srv;
        }
        it->second.srv = srv; // 缓存持有引用
        RepSrvAdd(srv);       // 登记替换视图：绑定热路径可无 COM 快速判定
        srv->AddRef();
        tex->Release();
        return srv;
    }
}

// ---------------------------------------------------------------------------
// 诊断：导出游戏纹理哈希（配置键 dump_hashes，2026-11-22 新增）
// ---------------------------------------------------------------------------
// 为什么需要它：本 DLL 的**每一条** `hash=` 日志行（[HIT]/[srv]/[skip]/[fail]/[bind]/[upd]）
// 都出现在 `matched && ov` 之后，**没命中 mod 的哈希被直接丢弃**（HookCreateTexture2D 里
// CalcTexture2DDescHash 算完只在命中分支用）。于是 Mods 目录为空时**拿不到任何游戏纹理
// 哈希** —— 想造一个最小 mod 做端到端验证都无从下手；报告者那类「mod 装了不生效」也
// 无法定案（他的 `hashed=7205 matched=42` 到底是哈希不匹配还是别的原因，没有数据能回答）。
//
// ⚠️ 为什么这**不是** AGENTS.md §二.5 禁止的「热路径探针」（本条目的硬性要求之一）：
//   · HookCreateTexture2D 是**每次创建纹理**调用一次，不是每帧 / 每 draw —— 同一张纹理只在
//     加载时创建一次，之后逐帧走的是 HookSetShaderResourcesCommon。量级参照：报告者实测
//     47 秒 hashed=7205（一局几千行）。渲染线程上确实会发生（哈希在渲染线程同步算），
//     但那是「每个资源一次」，不是「每帧一次」。
//   · §二.5 的红线是「每帧/每 draw 加计时探针」（每 draw 2×QueryPerformanceCounter + 4 个
//     原子操作，80,000 draw/s 时吃掉 7~8% 帧数）；本条**不做任何计时**，只打一行日志。
//   · 而且**默认关闭**：dump_hashes=0 时连去重容器都不碰（见调用点，取锁之前就 return）。
//
// 去重：同一张纹理在不同场景会被反复创建，重复行只是噪音；诊断要问的是「这个游戏版本里
// 有哪些**不同**的纹理哈希」，故每个不同 hash 只导出一行。
// 写法照同文件既有的 g_bind_logged（见 HookSetShaderResourcesCommon 上方）：**static**（内部链接）
// + 专用 std::mutex + `insert().second` 判首次。
// （2026-11-23：原注释还并列引用了 g_upd_logged，它随 [upd] recovered 日志一起删除 ——
//   引用一个已不存在的符号会让注释指错地方，故同步收敛为单一出处。）
// 容器取 unordered_set 而不是 g_bind_logged 的 std::set：本处规模可达数万，只做插入/判重，
// 不需要有序遍历，平均 O(1) 优于 O(log n)。
static std::mutex g_hash_dump_mutex;
static std::unordered_set<uint32_t> g_hash_dump_logged;

// 前置条件：调用方已确认 g_dump_hashes != 0。本函数**故意不做**该判断 ——
// 判断必须发生在**取锁之前**（条目 §六.1：不能为了一行不打的日志去抢一把全局锁）。
static void DumpTextureHash(uint32_t hash, const D3D11_TEXTURE2D_DESC *desc)
{
    if (!desc)
        return;
    {
        // 锁只保护集合本身。日志必须放在锁**外**：log_write 内部还要取自己的 g_mutex，
        // 且在渲染线程上做 fflush（AGENTS.md §二.4「不要在持锁期间做 I/O」）。
        std::lock_guard<std::mutex> lk(g_hash_dump_mutex);
        if (!g_hash_dump_logged.insert(hash).second)
            return; // 这个 hash 已经导出过
    }
    // 格式口径（条目 §4.4）：fmt / usage 用 DXGI_FORMAT / D3D11_USAGE 的**枚举数值**，
    // 不是字符串 —— 数值稳定，可直接写进 DDS 的 DX10 头（dds_loader 的口径同源）。
    // 前导 [hash] 便于 Select-String 抽取；行内必须含 hash/宽/高/格式，否则不足以合成 mod。
    TL_LOG(L"[hash] 0x%08X %ux%u fmt=%d mips=%u usage=%d",
           hash, desc->Width, desc->Height, (int)desc->Format, desc->MipLevels,
           (int)desc->Usage);
}

// ---------------------------------------------------------------------------
// Hook: CreateTexture2D — 计算哈希、登记替换纹理
// ---------------------------------------------------------------------------

// 重入保护：LoadDdsTexture 创建替换纹理时直接转发，不再进入哈希/替换逻辑
static thread_local bool t_in_create_texture = false;

// ⚠️ 2026-09-22：重入标志必须用 RAII 管理。
//
// 原实现是手工 `t_in_create_texture = true;` / `= false;` 夹住 loader->load()。
// 只要 load() 以**异常**离开（其内部用到 std::vector/std::wstring 等会分配的
// 类型），那句 `= false` 就永不执行 → 该线程**永久**停留在重入态 →
// 此后该线程创建的**所有**纹理都直接转发、绕过哈希与替换 →
// **mod 整体静默失效，且日志里没有任何异常痕迹**。
// RAII 保证任何离开路径（return / throw）都会复位。
struct CreateTextureReentryGuard
{
    CreateTextureReentryGuard() { t_in_create_texture = true; }
    ~CreateTextureReentryGuard() { t_in_create_texture = false; }
    CreateTextureReentryGuard(const CreateTextureReentryGuard &) = delete;
    CreateTextureReentryGuard &operator=(const CreateTextureReentryGuard &) = delete;
};

static HRESULT STDMETHODCALLTYPE HookCreateTexture2D(
    ID3D11Device *This,
    const D3D11_TEXTURE2D_DESC *pDesc,
    const D3D11_SUBRESOURCE_DATA *pInitialData,
    ID3D11Texture2D **ppTexture2D)
{
    if (t_in_create_texture)
        return RealCreateTexture2D(This, pDesc, pInitialData, ppTexture2D);

    HRESULT hr = RealCreateTexture2D(This, pDesc, pInitialData, ppTexture2D);
    if (FAILED(hr) || !ppTexture2D || !*ppTexture2D)
        return hr;

    // 仅对带初始数据的静态纹理计算哈希（动态/渲染目标纹理无初始数据则跳过）。
    // 哈希在渲染线程同步计算（保持正确性：pInitialData 此刻有效），
    // 替换纹理加载已异步（AsyncLoadThread），避免切角色时磁盘 IO 阻塞。
    if (pInitialData && pInitialData->pSysMem) {
        uint32_t data_hash = CalcTexture2DDataHash(pDesc, pInitialData);
        uint32_t hash = CalcTexture2DDescHash(data_hash, pDesc);
        // ⚠️ 2026-09-22：`g_stats_created` 必须在这里自增。
        //
        // 原实现把它放在下面的 `if (matched && ov)` 分支**内**，紧邻
        // `g_stats_matched` —— 于是两个计数**恒等**，`[stat]` 行里的
        // "created" 从来没有反映过实际哈希量（是**日志说谎**，不是冗余）。
        // 移到判定之前，让它真正表示"已哈希的纹理数"，
        // 从而 `created - matched` 就是"哈希了但没命中"的数量。
        InterlockedIncrement(&g_stats_created);
        // 纹理哈希导出（2026-11-22，配置键 dump_hashes）：算完 hash、查 override **之前**。
        // 放在这里是因为「没命中 mod 的哈希」正是要导出的对象 —— 放到 FindOverride 之后
        // 就只剩下命中项，等于把本功能的目的（看这个游戏版本有哪些哈希）废掉。
        // **零副作用**（条目 §六.1）：dump_hashes=0 时这里只多一次 relaxed 原子读，
        // 不取 g_hash_dump_mutex、不查 g_hash_dump_logged、不产生任何字符串/日志 —— 判断在取锁之前。
        // 为什么用 relaxed：它只在 DllMain 里写一次、之后被渲染线程读，只要求「读到 0 或读到 1」。
        if (::tloader::g_dump_hashes.load(std::memory_order_relaxed))
            DumpTextureHash(hash, pDesc);
        const TextureOverrideEntry *ov = nullptr;
        bool matched = FindOverride(g_overrides, hash, &ov);

        if (matched && ov) {
            {
                std::lock_guard<std::mutex> lk(g_lock);
                const HRESULT hrs = SetResourceHash(*ppTexture2D, hash);
                // 失败 ⇒ 资源上没有 TL_HASH_GUID ⇒ 慢路径 GetResourceHash 恒 false ⇒ hash=0
                // ⇒ 该纹理**永不替换**。限流告警（同 ActiveAdd：首次 + 每 1024 次）。
                if (FAILED(hrs)) {
                    const long failCnt = ++g_hashSetFail;
                    if (failCnt == 1 || (failCnt % 1024) == 0)
                        TL_LOG(L"[warn] SetPrivateData(TL_HASH_GUID) failed hr=0x%08lX — this texture will NEVER be replaced; failures=%ld (cumulative)",
                               (unsigned long)hrs, failCnt);
                }
            }
            InterlockedIncrement(&g_stats_matched);
            if (g_observe_only) {
                TL_LOG_IF(1, L"[HIT ] tex hash=0x%08X \"%ls\" (%ux%u) observe-only (would use %ls)",
                       hash, ov->ini_section.c_str(), pDesc->Width, pDesc->Height,
                       ov->dds_path.c_str());
            } else {
                static std::atomic<bool> s_devMismatchLogged{false};
                if (This && g_device && This != g_device &&
                    !s_devMismatchLogged.exchange(true, std::memory_order_relaxed)) {
                    TL_LOG(L"[dev ] CreateTexture2D on actual device=%p != attached g_device=%p (using actual device)",
                           This, g_device);
                }
                bool need_load = false;
                bool terminal_this = false;
                {
                    std::lock_guard<std::mutex> lk(g_lock);
                    auto &entry = g_replacements[hash];
                    entry.refcount++;
                    // 2026-12-21（issue #29）：设备不匹配清空分支只清 texture/srv，
                    // 不碰任何 load_states——终态只能由进程结束清空；若清掉本设备终态，
                    // 每次新建原纹理都会再次 EnqueueLoad，回到本机复现的日志风暴。
                    if (entry.texture && entry.owner_device && entry.owner_device != This) {
                        if (entry.srv) {
                            RepSrvRemove(entry.srv);
                            QueueRelease(entry.srv);
                            entry.srv = nullptr;
                        }
                        g_cacheBytesTotal.fetch_sub(entry.mem_bytes, std::memory_order_relaxed);
                        QueueRelease(entry.texture);
                        entry.texture = nullptr;
                        entry.owner_device = nullptr;
                        entry.concrete_format = DXGI_FORMAT_UNKNOWN;
                        entry.mem_bytes = 0;
                        entry.ready_fence = 0;
                    }
                    terminal_this = LoadStateBlocksDevice(entry, This);
                    // 终态设备即使 texture 为 null 也不再 EnqueueLoad（失败/跳过只尝试一次）。
                    need_load = (entry.texture == nullptr && !terminal_this);
                    // 记录游戏原纹理格式/mip——用于与替换纹理对比（SRV 视图格式诊断）
                    if (entry.original_format == DXGI_FORMAT_UNKNOWN) {
                        entry.original_format = pDesc->Format;
                        entry.original_mips = pDesc->MipLevels;
                    }
                }
                ReplacementTracker *tr = new ReplacementTracker(hash, *ppTexture2D);
                HRESULT thr = (*ppTexture2D)->SetPrivateDataInterface(TL_TRACKER_GUID, tr);
                if (FAILED(thr)) {
                    std::lock_guard<std::mutex> lk(g_lock);
                    auto it = g_replacements.find(hash);
                    if (it != g_replacements.end() && it->second.refcount > 0)
                        it->second.refcount--;
                    delete tr;
                }
                // 2026-11-23（私有数据失败可见性）：挂载失败的后果必须留痕，否则表现为
                // 「有时生效有时不生效」、不查计数根本发现不了：没有 tracker ⇒ 该纹理不进活跃集
                // ⇒ 单独绑定时 anyHit=false 直接透传 ⇒ **mod 静默不生效**；只有与另一个活跃替换
                // 资源在**同一次** SetShaderResources 调用里被绑定时，才经慢路径按 hash 被替换。
                // 限流告警（同 ActiveAdd：首次 + 每 1024 次）。以下只增加计数与日志，回退动作与替换决策不变。
                if (FAILED(thr)) {
                    const long failCnt = ++g_trackerAttachFail;
                    if (failCnt == 1 || (failCnt % 1024) == 0)
                        TL_LOG(L"[warn] SetPrivateDataInterface(TL_TRACKER_GUID) failed hr=0x%08lX — texture not registered in active set; replacement only when co-bound with an active resource; failures=%ld (cumulative)",
                               (unsigned long)thr, failCnt);
                }
                // ---------------------------------------------------------------------------
                // 为什么**不**在这里补一次 ActiveAdd（本次只补可见性，不改策略）
                // ---------------------------------------------------------------------------
                // 1) 槽位泄漏 ⇒ 最终全局失效：没有 tracker 就没有 ActiveRemove，该资源在 g_activeArr
                //    里的槽位**永不释放**。数组上限 kMaxActiveResources=4096，占满后 ActiveAdd 对
                //    **所有**后续纹理都丢弃（g_activeOverflow 自增后 return）⇒ 全部替换静默失效 ——
                //    这比「少数纹理不生效」严重得多。
                // 2) 热路径退化：g_activeCount 恒 >0 且长期偏大，绑定路径的 anyHit 预扫与
                //    ActiveContains 线性扫描成本上升（该路径 93 万次/秒级别调用，见
                //    ARCHITECTURE.md §4「紧凑活跃数组替代 unordered_set」）。
                // 另外澄清一个容易想反的点：遗留的陈旧指针**不会**造成错误替换 —— 慢路径按该资源
                // 自己私有数据里的 hash 判定（HookSetShaderResourcesCommon 慢路径的 GetResourceHash + g_replacements.find），
                // 不查活跃数组；hash=0 直接跳过，最多多走一次慢路径。
                // ⇒ 现有「不进活跃集」是正确的安全取舍，缺的只是可见性（g_trackerAttachFail + [stat]）。
                if (SUCCEEDED(thr)) {
                    // 2026-12-21（issue #29）：终态设备的新原纹理不进活跃集，否则 activeCount
                    // 不归零、极速通道失效；失败前已 ActiveAdd 的那个由绑定的终态分支移除。
                    if (!terminal_this)
                        ActiveAdd(*ppTexture2D);
                }
                if (need_load) {
                    // 流水线模式：创建时仅让 DDS 后台预取/登记 GDDS，不解压也不上传。
                    EnqueueLoad(hash, ov->dds_path, This,
                                ::tloader::g_async_load != 2);
                }
            }
        }
    }
    return hr;
}

// ---------------------------------------------------------------------------
// 执行单个加载任务（异步线程与同步模式共用）：
// 经统一加载器注册表执行加载，完成后更新替换表。
// 同步模式（async_load=0）在渲染线程调用——与 3DMigoto/旧版一致，
// D3D11 纹理创建回到渲染线程，规避 NVIDIA 驱动对后台线程建纹理的缺陷。
// 注意：调用方不得持有 g_lock（内部会取锁登记）。
// ---------------------------------------------------------------------------
static std::atomic<long> g_loadMetricCount{0};
static std::atomic<uint64_t> g_loadMetricTotalUs{0};
static std::atomic<uint64_t> g_loadMetricMaxUs{0};
static std::atomic<long> g_pipelineDdsCount{0};
static std::atomic<long> g_pipelineGddsCount{0};

static void RecordLoadMetric(uint64_t us)
{
    g_loadMetricTotalUs.fetch_add(us, std::memory_order_relaxed);
    g_loadMetricCount.fetch_add(1, std::memory_order_relaxed);
    uint64_t old = g_loadMetricMaxUs.load(std::memory_order_relaxed);
    while (us > old && !g_loadMetricMaxUs.compare_exchange_weak(old, us, std::memory_order_relaxed))
    {
    }
}

// 2026-12-22：加载结果登记与失败终态的唯一出口（同步/async_load=1/两阶段流水线共用）。
// total_ms 是 CPU 各阶段实际工作之和；流水线把后台读取/等待也算进去，但不等于墙钟完成时间。
static void CommitLoadResult(const AsyncLoadTask &task, ID3D11Device *dev, HRESULT lhr,
                             TextureLoadResult &res, double total_ms, const wchar_t *via,
                             double read_ms = 0.0, double submit_ms = 0.0, double wait_ms = 0.0)
{
    const uint64_t total_us = (uint64_t)(total_ms * 1000.0 + 0.5);
    RecordLoadMetric(total_us);
    wchar_t timing[224];
    if (wcscmp(via, L"pipeline-dds") == 0)
    {
        swprintf(timing, _countof(timing), L"load_ms=%.3f via=%ls read_ms=%.3f submit_ms=%.3f",
                 total_ms, via, read_ms, submit_ms);
    }
    else if (wcscmp(via, L"pipeline-gdds") == 0)
    {
        swprintf(timing, _countof(timing), L"load_ms=%.3f via=%ls submit_ms=%.3f wait_ms=%.3f",
                 total_ms, via, submit_ms, wait_ms);
    }
    else
    {
        swprintf(timing, _countof(timing), L"load_ms=%.3f via=%ls", total_ms, via);
    }

    if (SUCCEEDED(lhr) && res.texture) {
        std::lock_guard<std::mutex> lk(g_lock);
        auto it = g_replacements.find(task.hash);
        // 加载期间该 dev 可能已被另一线程置终态，不能把成功结果写回。
        if (it != g_replacements.end() &&
            (!it->second.texture || it->second.owner_device != dev) &&
            !LoadStateBlocksDevice(it->second, dev)) {
            if (it->second.srv) {
                RepSrvRemove(it->second.srv);
                QueueRelease(it->second.srv);
                it->second.srv = nullptr;
            }
            if (it->second.texture) {
                g_cacheBytesTotal.fetch_sub(it->second.mem_bytes, std::memory_order_relaxed);
                QueueRelease(it->second.texture);
            }
            it->second.texture = res.texture;
            it->second.owner_device = dev;
            it->second.concrete_format = res.format;
            it->second.ready_fence = res.ready_fence;
            it->second.mem_bytes = EstimateTextureMemory(res.format, res.width, res.height,
                                                         res.mip_levels, res.array_size);
            it->second.last_used = GetTickCount64();
            g_cacheBytesTotal.fetch_add(it->second.mem_bytes, std::memory_order_relaxed);
            IdleIndexUpdate(task.hash, it->second.last_used);
            TL_LOG_IF(1, L"[HIT ] tex hash=0x%08X %lsreplaced dev=%p dds=%ls %ls",
                      task.hash, ::tloader::g_async_load ? L"(async) " : L"", dev,
                      task.path.c_str(), timing);
        } else {
            QueueRelease(res.texture);
        }
    } else {
        const LoadState fail_state = res.skipped ? LoadState::Skipped : LoadState::Failed;
        bool first_terminal = false;
        {
            std::lock_guard<std::mutex> lk(g_lock);
            auto it = g_replacements.find(task.hash);
            if (it != g_replacements.end() &&
                !(it->second.texture && it->second.owner_device == dev)) {
                first_terminal = (FindLoadState(it->second, dev) == LoadState::None);
                SetLoadState(it->second, dev, fail_state);
            }
        }
        if (first_terminal) {
            if (fail_state == LoadState::Skipped)
                TL_LOG_IF(1, L"[skip] tex hash=0x%08X dds over max_texture_side %ls",
                          task.hash, timing);
            else
                TL_LOG(L"[fail] tex hash=0x%08X load failed hr=0x%08X dev=%p (%ls) %ls",
                       task.hash, lhr, dev, task.path.c_str(), timing);
        }
    }
}

static uint64_t LoadQpcNow()
{
    LARGE_INTEGER c {};
    QueryPerformanceCounter(&c);
    return (uint64_t)c.QuadPart;
}

static double LoadQpcMs(uint64_t a, uint64_t b)
{
    static const uint64_t freq = []() -> uint64_t
    {
        LARGE_INTEGER f {};
        QueryPerformanceFrequency(&f);
        return (uint64_t)f.QuadPart;
    }();
    if (freq == 0 || b <= a)
        return 0.0;
    return (double)(b - a) * 1000.0 / (double)freq;
}

static void ExecuteLoadTask(const AsyncLoadTask &task)
{
    ID3D11Device *dev = task.device ? task.device : g_device;
    if (!dev || !task.loader)
        return;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        auto it = g_replacements.find(task.hash);
        if (it == g_replacements.end() ||
            (it->second.texture && it->second.owner_device == dev) ||
            LoadStateBlocksDevice(it->second, dev))
            return;
    }
    TextureLoadResult res;
    HRESULT lhr;
    const uint64_t t0 = LoadQpcNow();
    {
        CreateTextureReentryGuard reentry_guard;
        lhr = task.loader->load(dev, task.path.c_str(), &res);
    }
    const double elapsed_ms = LoadQpcMs(t0, LoadQpcNow());
    const wchar_t *via = (::tloader::g_async_load == 1) ? L"async" : L"sync";
    CommitLoadResult(task, dev, lhr, res, elapsed_ms, via);
}

// 2026-12-22：从流水线任务表移除并在锁外释放 device 引用。
static void ErasePipelineTask(const std::shared_ptr<PipelineTask> &task)
{
    ID3D11Device *dev = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_pipeMutex);
        const PipelineKey key{task->base.hash, task->base.device};
        auto it = g_pipeTasks.find(key);
        if (it != g_pipeTasks.end() && it->second == task)
            g_pipeTasks.erase(it);
        dev = task->base.device;
        task->base.device = nullptr;
    }
    if (dev)
        dev->Release();
}

// DDS 后台线程：只读文件到内存，绝不调用 D3D。
DWORD WINAPI PipelineDdsReadThread(LPVOID)
{
    while (true)
    {
        std::shared_ptr<PipelineTask> task;
        {
            std::unique_lock<std::mutex> lk(g_pipeMutex);
            g_pipeDdsCv.wait(lk, [] {
                return !g_pipeDdsInput.empty() || g_shutdownRequested.load(std::memory_order_acquire);
            });
            // Review 2：停机时不排空未开始任务；收到信号立即退出，避免拖满 DllMain 等待窗口。
            if (g_shutdownRequested.load(std::memory_order_acquire))
            {
                g_workerExited.fetch_add(1, std::memory_order_release);
                return 0;
            }
            task = g_pipeDdsInput.front();
            g_pipeDdsInput.pop_front();
            // dds_queued 保持 true 直到任务完成：否则后台读取期间首次绑定会把同一任务再次入队。
        }
        std::vector<uint8_t> bytes;
        const uint64_t t0 = LoadQpcNow();
        const HRESULT hr = ReadDdsFileForPrefetch(task->base.path.c_str(), &bytes);
        const double ms = LoadQpcMs(t0, LoadQpcNow());
        {
            std::lock_guard<std::mutex> lk(g_pipeMutex);
            task->bytes = std::move(bytes);
            task->read_hr = hr;
            task->read_ms = ms;
            task->worker_done = true;
            g_pipeDdsReady.push_back(task);
            if (task->gpu_wanted)
                g_pipeMaybe.store(true, std::memory_order_release);
        }
    }
}

// GDDS 后台完成线程：作业已在渲染线程提交，可多个同时在途；这里串行收尾不会阻止 GPU 重叠执行。
DWORD WINAPI PipelineGddsWaitThread(LPVOID)
{
    while (true)
    {
        std::shared_ptr<PipelineTask> task;
        {
            std::unique_lock<std::mutex> lk(g_pipeMutex);
            g_pipeGddsCv.wait(lk, [] {
                return !g_pipeGddsWait.empty() || g_shutdownRequested.load(std::memory_order_acquire);
            });
            // 停机时不再取下一个等待项；正在 Finish 的作业由 RequestAbortPendingWaits 促使其
            // 在 50ms 轮询内放弃等待并保活仍在飞行的请求，然后本线程在下一轮立即退出。
            if (g_shutdownRequested.load(std::memory_order_acquire))
            {
                g_workerExited.fetch_add(1, std::memory_order_release);
                return 0;
            }
            task = g_pipeGddsWait.front();
            g_pipeGddsWait.pop_front();
        }
        tloader_gdds::GddsJob *job = task->job;
        const uint64_t t0 = LoadQpcNow();
        tloader_gdds::FinishGddsLoad(job);
        task->wait_ms = LoadQpcMs(t0, LoadQpcNow());
        {
            std::lock_guard<std::mutex> lk(g_pipeMutex);
            g_pipeGddsDone.push_back(task);
            g_pipeMaybe.store(true, std::memory_order_release);
        }
    }
}

// 渲染线程泵：仅在 SSR 入口且 g_pipeMaybe 置位时进入；不在每 draw 做计时/字符串。
static void PumpPipelineOnRenderThread()
{
    if (!g_pipeMaybe.load(std::memory_order_acquire))
        return;

    std::vector<std::shared_ptr<PipelineTask>> ready_dds;
    std::vector<std::shared_ptr<PipelineTask>> ready_gdds;
    std::vector<std::shared_ptr<PipelineTask>> starts;
    {
        std::lock_guard<std::mutex> lk(g_pipeMutex);
        for (auto it = g_pipeDdsReady.begin(); it != g_pipeDdsReady.end();)
        {
            if ((*it)->gpu_wanted)
            {
                ready_dds.push_back(*it);
                it = g_pipeDdsReady.erase(it);
                if (g_pipeDdsBuffered > 0)
                    --g_pipeDdsBuffered;
            }
            else
                ++it;
        }
        ready_gdds.assign(g_pipeGddsDone.begin(), g_pipeGddsDone.end());
        g_pipeGddsDone.clear();
        size_t avail = g_pipeGddsActive < kPipelineGddsMaxInFlight
                           ? kPipelineGddsMaxInFlight - g_pipeGddsActive : 0;
        for (auto it = g_pipeGddsPending.begin(); it != g_pipeGddsPending.end() && avail > 0;)
        {
            if ((*it)->gpu_wanted)
            {
                starts.push_back(*it);
                it = g_pipeGddsPending.erase(it);
                ++g_pipeGddsActive;
                --avail;
            }
            else
                ++it;
        }
        // 新 wanted 由 Enqueue/worker 重新置位；当前可执行项已全部取走。
        g_pipeMaybe.store(false, std::memory_order_release);
    }

    for (const auto &task : ready_dds)
    {
        TextureLoadResult res {};
        HRESULT hr = task->read_hr;
        double submit_ms = 0.0;
        if (SUCCEEDED(hr))
        {
            const uint64_t t0 = LoadQpcNow();
            {
                CreateTextureReentryGuard reentry_guard;
                hr = LoadDdsTextureFromPrefetched(task->base.device, task->bytes.data(),
                                                  task->bytes.size(), &res);
            }
            submit_ms = LoadQpcMs(t0, LoadQpcNow());
        }
        const double total_ms = task->read_ms + submit_ms;
        std::vector<uint8_t>().swap(task->bytes);
        { ID3D11Device *dev = task->base.device;
          CommitLoadResult(task->base, dev, hr, res, total_ms, L"pipeline-dds",
                           task->read_ms, submit_ms, 0.0); }
        g_pipelineDdsCount.fetch_add(1, std::memory_order_relaxed);
        ErasePipelineTask(task);
    }

    for (const auto &task : ready_gdds)
    {
        TextureLoadResult res {};
        const int st = tloader_gdds::TakeGddsResult(task->job, &res);
        const HRESULT hr = (st == 1) ? S_OK : E_FAIL;
        const double total_ms = task->submit_ms + task->wait_ms;
        CommitLoadResult(task->base, task->base.device, hr, res, total_ms, L"pipeline-gdds",
                         0.0, task->submit_ms, task->wait_ms);
        g_pipelineGddsCount.fetch_add(1, std::memory_order_relaxed);
        tloader_gdds::DestroyGddsJob(task->job);
        task->job = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_pipeMutex);
            if (g_pipeGddsActive > 0)
                --g_pipeGddsActive;
        }
        ErasePipelineTask(task);
    }

    for (const auto &task : starts)
    {
        tloader_gdds::GddsJob *job = nullptr;
        bool skipped = false;
        const uint64_t t0 = LoadQpcNow();
        {
            CreateTextureReentryGuard reentry_guard;
            // 流水线没有走同步 LoadGddsTextureEntry 的惰性初始化；第一张 GDDS 在渲染线程初始化。
            if (!tloader_gdds::Active() && !tloader_gdds::Failed())
                tloader_gdds::Initialize(task->base.device);
            if (tloader_gdds::Active())
                job = tloader_gdds::BeginGddsLoad(task->base.path.c_str(), task->base.device, &skipped);
        }
        const double submit_ms = LoadQpcMs(t0, LoadQpcNow());
        task->submit_ms = submit_ms;
        if (!job)
        {
            TextureLoadResult res {};
            // Review 2：Begin 因 max_texture_side 拒绝时必须保留 skipped 语义，否则会误记终态 Failed。
            res.skipped = skipped;
            CommitLoadResult(task->base, task->base.device, E_FAIL, res, submit_ms,
                             L"pipeline-gdds", 0.0, submit_ms, 0.0);
            g_pipelineGddsCount.fetch_add(1, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lk(g_pipeMutex);
                if (g_pipeGddsActive > 0)
                    --g_pipeGddsActive;
            }
            ErasePipelineTask(task);
            continue;
        }
        task->job = job;
        {
            std::lock_guard<std::mutex> lk(g_pipeMutex);
            g_pipeGddsWait.push_back(task);
        }
        g_pipeGddsCv.notify_one();
    }
    // 本轮释放了完成的 GDDS 槽位，或 Begin 失败提前退还了槽位：若仍有 wanted
    // 等待项，重新置位让下一次绑定继续发起；否则无 worker 事件会把它们唤醒。
    {
        std::lock_guard<std::mutex> lk(g_pipeMutex);
        if (g_pipeGddsActive < kPipelineGddsMaxInFlight)
        {
            for (const auto &t : g_pipeGddsPending)
            {
                if (t->gpu_wanted)
                {
                    g_pipeMaybe.store(true, std::memory_order_release);
                    break;
                }
            }
        }
    }
}

// DllMain：线程已 join 后释放流水线缓存。若极端超时仍有在途 GDDS 作业，
// 不销毁其 GddsJob（驱动仍可能写事件/纹理），宁可随进程退出泄漏也不能 UAF。
static void PipelineShutdownCleanup()
{
    std::vector<std::shared_ptr<PipelineTask>> tasks;
    {
        std::lock_guard<std::mutex> lk(g_pipeMutex);
        for (auto &kv : g_pipeTasks)
            tasks.push_back(kv.second);
        g_pipeTasks.clear();
        g_pipeDdsInput.clear();
        g_pipeDdsReady.clear();
        g_pipeGddsPending.clear();
        g_pipeGddsWait.clear();
        g_pipeGddsDone.clear();
        g_pipeMaybe.store(false, std::memory_order_release);
    }
    for (const auto &task : tasks)
    {
        if (task->job)
        {
            TextureLoadResult unused {};
            const int st = tloader_gdds::TakeGddsResult(task->job, &unused);
            if (st == 1 && unused.texture)
                unused.texture->Release();
            if (st != 0)
                tloader_gdds::DestroyGddsJob(task->job);
            task->job = nullptr;
        }
        if (task->base.device)
            task->base.device->Release();
    }
}

// ---------------------------------------------------------------------------
// 通用 SRV 替换 hook（应用于全部着色器阶段）
// 飘带/布料模拟可能在 VS/CS 阶段采样纹理，只替换 PS 会导致阶段间数据不一致
// （VS 读原纹理、PS 读替换纹理 → 摆动异常 + 闪烁）。因此所有阶段统一替换。
// ---------------------------------------------------------------------------

typedef void(STDMETHODCALLTYPE *SetShaderResources_t)(ID3D11DeviceContext *,
    UINT, UINT, ID3D11ShaderResourceView *const *);

// 每个阶段独立的原函数指针（Detours 按地址挂钩）
SetShaderResources_t g_real_ssr[6] = {nullptr};
static const wchar_t *g_stage_name[6] = {
    L"PS", L"VS", L"GS", L"HS", L"DS", L"CS"
};

// [bind] 等级 2 诊断的"每个 hash 只记首次"状态（2026-09-24）。
// 见 HookSetShaderResourcesCommon 内的说明：原来每次绑定都记一行，
// 实机 140 秒 899,670 行 / 75 MB，且 log.cpp 每行 fflush ⇒ 渲染线程被写盘拖住。
static std::mutex g_bind_log_mutex;
static std::set<uint32_t> g_bind_logged;
static std::atomic<uint64_t> g_bind_log_suppressed{0};

static void STDMETHODCALLTYPE HookSetShaderResourcesCommon(
    ID3D11DeviceContext *This,
    UINT StartSlot, UINT NumViews,
    ID3D11ShaderResourceView *const *ppShaderResourceViews,
    SetShaderResources_t real,
    int stageIdx)
{
    // 渲染线程批量释放：非渲染线程排队的 D3D11 对象在此释放，与游戏提交串行
    // （避免 AMD 驱动 worker 在对象释放后仍引用 → 快速切换角色崩溃）。
    FlushPendingRelease();

    // 极速通道：未启用替换（g_activeCount==0）时，单条内存读直接透传。
    // 这是 93万次/秒调用下成本最低的形态：1 次 volatile 读 + 1 次间接跳转。
    if (g_activeCount == 0) {
        real(This, StartSlot, NumViews, ppShaderResourceViews);
        return;
    }

    // 2026-12-23（Review 2）：泵放在极速通道之后，无活跃替换时保持原零开销透传；
    // 且仅对已绑定的立即上下文泵，避免 Deferred Context 在非渲染线程触发建纹理/DS 提交。
    if (::tloader::g_async_load == 2 && This != nullptr && This == g_context)
        PumpPipelineOnRenderThread();

    // 有活跃替换资源：遍历判断本次绑定是否含替换资源。
    // 两级无锁判定（均不解引用/无 COM 调用）：
    //   1) SRV 指针即替换视图（我们创建过）→ 无需处理，直接透传
    //   2) 否则 GetResource 查原纹理是否在 activeArr（需替换）
    // 对"反复绑定替换 SRV"的常见场景省掉每次 GetResource/Release COM 调用。
    bool anyHit = false;
    for (UINT i = 0; i < NumViews; i++) {
        ID3D11ShaderResourceView *srv = ppShaderResourceViews[i];
        if (!srv)
            continue;
        if (RepSrvContains(srv))
            continue; // 替换视图：无需再替换
        ID3D11Resource *res = nullptr;
        srv->GetResource(&res);
        if (!res)
            continue;
        if (ActiveContains(res)) {
            anyHit = true;
            res->Release();
            break;
        }
        res->Release();
    }

    // 本绑定无替换资源 → 直接透传
    if (!anyHit) {
        real(This, StartSlot, NumViews, ppShaderResourceViews);
        return;
    }

    // 慢路径：拷贝数组，逐项替换；获取当前 Context 实际所属 ID3D11Device 杜绝跨设备绑定
    ID3D11Device *ctxDev = nullptr;
    if (This)
        This->GetDevice(&ctxDev);
    ID3D11ShaderResourceView **views =
        (ID3D11ShaderResourceView **)_malloca(sizeof(void *) * NumViews);
    memcpy(views, ppShaderResourceViews, sizeof(void *) * NumViews);
    // 2026-11-23：这里原本有一版「窗口内跳过替换」的判定（读每 slot 的私有数据 +
    // 时钟比较）。它属于一个从未进入本仓库历史的本地实验，已整体移除，无残留。
    // 移除依据：那版实验在实机上从未走到有效分支，只承担了每 slot 一次 GetPrivateData
    // 的代价；而它的前提由机制推翻 —— 该 API 更新的纹理都是运行期创建、无初始数据、
    // 从未被哈希，因此不可能出现在替换集里（见 HookUpdateSubresource 上方）。
    // 现在的语义回到最简单的一条：hash 命中就替换，不看这张纹理是否被更新过。
    // 为什么这不会退回到「永久失效」：判断依据不再是任何资源级标记，而是「有没有命中
    // 替换表」—— 替换表由 mod 驱动，与游戏怎么写纹理无关。
    for (UINT i = 0; i < NumViews; i++) {
        ID3D11ShaderResourceView *srv = views[i];
        if (!srv)
            continue;
        ID3D11Resource *res = nullptr;
        srv->GetResource(&res);
        if (!res)
            continue;
        uint32_t hash = 0;
        if (!GetResourceHash(res, &hash))
            hash = 0;
        if (hash) {
            // 一次锁内判定：条目存在且纹理已加载 → 建 SRV；
            // 条目存在但纹理为空（显存淘汰）→ 重新异步加载；
            // 条目不存在（原纹理全销毁）→ 跳过（保留原纹理）。
            // （移除独立 g_hasReplacement 集：g_replacements.find 即判定，
            //   省一次 shared_lock + unordered_set 查询。）
            // 2026-12-21（issue #29）：同一个 g_lock 块内同时取终态快照与 need_reload
            // （合并成一次取锁，避免每 slot 多一次锁）；终态设备不再 EnqueueLoad 重试，也不建 SRV。
            bool terminal = false;
            bool need_reload = false;
            {
                std::lock_guard<std::mutex> lk(g_lock);
                auto it = g_replacements.find(hash);
                if (it != g_replacements.end()) {
                    terminal = LoadStateBlocksDevice(it->second, ctxDev);
                    if (!terminal &&
                        (!it->second.texture ||
                         (it->second.owner_device && ctxDev && it->second.owner_device != ctxDev)))
                        need_reload = true;
                }
            }
            if (terminal)
            {
                // 2026-12-21（issue #29）：该 (hash, ctxDev) 已是失败/跳过终态——
                // 不再 EnqueueLoad 重试，也不建 SRV；把原纹理从活跃集移除（锁外），
                // 否则 g_activeCount 不归零、极速通道永远走不到。
                ActiveRemove(res);   // 锁外；g_activeMutex
                res->Release();      // 锁外；g_lock 内不 Release（D3D 回调可能反向等 g_lock）
                continue;
            }
            if (need_reload) {
                // 重新异步加载被淘汰的替换纹理
                std::wstring dds_path;
                {
                    auto oit = g_overrides.find(hash);
                    if (oit != g_overrides.end())
                        dds_path = oit->second.dds_path;
                }
                if (!dds_path.empty())
                    EnqueueLoad(hash, std::move(dds_path), ctxDev, true);
            } else {
                // 读取原 SRV 的视图描述，创建格式/mip 一致的替换 SRV
                D3D11_SHADER_RESOURCE_VIEW_DESC origDesc;
                srv->GetDesc(&origDesc);
                ID3D11ShaderResourceView *rep = CreateReplacementSRV(hash, &origDesc, ctxDev, This);
                if (rep) {
                    views[i] = rep;
                    InterlockedIncrement(&g_stats_bound);
                    // 2026-09-22：`stageIdx` 形参与 `g_stage_name[]`
                    // 此前都是**死代码**（形参从未使用、名字表从未被引用）。
                    // 这里把它们用于**等级 2** 的绑定诊断。
                    //
                    // ⚠️ 2026-09-24：原实现在**每次绑定**都记一行，注释断言
                    // "只有排查时才打开，因此不影响热路径成本" —— **该判断不成立**：
                    // 实机日志 140 秒产出 899,670 行 / 75 MB（≈6,400 行/秒），
                    // 而 log.cpp 是**每行 fflush** ⇒ 渲染线程每秒上万次写盘系统调用。
                    // 现改为**每个 hash 只记首次绑定**（替换条目有限 ⇒ 行数有限），
                    // 已足够回答"替换是在哪个着色器阶段生效的"；被抑制的行数计入
                    // [stat] 的 bind_log_suppressed，**不会静默丢失**。
                    bool first_bind = false;
                    {
                        std::lock_guard<std::mutex> lk(g_bind_log_mutex);
                        first_bind = g_bind_logged.insert(hash).second;
                    }
                    if (first_bind) {
                        const wchar_t *stage = (stageIdx >= 0 && stageIdx < 6)
                            ? g_stage_name[stageIdx] : L"?";
                        TL_LOG_IF(2, L"[bind] stage=%ls slot=%u hash=0x%08X -> replacement SRV",
                                  stage, StartSlot + i, hash);
                    } else {
                        g_bind_log_suppressed.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }
        res->Release();
    }

    real(This, StartSlot, NumViews, views);

    // 释放我们 AddRef 过的替换 SRV 引用与 ctxDev，避免引用计数无限增长
    for (UINT i = 0; i < NumViews; i++) {
        if (views[i] && views[i] != ppShaderResourceViews[i])
            views[i]->Release();
    }
    if (ctxDev)
        ctxDev->Release();
    _freea(views);
}

// 六个阶段的薄包装：转发给通用实现 + 各自的原函数指针
static void STDMETHODCALLTYPE Hook_PS(ID3D11DeviceContext *t, UINT a, UINT b,
    ID3D11ShaderResourceView *const *c) { HookSetShaderResourcesCommon(t, a, b, c, g_real_ssr[0], 0); }
static void STDMETHODCALLTYPE Hook_VS(ID3D11DeviceContext *t, UINT a, UINT b,
    ID3D11ShaderResourceView *const *c) { HookSetShaderResourcesCommon(t, a, b, c, g_real_ssr[1], 1); }
static void STDMETHODCALLTYPE Hook_GS(ID3D11DeviceContext *t, UINT a, UINT b,
    ID3D11ShaderResourceView *const *c) { HookSetShaderResourcesCommon(t, a, b, c, g_real_ssr[2], 2); }
static void STDMETHODCALLTYPE Hook_HS(ID3D11DeviceContext *t, UINT a, UINT b,
    ID3D11ShaderResourceView *const *c) { HookSetShaderResourcesCommon(t, a, b, c, g_real_ssr[3], 3); }
static void STDMETHODCALLTYPE Hook_DS(ID3D11DeviceContext *t, UINT a, UINT b,
    ID3D11ShaderResourceView *const *c) { HookSetShaderResourcesCommon(t, a, b, c, g_real_ssr[4], 4); }
static void STDMETHODCALLTYPE Hook_CS(ID3D11DeviceContext *t, UINT a, UINT b,
    ID3D11ShaderResourceView *const *c) { HookSetShaderResourcesCommon(t, a, b, c, g_real_ssr[5], 5); }

// 六个阶段的钩子入口表。提为文件级，供 HookContext 安装与 UninstallHooks 卸载共用。
// 旧实现把这张表放在 HookContext 函数内（局部数组），卸载时无从取得 →
// 六个 SetShaderResources 钩子**无法 DetourDetach**，DLL 卸载后游戏仍会跳进
// 已解除映射的 trampoline。
static SetShaderResources_t const g_stage_hooks[6] = {Hook_PS, Hook_VS, Hook_GS, Hook_HS, Hook_DS, Hook_CS};

// ---------------------------------------------------------------------------
// Hook: UpdateSubresource —— 只计数，**不改任何替换行为**（2026-11-23 重写）
// ---------------------------------------------------------------------------
//
// ---- 为什么这里只计数、不做任何抑制（依据见下，附证据等级）----
// 2026-11-22 曾实现过一版「TTL 抑制」：把最后更新时间戳写进原纹理私有数据，绑定慢路径
// 在窗口内跳过替换、窗口过后恢复。**该实现只存在于本地构型，从未进入本仓库历史**
// （`git log --all -S'update_suppress_ms'` 在仓库内 0 命中），已整体回滚、无残留代码。
//
// 回滚依据（E2 实机，证据为仓库外的本机日志，非本仓库可复现产物）：
// 原神 107 秒一局，`upd_calls=166018`（约 1550 次/秒），而**命中替换集 0 次** ⇒
// 该功能在本游戏版本上没有作用对象。
// 仓库内可复核的那一半是这个字段本身：`upd_calls` 就在 [stat] 行尾，任何一局日志
// 都能读出调用次数；「命中 0 次」由机制保证，见下段。
// 机制原因（唯一哈希入口，见 HookCreateTexture2D）：只有**带初始数据**的纹理才被哈希、
// 才会进替换集（它们是加载期创建的静态纹理）；而游戏用 UpdateSubresource 更新的纹理
// 是运行期创建、无初始数据的，从没被哈希过 ⇒ 两个集合不相交。
//
// ---- 为什么不标记（三条理由）----
// 1. **不标记 ⇒ 替换在更新之后保持**。旧的 MarkDynamic 走 SetPrivateData 打在**原纹理**
//    上，而 D3D11 私有数据没有删除语义（只能覆盖、不能删）⇒ 标记**不可撤销**，绑定路径
//    的 IsDynamic() 于是**永久**跳过该纹理 ⇒ 替换永久失效。这正是探针 G / G′ 测到的缺陷
//    （G = HEAD 测得蓝、G′ = 2.2.0 测得蓝；`f07bb04` 只修了 CopyResource 一处）。
//    删掉标记是**唯一**能保证「更新之后替换仍在」的形态。
// 2. **实测该分支从不命中**：166,018 次调用、0 次命中替换集 ⇒ 标记与否对画面**零影响**，
//    但「不标记」避免了永久失效的潜在风险。即使将来某个游戏/场景真的会更新被替换的纹理，
//    不标记的后果也只是「短暂显示过期内容」，而不是「这张贴图的 mod 永久不生效」。
// 3. 与 `f07bb04` 对 CopyResource 的取舍一致：**内容可能过期 ≪ 替换永久失效**。
//    同一产品两处同类事件不该给相反的取舍 —— 而 HEAD 时期恰恰就是相反的。
//
// ---- 与 `f07bb04` 的关系 ----
// `f07bb04` 只把 CopyResource 那条路径改成「不标记」，UpdateSubresource 这条一直是
// 旧形态（永久标记）。本条把它对齐：钩子只计数、零行为改动 —— 2026-11-23 之后这是
// 本文件里唯一一条「只计数」钩子（CopyResource 那条已整体删除，理由见原
// HookCopyResource 位置留下的说明）。
//
// ---- 保留钩子的唯一理由 ----
// 低成本判别「实机上这条路径到底会不会发生」（计数见 g_update_subresource_calls）。
// 它**不影响任何替换行为**，也不写任何私有数据。
//
// ⚠️ 2026-11-23 实测限制（诚实记录，未变）：本钩子只覆盖
// ID3D11DeviceContext::UpdateSubresource。UpdateSubresource1（ID3D11DeviceContext1）与
// CopySubresourceRegion **未 hook** ⇒ 走这两条入口的写入连计数都拿不到。
// 游戏是否用到它们**未核实**（缺游戏侧调用证据）。
// ⚠️ 计数本身的 CPU 代价**未量化**：实测约 1550 次/秒，每次一个 relaxed 原子自增。
// 要量化必须用无诊断构建 + 外部帧时间工具（AGENTS.md §二.5 禁止在热路径加计时探针）。

typedef void(STDMETHODCALLTYPE *UpdateSubresource_t)(ID3D11DeviceContext *,
    ID3D11Resource *, UINT, const D3D11_BOX *, const void *, UINT, UINT);
UpdateSubresource_t g_real_update_subresource = nullptr;

static void STDMETHODCALLTYPE HookUpdateSubresource(
    ID3D11DeviceContext *This,
    ID3D11Resource *pDstResource,
    UINT DstSubresource,
    const D3D11_BOX *pDstBox,
    const void *pSrcData,
    UINT SrcRowPitch,
    UINT SrcDepthPitch)
{
    // 只计数，不改行为（2026-11-23）。
    // 计数放在最前、无条件：它回答「这个 API 被调用了吗」，与配置无关（本钩子现在
    // 也没有任何配置键）。删掉其它判定之后，AGENTS.md §二.6 的「最便宜的检查放最前」
    // 自然满足 —— 这里只剩一次 relaxed 原子自增加一次转发。
    g_update_subresource_calls.fetch_add(1, std::memory_order_relaxed);
    g_real_update_subresource(This, pDstResource, DstSubresource, pDstBox,
                              pSrcData, SrcRowPitch, SrcDepthPitch);
}

// ---------------------------------------------------------------------------
// 这里曾经是 CopyResource 钩子，2026-11-23 删除 —— **不要重新加回来**
// ---------------------------------------------------------------------------
// 删除依据（2026-11-23 一局实机，约 232 秒，日志在仓库外，E2）：该钩子被调用
// `copy_calls=56220` 次而命中 `copy_hits=0` 次，`[copy]` 行 0 条 ⇒ 该路径从未命中替换纹理。
// ⚠️ `copy_calls` / `copy_hits` 是**旧构建**的 `[stat]` 字段（2026-11-23 随本钩子一并删除）。
//    拿当前构建的 `[stat]` 行去 grep 这两个名字必然一无所获 —— 那是字段没了，不是日志丢了。
//
// ---- 这两个判据的适用范围：有边界的等价，**不是**恒等式 ----
// `copy_hits` 的谓词是「dst 已在 `g_activeArr` 登记」：
//   `pDstResource && g_activeCount != 0 && ActiveContains(pDstResource)`
// 绑定路径**入口**用的也是这个谓词：`HookSetShaderResourcesCommon` 里的 anyHit 预扫逐项
// 调 `ActiveContains`、命中即 break —— 但它是**批次级入口闸门**（「这批绑定里有没有任意
// 一个资源在活跃集」），**不是**逐项判据。真正决定「某一项换不换」的是慢路径里的
// `GetResourceHash(res,&hash)` + `g_replacements.find(hash)` + `entry.texture != nullptr`，
// **不逐项查 `g_activeArr`**。
// ⇒ 反例（代码可证，不需要实机）：纹理成功 `SetResourceHash`、替换条目也建好了，但
//    `ActiveAdd` 被跳过。成因有二，两个都在本文件里：
//    (a) `g_activeArr`(4096) 写满被丢弃 —— 有计数（`g_activeOverflow`，见 `ActiveAdd`）；
//    (b) `SetPrivateDataInterface` 失败（见 `HookCreateTexture2D`）—— 回退 refcount 并
//        delete tracker，不进活跃集。该失败从 2026-11-23 起**有痕迹**：累计计数
//        `g_trackerAttachFail`（`[stat]` 的 `tracker_fail=`）+ 首次/每 1024 次一行 `[warn]`。
//    这类纹理不在活跃集 ⇒ `copy_hits` 不计；但只要它与任一活跃资源在**同一次**
//    SetShaderResources 调用里被绑定，anyHit 即为真、进慢路径，它照样按 hash 被替换
//    ⇒ 一旦发生丢弃或挂载失败，两个判据**必然分叉**。
// ⇒ 两者只在「`activeArr` 无丢弃（overflow==0）**且** tracker 全部挂载成功」时重合 ——
//    这正是 ARCHITECTURE.md §6.1 那四个前置条件（observe=0 / overflow=0 / matched>0 /
//    bound>0）存在的理由：只有它们同时成立，`copy_hits=0` 才能读成「该路径本局未命中替换」。
//    ⚠️ 本局（同一份 E2 日志）实测满足这四个条件，所以上面 `copy_hits=0` 的**结论在本局成立**；
//    但不能因此写成「无条件恒等 / 不存在盲区」—— 它是有前置条件的等价。
//    另需注明：2026-11-23 起 (b) 那条路径**也可观测**了 —— 读同一行的
//    `tracker_fail=0`（并有 `hash_fail=0` 覆盖 hash 写入侧），即可确认「跟踪器全部挂载成功」，
//    于是「四个前置条件 + tracker_fail==0 + hash_fail==0」构成完整的判据，不再是不可知项。
//
// 结论不变：钩子只为一次性判别而存在 —— 留着就是给每个玩家多付一次 DetourAttach，
// 外加每次 CopyResource 一次原子自增，却不再回答任何问题。
// ⚠️ 将来若需要再判一次，用诊断构建或外部 D3D11 捕获，不要放进常驻钩子（与
//    UpdateSubresource 钩子区分：那个仍在回答「这个 API 被调用了吗」）。
// ⚠️ 镜像 vtable 结构体里的 CopyResource 成员**保留**：删掉会让其后成员整体左移 8 字节，
//    vtbl->UpdateSubresource 将指向 CopyResource —— 编译通过但 Detours 静默挂错函数。

// ---------------------------------------------------------------------------
// vtable hook 安装
// ---------------------------------------------------------------------------
// 槽位号一律不硬编码：通过下面的镜像 vtable 结构体按成员名取函数指针，
// 由编译器计算偏移，版本迭代（d3d11.h 不变更 ABI）依然安全。

// ---------------------------------------------------------------------------
// 镜像 vtable 结构体：按成员名访问（编译期定偏移，零硬编码槽位号）
// 布局与 d3d11.h 的 ID3D11DeviceContext 虚函数声明顺序一致。
// ---------------------------------------------------------------------------

struct D3D11DeviceContextVtblMirror
{
    // IUnknown
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(ID3D11DeviceContext *, REFIID, void **);
    ULONG   (STDMETHODCALLTYPE *AddRef)(ID3D11DeviceContext *);
    ULONG   (STDMETHODCALLTYPE *Release)(ID3D11DeviceContext *);
    // ID3D11DeviceChild
    void    (STDMETHODCALLTYPE *GetDevice)(ID3D11DeviceContext *, ID3D11Device **);
    HRESULT (STDMETHODCALLTYPE *GetPrivateData)(ID3D11DeviceContext *, REFGUID, UINT *, void *);
    HRESULT (STDMETHODCALLTYPE *SetPrivateData)(ID3D11DeviceContext *, REFGUID, UINT, const void *);
    HRESULT (STDMETHODCALLTYPE *SetPrivateDataInterface)(ID3D11DeviceContext *, REFGUID, const IUnknown *);
    // ID3D11DeviceContext
    void (STDMETHODCALLTYPE *VSSetConstantBuffers)(ID3D11DeviceContext *, UINT, UINT, ID3D11Buffer *const *);
    void (STDMETHODCALLTYPE *PSSetShaderResources)(ID3D11DeviceContext *, UINT, UINT, ID3D11ShaderResourceView *const *);
    void (STDMETHODCALLTYPE *PSSetShader)(ID3D11DeviceContext *, ID3D11PixelShader *, ID3D11ClassInstance *const *, UINT);
    void (STDMETHODCALLTYPE *PSSetSamplers)(ID3D11DeviceContext *, UINT, UINT, ID3D11SamplerState *const *);
    void (STDMETHODCALLTYPE *VSSetShader)(ID3D11DeviceContext *, ID3D11VertexShader *, ID3D11ClassInstance *const *, UINT);
    void (STDMETHODCALLTYPE *DrawIndexed)(ID3D11DeviceContext *, UINT, UINT, INT);
    void (STDMETHODCALLTYPE *Draw)(ID3D11DeviceContext *, UINT, UINT);
    HRESULT (STDMETHODCALLTYPE *Map)(ID3D11DeviceContext *, ID3D11Resource *, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE *);
    void (STDMETHODCALLTYPE *Unmap)(ID3D11DeviceContext *, ID3D11Resource *, UINT);
    void (STDMETHODCALLTYPE *PSSetConstantBuffers)(ID3D11DeviceContext *, UINT, UINT, ID3D11Buffer *const *);
    void (STDMETHODCALLTYPE *IASetInputLayout)(ID3D11DeviceContext *, ID3D11InputLayout *);
    void (STDMETHODCALLTYPE *IASetVertexBuffers)(ID3D11DeviceContext *, UINT, UINT, ID3D11Buffer *const *, const UINT *, const UINT *);
    void (STDMETHODCALLTYPE *IASetIndexBuffer)(ID3D11DeviceContext *, ID3D11Buffer *, DXGI_FORMAT, UINT);
    void (STDMETHODCALLTYPE *DrawIndexedInstanced)(ID3D11DeviceContext *, UINT, UINT, UINT, INT, UINT);
    void (STDMETHODCALLTYPE *DrawInstanced)(ID3D11DeviceContext *, UINT, UINT, UINT, UINT);
    void (STDMETHODCALLTYPE *GSSetConstantBuffers)(ID3D11DeviceContext *, UINT, UINT, ID3D11Buffer *const *);
    void (STDMETHODCALLTYPE *GSSetShader)(ID3D11DeviceContext *, ID3D11GeometryShader *, ID3D11ClassInstance *const *, UINT);
    void (STDMETHODCALLTYPE *IASetPrimitiveTopology)(ID3D11DeviceContext *, D3D11_PRIMITIVE_TOPOLOGY);
    void (STDMETHODCALLTYPE *VSSetShaderResources)(ID3D11DeviceContext *, UINT, UINT, ID3D11ShaderResourceView *const *);
    void (STDMETHODCALLTYPE *VSSetSamplers)(ID3D11DeviceContext *, UINT, UINT, ID3D11SamplerState *const *);
    void (STDMETHODCALLTYPE *Begin)(ID3D11DeviceContext *, ID3D11Asynchronous *);
    void (STDMETHODCALLTYPE *End)(ID3D11DeviceContext *, ID3D11Asynchronous *);
    HRESULT (STDMETHODCALLTYPE *GetData)(ID3D11DeviceContext *, ID3D11Asynchronous *, void *, UINT, UINT);
    void (STDMETHODCALLTYPE *SetPredication)(ID3D11DeviceContext *, ID3D11Predicate *, BOOL);
    void (STDMETHODCALLTYPE *GSSetShaderResources)(ID3D11DeviceContext *, UINT, UINT, ID3D11ShaderResourceView *const *);
    void (STDMETHODCALLTYPE *GSSetSamplers)(ID3D11DeviceContext *, UINT, UINT, ID3D11SamplerState *const *);
    void (STDMETHODCALLTYPE *OMSetRenderTargets)(ID3D11DeviceContext *, UINT, ID3D11RenderTargetView *const *, ID3D11DepthStencilView *);
    void (STDMETHODCALLTYPE *OMSetRenderTargetsAndUnorderedAccessViews)(ID3D11DeviceContext *, UINT, ID3D11RenderTargetView *const *, ID3D11DepthStencilView *, UINT, UINT, ID3D11UnorderedAccessView *const *, const UINT *);
    void (STDMETHODCALLTYPE *OMSetBlendState)(ID3D11DeviceContext *, ID3D11BlendState *, const FLOAT *, UINT);
    void (STDMETHODCALLTYPE *OMSetDepthStencilState)(ID3D11DeviceContext *, ID3D11DepthStencilState *, UINT);
    void (STDMETHODCALLTYPE *SOSetTargets)(ID3D11DeviceContext *, UINT, ID3D11Buffer *const *, const UINT *);
    void (STDMETHODCALLTYPE *DrawAuto)(ID3D11DeviceContext *);
    void (STDMETHODCALLTYPE *DrawIndexedInstancedIndirect)(ID3D11DeviceContext *, ID3D11Buffer *, UINT);
    void (STDMETHODCALLTYPE *DrawInstancedIndirect)(ID3D11DeviceContext *, ID3D11Buffer *, UINT);
    void (STDMETHODCALLTYPE *Dispatch)(ID3D11DeviceContext *, UINT, UINT, UINT);
    void (STDMETHODCALLTYPE *DispatchIndirect)(ID3D11DeviceContext *, ID3D11Buffer *, UINT);
    void (STDMETHODCALLTYPE *RSSetState)(ID3D11DeviceContext *, ID3D11RasterizerState *);
    void (STDMETHODCALLTYPE *RSSetViewports)(ID3D11DeviceContext *, UINT, const D3D11_VIEWPORT *);
    void (STDMETHODCALLTYPE *RSSetScissorRects)(ID3D11DeviceContext *, UINT, const D3D11_RECT *);
    void (STDMETHODCALLTYPE *CopySubresourceRegion)(ID3D11DeviceContext *, ID3D11Resource *, UINT, UINT, UINT, UINT, ID3D11Resource *, UINT, const D3D11_BOX *);
    void (STDMETHODCALLTYPE *CopyResource)(ID3D11DeviceContext *, ID3D11Resource *, ID3D11Resource *);
    void (STDMETHODCALLTYPE *UpdateSubresource)(ID3D11DeviceContext *, ID3D11Resource *, UINT, const D3D11_BOX *, const void *, UINT, UINT);
    void (STDMETHODCALLTYPE *CopyStructureCount)(ID3D11DeviceContext *, ID3D11Buffer *, UINT, ID3D11UnorderedAccessView *);
    void (STDMETHODCALLTYPE *ClearRenderTargetView)(ID3D11DeviceContext *, ID3D11RenderTargetView *, const FLOAT *);
    void (STDMETHODCALLTYPE *ClearUnorderedAccessViewUint)(ID3D11DeviceContext *, ID3D11UnorderedAccessView *, const UINT *);
    void (STDMETHODCALLTYPE *ClearUnorderedAccessViewFloat)(ID3D11DeviceContext *, ID3D11UnorderedAccessView *, const FLOAT *);
    void (STDMETHODCALLTYPE *ClearDepthStencilView)(ID3D11DeviceContext *, ID3D11DepthStencilView *, UINT, FLOAT, UINT8);
    void (STDMETHODCALLTYPE *GenerateMips)(ID3D11DeviceContext *, ID3D11ShaderResourceView *);
    void (STDMETHODCALLTYPE *SetResourceMinLOD)(ID3D11DeviceContext *, ID3D11Resource *, FLOAT);
    FLOAT (STDMETHODCALLTYPE *GetResourceMinLOD)(ID3D11DeviceContext *, ID3D11Resource *);
    void (STDMETHODCALLTYPE *ResolveSubresource)(ID3D11DeviceContext *, ID3D11Resource *, UINT, ID3D11Resource *, UINT, DXGI_FORMAT);
    void (STDMETHODCALLTYPE *ExecuteCommandList)(ID3D11DeviceContext *, ID3D11CommandList *, BOOL);
    void (STDMETHODCALLTYPE *HSSetShaderResources)(ID3D11DeviceContext *, UINT, UINT, ID3D11ShaderResourceView *const *);
    void (STDMETHODCALLTYPE *HSSetShader)(ID3D11DeviceContext *, ID3D11HullShader *, ID3D11ClassInstance *const *, UINT);
    void (STDMETHODCALLTYPE *HSSetSamplers)(ID3D11DeviceContext *, UINT, UINT, ID3D11SamplerState *const *);
    void (STDMETHODCALLTYPE *HSSetConstantBuffers)(ID3D11DeviceContext *, UINT, UINT, ID3D11Buffer *const *);
    void (STDMETHODCALLTYPE *DSSetShaderResources)(ID3D11DeviceContext *, UINT, UINT, ID3D11ShaderResourceView *const *);
    void (STDMETHODCALLTYPE *DSSetShader)(ID3D11DeviceContext *, ID3D11DomainShader *, ID3D11ClassInstance *const *, UINT);
    void (STDMETHODCALLTYPE *DSSetSamplers)(ID3D11DeviceContext *, UINT, UINT, ID3D11SamplerState *const *);
    void (STDMETHODCALLTYPE *DSSetConstantBuffers)(ID3D11DeviceContext *, UINT, UINT, ID3D11Buffer *const *);
    void (STDMETHODCALLTYPE *CSSetShaderResources)(ID3D11DeviceContext *, UINT, UINT, ID3D11ShaderResourceView *const *);
};

// ID3D11Device 的镜像 vtable（按成员名访问，编译期定偏移）
struct D3D11DeviceVtblMirror
{
    // IUnknown
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(ID3D11Device *, REFIID, void **);
    ULONG   (STDMETHODCALLTYPE *AddRef)(ID3D11Device *);
    ULONG   (STDMETHODCALLTYPE *Release)(ID3D11Device *);
    // ID3D11Device
    HRESULT (STDMETHODCALLTYPE *CreateBuffer)(ID3D11Device *, const D3D11_BUFFER_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Buffer **);
    HRESULT (STDMETHODCALLTYPE *CreateTexture1D)(ID3D11Device *, const D3D11_TEXTURE1D_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Texture1D **);
    HRESULT (STDMETHODCALLTYPE *CreateTexture2D)(ID3D11Device *, const D3D11_TEXTURE2D_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Texture2D **);
};

static void HookDevice(ID3D11Device *device)
{
    // 通过镜像 vtable 按成员名取函数指针，不硬编码槽位号
    const auto *vtbl = *(D3D11DeviceVtblMirror *const *)device;
    RealCreateTexture2D = (CreateTexture2D_t)vtbl->CreateTexture2D;
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(&(PVOID &)RealCreateTexture2D, HookCreateTexture2D);
    DetourTransactionCommit();
    TL_LOG(L"[ok  ] hooked CreateTexture2D @ %p", RealCreateTexture2D);
}

static void HookContext(ID3D11DeviceContext *context)
{
    // 通过镜像 vtable 按成员名取函数指针，杜绝硬编码槽位号错误
    const auto *vtbl = *(D3D11DeviceContextVtblMirror *const *)context;

    SetShaderResources_t funcs[6] = {
        (SetShaderResources_t)vtbl->PSSetShaderResources, // PS
        (SetShaderResources_t)vtbl->VSSetShaderResources, // VS
        (SetShaderResources_t)vtbl->GSSetShaderResources, // GS
        (SetShaderResources_t)vtbl->HSSetShaderResources, // HS
        (SetShaderResources_t)vtbl->DSSetShaderResources, // DS
        (SetShaderResources_t)vtbl->CSSetShaderResources, // CS
    };
    for (int i = 0; i < 6; i++)
        g_real_ssr[i] = funcs[i];

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    for (int i = 0; i < 6; i++)
        DetourAttach(&(PVOID &)g_real_ssr[i], g_stage_hooks[i]);
    // UpdateSubresource：只计数（2026-11-23 起不写私有数据、不改行为，见其上方注释）
    g_real_update_subresource = (UpdateSubresource_t)vtbl->UpdateSubresource;
    DetourAttach(&(PVOID &)g_real_update_subresource, HookUpdateSubresource);
    DetourTransactionCommit();
    for (int i = 0; i < 6; i++)
        TL_LOG(L"[ok  ] hooked %ls.SetShaderResources @ %p", g_stage_name[i], g_real_ssr[i]);
    TL_LOG(L"[ok  ] hooked UpdateSubresource @ %p", g_real_update_subresource);
}

// ---------------------------------------------------------------------------
// 入口
// ---------------------------------------------------------------------------

HMODULE g_self = nullptr;

} // namespace

static bool InstallCreateDeviceHook();

// 后台线程：d3d11 尚未加载时紧轮询安装 hook（兜底路径，避免错过设备创建）
DWORD WINAPI BootstrapThread(LPVOID)
{
    for (int i = 0; i < 4000; ++i) {
        if (g_hook_ready.load(std::memory_order_acquire))
            return 0;
        if (InstallCreateDeviceHook())
            return 0;
        Sleep(5);
    }
    TL_LOG(L"[warn] bootstrap gave up waiting for d3d11.dll");
    return 0;
}

// 后台替换纹理加载线程（两条：idx 0=GDDS，idx 1=DDS）：
// 消费对应队列，经统一加载器注册表执行加载，完成后更新替换表。
// 渲染线程只做轻量登记，避免切换角色时的帧时间尖峰。
// GDDS/DDS 各自独立消费——大 GDDS 任务不阻塞 DDS 小纹理；登记共享 g_lock。
DWORD WINAPI AsyncLoadThread(LPVOID param)
{
    const int idx = (int)(intptr_t)param;
    while (true) {
        AsyncLoadTask task;
        {
            std::unique_lock<std::mutex> lk(g_loadMutex);
            // 停机信号也唤醒等待：否则线程会永远卡在 cv.wait 上，
            // detach 时的 WaitForSingleObject 就会一直等到超时。
            g_loadCv[idx].wait(lk, [idx] {
                return !g_loadQueue[idx].empty() || g_shutdownRequested.load(std::memory_order_acquire);
            });
            if (g_shutdownRequested.load(std::memory_order_acquire))
            {
                g_workerExited.fetch_add(1, std::memory_order_release);
                return 0;   // 收到停机信号立即退出，不排空剩余队列
            }
            task = std::move(g_loadQueue[idx].front());
            g_loadQueue[idx].pop_front();
            g_inflight.insert(task.hash); // 在途标记：同 hash 新任务不再入队
        }
        ExecuteLoadTask(task);
        if (task.device)
            task.device->Release();
        {
            std::lock_guard<std::mutex> lk(g_loadMutex);
            g_inflight.erase(task.hash); // 完成（成功/失败/跳过统一解除）
        }
    }
    g_workerExited.fetch_add(1, std::memory_order_release);
    return 0;
}


// ---------------------------------------------------------------------------
// v2 显存回收：四分区状态机 + 压力系数驱动 + 防抖动
//
//   舒适区（Comfort）   avail > 总显存×25%          不主动回收（仅缓存超预算时轻度回收）
//   温和区（Mild）      C% < avail ≤ 25%            轻度回收（闲置 10min，每轮 2~4 条）
//   压力区（Pressure）  C%×0.5 < avail ≤ C%         中度回收（闲置 2~5min，每轮 8~16 条）
//   危急区（Critical）  avail ≤ C%×0.5              强力回收（缺口自适应，闲置 ≥30s，每轮 ≤32）
//
//   C = 临界百分比，随显存容量自适应（小卡留更多余量）：
//       C = clamp(20 − (总GB − 4)×0.35, 8, 20) %
//       4GB→20%  8GB→18.6%  16GB→15.8%  24GB→13%
//       用户显式 vram_threshold（百分比或容量）优先覆盖 C。
//
//   压力系数 P（0..1）驱动全部回收参数：
//       P = clamp((25%总显存 − avail) / (25%总显存 − C), 0, 1)
//       闲置阈值 T = 10min → 30s 线性；每轮 N = 2 → 32 条线性
//       排序主序：P<0.5 LRU 优先（最久未用）；P≥0.5 大纹理优先（快速释放）
//
//   防抖动：
//       - 热缓存豁免：淘汰后 30s 内被重新加载 → 豁免回收 5 分钟
//       - 缓存总量预算：替换缓存 > 总显存×20% 时舒适区也回收（闲置最久优先）
//       - 绝不淘汰使用中（refcount>0）
// ---------------------------------------------------------------------------

// 淘汰/热豁免记录（g_lock 保护）：hash -> 时间戳
struct EvictRecord {
    uint64_t evict_time = 0;  // 最近淘汰时刻（GetTickCount64）
    uint64_t hot_until = 0;   // 热缓存豁免截止（0=未豁免）
};
static std::unordered_map<uint32_t, EvictRecord> g_evictRecords;

DWORD WINAPI VramMonitorThread(LPVOID)
{
    // 从 device 获取 DXGI adapter3 用于查询显存
    if (!g_device)
    {
        g_workerExited.fetch_add(1, std::memory_order_release);
        return 0;
    }
    IDXGIDevice *dxgi_dev = nullptr;
    if (SUCCEEDED(g_device->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi_dev))) {
        IDXGIAdapter *adapter = nullptr;
        if (SUCCEEDED(dxgi_dev->GetAdapter(&adapter))) {
            if (FAILED(adapter->QueryInterface(__uuidof(IDXGIAdapter3), (void **)&g_dxgi_adapter3)))
                g_dxgi_adapter3 = nullptr;
            adapter->Release();
        }
        dxgi_dev->Release();
    }

    // 缓存总量预算（总显存 20%）
    const uint64_t kCacheBudgetPct = 20;

    enum class Zone { Comfort, Mild, Pressure, Critical };
    Zone zone = Zone::Comfort;
    Zone last_zone = Zone::Comfort;
    uint64_t last_record_cleanup = 0;

    while (g_dxgi_adapter3 && !g_shutdownRequested.load(std::memory_order_acquire)) {
        // 状态化动态探针频率：按当前 zone 定频（压力越小探针越稀疏，低开销）
        DWORD sleep_ms = 5000;
        switch (last_zone) {
            case Zone::Comfort:  sleep_ms = 5000; break;
            case Zone::Mild:     sleep_ms = 3000; break;
            case Zone::Pressure: sleep_ms = 1500; break;
            case Zone::Critical: sleep_ms = 800;  break;
        }
        // 分片睡眠：停机时最多 100ms 内退出，避免 DllMain 为等它睡满 5s 而卡退出。
        for (DWORD slept = 0; slept < sleep_ms && !g_shutdownRequested.load(std::memory_order_acquire);
             slept += 100)
            Sleep(100);
        if (g_shutdownRequested.load(std::memory_order_acquire))
            break;

        DXGI_QUERY_VIDEO_MEMORY_INFO info;
        if (FAILED(g_dxgi_adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
            continue;

        uint64_t total = g_total_vram ? g_total_vram : info.Budget; // 物理显存基准
        uint64_t avail = info.Budget > info.CurrentUsage ? info.Budget - info.CurrentUsage : 0;

        // 临界可用显存 C（用户显式设置优先，否则规格自适应）
        uint64_t critical_avail = 0;
        if (::tloader::g_vram_threshold_bytes > 0) {
            critical_avail = ::tloader::g_vram_threshold_bytes;
        } else {
            int pct = ::tloader::g_vram_threshold_pct;
            if (pct <= 0) {
                // 自适应：C = clamp(20 - (GB-4)*0.35, 8, 20)
                double gb = (double)total / (1024.0 * 1024.0 * 1024.0);
                double c = 20.0 - (gb - 4.0) * 0.35;
                if (c < 8.0) c = 8.0;
                if (c > 20.0) c = 20.0;
                pct = (int)(c + 0.5);
            }
            critical_avail = total * (uint64_t)pct / 100;
        }
        uint64_t mild_top = total * 25 / 100;      // 温和区上界（25%）
        uint64_t pressure_bottom = critical_avail / 2; // 压力区下界（危急区起点）

        // 压力系数 P（0..1）
        uint64_t span = mild_top > critical_avail ? mild_top - critical_avail : 1;
        uint64_t below = avail > critical_avail ? mild_top - avail : span;
        uint64_t progress = span ? below * 100 / span : 100;
        if (progress > 100)
            progress = 100;
        double P = (double)progress / 100.0;

        // 分区；zone 变化立即生效（下轮按新频率探针）
        if (avail <= pressure_bottom)
            zone = Zone::Critical;
        else if (avail <= critical_avail)
            zone = Zone::Pressure;
        else if (avail <= mild_top)
            zone = Zone::Mild;
        else
            zone = Zone::Comfort;
        if (zone != last_zone) {
            last_zone = zone;
            continue; // 分区刚变化：立即再探（高频响应压力突变）
        }

        uint64_t now = GetTickCount64();

        // 清理过期淘汰记录（节流：每 10 分钟一次，避免每轮全扫）
        if (now > last_record_cleanup + 10ull * 60 * 1000) {
            last_record_cleanup = now;
            std::lock_guard<std::mutex> lk(g_lock);
            for (auto it = g_evictRecords.begin(); it != g_evictRecords.end();) {
                if (now > it->second.evict_time + 10ull * 60 * 1000 &&
                    (it->second.hot_until == 0 || now > it->second.hot_until)) {
                    // 豁免到期且条目仍可淘汰：重新加入闲置索引
                    auto rit = g_replacements.find(it->first);
                    if (rit != g_replacements.end() && rit->second.refcount == 0 &&
                        rit->second.texture)
                        IdleIndexUpdate(it->first, rit->second.last_used);
                    it = g_evictRecords.erase(it);
                } else {
                    ++it;
                }
            }
        }

        // 回收参数（按 P 线性驱动；危急区走缺口自适应单独处理）
        uint64_t idle_ms = 0;
        int evict_limit = 0;
        bool size_primary = false; // true = 大纹理优先排序
        switch (zone) {
            case Zone::Comfort:
                idle_ms = 10ull * 60 * 1000; // 10 分钟（缓存超预算时才用）
                evict_limit = 2;
                size_primary = false;
                break;
            case Zone::Mild:
                idle_ms = 10ull * 60 * 1000 - (uint64_t)(P * (10ull * 60 * 1000 - 2ull * 60 * 1000));
                evict_limit = 2 + (int)(P * 6);
                size_primary = false;
                break;
            case Zone::Pressure:
                idle_ms = 2ull * 60 * 1000 - (uint64_t)(P * (2ull * 60 * 1000 - 30ull * 1000));
                evict_limit = 8 + (int)(P * 8);
                size_primary = (P >= 0.5);
                break;
            case Zone::Critical:
                idle_ms = 30ull * 1000; // 30 秒兜底
                evict_limit = 32;
                size_primary = true;
                break;
        }

        // 缓存总量（O(1) 原子读）
        uint64_t cache_bytes = g_cacheBytesTotal.load(std::memory_order_relaxed);
        uint64_t cache_budget = total * kCacheBudgetPct / 100;

        // 从闲置索引取候选（最多取 64 个验证，淘汰上限由 evict_limit 控制）
        // 惰性修正：索引键过期（被重新绑定）→ 重插到新位置；不可淘汰 → 移除。
        struct EvictCand { uint64_t mem; uint64_t last_used; uint32_t hash; };
        std::vector<EvictCand> candidates;
        {
            std::lock_guard<std::mutex> lk(g_lock);
            int scanned = 0;
            for (auto it = g_idleSet.begin();
                 it != g_idleSet.end() && scanned < 64;
                 ++it, ++scanned) {
                uint32_t hash = it->second;
                auto rit = g_replacements.find(hash);
                if (rit == g_replacements.end() || !rit->second.texture) {
                    IdleIndexRemove(hash); // 条目已释放
                    continue;
                }
                // 惰性修正：索引键 != 实际 last_used → 被重新绑定过，重插
                if (it->first != rit->second.last_used) {
                    IdleIndexUpdate(hash, rit->second.last_used);
                    continue;
                }
                if (rit->second.refcount != 0) {
                    IdleIndexRemove(hash); // 使用中：移出候选（tracker 归零时加回）
                    continue;
                }
                // 热缓存豁免
                auto er = g_evictRecords.find(hash);
                if (er != g_evictRecords.end() && er->second.hot_until != 0 &&
                    now < er->second.hot_until) {
                    IdleIndexRemove(hash);
                    continue;
                }
                // 闲置时长未达标：索引按 last_used 升序，后面的更不可能达标 → 停止
                if (rit->second.last_used != 0 &&
                    now <= rit->second.last_used + idle_ms)
                    break;
                candidates.push_back({rit->second.mem_bytes, rit->second.last_used, hash});
            }
            // 排序：P<0.5 LRU 优先；P>=0.5 大纹理优先
            std::sort(candidates.begin(), candidates.end(),
                      [size_primary](const EvictCand &a, const EvictCand &b) {
                          if (size_primary) {
                              if (a.mem != b.mem)
                                  return a.mem > b.mem;
                              return a.last_used < b.last_used;
                          }
                          if (a.last_used != b.last_used)
                              return a.last_used < b.last_used;
                          return a.mem > b.mem;
                      });
        }

        // 执行回收
        int evicted = 0;
        uint64_t freed_bytes = 0;
        uint64_t gap = 0;

        if (zone == Zone::Comfort) {
            // 舒适区：仅缓存超预算时轻度回收（闲置最久优先）
            if (cache_bytes <= cache_budget || candidates.empty()) {
                TL_LOG_IF(2, L"[vram] zone=comfort cache=%llu/%lluMB evict=0",
                       (unsigned long long)(cache_bytes >> 20),
                       (unsigned long long)(cache_budget >> 20));
                continue;
            }
            TL_LOG(L"[vram] zone=comfort cache=%llu/%lluMB over budget, recycling idle",
                   (unsigned long long)(cache_bytes >> 20),
                   (unsigned long long)(cache_budget >> 20));
        } else if (zone == Zone::Critical) {
            // 危急区：缺口自适应（回收 >= gap 即停）
            gap = critical_avail > avail ? critical_avail - avail : 0;
            TL_LOG(L"[vram] zone=critical avail=%lluMB gap=%lluMB P=%u%% cache=%llu/%lluMB",
                   (unsigned long long)(avail >> 20), (unsigned long long)(gap >> 20),
                   (unsigned)progress, (unsigned long long)(cache_bytes >> 20),
                   (unsigned long long)(cache_budget >> 20));
        } else {
            // 温和/压力区：按 P 驱动参数回收
            TL_LOG(L"[vram] zone=%s avail=%lluMB P=%u%% idle>%llus N=%d cache=%llu/%lluMB",
                   zone == Zone::Mild ? L"mild" : L"pressure",
                   (unsigned long long)(avail >> 20), (unsigned)progress,
                   (unsigned long long)(idle_ms / 1000), evict_limit,
                   (unsigned long long)(cache_bytes >> 20),
                   (unsigned long long)(cache_budget >> 20));
        }

        for (auto &c : candidates) {
            if (evicted >= evict_limit)
                break;
            if (zone == Zone::Critical && freed_bytes >= gap)
                break;
            ID3D11Texture2D *tex = nullptr;
            ID3D11ShaderResourceView *srv = nullptr;
            {
                std::lock_guard<std::mutex> lk(g_lock);
                auto it = g_replacements.find(c.hash);
                if (it == g_replacements.end() || it->second.refcount != 0 || !it->second.texture)
                    continue;
                // 双重确认热豁免（锁内再查一次）
                auto er = g_evictRecords.find(c.hash);
                if (er != g_evictRecords.end() && er->second.hot_until != 0 &&
                    now < er->second.hot_until)
                    continue;
                // 二次校验：候选收集后刚被重新绑定（last_used 已更新）→ 跳过
                if (it->second.last_used != c.last_used)
                    continue;
                tex = it->second.texture;
                srv = it->second.srv;
                it->second.texture = nullptr;
                it->second.srv = nullptr;
                it->second.owner_device = nullptr;
                it->second.concrete_format = DXGI_FORMAT_UNKNOWN;
                it->second.ready_fence = 0;
                RepSrvRemove(srv);
                const uint64_t this_mem = it->second.mem_bytes; // 本条占用
                freed_bytes += this_mem;
                it->second.mem_bytes = 0;
                IdleIndexRemove(c.hash); // 已淘汰：移出候选索引
                g_cacheBytesTotal.fetch_sub(this_mem, std::memory_order_relaxed);
                // 记录淘汰时刻（热豁免判定依据）
                g_evictRecords[c.hash].evict_time = now;
            }
            if (tex) QueueRelease(tex);
            if (srv) QueueRelease(srv);
            evicted++;
        }

        if (evicted > 0) {
            if (zone == Zone::Critical)
                TL_LOG(L"[vram] evicted %d (freed ~%lluMB of gap %lluMB)",
                       evicted, (unsigned long long)(freed_bytes >> 20),
                       (unsigned long long)(gap >> 20));
            else
                TL_LOG(L"[vram] evicted %d (freed ~%lluMB)",
                       evicted, (unsigned long long)(freed_bytes >> 20));
        } else if (zone != Zone::Comfort) {
            TL_LOG(L"[vram] no evictable cache (all in use)");
        }
    }
    g_workerExited.fetch_add(1, std::memory_order_release);
    return 0;
}

// ---------------------------------------------------------------------------
// 轻量配置读取：DLL 同目录 TextureLoader.ini（key = value，支持 ; 注释）
// ---------------------------------------------------------------------------

// ⚠️ 2026-09-23：ini **只读一次**，不再每个键都把整个文件重读一遍。
//
// 原实现每次 `GetIniValue` 都走 `CreateFileW` + 整文件 `ReadFile` + UTF-8 转码
// + 逐行解析。而 `DllMain` 的初始化块里有 **8 次**读取
// （observe_only / log_level / max_texture_side / gdds_enabled /
//  async_load ×2 / vram_threshold / mods_dir）
// ⇒ 同一份 73 行的 ini 被完整读入并解析 8 遍。
//
// 关键点不只是浪费 I/O：这些调用**全部发生在 loader lock 持有期间**（DllMain），
// 属于已知的死锁模式（与已修的 `log_init` 内 fopen 同性质）——
// 该窗口应尽量缩短。8 次文件打开/读取/关闭收窄为 1 次。
//
// 语义**原样保留**：同名键取**最后一次**出现（"后出现覆盖先前"）、
// `;` 行内注释截断、键与值的首尾空白裁剪、UTF-8 失败时退回按字节扩展。
struct IniCache
{
    std::mutex mutex;
    bool loaded = false;
    std::wstring source; // 已解析的文件路径；dir 变化时重载
    std::unordered_map<std::wstring, std::wstring> values;
};
IniCache g_ini_cache;

// 调用方必须已持有 g_ini_cache.mutex。
static void reload_ini_locked(const std::wstring &path)
{
    g_ini_cache.values.clear();
    g_ini_cache.source = path;
    g_ini_cache.loaded = true;

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return;
    std::string data;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got > 0)
        data.append(buf, got);
    CloseHandle(h);

    // UTF-8 / ASCII 转宽字符
    int wlen = MultiByteToWideChar(CP_UTF8, 0, data.c_str(), (int)data.size(), nullptr, 0);
    std::wstring wdata;
    if (wlen > 0) {
        wdata.resize(wlen);
        MultiByteToWideChar(CP_UTF8, 0, data.c_str(), (int)data.size(), &wdata[0], wlen);
    } else {
        wdata.assign(data.begin(), data.end());
    }

    size_t pos = 0;
    while (pos < wdata.size()) {
        size_t eol = wdata.find(L'\n', pos);
        if (eol == std::wstring::npos)
            eol = wdata.size();
        std::wstring line = wdata.substr(pos, eol - pos);
        pos = eol + 1;
        if (!line.empty() && line.back() == L'\r')
            line.pop_back();
        size_t sem = line.find(L';');
        if (sem != std::wstring::npos)
            line = line.substr(0, sem);
        size_t eq = line.find(L'=');
        if (eq == std::wstring::npos)
            continue;
        std::wstring k = line.substr(0, eq), v = line.substr(eq + 1);
        while (!k.empty() && (k.front() == L' ' || k.front() == L'\t')) k.erase(0, 1);
        while (!k.empty() && (k.back() == L' ' || k.back() == L'\t')) k.pop_back();
        while (!v.empty() && (v.front() == L' ' || v.front() == L'\t')) v.erase(0, 1);
        while (!v.empty() && (v.back() == L' ' || v.back() == L'\t')) v.pop_back();
        // 自研无 section 行解析：同名键允许出现多次（如外部工具追加 [General] 段），
        // 取最后一个匹配——后出现的键覆盖先前的空值/旧值。
        g_ini_cache.values[k] = v;
    }
}

static std::wstring GetIniValue(const std::wstring &dir, const std::wstring &key)
{
    const std::wstring path = dir + L"TextureLoader.ini";
    std::lock_guard<std::mutex> lk(g_ini_cache.mutex);
    if (!g_ini_cache.loaded || g_ini_cache.source != path)
        reload_ini_locked(path);
    auto it = g_ini_cache.values.find(key);
    return it == g_ini_cache.values.end() ? std::wstring() : it->second;
}

static bool IniBool(const std::wstring &dir, const std::wstring &key, bool def)
{
    std::wstring v = GetIniValue(dir, key);
    if (v.empty())
        return def;
    return v == L"1" || v == L"true" || v == L"yes" || v == L"on";
}

static int IniInt(const std::wstring &dir, const std::wstring &key, int def)
{
    std::wstring v = GetIniValue(dir, key);
    if (v.empty())
        return def;
    wchar_t *end = nullptr;
    long n = wcstol(v.c_str(), &end, 10);
    if (end == v.c_str())
        return def;
    return (int)n;
}

// 解析 vram_threshold：支持百分比（"15%"）或具体容量（"1024M"/"2G"，M/G 大小写均可，
// 无后缀数字按 MB 处理）。空值/非法 → 自适应模式（pct=0：按显存容量动态推导临界值）。
// 显式设置时覆盖自适应值（用户自定义优先级最高）。结果写入共享配置。
static void ParseVramThreshold(const std::wstring &dir)
{
    ::tloader::g_vram_threshold_pct = 0;         // 0 = 自适应（按显存容量推导）
    ::tloader::g_vram_threshold_bytes = 0;       // 0 = 百分比模式

    std::wstring v = GetIniValue(dir, L"vram_threshold");
    if (v.empty())
        return;
    // 去首尾空白
    size_t b = v.find_first_not_of(L" \t");
    if (b == std::wstring::npos)
        return;
    size_t e = v.find_last_not_of(L" \t");
    v = v.substr(b, e - b + 1);
    if (v.empty())
        return;

    bool is_pct = false;
    double mult = 1024.0 * 1024.0; // 默认 MB
    wchar_t last = v.back();
    if (last == L'%') {
        is_pct = true;
        v.pop_back();
    } else if (last == L'G' || last == L'g') {
        mult = 1024.0 * 1024.0 * 1024.0;
        v.pop_back();
    } else if (last == L'M' || last == L'm') {
        mult = 1024.0 * 1024.0;
        v.pop_back();
    }
    // 去尾随空白（"1024M " 之类）
    while (!v.empty() && (v.back() == L' ' || v.back() == L'\t'))
        v.pop_back();
    if (v.empty())
        return;

    wchar_t *end = nullptr;
    double val = wcstod(v.c_str(), &end);
    if (end == v.c_str() || val <= 0)
        return; // 非法 → 自适应

    if (is_pct) {
        if (val > 100.0)
            val = 100.0;
        ::tloader::g_vram_threshold_pct = (int)(val + 0.5);
        if (::tloader::g_vram_threshold_pct < 1)
            ::tloader::g_vram_threshold_pct = 1;
        ::tloader::g_vram_threshold_bytes = 0;
    } else {
        ::tloader::g_vram_threshold_bytes = (uint64_t)(val * mult);
        if (::tloader::g_vram_threshold_bytes == 0)
            ::tloader::g_vram_threshold_bytes = 1; // 极小合法值至少非零
    }
}

// ---------------------------------------------------------------------------
// D3D11CreateDevice hook — 获取设备实例（DllList 注入方式下游戏不调用我们的导出）
// ---------------------------------------------------------------------------

typedef HRESULT(WINAPI *D3D11CreateDevice_t)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
    const D3D_FEATURE_LEVEL *, UINT, UINT, ID3D11Device **, D3D_FEATURE_LEVEL *,
    ID3D11DeviceContext **);
typedef HRESULT(WINAPI *D3D11CreateDeviceAndSwapChain_t)(IDXGIAdapter *, D3D_DRIVER_TYPE,
    HMODULE, UINT, const D3D_FEATURE_LEVEL *, UINT, UINT, const DXGI_SWAP_CHAIN_DESC *,
    IDXGISwapChain **, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);

static D3D11CreateDevice_t RealD3D11CreateDevice = nullptr;
static D3D11CreateDeviceAndSwapChain_t RealD3D11CreateDeviceAndSwapChain = nullptr;

// 记录 GPU 型号与驱动版本（崩溃定位关键信息：驱动内部崩溃需对照驱动版本）
static void LogGpuInfo(ID3D11Device *device)
{
    IDXGIDevice *dxgi_dev = nullptr;
    if (FAILED(device->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi_dev)))
        return;
    IDXGIAdapter *adapter = nullptr;
    if (FAILED(dxgi_dev->GetAdapter(&adapter))) {
        dxgi_dev->Release();
        return;
    }
    DXGI_ADAPTER_DESC desc = {};
    if (SUCCEEDED(adapter->GetDesc(&desc))) {
        const wchar_t *vendor = L"?";
        switch (desc.VendorId) {
            case 0x10DE: vendor = L"NVIDIA"; break;
            case 0x1002: vendor = L"AMD"; break;
            case 0x8086: vendor = L"Intel"; break;
            default: break;
        }
        TL_LOG(L"[gpu ] %ls (vendor=0x%04X %ls, device=0x%04X, rev=%u, vram=%lluMB)",
               desc.Description, (unsigned)desc.VendorId, vendor,
               (unsigned)desc.DeviceId, (unsigned)desc.Revision,
               (unsigned long long)(desc.DedicatedVideoMemory >> 20));
        g_total_vram = desc.DedicatedVideoMemory; // 物理显存（淘汰阈值基准，非动态 Budget）
        g_gpu_vendor = desc.VendorId;             // 厂商 ID（async_load 自动调整依据）
    }
    // 驱动版本：注册表显示类（{4d36e968-...} 下的 DriverVersion）
    HKEY hClass = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}",
                      0, KEY_READ, &hClass) == ERROR_SUCCESS) {
        for (DWORD i = 0; i < 32; i++) {
            wchar_t sub[16];
            swprintf_s(sub, L"%04u", i);
            HKEY hDev = nullptr;
            if (RegOpenKeyExW(hClass, sub, 0, KEY_READ, &hDev) != ERROR_SUCCESS)
                continue;
            wchar_t ver[128] = {}, ddesc[256] = {};
            DWORD sz = sizeof(ver);
            bool hasVer = RegQueryValueExW(hDev, L"DriverVersion", nullptr, nullptr,
                                           (LPBYTE)ver, &sz) == ERROR_SUCCESS;
            sz = sizeof(ddesc);
            bool hasDesc = RegQueryValueExW(hDev, L"DriverDesc", nullptr, nullptr,
                                            (LPBYTE)ddesc, &sz) == ERROR_SUCCESS;
            RegCloseKey(hDev);
            if (hasVer && hasDesc && wcsstr(ddesc, desc.Description)) {
                TL_LOG(L"[gpu ] driver: %ls (ver %ls)", ddesc, ver);
                break;
            }
        }
        RegCloseKey(hClass);
    }
    adapter->Release();
    dxgi_dev->Release();
}

static void AttachToDevice(ID3D11Device *device, ID3D11DeviceContext *context)
{
    if (g_hook_ready.load(std::memory_order_acquire)) {
        TL_LOG(L"[dev ] additional D3D11 device created: device=%p context=%p (g_device=%p)",
               device, context, g_device);
        return;
    }
    std::lock_guard<std::mutex> lk(g_lock);
    if (g_hook_ready.load(std::memory_order_acquire))
        return;
    g_device = device;
    g_device->AddRef();
    g_context = context;
    g_context->AddRef();
    HookDevice(device);
    HookContext(context);
    g_hook_ready.store(1, std::memory_order_release);
    LogGpuInfo(device);
    // async_load 未显式设置时按 GPU 厂商自动选择：
    //   NVIDIA → 2 两阶段流水线（纹理仍在渲染线程创建，规避驱动后台建纹理缺陷；
    //             后台只读文件/等 DS 完成，多个 GDDS 可同时在途）
    //   其他（AMD/Intel）→ 1 异步（后台线程加载，避免渲染线程阻塞 GPU 空转）
    if (!::tloader::g_async_load_explicit) {
        int want = (g_gpu_vendor == 0x10DE) ? 2 : 1;
        if (::tloader::g_async_load != want) {
            ::tloader::g_async_load = want;
            TL_LOG(L"[cfg ] async_load auto-adjusted to %d (vendor=0x%04X)",
                   want, (unsigned)g_gpu_vendor);
        }
    }
    // 启动后台替换纹理加载线程：0=GDDS（DirectStorage GPU 解压），1=DDS（CPU）
    for (int i = 0; i < 2; i++) {
        if (!g_loadThreadRunning[i]) {
            g_loadThreadRunning[i] = true;
            // 保存句柄：detach 时需要等它们退出后才能释放替换缓存（见 DllMain）。
            // 旧实现丢弃句柄 → 既无法等待退出，也无法 CloseHandle（句柄泄漏）。
            LPTHREAD_START_ROUTINE entry = AsyncLoadThread;
            if (::tloader::g_async_load == 2)
                entry = (i == 0) ? PipelineGddsWaitThread : PipelineDdsReadThread;
            g_loadThread[i] = CreateThread(nullptr, 0, entry, (LPVOID)(intptr_t)i, 0, nullptr);
        }
    }
    // 启动显存监控线程（仅一次）
    if (!g_vramMonitorRunning) {
        InterlockedExchange(&g_vramMonitorRunning, 1);
        g_vramThread = CreateThread(nullptr, 0, VramMonitorThread, nullptr, 0, nullptr);
    }
    TL_LOG(L"[ok  ] attached: device=%p context=%p", device, context);
}

static HRESULT WINAPI HookD3D11CreateDevice(
    IDXGIAdapter *pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software,
    UINT Flags, const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels,
    UINT SDKVersion, ID3D11Device **ppDevice, D3D_FEATURE_LEVEL *pFeatureLevel,
    ID3D11DeviceContext **ppImmediateContext)
{
    HRESULT hr = RealD3D11CreateDevice(pAdapter, DriverType, Software, Flags,
        pFeatureLevels, FeatureLevels, SDKVersion, ppDevice, pFeatureLevel,
        ppImmediateContext);
    if (SUCCEEDED(hr) && ppDevice && *ppDevice) {
        ID3D11DeviceContext *ctx = nullptr;
        (*ppDevice)->GetImmediateContext(&ctx);
        if (!ctx && ppImmediateContext)
            ctx = *ppImmediateContext;
        AttachToDevice(*ppDevice, ctx);
        if (ctx)
            ctx->Release();
    }
    return hr;
}

static HRESULT WINAPI HookD3D11CreateDeviceAndSwapChain(
    IDXGIAdapter *pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software,
    UINT Flags, const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels,
    UINT SDKVersion, const DXGI_SWAP_CHAIN_DESC *pSwapChainDesc,
    IDXGISwapChain **ppSwapChain, ID3D11Device **ppDevice,
    D3D_FEATURE_LEVEL *pFeatureLevel, ID3D11DeviceContext **ppImmediateContext)
{
    HRESULT hr = RealD3D11CreateDeviceAndSwapChain(pAdapter, DriverType, Software, Flags,
        pFeatureLevels, FeatureLevels, SDKVersion, pSwapChainDesc, ppSwapChain,
        ppDevice, pFeatureLevel, ppImmediateContext);
    if (SUCCEEDED(hr) && ppDevice && *ppDevice) {
        ID3D11DeviceContext *ctx = nullptr;
        (*ppDevice)->GetImmediateContext(&ctx);
        if (!ctx && ppImmediateContext)
            ctx = *ppImmediateContext;
        AttachToDevice(*ppDevice, ctx);
        if (ctx)
            ctx->Release();
    }
    return hr;
}

// 安装 D3D11CreateDevice hook（d3d11 已加载时同步安装；未加载返回 false 由后台线程重试）
static bool InstallCreateDeviceHook()
{
    HMODULE real = GetModuleHandleW(L"d3d11.dll");
    if (!real)
        real = LoadLibraryW(L"d3d11.dll");
    if (!real) {
        TL_LOG(L"[warn] d3d11.dll not loadable yet");
        return false;
    }
    RealD3D11CreateDevice = (D3D11CreateDevice_t)GetProcAddress(real, "D3D11CreateDevice");
    RealD3D11CreateDeviceAndSwapChain =
        (D3D11CreateDeviceAndSwapChain_t)GetProcAddress(real, "D3D11CreateDeviceAndSwapChain");
    if (!RealD3D11CreateDevice || !RealD3D11CreateDeviceAndSwapChain) {
        TL_LOG(L"[warn] d3d11 exports not found");
        return false;
    }
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(&(PVOID &)RealD3D11CreateDevice, HookD3D11CreateDevice);
    DetourAttach(&(PVOID &)RealD3D11CreateDeviceAndSwapChain, HookD3D11CreateDeviceAndSwapChain);
    LONG r = DetourTransactionCommit();
    TL_LOG(L"[ok  ] D3D11CreateDevice hook installed (commit=%d)", r);
    return true;
}

// ---------------------------------------------------------------------------
// 卸载钩子（DLL_PROCESS_DETACH 时调用）
//
// ⚠️ 为什么必须做：Detours 的 DetourAttach 会把目标函数**改写**成跳转到我们的
// trampoline，而 trampoline 位于本 DLL 的地址空间内。若 DLL 卸载时不 DetourDetach，
// 游戏后续仍会跳进已解除映射的内存 → 立即崩溃。
// 旧实现从不卸载，只在进程终结时才"侥幸"没出事（那时游戏也不再调用这些函数）。
//
// 顺序：必须在线程停掉**之后**调用——否则卸载瞬间仍有线程在钩子内执行。
// 注意 D3D11CreateDevice 系列在 d3d11.dll 里（不在本模块），DetourDetach 会把
// 原字节写回；失败也不致命（进程即将退出）。
// ---------------------------------------------------------------------------
static void UninstallHooks()
{
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    if (RealCreateTexture2D != nullptr)
        DetourDetach(&(PVOID &)RealCreateTexture2D, HookCreateTexture2D);
    for (int i = 0; i < 6; ++i) {
        if (g_real_ssr[i] != nullptr)
            DetourDetach(&(PVOID &)g_real_ssr[i], g_stage_hooks[i]);
    }
    if (g_real_update_subresource != nullptr)
        DetourDetach(&(PVOID &)g_real_update_subresource, HookUpdateSubresource);
    // ⚠️ 新增钩子必须在此同步摘除：漏摘会让 DLL 卸载后游戏仍跳进已释放的
    // trampoline（`c9bb8df` 修过的正是这类缺陷）。
    if (RealD3D11CreateDevice != nullptr)
        DetourDetach(&(PVOID &)RealD3D11CreateDevice, HookD3D11CreateDevice);
    if (RealD3D11CreateDeviceAndSwapChain != nullptr)
        DetourDetach(&(PVOID &)RealD3D11CreateDeviceAndSwapChain, HookD3D11CreateDeviceAndSwapChain);
    const LONG r = DetourTransactionCommit();
    TL_LOG(L"[ok  ] hooks uninstalled (commit=%d)", r);
}

// ---------------------------------------------------------------------------
// 崩溃捕获：向量化异常处理器（崩溃时记录异常信息 + 模块级调用栈到日志）
// ---------------------------------------------------------------------------

#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")

static LONG WINAPI CrashHandler(PEXCEPTION_POINTERS ep)
{
    // ⚠️ 2026-09-23：重入防护。
    //
    // 处理器自身也会访问内存（CaptureStackBackTrace 走栈、VirtualQuery、
    // memcpy、GetModuleFileNameW）。若它**自己**再触发异常（栈已损坏、
    // 页已失效），VEH 会被重新进入 → 无限递归 → 栈溢出。
    // thread_local 标志让第二次进入立刻退出，保证只产出一份现场。
    static thread_local bool t_in_crash_handler = false;
    if (t_in_crash_handler)
        return EXCEPTION_CONTINUE_SEARCH;
    t_in_crash_handler = true;

    // 只捕获访问违例/非法指令等致命异常；调试器在场时不介入
    //
    // ⚠️ 2026-09-23（诊断补强）：这两条原先**静默**返回，于是"日志里没有 [CRASH] 行"
    // 永远无法区分"异常真的没发生"与"被这里跳过" —— 实机排查时已经因此困惑过一次
    // （新基线日志无 [CRASH] 行 ⇒ 究竟没崩，还是被拦？）。现在把跳过原因写进日志。
    // **注意：重入那条必须保持静默**（它自己也会走 TLC_LOG，否则无限递归）。
    if (IsDebuggerPresent()) {
        TLC_LOG(L"[CRASH] skipped reason=debugger_present");
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (!ep || !ep->ExceptionRecord)
        return EXCEPTION_CONTINUE_SEARCH; // 静默：唯一必须不记录的分支（防递归）
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_STACK_OVERFLOW && code != EXCEPTION_INT_DIVIDE_BY_ZERO &&
        code != EXCEPTION_ARRAY_BOUNDS_EXCEEDED) {
        TLC_LOG(L"[CRASH] skipped reason=non_fatal_code code=0x%08X addr=%p", code,
                ep->ExceptionRecord->ExceptionAddress);
        return EXCEPTION_CONTINUE_SEARCH;
    }

    void *addr = ep->ExceptionRecord->ExceptionAddress;

    // 故障地址归属模块。原先只解析**栈帧**归属，故障地址与 R13 都是裸值 ——
    // 而实机案例里出错指令在反作弊模块（MHYPBase.dll）、R13 是它正在扫描的
    // 另一个模块基址，两者都只能用裸地址表示 ⇒ **无法指名"在扫谁的内存"**。
    // 这里补上故障地址的模块解析；R13 在下方寄存器块之后单独解析。
    {
        HMODULE amod = nullptr;
        wchar_t aname[MAX_PATH] = L"<unknown>";
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR)addr, &amod)) {
            GetModuleFileNameW(amod, aname, MAX_PATH);
            wchar_t *slash = wcsrchr(aname, L'\\');
            if (slash) wcscpy_s(aname, slash + 1);
        }
        TLC_LOG(L"[CRASH] fault_module %s+0x%llX", aname,
                (unsigned long long)((uintptr_t)addr - (uintptr_t)amod));
    }
    // ⚠️ 2026-09-23：全部改用 TLC_LOG（= log_crash_write），**不能用 TL_LOG**。
    // TL_LOG 会阻塞在非递归的 g_mutex 上；若崩溃正发生在持有该锁的代码里
    // （fwprintf/fflush 内部违例、堆损坏），就会自死锁 ——
    // 崩溃报告永远写不出来，进程还挂在那里。详见 log.h 的说明。
    TLC_LOG(L"[CRASH] exception=0x%08X addr=%p tid=0x%X", code, addr, GetCurrentThreadId());
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2)
        TLC_LOG(L"[CRASH] access violation %s address=0x%llX",
                ep->ExceptionRecord->ExceptionInformation[0] == 0 ? L"READ" : L"WRITE",
                (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
    // 寄存器上下文（定位空调用来源：RIP=0 时看哪个寄存器为 0 被 call）
    if (ep->ContextRecord) {
        auto *ctx = ep->ContextRecord;
        TLC_LOG(L"[CRASH] regs RAX=%p RBX=%p RCX=%p RDX=%p RSI=%p RDI=%p RSP=%p RBP=%p",
                (void *)ctx->Rax, (void *)ctx->Rbx, (void *)ctx->Rcx, (void *)ctx->Rdx,
                (void *)ctx->Rsi, (void *)ctx->Rdi, (void *)ctx->Rsp, (void *)ctx->Rbp);
        TLC_LOG(L"[CRASH] regs R8=%p R9=%p R10=%p R11=%p R12=%p R13=%p R14=%p R15=%p",
                (void *)ctx->R8, (void *)ctx->R9, (void *)ctx->R10, (void *)ctx->R11,
                (void *)ctx->R12, (void *)ctx->R13, (void *)ctx->R14, (void *)ctx->R15);
        // R13 在实机案例里是"被扫描模块的基址"（出错地址 = R13 + 0x93xxxx）。
        // 裸值无法指名模块 ⇒ 解析它，直接说出反作弊在扫谁的内存。
        {
            HMODULE rmod = nullptr;
            wchar_t rname[MAX_PATH] = L"<unknown>";
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCWSTR)ctx->R13, &rmod)) {
                GetModuleFileNameW(rmod, rname, MAX_PATH);
                wchar_t *slash = wcsrchr(rname, L'\\');
                if (slash) wcscpy_s(rname, slash + 1);
            }
            TLC_LOG(L"[CRASH] r13_module %s+0x%llX", rname,
                    (unsigned long long)(ctx->R13 - (uintptr_t)rmod));
        }
    }

    // 模块级调用栈（无符号解析——输出 module+0xOFFSET 便于定位所在模块）
    void *frames[32] = {};
    USHORT n = CaptureStackBackTrace(0, 32, frames, nullptr);
    for (USHORT i = 0; i < n; i++) {
        HMODULE mod = nullptr;
        wchar_t modName[MAX_PATH] = L"<unknown>";
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR)frames[i], &mod)) {
            GetModuleFileNameW(mod, modName, MAX_PATH);
            wchar_t *slash = wcsrchr(modName, L'\\');
            if (slash) wcscpy_s(modName, slash + 1);
        }
        uintptr_t base = mod ? (uintptr_t)mod : 0;
        TLC_LOG(L"[CRASH]   #%02u %s+0x%llX (%p)", i, modName,
                (unsigned long long)((uintptr_t)frames[i] - base), frames[i]);
    }

    // 原始栈扫描：CaptureStackBackTrace 在栈损坏/堆损坏时失效（只见 ntdll 分发），
    // 直接从异常上下文 RSP 逐 qword 读返回地址，识别落在已知模块内的帧，
    // 定位 use-after-free 的真实调用链（如 d3d11.dll/YuanShen.exe/TextureLoader.dll）。
    if (ep->ContextRecord) {
        uintptr_t rsp = (uintptr_t)ep->ContextRecord->Rsp;
        TLC_LOG(L"[CRASH] raw-stack from RSP=%p:", (void *)rsp);
        for (int i = 0; i < 96; i++) {
            uintptr_t addr = rsp + (uintptr_t)i * 8;
            MEMORY_BASIC_INFORMATION mbi = {};
            if (VirtualQuery((LPCVOID)addr, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT)
                break;
            if ((mbi.Protect & (PAGE_READWRITE | PAGE_READONLY | PAGE_WRITECOPY |
                                PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) == 0)
                break;
            uintptr_t val = 0;
            memcpy(&val, (void *)addr, sizeof(val));
            HMODULE mod = nullptr;
            wchar_t modName[MAX_PATH] = L"";
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCWSTR)val, &mod)) {
                GetModuleFileNameW(mod, modName, MAX_PATH);
                wchar_t *slash = wcsrchr(modName, L'\\');
                if (slash) wcscpy_s(modName, slash + 1);
                uintptr_t base = (uintptr_t)mod;
                TLC_LOG(L"[CRASH]   [rsp+0x%03X] %s+0x%llX", i * 8, modName,
                        (unsigned long long)(val - base));
            }
        }
    }
    // 不吞异常——让系统走 WER/LocalDumps 流程（日志已足够定位模块）
    return EXCEPTION_CONTINUE_SEARCH;
}

// ---------------------------------------------------------------------------
// DllMain
// ---------------------------------------------------------------------------

static void *g_crash_handler = nullptr;

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpReserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = hModule;
        // 后台加载/监控线程退出时不应再等本 DLL 的 loader lock：DllMain 正在
        // WaitForSingleObject 等它们结束，若线程返回还需拿 loader lock 会互锁到超时。
        DisableThreadLibraryCalls(hModule);
        g_crash_handler = AddVectoredExceptionHandler(1, CrashHandler);
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(hModule, path, MAX_PATH);
        wchar_t *slash = wcsrchr(path, L'\\');
        std::wstring dir = slash ? std::wstring(path, slash + 1) : L"";
        ::tloader::log_init(dir);
        TL_LOG(L"TextureLoader init.");
        // ⚠️ 缺省值必须与发布 ini / README 一致（均为 0 = 真正替换）。
        // 旧代码缺省 true（只观察不替换），而 TextureLoader.ini 与 README 都写
        // `observe_only = 0`（默认真正替换）→ 只要用户的 ini 没有这一键（例如从旧版
        // 升级、或用了精简模板），就会**静默退化为"完全不替换"**，且日志只打
        // `[cfg ] observe_only=1`，用户很难意识到纹理根本没被替换。
        g_observe_only = IniBool(dir, L"observe_only", false);
        TL_LOG(L"[cfg ] observe_only=%d", (int)g_observe_only);

        // 可调配置（供 gdds_interop/dds_loader/监控线程跨模块共享）
        ::tloader::g_log_level = IniInt(dir, L"log_level", 1);
        ::tloader::g_max_texture_side = IniInt(dir, L"max_texture_side", 0);
        ::tloader::g_gdds_enabled = IniInt(dir, L"gdds_enabled", 1);
        // async_load：ini 显式设置则按值；未设置默认异步（后台线程建纹理，
        // 避免渲染线程被磁盘 IO/纹理创建阻塞导致 GPU 空转），N 卡在
        // AttachToDevice（已知 GPU 厂商）时自动切同步规避驱动缺陷。
        {
            // ⚠️ 2026-09-22：改用 IniBool，与其它布尔键语义一致。
            //
            // 原实现是 `(av == L"1") ? 1 : 0` —— **只认字面量 "1"**。于是
            // `async_load = true` / `= yes` / `= on` 全部被当成 **0（同步）**，
            // 与 `IniBool` 的语义（以及同文件其它布尔键）不一致；
            // 而 async_load 直接决定纹理在哪个线程创建（N 卡驱动规避的关键开关），
            // 静默走错分支代价很大。
            // 注意 `IniBool` 需要键存在与否的区分，故仍用 GetIniValue 判空。
            std::wstring av = GetIniValue(dir, L"async_load");
            if (av.empty()) {
                ::tloader::g_async_load = 1; // 默认异步，AttachToDevice 按厂商再选 1/2
                ::tloader::g_async_load_explicit = 0;
            } else {
                // 2026-12-22：数值 2 = 两阶段流水线；true/yes/on 仍为旧版 async_load=1。
                wchar_t *endp = nullptr;
                const long n = wcstol(av.c_str(), &endp, 10);
                if (n == 2)
                    ::tloader::g_async_load = 2;
                else
                    ::tloader::g_async_load = IniBool(dir, L"async_load", true) ? 1 : 0;
                ::tloader::g_async_load_explicit = 1;
            }
        }
        ParseVramThreshold(dir);
        // 本函数不存在「替换抑制窗口」类配置键：UpdateSubresource 侧已回到「只计数、不改行为」。
        // 兼容性：旧 ini 里残留的任何未知键都会被当成**未知键**忽略
        // （ini 解析只按名字取值，不认识的键不报错、不影响其它键）。
        // dump_hashes（2026-11-22 新增）：纹理哈希导出开关，0 = 关（默认），1 = 每个不同 hash 导出一行。
        // 为什么用 IniBool 而不是 IniInt：它是纯布尔语义（条目 §4.5「取值域 0/1」），
        // 与同文件 observe_only / async_load 一致（IniBool 认 1/true/yes/on，缺键取默认）。
        // 为什么默认必须是 0：诊断默认关（§二.5）；且**存量用户升级拿不到这个键**
        // （Apply-PackageUpdate.ps1 保留用户 ini、不补新键）⇒ 代码默认值就是线上唯一行为。
        //  ⇒ 因此 [cfg ] 行**必须**打印它：它是「键被读到」的唯一可见处。
        ::tloader::g_dump_hashes.store(IniBool(dir, L"dump_hashes", false) ? 1 : 0,
                                      std::memory_order_relaxed);
        TL_LOG(L"[cfg ] log_level=%d vram_threshold_pct=%d vram_threshold_bytes=%llu max_texture_side=%d gdds_enabled=%d async_load=%d",
               ::tloader::g_log_level, ::tloader::g_vram_threshold_pct,
               (unsigned long long)::tloader::g_vram_threshold_bytes,
               ::tloader::g_max_texture_side, ::tloader::g_gdds_enabled,
               ::tloader::g_async_load);
        // 保留「单独一行」这个形态给 dump_hashes 的理由（下面两行仍是独立 TL_LOG）。
        // dump_hashes 同样**单独一行**：拼进上面那行会超过 140 字符（AGENTS.md §二.1 目标 ≤120）。
        // 它也是「存量用户拿不到这个键」场景下唯一能看到取值的行 —— grep 一行即可确认。
        TL_LOG(L"[cfg ] dump_hashes=%d",
               ::tloader::g_dump_hashes.load(std::memory_order_relaxed));

        // 扫描 Mods 目录：优先用 ini 里的 mods_dir；未配置时默认 DLL 所在目录的
        // Mods 子目录（不存在则自动创建空的，用户把 mod 放进去即可）。
        std::wstring mods_dir;
        std::wstring ini_mods = GetIniValue(dir, L"mods_dir");
        if (!ini_mods.empty()) {
            DWORD attr = GetFileAttributesW(ini_mods.c_str());
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
                mods_dir = ini_mods;
            else
                TL_LOG(L"[warn] configured mods_dir not found: \"%ls\"", ini_mods.c_str());
        }
        if (mods_dir.empty()) {
            std::wstring def = dir + L"Mods";
            DWORD attr = GetFileAttributesW(def.c_str());
            if (attr == INVALID_FILE_ATTRIBUTES) {
                if (CreateDirectoryW(def.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS)
                    TL_LOG(L"[ini ] created default Mods directory: \"%ls\"", def.c_str());
            }
            mods_dir = def;
        }
        {
            size_t n = LoadModInis(mods_dir, g_overrides);
            TL_LOG(L"[ini ] loaded %zu texture overrides from \"%ls\"", n, mods_dir.c_str());
        }

        // 优先同步安装 D3D11CreateDevice hook：d3d11 通常已被 Bridge/ReShade
        // 提前加载，此时立即 hook 才能在游戏创建设备前截获。若 d3d11 尚未
        // 加载（极少数情况），退回后台线程等待。
        if (!InstallCreateDeviceHook()) {
            g_bootstrapThread = CreateThread(nullptr, 0, BootstrapThread, nullptr, 0, nullptr);
        } else {
            TL_LOG(L"[ok  ] installed synchronously in DllMain");
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        // ⚠️ 顺序至关重要：**先停后台线程，再释放它们会访问的数据**。
        // 旧实现直接释放 g_replacements，而 AsyncLoadThread 可能正在 ExecuteLoadTask
        // 里写这张表 → use-after-free；VramMonitorThread 也可能正在淘汰条目。
        // 线程也没有退出条件，会一直跑到进程终结。
        g_shutdownRequested.store(true, std::memory_order_release);
        // 2026-12-23（Review 2）：lpReserved != nullptr 表示进程正在终止，loader 已终止其它
        // 线程且可能停在任意持锁位置；此时任何锁/COM 清理都可能死锁或与仍在收尾的线程
        // 竞态。直接交给 OS 回收，不再清空 g_ds_queue/g_signal_queue/g_shared_fence 等指针。
        if (lpReserved != nullptr)
            return TRUE;

        // FreeLibrary（lpReserved == nullptr）路径：先请求在途 GDDS 等待尽快放弃，再唤醒线程。
        ::tloader_gdds::RequestAbortPendingWaits();
        {
            // 唤醒两个旧异步加载线程（它们可能正卡在 cv.wait 上）
            std::lock_guard<std::mutex> lk(g_loadMutex);
            g_loadCv[0].notify_all();
            g_loadCv[1].notify_all();
        }
        g_pipeDdsCv.notify_all();
        g_pipeGddsCv.notify_all();
        // 等待协作退出计数（有界）。不能 WaitForSingleObject(CreateThread 句柄)：
        // DllMain 持 loader lock，线程退出还要等 loader lock 才能完成 detach，直接互锁。
        const int expectedWorkers = (g_loadThreadRunning[0] ? 1 : 0) +
                                    (g_loadThreadRunning[1] ? 1 : 0) +
                                    (g_vramMonitorRunning ? 1 : 0);
        for (int wait_ms = 0; wait_ms < 3000; ++wait_ms) {
            if (g_workerExited.load(std::memory_order_acquire) >= expectedWorkers)
                break;
            Sleep(1);
        }
        if (g_workerExited.load(std::memory_order_acquire) < expectedWorkers)
            TL_LOG(L"[shut] workers exited=%d expected=%d (bounded wait expired)",
                   g_workerExited.load(std::memory_order_relaxed), expectedWorkers);
        HANDLE waits[3] = { g_loadThread[0], g_loadThread[1], g_vramThread };
        for (HANDLE &h : waits) {
            if (h != nullptr) {
                CloseHandle(h);
                h = nullptr;
            }
        }
        if (g_bootstrapThread != nullptr) {
            WaitForSingleObject(g_bootstrapThread, 1000);
            CloseHandle(g_bootstrapThread);
            g_bootstrapThread = nullptr;
        }
        // 清理未消费队列中的 device 引用：先锁内 swap 到局部容器，解锁后再 Release
        {
            std::deque<AsyncLoadTask> drained[2];
            {
                std::lock_guard<std::mutex> lk(g_loadMutex);
                for (int q = 0; q < 2; ++q)
                    drained[q].swap(g_loadQueue[q]);
            }
            for (int q = 0; q < 2; ++q) {
                for (auto &t : drained[q]) {
                    if (t.device) {
                        t.device->Release();
                        t.device = nullptr;
                    }
                }
            }
        }
        PipelineShutdownCleanup();
        // 线程已停 → 现在释放钩子与缓存才是安全的。
        // 旧实现从不 DetourDetach：DLL 卸载后游戏仍会跳进已释放的 trampoline。
        UninstallHooks();
        // 不在 DllMain 里释放 DirectStorage/D3D12 全局对象：实测 FreeLibrary 时
        // g_signal_queue/factory 的析构等待内部线程，而这些线程 detach 需 loader lock，
        // 会与 DllMain 互锁（进程退出由系统回收）。GDDS 的显式 Shutdown 仅留给独立冒烟工具。
        // ⚠️ 2026-09-23：退出时打印统计汇总 —— 必须在下面释放缓存**之前**，
        // 否则 cache_entries/cache_MB 全是 0。
        //
        // 为什么现在才加：`g_stats_created/matched/bound` 三个计数**一直被自增
        // 但从未被任何地方读取**（write-only 死存储）。于是上一批
        // "修正 g_stats_created 语义（原来与 matched 恒等）" 的改动
        // **没有任何可观测效果，也无法验收**。把汇总打出来，三个计数才有意义：
        //   hashed  = 带初始数据、被哈希过的纹理数【累计】
        //   matched = 其中命中 mod 覆盖的【累计】
        //   bound   = 替换 SRV 实际被绑定的次数【累计】
        //   hashed - matched = 哈希了但没命中（判断 mod 覆盖范围的关键量）
        //
        // 2026-11-22 追加的三个字段，各自口径必须连同本行一起读（AGENTS.md §五.6）：
        //   active    = g_activeCount【**当前状态·退出时刻快照**】—— 此刻活跃替换资源
        //               的条目数。⚠️ 它**不是**「本局是否有过活跃替换」的证据：原纹理
        //               销毁时 ReplacementTracker 会调 ActiveRemove，所以一局里替换全程
        //               生效、退出时仍可能读到 0（实测：bound>0 与 active=0 共存）。
        //               要证明「替换在该局生效过」，用同行的【累计】字段 matched>0 且 bound>0。
        //   overflow  = g_activeOverflow【累计】—— activeArr(4096) 写满而**静默丢弃**
        //               的登记次数，进程内不清零。
        //   observe   = g_observe_only【**当前状态**】—— 1=只记录匹配、不真正替换；
        //               它是配置值、整局恒定，故当前值即整局口径。
        //
        // 2026-11-23：本行**不**包含任何「抑制发生过几次」的字段 —— 那类字段属于
        // 一版从未进入本仓库的本地 TTL 实验，已随该实验移除，仓库历史里查不到。
        // 要读「UpdateSubresource 这个 API 被调用了吗」，用行尾的 upd_calls。
        //
        // 注：observe 用 (int) 显式转换传入 varargs，使口径一眼可见。
        //
        // 2026-11-22 末尾再追加一个字段（纹理哈希导出，配置键 dump_hashes）：
        //   hashes_unique = g_hash_dump_logged.size()【**当前状态·退出时刻快照**】—— 本进程内
        //                **不同**纹理哈希的个数，也就是日志里 `[hash]` 行的条数。
        //                ⚠️ 它**同时受配置影响**：dump_hashes=0（默认）时去重容器根本不填
        //                ⇒ 恒为 0。这个 0 **不含信息**（任何实现都得到 0，不构成证据），
        //                只说明「本局没开导出」，不能读成「本局没有纹理」。
        //                要读「本局到底哈希了多少个不同纹理」，必须先在 ini 里开 dump_hashes=1。
        //                与 `hashed=` 的关系：hashed 是**次数**（含同一纹理的重复创建），
        //                hashes_unique 是**不同哈希个数**；hashed > hashes_unique 是正常现象，
        //                且此时 `[hash]` 行数必须 = hashes_unique（不是 hashed）—— 这是去重判据。
        //
        // 2026-11-23 末尾再追加一个字段（钩子总调用次数）：
        //   upd_calls  = g_update_subresource_calls【**累计**】—— UpdateSubresource 钩子的
        //                **总调用次数**，与 dst 是否在活跃集无关（计数在钩子第一行、无条件）。
        //   ⚠️ 它不是「命中替换集的次数」：UpdateSubresource 侧没有对应计数，该侧命中恒 0
        //   由机制保证（见 HookUpdateSubresource 上方），加一个恒定 0 的字段只会变成无效
        //   判据（AGENTS.md §三 #21）。
        //   存在的唯一目的：区分实机上两种相反的世界 ——
        //     upd_calls==0      ⇒ 游戏**没有通过 immediate context** 调用该 API
        //                         （延迟上下文是另一份实现、不计入；UpdateSubresource1 未 hook）；
        //     upd_calls>0       ⇒ 调用了（此时再看同行的 matched/bound 判它是否触及过
        //                          替换集；2026-11-23 实测为 166018 次而命中 0 次）。
        // 2026-11-23 末尾再追加两个字段（私有数据失败可见性）：
        //   hash_fail    = g_hashSetFail【**累计**】—— SetResourceHash() 的
        //                  SetPrivateData(TL_HASH_GUID) 失败次数。失败 ⇒ 该纹理永不替换。
        //   tracker_fail = g_trackerAttachFail【**累计**】—— SetPrivateDataInterface(TL_TRACKER_GUID)
        //                  失败次数。失败 ⇒ 该纹理不进活跃集 ⇒ 单独绑定时 mod 静默不生效。
        //   ⚠️ 两者都是**失败次数**（正常机器上应为 0），不是成功次数；进程内不清零。
        //   非 0 时日志里必有对应 [warn] 行（首次 + 每 1024 次限流）给出 HRESULT。
        //   ⚠️ 两者的**失效强度不同**，别混读：hash_fail>0 ⇒ 该纹理**全或无地永不替换**
        //   （没有 hash ⇒ GetResourceHash 恒 false）；tracker_fail>0 的失效是**条件性**的 ——
        //   该纹理不进活跃集，单独绑定时透传，但有别的活跃替换资源在**同一次**
        //   SetShaderResources 里被绑定时，慢路径仍会按 hash 替换它（表现为「有时生效」）。
        // 只**追加**在行尾，既有字段的语义与顺序一律不动。
        // 取 size() 必须持 g_hash_dump_mutex（写方在渲染线程），且**在 g_lock 之外**取：
        // 虽然 DumpTextureHash 从不取 g_lock（不构成环），但没有必要把两把锁叠在一起。
        size_t hashes_unique = 0;
        {
            std::lock_guard<std::mutex> lk(g_hash_dump_mutex);
            hashes_unique = g_hash_dump_logged.size();
        }
        {
            std::lock_guard<std::mutex> lk(g_lock);
            // 行尾附「口径自述」段（AGENTS.md §五.6：结论行里每个数字都要写清是窗口/累计/当前状态）。
            // 用 '|' 分隔而不是改字段名：**保留**字段的 key=value 不变；2026-11-23 删除
            // copy_hits/copy_calls 属有意变更（其余字段一律不动，故旧日志的前半段与本构建不再逐字相同）。
            TL_LOG(L"[stat] hashed=%ld matched=%ld bound=%ld cache_entries=%u cache_MB=%u "
                   L"bind_log_suppressed=%llu active=%ld overflow=%ld observe=%d "
                   L"hashes_unique=%zu upd_calls=%ld hash_fail=%ld tracker_fail=%ld "
                   L"|schema 累计={hashed matched bound bind_log_suppressed overflow "
                   L"upd_calls hash_fail tracker_fail} 当前={cache_entries cache_MB active hashes_unique} "
                   L"配置={observe} · active=0 不代表未生效（原纹理销毁时会移出活跃集），"
                   L"判「本局生效过」用 matched>0 且 bound>0",
                   g_stats_created, g_stats_matched, g_stats_bound,
                   (unsigned)g_replacements.size(),
                   (unsigned)(g_cacheBytesTotal.load(std::memory_order_relaxed) / (1024ull * 1024ull)),
                   (unsigned long long)g_bind_log_suppressed.load(std::memory_order_relaxed),
                   g_activeCount.load(std::memory_order_relaxed),
                   g_activeOverflow.load(std::memory_order_relaxed),
                   (int)g_observe_only,
                   hashes_unique,
                   g_update_subresource_calls.load(std::memory_order_relaxed),
                   g_hashSetFail.load(std::memory_order_relaxed),
                   g_trackerAttachFail.load(std::memory_order_relaxed));
        }
        {
            const long n = g_loadMetricCount.load(std::memory_order_relaxed);
            const uint64_t total = g_loadMetricTotalUs.load(std::memory_order_relaxed);
            const uint64_t mx = g_loadMetricMaxUs.load(std::memory_order_relaxed);
            TL_LOG(L"[perf] loads=%ld avg_ms=%.3f max_ms=%.3f pipe_dds=%ld pipe_gdds=%ld "
                   L"|schema 累计={loads pipe_dds pipe_gdds} 派生={avg_ms max_ms}",
                   n, n > 0 ? (double)total / 1000.0 / (double)n : 0.0, (double)mx / 1000.0,
                   g_pipelineDdsCount.load(std::memory_order_relaxed),
                   g_pipelineGddsCount.load(std::memory_order_relaxed));
        }
        // 进程退出：统一释放全局持久化的替换缓存（正常运行时不随原纹理销毁，
        // 退出时一次清空；进程卸载后驱动侧资源由系统回收，此处显式 Release）
        {
            std::lock_guard<std::mutex> lk(g_lock);
            for (auto &kv : g_replacements) {
                if (kv.second.srv) {
                    RepSrvRemove(kv.second.srv);
                    kv.second.srv->Release();
                }
                if (kv.second.texture)
                    kv.second.texture->Release();
            }
            g_replacements.clear();
            g_idleSet.clear();
            g_idleLastUsed.clear();
            g_evictRecords.clear();
            g_cacheBytesTotal.store(0, std::memory_order_relaxed);
        }
        // FreeLibrary 路径：静态 DStorage COM 对象不能在 loader lock 内 Release（等内部线程会互锁），
        // 仅剥离静态持有；进程终止路径已在上方直接返回，由 OS 回收。
        ::tloader_gdds::DetachGlobalsForUnload();
        ::tloader::log_shutdown();
    }
    return TRUE;
}

// ---------------------------------------------------------------------------
// 导出：供宿主（Starward 插件加载器 / 其他 DLL）在 D3D11 设备创建后调用。
// 若宿主直接加载本 DLL，可调用此函数完成 hook。
// ---------------------------------------------------------------------------

extern "C" __declspec(dllexport) void TextureLoader_Attach(ID3D11Device *device,
                                                           ID3D11DeviceContext *context)
{
    AttachToDevice(device, context);
}
