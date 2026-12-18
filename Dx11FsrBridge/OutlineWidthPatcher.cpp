#include "OutlineWidthPatcher.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace outline_patcher
{

namespace
{

constexpr std::uint32_t k_sm5_opcode_mad = 0x32u;
constexpr std::uint32_t k_sm5_opcode_customdata = 0x35u;
constexpr std::uint32_t k_sm5_opcode_mov = 0x36u;
constexpr std::uint32_t k_sm5_opcode_mul = 0x38u;

constexpr std::uint32_t k_sm5_operand_temp = 0u;
constexpr std::uint32_t k_sm5_operand_immediate32 = 4u;
constexpr std::uint32_t k_sm5_operand_immediate64 = 5u;

// 2026-12-18（原神 7.3.0 实机 496 个 VS + 千星奇遇 69 个 VS 语料实证）：
// 描边 VS 均包含 `mov r*.z, l(0.01f)` 及 `mul` 中的下列四个外扩立即数之一，非描边 VS 零误报。
constexpr std::uint32_t k_bits_0_01 = 0x3c23d70au;      // 0.01f
constexpr std::uint32_t k_bits_0_005 = 0x3ba3d70au;     // 0.005f (千星奇遇 MAD Z 偏移常量)
constexpr std::uint32_t k_bits_0_41425 = 0x3ed4189au;   // 0.414250195f
constexpr std::uint32_t k_bits_41_425 = 0x4225b338u;    // 41.425018311f
constexpr std::uint32_t k_bits_1_24275 = 0x3f9f1273u;   // 1.242750525f
constexpr std::uint32_t k_bits_0_0124275 = 0x3c4b9cbcu; // 0.012427505f (千星奇遇描边宽度常量)

constexpr std::uint32_t k_max_operand_depth = 4u;

inline std::uint32_t read_u32_le(const std::uint8_t *p) noexcept
{
    return static_cast<std::uint32_t>(p[0])
        | (static_cast<std::uint32_t>(p[1]) << 8)
        | (static_cast<std::uint32_t>(p[2]) << 16)
        | (static_cast<std::uint32_t>(p[3]) << 24);
}

inline void write_u32_le(std::uint8_t *p, std::uint32_t v) noexcept
{
    p[0] = static_cast<std::uint8_t>(v & 0xffu);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
    p[2] = static_cast<std::uint8_t>((v >> 16) & 0xffu);
    p[3] = static_cast<std::uint8_t>((v >> 24) & 0xffu);
}

inline std::uint32_t rotl32(std::uint32_t x, std::uint32_t n) noexcept
{
    return (x << n) | (x >> (32u - n));
}

void md5_compress(std::uint32_t state[4], const std::uint8_t block[64]) noexcept
{
    static constexpr std::uint32_t k_shifts[64] = {
        7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
        5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
        4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
        6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21
    };

    static constexpr std::uint32_t k_table[64] = {
        0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu,
        0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
        0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
        0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
        0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
        0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
        0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
        0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
        0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
        0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
        0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u,
        0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
        0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u,
        0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
        0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
        0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u
    };

    std::uint32_t m[16] {};
    for (std::size_t i = 0; i < 16; ++i)
    {
        m[i] = read_u32_le(block + i * 4);
    }

    std::uint32_t a = state[0];
    std::uint32_t b = state[1];
    std::uint32_t c = state[2];
    std::uint32_t d = state[3];

    for (std::uint32_t i = 0; i < 64; ++i)
    {
        std::uint32_t f = 0;
        std::uint32_t g = 0;
        if (i < 16)
        {
            f = (b & c) | ((~b) & d);
            g = i;
        }
        else if (i < 32)
        {
            f = (d & b) | ((~d) & c);
            g = (5u * i + 1u) & 15u;
        }
        else if (i < 48)
        {
            f = b ^ c ^ d;
            g = (3u * i + 5u) & 15u;
        }
        else
        {
            f = c ^ (b | (~d));
            g = (7u * i) & 15u;
        }

        const std::uint32_t temp = d;
        d = c;
        c = b;
        b = b + rotl32(a + f + k_table[i] + m[g], k_shifts[i]);
        a = temp;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

inline bool is_outline_width_constant(std::uint32_t bits) noexcept
{
    return bits == k_bits_0_41425
        || bits == k_bits_41_425
        || bits == k_bits_1_24275
        || bits == k_bits_0_0124275;
}

// 跳过一个 SM5 操作数并做严格边界校验；若提供 out_width_offsets / out_z_offsets，
// 则分别收集 IMMEDIATE32 中的描边宽度常量与指定 Z 偏移常量（target_z_bits）绝对字节偏移。
bool skip_operand(
    const std::uint8_t *bytes,
    std::size_t words_base,
    std::size_t end_word,
    std::size_t &cur,
    std::uint32_t depth,
    std::vector<std::size_t> *out_width_offsets,
    std::vector<std::size_t> *out_z_offsets,
    std::uint32_t target_z_bits) noexcept
{
    if (cur >= end_word)
        return false;

    const std::uint32_t tok = read_u32_le(bytes + words_base + cur * 4);
    ++cur;

    bool extended = (tok & 0x80000000u) != 0u;
    while (extended)
    {
        if (cur >= end_word)
            return false;
        const std::uint32_t ext_tok = read_u32_le(bytes + words_base + cur * 4);
        ++cur;
        extended = (ext_tok & 0x80000000u) != 0u;
    }

    const std::uint32_t num_comp = tok & 0x3u;
    const std::uint32_t op_type = (tok >> 12) & 0xffu;
    const std::uint32_t index_dim = (tok >> 20) & 0x3u;

    if (op_type == k_sm5_operand_immediate32)
    {
        const std::size_t imm_count = (num_comp == 1u) ? 1u : (num_comp == 2u ? 4u : 0u);
        if (imm_count == 0u || imm_count > end_word - cur)
            return false;

        if (out_width_offsets != nullptr || (out_z_offsets != nullptr && target_z_bits != 0u))
        {
            for (std::size_t k = 0; k < imm_count; ++k)
            {
                const std::size_t byte_off = words_base + (cur + k) * 4;
                const std::uint32_t bits = read_u32_le(bytes + byte_off);
                if (out_width_offsets != nullptr && is_outline_width_constant(bits))
                    out_width_offsets->push_back(byte_off);
                if (out_z_offsets != nullptr && target_z_bits != 0u && bits == target_z_bits)
                    out_z_offsets->push_back(byte_off);
            }
        }
        cur += imm_count;
    }
    else if (op_type == k_sm5_operand_immediate64)
    {
        const std::size_t imm_count = (num_comp == 1u) ? 2u : (num_comp == 2u ? 4u : 0u);
        if (imm_count == 0u || imm_count > end_word - cur)
            return false;
        cur += imm_count;
    }

    for (std::uint32_t d = 0; d < index_dim; ++d)
    {
        const std::uint32_t rep = (tok >> (22u + d * 2u)) & 0x3u;
        if (rep == 0u)
        {
            if (cur >= end_word)
                return false;
            ++cur;
        }
        else if (rep == 1u)
        {
            if (2u > end_word - cur)
                return false;
            cur += 2u;
        }
        else if (rep == 2u)
        {
            if (depth >= k_max_operand_depth)
                return false;
            if (!skip_operand(bytes, words_base, end_word, cur, depth + 1u, nullptr, nullptr, 0u))
                return false;
        }
        else
        {
            if (cur >= end_word || depth >= k_max_operand_depth)
                return false;
            ++cur;
            if (!skip_operand(bytes, words_base, end_word, cur, depth + 1u, nullptr, nullptr, 0u))
                return false;
        }
    }

    return true;
}

} // namespace

bool is_valid_scale(float scale) noexcept
{
    return std::isfinite(scale) && scale >= k_min_scale && scale <= k_max_scale;
}

bool is_scale_active(float scale) noexcept
{
    return is_valid_scale(scale) && std::fabs(scale - 1.0f) > 1e-5f;
}

bool is_valid_z_offset_scale(float scale) noexcept
{
    return std::isfinite(scale) && scale >= k_min_z_offset_scale && scale <= k_max_z_offset_scale;
}

bool is_z_offset_scale_active(float scale) noexcept
{
    return is_valid_z_offset_scale(scale) && std::fabs(scale - 1.0f) > 1e-5f;
}

bool is_any_scale_active(float width_scale, float z_offset_scale) noexcept
{
    return is_scale_active(width_scale) || is_z_offset_scale_active(z_offset_scale);
}

float resolve_auto_width_scale(std::uint32_t display_height) noexcept
{
    if (display_height <= 1080u)
        return 1.0f;

    return std::clamp(static_cast<float>(display_height) / k_auto_ref_height, 1.0f, k_max_scale);
}

float resolve_auto_z_offset_scale(float effective_width_scale) noexcept
{
    if (!is_valid_scale(effective_width_scale) || effective_width_scale <= 1.0f)
        return 1.0f;

    return std::clamp(1.0f + 2.0f * (effective_width_scale - 1.0f), 1.0f, k_max_z_offset_scale);
}

ResolvedScales resolve_effective_scales(
    bool width_auto,
    float manual_width_scale,
    bool z_auto,
    float manual_z_scale,
    std::uint32_t display_height) noexcept
{
    const float w = width_auto
        ? resolve_auto_width_scale(display_height)
        : (is_valid_scale(manual_width_scale) ? manual_width_scale : 1.0f);
    const float z = z_auto
        ? resolve_auto_z_offset_scale(w)
        : (is_valid_z_offset_scale(manual_z_scale) ? manual_z_scale : 1.0f);
    return { w, z };
}

bool should_install_vs_hook(
    bool width_auto,
    float manual_width_scale,
    bool z_auto,
    float manual_z_scale) noexcept
{
    if (width_auto)
        return true;

    const float w = is_valid_scale(manual_width_scale) ? manual_width_scale : 1.0f;
    const float z = z_auto
        ? resolve_auto_z_offset_scale(w)
        : (is_valid_z_offset_scale(manual_z_scale) ? manual_z_scale : 1.0f);
    return is_any_scale_active(w, z);
}

void compute_dxbc_checksum(const std::uint8_t *dxbc, std::size_t size, std::uint8_t out_hash[16]) noexcept
{
    if (out_hash == nullptr)
        return;

    if (dxbc == nullptr || size < 20u)
    {
        std::memset(out_hash, 0, 16);
        return;
    }

    std::uint32_t state[4] = {
        0x67452301u,
        0xefcdab89u,
        0x98badcfeu,
        0x10325476u
    };

    const std::uint8_t *data = dxbc + 20u;
    const std::size_t n = size - 20u;

    std::size_t offset = 0;
    while (offset + 64u <= n)
    {
        md5_compress(state, data + offset);
        offset += 64u;
    }

    const std::size_t rem = n - offset;
    const std::uint32_t bit_len = static_cast<std::uint32_t>(n * 8u);
    const std::uint32_t word15 = static_cast<std::uint32_t>((n << 1u) | 1u);

    if (rem >= 56u)
    {
        std::uint8_t block1[64] {};
        std::memcpy(block1, data + offset, rem);
        block1[rem] = 0x80u;
        md5_compress(state, block1);

        std::uint8_t block2[64] {};
        write_u32_le(block2, bit_len);
        write_u32_le(block2 + 60u, word15);
        md5_compress(state, block2);
    }
    else
    {
        std::uint8_t block[64] {};
        write_u32_le(block, bit_len);
        if (rem > 0u)
            std::memcpy(block + 4u, data + offset, rem);
        block[4u + rem] = 0x80u;
        write_u32_le(block + 60u, word15);
        md5_compress(state, block);
    }

    for (std::size_t i = 0; i < 4; ++i)
    {
        write_u32_le(out_hash + i * 4, state[i]);
    }
}

PatchResult try_patch_vertex_shader(
    const void *bytecode,
    std::size_t bytecode_len,
    float scale,
    std::vector<std::uint8_t> &out_patched,
    float z_offset_scale) noexcept
{
    out_patched.clear();

    if (!is_valid_scale(scale)
        || !is_valid_z_offset_scale(z_offset_scale)
        || !is_any_scale_active(scale, z_offset_scale)
        || bytecode == nullptr
        || bytecode_len < 32u)
    {
        return {};
    }

    const auto *bytes = static_cast<const std::uint8_t *>(bytecode);
    if (bytes[0] != 'D' || bytes[1] != 'X' || bytes[2] != 'B' || bytes[3] != 'C')
        return {};

    const std::uint32_t total_size = read_u32_le(bytes + 24u);
    if (static_cast<std::size_t>(total_size) != bytecode_len)
        return {};

    const std::uint32_t chunk_count = read_u32_le(bytes + 28u);
    if (chunk_count > 64u || 32u + static_cast<std::size_t>(chunk_count) * 4u > bytecode_len)
        return {};

    bool found_shader_chunk = false;
    std::size_t words_base = 0;
    std::size_t word_count = 0;

    for (std::uint32_t c = 0; c < chunk_count; ++c)
    {
        const std::size_t chunk_off = read_u32_le(bytes + 32u + static_cast<std::size_t>(c) * 4u);
        if (chunk_off > bytecode_len || bytecode_len - chunk_off < 8u)
            return {};

        const std::uint32_t chunk_size = read_u32_le(bytes + chunk_off + 4u);
        if (static_cast<std::size_t>(chunk_size) > bytecode_len - chunk_off - 8u)
            return {};

        const std::uint8_t *tag = bytes + chunk_off;
        const bool is_shex = (tag[0] == 'S' && tag[1] == 'H' && tag[2] == 'E' && tag[3] == 'X');
        const bool is_shdr = (tag[0] == 'S' && tag[1] == 'H' && tag[2] == 'D' && tag[3] == 'R');
        if (!is_shex && !is_shdr)
            continue;

        if (chunk_size < 8u || (chunk_size & 3u) != 0u)
            return {};

        words_base = chunk_off + 8u;
        word_count = static_cast<std::size_t>(chunk_size) / 4u;
        const std::uint32_t version_tok = read_u32_le(bytes + words_base);
        const std::uint32_t declared_words = read_u32_le(bytes + words_base + 4u);
        // 仅修补 Vertex Shader（version_tok 高 16 位程序类型为 1）
        if ((version_tok >> 16u) != 1u || declared_words != word_count)
            return {};

        found_shader_chunk = true;
        break;
    }

    if (!found_shader_chunk)
        return {};

    bool has_mov_001 = false;
    std::vector<std::size_t> width_offsets;
    std::vector<std::size_t> z_offsets;

    std::size_t i = 2u;
    while (i < word_count)
    {
        const std::uint32_t tok = read_u32_le(bytes + words_base + i * 4u);
        const std::uint32_t opcode = tok & 0x7ffu;

        if (opcode == k_sm5_opcode_customdata)
        {
            if (2u > word_count - i)
                return {};
            const std::uint32_t len = read_u32_le(bytes + words_base + (i + 1u) * 4u);
            if (len < 2u || static_cast<std::size_t>(len) > word_count - i)
                return {};
            i += static_cast<std::size_t>(len);
            continue;
        }

        const std::uint32_t len = (tok >> 24u) & 0x7fu;
        if (len == 0u || static_cast<std::size_t>(len) > word_count - i)
            return {};

        if (opcode == k_sm5_opcode_mov || opcode == k_sm5_opcode_mul || opcode == k_sm5_opcode_mad)
        {
            const std::size_t end_word = i + static_cast<std::size_t>(len);
            std::size_t cur = i + 1u;
            bool ext = (tok & 0x80000000u) != 0u;
            while (ext)
            {
                if (cur >= end_word)
                    return {};
                const std::uint32_t ext_tok = read_u32_le(bytes + words_base + cur * 4u);
                ++cur;
                ext = (ext_tok & 0x80000000u) != 0u;
            }

            if (opcode == k_sm5_opcode_mov)
            {
                if (cur >= end_word)
                    return {};
                const std::uint32_t dst_tok = read_u32_le(bytes + words_base + cur * 4u);
                if (!skip_operand(bytes, words_base, end_word, cur, 0u, nullptr, nullptr, 0u))
                    return {};

                if (cur >= end_word)
                    return {};
                const std::size_t src_pos = cur;
                const std::uint32_t src_tok = read_u32_le(bytes + words_base + cur * 4u);
                if (!skip_operand(bytes, words_base, end_word, cur, 0u, nullptr, nullptr, 0u))
                    return {};

                const std::uint32_t dst_type = (dst_tok >> 12u) & 0xffu;
                const std::uint32_t dst_mask = (dst_tok >> 4u) & 0xfu;
                const std::uint32_t src_type = (src_tok >> 12u) & 0xffu;
                const std::uint32_t src_num_comp = src_tok & 0x3u;
                const std::uint32_t src_index_dim = (src_tok >> 20u) & 0x3u;

                if (dst_type == k_sm5_operand_temp
                    && dst_mask == 0x4u
                    && src_type == k_sm5_operand_immediate32
                    && src_num_comp == 1u
                    && (src_tok & 0x80000000u) == 0u
                    && src_index_dim == 0u
                    && src_pos + 1u < cur
                    && read_u32_le(bytes + words_base + (src_pos + 1u) * 4u) == k_bits_0_01)
                {
                    has_mov_001 = true;
                }
            }
            else if (opcode == k_sm5_opcode_mul)
            {
                if (!skip_operand(bytes, words_base, end_word, cur, 0u, nullptr, nullptr, 0u))
                    return {};
                if (!skip_operand(bytes, words_base, end_word, cur, 0u, &width_offsets, &z_offsets, k_bits_0_01))
                    return {};
                if (!skip_operand(bytes, words_base, end_word, cur, 0u, &width_offsets, &z_offsets, k_bits_0_01))
                    return {};
            }
            else
            {
                // MAD(dst, src0, src1, src2)：仅扫描乘数 src0/src1 中的 0.005f，不扫描加数 src2。
                if (!skip_operand(bytes, words_base, end_word, cur, 0u, nullptr, nullptr, 0u))
                    return {};
                if (!skip_operand(bytes, words_base, end_word, cur, 0u, nullptr, &z_offsets, k_bits_0_005))
                    return {};
                if (!skip_operand(bytes, words_base, end_word, cur, 0u, nullptr, &z_offsets, k_bits_0_005))
                    return {};
                if (!skip_operand(bytes, words_base, end_word, cur, 0u, nullptr, nullptr, 0u))
                    return {};
            }
        }

        i += static_cast<std::size_t>(len);
    }

    // 严守双重指纹：必须同时满足 mov r*.z, l(0.01f) 与宽度外扩常量才认定为描边 VS；绝不修改 MOV 中的 0.01f。
    if (!has_mov_001 || width_offsets.empty())
        return {};

    const bool patch_width = is_scale_active(scale);
    const bool patch_z = is_z_offset_scale_active(z_offset_scale) && !z_offsets.empty();
    if (!patch_width && !patch_z)
        return {};

    out_patched.assign(bytes, bytes + bytecode_len);

    auto apply_scale_to_offsets = [&](const std::vector<std::size_t> &offsets, float factor) -> bool
    {
        for (const std::size_t off : offsets)
        {
            const std::uint32_t orig_bits = read_u32_le(out_patched.data() + off);
            float orig_val = 0.0f;
            std::memcpy(&orig_val, &orig_bits, sizeof(orig_val));

            const float scaled = orig_val * factor;
            if (!std::isfinite(scaled))
                return false;

            std::uint32_t scaled_bits = 0u;
            std::memcpy(&scaled_bits, &scaled, sizeof(scaled_bits));
            write_u32_le(out_patched.data() + off, scaled_bits);
        }
        return true;
    };

    std::size_t patched_width_count = 0;
    if (patch_width)
    {
        if (!apply_scale_to_offsets(width_offsets, scale))
        {
            out_patched.clear();
            return {};
        }
        patched_width_count = width_offsets.size();
    }

    std::size_t patched_z_count = 0;
    if (patch_z)
    {
        if (!apply_scale_to_offsets(z_offsets, z_offset_scale))
        {
            out_patched.clear();
            return {};
        }
        patched_z_count = z_offsets.size();
    }

    if (patched_width_count == 0u && patched_z_count == 0u)
    {
        out_patched.clear();
        return {};
    }

    compute_dxbc_checksum(out_patched.data(), out_patched.size(), out_patched.data() + 4u);
    return {true, patched_width_count, patched_z_count};
}

} // namespace outline_patcher
