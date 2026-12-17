// CloudProbe.cpp —— 体积云只读 D3D11 探针实现。
//
// 依赖纪律：
//   - CLOUD_PROBE_NO_D3D11 在单测（CloudProbeTest）中定义，此时不编入 D3D11 检查代码，
//     纯函数逻辑与状态机仍可完整测试，无需 GPU / d3d11.lib。
//   - 本文件被 Release 构型编译（/EHsc 关闭）⇒ 不使用任何 C++ 异常语法。
//   - 热路径（on_cs_set_shader / on_ps_set_shader / on_dispatch / on_draw / on_present）
//     全程无锁；写表仅在着色器创建期（on_cs_created / on_ps_created）加一次互斥。

#include "CloudProbe.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

#if defined(_WIN32)
#include <Windows.h>
#endif

#if !defined(CLOUD_PROBE_NO_D3D11)
#include <d3d11.h>
#endif

namespace cloud_probe
{

namespace
{

constexpr std::size_t k_max_tracked = 64;
constexpr std::size_t k_max_views = 8;
constexpr std::size_t k_max_uavs = 4;
constexpr std::size_t k_max_cbs = 4;
constexpr std::size_t k_max_rtvs = 4;
constexpr int k_snapshot_burst = 32;

struct TrackedEntry
{
    // shader_ptr 先写 0，其余字段填好后再以 release 写 shader_ptr？
    // 实际上读者只看 g_tracked_count 发布后的 [0, count) 区间，写表时先填槽再 incref count 即可。
    std::atomic<std::uintptr_t> shader_ptr { 0 };
    std::uint8_t bit_index = 0;
    std::uint64_t fnv64 = 0;
    std::size_t bytecode_size = 0;
    ShaderStage stage = ShaderStage::Compute;
    const char *name = "";
};

std::atomic<bool> g_enabled { false };
std::atomic<LogSink> g_sink { nullptr };
std::atomic<std::uint32_t> g_hotkey { 0x78 };       // 默认 VK_F9
std::atomic<std::uint32_t> g_window_ms { 1000 };

TrackedEntry g_tracked[k_max_tracked];
std::atomic<std::uint32_t> g_tracked_count { 0 };
std::mutex g_track_mutex;

std::atomic<int> g_bound_cs_idx { -1 };
std::atomic<int> g_bound_ps_idx { -1 };

std::atomic<std::uint32_t> g_window_mask { 0 };
std::atomic<std::uint32_t> g_last_mask { 0 };
std::atomic<std::uint32_t> g_win_hits[16] {};
std::atomic<std::uint32_t> g_total_hits[16] {};
std::atomic<std::uint64_t> g_window_start_tick { 0 };
std::atomic<std::uint64_t> g_last_heartbeat_tick { 0 };
std::atomic<bool> g_first_present_seen { false };
std::atomic<int> g_snapshot_remaining { 0 };
std::atomic<bool> g_hotkey_was_down { false };
// 主动试派发：F9 边沿 + 配置键同时为真时置位，由 Present 钩子在同一渲染线程取走。
// 默认关闭（CloudProbeForceDispatch=0）：只读探针不主动调用任何 GPU 指令。
std::atomic<bool> g_force_dispatch_armed { false };
std::atomic<bool> g_force_dispatch_enabled { false };

// 活性计数：用来区分「探针没装上/钩子没触发」与「探针正常但未命中任何已知哈希」。
std::atomic<std::uint64_t> g_cs_created_total { 0 };
std::atomic<std::uint64_t> g_ps_created_total { 0 };
std::atomic<std::uint64_t> g_cs_set_total { 0 };
std::atomic<std::uint64_t> g_dispatch_total { 0 };

void emit_line(const char *line)
{
    if (line == nullptr)
        return;
    const LogSink sink = g_sink.load(std::memory_order_acquire);
    if (sink != nullptr)
        sink(line);
}

std::uint32_t read_u32_le(const std::uint8_t *p)
{
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

bool ascii_ieq(char a, char b)
{
    if (a >= 'A' && a <= 'Z')
        a = static_cast<char>(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z')
        b = static_cast<char>(b - 'A' + 'a');
    return a == b;
}

bool buffer_contains_ci(const std::uint8_t *data, std::size_t size, const char *needle)
{
    if (data == nullptr || needle == nullptr)
        return false;
    const std::size_t nlen = std::strlen(needle);
    if (nlen == 0 || size < nlen)
        return false;
    for (std::size_t i = 0; i + nlen <= size; ++i)
    {
        std::size_t j = 0;
        while (j < nlen && ascii_ieq(static_cast<char>(data[i + j]), needle[j]))
            ++j;
        if (j == nlen)
            return true;
    }
    return false;
}

int find_tracked_index(const void *shader_ptr, ShaderStage stage)
{
    if (shader_ptr == nullptr)
        return -1;
    const std::uintptr_t target = reinterpret_cast<std::uintptr_t>(shader_ptr);
    const std::uint32_t count = g_tracked_count.load(std::memory_order_acquire);
    if (count > k_max_tracked)
        return -1;
    for (std::uint32_t i = 0; i < count; ++i)
    {
        if (g_tracked[i].stage != stage)
            continue;
        if (g_tracked[i].shader_ptr.load(std::memory_order_acquire) == target)
            return static_cast<int>(i);
    }
    return -1;
}

void register_shader(const void *shader_ptr, ShaderStage stage, std::uint64_t fnv64,
                     const void *bytecode, std::size_t size)
{
    if (shader_ptr == nullptr || !g_enabled.load(std::memory_order_relaxed))
        return;

    const KnownShader *known = match_known_shader(stage, fnv64, size);

    // 即使不在 7.3.0 已知表中，若 RDEF 明文字符串含体积云关键字（开发版/未来版本）
    // 也标为候选跟踪项（bit_index 保留 254 表示未映射位）。
    char rdef_match[32] {};
    std::uint8_t bit_index = 255;
    const char *name = nullptr;
    std::uint64_t record_hash = fnv64;
    std::size_t record_size = size;

    if (known != nullptr)
    {
        bit_index = known->bit_index;
        name = known->name;
    }
    else if (dxbc_rdef_has_cloud_keyword(bytecode, size, rdef_match, sizeof(rdef_match)))
    {
        bit_index = 254;
        name = "RDEFCloudCandidate";
    }
    else
    {
        return;
    }

    char line[256] {};
    if (known != nullptr)
    {
        std::snprintf(line, sizeof(line),
            "cloud_probe_create stage=%s name=%s hash=0x%016llX size=%zu bit=%u",
            stage == ShaderStage::Compute ? "CS" : "PS", name,
            static_cast<unsigned long long>(record_hash),
            static_cast<std::size_t>(record_size),
            static_cast<unsigned>(bit_index));
    }
    else
    {
        std::snprintf(line, sizeof(line),
            "cloud_probe_create stage=%s name=%s keyword=%s hash=0x%016llX size=%zu bit=254",
            stage == ShaderStage::Compute ? "CS" : "PS", name, rdef_match,
            static_cast<unsigned long long>(record_hash),
            static_cast<std::size_t>(record_size));
    }

    std::lock_guard<std::mutex> lock(g_track_mutex);
    const std::uint32_t count = g_tracked_count.load(std::memory_order_relaxed);
    if (count >= k_max_tracked)
        return;
    // 避免同一着色器指针重复登记（不同阶段各自独立表索引）。
    for (std::uint32_t i = 0; i < count; ++i)
    {
        if (g_tracked[i].stage == stage &&
            g_tracked[i].shader_ptr.load(std::memory_order_relaxed) ==
                reinterpret_cast<std::uintptr_t>(shader_ptr))
        {
            return;
        }
    }
    g_tracked[count].shader_ptr.store(reinterpret_cast<std::uintptr_t>(shader_ptr),
                                      std::memory_order_relaxed);
    g_tracked[count].bit_index = bit_index;
    g_tracked[count].fnv64 = record_hash;
    g_tracked[count].bytecode_size = record_size;
    g_tracked[count].stage = stage;
    g_tracked[count].name = name;
    g_tracked_count.store(count + 1, std::memory_order_release);

    // 主动试派发会再次绑定这些着色器：对 CS 保留一份 AddRef，避免游戏释放后
    // 指针悬空（单测用假指针且无 D3D11，不执行此段）。
#if !defined(CLOUD_PROBE_NO_D3D11)
    if (stage == ShaderStage::Compute)
    {
        reinterpret_cast<IUnknown *>(const_cast<void *>(shader_ptr))->AddRef();
    }
#endif

    emit_line(line);
}

void note_cloud_hit(int idx)
{
    const std::uint8_t bit = g_tracked[idx].bit_index;
    if (bit < 16)
    {
        g_window_mask.fetch_or(1u << bit, std::memory_order_relaxed);
        g_win_hits[bit].fetch_add(1, std::memory_order_relaxed);
        g_total_hits[bit].fetch_add(1, std::memory_order_relaxed);
    }
    else
    {
        // bit 254/255 候选：只置高位标志不统计到 16 槽。
        g_window_mask.fetch_or(0x80000000u, std::memory_order_relaxed);
    }
}

#if !defined(CLOUD_PROBE_NO_D3D11)

void append_view_desc(ID3D11View *view, char *out, std::size_t cap, std::size_t &pos)
{
    if (view == nullptr || pos >= cap)
        return;
    ID3D11Resource *res = nullptr;
    view->GetResource(&res);
    if (res == nullptr)
        return;

    ID3D11Texture2D *tex = nullptr;
    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&tex))) &&
        tex != nullptr)
    {
        D3D11_TEXTURE2D_DESC desc {};
        tex->GetDesc(&desc);
        const int n = std::snprintf(out + pos, cap - pos, "%ux%u@%u",
                                    desc.Width, desc.Height,
                                    static_cast<unsigned>(desc.Format));
        if (n > 0 && static_cast<std::size_t>(n) < cap - pos)
            pos += static_cast<std::size_t>(n);
        tex->Release();
    }
    else
    {
        const int n = std::snprintf(out + pos, cap - pos, "non-tex");
        if (n > 0 && static_cast<std::size_t>(n) < cap - pos)
            pos += static_cast<std::size_t>(n);
    }

