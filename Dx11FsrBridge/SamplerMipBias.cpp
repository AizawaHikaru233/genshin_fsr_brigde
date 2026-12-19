#include "SamplerMipBias.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace sampler_mip_bias
{
namespace
{

constexpr std::size_t k_max_token_len = 128;

constexpr bool is_ascii_space(wchar_t ch) noexcept
{
    return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n' || ch == L'\v' || ch == L'\f';
}

constexpr char ascii_lower(char ch) noexcept
{
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

bool trim_to_ascii(
    const wchar_t *buf, std::size_t count, std::size_t buf_cap,
    char (&out)[k_max_token_len], std::size_t &out_len) noexcept
{
    // 遵循与 NgxConfigParse.h 相同的截断契约：count >= buf_cap - 1 拒判为截断。
    if (buf == nullptr || buf_cap < 3 || count == 0 || count >= buf_cap - 1 || buf[count] != L'\0')
        return false;

    std::size_t first = 0;
    std::size_t last = count;
    while (first < last && is_ascii_space(buf[first]))
        ++first;
    while (last > first && is_ascii_space(buf[last - 1]))
        --last;

    if (first == last)
        return false;

    const std::size_t len = last - first;
    if (len > k_max_token_len)
        return false;

    for (std::size_t i = 0; i < len; ++i)
    {
        const wchar_t ch = buf[first + i];
        if (ch < L'\x21' || ch > L'\x7E')
            return false;
        out[i] = static_cast<char>(ch);
    }
    out_len = len;
    return true;
}

bool iequals_ascii(const char *s, std::size_t len, const char *lit, std::size_t lit_len) noexcept
{
    if (len != lit_len)
        return false;
    for (std::size_t i = 0; i < len; ++i)
    {
        if (ascii_lower(s[i]) != lit[i])
            return false;
    }
    return true;
}

// 严格十进制浮点形态校验：[+-]?([0-9]+(\.[0-9]*)?|\.[0-9]+)，拒绝 0x、e/E、NaN、Inf 与尾随垃圾。
bool is_strict_decimal_float(const char *s, std::size_t len) noexcept
{
    if (len == 0)
        return false;
    std::size_t i = 0;
    if (s[i] == '+' || s[i] == '-')
    {
        ++i;
        if (i >= len)
            return false;
    }
    std::size_t int_digits = 0;
    while (i < len && s[i] >= '0' && s[i] <= '9')
    {
        ++int_digits;
        ++i;
    }
    std::size_t frac_digits = 0;
    if (i < len && s[i] == '.')
    {
        ++i;
        while (i < len && s[i] >= '0' && s[i] <= '9')
        {
            ++frac_digits;
            ++i;
        }
    }
    return (i == len) && (int_digits > 0 || frac_digits > 0);
}

#if !defined(SAMPLER_MIP_BIAS_NO_RUNTIME)

// {C7A3E19B-4D82-46F0-9B5E-3A1F8D62C471}
constexpr GUID k_sampler_record_guid =
{ 0xc7a3e19b, 0x4d82, 0x46f0, { 0x9b, 0x5e, 0x3a, 0x1f, 0x8d, 0x62, 0xc4, 0x71 } };

constexpr std::size_t k_fast_cache_size = 2048; // 2 的幂，便于位掩码取槽
static_assert((k_fast_cache_size & (k_fast_cache_size - 1)) == 0);
constexpr UINT k_max_sampler_slots = 16;
constexpr std::size_t k_max_sample_logs = 16;

struct FastCacheSlot
{
    std::atomic<std::uint32_t> seq { 0 };
    std::atomic<std::uintptr_t> base { 0 };
    std::atomic<std::uint32_t> bucket { 0 };
    std::atomic<std::uintptr_t> out { 0 };
};

class SamplerRecord;

Config g_cfg {};
std::atomic<LogSink> g_log_sink { nullptr };
std::atomic<bool> g_process_exiting { false };
std::atomic<std::uint32_t> g_active_bucket { 0 };
std::atomic<bool> g_need_create_hook { false };
std::atomic<bool> g_need_pss_hook { false };

std::mutex g_mutex;
std::unordered_map<ID3D11SamplerState *, SamplerRecord *> g_records;
std::array<FastCacheSlot, k_fast_cache_size> g_fast_cache {};
std::array<std::uint64_t, k_max_sample_logs> g_sample_keys {};
std::uint32_t g_sample_count = 0;

// 2026-12-20（ReShade/OptiScaler 代理设备崩溃修复）：
// 内部经 dev->CreateSamplerState 创建负偏置变体时置位，避免原生未包装设备上钩子重入。
thread_local int tl_internal_create_depth = 0;

struct ScopedInternalCreate
{
    ScopedInternalCreate() noexcept
    {
        ++tl_internal_create_depth;
    }

    ~ScopedInternalCreate() noexcept
    {
        --tl_internal_create_depth;
    }

    ScopedInternalCreate(const ScopedInternalCreate &) = delete;
    ScopedInternalCreate &operator=(const ScopedInternalCreate &) = delete;
};

void emit_log(const char *line) noexcept
{
    const LogSink sink = g_log_sink.load(std::memory_order_acquire);
    if (sink != nullptr && line != nullptr)
        sink(line);
}

std::size_t fast_cache_index(const ID3D11SamplerState *base) noexcept
{
    const std::uint64_t key = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(base));
    const std::uint64_t h = (key >> 4) * 11400714819323198485ull;
    return static_cast<std::size_t>((h >> 53) & (k_fast_cache_size - 1));
}

bool lookup_fast_cache(
    ID3D11SamplerState *base, std::uint32_t active_bucket, ID3D11SamplerState *&out_sampler) noexcept
{
    const FastCacheSlot &slot = g_fast_cache[fast_cache_index(base)];
    const std::uint32_t s1 = slot.seq.load(std::memory_order_acquire);
    if ((s1 & 1u) != 0u)
        return false;
    const std::uintptr_t c_base = slot.base.load(std::memory_order_relaxed);
    const std::uint32_t c_bucket = slot.bucket.load(std::memory_order_relaxed);
    const std::uintptr_t c_out = slot.out.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    const std::uint32_t s2 = slot.seq.load(std::memory_order_relaxed);
    if (s1 == s2 && c_base == reinterpret_cast<std::uintptr_t>(base) &&
        c_bucket == active_bucket && c_out != 0)
    {
        out_sampler = reinterpret_cast<ID3D11SamplerState *>(c_out);
        return true;
    }
    return false;
}

// 所有快表写与失效均在持有 g_mutex 时串行执行（单写者不变式）。
void write_fast_cache_locked(
    ID3D11SamplerState *base, std::uint32_t bucket, ID3D11SamplerState *out) noexcept
{
    FastCacheSlot &slot = g_fast_cache[fast_cache_index(base)];
    const std::uint32_t s = slot.seq.load(std::memory_order_relaxed);
    slot.seq.store(s + 1u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    slot.base.store(reinterpret_cast<std::uintptr_t>(base), std::memory_order_relaxed);
    slot.bucket.store(bucket, std::memory_order_relaxed);
    slot.out.store(reinterpret_cast<std::uintptr_t>(out), std::memory_order_relaxed);
    slot.seq.store(s + 2u, std::memory_order_release);
}

void invalidate_fast_cache_locked(ID3D11SamplerState *base) noexcept
{
    FastCacheSlot &slot = g_fast_cache[fast_cache_index(base)];
    const std::uintptr_t target = reinterpret_cast<std::uintptr_t>(base);
    if (slot.base.load(std::memory_order_relaxed) != target)
        return;
    const std::uint32_t s = slot.seq.load(std::memory_order_relaxed);
    slot.seq.store(s + 1u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    slot.base.store(0, std::memory_order_relaxed);
    slot.bucket.store(0, std::memory_order_relaxed);
    slot.out.store(0, std::memory_order_relaxed);
    slot.seq.store(s + 2u, std::memory_order_release);
}

// 轻量私有数据记录：无反向持有 base 引用（绝不形成 COM 循环引用）。
class SamplerRecord final : public IUnknown
{
public:
    explicit SamplerRecord(ID3D11SamplerState *base_key, bool eligible) noexcept
        : m_base_key(base_key), m_eligible(eligible)
    {
    }

    // SetPrivateDataInterface 在持有 g_mutex 时失败的回滚路径调用：
    // 跳过取 g_mutex、g_records.erase 与 g_fast_cache 失效，避免对非递归 std::mutex 自死锁。
    void disarm() noexcept
    {
        m_disarmed.store(true, std::memory_order_relaxed);
    }

    bool eligible() const noexcept
    {
        return m_eligible;
    }

    ID3D11SamplerState *variant_locked(std::uint32_t bucket) const noexcept
    {
        return (bucket < k_bucket_count) ? m_variants[bucket] : nullptr;
    }

    void set_variant_locked(std::uint32_t bucket, ID3D11SamplerState *sampler) noexcept
    {
        if (bucket < k_bucket_count)
            m_variants[bucket] = sampler;
    }

    bool no_variant_locked(std::uint32_t bucket) const noexcept
    {
        return (bucket < k_bucket_count) ? m_no_variant[bucket] : true;
    }

    void set_no_variant_locked(std::uint32_t bucket) noexcept
    {
        if (bucket < k_bucket_count)
            m_no_variant[bucket] = true;
    }

    // 仅在进程退出且已持 g_mutex 时调用：剥离指针而不执行 COM Release。
    void detach_variants_locked() noexcept
    {
        for (ID3D11SamplerState *&var : m_variants)
            var = nullptr;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv_object) noexcept override
    {
        if (ppv_object == nullptr)
            return E_POINTER;
        if (riid == __uuidof(IUnknown))
        {
            *ppv_object = static_cast<IUnknown *>(this);
            AddRef();
            return S_OK;
        }
        *ppv_object = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return m_ref.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        // 进程退出期立即返回：不取锁、不碰表、不调 COM Release、不 delete this。
        if (g_process_exiting.load(std::memory_order_acquire))
            return 0;

        const ULONG next = m_ref.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (next == 0)
        {
            if (g_process_exiting.load(std::memory_order_acquire))
                return 0;
            if (m_disarmed.load(std::memory_order_relaxed))
            {
                delete this;
                return 0;
            }
            // 锁内仅擦表、失效 fast cache 并 swap 出 variants；解锁后再 Release COM 与 delete this。
            std::array<ID3D11SamplerState *, k_bucket_count> to_release {};
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (g_process_exiting.load(std::memory_order_acquire))
                    return 0;
                const auto it = g_records.find(m_base_key);
                if (it != g_records.end() && it->second == this)
                {
                    g_records.erase(it);
                    invalidate_fast_cache_locked(m_base_key);
                }
                to_release.swap(m_variants);
            }
            for (ID3D11SamplerState *var : to_release)
            {
                if (var != nullptr)
                    var->Release();
            }
            delete this;
        }
        return next;
    }

private:
    ~SamplerRecord() = default;

    std::atomic<ULONG> m_ref { 1 };
    std::atomic<bool> m_disarmed { false };
    ID3D11SamplerState *m_base_key = nullptr;
    bool m_eligible = false;
    std::array<ID3D11SamplerState *, k_bucket_count> m_variants {};
    std::array<bool, k_bucket_count> m_no_variant {};
};

// 核对 base 私有数据中的 IUnknown* 是否就是 candidate，防旧记录退场期间地址复用。
bool verify_record_identity_locked(ID3D11SamplerState *base, SamplerRecord *candidate) noexcept
{
    if (base == nullptr || candidate == nullptr)
        return false;
    IUnknown *attached = nullptr;
    UINT data_size = sizeof(attached);
    const HRESULT qhr = base->GetPrivateData(k_sampler_record_guid, &data_size, &attached);
    if (SUCCEEDED(qhr) && attached != nullptr)
    {
        const bool same = (attached == static_cast<IUnknown *>(candidate)) &&
                          (data_size == sizeof(attached));
        attached->Release();
        return same;
    }
    return false;
}

SamplerRecord *ensure_record_locked(ID3D11SamplerState *base, bool eligible) noexcept
{
    if (base == nullptr || g_process_exiting.load(std::memory_order_acquire))
        return nullptr;

    const auto it = g_records.find(base);
    if (it != g_records.end())
    {
        if (verify_record_identity_locked(base, it->second))
            return it->second;
        // 旧记录正处于退场 Release() 等待 g_mutex 窗口，此处替换或移除过期表项。
        g_records.erase(it);
    }

    if (!eligible)
        return nullptr;

    SamplerRecord *rec = new SamplerRecord(base, true);
    const HRESULT hr = base->SetPrivateDataInterface(k_sampler_record_guid, rec);
    if (FAILED(hr))
    {
        // 持有 g_mutex 期间失败：先 disarm 跳过取锁与擦表，再 Release 直接 delete this。
        rec->disarm();
        rec->Release();
        return nullptr;
    }
    g_records[base] = rec;
    rec->Release(); // 交由 base 的私有数据持有唯一强引用
    return rec;
}

std::uint64_t make_sample_signature(const D3D11_SAMPLER_DESC &desc, bool eligible) noexcept
{
    std::uint64_t h = 1469598103934665603ull;
    const auto mix = [&h](std::uint64_t v) noexcept
    {
        h ^= v;
        h *= 1099511628211ull;
    };
    mix(static_cast<std::uint64_t>(desc.Filter));
    mix(static_cast<std::uint64_t>(desc.MaxAnisotropy));
    mix(static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(desc.MipLODBias)));
    mix(static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(desc.MaxLOD)));
    mix(static_cast<std::uint64_t>(desc.AddressU));
    mix(static_cast<std::uint64_t>(desc.AddressV));
    mix(eligible ? 1ull : 0ull);
    return h;
}

void maybe_log_sampler_sample(const D3D11_SAMPLER_DESC &desc, bool eligible) noexcept
{
    if (g_log_sink.load(std::memory_order_acquire) == nullptr)
        return;

    const std::uint64_t sig = make_sample_signature(desc, eligible);
    bool should_log = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_sample_count < k_max_sample_logs)
        {
            bool exists = false;
            for (std::uint32_t i = 0; i < g_sample_count; ++i)
            {
                if (g_sample_keys[i] == sig)
                {
                    exists = true;
                    break;
                }
            }
            if (!exists)
            {
                g_sample_keys[g_sample_count++] = sig;
                should_log = true;
            }
        }
    }
    if (!should_log)
        return;

    char line[192] {};
    std::snprintf(
        line, sizeof(line),
        "sampler_mip_bias sample filter=0x%X aniso=%u bias=%.3f maxlod=%.2f addr=%u/%u eligible=%u",
        static_cast<unsigned>(desc.Filter),
        static_cast<unsigned>(desc.MaxAnisotropy),
        static_cast<double>(desc.MipLODBias),
        static_cast<double>(desc.MaxLOD),
        static_cast<unsigned>(desc.AddressU),
        static_cast<unsigned>(desc.AddressV),
        eligible ? 1u : 0u);
    emit_log(line);
}

