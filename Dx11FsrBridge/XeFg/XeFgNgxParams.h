#pragma once

// XeFgNgxParams.h —— 与 dlssg_to_xefg_intel_is_better.dll 精确对齐的 NGX ABI 与零堆分配参数表。
// 独立封装在 xefg_native 命名空间内，避免与 third_party/ngx 头文件符号冲突。

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <d3d12.h>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

struct ID3D11Resource;

namespace xefg_native
{

using NgxResult = std::uint32_t;
inline constexpr NgxResult kNgxResultSuccess = 0x1u;
inline constexpr NgxResult kNgxResultFail = 0xBAD00000u;
inline constexpr NgxResult kNgxResultFeatureNotSupported = 0xBAD00001u;
inline constexpr NgxResult kNgxResultInvalidParam = 0xBAD00005u;

enum NgxFeature : std::uint32_t
{
    kNgxFeatureFrameGeneration = 11u,
};

struct NgxHandle
{
    unsigned int Id;
};

struct NgxFeatureCommonInfo;

// MSVC x64 重载虚函数组按声明逆序排放 vtable 槽位（17 槽精确对齐 dlssg_to_xefg_intel_is_better.dll）：
//   Set 组 [0..7]: void*, ID3D12Resource*, ID3D11Resource*, int, unsigned int, double, float, unsigned long long
//   Get 组 [8..15]: 同顺序输出指针重载
//   槽 16 (+0x80): Reset()
struct NgxParameter
{
    virtual void Set(const char *InName, unsigned long long InValue) = 0;
    virtual void Set(const char *InName, float InValue) = 0;
    virtual void Set(const char *InName, double InValue) = 0;
    virtual void Set(const char *InName, unsigned int InValue) = 0;
    virtual void Set(const char *InName, int InValue) = 0;
    virtual void Set(const char *InName, ID3D11Resource *InValue) = 0;
    virtual void Set(const char *InName, ID3D12Resource *InValue) = 0;
    virtual void Set(const char *InName, void *InValue) = 0;

    virtual NgxResult Get(const char *InName, unsigned long long *OutValue) const = 0;
    virtual NgxResult Get(const char *InName, float *OutValue) const = 0;
    virtual NgxResult Get(const char *InName, double *OutValue) const = 0;
    virtual NgxResult Get(const char *InName, unsigned int *OutValue) const = 0;
    virtual NgxResult Get(const char *InName, int *OutValue) const = 0;
    virtual NgxResult Get(const char *InName, ID3D11Resource **OutValue) const = 0;
    virtual NgxResult Get(const char *InName, ID3D12Resource **OutValue) const = 0;
    virtual NgxResult Get(const char *InName, void **OutValue) const = 0;

    virtual void Reset() = 0;
};

// 128 槽单缓存行(64B)对齐开放寻址零堆分配哈希表：
// - 代际号(m_gen) O(1) Reset，固定 key 首帧建槽后百万帧零字符串拷贝；
// - 提供编译期 constexpr 预哈希 SetFast 热路径，同时 100% 维持外部 17 槽 NgxParameter vtable ABI。
class SimpleNgxParameter final : public NgxParameter
{
public:
    enum class Kind : std::uint8_t
    {
        None, U64, F32, F64, U32, I32, D11, D12, Ptr
    };

    struct Entry
    {
        std::uint32_t hash = 0;
        std::uint32_t active_gen = 0;
        const char *name_ptr = nullptr;
        union
        {
            unsigned long long u64;
            float f32;
            double f64;
            unsigned int u32;
            int i32;
            ID3D11Resource *d11;
            ID3D12Resource *d12;
            void *ptr;
        } v {};
        Kind kind = Kind::None;
        char key_buf[39] {};
    };
    static_assert(sizeof(Entry) == 64u, "SimpleNgxParameter::Entry should fit in one 64B cache line");

    static constexpr std::uint32_t kTableSize = 128u;
    static constexpr std::uint32_t kTableMask = kTableSize - 1u;

    static constexpr std::uint32_t hash_key_ct(const char *s) noexcept
    {
        std::uint32_t h = 2166136261u;
        for (std::size_t i = 0; s[i] != '\0'; ++i)
        {
            h ^= static_cast<unsigned char>(s[i]);
            h *= 16777619u;
        }
        return h ? h : 1u;
    }

    SimpleNgxParameter() { HardClear(); }