    res->Release();
}

void append_buffer_desc(ID3D11Buffer *buf, char *out, std::size_t cap, std::size_t &pos)
{
    if (buf == nullptr || pos >= cap)
        return;
    D3D11_BUFFER_DESC desc {};
    buf->GetDesc(&desc);
    const int n = std::snprintf(out + pos, cap - pos, "%uB", desc.ByteWidth);
    if (n > 0 && static_cast<std::size_t>(n) < cap - pos)
        pos += static_cast<std::size_t>(n);
}

void log_cs_pass(ID3D11DeviceContext *context, int idx,
                 std::uint32_t group_x, std::uint32_t group_y, std::uint32_t group_z)
{
    if (context == nullptr)
        return;
    const TrackedEntry &entry = g_tracked[idx];

    char srvs_buf[256] {};
    std::size_t srvs_pos = 0;
    ID3D11ShaderResourceView *srvs[k_max_views] {};
    context->CSGetShaderResources(0, static_cast<UINT>(k_max_views), srvs);
    for (std::size_t i = 0; i < k_max_views; ++i)
    {
        if (srvs[i] == nullptr)
            continue;
        if (srvs_pos > 0 && srvs_pos + 1 < sizeof(srvs_buf))
            srvs_buf[srvs_pos++] = ',';
        const int n = std::snprintf(srvs_buf + srvs_pos, sizeof(srvs_buf) - srvs_pos,
                                    "%zu:", i);
        if (n > 0 && static_cast<std::size_t>(n) < sizeof(srvs_buf) - srvs_pos)
            srvs_pos += static_cast<std::size_t>(n);
        append_view_desc(srvs[i], srvs_buf, sizeof(srvs_buf), srvs_pos);
        srvs[i]->Release();
    }

    char uavs_buf[256] {};
    std::size_t uavs_pos = 0;
    ID3D11UnorderedAccessView *uavs[k_max_uavs] {};
    context->CSGetUnorderedAccessViews(0, static_cast<UINT>(k_max_uavs), uavs);
    for (std::size_t i = 0; i < k_max_uavs; ++i)
    {
        if (uavs[i] == nullptr)
            continue;
        if (uavs_pos > 0 && uavs_pos + 1 < sizeof(uavs_buf))
            uavs_buf[uavs_pos++] = ',';
        const int n = std::snprintf(uavs_buf + uavs_pos, sizeof(uavs_buf) - uavs_pos,
                                    "%zu:", i);
        if (n > 0 && static_cast<std::size_t>(n) < sizeof(uavs_buf) - uavs_pos)
            uavs_pos += static_cast<std::size_t>(n);
        append_view_desc(uavs[i], uavs_buf, sizeof(uavs_buf), uavs_pos);
        uavs[i]->Release();
    }

    char cbs_buf[128] {};
    std::size_t cbs_pos = 0;
    ID3D11Buffer *cbs[k_max_cbs] {};
    context->CSGetConstantBuffers(0, static_cast<UINT>(k_max_cbs), cbs);
    for (std::size_t i = 0; i < k_max_cbs; ++i)
    {
        if (cbs[i] == nullptr)
            continue;
        if (cbs_pos > 0 && cbs_pos + 1 < sizeof(cbs_buf))
            cbs_buf[cbs_pos++] = ',';
        const int n = std::snprintf(cbs_buf + cbs_pos, sizeof(cbs_buf) - cbs_pos,
                                    "%zu:", i);
        if (n > 0 && static_cast<std::size_t>(n) < sizeof(cbs_buf) - cbs_pos)
            cbs_pos += static_cast<std::size_t>(n);
        append_buffer_desc(cbs[i], cbs_buf, sizeof(cbs_buf), cbs_pos);
        cbs[i]->Release();
    }

    char line[1024] {};
    std::snprintf(line, sizeof(line),
        "cloud_probe_pass stage=CS name=%s hash=0x%016llX groups=%ux%ux%u srvs=[%s] uavs=[%s] cbs=[%s]",
        entry.name,
        static_cast<unsigned long long>(entry.fnv64),
        group_x, group_y, group_z,
        srvs_pos > 0 ? srvs_buf : "none",
        uavs_pos > 0 ? uavs_buf : "none",
        cbs_pos > 0 ? cbs_buf : "none");
    emit_line(line);
}

