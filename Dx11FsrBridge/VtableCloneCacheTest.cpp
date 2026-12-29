// VtableCloneCacheTest.cpp —— VtableCloneCache.h 纯逻辑层的零 Win32 / 零 D3D 单测。
//
// 2026-12-29（Issue #42）：覆盖首次安装、同活对象幂等跳过、同地址同类/异类复用重建、
// resolve_original_vtable 返回新原表、复用后安装失败不留陈旧映射（且保留 owned_clones）、
// 外部/别名指针携带桥克隆 vptr 拒绝二次克隆、InvalidInput 零副作用等不变式。

#include "VtableCloneCache.h"

#include <cstdint>
#include <cstdio>

namespace
{
int g_checks = 0;
int g_failures = 0;

void check(bool cond, const char *what, int line)
{
    ++g_checks;
    if (!cond)
    {
        ++g_failures;
        std::printf("FAIL [line %d] %s\n", line, what);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)
#define CHECK_EQ(a, b) check((a) == (b), #a " == " #b, __LINE__)

void test_initial_install_and_idempotent_skip()
{
    using vtable_clone_cache::CloneAttempt;
    using vtable_clone_cache::VtableCloneCache;

    VtableCloneCache cache;
    int inst_a_storage = 0;
    void *const inst_a = &inst_a_storage;
    void *orig_a[2] = {nullptr, nullptr};
    void *clone_a[2] = {nullptr, nullptr};

    CHECK_EQ(cache.classify_clone_attempt(inst_a, orig_a), CloneAttempt::NeedClone);
    CHECK(!cache.is_currently_cloned(inst_a, orig_a));
    CHECK_EQ(cache.resolve_original_vtable(inst_a, orig_a), orig_a);

    cache.record_installed(inst_a, orig_a, clone_a);
    CHECK(cache.owned_clones.contains(clone_a));
    CHECK_EQ(cache.classify_clone_attempt(inst_a, clone_a), CloneAttempt::SkipAlreadyCloned);
    CHECK(cache.is_currently_cloned(inst_a, clone_a));
    CHECK_EQ(cache.resolve_original_vtable(inst_a, clone_a), orig_a);
}

void test_reuse_same_class_and_different_class()
{
    using vtable_clone_cache::CloneAttempt;
    using vtable_clone_cache::VtableCloneCache;

    // 同地址同类复用（如 2x2 临时设备释放后，真实设备复用同地址且指向同一 .rdata 原表）。
    {
        VtableCloneCache cache;
        int inst_storage = 0;
        void *const inst = &inst_storage;
        void *orig_a[2] = {nullptr, nullptr};
        void *clone_a1[2] = {nullptr, nullptr};
        void *clone_a2[2] = {nullptr, nullptr};

        cache.record_installed(inst, orig_a, clone_a1);
        CHECK_EQ(cache.classify_clone_attempt(inst, orig_a), CloneAttempt::NeedCloneReused);
        CHECK(!cache.is_currently_cloned(inst, orig_a));
        CHECK_EQ(cache.resolve_original_vtable(inst, orig_a), orig_a);

        cache.erase_instance(inst);
        CHECK(cache.owned_clones.contains(clone_a1));
        cache.record_installed(inst, orig_a, clone_a2);

        CHECK_EQ(cache.classify_clone_attempt(inst, clone_a2), CloneAttempt::SkipAlreadyCloned);
        CHECK_EQ(cache.resolve_original_vtable(inst, clone_a2), orig_a);
        CHECK(cache.owned_clones.contains(clone_a1));
        CHECK(cache.owned_clones.contains(clone_a2));
    }

    // 同地址异类复用：必须返回新原表 orig_b，绝不返回旧原表 orig_a。
    {
        VtableCloneCache cache;
        int inst_storage = 0;
        void *const inst = &inst_storage;
        void *orig_a[2] = {nullptr, nullptr};
        void *orig_b[2] = {nullptr, nullptr};
        void *clone_a[2] = {nullptr, nullptr};
        void *clone_b[2] = {nullptr, nullptr};

        cache.record_installed(inst, orig_a, clone_a);
        CHECK_EQ(cache.classify_clone_attempt(inst, orig_b), CloneAttempt::NeedCloneReused);
        CHECK(!cache.is_currently_cloned(inst, orig_b));
        CHECK_EQ(cache.resolve_original_vtable(inst, orig_b), orig_b);

        cache.erase_instance(inst);
        CHECK_EQ(cache.resolve_original_vtable(inst, orig_b), orig_b);
        cache.record_installed(inst, orig_b, clone_b);

        CHECK_EQ(cache.classify_clone_attempt(inst, clone_b), CloneAttempt::SkipAlreadyCloned);
        CHECK_EQ(cache.resolve_original_vtable(inst, clone_b), orig_b);
        CHECK_EQ(cache.resolve_original_vtable(inst, orig_a), orig_a);
        CHECK(cache.owned_clones.contains(clone_a));
        CHECK(cache.owned_clones.contains(clone_b));
    }
}

void test_reuse_install_failure_leaves_no_stale_mapping()
{
    using vtable_clone_cache::CloneAttempt;
    using vtable_clone_cache::VtableCloneCache;

    VtableCloneCache cache;
    int inst_storage = 0;
    int alias_storage = 0;
    void *const inst = &inst_storage;
    void *const alias = &alias_storage;
    void *orig_a[2] = {nullptr, nullptr};
    void *orig_b[2] = {nullptr, nullptr};
    void *clone_a[2] = {nullptr, nullptr};

    cache.record_installed(inst, orig_a, clone_a);
    CHECK_EQ(cache.classify_clone_attempt(inst, orig_b), CloneAttempt::NeedCloneReused);

    // 模拟复用后在补丁越界或 VirtualAlloc 阶段失败：已 erase_instance，但未调用 record_installed。
    cache.erase_instance(inst);
    CHECK(!cache.cloned_vtables.contains(inst));
    CHECK(!cache.original_vtables.contains(inst));
    CHECK(cache.owned_clones.contains(clone_a));

    CHECK_EQ(cache.classify_clone_attempt(inst, orig_b), CloneAttempt::NeedClone);
    CHECK_EQ(cache.resolve_original_vtable(inst, orig_b), orig_b);
    // 旧克隆表仍留在 owned_clones：若后续任意指针仍携带旧克隆表，仍拒绝对其二次克隆且原表返回 nullptr。
    CHECK_EQ(cache.classify_clone_attempt(inst, clone_a), CloneAttempt::SkipAlreadyCloned);
    CHECK_EQ(cache.resolve_original_vtable(inst, clone_a), nullptr);
    CHECK_EQ(cache.classify_clone_attempt(alias, clone_a), CloneAttempt::SkipAlreadyCloned);
    CHECK_EQ(cache.resolve_original_vtable(alias, clone_a), nullptr);
}

void test_alias_with_owned_clone_rejected()
{
    using vtable_clone_cache::CloneAttempt;
    using vtable_clone_cache::VtableCloneCache;

    VtableCloneCache cache;
    int inst_a_storage = 0;
    int alias_storage = 0;
    void *const inst_a = &inst_a_storage;
    void *const alias = &alias_storage;
    void *orig_a[2] = {nullptr, nullptr};
    void *clone_a[2] = {nullptr, nullptr};

    cache.record_installed(inst_a, orig_a, clone_a);
    CHECK_EQ(cache.classify_clone_attempt(alias, clone_a), CloneAttempt::SkipAlreadyCloned);
    CHECK(cache.is_currently_cloned(alias, clone_a));
    CHECK_EQ(cache.resolve_original_vtable(alias, clone_a), nullptr);

    // 异常防御：cloned_vtables 命中但 original_vtables 缺失时 fail-safe 返回 nullptr。
    cache.original_vtables.erase(inst_a);
    CHECK_EQ(cache.resolve_original_vtable(inst_a, clone_a), nullptr);
}

void test_invalid_input_has_no_side_effects()
{
    using vtable_clone_cache::CloneAttempt;
    using vtable_clone_cache::VtableCloneCache;

    VtableCloneCache cache;
    int inst_storage = 0;
    void *const inst = &inst_storage;
    void *orig_a[2] = {nullptr, nullptr};
    void *clone_a[2] = {nullptr, nullptr};

    cache.record_installed(inst, orig_a, clone_a);
    const std::size_t cloned_count = cache.cloned_vtables.size();
    const std::size_t orig_count = cache.original_vtables.size();
    const std::size_t owned_count = cache.owned_clones.size();

    CHECK_EQ(cache.classify_clone_attempt(nullptr, orig_a), CloneAttempt::InvalidInput);
    CHECK_EQ(cache.classify_clone_attempt(inst, nullptr), CloneAttempt::InvalidInput);
    CHECK_EQ(cache.classify_clone_attempt(nullptr, nullptr), CloneAttempt::InvalidInput);

    CHECK(!cache.is_currently_cloned(nullptr, orig_a));
    CHECK(!cache.is_currently_cloned(inst, nullptr));
    CHECK(!cache.is_currently_cloned(nullptr, nullptr));

    CHECK_EQ(cache.resolve_original_vtable(nullptr, orig_a), nullptr);
    CHECK_EQ(cache.resolve_original_vtable(inst, nullptr), nullptr);
    CHECK_EQ(cache.resolve_original_vtable(nullptr, nullptr), nullptr);

    cache.erase_instance(nullptr);

    CHECK_EQ(cache.cloned_vtables.size(), cloned_count);
    CHECK_EQ(cache.original_vtables.size(), orig_count);
    CHECK_EQ(cache.owned_clones.size(), owned_count);
    CHECK_EQ(cache.resolve_original_vtable(inst, clone_a), orig_a);
}
}

int main()
{
    test_initial_install_and_idempotent_skip();
    test_reuse_same_class_and_different_class();
    test_reuse_install_failure_leaves_no_stale_mapping();
    test_alias_with_owned_clone_rejected();
    test_invalid_input_has_no_side_effects();

    std::printf("VtableCloneCacheTest: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