    // 编译期预哈希非虚热路径（供 XeFgSwapChain 每帧写入固定键，零运行时哈希与字符串拷贝）
    template <std::uint32_t Hash>
    inline void SetFast(const char *InName, unsigned int InValue) noexcept
    {
        if (!InName)
            return;
        if (Entry *e = find_or_insert_hashed(InName, Hash, true))
        {
            e->kind = Kind::U32;
            e->v.u32 = InValue;
        }
    }
    template <std::uint32_t Hash>
    inline void SetFast(const char *InName, float InValue) noexcept
    {
        if (!InName)
            return;
        if (Entry *e = find_or_insert_hashed(InName, Hash, true))
        {
            e->kind = Kind::F32;
            e->v.f32 = InValue;
        }
    }
    template <std::uint32_t Hash>
    inline void SetFast(const char *InName, ID3D12Resource *InValue) noexcept
    {
        if (!InName)
            return;
        if (Entry *e = find_or_insert_hashed(InName, Hash, true))
        {
            e->kind = Kind::D12;
            e->v.d12 = InValue;
        }
    }
    template <std::uint32_t Hash>
    inline void SetFast(const char *InName, void *InValue) noexcept
    {
        if (!InName)
            return;
        if (Entry *e = find_or_insert_hashed(InName, Hash, true))
        {
            e->kind = Kind::Ptr;
            e->v.ptr = InValue;
        }
    }

    void Set(const char *InName, unsigned long long InValue) override
    {
        if (!InName) return;
        if (Entry *e = find_or_insert(InName)) { e->kind = Kind::U64; e->v.u64 = InValue; }
    }
    void Set(const char *InName, float InValue) override
    {
        if (!InName) return;
        if (Entry *e = find_or_insert(InName)) { e->kind = Kind::F32; e->v.f32 = InValue; }
    }
    void Set(const char *InName, double InValue) override
    {
        if (!InName) return;
        if (Entry *e = find_or_insert(InName)) { e->kind = Kind::F64; e->v.f64 = InValue; }
    }
    void Set(const char *InName, unsigned int InValue) override
    {
        if (!InName) return;
        if (Entry *e = find_or_insert(InName)) { e->kind = Kind::U32; e->v.u32 = InValue; }
    }
    void Set(const char *InName, int InValue) override
    {
        if (!InName) return;
        if (Entry *e = find_or_insert(InName)) { e->kind = Kind::I32; e->v.i32 = InValue; }
    }
    void Set(const char *InName, ID3D11Resource *InValue) override
    {
        if (!InName) return;
        if (Entry *e = find_or_insert(InName)) { e->kind = Kind::D11; e->v.d11 = InValue; }
    }
    void Set(const char *InName, ID3D12Resource *InValue) override
    {
        if (!InName) return;
        if (Entry *e = find_or_insert(InName)) { e->kind = Kind::D12; e->v.d12 = InValue; }
    }
    void Set(const char *InName, void *InValue) override
    {
        if (!InName) return;
        if (Entry *e = find_or_insert(InName)) { e->kind = Kind::Ptr; e->v.ptr = InValue; }
    }

    NgxResult Get(const char *InName, unsigned long long *OutValue) const override
    {
        if (!InName || !OutValue) return kNgxResultInvalidParam;
        const Entry *e = find(InName);
        if (!e) return kNgxResultFail;
        switch (e->kind)
        {
        case Kind::U64: *OutValue = e->v.u64; return kNgxResultSuccess;
        case Kind::U32: *OutValue = e->v.u32; return kNgxResultSuccess;
        case Kind::I32: *OutValue = static_cast<unsigned long long>(e->v.i32); return kNgxResultSuccess;
        case Kind::F32: *OutValue = double_to_u64_safe(static_cast<double>(e->v.f32)); return kNgxResultSuccess;
        case Kind::F64: *OutValue = double_to_u64_safe(e->v.f64); return kNgxResultSuccess;
        default: return kNgxResultFail;
        }
    }

