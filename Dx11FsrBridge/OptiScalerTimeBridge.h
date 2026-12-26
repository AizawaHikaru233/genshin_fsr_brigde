#pragma once
// OptiScalerTimeBridge.h — 把 FfxBackend 的 D3D12 超分 GPU 耗时接入 OptiScaler 面板
//
// 【为什么需要这个模块】
//   原神是 D3D11 游戏，但 FfxBackend 自建 D3D12 设备/队列调用 ffx_api（FSR4）。
//   OptiScaler（v0.9.5-final 已反汇编证实）通过拦截 ffxCreateContext / ffxDispatch：
//     - 在 NVSDK_NGX_D3D12_Init 里初始化 UpscalerTimeDx12（2-slot Timestamp QueryHeap
//       + 16B Readback 缓冲）；
//     - 在每帧 NVSDK_NGX_D3D12_EvaluateFeature 里往我们的 D3D12 command list 写入
//       EndQuery(0)/EndQuery(1)/ResolveQueryData 并置 g_dx12UpscaleTrig = true。
//   但 OptiScaler 只在 D3D12 交换链（LocalPresent 中 cq != nullptr）或 FGHooks::FGPresent
//   中调用 UpscalerTimeDx12::ReadUpscalingTime(ID3D12CommandQueue*)；DX11 交换链下
//   LocalPresent 只读 UpscalerTimeDx11（空值），导致面板 "Upscaler Time" 恒为 0.00 ms。
//
//   因此桥在每帧 D3D12 派发完成后，主动调用一次 OptiScaler 的
//   UpscalerTimeDx12::ReadUpscalingTime(g_queue)，把 GPU 时间戳读入其 upscaleTimes 队列。
//
// 【跨版本定位策略】
//   不写死 RVA。按内存 PE 节表：
//     1. 在非可执行可读节中找唯一字符串 "UpscalerTimeDx12::ReadUpscalingTime"；
//     2. 在可执行节中找唯一 LEA RIP-relative 引用（48/4C 8D modrm=05 disp32）；
//     3. 通过 .pdata（IMAGE_DIRECTORY_ENTRY_EXCEPTION）查 RUNTIME_FUNCTION，
//        支持 UNW_FLAG_CHAININFO 追到根函数边界；
//     4. 校验根函数体同时包含 ID3D12Resource::Map(+0x40)、Unmap(+0x48)、
//        ID3D12CommandQueue::GetTimestampFrequency(+0x80) 三个虚表调用特征。
//
// 【同步策略】
//   ReadUpscalingTime 内部会 Map 一块 GPU 回读缓冲并读两个时间戳，必须等该帧
//   ResolveQueryData 已经在 GPU 上完成，否则读到旧/空数据。调用点使用
//   g_fence->GetCompletedValue() > g_optiscaler_time_read_fence 作非阻塞门控
//   （零 CPU 等待），且只在 submitted_fence != 0（此前确有新帧超分提交）时读取。
//
// 【安全边界】
//   - 找不到 OptiScaler / 解析失败 → 静默跳过（无 OptiScaler 时为一次 GetModuleHandleW）。
//   - 所有 Win32 / 第三方虚表 / 调用入口包装在 POD-only __try/__except 中，一旦异常
//     置粘滞关闭位，后续不再调用（fail-open，不影响超分主链）。