void log_ps_pass(ID3D11DeviceContext *context, int idx, std::uint32_t count, bool indexed)
{
    if (context == nullptr)
        return;
    const TrackedEntry &entry = g_tracked[idx];

    char srvs_buf[256] {};
    std::size_t srvs_pos = 0;
    ID3D11ShaderResourceView *srvs[k_max_views] {};
    context->PSGetShaderResources(0, static_cast<UINT>(k_max_views), srvs);
    for (std::size_t i = 0; i < k_max_views; ++i)
    {
        if (srvs[i] == nullptr)
            continue;
        if (srvs_pos > 0 && srvs_pos + 1 < sizeof(srvs_buf))
            srvs_buf[srvs_pos++] = ',';
        const int n = std::snprintf(srvs_buf + srvs_pos, sizeof(srvs_buf) - srvs_pos,
                                    "%zu:", i);
        if (n > 0 && static_cast<std::size_t>(n) < sizeof(srvs_buf) - srvs_pos)
            srvs_pos += static_cast<std::size_t>(n);
        append_view_desc(srvs[i], srvs_buf, sizeof(srvs_buf), srvs_pos);
        srvs[i]->Release();
    }

    char rtvs_buf[256] {};
    std::size_t rtvs_pos = 0;
    ID3D11RenderTargetView *rtvs[k_max_rtvs] {};
    ID3D11DepthStencilView *dsv = nullptr;
    context->OMGetRenderTargets(static_cast<UINT>(k_max_rtvs), rtvs, &dsv);
    for (std::size_t i = 0; i < k_max_rtvs; ++i)
    {
        if (rtvs[i] == nullptr)
            continue;
        if (rtvs_pos > 0 && rtvs_pos + 1 < sizeof(rtvs_buf))
            rtvs_buf[rtvs_pos++] = ',';
        const int n = std::snprintf(rtvs_buf + rtvs_pos, sizeof(rtvs_buf) - rtvs_pos,
                                    "%zu:", i);
        if (n > 0 && static_cast<std::size_t>(n) < sizeof(rtvs_buf) - rtvs_pos)
            rtvs_pos += static_cast<std::size_t>(n);
        append_view_desc(rtvs[i], rtvs_buf, sizeof(rtvs_buf), rtvs_pos);
        rtvs[i]->Release();
    }
    if (dsv != nullptr)
    {
        if (rtvs_pos > 0 && rtvs_pos + 1 < sizeof(rtvs_buf))
            rtvs_buf[rtvs_pos++] = ',';
        const int n = std::snprintf(rtvs_buf + rtvs_pos, sizeof(rtvs_buf) - rtvs_pos,
                                    "dsv:");
        if (n > 0 && static_cast<std::size_t>(n) < sizeof(rtvs_buf) - rtvs_pos)
            rtvs_pos += static_cast<std::size_t>(n);
        append_view_desc(dsv, rtvs_buf, sizeof(rtvs_buf), rtvs_pos);
        dsv->Release();
    }

    char cbs_buf[128] {};
    std::size_t cbs_pos = 0;
    ID3D11Buffer *cbs[k_max_cbs] {};
    context->PSGetConstantBuffers(0, static_cast<UINT>(k_max_cbs), cbs);
    for (std::size_t i = 0; i < k_max_cbs; ++i)
    {
        if (cbs[i] == nullptr)
            continue;
        if (cbs_pos > 0 && cbs_pos + 1 < sizeof(cbs_buf))
            cbs_buf[cbs_pos++] = ',';
        const int n = std::snprintf(cbs_buf + cbs_pos, sizeof(cbs_buf) - cbs_pos,
                                    "%zu:", i);
        if (n > 0 && static_cast<std::size_t>(n) < sizeof(cbs_buf) - cbs_pos)
            cbs_pos += static_cast<std::size_t>(n);
        append_buffer_desc(cbs[i], cbs_buf, sizeof(cbs_buf), cbs_pos);
        cbs[i]->Release();
    }

    char line[1024] {};
    std::snprintf(line, sizeof(line),
        "cloud_probe_pass stage=PS name=%s hash=0x%016llX count=%u indexed=%d srvs=[%s] rtvs=[%s] cbs=[%s]",
        entry.name,
        static_cast<unsigned long long>(entry.fnv64),
        count, indexed ? 1 : 0,
        srvs_pos > 0 ? srvs_buf : "none",
        rtvs_pos > 0 ? rtvs_buf : "none",
        cbs_pos > 0 ? cbs_buf : "none");
    emit_line(line);
}