    NgxResult Get(const char *InName, float *OutValue) const override
    {
        if (!InName || !OutValue) return kNgxResultInvalidParam;
        const Entry *e = find(InName);
        if (!e) return kNgxResultFail;
        switch (e->kind)
        {
        case Kind::F32: *OutValue = e->v.f32; return kNgxResultSuccess;
        case Kind::F64: *OutValue = static_cast<float>(e->v.f64); return kNgxResultSuccess;
        case Kind::I32: *OutValue = static_cast<float>(e->v.i32); return kNgxResultSuccess;
        case Kind::U32: *OutValue = static_cast<float>(e->v.u32); return kNgxResultSuccess;
        case Kind::U64: *OutValue = static_cast<float>(e->v.u64); return kNgxResultSuccess;
        default: return kNgxResultFail;
        }
    }

    NgxResult Get(const char *InName, double *OutValue) const override
    {
        if (!InName || !OutValue) return kNgxResultInvalidParam;
        const Entry *e = find(InName);
        if (!e) return kNgxResultFail;
        switch (e->kind)
        {
        case Kind::F64: *OutValue = e->v.f64; return kNgxResultSuccess;
        case Kind::F32: *OutValue = static_cast<double>(e->v.f32); return kNgxResultSuccess;
        case Kind::I32: *OutValue = static_cast<double>(e->v.i32); return kNgxResultSuccess;
        case Kind::U32: *OutValue = static_cast<double>(e->v.u32); return kNgxResultSuccess;
        case Kind::U64: *OutValue = static_cast<double>(e->v.u64); return kNgxResultSuccess;
        default: return kNgxResultFail;
        }
    }

    NgxResult Get(const char *InName, unsigned int *OutValue) const override
    {
        if (!InName || !OutValue) return kNgxResultInvalidParam;
        const Entry *e = find(InName);
        if (!e) return kNgxResultFail;
        switch (e->kind)
        {
        case Kind::U32: *OutValue = e->v.u32; return kNgxResultSuccess;
        case Kind::I32: *OutValue = static_cast<unsigned int>(e->v.i32); return kNgxResultSuccess;
        case Kind::U64: *OutValue = static_cast<unsigned int>(e->v.u64); return kNgxResultSuccess;
        case Kind::F32: *OutValue = double_to_u32_safe(static_cast<double>(e->v.f32)); return kNgxResultSuccess;
        case Kind::F64: *OutValue = double_to_u32_safe(e->v.f64); return kNgxResultSuccess;
        default: return kNgxResultFail;
        }
    }

    NgxResult Get(const char *InName, int *OutValue) const override
    {
        if (!InName || !OutValue) return kNgxResultInvalidParam;
        const Entry *e = find(InName);
        if (!e) return kNgxResultFail;
        switch (e->kind)
        {
        case Kind::I32: *OutValue = e->v.i32; return kNgxResultSuccess;
        case Kind::U32: *OutValue = static_cast<int>(e->v.u32); return kNgxResultSuccess;
        case Kind::U64: *OutValue = static_cast<int>(e->v.u64); return kNgxResultSuccess;
        case Kind::F32: *OutValue = double_to_i32_safe(static_cast<double>(e->v.f32)); return kNgxResultSuccess;
        case Kind::F64: *OutValue = double_to_i32_safe(e->v.f64); return kNgxResultSuccess;
        default: return kNgxResultFail;
        }
    }

    NgxResult Get(const char *InName, ID3D11Resource **OutValue) const override
    {
        if (!InName || !OutValue) return kNgxResultInvalidParam;
        const Entry *e = find(InName);
        if (!e) return kNgxResultFail;
        if (e->kind == Kind::D11) { *OutValue = e->v.d11; return kNgxResultSuccess; }
        if (e->kind == Kind::Ptr) { *OutValue = static_cast<ID3D11Resource *>(e->v.ptr); return kNgxResultSuccess; }
        return kNgxResultFail;
    }

    NgxResult Get(const char *InName, ID3D12Resource **OutValue) const override
    {
        if (!InName || !OutValue) return kNgxResultInvalidParam;
        const Entry *e = find(InName);
        if (!e) return kNgxResultFail;
        if (e->kind == Kind::D12) { *OutValue = e->v.d12; return kNgxResultSuccess; }
        if (e->kind == Kind::Ptr) { *OutValue = static_cast<ID3D12Resource *>(e->v.ptr); return kNgxResultSuccess; }
        return kNgxResultFail;
    }

