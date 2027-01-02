#include "LiveDsvDepthTracker.h"

#include "NgxDepthSrvFmt.h"

#include <array>
#include <atomic>
#include <mutex>
#include <new>

namespace live_dsv_depth
{
namespace
{

constexpr std::size_t kMaxEntries = 4;
constexpr std::uint32_t kMinSize = 256;

struct Entry
{
    // 非拥有上下文地址键（仅同帧身份比对，避免延长 context 生命周期或形成循环引用）。
    ID3D11DeviceContext *ctx = nullptr;
    // 拥有 +1 引用；仅在锁外且 !g_detached 时释放，防止锁内释放触发驱动回调或退出期 UAF。
    ID3D11Texture2D *dst = nullptr;
    ID3D11Texture2D *src = nullptr;
    std::uint32_t w = 0;
    std::uint32_t h = 0;
    std::uint64_t epoch = 0;
    std::uint64_t order = 0;
};

struct TrackerState
{
    std::mutex mutex;
    // epoch 与 entries 同受 mutex 保护，消除锁外读写 epoch 的 TOCTOU。
    std::uint64_t epoch = 1;
    std::uint64_t next_order = 1;
    std::array<Entry, kMaxEntries> entries {};
    std::size_t count = 0;
};

std::atomic<bool> g_enabled { false };
std::atomic<bool> g_detached { false };
// 仅作 on_clear_dsv 的保守快判（表空时零 COM 调用）；严格在 TrackerState::mutex 内同步更新。
std::atomic<std::size_t> g_entry_count { 0 };
// 永不析构：避免 DLL_PROCESS_DETACH / CRT 静态析构期间出现析构顺序或 loader-lock 竞态。
std::atomic<TrackerState *> g_state { nullptr };

template <typename T>
inline void safe_release(T *&ptr) noexcept
{
    if (ptr != nullptr)
    {
        if (!g_detached.load(std::memory_order_acquire))
            ptr->Release();
        ptr = nullptr;
    }
}

TrackerState *get_state() noexcept
{
    TrackerState *st = g_state.load(std::memory_order_acquire);
    if (st != nullptr)
        return st;
    TrackerState *fresh = new (std::nothrow) TrackerState();
    if (fresh == nullptr)
        return nullptr;
    TrackerState *expected = nullptr;
    if (g_state.compare_exchange_strong(expected, fresh,
                                        std::memory_order_release,
                                        std::memory_order_acquire))
    {
        return fresh;
    }
    delete fresh;
    return expected;
}

inline int depth_family(DXGI_FORMAT fmt) noexcept
{
    // 2027-01-02（CO-LIVE-DSV-DEPTH-01）：仅放行 D32S8 {19,20} 与 D24S8 {44,45} 两族。
    if (fmt == DXGI_FORMAT_R32G8X24_TYPELESS || fmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT)
        return 1;
    if (fmt == DXGI_FORMAT_R24G8_TYPELESS || fmt == DXGI_FORMAT_D24_UNORM_S8_UINT)
        return 2;
    return 0;
}

inline bool is_valid_copy_pair(ID3D11Texture2D *dst_tex,
                               ID3D11Texture2D *src_tex,
                               std::uint32_t *out_w,
                               std::uint32_t *out_h) noexcept
{
    if (dst_tex == nullptr || src_tex == nullptr)
        return false;
    D3D11_TEXTURE2D_DESC dd {};
    D3D11_TEXTURE2D_DESC sd {};
    dst_tex->GetDesc(&dd);
    src_tex->GetDesc(&sd);
    if (dd.Width < kMinSize || dd.Height < kMinSize)
        return false;
    if (dd.Width != sd.Width || dd.Height != sd.Height)
        return false;
    if (sd.SampleDesc.Count != 1u || sd.MipLevels != 1u || sd.ArraySize != 1u)
        return false;
    if (dd.SampleDesc.Count != 1u || dd.MipLevels != 1u || dd.ArraySize != 1u)
        return false;
    if ((sd.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0u)
        return false;
    if ((sd.BindFlags & D3D11_BIND_DEPTH_STENCIL) == 0u)
        return false;
    const int dfam = depth_family(dd.Format);
    const int sfam = depth_family(sd.Format);
    if (dfam == 0 || dfam != sfam)
        return false;
    bool mapped = false;
    (void)ngx_depth_srv::depth_srv_format(sd.Format, &mapped);
    if (!mapped)
        return false;
    *out_w = dd.Width;
    *out_h = dd.Height;
    return true;
}

inline void push_release(std::array<ID3D11Texture2D *, kMaxEntries * 2> &out,
                         std::size_t &n,
                         Entry &e) noexcept
{
    if (e.dst != nullptr && n < out.size())
        out[n++] = e.dst;
    if (e.src != nullptr && n < out.size())
        out[n++] = e.src;
    e = {};
}

inline void release_batch(std::array<ID3D11Texture2D *, kMaxEntries * 2> &batch,
                          std::size_t n) noexcept
{
    for (std::size_t i = 0; i < n; ++i)
        safe_release(batch[i]);
}

// 锁内清空整表，所有旧指针换出至 batch 由调用方在锁外释放。
inline void drain_locked(TrackerState *st,
                         std::array<ID3D11Texture2D *, kMaxEntries * 2> &batch,
                         std::size_t &batch_n) noexcept
{
    for (std::size_t i = 0; i < st->count; ++i)
        push_release(batch, batch_n, st->entries[i]);
    st->count = 0;
    g_entry_count.store(0, std::memory_order_release);
}

// 锁内移除满足 dst == match || src == match 的全部条目，保持其余条目紧凑有序。
inline void remove_matching_locked(TrackerState *st,
                                   ID3D11Texture2D *match,
                                   std::array<ID3D11Texture2D *, kMaxEntries * 2> &batch,
                                   std::size_t &batch_n) noexcept
{
    std::size_t write = 0;
    for (std::size_t read = 0; read < st->count; ++read)
    {
        if (st->entries[read].dst == match || st->entries[read].src == match)
        {
            push_release(batch, batch_n, st->entries[read]);
            continue;
        }
        if (write != read)
        {
            st->entries[write] = st->entries[read];
            st->entries[read] = {};
        }
        ++write;
    }
    st->count = write;
    g_entry_count.store(st->count, std::memory_order_release);
}

} // namespace

void set_enabled(bool enabled) noexcept
{
    g_enabled.store(enabled, std::memory_order_release);
    if (enabled)
        return;
    TrackerState *st = g_state.load(std::memory_order_acquire);
    if (st == nullptr || g_detached.load(std::memory_order_acquire))
        return;
    std::array<ID3D11Texture2D *, kMaxEntries * 2> to_release {};
    std::size_t release_n = 0;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        drain_locked(st, to_release, release_n);
    }
    release_batch(to_release, release_n);
}

bool enabled() noexcept
{
    return g_enabled.load(std::memory_order_acquire) &&
           !g_detached.load(std::memory_order_acquire);
}

void on_present_boundary() noexcept
{
    if (!g_enabled.load(std::memory_order_acquire) ||
        g_detached.load(std::memory_order_acquire))
        return;
    TrackerState *st = g_state.load(std::memory_order_acquire);
    if (st == nullptr)
        return;
    std::array<ID3D11Texture2D *, kMaxEntries * 2> to_release {};
    std::size_t release_n = 0;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        if (g_detached.load(std::memory_order_acquire))
            return;
        ++st->epoch;
        drain_locked(st, to_release, release_n);
    }
    release_batch(to_release, release_n);
}