ID3D11SamplerState *resolve_sampler_slow(
    ID3D11SamplerState *base,
    std::uint32_t active_bucket) noexcept
{
    if (base == nullptr || active_bucket == 0 || active_bucket >= k_bucket_count ||
        g_process_exiting.load(std::memory_order_acquire))
    {
        return base;
    }

    SamplerRecord *rec = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_process_exiting.load(std::memory_order_acquire))
            return base;
        const auto it = g_records.find(base);
        if (it != g_records.end())
        {
            if (verify_record_identity_locked(base, it->second))
            {
                rec = it->second;
            }
            else
            {
                g_records.erase(it);
            }
        }
        if (rec != nullptr)
        {
            if (!rec->eligible() || rec->no_variant_locked(active_bucket))
            {
                write_fast_cache_locked(base, active_bucket, base);
                return base;
            }
            if (ID3D11SamplerState *existing = rec->variant_locked(active_bucket))
            {
                write_fast_cache_locked(base, active_bucket, existing);
                return existing;
            }
        }
    }

    // 锁外读取不可变描述符（也覆盖钩子安装前预存的采样器）。
    D3D11_SAMPLER_DESC desc {};
    base->GetDesc(&desc);
    const bool eligible = is_sampler_eligible(desc);

    if (rec == nullptr)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_process_exiting.load(std::memory_order_acquire))
            return base;
        if (!eligible)
        {
            const auto it = g_records.find(base);
            if (it != g_records.end() && !verify_record_identity_locked(base, it->second))
                g_records.erase(it);
            write_fast_cache_locked(base, active_bucket, base);
            return base;
        }
        rec = ensure_record_locked(base, true);
        if (rec == nullptr)
            return base;
        if (rec->no_variant_locked(active_bucket))
        {
            write_fast_cache_locked(base, active_bucket, base);
            return base;
        }
        if (ID3D11SamplerState *existing = rec->variant_locked(active_bucket))
        {
            write_fast_cache_locked(base, active_bucket, existing);
            return existing;
        }
    }

    D3D11_SAMPLER_DESC vdesc {};
    if (!rewrite_sampler_for_bias(desc, bucket_to_bias(active_bucket), vdesc))
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_process_exiting.load(std::memory_order_acquire))
        {
            const auto it = g_records.find(base);
            if (it != g_records.end() && it->second == rec)
                rec->set_no_variant_locked(active_bucket);
            write_fast_cache_locked(base, active_bucket, base);
        }
        return base;
    }

    ID3D11Device *dev = nullptr;
    base->GetDevice(&dev);
    if (dev == nullptr)
        return base;

    // 2026-12-20（ReShade/OptiScaler 代理设备崩溃修复）：
    // ReShade64 包装 ID3D11Device/Context 但不包装 ID3D11SamplerState，故 base->GetDevice(&dev)
    // 返回的是原生 d3d11.dll 设备指针。若直接调代理 vtable 采来的 g_original_create_sampler_state，
    // 会把原生 this 传进代理函数并触发 AV。改走 dev->CreateSamplerState 自身虚表分派，
    // 并配合 ScopedInternalCreate 防止原生未包装设备上重入钩子。
    ID3D11SamplerState *created = nullptr;
    HRESULT hr = E_FAIL;
    {
        ScopedInternalCreate internal_create_guard;
        hr = dev->CreateSamplerState(&vdesc, &created);
    }
    dev->Release();
    if (hr != S_OK || created == nullptr)
        return base;

    ID3D11SamplerState *result = base;
    ID3D11SamplerState *to_release = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_process_exiting.load(std::memory_order_acquire))
            return base;

        const auto it = g_records.find(base);
        if (it != g_records.end() && it->second == rec)
        {
            // 若驱动按 desc 去重返回了 base 本身，绝不能存入 m_variants 以防 COM 循环引用。
            if (created == base)
            {
                rec->set_no_variant_locked(active_bucket);
                write_fast_cache_locked(base, active_bucket, base);
                to_release = created;
                result = base;
            }
            else if (ID3D11SamplerState *existing = rec->variant_locked(active_bucket))
            {
                write_fast_cache_locked(base, active_bucket, existing);
                to_release = created;
                result = existing;
            }
            else
            {
                rec->set_variant_locked(active_bucket, created);
                write_fast_cache_locked(base, active_bucket, created);
                result = created;
            }
        }
        else
        {
            to_release = created;
            result = base;
        }
    }

    if (to_release != nullptr && !g_process_exiting.load(std::memory_order_acquire))
        to_release->Release();
    return result;
}