    NgxResult Get(const char *InName, void **OutValue) const override
    {
        if (!InName || !OutValue) return kNgxResultInvalidParam;
        const Entry *e = find(InName);
        if (!e) return kNgxResultFail;
        switch (e->kind)
        {
        case Kind::Ptr: *OutValue = e->v.ptr; return kNgxResultSuccess;
        case Kind::D12: *OutValue = static_cast<void *>(e->v.d12); return kNgxResultSuccess;
        case Kind::D11: *OutValue = static_cast<void *>(e->v.d11); return kNgxResultSuccess;
        default: return kNgxResultFail;
        }
    }

    void Reset() override
    {
        if (++m_gen == 0u || m_occupied_count >= 80u)
            HardClear();
    }

private:
    void HardClear() noexcept
    {
        m_used_lo = 0u;
        m_used_hi = 0u;
        m_occupied_count = 0u;
        m_gen = 1u;
    }

    static inline std::uint32_t hash_key(const char *s) noexcept
    {
        std::uint32_t h = 2166136261u;
        for (const unsigned char *p = reinterpret_cast<const unsigned char *>(s); *p; ++p)
        {
            h ^= *p;
            h *= 16777619u;
        }
        return h ? h : 1u;
    }

    inline bool is_used(std::uint32_t idx) const noexcept
    {
        return (idx < 64u) ? ((m_used_lo & (1ull << idx)) != 0u)
                           : ((m_used_hi & (1ull << (idx - 64u))) != 0u);
    }

    inline void mark_used(std::uint32_t idx) noexcept
    {
        if (idx < 64u)
            m_used_lo |= (1ull << idx);
        else
            m_used_hi |= (1ull << (idx - 64u));
        ++m_occupied_count;
    }

    static inline unsigned long long double_to_u64_safe(double d) noexcept
    {
        if (!std::isfinite(d) || d <= 0.0)
            return 0ull;
        if (d >= 18446744073709551616.0)
            return (std::numeric_limits<unsigned long long>::max)();
        return static_cast<unsigned long long>(d);
    }

    static inline unsigned int double_to_u32_safe(double d) noexcept
    {
        if (!std::isfinite(d) || d <= 0.0)
            return 0u;
        if (d >= static_cast<double>((std::numeric_limits<unsigned int>::max)()))
            return (std::numeric_limits<unsigned int>::max)();
        return static_cast<unsigned int>(d);
    }

    static inline int double_to_i32_safe(double d) noexcept
    {
        if (!std::isfinite(d))
            return 0;
        if (d >= static_cast<double>((std::numeric_limits<int>::max)()))
            return (std::numeric_limits<int>::max)();
        if (d <= static_cast<double>((std::numeric_limits<int>::min)()))
            return (std::numeric_limits<int>::min)();
        return static_cast<int>(d);
    }

    inline bool key_match(const Entry &e, std::uint32_t h, const char *name) const noexcept
    {
        if (e.hash != h)
            return false;
        if (e.name_ptr != nullptr && e.name_ptr == name)
            return true;
        // 完整 32 位 FNV-1a 哈希已匹配；对长度 < 39 的键精确匹配至 '\0'，对超长键匹配 38 字节前缀 + 完整哈希。
        return std::strncmp(e.key_buf, name, sizeof(e.key_buf) - 1u) == 0;
    }

    Entry *find_or_insert_hashed(const char *name, std::uint32_t h, bool is_literal) noexcept
    {
        std::uint32_t idx = h & kTableMask;
        for (std::uint32_t probe = 0; probe < kTableSize; ++probe)
        {
            Entry &e = m_entries[idx];
            if (!is_used(idx))
            {
                mark_used(idx);
                e.hash = h;
                e.active_gen = m_gen;
                e.name_ptr = is_literal ? name : nullptr;
                std::size_t n = 0;
                while (n + 1 < sizeof(e.key_buf) && name[n] != '\0')
                {
                    e.key_buf[n] = name[n];
                    ++n;
                }
                e.key_buf[n] = '\0';
                e.kind = Kind::None;
                return &e;
            }
            if (key_match(e, h, name))
            {
                e.active_gen = m_gen;
                if (is_literal && e.name_ptr == nullptr)
                    e.name_ptr = name;
                return &e;
            }
            idx = (idx + 1u) & kTableMask;
        }
        return nullptr;
    }

    Entry *find_or_insert(const char *name) noexcept
    {
        return find_or_insert_hashed(name, hash_key(name), false);
    }