#endif // !CLOUD_PROBE_NO_D3D11

void maybe_emit_transition(std::uint64_t now_tick)
{
    const std::uint32_t win = g_window_ms.load(std::memory_order_relaxed);
    const std::uint64_t start = g_window_start_tick.load(std::memory_order_relaxed);
    if (now_tick - start < win)
        return;
    std::uint64_t expected = start;
    if (!g_window_start_tick.compare_exchange_strong(expected, now_tick,
                                                      std::memory_order_relaxed))
    {
        return;
    }

    const std::uint32_t mask = g_window_mask.exchange(0, std::memory_order_relaxed);
    const std::uint32_t last = g_last_mask.load(std::memory_order_relaxed);
    if (mask != last)
    {
        g_last_mask.store(mask, std::memory_order_relaxed);

        char prev_names[192] {};
        char curr_names[192] {};
        format_mask_names(last, prev_names, sizeof(prev_names));
        format_mask_names(mask, curr_names, sizeof(curr_names));

        char line[512] {};
        std::snprintf(line, sizeof(line),
            "cloud_probe_transition prev=0x%08X (%s) curr=0x%08X (%s)",
            last, prev_names, mask, curr_names);
        emit_line(line);

        // 状态迁移自动触发一次短抓拍，便于观察新状态下各 Kernel 调用顺序与资源分辨率。
        g_snapshot_remaining.store(k_snapshot_burst, std::memory_order_relaxed);
    }
}

} // namespace