void on_copy_resource(ID3D11DeviceContext *context, ID3D11Resource *dst, ID3D11Resource *src) noexcept
{
    if (!g_enabled.load(std::memory_order_acquire) ||
        g_detached.load(std::memory_order_acquire) ||
        context == nullptr || dst == nullptr || src == nullptr || dst == src)
        return;
    if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
        return;

    ID3D11Texture2D *dst_tex = nullptr;
    if (FAILED(dst->QueryInterface(__uuidof(ID3D11Texture2D),
                                   reinterpret_cast<void **>(&dst_tex))) ||
        dst_tex == nullptr)
    {
        safe_release(dst_tex);
        return;
    }

    ID3D11Texture2D *src_tex = nullptr;
    if (FAILED(src->QueryInterface(__uuidof(ID3D11Texture2D),
                                   reinterpret_cast<void **>(&src_tex))))
    {
        src_tex = nullptr;
    }

    // 不同接口指针可能指向同一底层对象，QI 规范化后再拦自拷贝。
    if (dst_tex == src_tex)
    {
        safe_release(src_tex);
        safe_release(dst_tex);
        return;
    }

    std::uint32_t w = 0;
    std::uint32_t h = 0;
    const bool can_register = is_valid_copy_pair(dst_tex, src_tex, &w, &h);
    TrackerState *st = get_state();
    if (st == nullptr)
    {
        safe_release(src_tex);
        safe_release(dst_tex);
        return;
    }

    std::array<ID3D11Texture2D *, kMaxEntries * 2> to_release {};
    std::size_t release_n = 0;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        if (g_enabled.load(std::memory_order_acquire) &&
            !g_detached.load(std::memory_order_acquire))
        {
            // 先剔除被本次拷贝覆写的旧映射（无论新源是否合法），防止陈旧深度被误复用。
            remove_matching_locked(st, dst_tex, to_release, release_n);

            if (can_register)
            {
                if (st->count == kMaxEntries)
                {
                    std::size_t victim = 0;
                    for (std::size_t i = 1; i < st->count; ++i)
                    {
                        const Entry &cand = st->entries[i];
                        const Entry &cur = st->entries[victim];
                        if (cand.epoch < cur.epoch ||
                            (cand.epoch == cur.epoch && cand.order < cur.order))
                        {
                            victim = i;
                        }
                    }
                    push_release(to_release, release_n, st->entries[victim]);
                    for (std::size_t i = victim + 1; i < st->count; ++i)
                    {
                        st->entries[i - 1] = st->entries[i];
                        st->entries[i] = {};
                    }
                    --st->count;
                }

                dst_tex->AddRef();
                src_tex->AddRef();
                st->entries[st->count++] = Entry {
                    context,
                    dst_tex,
                    src_tex,
                    w,
                    h,
                    st->epoch,
                    st->next_order++
                };
                g_entry_count.store(st->count, std::memory_order_release);
            }
        }
    }

    release_batch(to_release, release_n);
    safe_release(src_tex);
    safe_release(dst_tex);
}