#endif // !defined(SAMPLER_MIP_BIAS_NO_RUNTIME)

} // namespace

BiasParseResult parse_mip_lod_bias(
    const wchar_t *buf, std::size_t count, std::size_t buf_cap) noexcept
{
    char ascii[k_max_token_len] {};
    std::size_t len = 0;
    if (!trim_to_ascii(buf, count, buf_cap, ascii, len))
        return { false, BiasMode::Off, 0.0f };

    if (iequals_ascii(ascii, len, "off", 3))
        return { true, BiasMode::Off, 0.0f };
    if (iequals_ascii(ascii, len, "auto", 4))
        return { true, BiasMode::Auto, 0.0f };

    if (!is_strict_decimal_float(ascii, len))
        return { false, BiasMode::Off, 0.0f };

    std::size_t start = 0;
    if (ascii[0] == '+')
        start = 1;

    float v = 0.0f;
    const char *begin = ascii + start;
    const char *end = ascii + len;
    const auto [ptr, ec] = std::from_chars(begin, end, v, std::chars_format::fixed);
    if (ec != std::errc{} || ptr != end || !std::isfinite(v))
        return { false, BiasMode::Off, 0.0f };

    // 接受 0 / 0.0 / +0.0 / -0.0 作为关闭。
    if (v == 0.0f)
        return { true, BiasMode::Off, 0.0f };

    if (v > 0.0f || v < k_min_manual_bias)
        return { false, BiasMode::Off, 0.0f };

    return { true, BiasMode::Manual, v };
}