    const Entry *find(const char *name) const noexcept
    {
        const std::uint32_t h = hash_key(name);
        std::uint32_t idx = h & kTableMask;
        for (std::uint32_t probe = 0; probe < kTableSize; ++probe)
        {
            if (!is_used(idx)) return nullptr;
            const Entry &e = m_entries[idx];
            if (key_match(e, h, name))
                return (e.active_gen == m_gen) ? &e : nullptr;
            idx = (idx + 1u) & kTableMask;
        }
        return nullptr;
    }

    std::uint64_t m_used_lo = 0;
    std::uint64_t m_used_hi = 0;
    std::uint32_t m_gen = 1u;
    std::uint32_t m_occupied_count = 0u;
    alignas(64) Entry m_entries[kTableSize] {};
};

#define XEFG_NGX_SET_FAST(params, key_lit, val)                                                \
    do                                                                                         \
    {                                                                                          \
        static_assert(sizeof(key_lit) <= sizeof(::xefg_native::SimpleNgxParameter::Entry::key_buf), \
                      "XEFG_NGX_SET_FAST key_lit exceeds Entry::key_buf");                     \
        (params).SetFast<::xefg_native::SimpleNgxParameter::hash_key_ct(key_lit)>((key_lit), (val)); \
    } while (0)

inline bool is_valid_float_const(float v) noexcept
{
    return std::isfinite(v) && v > -1e30f && v < 1e30f;
}

template <typename Extent>
inline bool is_valid_subrect(const Extent &ext, std::uint64_t tex_w, std::uint32_t tex_h) noexcept
{
    if (ext.width == 0u || ext.height == 0u)
        return false;
    return static_cast<std::uint64_t>(ext.left) + static_cast<std::uint64_t>(ext.width) <= tex_w &&
           static_cast<std::uint64_t>(ext.top) + static_cast<std::uint64_t>(ext.height) <= static_cast<std::uint64_t>(tex_h);
}

// 2026-12-30（横移时生成帧位移不足）：Streamline 的比例把原始运动转换为 UV，
// dlssg-to-xefg 的 FrameGenerator.cpp（build-34）按运动图像素读取 MvecScale。
// 例如 2560×1440 输入的 1/2560 应还原为 1，即使输出宽度是 3840。抖动已是像素。
// 延至此处再检查常量，让缺省的 1 保持像素单位，避免误乘宽高。
template <typename Extent>
inline void set_motion_params(SimpleNgxParameter &params, const Extent &ext,
                              const D3D12_RESOURCE_DESC &desc, bool has_constants,
                              float scale_x, float scale_y) noexcept
{
    const bool valid = is_valid_subrect(ext, desc.Width, desc.Height);
    const float width = static_cast<float>(valid ? ext.width : desc.Width);
    const float height = static_cast<float>(valid ? ext.height : desc.Height);
    const float x = has_constants && is_valid_float_const(scale_x) ? scale_x * width : 1.0f;
    const float y = has_constants && is_valid_float_const(scale_y) ? scale_y * height : 1.0f;
    XEFG_NGX_SET_FAST(params, "DLSSG.MvecScaleX", x);
    XEFG_NGX_SET_FAST(params, "DLSSG.MvecScaleY", y);
    if (valid)
    {
        XEFG_NGX_SET_FAST(params, "DLSSG.MVecsSubrectBaseX", ext.left);
        XEFG_NGX_SET_FAST(params, "DLSSG.MVecsSubrectBaseY", ext.top);
        XEFG_NGX_SET_FAST(params, "DLSSG.MVecsSubrectWidth", ext.width);
        XEFG_NGX_SET_FAST(params, "DLSSG.MVecsSubrectHeight", ext.height);
    }
}

inline bool is_valid_vec3_const(const float v[3], bool require_non_zero) noexcept
{
    if (!is_valid_float_const(v[0]) || !is_valid_float_const(v[1]) || !is_valid_float_const(v[2]))
        return false;
    if (require_non_zero && v[0] == 0.0f && v[1] == 0.0f && v[2] == 0.0f)
        return false;
    return true;
}

template <typename Mat4x4>
inline bool is_identity_matrix_4x4(const Mat4x4 &m) noexcept
{
    for (int r = 0; r < 4; ++r)
    {
        const float vals[4] = { m.row[r].x, m.row[r].y, m.row[r].z, m.row[r].w };
        for (int c = 0; c < 4; ++c)
        {
            const float expected = (r == c) ? 1.0f : 0.0f;
            if (vals[c] != expected)
                return false;
        }
    }
    return true;
}

// NgxDlssG::build_constants 在 cur_cam.valid==false 时填入原点 + 单位正交基；
// 配合 cameraViewToClip==I_4 可精确识别无效相机回退，避免给上游 GetViewMatrix() 传入假单位视图矩阵。
inline bool is_default_identity_camera_pose(const float pos[3], const float right[3],
                                            const float up[3], const float fwd[3]) noexcept
{
    return pos[0] == 0.0f && pos[1] == 0.0f && pos[2] == 0.0f &&
           right[0] == 1.0f && right[1] == 0.0f && right[2] == 0.0f &&
           up[0] == 0.0f && up[1] == 1.0f && up[2] == 0.0f &&
           fwd[0] == 0.0f && fwd[1] == 0.0f && fwd[2] == 1.0f;
}

// 与上游 dlssg-to-xefg FrameGenerator.cpp 保持一致的资源状态契约：
// EvaluateFeature 调用前 Backbuffer=NON_PIXEL_SHADER_RESOURCE、Depth/MVecs/HUDLess=COPY_DEST、
// OutputInterpolated=UNORDERED_ACCESS，且上游调用结束后显式恢复至这三组状态。
inline constexpr D3D12_RESOURCE_STATES kXeFgEvalBackbufferState =
    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
inline constexpr D3D12_RESOURCE_STATES kXeFgEvalInputState =
    D3D12_RESOURCE_STATE_COPY_DEST;
inline constexpr D3D12_RESOURCE_STATES kXeFgEvalOutputState =
    D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

struct EvalBarrierPair
{
    ID3D12Resource *res = nullptr;
    D3D12_RESOURCE_STATES before = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES after = D3D12_RESOURCE_STATE_COMMON;
};

struct EvalBarrierPlan
{
    EvalBarrierPair items[5] {};
    std::uint32_t count = 0u;
    bool has_state_conflict = false;
};

// 当可选的 HUDLess 与目标状态不同的 Backbuffer (NON_PIXEL_SHADER_RESOURCE) 或
// OutputInterpolated (UNORDERED_ACCESS) 发生指针别名冲突时，跳过 HUDLess 标签以避免
// 上游按 COPY_DEST 读取时出现 D3D12 状态失配（与 Depth/MVecs 同为 COPY_DEST 则不冲突）。
inline ID3D12Resource *sanitize_eval_hudless(
    ID3D12Resource *hudless,
    ID3D12Resource *backbuffer,
    ID3D12Resource *const *outputs,
    std::uint32_t output_count) noexcept
{
    if (!hudless)
        return nullptr;
    if (hudless == backbuffer)
        return nullptr;
    if (outputs)
    {
        for (std::uint32_t i = 0u; i < output_count; ++i)
        {
            if (hudless == outputs[i])
                return nullptr;
        }
    }
    return hudless;
}

// 规划单次 EvaluateFeature 命令列表内成对的进入/退出状态屏障（自动同状态指针去重、跳过 before==after；
// 若同一指针被要求转换到不同目标状态，保留先到者并置位 has_state_conflict 供调用方/测试显式观测）。
// 仅首子帧（is_first_subframe==true，即 MultiFrameIndex==1）会由上游读取 Depth/MVecs/HUDLess。
inline EvalBarrierPlan build_eval_barriers(
    bool is_first_subframe,
    ID3D12Resource *backbuffer,
    ID3D12Resource *output,
    ID3D12Resource *depth, D3D12_RESOURCE_STATES depth_state,
    ID3D12Resource *mvecs, D3D12_RESOURCE_STATES mvecs_state,
    ID3D12Resource *hudless, D3D12_RESOURCE_STATES hudless_state) noexcept
{
    EvalBarrierPlan plan {};
    ID3D12Resource *seen[5] {};
    D3D12_RESOURCE_STATES seen_after[5] {};
    std::uint32_t seen_count = 0u;

    auto add = [&](ID3D12Resource *res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept
    {
        if (!res)
            return;
        for (std::uint32_t k = 0; k < seen_count; ++k)
        {
            if (seen[k] == res)
            {
                if (seen_after[k] != after)
                    plan.has_state_conflict = true;
                return;
            }
        }
        if (seen_count < 5u)
        {
            seen[seen_count] = res;
            seen_after[seen_count] = after;
            ++seen_count;
        }
        if (before != after && plan.count < 5u)
            plan.items[plan.count++] = { res, before, after };
    };

    add(backbuffer, D3D12_RESOURCE_STATE_COMMON, kXeFgEvalBackbufferState);
    add(output, D3D12_RESOURCE_STATE_COMMON, kXeFgEvalOutputState);
    if (is_first_subframe)
    {
        add(depth, depth_state, kXeFgEvalInputState);
        add(mvecs, mvecs_state, kXeFgEvalInputState);
        add(hudless, hudless_state, kXeFgEvalInputState);
    }
    return plan;
}

// 2026-12-31（恢复 XeFG 场景切换检测）：dlssg-to-xefg 的 GetViewMatrix() 读取
// DLSSG.CameraPos/Right/Up/Fwd (X/Y/Z)，若 CameraFwd 全零则直接禁用 XeFG 的场景切换检测。
inline bool set_camera_pose_params(SimpleNgxParameter &params,
                                   const float pos[3], const float right[3],
                                   const float up[3], const float fwd[3]) noexcept
{
    if (!is_valid_vec3_const(pos, false) ||
        !is_valid_vec3_const(right, true) ||
        !is_valid_vec3_const(up, true) ||
        !is_valid_vec3_const(fwd, true))
        return false;

    XEFG_NGX_SET_FAST(params, "DLSSG.CameraPosX", pos[0]);
    XEFG_NGX_SET_FAST(params, "DLSSG.CameraPosY", pos[1]);
    XEFG_NGX_SET_FAST(params, "DLSSG.CameraPosZ", pos[2]);
    XEFG_NGX_SET_FAST(params, "DLSSG.CameraRightX", right[0]);
    XEFG_NGX_SET_FAST(params, "DLSSG.CameraRightY", right[1]);
    XEFG_NGX_SET_FAST(params, "DLSSG.CameraRightZ", right[2]);
    XEFG_NGX_SET_FAST(params, "DLSSG.CameraUpX", up[0]);
    XEFG_NGX_SET_FAST(params, "DLSSG.CameraUpY", up[1]);
    XEFG_NGX_SET_FAST(params, "DLSSG.CameraUpZ", up[2]);
    XEFG_NGX_SET_FAST(params, "DLSSG.CameraFwdX", fwd[0]);
    XEFG_NGX_SET_FAST(params, "DLSSG.CameraFwdY", fwd[1]);
    XEFG_NGX_SET_FAST(params, "DLSSG.CameraFwdZ", fwd[2]);
    return true;
}

// 与标准 NGX C ABI（参考 Ngx12Backend.cpp PFN_NGX12_Init_Ext）严格一致：
// 第 4 参为 InSDKVersion，第 5 参为 InFeatureInfo。
using PFN_NgxD3D12InitExt = NgxResult (*)(
    unsigned long long InApplicationId,
    const wchar_t *InApplicationDataPath,
    ID3D12Device *InDevice,
    std::uint32_t InSDKVersion,
    const NgxFeatureCommonInfo *InFeatureInfo);

using PFN_NgxD3D12Shutdown1 = NgxResult (*)(ID3D12Device *InDevice);
using PFN_NgxD3D12CreateFeature = NgxResult (*)(
    ID3D12GraphicsCommandList *InCmdList,
    NgxFeature InFeatureID,
    NgxParameter *InParameters,
    NgxHandle **OutHandle);
using PFN_NgxD3D12ReleaseFeature = NgxResult (*)(NgxHandle *InHandle);
using PFN_NgxD3D12EvaluateFeature = NgxResult (*)(
    ID3D12GraphicsCommandList *InCmdList,
    const NgxHandle *InFeatureHandle,
    const NgxParameter *InParameters,
    void *InCallback);

struct XeFgNgxApi
{
    HMODULE xess_module = nullptr;
    HMODULE module = nullptr;
    PFN_NgxD3D12InitExt Init_Ext = nullptr;
    PFN_NgxD3D12Shutdown1 Shutdown1 = nullptr;
    PFN_NgxD3D12CreateFeature CreateFeature = nullptr;
    PFN_NgxD3D12ReleaseFeature ReleaseFeature = nullptr;
    PFN_NgxD3D12EvaluateFeature EvaluateFeature = nullptr;
    bool initialized = false;
};

} // namespace xefg_native