const KnownShader *match_known_shader(ShaderStage stage, std::uint64_t fnv64,
                                      std::size_t bytecode_size)
{
    for (std::size_t i = 0; i < k_known_shader_count; ++i)
    {
        const KnownShader &entry = k_known_shaders[i];
        if (entry.stage == stage && entry.fnv64 == fnv64 &&
            entry.bytecode_size == bytecode_size)
        {
            return &entry;
        }
    }
    return nullptr;
}

bool dxbc_rdef_has_cloud_keyword(const void *bytecode, std::size_t size,
                                 char *out_match, std::size_t out_cap)
{
    if (out_match != nullptr && out_cap > 0)
        out_match[0] = '\0';
    if (bytecode == nullptr || size < 32)
        return false;

    const auto *data = static_cast<const std::uint8_t *>(bytecode);
    if (data[0] != 'D' || data[1] != 'X' || data[2] != 'B' || data[3] != 'C')
        return false;

    const std::uint32_t total_size = read_u32_le(data + 24);
    const std::uint32_t chunk_count = read_u32_le(data + 28);
    if (total_size < 32 || total_size > size)
        return false;
    if (chunk_count == 0 || chunk_count > 64)
        return false;
    if (chunk_count > (total_size - 32) / 4)
        return false;

    static const char *const k_keywords[] = {
        "volumetriccloud",
        "cascadecloud",
        "tracedcloud",
        "cloudmap",
        "cloudbox",
        "halfresolutioncloud",
        "sdf-cloud",
    };

    for (std::uint32_t i = 0; i < chunk_count; ++i)
    {
        const std::uint32_t chunk_off = read_u32_le(data + 32 + i * 4);
        if (chunk_off > total_size || total_size - chunk_off < 8)
            continue;
        if (data[chunk_off] != 'R' || data[chunk_off + 1] != 'D' ||
            data[chunk_off + 2] != 'E' || data[chunk_off + 3] != 'F')
        {
            continue;
        }
        const std::uint32_t chunk_size = read_u32_le(data + chunk_off + 4);
        const std::uint32_t payload_start = chunk_off + 8;
        if (payload_start > total_size)
            continue;
        std::uint32_t payload_size = chunk_size;
        if (payload_size > total_size - payload_start)
            payload_size = total_size - payload_start;
        const std::uint8_t *payload = data + payload_start;
        for (std::size_t k = 0; k < sizeof(k_keywords) / sizeof(k_keywords[0]); ++k)
        {
            if (buffer_contains_ci(payload, payload_size, k_keywords[k]))
            {
                if (out_match != nullptr && out_cap > 0)
                {
                    std::snprintf(out_match, out_cap, "%s", k_keywords[k]);
                }
                return true;
            }
        }
        return false;
    }
    return false;
}

void format_mask_names(std::uint32_t mask, char *out, std::size_t out_cap)
{
    if (out == nullptr || out_cap == 0)
        return;
    out[0] = '\0';
    std::size_t pos = 0;
    bool any = false;
    for (std::size_t i = 0; i < k_known_shader_count; ++i)
    {
        const std::uint8_t bit = k_known_shaders[i].bit_index;
        if (bit >= 16 || (mask & (1u << bit)) == 0)
            continue;
        const char *name = k_known_shaders[i].name;
        const std::size_t nlen = std::strlen(name);
        const std::size_t need = nlen + (any ? 1 : 0);
        if (pos + need + 1 > out_cap)
            break;
        if (any)
            out[pos++] = ',';
        std::memcpy(out + pos, name, nlen);
        pos += nlen;
        out[pos] = '\0';
        any = true;
    }
    if (!any)
        std::snprintf(out, out_cap, "none");
}