AnisoParseResult parse_force_anisotropy(
    const wchar_t *buf, std::size_t count, std::size_t buf_cap) noexcept
{
    char ascii[k_max_token_len] {};
    std::size_t len = 0;
    if (!trim_to_ascii(buf, count, buf_cap, ascii, len))
        return { false, 0 };

    std::uint32_t value = 0;
    for (std::size_t i = 0; i < len; ++i)
    {
        const char ch = ascii[i];
        if (ch < '0' || ch > '9')
            return { false, 0 };
        const std::uint32_t digit = static_cast<std::uint32_t>(ch - '0');
        value = value * 10u + digit;
        if (value > k_max_anisotropy)
            return { false, 0 };
    }

    if (value <= 1u)
        return { true, 0 };

    return { true, value };
}

std::uint32_t quantize_bias_bucket(float bias) noexcept
{
    if (!std::isfinite(bias) || bias >= 0.0f)
        return 0;
    const double scaled = -static_cast<double>(bias) * 8.0;
    const long long rounded = static_cast<long long>(std::llround(scaled));
    if (rounded <= 0)
        return 0;
    if (rounded >= static_cast<long long>(k_bucket_count))
        return k_bucket_count - 1;
    return static_cast<std::uint32_t>(rounded);
}

float bucket_to_bias(std::uint32_t bucket) noexcept
{
    if (bucket == 0)
        return 0.0f;
    const std::uint32_t clamped = std::min(bucket, k_bucket_count - 1);
    return -static_cast<float>(clamped) * k_bucket_step;
}

