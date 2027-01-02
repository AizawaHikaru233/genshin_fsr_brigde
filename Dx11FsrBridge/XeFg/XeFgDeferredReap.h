#pragma once

// XeFgDeferredReap.h —— XeFG 延迟回收与旧代 NGX 延后关停并发协调器（零 Win32 / D3D12 / SL 依赖）。
// 核心不变式：
//   1. deferred_count 恒等于「仍在 deferred_head 链表中的项数 + 已摘链但尚未完成 release_item() 的在途项数」；
//      仅在单条回收项彻底完成 release_item()（含 ReleaseFeature 与 COM Release）后再递减 deferred_count。
//   2. has_deferred_cleanups_core() 与领取 pending_ngx_shutdown_device 均检查 deferred_count == 0，
//      确保并发调用 reap_deferred_cleanups_core() 时，旧代 Shutdown1 绝不先于仍在途项的 ReleaseFeature 执行。
//   3. 保持 has_pending_ngx_shutdown == true 直至旧代 Shutdown1 与设备释放全部完成，
//      杜绝并发设备重建或关停提前越过守卫重置 API 或跨代误关。

#include <atomic>
#include <cstdint>
#include <mutex>

namespace xefg_native
{

template <typename StateT>
inline bool has_deferred_cleanups_core(const StateT &state) noexcept
{
    return state.deferred_count.load(std::memory_order_acquire) > 0u ||
           state.has_pending_ngx_shutdown.load(std::memory_order_acquire);
}

template <typename StateT, typename ItemT, typename ReleaseItemFn, typename ShutdownOldGenFn,
          typename SleepFn, typename NowMsFn>
inline void reap_deferred_cleanups_core(
    StateT &state,
    std::uint32_t wait_ms,
    ReleaseItemFn &&release_item,
    ShutdownOldGenFn &&shutdown_old_gen,
    SleepFn &&sleep_1ms,
    NowMsFn &&now_ms) noexcept
{
    if (state.process_detaching.load(std::memory_order_acquire))
        return;
    if (!has_deferred_cleanups_core(state))
        return;

    const std::uint64_t deadline = (wait_ms > 0u) ? (now_ms() + static_cast<std::uint64_t>(wait_ms)) : 0ull;
    while (true)
    {
        ItemT *ready_list = nullptr;
        std::uint32_t remaining = 0u;
        {
            std::lock_guard<std::mutex> lk(state.deferred_mtx);
            ItemT **pp = &state.deferred_head;
            while (*pp != nullptr)
            {
                ItemT *cur = *pp;
                if (cur->try_advance_and_is_ready())
                {
                    *pp = cur->next;
                    cur->next = ready_list;
                    ready_list = cur;
                    // 不在摘链时递减 deferred_count：将已摘链但在途释放的项仍计为待清理。
                }
                else
                {
                    ++remaining;
                    pp = &cur->next;
                }
            }
        }
        while (ready_list != nullptr)
        {
            ItemT *next = ready_list->next;
            release_item(ready_list);
            state.deferred_count.fetch_sub(1u, std::memory_order_acq_rel);
            ready_list = next;
        }

        // 仅当无未就绪项、无在途释放项（deferred_count == 0）且无存活代理时，领取并执行旧代 NGX Shutdown1。
        if (remaining == 0u &&
            state.deferred_count.load(std::memory_order_acquire) == 0u &&
            state.has_pending_ngx_shutdown.load(std::memory_order_acquire) &&
            state.live_proxy_count.load(std::memory_order_acquire) == 0u)
        {
            decltype(state.pending_ngx_shutdown_device) pending_dev = nullptr;
            std::uint64_t pending_epoch = 0u;
            {
                std::lock_guard<std::mutex> lk(state.deferred_mtx);
                if (state.deferred_head == nullptr &&
                    state.deferred_count.load(std::memory_order_acquire) == 0u &&
                    state.pending_ngx_shutdown_device != nullptr &&
                    state.live_proxy_count.load(std::memory_order_acquire) == 0u)
                {
                    pending_dev = state.pending_ngx_shutdown_device;
                    pending_epoch = state.pending_ngx_shutdown_epoch;
                    state.pending_ngx_shutdown_device = nullptr;
                    state.pending_ngx_shutdown_epoch = 0u;
                }
            }
            if (pending_dev != nullptr)
            {
                shutdown_old_gen(pending_dev, pending_epoch);
                {
                    std::lock_guard<std::mutex> lk(state.deferred_mtx);
                    if (state.pending_ngx_shutdown_device == nullptr)
                        state.has_pending_ngx_shutdown.store(false, std::memory_order_release);
                }
            }
        }

        const bool still_pending =
            (remaining > 0u) ||
            (state.deferred_count.load(std::memory_order_acquire) > 0u) ||
            state.has_pending_ngx_shutdown.load(std::memory_order_acquire);
        if (!still_pending || wait_ms == 0u || now_ms() >= deadline ||
            state.process_detaching.load(std::memory_order_acquire))
            break;
        sleep_1ms();
    }
}

} // namespace xefg_native