#if defined(DX11FSRBRIDGE_CLOUD_PROBE)

void configure(const wchar_t *ini_path, LogSink sink)
{
    g_sink.store(sink, std::memory_order_release);

    bool enable = true;
    std::uint32_t hotkey = 0x78;
    std::uint32_t window_ms = 1000;
    bool force_dispatch = false;

#if defined(_WIN32)
    // 单测无 ini 且不想依赖 Win32 文件默认值时仍按默认启用；真实游戏路径走 ini。
    if (ini_path != nullptr)
    {
        enable = GetPrivateProfileIntW(L"Dx11FsrBridge", L"CloudProbe", 1, ini_path) != 0;
        hotkey = static_cast<std::uint32_t>(
            GetPrivateProfileIntW(L"Dx11FsrBridge", L"CloudProbeHotkey", 0x78, ini_path));
        window_ms = static_cast<std::uint32_t>(
            GetPrivateProfileIntW(L"Dx11FsrBridge", L"CloudProbeWindowMs", 1000, ini_path));
        force_dispatch = GetPrivateProfileIntW(
            L"Dx11FsrBridge", L"CloudProbeForceDispatch", 0, ini_path) != 0;
    }
#endif

    if (window_ms < 250)
        window_ms = 250;
    if (window_ms > 10000)
        window_ms = 10000;

    g_hotkey.store(hotkey, std::memory_order_relaxed);
    g_window_ms.store(window_ms, std::memory_order_relaxed);
    g_force_dispatch_enabled.store(force_dispatch, std::memory_order_relaxed);
    g_force_dispatch_armed.store(false, std::memory_order_relaxed);
    g_window_start_tick.store(0, std::memory_order_relaxed);
    g_last_heartbeat_tick.store(0, std::memory_order_relaxed);
    g_first_present_seen.store(false, std::memory_order_relaxed);
    g_cs_created_total.store(0, std::memory_order_relaxed);
    g_ps_created_total.store(0, std::memory_order_relaxed);
    g_cs_set_total.store(0, std::memory_order_relaxed);
    g_dispatch_total.store(0, std::memory_order_relaxed);
    g_window_mask.store(0, std::memory_order_relaxed);
    g_last_mask.store(0, std::memory_order_relaxed);
    g_bound_cs_idx.store(-1, std::memory_order_relaxed);
    g_bound_ps_idx.store(-1, std::memory_order_relaxed);
    g_snapshot_remaining.store(0, std::memory_order_relaxed);
    g_hotkey_was_down.store(false, std::memory_order_relaxed);
    for (std::size_t i = 0; i < 16; ++i)
    {
        g_win_hits[i].store(0, std::memory_order_relaxed);
        g_total_hits[i].store(0, std::memory_order_relaxed);
    }
    g_enabled.store(enable, std::memory_order_release);
}

void log_startup()
{
    if (!g_enabled.load(std::memory_order_relaxed))
        return;
    char line[256] {};
    std::snprintf(line, sizeof(line),
        "cloud_probe_init enabled=1 hotkey=0x%X window_ms=%u force_dispatch=%d",
        g_hotkey.load(std::memory_order_relaxed),
        g_window_ms.load(std::memory_order_relaxed),
        g_force_dispatch_enabled.load(std::memory_order_relaxed) ? 1 : 0);
    emit_line(line);
}

bool enabled()
{
    return g_enabled.load(std::memory_order_acquire);
}

void on_cs_created(const void *shader_ptr, std::uint64_t fnv64,
                   const void *bytecode, std::size_t size)
{
    if (!g_enabled.load(std::memory_order_relaxed))
        return;
    g_cs_created_total.fetch_add(1, std::memory_order_relaxed);
    register_shader(shader_ptr, ShaderStage::Compute, fnv64, bytecode, size);
}

void on_ps_created(const void *shader_ptr, std::uint64_t fnv64,
                   const void *bytecode, std::size_t size)
{
    if (!g_enabled.load(std::memory_order_relaxed))
        return;
    g_ps_created_total.fetch_add(1, std::memory_order_relaxed);
    register_shader(shader_ptr, ShaderStage::Pixel, fnv64, bytecode, size);
}

void on_cs_set_shader(const void *shader_ptr)
{
    if (!g_enabled.load(std::memory_order_relaxed))
        return;
    g_cs_set_total.fetch_add(1, std::memory_order_relaxed);
    g_bound_cs_idx.store(find_tracked_index(shader_ptr, ShaderStage::Compute),
                         std::memory_order_relaxed);
}