float compute_auto_bias(
    std::uint32_t render_w, std::uint32_t render_h,
    std::uint32_t display_w, std::uint32_t display_h) noexcept
{
    if (render_w == 0 || render_h == 0 || display_w == 0 || display_h == 0)
        return 0.0f;
    if (render_w >= display_w && render_h >= display_h)
        return 0.0f;
    const double rx = static_cast<double>(render_w) / static_cast<double>(display_w);
    const double ry = static_cast<double>(render_h) / static_cast<double>(display_h);
    const double ratio = (rx < ry) ? rx : ry;
    if (ratio <= 0.0 || !std::isfinite(ratio))
        return 0.0f;
    const double raw = std::log2(ratio);
    const double clamped = std::clamp(raw, static_cast<double>(k_min_auto_bias), 0.0);
    return static_cast<float>(clamped);
}

bool is_sampler_eligible(const D3D11_SAMPLER_DESC &desc) noexcept
{
    if (!std::isfinite(desc.MipLODBias) || !std::isfinite(desc.MinLOD) || !std::isfinite(desc.MaxLOD))
        return false;

    // 跳过所有 COMPARISON_*（阴影 PCF）与 MINIMUM_*/MAXIMUM_*（Hi-Z）。
    if (D3D11_DECODE_FILTER_REDUCTION(desc.Filter) != D3D11_FILTER_REDUCTION_TYPE_STANDARD)
        return false;

    // 跳过单层/UI/后处理与有意正偏置（模糊/Bloom）。
    if (desc.MaxLOD <= desc.MinLOD || desc.MaxLOD <= 0.0f)
        return false;
    if (desc.MipLODBias > 0.0f)
        return false;

    switch (desc.Filter)
    {
    case D3D11_FILTER_ANISOTROPIC:
    case D3D11_FILTER_MIN_MAG_MIP_LINEAR:
        return true;
    case D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT:
        return (desc.AddressU == D3D11_TEXTURE_ADDRESS_WRAP ||
                desc.AddressV == D3D11_TEXTURE_ADDRESS_WRAP);
    default:
        return false;
    }
}