#include <Windows.h>
#include <d3d12.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ffx
{
namespace optiscaler_time
{

using ReadUpscalingTimeFn = void (*)(ID3D12CommandQueue *);
// 2026-12-26（OptiScaler v10.0.1-dev 7c163702 适配）：
// 新版将 UpscalerTimeDx12 重构为三参入口 (ID3D12CommandQueue*, ID3D11DeviceContext*, const std::optional<Stage>*)；
// 第三参数仅在 offset +0x30 字节非 0 时读取 optional 内容，传全 0 缓冲区即等价于 std::nullopt。
using ReadUpscalingTimeV10_1Fn = void (*)(ID3D12CommandQueue *, void *, const void *);

enum class AbiKind : std::uint8_t
{
    LegacySingleArg = 0,
    V10_1_ThreeArg = 1,
};

struct ResolveResult
{
    const std::uint8_t *func = nullptr;
    std::uint32_t begin_rva = 0;
    std::uint32_t end_rva = 0;
    AbiKind abi = AbiKind::LegacySingleArg;
    const char *reason = "unprobed";
};

inline std::uint16_t read_u16(const std::uint8_t *p)
{
    return static_cast<std::uint16_t>(p[0]) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8);
}

inline std::uint32_t read_u32(const std::uint8_t *p)
{
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

// 匹配 x64 虚表间接调用：call qword ptr [reg + byte_offset]（D3D12 COM 接口恒走这一形态）。
//   byte_offset <= 0x7F  : FF (0x50..0x57, modrm!=0x54) disp8，含可选 REX.B 前缀 0x41
//   byte_offset <= 0x7F  : FF (0x90..0x97, modrm!=0x94) disp32
//   byte_offset >  0x7F  : 仅 FF (0x90..0x97, modrm!=0x94) disp32
// 为什么排除 modrm 0x54/0x94：那是 rsp 的 SIB 寻址，不是虚表 call [reg+off]。
inline bool has_vtable_call_offset(const std::uint8_t *code, std::size_t len, std::uint32_t byte_offset)
{
    if (code == nullptr || len < 3)
        return false;
    for (std::size_t i = 0; i + 2 < len; ++i)
    {
        // ---- disp8 形态：FF 5x/41 FF 5x disp8 ----
        if (byte_offset <= 0x7Fu && i + 2 < len)
        {
            std::size_t op = i;
            if (code[op] == 0x41)
                ++op;
            if (op + 2 < len && code[op] == 0xFF)
            {
                const std::uint8_t modrm = code[op + 1];
                if (modrm >= 0x50 && modrm <= 0x57 && modrm != 0x54 &&
                    code[op + 2] == static_cast<std::uint8_t>(byte_offset))
                    return true;
            }
        }
        // ---- disp32 形态：FF 9x disp32 (or 41 FF 9x disp32) ----
        if (i + 5 < len)
        {
            std::size_t op = i;
            if (code[op] == 0x41)
                ++op;
            if (op + 5 < len && code[op] == 0xFF)
            {
                const std::uint8_t modrm = code[op + 1];
                if (modrm >= 0x90 && modrm <= 0x97 && modrm != 0x94 &&
                    read_u32(code + op + 2) == byte_offset)
                    return true;
            }
        }
    }
    return false;
}

// 校验候选函数确实是 UpscalerTimeDx12::ReadUpscalingTime：
//   - 大小合理（非空壳、非被合并的巨型生成函数）；
//   - 必须同时出现三个 D3D12 虚表调用偏移：
//       ID3D12Resource::Map (+0x40)、Unmap (+0x48)、
//       ID3D12CommandQueue::GetTimestampFrequency (+0x80)。
inline bool verify_read_upscaling_time_semantics(const std::uint8_t *code, std::size_t len)
{
    if (code == nullptr || len < 0x40 || len > 0x2000)
        return false;
    return has_vtable_call_offset(code, len, 0x40u) &&
           has_vtable_call_offset(code, len, 0x48u) &&
           has_vtable_call_offset(code, len, 0x80u);
}

// 在一个可执行节的字节范围内找唯一指向 target_rva 的 RIP-relative LEA。
// 形态：REX.W/REX.WR (48/4C) + 8D + modrm(mod=00, rm=101 ⇒ (modrm & 0xC7)==0x05) + disp32。
inline bool find_unique_lea_xref(const std::uint8_t *sec_data,
                                 std::uint32_t sec_va,
                                 std::size_t sec_len,
                                 std::uint32_t target_rva,
                                 std::uint32_t &out_xref_rva,
                                 std::uint32_t &out_hits)
{
    out_xref_rva = 0;
    out_hits = 0;
    if (sec_data == nullptr || sec_len < 7)
        return false;
    for (std::size_t i = 0; i + 7 <= sec_len; ++i)
    {
        const std::uint8_t b0 = sec_data[i];
        if ((b0 != 0x48u && b0 != 0x4Cu) || sec_data[i + 1] != 0x8Du ||
            (sec_data[i + 2] & 0xC7u) != 0x05u)
            continue;
        const std::int32_t disp = static_cast<std::int32_t>(read_u32(sec_data + i + 3));
        const std::uint32_t insn_rva = sec_va + static_cast<std::uint32_t>(i);
        const std::uint32_t next_rva = insn_rva + 7u;
        if (static_cast<std::uint32_t>(static_cast<std::int64_t>(next_rva) + disp) == target_rva)
        {
            ++out_hits;
            if (out_hits == 1)
                out_xref_rva = insn_rva;
        }
    }
    return out_hits == 1;
}

struct RuntimeFunctionEntry
{
    std::uint32_t begin_rva;
    std::uint32_t end_rva;
    std::uint32_t unwind_rva;
};

inline bool read_runtime_function(const std::uint8_t *image_base,
                                  std::size_t image_size,
                                  std::uint32_t table_rva,
                                  std::uint32_t index,
                                  RuntimeFunctionEntry &out)
{
    const std::uint64_t off = static_cast<std::uint64_t>(table_rva) +
                              static_cast<std::uint64_t>(index) * 12ull;
    if (off + 12ull > static_cast<std::uint64_t>(image_size))
        return false;
    const std::uint8_t *p = image_base + off;
    out.begin_rva = read_u32(p);
    out.end_rva = read_u32(p + 4);
    out.unwind_rva = read_u32(p + 8);
    return true;
}

// 在 .pdata（IMAGE_DIRECTORY_ENTRY_EXCEPTION）中定位包含 rva 的根函数边界。
// 支持 UNW_FLAG_CHAININFO（被拆分/局部化的函数把真实根边界挂在链式 RUNTIME_FUNCTION），
// 提取逻辑严格按 x64 UNWIND_INFO 布局：
//   byte 0: Version(3) | Flags(5)
//   byte 1: SizeOfProlog
//   byte 2: CountOfCodes
//   byte 3: FrameRegister(4) | FrameOffset(4)
//   [4 .. 4 + aligned(CountOfCodes) * 2]: unwind codes
//   +8: 若 ChainInfo，则紧跟 12 B RUNTIME_FUNCTION
inline bool lookup_root_function_bounds(const std::uint8_t *image_base,
                                        std::size_t image_size,
                                        std::uint32_t pdata_rva,
                                        std::uint32_t pdata_size,
                                        std::uint32_t rva,
                                        std::uint32_t &out_begin_rva,
                                        std::uint32_t &out_end_rva)
{
    out_begin_rva = 0;
    out_end_rva = 0;
    if (image_base == nullptr || pdata_size < 12 ||
        static_cast<std::uint64_t>(pdata_rva) + pdata_size > image_size)
        return false;
    const std::uint32_t count = pdata_size / 12u;
    std::uint32_t lo = 0;
    std::uint32_t hi = count;
    RuntimeFunctionEntry entry {};
    bool found = false;
    while (lo < hi)
    {
        const std::uint32_t mid = lo + (hi - lo) / 2u;
        RuntimeFunctionEntry cur {};
        if (!read_runtime_function(image_base, image_size, pdata_rva, mid, cur))
            return false;
        if (rva < cur.begin_rva)
            hi = mid;
        else if (rva >= cur.end_rva)
            lo = mid + 1u;
        else
        {
            entry = cur;
            found = true;
            break;
        }
    }
    if (!found)
        return false;
    // 追 ChainInfo 直到根函数（最多 8 跳，防畸形 PE 死循环）。
    for (int hop = 0; hop < 8; ++hop)
    {
        const std::uint32_t unwind_off = entry.unwind_rva & ~1u;
        if (static_cast<std::uint64_t>(unwind_off) + 4ull > image_size)
            break;
        const std::uint8_t flags = static_cast<std::uint8_t>(image_base[unwind_off] >> 3);
        if ((flags & 0x4u) == 0)
            break;
        const std::uint8_t count_of_codes = image_base[unwind_off + 2];
        const std::uint32_t aligned = (static_cast<std::uint32_t>(count_of_codes) + 1u) & ~1u;
        const std::uint64_t chain_off = static_cast<std::uint64_t>(unwind_off) + 4ull +
                                        static_cast<std::uint64_t>(aligned) * 2ull;
        if (chain_off + 12ull > image_size)
            break;
        const std::uint8_t *p = image_base + chain_off;
        entry.begin_rva = read_u32(p);
        entry.end_rva = read_u32(p + 4);
        entry.unwind_rva = read_u32(p + 8);
    }
    out_begin_rva = entry.begin_rva;
    out_end_rva = entry.end_rva;
    return out_end_rva > out_begin_rva && out_end_rva <= image_size;
}

inline constexpr const char *k_target_symbol = "UpscalerTimeDx12::ReadUpscalingTime";
inline constexpr const char *k_v10_1_local_present_anchor = "LocalPresent Original present result:";

inline bool contains_bytes(const std::uint8_t *buf, std::size_t len,
                           const std::uint8_t *pat, std::size_t pat_len)
{
    if (buf == nullptr || pat == nullptr || pat_len == 0 || len < pat_len)
        return false;
    for (std::size_t i = 0; i + pat_len <= len; ++i)
    {
        if (buf[i] == pat[0] && std::memcmp(buf + i, pat, pat_len) == 0)
            return true;
    }
    return false;
}

// 2026-12-26（OptiScaler v10.0.1-dev 7c163702 兜底定位）：
// 新版移除了 "UpscalerTimeDx12::ReadUpscalingTime" 字符串，改由 LocalPresent 直接调用
// 三参包装函数 (ID3D12CommandQueue*, ID3D11DeviceContext*, std::optional<Stage>*)：
//   1) 在只读节找唯一 "LocalPresent Original present result:"；
//   2) 在可执行节中找所有指向该字符串的 RIP-relative LEA 并经 .pdata 追到宿主函数；
//   3) 在宿主函数所有直接 CALL 目标中筛选：大小 0x50..0x180、含 [r8+30h]==0 判空与
//      xor r8d, r8d; call inner，且 inner 含 IFeature::ReadUpscalingTime(+0x28) 与
//      ReadUpscalingTimeBreakdown(+0x30) 虚表调用特征；仅唯一命中时采信。
inline ResolveResult resolve_v10_1_from_mapped_image(const std::uint8_t *image_base,
                                                     std::size_t image_size,
                                                     std::uint32_t size_of_image,
                                                     const std::uint8_t *sec_base,
                                                     std::uint16_t number_of_sections,
                                                     std::uint32_t exception_rva,
                                                     std::uint32_t exception_size)
{
    ResolveResult result {};
    result.reason = "str_not_found";
    if (exception_rva == 0 || exception_size < 12)
        return result;

    const std::size_t anchor_len = std::strlen(k_v10_1_local_present_anchor);
    std::uint32_t anchor_rva = 0;
    std::uint32_t anchor_hits = 0;
    for (std::uint16_t i = 0; i < number_of_sections; ++i)
    {
        const std::uint8_t *sh = sec_base + static_cast<std::size_t>(i) * 40u;
        const std::uint32_t sec_va = read_u32(sh + 12);
        const std::uint32_t raw_size = read_u32(sh + 16);
        const std::uint32_t virt_size = read_u32(sh + 8);
        const std::uint32_t characteristics = read_u32(sh + 36);
        const bool executable = (characteristics & 0x20000000u) != 0;
        const bool readable = (characteristics & 0x40000000u) != 0;
        if (executable || !readable)
            continue;
        std::uint32_t len = virt_size != 0 ? virt_size : raw_size;
        if (static_cast<std::uint64_t>(sec_va) + len > size_of_image)
            len = size_of_image - sec_va;
        if (len <= anchor_len)
            continue;
        const std::uint8_t *data = image_base + sec_va;
        for (std::size_t j = 0; j + anchor_len <= len; ++j)
        {
            if (data[j] != 'L')
                continue;
            if (std::memcmp(data + j, k_v10_1_local_present_anchor, anchor_len) != 0)
                continue;
            if (j != 0 && data[j - 1] != 0)
                continue;
            ++anchor_hits;
            if (anchor_hits == 1)
                anchor_rva = sec_va + static_cast<std::uint32_t>(j);
        }
    }
    if (anchor_hits != 1)
        return result;

    // 收集指向 anchor_rva 的所有宿主函数（去重，最多 16 个）。
    std::uint32_t host_begins[16] {};
    std::uint32_t host_ends[16] {};
    std::uint32_t host_count = 0;
    for (std::uint16_t i = 0; i < number_of_sections; ++i)
    {
        const std::uint8_t *sh = sec_base + static_cast<std::size_t>(i) * 40u;
        const std::uint32_t sec_va = read_u32(sh + 12);
        const std::uint32_t raw_size = read_u32(sh + 16);
        const std::uint32_t virt_size = read_u32(sh + 8);
        const std::uint32_t characteristics = read_u32(sh + 36);
        if ((characteristics & 0x20000000u) == 0)
            continue;
        std::uint32_t len = virt_size != 0 ? virt_size : raw_size;
        if (static_cast<std::uint64_t>(sec_va) + len > size_of_image)
            len = size_of_image - sec_va;
        const std::uint8_t *code = image_base + sec_va;
        for (std::size_t j = 0; j + 7 <= len; ++j)
        {
            const std::uint8_t b0 = code[j];
            if ((b0 != 0x48u && b0 != 0x4Cu) || code[j + 1] != 0x8Du ||
                (code[j + 2] & 0xC7u) != 0x05u)
                continue;
            const std::int32_t disp = static_cast<std::int32_t>(read_u32(code + j + 3));
            const std::uint32_t insn_rva = sec_va + static_cast<std::uint32_t>(j);
            const std::uint32_t next_rva = insn_rva + 7u;
            if (static_cast<std::uint32_t>(static_cast<std::int64_t>(next_rva) + disp) != anchor_rva)
                continue;
            std::uint32_t hb = 0;
            std::uint32_t he = 0;
            if (!lookup_root_function_bounds(image_base, image_size, exception_rva, exception_size,
                                             insn_rva, hb, he))
                continue;
            bool dup = false;
            for (std::uint32_t h = 0; h < host_count; ++h)
            {
                if (host_begins[h] == hb)
                {
                    dup = true;
                    break;
                }
            }
            if (!dup && host_count < 16u)
            {
                host_begins[host_count] = hb;
                host_ends[host_count] = he;
                ++host_count;
            }
        }
    }

    static constexpr std::uint8_t k_wrap_opt_check[5] = { 0x41, 0x80, 0x78, 0x30, 0x00 };
    static constexpr std::uint8_t k_wrap_inner_call[4] = { 0x45, 0x33, 0xC0, 0xE8 };
    static constexpr std::uint8_t k_inner_vtbl_28[3] = { 0xFF, 0x50, 0x28 };
    static constexpr std::uint8_t k_inner_vtbl_30[3] = { 0xFF, 0x50, 0x30 };

    std::uint32_t match_begin = 0;
    std::uint32_t match_end = 0;
    std::uint32_t match_count = 0;
    for (std::uint32_t h = 0; h < host_count; ++h)
    {
        const std::uint32_t hb = host_begins[h];
        const std::uint32_t he = host_ends[h];
        const std::size_t hlen = static_cast<std::size_t>(he - hb);
        const std::uint8_t *hcode = image_base + hb;
        for (std::size_t k = 0; k + 5 <= hlen; ++k)
        {
            if (hcode[k] != 0xE8u)
                continue;
            const std::int32_t cdisp = static_cast<std::int32_t>(read_u32(hcode + k + 1));
            const std::uint32_t dst = static_cast<std::uint32_t>(
                static_cast<std::int64_t>(hb + static_cast<std::uint32_t>(k) + 5u) + cdisp);
            if (dst == match_begin && match_count > 0)
                continue;
            std::uint32_t wb = 0;
            std::uint32_t we = 0;
            if (!lookup_root_function_bounds(image_base, image_size, exception_rva, exception_size,
                                             dst, wb, we) || wb != dst)
                continue;
            const std::size_t wlen = static_cast<std::size_t>(we - wb);
            if (wlen < 0x50 || wlen > 0x180)
                continue;
            const std::uint8_t *wcode = image_base + wb;
            if (!contains_bytes(wcode, wlen, k_wrap_opt_check, sizeof(k_wrap_opt_check)) ||
                !contains_bytes(wcode, wlen, k_wrap_inner_call, sizeof(k_wrap_inner_call)))
                continue;
            bool inner_ok = false;
            for (std::size_t j = 0; j + 8 <= wlen; ++j)
            {
                if (std::memcmp(wcode + j, k_wrap_inner_call, sizeof(k_wrap_inner_call)) != 0)
                    continue;
                const std::int32_t idisp = static_cast<std::int32_t>(read_u32(wcode + j + 4));
                const std::uint32_t inner = static_cast<std::uint32_t>(
                    static_cast<std::int64_t>(wb + static_cast<std::uint32_t>(j) + 8u) + idisp);
                std::uint32_t ib = 0;
                std::uint32_t ie = 0;
                if (!lookup_root_function_bounds(image_base, image_size, exception_rva, exception_size,
                                                 inner, ib, ie) || ib != inner)
                    continue;
                const std::size_t ilen = static_cast<std::size_t>(ie - ib);
                if (ilen < 0x100 || ilen > 0x2000)
                    continue;
                if (contains_bytes(image_base + ib, ilen, k_inner_vtbl_28, sizeof(k_inner_vtbl_28)) &&
                    contains_bytes(image_base + ib, ilen, k_inner_vtbl_30, sizeof(k_inner_vtbl_30)))
                {
                    inner_ok = true;
                    break;
                }
            }
            if (inner_ok)
            {
                ++match_count;
                if (match_count == 1)
                {
                    match_begin = wb;
                    match_end = we;
                }
            }
        }
    }

    if (match_count == 1)
    {
        result.func = image_base + match_begin;
        result.begin_rva = match_begin;
        result.end_rva = match_end;
        result.abi = AbiKind::V10_1_ThreeArg;
        result.reason = "ok_v10_1";
    }
    else if (match_count > 1)
    {
        result.reason = "v10_1_ambiguous";
    }
    return result;
}

// 在已映射到内存的 PE 映像（ImageBase 处、长度 >= SizeOfImage）中定位函数。
inline ResolveResult resolve_from_mapped_image(const std::uint8_t *image_base, std::size_t image_size)
{
    ResolveResult result {};
    if (image_base == nullptr || image_size < 0x100)
    {
        result.reason = "image_small";
        return result;
    }
    if (image_base[0] != 'M' || image_base[1] != 'Z')
    {
        result.reason = "bad_dos";
        return result;
    }
    const std::uint32_t e_lfanew = read_u32(image_base + 0x3C);
    if (static_cast<std::uint64_t>(e_lfanew) + 24ull + 240ull > image_size)
    {
        result.reason = "bad_nt";
        return result;
    }
    const std::uint8_t *nt = image_base + e_lfanew;
    if (nt[0] != 'P' || nt[1] != 'E' || nt[2] != 0 || nt[3] != 0)
    {
        result.reason = "bad_pe_signature";
        return result;
    }
    const std::uint16_t number_of_sections = read_u16(nt + 6);
    const std::uint16_t size_of_optional_header = read_u16(nt + 20);
    if (number_of_sections == 0 || number_of_sections > 96 ||
        static_cast<std::uint64_t>(e_lfanew) + 24ull + size_of_optional_header +
            static_cast<std::uint64_t>(number_of_sections) * 40ull > image_size)
    {
        result.reason = "bad_section_table";
        return result;
    }
    const std::uint8_t *opt = nt + 24;
    const std::uint16_t opt_magic = read_u16(opt);
    if (opt_magic != 0x20Bu) // PE32+ (64-bit)
    {
        result.reason = "not_pe32plus";
        return result;
    }
    if (size_of_optional_header < 240)
    {
        result.reason = "opt_header_small";
        return result;
    }
    const std::uint32_t size_of_image = read_u32(opt + 56);
    if (size_of_image == 0 || size_of_image > image_size)
    {
        result.reason = "size_of_image";
        return result;
    }
    const std::uint32_t num_rva_and_sizes = read_u32(opt + 108);
    const std::uint32_t exception_rva =
        (num_rva_and_sizes > 3u) ? read_u32(opt + 112 + 3u * 8u) : 0u;
    const std::uint32_t exception_size =
        (num_rva_and_sizes > 3u) ? read_u32(opt + 116 + 3u * 8u) : 0u;

    const std::uint8_t *sec_base = opt + size_of_optional_header;
    const std::size_t sym_len = std::strlen(k_target_symbol);

    // 步骤 1：在非可执行、可读节中找唯一目标字符串起点。
    std::uint32_t str_rva = 0;
    std::uint32_t str_hits = 0;
    std::uint32_t text_rva = 0;
    std::uint32_t text_size = 0;
    for (std::uint16_t i = 0; i < number_of_sections; ++i)
    {
        const std::uint8_t *sh = sec_base + static_cast<std::size_t>(i) * 40u;
        const std::uint32_t sec_va = read_u32(sh + 12);
        const std::uint32_t raw_size = read_u32(sh + 16);
        const std::uint32_t virt_size = read_u32(sh + 8);
        const std::uint32_t characteristics = read_u32(sh + 36);
        std::uint32_t len = virt_size != 0 ? virt_size : raw_size;
        if (static_cast<std::uint64_t>(sec_va) + len > size_of_image)
            len = size_of_image - sec_va;
        const bool executable = (characteristics & 0x20000000u) != 0; // IMAGE_SCN_MEM_EXECUTE
        const bool readable = (characteristics & 0x40000000u) != 0;   // IMAGE_SCN_MEM_READ
        if (executable)
        {
            text_rva = sec_va;
            text_size = len;
            continue;
        }
        if (!readable || len <= sym_len)
            continue;
        const std::uint8_t *data = image_base + sec_va;
        for (std::size_t j = 0; j + sym_len <= len; ++j)
        {
            if (data[j] != 'U')
                continue;
            if (std::memcmp(data + j, k_target_symbol, sym_len) != 0)
                continue;
            // 必须位于字符串起始（节首或前一字节为 NUL），避免匹配 "xxxUpscalerTimeDx12..." 后缀。
            if (j != 0 && data[j - 1] != 0)
                continue;
            ++str_hits;
            if (str_hits == 1)
                str_rva = sec_va + static_cast<std::uint32_t>(j);
        }
    }
    if (str_hits == 0)
    {
        // 2026-12-26：旧版字符串未命中时，兜底尝试 OptiScaler v10.0.1+ 三参入口定位。
        const ResolveResult v10_1 = resolve_v10_1_from_mapped_image(
            image_base, image_size, size_of_image, sec_base, number_of_sections,
            exception_rva, exception_size);
        if (v10_1.func != nullptr)
            return v10_1;
        result.reason = "str_not_found";
        return result;
    }
    if (str_hits > 1)
    {
        result.reason = "str_ambiguous";
        return result;
    }

    // 步骤 2：在可执行节中找唯一 LEA 引用。
    std::uint32_t xref_hits_total = 0;
    std::uint32_t xref_rva = 0;
    for (std::uint16_t i = 0; i < number_of_sections; ++i)
    {
        const std::uint8_t *sh = sec_base + static_cast<std::size_t>(i) * 40u;
        const std::uint32_t sec_va = read_u32(sh + 12);
        const std::uint32_t raw_size = read_u32(sh + 16);
        const std::uint32_t virt_size = read_u32(sh + 8);
        const std::uint32_t characteristics = read_u32(sh + 36);
        if ((characteristics & 0x20000000u) == 0)
            continue;
        std::uint32_t len = virt_size != 0 ? virt_size : raw_size;
        if (static_cast<std::uint64_t>(sec_va) + len > size_of_image)
            len = size_of_image - sec_va;
        std::uint32_t local_rva = 0;
        std::uint32_t local_hits = 0;
        if (find_unique_lea_xref(image_base + sec_va, sec_va, len, str_rva,
                                 local_rva, local_hits))
        {
            xref_rva = local_rva;
        }
        xref_hits_total += local_hits;
    }
    if (xref_hits_total == 0)
    {
        result.reason = "xref_not_found";
        return result;
    }
    if (xref_hits_total > 1)
    {
        result.reason = "xref_ambiguous";
        return result;
    }
    (void)text_rva;
    (void)text_size;

    // 步骤 3：通过 .pdata 查根函数边界。
    if (exception_rva == 0 || exception_size < 12)
    {
        result.reason = "pdata_missing";
        return result;
    }
    std::uint32_t begin_rva = 0;
    std::uint32_t end_rva = 0;
    if (!lookup_root_function_bounds(image_base, image_size, exception_rva, exception_size,
                                     xref_rva, begin_rva, end_rva))
    {
        result.reason = "pdata_not_found";
        return result;
    }

    // 步骤 4：校验根函数体三个虚表调用特征。
    const std::size_t body_len = static_cast<std::size_t>(end_rva - begin_rva);
    if (!verify_read_upscaling_time_semantics(image_base + begin_rva, body_len))
    {
        result.reason = "semantic_mismatch";
        return result;
    }

    result.func = image_base + begin_rva;
    result.begin_rva = begin_rva;
    result.end_rva = end_rva;
    result.reason = "ok";
    return result;
}

// 非阻塞门控：仅当上一个提交帧确有成功超分（submitted != 0）且 GPU 已完成值严格推进
// （completed > last_read）时读一次；既避免读到未完成的 ResolveQueryData，也避免同
// 一完成帧重复 Map/读取。
inline bool should_read_upscaling_time(std::uint64_t completed_fence,
                                       std::uint64_t last_submitted_upscale_fence,
                                       std::uint64_t last_read_fence)
{
    return last_submitted_upscale_fence != 0 && completed_fence > last_read_fence;
}

// ---- 运行时模块探测与 POD-only SEH 包装 ----

// 从 dispatch 入口处的跳转指令逐跳追到实际执行模块（应对 OptiScaler 改名/Detours trampoline）。
__declspec(noinline) inline HMODULE module_from_code_address_seh(const void *code_addr)
{
    HMODULE result = nullptr;
    __try
    {
        const std::uint8_t *p = static_cast<const std::uint8_t *>(code_addr);
        for (int hop = 0; hop < 2 && p != nullptr; ++hop)
        {
            std::uintptr_t next = 0;
            if (p[0] == 0xE9u)
            {
                const std::int32_t rel = static_cast<std::int32_t>(read_u32(p + 1));
                next = reinterpret_cast<std::uintptr_t>(p + 5) + static_cast<std::ptrdiff_t>(rel);
            }
            else if (p[0] == 0xFFu && p[1] == 0x25u)
            {
                const std::int32_t disp = static_cast<std::int32_t>(read_u32(p + 2));
                const std::uintptr_t slot = reinterpret_cast<std::uintptr_t>(p + 6) +
                                            static_cast<std::ptrdiff_t>(disp);
                next = *reinterpret_cast<const std::uintptr_t *>(slot);
            }
            else
            {
                break;
            }
            if (next == 0)
                break;
            p = reinterpret_cast<const std::uint8_t *>(next);
        }
        HMODULE mod = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(p), &mod) && mod != nullptr)
            result = mod;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        result = nullptr;
    }
    return result;
}

