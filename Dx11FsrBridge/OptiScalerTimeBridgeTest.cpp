// OptiScalerTimeBridgeTest.cpp — OptiScalerTimeBridge.h 的零依赖单元测试
//
// 覆盖：
//   1. has_vtable_call_offset / verify_read_upscaling_time_semantics（正向 + 4 个负例）；
//   2. find_unique_lea_xref（0 / 1 / 2 命中与正负位移）；
//   3. lookup_root_function_bounds（普通条目 + UNW_FLAG_CHAININFO 链式溯源）；
//   4. resolve_from_mapped_image（合成 64-bit PE 正向 + 字符串歧义 / 语义缺失负例）；
//   5. should_read_upscaling_time（首帧、GPU 滞后、同 fence 去重、推进后再读）；
//   6. 可选命令行 `--inspect-pe <path>`：离线映射真实 PE（含 OptiScaler.dll）并打印解析结果。
//
// 设计约束（AGENTS.md §四.I）：不写死任何本机路径；命令行参数由调用方显式传入。

#include "OptiScalerTimeBridge.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace
{

int g_failures = 0;
int g_checks = 0;

void check(bool cond, const char *name)
{
    ++g_checks;
    if (!cond)
    {
        ++g_failures;
        std::printf("[FAIL] %s\n", name);
    }
}

void put_u16(std::vector<std::uint8_t> &buf, std::size_t off, std::uint16_t v)
{
    buf[off] = static_cast<std::uint8_t>(v & 0xFFu);
    buf[off + 1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
}

void put_u32(std::vector<std::uint8_t> &buf, std::size_t off, std::uint32_t v)
{
    buf[off] = static_cast<std::uint8_t>(v & 0xFFu);
    buf[off + 1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    buf[off + 2] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
    buf[off + 3] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
}

void test_vtable_and_semantics()
{
    using namespace ffx12::optiscaler_time;

    // 正向：三种 D3D12 虚表调用偏移都出现（对应真实 ReadUpscalingTime 的 Map/Unmap/Freq）。
    const std::uint8_t good_body[] = {
        0x48, 0x83, 0xEC, 0x28,                         // sub rsp,28h
        0xFF, 0x50, 0x40,                               // call [rax+40h] Map
        0xFF, 0x50, 0x48,                               // call [rax+48h] Unmap
        0xFF, 0x90, 0x80, 0x00, 0x00, 0x00,             // call [rax+80h] GetTimestampFrequency
        0x48, 0x83, 0xC4, 0x28,                         // add rsp,28h
        0xC3
    };
    std::uint8_t padded[128] {};
    std::memcpy(padded, good_body, sizeof(good_body));
    check(has_vtable_call_offset(padded, sizeof(padded), 0x40u), "vtable call +0x40");
    check(has_vtable_call_offset(padded, sizeof(padded), 0x48u), "vtable call +0x48");
    check(has_vtable_call_offset(padded, sizeof(padded), 0x80u), "vtable call +0x80");
    check(!has_vtable_call_offset(padded, sizeof(padded), 0x88u), "vtable call +0x88 absent");
    check(verify_read_upscaling_time_semantics(padded, sizeof(padded)), "semantics positive");

    // REX (0x41) 前缀形式：41 FF 50 40 / 41 FF 90 80 00 00 00。
    const std::uint8_t rex_body[128] = {
        0x41, 0xFF, 0x50, 0x40,
        0x41, 0xFF, 0x50, 0x48,
        0x41, 0xFF, 0x90, 0x80, 0x00, 0x00, 0x00
    };
    check(verify_read_upscaling_time_semantics(rex_body, sizeof(rex_body)), "semantics positive REX");

    // 负例 1：缺 Map (+0x40)。
    std::uint8_t no_map[128] {};
    std::memcpy(no_map, padded, sizeof(no_map));
    no_map[5] = 0x48; // 改成 +0x48
    check(!has_vtable_call_offset(no_map, sizeof(no_map), 0x40u), "missing Map negative");
    check(!verify_read_upscaling_time_semantics(no_map, sizeof(no_map)), "semantics missing Map negative");

    // 负例 2：缺 Unmap (+0x48)。
    std::uint8_t no_unmap[128] {};
    std::memcpy(no_unmap, padded, sizeof(no_unmap));
    no_unmap[8] = 0x41;
    check(!verify_read_upscaling_time_semantics(no_unmap, sizeof(no_unmap)), "semantics missing Unmap negative");

    // 负例 3：缺 GetTimestampFrequency (+0x80) —— 改 disp32 为 0x84。
    std::uint8_t no_freq[128] {};
    std::memcpy(no_freq, padded, sizeof(no_freq));
    no_freq[12] = 0x84;
    check(!verify_read_upscaling_time_semantics(no_freq, sizeof(no_freq)), "semantics missing Freq negative");

    // 负例 4：长度越界（过短 / 过长）。
    check(!verify_read_upscaling_time_semantics(padded, 0x20u), "semantics too short negative");
    check(!verify_read_upscaling_time_semantics(padded, 0x2001u), "semantics too long negative");

    // modrm 0x54/0x94（SIB [rsp]）不得误判为虚表调用。
    const std::uint8_t sib_form[] = {
        0xFF, 0x54, 0x40, 0x00,
        0xFF, 0x94, 0x48, 0x00, 0x00, 0x00
    };
    check(!has_vtable_call_offset(sib_form, sizeof(sib_form), 0x40u), "sib modrm excluded (+0x40)");
    check(!has_vtable_call_offset(sib_form, sizeof(sib_form), 0x48u), "sib modrm excluded (+0x48)");
}

void test_find_unique_lea_xref()
{
    using namespace ffx12::optiscaler_time;

    // 0 命中。
    const std::uint8_t sec_empty[32] {};
    std::uint32_t rva = 0, hits = 0;
    check(!find_unique_lea_xref(sec_empty, 0x1000u, sizeof(sec_empty), 0x2000u, rva, hits) && hits == 0,
          "lea xref zero hits");

    // 1 命中（正位移）：sec_va=0x1000, i=0, next=0x1007, target=0x2000 ⇒ disp=0xFF9。
    std::uint8_t sec_one[32] {};
    sec_one[0] = 0x48;
    sec_one[1] = 0x8D;
    sec_one[2] = 0x05;
    const std::uint32_t disp_pos = 0x2000u - 0x1007u;
    std::memcpy(sec_one + 3, &disp_pos, 4);
    check(find_unique_lea_xref(sec_one, 0x1000u, sizeof(sec_one), 0x2000u, rva, hits) &&
              hits == 1 && rva == 0x1000u,
          "lea xref single positive");

    // 1 命中（负位移）：sec_va=0x1000, i=4 ⇒ next=0x100B；假设 target in same section at 0x0F00 ⇒ disp=-0x10B。
    std::uint8_t sec_neg[32] {};
    sec_neg[4] = 0x4C;
    sec_neg[5] = 0x8D;
    sec_neg[6] = 0x05;
    const std::int32_t disp_neg = static_cast<std::int32_t>(0x0F00) - static_cast<std::int32_t>(0x100Bu);
    std::memcpy(sec_neg + 7, &disp_neg, 4);
    check(find_unique_lea_xref(sec_neg, 0x1000u, sizeof(sec_neg), 0x0F00u, rva, hits) &&
              hits == 1 && rva == 0x1004u,
          "lea xref single negative");

    // 2 命中 ⇒ 歧义拒绝（返回 false, hits=2）。
    std::uint8_t sec_two[32] {};
    std::memcpy(sec_two, sec_one, 7);
    std::memcpy(sec_two + 12, sec_one, 7); // i=12, next=0x1013, disp=0x2000-0x1013=0xFED
    const std::uint32_t disp2 = 0x2000u - 0x1013u;
    std::memcpy(sec_two + 15, &disp2, 4);
    check(!find_unique_lea_xref(sec_two, 0x1000u, sizeof(sec_two), 0x2000u, rva, hits) && hits == 2,
          "lea xref ambiguous rejected");
}

void test_lookup_root_function_bounds()
{
    using namespace ffx12::optiscaler_time;

    std::vector<std::uint8_t> img(0x4000, 0);
    // 普通 .pdata 在 0x3000：两条 RUNTIME_FUNCTION。
    //   [0]: 0x1000..0x1100, unwind=0x3200 (无 chain)
    //   [1]: 0x1100..0x1180, unwind=0x3210 (UNW_FLAG_CHAININFO -> 根 0x0E00..0x1200)
    put_u32(img, 0x3000, 0x1000u);
    put_u32(img, 0x3004, 0x1100u);
    put_u32(img, 0x3008, 0x3200u);
    put_u32(img, 0x300C, 0x1100u);
    put_u32(img, 0x3010, 0x1180u);
    put_u32(img, 0x3014, 0x3210u);
    // UNWIND_INFO at 0x3200: flags=0 (root)
    img[0x3200] = 0x01;
    // UNWIND_INFO at 0x3210: Flags=4 (CHAININFO), CountOfCodes=1 (aligned=2) ⇒ chain 在 0x3210+4+4=0x3218
    img[0x3210] = static_cast<std::uint8_t>(1u | (4u << 3));
    img[0x3212] = 1;
    put_u32(img, 0x3218, 0x0E00u);
    put_u32(img, 0x321C, 0x1200u);
    put_u32(img, 0x3220, 0x3200u);

    std::uint32_t begin = 0, end = 0;
    check(lookup_root_function_bounds(img.data(), img.size(), 0x3000u, 24u, 0x1040u, begin, end) &&
              begin == 0x1000u && end == 0x1100u,
          "pdata plain lookup");
    check(lookup_root_function_bounds(img.data(), img.size(), 0x3000u, 24u, 0x1120u, begin, end) &&
              begin == 0x0E00u && end == 0x1200u,
          "pdata chaininfo root lookup");
    check(!lookup_root_function_bounds(img.data(), img.size(), 0x3000u, 24u, 0x2000u, begin, end),
          "pdata out of range negative");
    check(!lookup_root_function_bounds(img.data(), img.size(), 0x3000u, 0u, 0x1040u, begin, end),
          "pdata empty negative");
}

// 构造一个最小 64-bit 合成 PE（.text @0x1000, .rdata @0x2000, .pdata @0x3000）。
std::vector<std::uint8_t> build_synthetic_pe(const char *symbol,
                                             const std::uint8_t *func_body,
                                             std::size_t func_body_len,
                                             std::uint32_t func_begin_rva,
                                             std::size_t extra_symbol_dup = 0)
{
    using namespace ffx12::optiscaler_time;
    std::vector<std::uint8_t> img(0x4000, 0);
    // DOS header
    img[0] = 'M';
    img[1] = 'Z';
    put_u32(img, 0x3C, 0x100u);
    // NT headers @0x100
    img[0x100] = 'P';
    img[0x101] = 'E';
    put_u16(img, 0x104, 0x8664u); // Machine AMD64
    put_u16(img, 0x106, 3u);      // NumberOfSections
    put_u16(img, 0x114, 0xF0u);   // SizeOfOptionalHeader = 240
    // OptionalHeader64 @0x100+24 = 0x118
    put_u16(img, 0x118, 0x20Bu);       // Magic PE32+
    put_u32(img, 0x118 + 56, 0x4000u); // SizeOfImage
    put_u32(img, 0x118 + 60, 0x400u);  // SizeOfHeaders
    put_u32(img, 0x118 + 108, 16u);    // NumberOfRvaAndSizes
    put_u32(img, 0x118 + 112 + 3 * 8, 0x3000u); // Exception RVA
    put_u32(img, 0x118 + 116 + 3 * 8, 12u);     // Exception Size（单条 RUNTIME_FUNCTION）

    // Section headers @0x100+24+0xF0 = 0x208
    // .text: VA 0x1000, VSize 0x1000, Char 0x60000020
    const std::size_t sh = 0x208u;
    std::memcpy(img.data() + sh + 0, ".text", 5);
    put_u32(img, sh + 8, 0x1000u);
    put_u32(img, sh + 12, 0x1000u);
    put_u32(img, sh + 36, 0x60000020u);
    // .rdata: VA 0x2000, VSize 0x1000, Char 0x40000040
    std::memcpy(img.data() + sh + 40, ".rdata", 6);
    put_u32(img, sh + 40 + 8, 0x1000u);
    put_u32(img, sh + 40 + 12, 0x2000u);
    put_u32(img, sh + 40 + 36, 0x40000040u);
    // .pdata: VA 0x3000, VSize 0x1000, Char 0x40000040
    std::memcpy(img.data() + sh + 80, ".pdata", 6);
    put_u32(img, sh + 80 + 8, 0x40u);
    put_u32(img, sh + 80 + 12, 0x3000u);
    put_u32(img, sh + 80 + 36, 0x40000040u);

    // 1) 写入符号到 .rdata @0x2000（前面放一个 NUL 确认起点校验逻辑）。
    const std::size_t sym_len = std::strlen(symbol);
    std::memcpy(img.data() + 0x2000, symbol, sym_len);
    if (extra_symbol_dup > 0)
    {
        std::memcpy(img.data() + 0x2000 + sym_len + 8, symbol, sym_len);
    }

    // 2) 写入唯一 LEA 指令于 .text @func_begin_rva（必须落在此函数区间内），指向 0x2000。
    //    48 8D 0D disp32 ; next = func_begin_rva + 7 ; disp = 0x2000 - next
    img[func_begin_rva] = 0x48;
    img[func_begin_rva + 1] = 0x8D;
    img[func_begin_rva + 2] = 0x0D;
    put_u32(img, func_begin_rva + 3, 0x2000u - (func_begin_rva + 7u));

    // 3) 写入函数体到 .text @func_begin_rva + 8（避开前 7 字节的 LEA）。
    if (func_body != nullptr && func_body_len > 0)
        std::memcpy(img.data() + func_begin_rva + 8u, func_body, func_body_len);

    // 4) .pdata @0x3000 一条 RUNTIME_FUNCTION：func_begin..func_begin+0x100，unwind=0x3200。
    put_u32(img, 0x3000, func_begin_rva);
    put_u32(img, 0x3004, func_begin_rva + 0x100u);
    put_u32(img, 0x3008, 0x3200u);
    img[0x3200] = 0x01;
    return img;
}

void test_resolve_from_mapped_image()
{
    using namespace ffx12::optiscaler_time;

    std::uint8_t body[0x80] {};
    body[0] = 0x48;
    body[1] = 0x83;
    body[2] = 0xEC;
    body[3] = 0x28;
    body[5] = 0xFF; body[6] = 0x50; body[7] = 0x40;               // call [rax+40h] Map
    body[11] = 0xFF; body[12] = 0x50; body[13] = 0x48;             // call [rax+48h] Unmap
    body[17] = 0xFF; body[18] = 0x90; body[19] = 0x80; body[20] = 0; body[21] = 0; body[22] = 0;

    // 正向
    {
        auto img = build_synthetic_pe(k_target_symbol, body, sizeof(body), 0x1100u);
        const ResolveResult res = resolve_from_mapped_image(img.data(), img.size());
        check(res.func != nullptr && res.begin_rva == 0x1100u && res.end_rva == 0x1200u &&
                  std::strcmp(res.reason, "ok") == 0,
              "resolve positive");
    }

    // 负例：字符串重复 ⇒ str_ambiguous
    {
        auto img = build_synthetic_pe(k_target_symbol, body, sizeof(body), 0x1100u, 1u);
        const ResolveResult res = resolve_from_mapped_image(img.data(), img.size());
        check(res.func == nullptr && std::strcmp(res.reason, "str_ambiguous") == 0,
              "resolve str_ambiguous");
    }

    // 负例：字符串不存在 ⇒ str_not_found
    {
        auto img = build_synthetic_pe("SomeOtherSymbol", body, sizeof(body), 0x1100u);
        const ResolveResult res = resolve_from_mapped_image(img.data(), img.size());
        check(res.func == nullptr && std::strcmp(res.reason, "str_not_found") == 0,
              "resolve str_not_found");
    }

    // 负例：函数体缺少 GetTimestampFrequency (+0x80) ⇒ semantic_mismatch
    {
        std::uint8_t bad_body[0x80] {};
        bad_body[0] = 0xFF; bad_body[1] = 0x50; bad_body[2] = 0x40;
        bad_body[4] = 0xFF; bad_body[5] = 0x50; bad_body[6] = 0x48;
        auto img = build_synthetic_pe(k_target_symbol, bad_body, sizeof(bad_body), 0x1100u);
        const ResolveResult res = resolve_from_mapped_image(img.data(), img.size());
        check(res.func == nullptr && std::strcmp(res.reason, "semantic_mismatch") == 0,
              "resolve semantic_mismatch");
    }

    // 负例：LEA 不存在（把 .text 里的 LEA 清零）⇒ xref_not_found
    {
        auto img = build_synthetic_pe(k_target_symbol, body, sizeof(body), 0x1100u);
        std::memset(img.data() + 0x1100, 0, 8);
        const ResolveResult res = resolve_from_mapped_image(img.data(), img.size());
        check(res.func == nullptr && std::strcmp(res.reason, "xref_not_found") == 0,
              "resolve xref_not_found");
    }
}

void test_should_read()
{
    using namespace ffx12::optiscaler_time;
    // 首帧尚未提交 ⇒ 不读。
    check(!should_read_upscaling_time(5, 0, 0), "gate first frame not submitted");
    // 已提交但 GPU 未推进（completed == last_read == 0）⇒ 不读。
    check(!should_read_upscaling_time(0, 10, 0), "gate gpu lagging");
    // GPU 完成值等于已读值 ⇒ 不重复读。
    check(!should_read_upscaling_time(10, 10, 10), "gate same fence dedup");
    // GPU 完成值推进 ⇒ 读。
    check(should_read_upscaling_time(11, 10, 10), "gate fence advanced");
    // reset 后归零 ⇒ 不读。
    check(!should_read_upscaling_time(11, 0, 0), "gate after reset");
}

// --inspect-pe <path>：把磁盘 PE 按节表映射为内存镜像并调用 resolve_from_mapped_image。
int inspect_pe(const char *path)
{
    using namespace ffx12::optiscaler_time;
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        std::printf("inspect-pe: cannot open %s\n", path);
        return 2;
    }
    std::vector<std::uint8_t> file((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
    if (file.size() < 0x200 || file[0] != 'M' || file[1] != 'Z')
    {
        std::printf("inspect-pe: not a PE file\n");
        return 2;
    }
    const std::uint32_t e_lfanew = read_u32(file.data() + 0x3C);
    if (static_cast<std::size_t>(e_lfanew) + 24 + 240 > file.size())
    {
        std::printf("inspect-pe: truncated NT header\n");
        return 2;
    }
    const std::uint16_t num_sections = read_u16(file.data() + e_lfanew + 6);
    const std::uint16_t opt_size = read_u16(file.data() + e_lfanew + 20);
    const std::uint8_t *opt = file.data() + e_lfanew + 24;
    const std::uint32_t size_of_image = read_u32(opt + 56);
    const std::uint32_t size_of_headers = read_u32(opt + 60);
    std::vector<std::uint8_t> mapped(size_of_image, 0);
    if (size_of_headers > size_of_image || size_of_headers > file.size())
    {
        std::printf("inspect-pe: bad SizeOfHeaders\n");
        return 2;
    }
    std::memcpy(mapped.data(), file.data(), size_of_headers);
    const std::uint8_t *sec_base = opt + opt_size;
    for (std::uint16_t i = 0; i < num_sections; ++i)
    {
        const std::uint8_t *sh = sec_base + static_cast<std::size_t>(i) * 40u;
        const std::uint32_t sec_va = read_u32(sh + 12);
        const std::uint32_t raw_size = read_u32(sh + 16);
        const std::uint32_t virt_size = read_u32(sh + 8);
        const std::uint32_t raw_ptr = read_u32(sh + 20);
        std::uint32_t copy_len = virt_size != 0 ? virt_size : raw_size;
        if (copy_len > raw_size)
            copy_len = raw_size;
        if (sec_va >= size_of_image || raw_ptr >= file.size())
            continue;
        if (static_cast<std::size_t>(sec_va) + copy_len > size_of_image)
            copy_len = size_of_image - sec_va;
        if (static_cast<std::size_t>(raw_ptr) + copy_len > file.size())
            copy_len = static_cast<std::uint32_t>(file.size() - raw_ptr);
        std::memcpy(mapped.data() + sec_va, file.data() + raw_ptr, copy_len);
    }
    const ResolveResult res = resolve_from_mapped_image(mapped.data(), mapped.size());
    std::printf("inspect-pe: reason=%s begin_rva=0x%X end_rva=0x%X\n",
                res.reason,
                static_cast<unsigned>(res.begin_rva),
                static_cast<unsigned>(res.end_rva));
    return res.func != nullptr ? 0 : 1;
}

} // namespace

int main(int argc, char **argv)
{
    if (argc == 3 && std::strcmp(argv[1], "--inspect-pe") == 0)
        return inspect_pe(argv[2]);

    test_vtable_and_semantics();
    test_find_unique_lea_xref();
    test_lookup_root_function_bounds();
    test_resolve_from_mapped_image();
    test_should_read();

    std::printf("OptiScalerTimeBridgeTest: %d/%d passed\n",
                g_checks - g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