bool rewrite_sampler_for_create(
    const D3D11_SAMPLER_DESC &orig, std::uint32_t cfg_aniso, D3D11_SAMPLER_DESC &out_desc) noexcept
{
    out_desc = orig;
    if (cfg_aniso < 2u || !is_sampler_eligible(orig))
        return false;

    out_desc.Filter = D3D11_FILTER_ANISOTROPIC;
    out_desc.MaxAnisotropy = std::clamp<UINT>(
        std::max<UINT>(orig.MaxAnisotropy, cfg_aniso),
        k_min_anisotropy,
        k_max_anisotropy);
    return (out_desc.Filter != orig.Filter) || (out_desc.MaxAnisotropy != orig.MaxAnisotropy);
}

bool rewrite_sampler_for_bias(
    const D3D11_SAMPLER_DESC &orig, float target_bias, D3D11_SAMPLER_DESC &out_desc) noexcept
{
    out_desc = orig;
    if (!std::isfinite(target_bias) || target_bias >= 0.0f || !is_sampler_eligible(orig))
        return false;

    const float clamped_target = std::clamp(target_bias, k_min_manual_bias, 0.0f);
    // 绝不弱化原本更锐的采样器。
    if (orig.MipLODBias <= clamped_target)
        return false;

    out_desc.MipLODBias = clamped_target;
    return true;
}

