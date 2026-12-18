// VolumetricCloudUnlockTest.cpp —— VolumetricCloudUnlock 纯函数与状态机单测（无 GPU / 无 Detours）。
//
// 编译定义：VOLUMETRIC_CLOUD_UNLOCK_NO_DETOURS=1。
// 覆盖：
//   1) 合成 il2cpp 缓冲同时命中 Cloud_Switcher（15B 序言）与 Cloud_Switcher_ByHeight（12B 序言）；
//   2) 重复命中同一类 ⇒ fail-closed 归零；
//   3) 目标序言失配 ⇒ 0 命中；
//   4) 负偏移/越界跳转 ⇒ 安全 0 命中；
//   5) null/过短缓冲 ⇒ 安全 0 命中；
//   6) install(0, false, sink) 关闭态 ⇒ 返回 false、未安装、shutdown() 无输出。

#include "VolumetricCloudUnlock.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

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

std::vector<std::string> g_logs;

void test_sink(const char *line)
{
    if (line != nullptr)
        g_logs.emplace_back(line);
}

void append_pattern(std::vector<std::uint8_t> &buf, std::uint32_t jump_src_off,
                    const std::vector<std::uint8_t> &prologue)
{
    const std::uint8_t try_bytes[8] = { 0x80, 0x79, 0x18, 0x00, 0x0F, 0x94, 0xC2, 0xE9 };
    buf.insert(buf.end(), try_bytes, try_bytes + 8);
    const std::uint32_t dst_off = static_cast<std::uint32_t>(buf.size() + 4);
    const std::int32_t rel = static_cast<std::int32_t>(dst_off) -
                             static_cast<std::int32_t>(jump_src_off + 12);
    for (int b = 0; b < 4; ++b)
        buf.push_back(static_cast<std::uint8_t>((static_cast<std::uint32_t>(rel) >> (b * 8)) & 0xFF));
    buf.insert(buf.end(), prologue.begin(), prologue.end());
}

void test_scanner_unique()
{
    using namespace volumetric_cloud_unlock;
    const std::vector<std::uint8_t> prologue_switcher = {
        0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xCE,
        0x88, 0x51, 0x58, 0x48, 0x8B, 0x49, 0x50,
    };
    const std::vector<std::uint8_t> prologue_by_height = {
        0x56, 0x48, 0x83, 0xEC, 0x20, 0x88, 0x51, 0x70, 0x48, 0x8B, 0x41, 0x68,
    };

    std::vector<std::uint8_t> buf(0x40, 0xCC);
    const std::uint32_t try1_off = 0x20;
    const std::uint32_t use1_off = 0x60;
    buf.resize(use1_off + prologue_switcher.size(), 0xCC);
    const std::uint8_t try_bytes[8] = { 0x80, 0x79, 0x18, 0x00, 0x0F, 0x94, 0xC2, 0xE9 };
    std::memcpy(buf.data() + try1_off, try_bytes, 8);
    const std::int32_t rel1 = static_cast<std::int32_t>(use1_off) -
                              static_cast<std::int32_t>(try1_off + 12);
    for (int b = 0; b < 4; ++b)
        buf[try1_off + 8 + b] = static_cast<std::uint8_t>((static_cast<std::uint32_t>(rel1) >> (b * 8)) & 0xFF);
    std::memcpy(buf.data() + use1_off, prologue_switcher.data(), prologue_switcher.size());

    buf.resize(buf.size() + 0x10, 0xCC);
    const std::uint32_t try2_off = static_cast<std::uint32_t>(buf.size());
    buf.resize(try2_off + 12, 0xCC);
    std::memcpy(buf.data() + try2_off, try_bytes, 8);
    const std::uint32_t bh_off = try2_off + 12 + 0x20;
    buf.resize(bh_off + prologue_by_height.size(), 0xCC);
    std::memcpy(buf.data() + bh_off, prologue_by_height.data(), prologue_by_height.size());
    const std::int32_t rel2 = static_cast<std::int32_t>(bh_off) -
                              static_cast<std::int32_t>(try2_off + 12);
    for (int b = 0; b < 4; ++b)
        buf[try2_off + 8 + b] = static_cast<std::uint8_t>((static_cast<std::uint32_t>(rel2) >> (b * 8)) & 0xFF);

    const Targets t = find_targets(buf.data(), buf.size(), 0x6BA3000);
    CHECK(t.switcher_hits == 1u);
    CHECK(t.switcher_try_rva == 0x6BA3000 + try1_off);
    CHECK(t.switcher_use_rva == 0x6BA3000 + use1_off);
    CHECK(t.by_height_hits == 1u);
    CHECK(t.by_height_try_rva == 0x6BA3000 + try2_off);
    CHECK(t.by_height_use_rva == 0x6BA3000 + bh_off);
}

