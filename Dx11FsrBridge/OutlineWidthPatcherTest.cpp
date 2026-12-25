#include "OutlineWidthPatcher.h"

#include <Windows.h>
#include <d3d11.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

namespace
{

int g_failures = 0;

void check_impl(bool cond, const char *expr, int line)
{
    if (!cond)
    {
        std::fprintf(stderr, "[FAIL] line %d: %s\n", line, expr);
        ++g_failures;
    }
}

#define CHECK(cond) check_impl((cond), #cond, __LINE__)

inline void push_u32_le(std::vector<std::uint8_t> &buf, std::uint32_t v)
{
    buf.push_back(static_cast<std::uint8_t>(v & 0xffu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8) & 0xffu));
    buf.push_back(static_cast<std::uint8_t>((v >> 16) & 0xffu));
    buf.push_back(static_cast<std::uint8_t>((v >> 24) & 0xffu));
}

inline void write_u32_le(std::uint8_t *p, std::uint32_t v)
{
    p[0] = static_cast<std::uint8_t>(v & 0xffu);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
    p[2] = static_cast<std::uint8_t>((v >> 16) & 0xffu);
    p[3] = static_cast<std::uint8_t>((v >> 24) & 0xffu);
}

inline std::uint32_t read_u32_le(const std::uint8_t *p)
{
    return static_cast<std::uint32_t>(p[0])
        | (static_cast<std::uint32_t>(p[1]) << 8)
        | (static_cast<std::uint32_t>(p[2]) << 16)
        | (static_cast<std::uint32_t>(p[3]) << 24);
}