ClassifyRewriteResult classify_and_rewrite_sampler(
    const D3D11_SAMPLER_DESC &orig, std::uint32_t cfg_aniso, float target_bias) noexcept
{
    ClassifyRewriteResult result { false, false, orig };
    if (!is_sampler_eligible(orig))
        return result;

    result.eligible = true;
    D3D11_SAMPLER_DESC step1 = orig;
    const bool af_mod = rewrite_sampler_for_create(orig, cfg_aniso, step1);
    D3D11_SAMPLER_DESC step2 = step1;
    const bool bias_mod = rewrite_sampler_for_bias(step1, target_bias, step2);
    result.modified = af_mod || bias_mod;
    result.desc = step2;
    return result;
}

#if !defined(SAMPLER_MIP_BIAS_NO_RUNTIME)

void configure(const Config &cfg, LogSink sink) noexcept
{
    g_cfg = cfg;
    g_log_sink.store(sink, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_sample_count = 0;
    }

    const bool need_pss = (cfg.bias_mode != BiasMode::Off);
    const bool need_create = need_pss || (cfg.force_anisotropy >= 2u);
    g_need_pss_hook.store(need_pss, std::memory_order_release);
    g_need_create_hook.store(need_create, std::memory_order_release);

    std::uint32_t initial_bucket = 0;
    if (cfg.bias_mode == BiasMode::Manual)
        initial_bucket = quantize_bias_bucket(cfg.manual_bias);
    g_active_bucket.store(initial_bucket, std::memory_order_relaxed);
}

bool need_create_sampler_hook() noexcept
{
    return g_need_create_hook.load(std::memory_order_acquire);
}

bool need_ps_set_samplers_hook() noexcept
{
    return g_need_pss_hook.load(std::memory_order_acquire);
}

void on_resolution(
    std::uint32_t render_w, std::uint32_t render_h,
    std::uint32_t display_w, std::uint32_t display_h) noexcept
{
    if (g_cfg.bias_mode != BiasMode::Auto)
        return;
    if (render_w == 0 || render_h == 0 || display_w == 0 || display_h == 0)
        return;

    const float bias = compute_auto_bias(render_w, render_h, display_w, display_h);
    const std::uint32_t next_bucket = quantize_bias_bucket(bias);
    const std::uint32_t prev_bucket = g_active_bucket.exchange(next_bucket, std::memory_order_relaxed);
    if (prev_bucket != next_bucket)
    {
        char line[192] {};
        std::snprintf(
            line, sizeof(line),
            "sampler_mip_bias bucket_change render=%ux%u display=%ux%u prev=%u next=%u bias=%.3f",
            render_w, render_h, display_w, display_h,
            prev_bucket, next_bucket,
            static_cast<double>(bucket_to_bias(next_bucket)));
        emit_log(line);
    }
}