void on_ps_set_shader(const void *shader_ptr)
{
    if (!g_enabled.load(std::memory_order_relaxed))
        return;
    g_bound_ps_idx.store(find_tracked_index(shader_ptr, ShaderStage::Pixel),
                         std::memory_order_relaxed);
}

void on_dispatch(ID3D11DeviceContext *context, std::uint32_t group_x,
                 std::uint32_t group_y, std::uint32_t group_z)
{
    if (!g_enabled.load(std::memory_order_relaxed))
        return;
    g_dispatch_total.fetch_add(1, std::memory_order_relaxed);
    const int idx = g_bound_cs_idx.load(std::memory_order_relaxed);
    if (idx < 0)
        return;

    note_cloud_hit(idx);

    const int rem = g_snapshot_remaining.load(std::memory_order_relaxed);
    if (rem > 0)
    {
        g_snapshot_remaining.fetch_sub(1, std::memory_order_relaxed);
#if !defined(CLOUD_PROBE_NO_D3D11)
        log_cs_pass(context, idx, group_x, group_y, group_z);
#else
        (void)context;
        (void)group_x;
        (void)group_y;
        (void)group_z;
#endif
    }
}

void on_draw(ID3D11DeviceContext *context, std::uint32_t count, bool indexed)
{
    if (!g_enabled.load(std::memory_order_relaxed))
        return;
    const int idx = g_bound_ps_idx.load(std::memory_order_relaxed);
    if (idx < 0)
        return;

    note_cloud_hit(idx);

    const int rem = g_snapshot_remaining.load(std::memory_order_relaxed);
    if (rem > 0)
    {
        g_snapshot_remaining.fetch_sub(1, std::memory_order_relaxed);
#if !defined(CLOUD_PROBE_NO_D3D11)
        log_ps_pass(context, idx, count, indexed);
#else
        (void)context;
        (void)count;
        (void)indexed;
#endif
    }
}

void on_present()
{
    if (!g_enabled.load(std::memory_order_relaxed))
        return;
    std::uint64_t now_tick = 0;
#if defined(_WIN32)
    now_tick = GetTickCount64();
    const std::uint32_t hotkey = g_hotkey.load(std::memory_order_relaxed);
    if (hotkey != 0)
    {
        const bool down = (GetAsyncKeyState(static_cast<int>(hotkey)) & 0x8000) != 0;
        const bool was_down = g_hotkey_was_down.exchange(down, std::memory_order_relaxed);
        if (down && !was_down)
        {
            g_snapshot_remaining.store(k_snapshot_burst, std::memory_order_relaxed);
            char names[192] {};
            format_mask_names(g_window_mask.load(std::memory_order_relaxed), names, sizeof(names));
            char line[512] {};
            std::snprintf(line, sizeof(line),
                "cloud_probe_hotkey_snapshot hotkey=0x%X burst=%d cs_created=%llu ps_created=%llu cs_set=%llu dispatches=%llu mask=0x%08X (%s)",
                hotkey, k_snapshot_burst,
                static_cast<unsigned long long>(g_cs_created_total.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_ps_created_total.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_cs_set_total.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_dispatch_total.load(std::memory_order_relaxed)),
                g_window_mask.load(std::memory_order_relaxed), names);
            emit_line(line);
            // 主动试派发：仅当 ini 显式打开 CloudProbeForceDispatch 且 F9 按下时才置位；
            // 置位后由 Present 钩子在渲染线程上取走并逐一试调用已登记的体积云 CS。
            if (g_force_dispatch_enabled.load(std::memory_order_relaxed))
            {
                g_force_dispatch_armed.store(true, std::memory_order_release);
                char force_line[192] {};
                std::snprintf(force_line, sizeof(force_line),
                    "cloud_probe_force_armed hotkey=0x%X kernels=%u mode=null_bind_1x1x1",
                    hotkey,
                    g_tracked_count.load(std::memory_order_acquire));
                emit_line(force_line);
            }
        }
    }
#endif

    maybe_emit_transition(now_tick);

    // 周期性心跳（首帧后 3s 触发一次，之后每 15s）：哪怕整场没有命中任何已知哈希，
    // 也能证明 CreateComputeShader / Dispatch / Present 钩子都活着并给出原始计数器。
    if (!g_first_present_seen.exchange(true, std::memory_order_relaxed))
    {
        g_last_heartbeat_tick.store(now_tick, std::memory_order_relaxed);
    }
    else
    {
        const std::uint64_t last = g_last_heartbeat_tick.load(std::memory_order_relaxed);
        const std::uint64_t due = (last == 0) ? 3000 : 15000;
        if (now_tick >= last && now_tick - last >= due)
        {
            g_last_heartbeat_tick.store(now_tick, std::memory_order_relaxed);
            char names[192] {};
            format_mask_names(g_window_mask.load(std::memory_order_relaxed), names, sizeof(names));
            char line[512] {};
            std::snprintf(line, sizeof(line),
                "cloud_probe_heartbeat cs_created=%llu ps_created=%llu cs_set=%llu dispatches=%llu tracked=%u mask=0x%08X (%s)",
                static_cast<unsigned long long>(g_cs_created_total.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_ps_created_total.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_cs_set_total.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_dispatch_total.load(std::memory_order_relaxed)),
                g_tracked_count.load(std::memory_order_acquire),
                g_window_mask.load(std::memory_order_relaxed), names);
            emit_line(line);
        }
    }
}