void on_clear_dsv(ID3D11DepthStencilView *dsv, UINT flags) noexcept
{
    if (!g_enabled.load(std::memory_order_acquire) ||
        g_detached.load(std::memory_order_acquire) ||
        dsv == nullptr ||
        (flags & D3D11_CLEAR_DEPTH) == 0u ||
        g_entry_count.load(std::memory_order_acquire) == 0u)
        return;

    TrackerState *st = g_state.load(std::memory_order_acquire);
    if (st == nullptr)
        return;

    ID3D11Resource *res = nullptr;
    dsv->GetResource(&res);
    if (res == nullptr)
        return;

    ID3D11Texture2D *tex = nullptr;
    if (FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D),
                                   reinterpret_cast<void **>(&tex))) ||
        tex == nullptr)
    {
        safe_release(tex);
        safe_release(res);
        return;
    }

    std::array<ID3D11Texture2D *, kMaxEntries * 2> to_release {};
    std::size_t release_n = 0;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        if (!g_detached.load(std::memory_order_acquire))
            remove_matching_locked(st, tex, to_release, release_n);
    }

    release_batch(to_release, release_n);
    safe_release(tex);
    safe_release(res);
}

ID3D11Texture2D *resolve_live_depth(ID3D11DeviceContext *context,
                                    ID3D11Texture2D *frozen_depth,
                                    std::uint32_t expected_w,
                                    std::uint32_t expected_h,
                                    DXGI_FORMAT *out_fmt) noexcept
{
    if (out_fmt != nullptr)
        *out_fmt = DXGI_FORMAT_UNKNOWN;
    if (!g_enabled.load(std::memory_order_acquire) ||
        g_detached.load(std::memory_order_acquire) ||
        context == nullptr || frozen_depth == nullptr ||
        expected_w == 0u || expected_h == 0u)
        return nullptr;

    TrackerState *st = g_state.load(std::memory_order_acquire);
    if (st == nullptr)
        return nullptr;

    ID3D11Texture2D *candidate = nullptr;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        if (g_detached.load(std::memory_order_acquire) ||
            !g_enabled.load(std::memory_order_acquire))
            return nullptr;
        for (std::size_t i = 0; i < st->count; ++i)
        {
            const Entry &e = st->entries[i];
            if (e.ctx == context && e.dst == frozen_depth &&
                e.w == expected_w && e.h == expected_h &&
                e.epoch == st->epoch)
            {
                candidate = e.src;
                candidate->AddRef();
                break;
            }
        }
    }

    if (candidate == nullptr)
        return nullptr;
    if (g_detached.load(std::memory_order_acquire))
        return nullptr;

    D3D11_TEXTURE2D_DESC sd {};
    candidate->GetDesc(&sd);
    if (sd.Width != expected_w || sd.Height != expected_h ||
        (sd.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0u)
    {
        safe_release(candidate);
        return nullptr;
    }

    if (out_fmt != nullptr)
        *out_fmt = sd.Format;
    return candidate;
}

void detach_on_process_exit() noexcept
{
    g_enabled.store(false, std::memory_order_release);
    g_detached.store(true, std::memory_order_release);
}

#if defined(LIVE_DSV_DEPTH_TEST)
void reset_for_test() noexcept
{
    g_enabled.store(false, std::memory_order_release);
    TrackerState *st = g_state.load(std::memory_order_acquire);
    if (st == nullptr || g_detached.load(std::memory_order_acquire))
        return;
    std::array<ID3D11Texture2D *, kMaxEntries * 2> to_release {};
    std::size_t release_n = 0;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        st->epoch = 1;
        st->next_order = 1;
        drain_locked(st, to_release, release_n);
    }
    release_batch(to_release, release_n);
}

std::size_t entry_count_for_test() noexcept
{
    TrackerState *st = g_state.load(std::memory_order_acquire);
    if (st == nullptr)
        return 0;
    std::lock_guard<std::mutex> lock(st->mutex);
    return st->count;
}
#endif

} // namespace live_dsv_depth