inline std::uint32_t float_bits(float v)
{
    std::uint32_t bits = 0u;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

std::vector<std::uint8_t> build_synthetic_dxbc(
    std::uint32_t program_type,
    bool include_mov_001,
    bool include_customdata,
    bool include_mul_constants,
    std::size_t *out_mul_imm_byte_offset = nullptr,
    bool include_z_mul_constants = false,
    std::size_t *out_mov_imm_byte_offset = nullptr,
    std::size_t *out_z_mul4_imm_byte_offset = nullptr,
    std::size_t *out_z_mul1_imm_byte_offset = nullptr)
{
    std::vector<std::uint32_t> words;
    words.push_back((program_type << 16u) | 0x0050u); // vs_5_0 / ps_5_0
    words.push_back(0u); // placeholder for word_count

    if (include_customdata)
    {
        // dcl_immediateConstantBuffer (0x00001835), len = 6 dwords
        words.push_back(0x00001835u);
        words.push_back(6u);
        words.push_back(float_bits(1.0f));
        words.push_back(float_bits(2.0f));
        words.push_back(float_bits(3.0f));
        words.push_back(float_bits(4.0f));
    }

    if (include_mov_001)
    {
        // mov r0.z, l(0.01f)
        words.push_back((5u << 24u) | 0x36u);
        words.push_back(0x00100042u); // TEMP r0.z (write mask 0x4, 1D index)
        words.push_back(0u);
        words.push_back(0x00004001u); // IMMEDIATE32 1-comp
        const std::size_t mov_imm_idx = words.size();
        words.push_back(0x3c23d70au); // 0.01f
        if (out_mov_imm_byte_offset != nullptr)
            *out_mov_imm_byte_offset = 36u + 8u + mov_imm_idx * 4u;
    }

    if (include_mul_constants)
    {
        // mul r1.xyz, r0.xyzx, l(0.414250195f, 41.425018311f, 1.242750525f, 1.0f)
        words.push_back((10u << 24u) | 0x38u);
        words.push_back(0x00100072u); // TEMP r1.xyz
        words.push_back(1u);
        words.push_back(0x00100e42u); // TEMP r0.xyzx
        words.push_back(0u);
        words.push_back(0x00004002u); // IMMEDIATE32 4-comp
        const std::size_t imm_word_idx = words.size();
        words.push_back(0x3ed4189au); // 0.414250195f
        words.push_back(0x4225b338u); // 41.425018311f
        words.push_back(0x3f9f1273u); // 1.242750525f
        words.push_back(0x3f800000u); // 1.0f (should remain untouched)
        if (out_mul_imm_byte_offset != nullptr)
        {
            *out_mul_imm_byte_offset = 36u + 8u + imm_word_idx * 4u;
        }
    }

    if (include_z_mul_constants)
    {
        // mul r2.xyzw, r0.xyzw, l(0.01f, 0.01f, 0.01f, 0.0f)
        words.push_back((10u << 24u) | 0x38u);
        words.push_back(0x001000f2u); // TEMP r2.xyzw
        words.push_back(2u);
        words.push_back(0x00100e42u); // TEMP r0.xyzw
        words.push_back(0u);
        words.push_back(0x00004002u); // IMMEDIATE32 4-comp
        const std::size_t z4_idx = words.size();
        words.push_back(0x3c23d70au); // 0.01f
        words.push_back(0x3c23d70au); // 0.01f
        words.push_back(0x3c23d70au); // 0.01f
        words.push_back(0x00000000u); // 0.0f (should remain untouched)
        if (out_z_mul4_imm_byte_offset != nullptr)
            *out_z_mul4_imm_byte_offset = 36u + 8u + z4_idx * 4u;

        // mul r3.x, r0.x, l(0.01f)
        words.push_back((7u << 24u) | 0x38u);
        words.push_back(0x00100012u); // TEMP r3.x
        words.push_back(3u);
        words.push_back(0x00100002u); // TEMP r0.x
        words.push_back(0u);
        words.push_back(0x00004001u); // IMMEDIATE32 1-comp
        const std::size_t z1_idx = words.size();
        words.push_back(0x3c23d70au); // 0.01f
        if (out_z_mul1_imm_byte_offset != nullptr)
            *out_z_mul1_imm_byte_offset = 36u + 8u + z1_idx * 4u;
    }

    // ret
    words.push_back((1u << 24u) | 0x3eu);
    words[1] = static_cast<std::uint32_t>(words.size());

    const std::uint32_t chunk_size = static_cast<std::uint32_t>(words.size() * 4u);
    const std::uint32_t total_size = 36u + 8u + chunk_size;

    std::vector<std::uint8_t> dxbc;
    dxbc.reserve(total_size);
    dxbc.push_back('D');
    dxbc.push_back('X');
    dxbc.push_back('B');
    dxbc.push_back('C');
    for (int i = 0; i < 16; ++i)
        dxbc.push_back(0u); // checksum placeholder
    push_u32_le(dxbc, 1u); // version
    push_u32_le(dxbc, total_size);
    push_u32_le(dxbc, 1u); // chunk count
    push_u32_le(dxbc, 36u); // chunk 0 offset

    dxbc.push_back('S');
    dxbc.push_back('H');
    dxbc.push_back('E');
    dxbc.push_back('X');
    push_u32_le(dxbc, chunk_size);
    for (const std::uint32_t w : words)
        push_u32_le(dxbc, w);

    outline_patcher::compute_dxbc_checksum(dxbc.data(), dxbc.size(), dxbc.data() + 4u);
    return dxbc;
}

void test_scale_validation()
{
    CHECK(!outline_patcher::is_valid_scale(0.24f));
    CHECK(outline_patcher::is_valid_scale(0.25f));
    CHECK(outline_patcher::is_valid_scale(1.0f));
    CHECK(outline_patcher::is_valid_scale(1.6f));
    CHECK(outline_patcher::is_valid_scale(4.0f));
    CHECK(!outline_patcher::is_valid_scale(4.01f));
    CHECK(!outline_patcher::is_valid_scale(-1.0f));
    CHECK(!outline_patcher::is_valid_scale(std::numeric_limits<float>::quiet_NaN()));
    CHECK(!outline_patcher::is_valid_scale(std::numeric_limits<float>::infinity()));

    CHECK(!outline_patcher::is_scale_active(1.0f));
    CHECK(!outline_patcher::is_scale_active(1.000001f));
    CHECK(!outline_patcher::is_scale_active(0.1f));
    CHECK(!outline_patcher::is_scale_active(5.0f));
    CHECK(outline_patcher::is_scale_active(0.25f));
    CHECK(outline_patcher::is_scale_active(1.6f));
    CHECK(outline_patcher::is_scale_active(4.0f));

    CHECK(!outline_patcher::is_valid_z_offset_scale(0.24f));
    CHECK(outline_patcher::is_valid_z_offset_scale(0.25f));
    CHECK(outline_patcher::is_valid_z_offset_scale(1.0f));
    CHECK(outline_patcher::is_valid_z_offset_scale(3.0f));
    CHECK(outline_patcher::is_valid_z_offset_scale(8.0f));
    CHECK(!outline_patcher::is_valid_z_offset_scale(8.01f));
    CHECK(!outline_patcher::is_valid_z_offset_scale(-1.0f));
    CHECK(!outline_patcher::is_valid_z_offset_scale(std::numeric_limits<float>::quiet_NaN()));
    CHECK(!outline_patcher::is_valid_z_offset_scale(std::numeric_limits<float>::infinity()));

    CHECK(!outline_patcher::is_z_offset_scale_active(1.0f));
    CHECK(!outline_patcher::is_z_offset_scale_active(1.000001f));
    CHECK(!outline_patcher::is_z_offset_scale_active(0.2f));
    CHECK(!outline_patcher::is_z_offset_scale_active(8.5f));
    CHECK(outline_patcher::is_z_offset_scale_active(0.25f));
    CHECK(outline_patcher::is_z_offset_scale_active(3.0f));
    CHECK(outline_patcher::is_z_offset_scale_active(8.0f));

    CHECK(!outline_patcher::is_any_scale_active(1.0f, 1.0f));
    CHECK(outline_patcher::is_any_scale_active(2.0f, 1.0f));
    CHECK(outline_patcher::is_any_scale_active(1.0f, 3.0f));
    CHECK(outline_patcher::is_any_scale_active(2.0f, 3.0f));
    CHECK(!outline_patcher::is_any_scale_active(0.1f, 9.0f));
}

inline bool approx_eq(float a, float b, float eps = 1e-4f)
{
    return std::fabs(a - b) <= eps;
}

void test_auto_resolution_helpers()
{
    // resolve_auto_width_scale: 0 / 720 / 1080 / 1200 / 1440 / 1600 / 2160 / 2880 / 8640
    CHECK(approx_eq(outline_patcher::resolve_auto_width_scale(0u), 1.0f));
    CHECK(approx_eq(outline_patcher::resolve_auto_width_scale(720u), 1.0f));
    CHECK(approx_eq(outline_patcher::resolve_auto_width_scale(1080u), 1.0f));
    CHECK(approx_eq(outline_patcher::resolve_auto_width_scale(1200u), 1200.0f / 1080.0f));
    CHECK(approx_eq(outline_patcher::resolve_auto_width_scale(1440u), 1440.0f / 1080.0f));
    CHECK(approx_eq(outline_patcher::resolve_auto_width_scale(1600u), 1600.0f / 1080.0f));
    CHECK(approx_eq(outline_patcher::resolve_auto_width_scale(2160u), 2.0f));
    CHECK(approx_eq(outline_patcher::resolve_auto_width_scale(2880u), 2880.0f / 1080.0f));
    CHECK(approx_eq(outline_patcher::resolve_auto_width_scale(8640u), 4.0f));

    // resolve_auto_z_offset_scale: 0.5 / 1.0 / 1.333 / 1.6 / 2.0 / 4.0 / NaN
    CHECK(approx_eq(outline_patcher::resolve_auto_z_offset_scale(0.5f), 1.0f));
    CHECK(approx_eq(outline_patcher::resolve_auto_z_offset_scale(1.0f), 1.0f));
    CHECK(approx_eq(outline_patcher::resolve_auto_z_offset_scale(1.333f), 1.666f));
    CHECK(approx_eq(outline_patcher::resolve_auto_z_offset_scale(1.6f), 2.2f));
    CHECK(approx_eq(outline_patcher::resolve_auto_z_offset_scale(2.0f), 3.0f));
    CHECK(approx_eq(outline_patcher::resolve_auto_z_offset_scale(4.0f), 7.0f));
    CHECK(approx_eq(outline_patcher::resolve_auto_z_offset_scale(std::numeric_limits<float>::quiet_NaN()), 1.0f));

    // resolve_effective_scales 全组合
    {
        const auto s_1080 = outline_patcher::resolve_effective_scales(true, 1.0f, true, 1.0f, 1080u);
        CHECK(approx_eq(s_1080.width_scale, 1.0f));
        CHECK(approx_eq(s_1080.z_offset_scale, 1.0f));

        const auto s_4k = outline_patcher::resolve_effective_scales(true, 1.0f, true, 1.0f, 2160u);
        CHECK(approx_eq(s_4k.width_scale, 2.0f));
        CHECK(approx_eq(s_4k.z_offset_scale, 3.0f));

        const auto s_auto_w_manual_z = outline_patcher::resolve_effective_scales(true, 1.0f, false, 4.5f, 2160u);
        CHECK(approx_eq(s_auto_w_manual_z.width_scale, 2.0f));
        CHECK(approx_eq(s_auto_w_manual_z.z_offset_scale, 4.5f));

        const auto s_manual_w_auto_z = outline_patcher::resolve_effective_scales(false, 1.6f, true, 1.0f, 2160u);
        CHECK(approx_eq(s_manual_w_auto_z.width_scale, 1.6f));
        CHECK(approx_eq(s_manual_w_auto_z.z_offset_scale, 2.2f));

        const auto s_manual_both = outline_patcher::resolve_effective_scales(false, 1.5f, false, 2.5f, 1080u);
        CHECK(approx_eq(s_manual_both.width_scale, 1.5f));
        CHECK(approx_eq(s_manual_both.z_offset_scale, 2.5f));
    }

    // should_install_vs_hook 全组合
    CHECK(!outline_patcher::should_install_vs_hook(false, 1.0f, true, 1.0f));
    CHECK(!outline_patcher::should_install_vs_hook(false, 1.0f, false, 1.0f));
    CHECK(outline_patcher::should_install_vs_hook(true, 1.0f, true, 1.0f));
    CHECK(outline_patcher::should_install_vs_hook(true, 1.0f, false, 1.0f));
    CHECK(outline_patcher::should_install_vs_hook(false, 1.6f, true, 1.0f));
    CHECK(outline_patcher::should_install_vs_hook(false, 0.5f, true, 1.0f));
    CHECK(outline_patcher::should_install_vs_hook(false, 1.0f, false, 3.0f));
}

void test_beyond_ugc_mad_and_width_constant()
{
    auto build_ugc_vs = [&](bool with_mov, bool with_width, std::size_t *out_mov_off,
        std::size_t *out_w_off, std::size_t *out_mad_src1_off, std::size_t *out_mad_src2_off)
    {
        std::vector<std::uint32_t> words;
        words.push_back(0x00010050u); // vs_5_0
        words.push_back(0u);

        if (with_mov)
        {
            words.push_back((5u << 24u) | 0x36u);
            words.push_back(0x00100042u); // r0.z
            words.push_back(0u);
            words.push_back(0x00004001u);
            if (out_mov_off != nullptr)
                *out_mov_off = 36u + 8u + words.size() * 4u;
            words.push_back(0x3c23d70au); // 0.01f
        }

        if (with_width)
        {
            // mul r1.x, r0.x, l(0.012427505f)
            words.push_back((7u << 24u) | 0x38u);
            words.push_back(0x00100012u);
            words.push_back(1u);
            words.push_back(0x00100002u);
            words.push_back(0u);
            words.push_back(0x00004001u);
            if (out_w_off != nullptr)
                *out_w_off = 36u + 8u + words.size() * 4u;
            words.push_back(0x3c4b9cbcu); // 0.012427505f
        }

        // mad r2.xyzw, r0.xyzw, l(0.005f, 0.005f, 0.0f, 0.005f), l(0.005f)
        words.push_back((12u << 24u) | 0x32u);
        words.push_back(0x001000f2u); // r2.xyzw
        words.push_back(2u);
        words.push_back(0x00100e42u); // r0.xyzw
        words.push_back(0u);
        words.push_back(0x00004002u); // IMMEDIATE32 4-comp
        if (out_mad_src1_off != nullptr)
            *out_mad_src1_off = 36u + 8u + words.size() * 4u;
        words.push_back(0x3ba3d70au); // 0.005f
        words.push_back(0x3ba3d70au); // 0.005f
        words.push_back(0x00000000u); // 0.0f
        words.push_back(0x3ba3d70au); // 0.005f
        words.push_back(0x00004001u); // src2: IMMEDIATE32 1-comp
        if (out_mad_src2_off != nullptr)
            *out_mad_src2_off = 36u + 8u + words.size() * 4u;
        words.push_back(0x3ba3d70au); // 0.005f (src2 加数，绝不应修改)

        words.push_back((1u << 24u) | 0x3eu); // ret
        words[1] = static_cast<std::uint32_t>(words.size());

        const std::uint32_t chunk_size = static_cast<std::uint32_t>(words.size() * 4u);
        const std::uint32_t total_size = 36u + 8u + chunk_size;
        std::vector<std::uint8_t> dxbc;
        dxbc.reserve(total_size);
        dxbc.push_back('D'); dxbc.push_back('X'); dxbc.push_back('B'); dxbc.push_back('C');
        for (int i = 0; i < 16; ++i) dxbc.push_back(0u);
        push_u32_le(dxbc, 1u);
        push_u32_le(dxbc, total_size);
        push_u32_le(dxbc, 1u);
        push_u32_le(dxbc, 36u);
        dxbc.push_back('S'); dxbc.push_back('H'); dxbc.push_back('E'); dxbc.push_back('X');
        push_u32_le(dxbc, chunk_size);
        for (const std::uint32_t w : words) push_u32_le(dxbc, w);
        outline_patcher::compute_dxbc_checksum(dxbc.data(), dxbc.size(), dxbc.data() + 4u);
        return dxbc;
    };

    std::size_t mov_off = 0, w_off = 0, mad1_off = 0, mad2_off = 0;
    const auto orig = build_ugc_vs(true, true, &mov_off, &w_off, &mad1_off, &mad2_off);
    std::vector<std::uint8_t> patched;
    const auto res = outline_patcher::try_patch_vertex_shader(orig.data(), orig.size(), 2.0f, patched, 3.0f);

    CHECK(res.patched);
    CHECK(res.patched_constants == 1u);
    CHECK(res.patched_z_constants == 3u);
    CHECK(read_u32_le(patched.data() + mov_off) == 0x3c23d70au);
    CHECK(read_u32_le(patched.data() + w_off) == float_bits(0.012427505f * 2.0f));
    CHECK(read_u32_le(patched.data() + mad1_off + 0u) == float_bits(0.005f * 3.0f));
    CHECK(read_u32_le(patched.data() + mad1_off + 4u) == float_bits(0.005f * 3.0f));
    CHECK(read_u32_le(patched.data() + mad1_off + 8u) == 0x00000000u);
    CHECK(read_u32_le(patched.data() + mad1_off + 12u) == float_bits(0.005f * 3.0f));
    CHECK(read_u32_le(patched.data() + mad2_off) == 0x3ba3d70au);

    // 负例：缺 mov 0.01f 或缺宽度常量时不误伤
    const auto no_mov = build_ugc_vs(false, true, nullptr, nullptr, nullptr, nullptr);
    CHECK(!outline_patcher::try_patch_vertex_shader(no_mov.data(), no_mov.size(), 2.0f, patched, 3.0f).patched);
    const auto no_width = build_ugc_vs(true, false, nullptr, nullptr, nullptr, nullptr);
    CHECK(!outline_patcher::try_patch_vertex_shader(no_width.data(), no_width.size(), 2.0f, patched, 3.0f).patched);
}

void test_dxbc_checksum_boundaries()
{
    std::uint8_t hash_null[16] {};
    std::memset(hash_null, 0xaa, sizeof(hash_null));
    outline_patcher::compute_dxbc_checksum(nullptr, 64u, hash_null);
    for (std::uint8_t b : hash_null)
        CHECK(b == 0u);

    std::uint8_t small_buf[19] {};
    std::memset(hash_null, 0xaa, sizeof(hash_null));
    outline_patcher::compute_dxbc_checksum(small_buf, sizeof(small_buf), hash_null);
    for (std::uint8_t b : hash_null)
        CHECK(b == 0u);

    // 覆盖 rem < 56（0, 1, 55）与 rem >= 56（56, 57, 63）两种 MD5 填充路径
    const std::size_t rems[] = { 0u, 1u, 55u, 56u, 57u, 63u };
    for (const std::size_t rem : rems)
    {
        std::vector<std::uint8_t> buf(20u + 64u + rem, 0u);
        for (std::size_t i = 20u; i < buf.size(); ++i)
            buf[i] = static_cast<std::uint8_t>((i * 131u) & 0xffu);

        std::uint8_t h1[16] {};
        std::uint8_t h2[16] {};
        outline_patcher::compute_dxbc_checksum(buf.data(), buf.size(), h1);
        outline_patcher::compute_dxbc_checksum(buf.data(), buf.size(), h2);
        CHECK(std::memcmp(h1, h2, 16u) == 0);

        bool any_nonzero = false;
        for (std::uint8_t b : h1)
            any_nonzero = any_nonzero || (b != 0u);
        CHECK(any_nonzero);
    }
}

void test_synthetic_shader_patch()
{
    std::size_t imm_byte_off = 0u;
    std::size_t mov_imm_off = 0u;
    std::size_t z4_imm_off = 0u;
    std::size_t z1_imm_off = 0u;
    const std::vector<std::uint8_t> orig = build_synthetic_dxbc(
        1u, true, true, true, &imm_byte_off, true, &mov_imm_off, &z4_imm_off, &z1_imm_off);
    std::vector<std::uint8_t> patched;

    const float scale = 1.6f;
    const float z_scale = 3.0f;
    const outline_patcher::PatchResult res =
        outline_patcher::try_patch_vertex_shader(orig.data(), orig.size(), scale, patched, z_scale);

    CHECK(res.patched);
    CHECK(res.patched_constants == 3u);
    CHECK(res.patched_z_constants == 4u);
    CHECK(patched.size() == orig.size());

    const std::uint32_t expected_0 = float_bits(0.414250195f * scale);
    const std::uint32_t expected_1 = float_bits(41.425018311f * scale);
    const std::uint32_t expected_2 = float_bits(1.242750525f * scale);
    const std::uint32_t untouched_3 = float_bits(1.0f);
    const std::uint32_t expected_z = float_bits(0.01f * z_scale);

    CHECK(read_u32_le(patched.data() + imm_byte_off + 0u) == expected_0);
    CHECK(read_u32_le(patched.data() + imm_byte_off + 4u) == expected_1);
    CHECK(read_u32_le(patched.data() + imm_byte_off + 8u) == expected_2);
    CHECK(read_u32_le(patched.data() + imm_byte_off + 12u) == untouched_3);

    // 验证 MOV 中的 0.01f 绝不被修改，MUL 中的 0.0f 绝不被修改，且 4 个 0.01f 全部按 z_scale 缩放
    CHECK(read_u32_le(patched.data() + mov_imm_off) == 0x3c23d70au);
    CHECK(read_u32_le(patched.data() + z4_imm_off + 0u) == expected_z);
    CHECK(read_u32_le(patched.data() + z4_imm_off + 4u) == expected_z);
    CHECK(read_u32_le(patched.data() + z4_imm_off + 8u) == expected_z);
    CHECK(read_u32_le(patched.data() + z4_imm_off + 12u) == 0x00000000u);
    CHECK(read_u32_le(patched.data() + z1_imm_off) == expected_z);

    std::uint8_t recomputed[16] {};
    outline_patcher::compute_dxbc_checksum(patched.data(), patched.size(), recomputed);
    CHECK(std::memcmp(patched.data() + 4u, recomputed, 16u) == 0);

    // 仅开启 FbOutlineZOffsetScale=3.0f（FbOutlineWidthScale=1.0f）
    std::vector<std::uint8_t> z_only_patched;
    const auto z_only_res =
        outline_patcher::try_patch_vertex_shader(orig.data(), orig.size(), 1.0f, z_only_patched, z_scale);
    CHECK(z_only_res.patched);
    CHECK(z_only_res.patched_constants == 0u);
    CHECK(z_only_res.patched_z_constants == 4u);
    CHECK(read_u32_le(z_only_patched.data() + imm_byte_off + 0u) == 0x3ed4189au);
    CHECK(read_u32_le(z_only_patched.data() + mov_imm_off) == 0x3c23d70au);
    CHECK(read_u32_le(z_only_patched.data() + z1_imm_off) == expected_z);
}

void test_negative_cases()
{
    std::vector<std::uint8_t> patched;

    // 1. 缺少 mov r*.z, l(0.01f)
    {
        const auto dxbc = build_synthetic_dxbc(1u, false, true, true);
        const auto res = outline_patcher::try_patch_vertex_shader(dxbc.data(), dxbc.size(), 1.6f, patched);
        CHECK(!res.patched);
        CHECK(res.patched_constants == 0u);
    }

    // 2. 非 VS（Pixel Shader program_type = 0）
    {
        const auto dxbc = build_synthetic_dxbc(0u, true, true, true);
        const auto res = outline_patcher::try_patch_vertex_shader(dxbc.data(), dxbc.size(), 1.6f, patched);
        CHECK(!res.patched);
    }

    // 3. scale == 1.0f 或越界（含 z_offset_scale 越界）
    {
        const auto dxbc = build_synthetic_dxbc(1u, true, true, true, nullptr, true);
        CHECK(!outline_patcher::try_patch_vertex_shader(dxbc.data(), dxbc.size(), 1.0f, patched, 1.0f).patched);
        CHECK(!outline_patcher::try_patch_vertex_shader(dxbc.data(), dxbc.size(), 0.2f, patched, 1.0f).patched);
        CHECK(!outline_patcher::try_patch_vertex_shader(dxbc.data(), dxbc.size(), 4.5f, patched, 1.0f).patched);
        CHECK(!outline_patcher::try_patch_vertex_shader(dxbc.data(), dxbc.size(), 2.0f, patched, 0.2f).patched);
        CHECK(!outline_patcher::try_patch_vertex_shader(dxbc.data(), dxbc.size(), 2.0f, patched, 8.1f).patched);
        CHECK(!outline_patcher::try_patch_vertex_shader(
            dxbc.data(), dxbc.size(), std::numeric_limits<float>::quiet_NaN(), patched, 1.0f).patched);
        CHECK(!outline_patcher::try_patch_vertex_shader(
            dxbc.data(), dxbc.size(), 2.0f, patched, std::numeric_limits<float>::quiet_NaN()).patched);
    }

    // 3b. 非描边 VS 含 mul l(0.01f) 与 mov r0.z, l(0.01f) 但无宽度常量 -> 严守双重指纹拒绝修补
    {
        const auto dxbc = build_synthetic_dxbc(1u, true, true, false, nullptr, true);
        CHECK(!outline_patcher::try_patch_vertex_shader(dxbc.data(), dxbc.size(), 2.0f, patched, 3.0f).patched);
    }

    // 4. 畸形字节码（截断、chunk 越界、指令长度 0、CUSTOMDATA 长度 < 2）
    {
        const auto valid = build_synthetic_dxbc(1u, true, true, true);
        CHECK(!outline_patcher::try_patch_vertex_shader(nullptr, valid.size(), 1.6f, patched).patched);
        CHECK(!outline_patcher::try_patch_vertex_shader(valid.data(), 16u, 1.6f, patched).patched);
        CHECK(!outline_patcher::try_patch_vertex_shader(valid.data(), valid.size() - 4u, 1.6f, patched).patched);

        auto bad_chunk = valid;
        write_u32_le(bad_chunk.data() + 32u, 0x7fffffffu);
        CHECK(!outline_patcher::try_patch_vertex_shader(bad_chunk.data(), bad_chunk.size(), 1.6f, patched).patched);

        auto bad_customdata = valid;
        // words_base = 36 + 8 = 44; customdata len 在 words[3] = 44 + 12 = 56
        write_u32_le(bad_customdata.data() + 56u, 1u);
        CHECK(!outline_patcher::try_patch_vertex_shader(
            bad_customdata.data(), bad_customdata.size(), 1.6f, patched).patched);

        auto bad_zero_inst = valid;
        // ret 指令在末尾 4 字节，置为 0（len == 0）
        write_u32_le(bad_zero_inst.data() + bad_zero_inst.size() - 4u, 0x0000003eu);
        CHECK(!outline_patcher::try_patch_vertex_shader(
            bad_zero_inst.data(), bad_zero_inst.size(), 1.6f, patched).patched);
    }
}

int run_corpus_test(const std::filesystem::path &dir)
{
    if (!std::filesystem::exists(dir) || !std::filesystem::is_directory(dir))
    {
        std::fprintf(stderr, "[FAIL] corpus dir not found: %s\n", dir.string().c_str());
        return 1;
    }

    std::vector<std::filesystem::path> files;
    for (const auto &entry : std::filesystem::directory_iterator(dir))
    {
        if (entry.is_regular_file() && entry.path().extension() == ".cso")
            files.push_back(entry.path());
    }
    std::sort(files.begin(), files.end());

    HMODULE d3d11_mod = LoadLibraryW(L"d3d11.dll");
    CHECK(d3d11_mod != nullptr);

    using pfn_create_device_t = HRESULT(WINAPI *)(
        IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
        const D3D_FEATURE_LEVEL *, UINT, UINT,
        ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
    auto create_device = d3d11_mod != nullptr
        ? reinterpret_cast<pfn_create_device_t>(GetProcAddress(d3d11_mod, "D3D11CreateDevice"))
        : nullptr;
    CHECK(create_device != nullptr);

    ID3D11Device *warp_device = nullptr;
    if (create_device != nullptr)
    {
        const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        const HRESULT hr = create_device(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0u, &fl, 1u, D3D11_SDK_VERSION,
            &warp_device, nullptr, nullptr);
        CHECK(SUCCEEDED(hr) && warp_device != nullptr);
    }

    std::size_t total = 0;
    std::size_t md5_ok = 0;
    std::size_t patched_vs = 0;
    std::size_t width_sites = 0;
    std::size_t z_patched_vs = 0;
    std::size_t z_sites = 0;
    std::size_t warp_ok = 0;

    for (const auto &path : files)
    {
        std::ifstream ifs(path, std::ios::binary | std::ios::ate);
        if (!ifs)
            continue;
        const auto end_pos = ifs.tellg();
        if (end_pos <= 0)
            continue;
        std::vector<std::uint8_t> data(static_cast<std::size_t>(end_pos));
        ifs.seekg(0);
        if (!ifs.read(reinterpret_cast<char *>(data.data()), static_cast<std::streamsize>(data.size())))
            continue;

        ++total;
        if (data.size() >= 32u)
        {
            std::uint8_t hash[16] {};
            outline_patcher::compute_dxbc_checksum(data.data(), data.size(), hash);
            if (std::memcmp(data.data() + 4u, hash, 16u) == 0)
                ++md5_ok;
        }

        std::vector<std::uint8_t> patched;
        const auto res = outline_patcher::try_patch_vertex_shader(data.data(), data.size(), 2.0f, patched, 3.0f);
        if (res.patched)
        {
            ++patched_vs;
            width_sites += res.patched_constants;
            if (res.patched_z_constants > 0u)
            {
                ++z_patched_vs;
                z_sites += res.patched_z_constants;
            }

            if (warp_device != nullptr)
            {
                ID3D11VertexShader *vs = nullptr;
                const HRESULT hr = warp_device->CreateVertexShader(patched.data(), patched.size(), nullptr, &vs);
                if (SUCCEEDED(hr) && vs != nullptr)
                {
                    ++warp_ok;
                    vs->Release();
                }
                else
                {
                    std::fprintf(stderr, "[FAIL] WARP CreateVertexShader failed for %s hr=0x%08lx\n",
                        path.filename().string().c_str(), static_cast<unsigned long>(hr));
                    ++g_failures;
                }
            }
        }
    }

    if (warp_device != nullptr)
        warp_device->Release();
    if (d3d11_mod != nullptr)
        FreeLibrary(d3d11_mod);

    CHECK(total == 565u);
    CHECK(md5_ok == total);
    CHECK(patched_vs == 71u);
    CHECK(warp_ok == patched_vs);

    std::printf("corpus: total=%zu md5_ok=%zu patched_vs=%zu width_sites=%zu z_patched_vs=%zu z_sites=%zu warp_ok=%zu\n",
        total, md5_ok, patched_vs, width_sites, z_patched_vs, z_sites, warp_ok);

    return g_failures == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char **argv)
{
    if (argc == 3 && std::strcmp(argv[1], "--corpus") == 0)
        return run_corpus_test(std::filesystem::path(argv[2]));

    test_scale_validation();
    test_auto_resolution_helpers();
    test_beyond_ugc_mad_and_width_constant();
    test_dxbc_checksum_boundaries();
    test_synthetic_shader_patch();
    test_negative_cases();

    if (g_failures != 0)
    {
        std::fprintf(stderr, "OutlineWidthPatcherTest FAILED (%d failures)\n", g_failures);
        return 1;
    }

    std::printf("OutlineWidthPatcherTest PASSED\n");
    return 0;
}