bool take_force_dispatch()
{
    if (!g_enabled.load(std::memory_order_relaxed))
        return false;
    return g_force_dispatch_armed.exchange(false, std::memory_order_acq_rel);
}

std::size_t cs_dispatch_kernel_count()
{
    if (!g_enabled.load(std::memory_order_relaxed))
        return 0;
    const std::uint32_t count = g_tracked_count.load(std::memory_order_acquire);
    if (count > k_max_tracked)
        return 0;
    std::size_t out = 0;
    for (std::uint32_t i = 0; i < count; ++i)
    {
        if (g_tracked[i].stage == ShaderStage::Compute &&
            g_tracked[i].shader_ptr.load(std::memory_order_acquire) != 0)
        {
            ++out;
        }
    }
    return out;
}

bool cs_dispatch_kernel_at(std::size_t ordinal, void **out_shader, const char **out_name,
                           std::uint64_t *out_hash)
{
    if (out_shader == nullptr || !g_enabled.load(std::memory_order_relaxed))
        return false;
    const std::uint32_t count = g_tracked_count.load(std::memory_order_acquire);
    if (count > k_max_tracked)
        return false;
    std::size_t seen = 0;
    for (std::uint32_t i = 0; i < count; ++i)
    {
        if (g_tracked[i].stage != ShaderStage::Compute)
            continue;
        const std::uintptr_t ptr = g_tracked[i].shader_ptr.load(std::memory_order_acquire);
        if (ptr == 0)
            continue;
        if (seen != ordinal)
        {
            ++seen;
            continue;
        }
        *out_shader = reinterpret_cast<void *>(ptr);
        if (out_name != nullptr)
            *out_name = g_tracked[i].name;
        if (out_hash != nullptr)
            *out_hash = g_tracked[i].fnv64;
        return true;
    }
    return false;
}

void final_shutdown()
{
#if !defined(CLOUD_PROBE_NO_D3D11)
    const std::uint32_t count = g_tracked_count.load(std::memory_order_acquire);
    const std::uint32_t bounded = count > k_max_tracked ? static_cast<std::uint32_t>(k_max_tracked) : count;
    for (std::uint32_t i = 0; i < bounded; ++i)
    {
        if (g_tracked[i].stage != ShaderStage::Compute)
            continue;
        const std::uintptr_t ptr = g_tracked[i].shader_ptr.exchange(0, std::memory_order_acq_rel);
        if (ptr != 0)
            reinterpret_cast<IUnknown *>(ptr)->Release();
    }
#endif
}

void shutdown()
{
    if (!g_enabled.exchange(false, std::memory_order_acq_rel))
        return;
    g_force_dispatch_armed.store(false, std::memory_order_release);

    const std::uint32_t count = g_tracked_count.load(std::memory_order_acquire);
    const std::uint32_t mask = g_window_mask.load(std::memory_order_relaxed);
    char names[192] {};
    format_mask_names(mask, names, sizeof(names));

    char hits_buf[512] {};
    std::size_t pos = 0;
    for (std::size_t i = 0; i < k_known_shader_count; ++i)
    {
        const std::uint8_t bit = k_known_shaders[i].bit_index;
        if (bit >= 16)
            continue;
        const std::uint32_t h = g_total_hits[bit].load(std::memory_order_relaxed);
        if (h == 0)
            continue;
        const int n = std::snprintf(hits_buf + pos, sizeof(hits_buf) - pos,
                                    "%s%s=%u", pos > 0 ? "," : "",
                                    k_known_shaders[i].name, h);
        if (n > 0 && static_cast<std::size_t>(n) < sizeof(hits_buf) - pos)
            pos += static_cast<std::size_t>(n);
    }

    char line[1024] {};
    std::snprintf(line, sizeof(line),
        "cloud_probe_summary cs_created=%llu ps_created=%llu cs_set=%llu dispatches=%llu tracked=%u mask=0x%08X (%s) hits=[%s]",
        static_cast<unsigned long long>(g_cs_created_total.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_ps_created_total.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_cs_set_total.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_dispatch_total.load(std::memory_order_relaxed)),
        count, mask, names, pos > 0 ? hits_buf : "none");
    emit_line(line);
}

#endif // DX11FSRBRIDGE_CLOUD_PROBE

} // namespace cloud_probe