void test_scanner_duplicates()
{
    using namespace volumetric_cloud_unlock;
    const std::vector<std::uint8_t> prologue_switcher = {
        0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xCE,
        0x88, 0x51, 0x58, 0x48, 0x8B, 0x49, 0x50,
    };
    const std::vector<std::uint8_t> prologue_by_height = {
        0x56, 0x48, 0x83, 0xEC, 0x20, 0x88, 0x51, 0x70, 0x48, 0x8B, 0x41, 0x68,
    };
    std::vector<std::uint8_t> buf(0x10, 0xCC);
    append_pattern(buf, static_cast<std::uint32_t>(buf.size()), prologue_switcher);
    buf.resize(buf.size() + 0x10, 0xCC);
    append_pattern(buf, static_cast<std::uint32_t>(buf.size()), prologue_switcher);
    buf.resize(buf.size() + 0x10, 0xCC);
    append_pattern(buf, static_cast<std::uint32_t>(buf.size()), prologue_by_height);
    buf.resize(buf.size() + 0x10, 0xCC);
    append_pattern(buf, static_cast<std::uint32_t>(buf.size()), prologue_by_height);
    const Targets t = find_targets(buf.data(), buf.size(), 0x1000);
    CHECK(t.switcher_hits == 2u);
    CHECK(t.switcher_try_rva == 0u);
    CHECK(t.switcher_use_rva == 0u);
    CHECK(t.by_height_hits == 2u);
    CHECK(t.by_height_try_rva == 0u);
    CHECK(t.by_height_use_rva == 0u);
}

void test_scanner_invalid()
{
    using namespace volumetric_cloud_unlock;
    std::vector<std::uint8_t> buf(0x10, 0xCC);
    append_pattern(buf, static_cast<std::uint32_t>(buf.size()), std::vector<std::uint8_t>(15, 0x90));
    Targets t = find_targets(buf.data(), buf.size(), 0x1000);
    CHECK(t.switcher_hits == 0u && t.by_height_hits == 0u);
    CHECK(t.switcher_use_rva == 0u && t.by_height_use_rva == 0u);

    const std::uint8_t try_bytes[8] = { 0x80, 0x79, 0x18, 0x00, 0x0F, 0x94, 0xC2, 0xE9 };
    std::vector<std::uint8_t> neg(0x40, 0xCC);
    std::memcpy(neg.data() + 4, try_bytes, 8);
    neg[12] = 0xF0; neg[13] = 0xFF; neg[14] = 0xFF; neg[15] = 0xFF;
    t = find_targets(neg.data(), neg.size(), 0x1000);
    CHECK(t.switcher_hits == 0u && t.by_height_hits == 0u);

    std::vector<std::uint8_t> pos(0x20, 0xCC);
    std::memcpy(pos.data(), try_bytes, 8);
    pos[8] = 0x7F; pos[9] = 0x00; pos[10] = 0x00; pos[11] = 0x00;
    t = find_targets(pos.data(), pos.size(), 0x1000);
    CHECK(t.switcher_hits == 0u && t.by_height_hits == 0u);

    const Targets t0 = find_targets(nullptr, 1024, 0);
    CHECK(t0.switcher_hits == 0u && t0.by_height_hits == 0u);
    const std::uint8_t tiny[8] = { 0x80, 0x79, 0x18, 0x00, 0x0F, 0x94, 0xC2, 0xE9 };
    const Targets t1 = find_targets(tiny, sizeof(tiny), 0x1000);
    CHECK(t1.switcher_hits == 0u && t1.by_height_hits == 0u);
}

void test_disabled_lifecycle()
{
    using namespace volumetric_cloud_unlock;
    g_logs.clear();
    CHECK(!installed());
    CHECK(!install(0, false, &test_sink));
    CHECK(!installed());
    shutdown();
    CHECK(g_logs.empty());
}

} // namespace

int main()
{
    std::printf("VolumetricCloudUnlockTest\n");
    test_scanner_unique();
    test_scanner_duplicates();
    test_scanner_invalid();
    test_disabled_lifecycle();
    if (g_failures == 0)
        std::printf("ALL PASS (%d checks)\n", g_checks);
    else
        std::printf("%d FAILURE(S) out of %d checks\n", g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