// 查找 OptiScaler 模块：先按标准名；改名代理时从 FbUpscale dispatch 入口地址反查所在模块。
inline HMODULE find_optiscaler_module(const void *dispatch_entry, HMODULE sdk_module)
{
    HMODULE mod = GetModuleHandleW(L"OptiScaler.dll");
    if (mod != nullptr)
        return mod;
    if (dispatch_entry == nullptr)
        return nullptr;
    const HMODULE owner = module_from_code_address_seh(dispatch_entry);
    if (owner != nullptr && owner != sdk_module)
        return owner;
    return nullptr;
}

// POD-only SEH：只读 PE 头（不持有需要展开的 C++ 对象），然后调用纯函数解析。
__declspec(noinline) inline ResolveResult resolve_in_module_seh(HMODULE mod)
{
    ResolveResult result {};
    result.reason = "seh";
    if (mod == nullptr)
        return result;
    __try
    {
        const std::uint8_t *base = reinterpret_cast<const std::uint8_t *>(mod);
        if (base[0] != 'M' || base[1] != 'Z')
        {
            result.reason = "bad_dos";
            return result;
        }
        const std::uint32_t e_lfanew = read_u32(base + 0x3C);
        const std::uint32_t size_of_image = read_u32(base + e_lfanew + 24 + 56);
        if (size_of_image == 0)
        {
            result.reason = "size_of_image";
            return result;
        }
        result = resolve_from_mapped_image(base, size_of_image);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        result.func = nullptr;
        result.begin_rva = 0;
        result.end_rva = 0;
        result.reason = "seh";
    }
    return result;
}

// POD-only SEH：调用 OptiScaler 的 ReadUpscalingTime；异常返回 false 供调用方粘滞关闭。
__declspec(noinline) inline bool invoke_read_upscaling_time_seh(ReadUpscalingTimeFn fn,
                                                                ID3D12CommandQueue *queue)
{
    if (fn == nullptr)
        return false;
    __try
    {
        fn(queue);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// POD-only SEH：调用 OptiScaler v10.0.1+ 三参 ReadUpscalingTime(queue, nullptr, &empty_opt)。
__declspec(noinline) inline bool invoke_read_upscaling_time_v10_1_seh(ReadUpscalingTimeV10_1Fn fn,
                                                                      ID3D12CommandQueue *queue)
{
    if (fn == nullptr)
        return false;
    alignas(16) std::uint8_t empty_opt[64] {};
    __try
    {
        fn(queue, nullptr, empty_opt);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

} // namespace optiscaler_time
} // namespace ffx
