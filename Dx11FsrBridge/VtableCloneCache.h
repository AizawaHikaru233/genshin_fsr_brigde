#pragma once

#include <cstdint>
#include <unordered_map>
#include <unordered_set>

namespace vtable_clone_cache
{
// 2026-12-29（Issue #42：对象堆地址复用）：
// 仅按对象地址缓存克隆状态，会在临时设备/上下文销毁并被新对象复用同地址时误判
// skip_already_cloned，导致新对象保持未挂钩原表。本缓存同时比对当前 vptr 与自有克隆表集合。
//
// 不变式：进程期内绝不对旧克隆表调用 VirtualFree，原因有二：
//   1. 防跨线程 UAF：并发线程可能仍持有并经由旧克隆表发起虚函数调用；
//   2. 保证 owned_clones 指针唯一性：若旧克隆表地址被 OS 释放并重分配给后续新建合法对象的
//      原 vtable，owned_clones 会将其误判为桥克隆表并拒绝对新对象挂钩。
// 每进程克隆表数量为个位数（KB 级），保留旧克隆表可无条件维持上述两条不变式。
enum class CloneAttempt : std::uint8_t
{
    InvalidInput,      // instance == nullptr 或 current_vptr == nullptr（绝不修改任何内部表）
    NeedClone,         // 未记录该 instance 且 current_vptr 不属于 owned_clones
    NeedCloneReused,   // instance 有旧记录，但 current_vptr != 旧克隆表且不在 owned_clones（发生堆地址复用）
    SkipAlreadyCloned, // current_vptr == 旧克隆表，或 current_vptr 属于 owned_clones（防止二次克隆）
};

struct VtableCloneCache
{
    std::unordered_map<const void *, void **> cloned_vtables;
    std::unordered_map<const void *, void **> original_vtables;
    std::unordered_set<const void *> owned_clones;

    CloneAttempt classify_clone_attempt(const void *instance, void **current_vptr) const
    {
        if (instance == nullptr || current_vptr == nullptr)
            return CloneAttempt::InvalidInput;

        const auto it = cloned_vtables.find(instance);
        if (it != cloned_vtables.end() && it->second == current_vptr)
            return CloneAttempt::SkipAlreadyCloned;
        if (owned_clones.contains(current_vptr))
            return CloneAttempt::SkipAlreadyCloned;
        if (it != cloned_vtables.end())
            return CloneAttempt::NeedCloneReused;
        return CloneAttempt::NeedClone;
    }

    // 仅移除按对象地址索引的陈旧映射；绝不移除 owned_clones（见文件头不变式）。
    void erase_instance(const void *instance)
    {
        cloned_vtables.erase(instance);
        original_vtables.erase(instance);
    }

    void record_installed(const void *instance, void **original_vptr, void **cloned_vptr)
    {
        cloned_vtables[instance] = cloned_vptr;
        original_vtables[instance] = original_vptr;
        owned_clones.insert(cloned_vptr);
    }

    bool is_currently_cloned(const void *instance, void **current_vptr) const
    {
        return classify_clone_attempt(instance, current_vptr) == CloneAttempt::SkipAlreadyCloned;
    }

    void **resolve_original_vtable(const void *instance, void **current_vptr) const
    {
        if (instance == nullptr || current_vptr == nullptr)
            return nullptr;

        const auto it = cloned_vtables.find(instance);
        if (it != cloned_vtables.end() && it->second == current_vptr)
        {
            const auto original = original_vtables.find(instance);
            return original != original_vtables.end() ? original->second : nullptr;
        }
        // 未知或别名指针携带桥自有克隆表：绝不能把克隆表当原表返回，避免自递归。
        if (owned_clones.contains(current_vptr))
            return nullptr;
        return current_vptr;
    }
};
}