HRESULT on_create_sampler_state(
    ID3D11Device *device,
    const D3D11_SAMPLER_DESC *desc,
    ID3D11SamplerState **sampler_state,
    CreateSamplerStateFn orig_fn) noexcept
{
    if (orig_fn == nullptr)
        return E_FAIL;
    if (tl_internal_create_depth > 0)
        return orig_fn(device, desc, sampler_state);

    D3D11_SAMPLER_DESC effective_desc {};
    const D3D11_SAMPLER_DESC *call_desc = desc;
    bool eligible = false;
    if (desc != nullptr)
    {
        eligible = is_sampler_eligible(*desc);
        if (g_cfg.force_anisotropy >= 2u &&
            rewrite_sampler_for_create(*desc, g_cfg.force_anisotropy, effective_desc))
        {
            call_desc = &effective_desc;
        }
        maybe_log_sampler_sample(*desc, eligible);
    }

    const HRESULT hr = orig_fn(device, call_desc, sampler_state);
    // 排除 S_FALSE 验证调用与空指针输出，仅对真实返回的新采样器对象刷新缓存与记录。
    if (hr == S_OK && sampler_state != nullptr && *sampler_state != nullptr)
    {
        ID3D11SamplerState *base = *sampler_state;
        const bool track = need_ps_set_samplers_hook() && eligible &&
                           !g_process_exiting.load(std::memory_order_acquire);
        std::lock_guard<std::mutex> lock(g_mutex);
        invalidate_fast_cache_locked(base);
        if (track)
        {
            ensure_record_locked(base, true);
        }
        else
        {
            const auto it = g_records.find(base);
            if (it != g_records.end() && !verify_record_identity_locked(base, it->second))
                g_records.erase(it);
        }
    }
    return hr;
}

void on_ps_set_samplers(
    ID3D11DeviceContext *context,
    UINT start_slot,
    UINT count,
    ID3D11SamplerState *const *samplers,
    PsSetSamplersFn orig_fn) noexcept
{
    if (orig_fn == nullptr)
        return;

    const std::uint32_t active_bucket = g_active_bucket.load(std::memory_order_relaxed);
    if (active_bucket == 0 || active_bucket >= k_bucket_count ||
        samplers == nullptr || count == 0 || count > k_max_sampler_slots ||
        g_process_exiting.load(std::memory_order_acquire))
    {
        orig_fn(context, start_slot, count, samplers);
        return;
    }

    ID3D11SamplerState *mapped[k_max_sampler_slots] {};
    bool any_replaced = false;
    for (UINT i = 0; i < count; ++i)
    {
        ID3D11SamplerState *base = samplers[i];
        if (base == nullptr)
        {
            mapped[i] = nullptr;
            continue;
        }
        ID3D11SamplerState *resolved = nullptr;
        if (!lookup_fast_cache(base, active_bucket, resolved))
            resolved = resolve_sampler_slow(base, active_bucket);
        mapped[i] = resolved;
        if (resolved != base)
            any_replaced = true;
    }

    orig_fn(context, start_slot, count, any_replaced ? mapped : samplers);
}

void detach_on_process_exit() noexcept
{
    g_process_exiting.store(true, std::memory_order_release);
    g_active_bucket.store(0, std::memory_order_relaxed);
    if (!g_mutex.try_lock())
        return;
    for (auto &kv : g_records)
    {
        if (kv.second != nullptr)
            kv.second->detach_variants_locked();
    }
    g_mutex.unlock();
}

#endif // !defined(SAMPLER_MIP_BIAS_NO_RUNTIME)

} // namespace sampler_mip_bias
