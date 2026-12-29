// Ngx12BackendTest.cpp —— D3D12 NGX 后端 `Ngx12Backend` 纯逻辑层的零依赖单测。
//
// 为什么要有它：`Ngx12Backend.h` 的纯逻辑层决定 D3D12 共享颜色池格式、超分/超采样输出尺寸、
// 池重建判据、CreateFeature 失败重试与预设钳制 —— 这些判据在真实 GPU 上出错只表现为
// 「黑屏 / 错图 / 静默回落原生 / 每帧卡顿」，在无 GPU / 无 NGX 头的单测里必须由穷举断言钉死。
// 本 target 只 include `Ngx12Backend.h` 的纯逻辑段（零 D3D / Win32 / NGX / 全局），
// 因此 NGX OFF 构型同样构建并通过。
//
// oracle 独立性：期望值按 DXGI 格式号与设计约定手抄，不调用被测函数反推期望。

#include "Ngx12Backend.h"

#include <cstdio>

using namespace ngx12;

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
} // namespace

// ---- typed_d12_color_format：同族映射 + 不支持格式返回 0 ----
static void test_typed_d12_color_format()
{
    // R10G10B10A2 族
    CHECK_EQ(typed_d12_color_format(23u), 24u); // TYPELESS -> UNORM
    CHECK_EQ(typed_d12_color_format(24u), 24u);
    // R8G8B8A8 族
    CHECK_EQ(typed_d12_color_format(27u), 28u);
    CHECK_EQ(typed_d12_color_format(28u), 28u);
    CHECK_EQ(typed_d12_color_format(29u), 28u); // SRGB -> UNORM
    // B8G8R8A8 族
    CHECK_EQ(typed_d12_color_format(90u), 87u);
    CHECK_EQ(typed_d12_color_format(87u), 87u);
    CHECK_EQ(typed_d12_color_format(91u), 87u); // SRGB -> UNORM
    // R16G16B16A16 族
    CHECK_EQ(typed_d12_color_format(9u), 10u);
    CHECK_EQ(typed_d12_color_format(10u), 10u);
    CHECK_EQ(typed_d12_color_format(11u), 11u); // NgxMvPrecisionUpgrade=1 升格后的 16-bit 颜色池
    // R11G11B10_FLOAT
    CHECK_EQ(typed_d12_color_format(26u), 26u);

    // 不支持的格式（0 / 深度格式 / R32 / R16G16 / 非法值）一律返回 0
    static const std::uint32_t kInvalid[] = { 0u, 1u, 2u, 34u, 40u, 41u, 45u, 61u, 0xFFFFFFFFu };
    for (std::uint32_t fmt : kInvalid)
        CHECK_EQ(typed_d12_color_format(fmt), 0u);
}

// ---- resolve_pool_formats：PQ 链固定 FP16，否则按同族映射并拒绝任一不支持 ----
static void test_resolve_pool_formats()
{
    // PQ 线性链激活：无论输入格式为何，color/output 统一为 R16G16B16A16_FLOAT(10)
    static const std::uint32_t kAny[] = { 0u, 24u, 28u, 87u, 10u, 999u, 0xFFFFFFFFu };
    for (std::uint32_t c : kAny)
    {
        for (std::uint32_t o : kAny)
        {
            const PoolFormatResult r = resolve_pool_formats(c, o, true);
            CHECK(r.ok);
            CHECK_EQ(r.color_d12_fmt, 10u);
            CHECK_EQ(r.output_d12_fmt, 10u);
        }
    }

    // PQ 链未激活：各自同族映射
    {
        const PoolFormatResult r = resolve_pool_formats(23u, 24u, false);
        CHECK(r.ok);
        CHECK_EQ(r.color_d12_fmt, 24u);
        CHECK_EQ(r.output_d12_fmt, 24u);
    }
    {
        const PoolFormatResult r = resolve_pool_formats(28u, 87u, false);
        CHECK(r.ok);
        CHECK_EQ(r.color_d12_fmt, 28u);
        CHECK_EQ(r.output_d12_fmt, 87u);
    }
    {
        const PoolFormatResult r = resolve_pool_formats(29u, 91u, false);
        CHECK(r.ok);
        CHECK_EQ(r.color_d12_fmt, 28u);
        CHECK_EQ(r.output_d12_fmt, 87u);
    }
    {
        const PoolFormatResult r = resolve_pool_formats(9u, 26u, false);
        CHECK(r.ok);
        CHECK_EQ(r.color_d12_fmt, 10u);
        CHECK_EQ(r.output_d12_fmt, 26u);
    }
    {
        // NgxMvPrecisionUpgrade=1 升格后的 16-bit 颜色池 + 原生 23 输出池
        const PoolFormatResult r = resolve_pool_formats(11u, 23u, false);
        CHECK(r.ok);
        CHECK_EQ(r.color_d12_fmt, 11u);
        CHECK_EQ(r.output_d12_fmt, 24u);
    }
    {
        // PQ 线性链激活时无论输入格式为何，统一 FP16(10)
        const PoolFormatResult r = resolve_pool_formats(11u, 23u, true);
        CHECK(r.ok);
        CHECK_EQ(r.color_d12_fmt, 10u);
        CHECK_EQ(r.output_d12_fmt, 10u);
    }

    // 任一方向不支持 ⇒ 整帧 fail-open（ok=false 且两字段为 0）
    struct BadPair
    {
        std::uint32_t c;
        std::uint32_t o;
    };
    static const BadPair kBad[] = {
        { 0u, 24u }, { 24u, 0u }, { 24u, 41u }, { 34u, 28u }, { 28u, 45u },
        { 0xFFFFFFFFu, 24u }, { 24u, 0xFFFFFFFFu }, { 0u, 0u },
    };
    for (const BadPair &p : kBad)
    {
        const PoolFormatResult r = resolve_pool_formats(p.c, p.o, false);
        CHECK(!r.ok);
        CHECK_EQ(r.color_d12_fmt, 0u);
        CHECK_EQ(r.output_d12_fmt, 0u);
    }
}

// ---- compute_upscale_dims：放大 / 原生 / 超采样 / 非对称 + 零尺寸守卫 ----
static void test_compute_upscale_dims()
{
    // 放大：输出 = display
    {
        const UpscaleDims d = compute_upscale_dims(960u, 540u, 1920u, 1080u);
        CHECK_EQ(d.uw, 1920u);
        CHECK_EQ(d.uh, 1080u);
        CHECK(!d.downsample_needed);
    }
    // 原生分辨率：输出 = display
    {
        const UpscaleDims d = compute_upscale_dims(1920u, 1080u, 1920u, 1080u);
        CHECK_EQ(d.uw, 1920u);
        CHECK_EQ(d.uh, 1080u);
        CHECK(!d.downsample_needed);
    }
    // 超采样 AA：先按 render 尺寸输出，再下采样到 display
    {
        const UpscaleDims d = compute_upscale_dims(3840u, 2160u, 1920u, 1080u);
        CHECK_EQ(d.uw, 3840u);
        CHECK_EQ(d.uh, 2160u);
        CHECK(d.downsample_needed);
    }
    // 非对称：宽超采样 + 高放大
    {
        const UpscaleDims d = compute_upscale_dims(3840u, 540u, 1920u, 1080u);
        CHECK_EQ(d.uw, 3840u);
        CHECK_EQ(d.uh, 1080u);
        CHECK(d.downsample_needed);
    }
    // 非对称：宽放大 + 高超采样
    {
        const UpscaleDims d = compute_upscale_dims(960u, 2160u, 1920u, 1080u);
        CHECK_EQ(d.uw, 1920u);
        CHECK_EQ(d.uh, 2160u);
        CHECK(d.downsample_needed);
    }
    // 零尺寸守卫：任一维为 0 ⇒ 全 0 且不要求下采样
    struct ZeroCase
    {
        std::uint32_t rw, rh, dw, dh;
    };
    static const ZeroCase kZero[] = {
        { 0u, 540u, 1920u, 1080u }, { 960u, 0u, 1920u, 1080u },
        { 960u, 540u, 0u, 1080u },  { 960u, 540u, 1920u, 0u },
        { 0u, 0u, 0u, 0u },
    };
    for (const ZeroCase &z : kZero)
    {
        const UpscaleDims d = compute_upscale_dims(z.rw, z.rh, z.dw, z.dh);
        CHECK_EQ(d.uw, 0u);
        CHECK_EQ(d.uh, 0u);
        CHECK(!d.downsample_needed);
    }
}

// ---- same_pool_key：11 个字段逐个敏感（漏一字段 = 该重建时不重建）----
static void test_same_pool_key()
{
    PoolKey base {};
    base.rw = 960u;
    base.rh = 540u;
    base.uw = 1920u;
    base.uh = 1080u;
    base.dw = 1920u;
    base.dh = 1080u;
    base.color_fmt = 24u;
    base.output_fmt = 24u;
    base.pq_linear = false;
    base.use_reactive = false;
    base.downsample_needed = false;

    CHECK(same_pool_key(base, base));
    {
        PoolKey b = base;
        CHECK(same_pool_key(base, b));
    }

    // 逐字段变异（每个字段独立触发 false）
    { PoolKey k = base; k.rw = 961u; CHECK(!same_pool_key(base, k)); }
    { PoolKey k = base; k.rh = 541u; CHECK(!same_pool_key(base, k)); }
    { PoolKey k = base; k.uw = 1921u; CHECK(!same_pool_key(base, k)); }
    { PoolKey k = base; k.uh = 1081u; CHECK(!same_pool_key(base, k)); }
    { PoolKey k = base; k.dw = 1921u; CHECK(!same_pool_key(base, k)); }
    { PoolKey k = base; k.dh = 1081u; CHECK(!same_pool_key(base, k)); }
    { PoolKey k = base; k.color_fmt = 28u; CHECK(!same_pool_key(base, k)); }
    { PoolKey k = base; k.output_fmt = 87u; CHECK(!same_pool_key(base, k)); }
    { PoolKey k = base; k.pq_linear = true; CHECK(!same_pool_key(base, k)); }
    { PoolKey k = base; k.use_reactive = true; CHECK(!same_pool_key(base, k)); }
    { PoolKey k = base; k.downsample_needed = true; CHECK(!same_pool_key(base, k)); }
}

// ---- is_r10g10b10a2_family：仅 23 / 24 ----
static void test_is_r10g10b10a2_family()
{
    CHECK(is_r10g10b10a2_family(23u));
    CHECK(is_r10g10b10a2_family(24u));
    static const std::uint32_t kOthers[] = { 0u, 22u, 25u, 28u, 10u, 87u, 0xFFFFFFFFu };
    for (std::uint32_t fmt : kOthers)
        CHECK(!is_r10g10b10a2_family(fmt));
}

// ---- is_retry_eligible_rc：仅 UnsupportedParameter(0xBAD00010) ----
static void test_is_retry_eligible_rc()
{
    CHECK(is_retry_eligible_rc(0xBAD00010u));
    static const std::uint32_t kOthers[] = { 0u, 1u, 0xBAD00001u, 0xBAD0000Bu, 0xBAD00011u, 0xFFFFFFFFu };
    for (std::uint32_t rc : kOthers)
        CHECK(!is_retry_eligible_rc(rc));
}

// ---- clamp_render_preset：仅 0 与 5..15 合法，其余回退 0 ----
static void test_clamp_render_preset()
{
    CHECK_EQ(clamp_render_preset(0), 0);
    for (int v = 5; v <= 15; ++v)
        CHECK_EQ(clamp_render_preset(v), v);
    static const int kInvalid[] = { 1, 2, 3, 4, 16, -1, 100, -100000, 100000 };
    for (int v : kInvalid)
        CHECK_EQ(clamp_render_preset(v), 0);
}

// ---- should_retry_create：创建失败锁存与重试判据 ----
static void test_should_retry_create()
{
    PoolKey base {};
    base.rw = 960u;
    base.rh = 540u;
    base.uw = 1920u;
    base.uh = 1080u;
    base.dw = 1920u;
    base.dh = 1080u;
    base.color_fmt = 24u;
    base.output_fmt = 24u;
    base.pq_linear = false;
    base.use_reactive = false;
    base.downsample_needed = false;

    PoolKey key_changed = base;
    key_changed.rw = 961u;

    // 从未失败：无论时间/键/标志如何均允许创建
    CHECK(should_retry_create(false, false, base, 0x10u, base, 0x10u, 1000u, 1000u));
    CHECK(should_retry_create(false, true, base, 0x10u, base, 0x10u, 5000u, 100u));
    CHECK(should_retry_create(false, true, base, 0x10u, key_changed, 0x20u, 0u, 0u));

    // 非可重试失败：相同 key/flags 永不放行（即使已过 2000ms）
    CHECK(!should_retry_create(true, false, base, 0x10u, base, 0x10u, 1000u, 1000u));
    CHECK(!should_retry_create(true, false, base, 0x10u, base, 0x10u, 1000u, 3000u));
    CHECK(!should_retry_create(true, false, base, 0x10u, base, 0x10u, 1000u, 100000u));
    // 非可重试失败：key 或 flags 变化立即放行（不要求时间间隔）
    CHECK(should_retry_create(true, false, base, 0x10u, key_changed, 0x10u, 1000u, 1000u));
    CHECK(should_retry_create(true, false, base, 0x10u, base, 0x11u, 1000u, 1000u));
    CHECK(should_retry_create(true, false, base, 0x10u, key_changed, 0x11u, 1000u, 500u));

    // 可重试失败：相同 key/flags 任何时刻都不放行
    CHECK(!should_retry_create(true, true, base, 0x10u, base, 0x10u, 1000u, 1000u));
    CHECK(!should_retry_create(true, true, base, 0x10u, base, 0x10u, 1000u, 3000u));
    CHECK(!should_retry_create(true, true, base, 0x10u, base, 0x10u, 1000u, 100000u));
    // 可重试失败：key 变化 + 间隔 < 2000ms 不放行，== 2000ms 放行
    CHECK(!should_retry_create(true, true, base, 0x10u, key_changed, 0x10u, 1000u, 1000u));
    CHECK(!should_retry_create(true, true, base, 0x10u, key_changed, 0x10u, 1000u, 2999u));
    CHECK(should_retry_create(true, true, base, 0x10u, key_changed, 0x10u, 1000u, 3000u));
    CHECK(should_retry_create(true, true, base, 0x10u, key_changed, 0x10u, 1000u, 5000u));
    // 可重试失败：flags 变化 + 间隔 < 2000ms 不放行，>= 2000ms 放行
    CHECK(!should_retry_create(true, true, base, 0x10u, base, 0x11u, 1000u, 2999u));
    CHECK(should_retry_create(true, true, base, 0x10u, base, 0x11u, 1000u, 3000u));
    CHECK(should_retry_create(true, true, base, 0x10u, base, 0x11u, 1000u, 9000u));
    // 时钟回绕/倒退（now < fail_tick）不放行
    CHECK(!should_retry_create(true, true, base, 0x10u, key_changed, 0x10u, 5000u, 100u));
    CHECK(!should_retry_create(true, true, base, 0x10u, key_changed, 0x10u, 5000u, 4999u));
    // 自定义最小间隔
    CHECK(!should_retry_create(true, true, base, 0x10u, key_changed, 0x10u, 1000u, 5999u, 5000u));
    CHECK(should_retry_create(true, true, base, 0x10u, key_changed, 0x10u, 1000u, 6000u, 5000u));
    CHECK(should_retry_create(true, true, base, 0x10u, key_changed, 0x10u, 1000u, 1000u, 0u));
    CHECK(!should_retry_create(true, true, base, 0x10u, key_changed, 0x10u, 1000u, 999u, 0u));

    // ---- 11 参调用：SR 渲染预设纳入重试键（§45 / TODO-NGX 5.2） ----
    // 可重试失败：仅改 SR 预设（0->11 / 11->13 / 12->0）在 1999ms 阻塞，2000ms 及以后放行
    CHECK(!should_retry_create(true, true, base, 0x10u, base, 0x10u, 1000u, 1000u, 2000u, 0, 11));
    CHECK(!should_retry_create(true, true, base, 0x10u, base, 0x10u, 1000u, 2999u, 2000u, 0, 11));
    CHECK(should_retry_create(true, true, base, 0x10u, base, 0x10u, 1000u, 3000u, 2000u, 0, 11));
    CHECK(should_retry_create(true, true, base, 0x10u, base, 0x10u, 1000u, 5000u, 2000u, 0, 11));
    CHECK(!should_retry_create(true, true, base, 0x10u, base, 0x10u, 1000u, 2999u, 2000u, 11, 13));
    CHECK(should_retry_create(true, true, base, 0x10u, base, 0x10u, 1000u, 3000u, 2000u, 11, 13));
    CHECK(!should_retry_create(true, true, base, 0x10u, base, 0x10u, 1000u, 2999u, 2000u, 12, 0));
    CHECK(should_retry_create(true, true, base, 0x10u, base, 0x10u, 1000u, 3000u, 2000u, 12, 0));

    // 非可重试失败：仅改预设在 60000ms 后仍阻塞；改 key 或 flags 仍立即放行
    CHECK(!should_retry_create(true, false, base, 0x10u, base, 0x10u, 1000u, 61000u, 2000u, 0, 11));
    CHECK(!should_retry_create(true, false, base, 0x10u, base, 0x10u, 1000u, 61000u, 2000u, 11, 13));
    CHECK(should_retry_create(true, false, base, 0x10u, key_changed, 0x10u, 1000u, 1000u, 2000u, 11, 11));
    CHECK(should_retry_create(true, false, base, 0x10u, base, 0x11u, 1000u, 1000u, 2000u, 11, 11));

    // 三者均不变（含非法值 99/-1/4/16 与 0 钳制等价）长期阻塞
    CHECK(!should_retry_create(true, true, base, 0x10u, base, 0x10u, 1000u, 100000u, 2000u, 11, 11));
    CHECK(!should_retry_create(true, true, base, 0x10u, base, 0x10u, 1000u, 100000u, 2000u, 0, 99));
    CHECK(!should_retry_create(true, true, base, 0x10u, base, 0x10u, 1000u, 100000u, 2000u, 99, -1));
    CHECK(!should_retry_create(true, true, base, 0x10u, base, 0x10u, 1000u, 100000u, 2000u, 4, 16));
    CHECK(!should_retry_create(true, true, base, 0x10u, base, 0x10u, 1000u, 100000u, 2000u, 16, 0));

    // 仅改预设 + 时钟回退（now_ms < fail_tick_ms）阻塞
    CHECK(!should_retry_create(true, true, base, 0x10u, base, 0x10u, 5000u, 100u, 2000u, 0, 11));
    CHECK(!should_retry_create(true, true, base, 0x10u, base, 0x10u, 5000u, 4999u, 2000u, 11, 13));

    // 仅改预设 + 自定义 min_interval_ms（5000 / 0 与回退边界）
    CHECK(!should_retry_create(true, true, base, 0x10u, base, 0x10u, 1000u, 5999u, 5000u, 11, 13));
    CHECK(should_retry_create(true, true, base, 0x10u, base, 0x10u, 1000u, 6000u, 5000u, 11, 13));
    CHECK(should_retry_create(true, true, base, 0x10u, base, 0x10u, 1000u, 1000u, 0u, 11, 13));
    CHECK(!should_retry_create(true, true, base, 0x10u, base, 0x10u, 1000u, 999u, 0u, 11, 13));
}

// ---- CreateFailLatch：封装锁存、归一化存储、单快照生命周期与 reset ----
static void test_create_fail_latch_and_preset_snapshot()
{
    PoolKey base {};
    base.rw = 960u;
    base.rh = 540u;
    base.uw = 1920u;
    base.uh = 1080u;
    base.dw = 1920u;
    base.dh = 1080u;
    base.color_fmt = 24u;
    base.output_fmt = 24u;
    base.pq_linear = false;
    base.use_reactive = false;
    base.downsample_needed = false;

    PoolKey key_changed = base;
    key_changed.rw = 961u;

    // 初始默认态允许创建
    CreateFailLatch latch {};
    CHECK(!latch.failed);
    CHECK(latch.retryable);
    CHECK_EQ(latch.render_preset, 0);
    CHECK(latch.allow_retry(base, 0x10u, 0, 1000u));
    CHECK(latch.allow_retry(base, 0x10u, 15, 0u));

    // record 规范化存储非法预设，并与 0/-1/4/16 等价阻塞
    latch.record(base, 0x10u, 99, true, 1000u);
    CHECK(latch.failed);
    CHECK(latch.retryable);
    CHECK_EQ(latch.render_preset, 0);
    CHECK(!latch.allow_retry(base, 0x10u, 0, 100000u));
    CHECK(!latch.allow_retry(base, 0x10u, -1, 100000u));
    CHECK(!latch.allow_retry(base, 0x10u, 4, 100000u));
    CHECK(!latch.allow_retry(base, 0x10u, 16, 100000u));
    CHECK(latch.allow_retry(base, 0x10u, 11, 3000u));

    // 单快照生命周期仿真：预设 15 可重试失败 -> 同预设阻塞 -> 切 11 过退避放行 ->
    // 创建成功 reset() 清零全部字段 -> 再次在 11 失败记录 11 而非旧 15
    latch.reset();
    CHECK(!latch.failed);
    CHECK(latch.retryable);
    CHECK_EQ(latch.render_preset, 0);
    CHECK_EQ(latch.flags, 0u);
    CHECK_EQ(latch.fail_tick_ms, 0u);

    latch.record(base, 0x10u, 15, true, 1000u);
    CHECK_EQ(latch.render_preset, 15);
    CHECK(!latch.allow_retry(base, 0x10u, 15, 100000u));
    CHECK(!latch.allow_retry(base, 0x10u, 11, 2999u));
    CHECK(latch.allow_retry(base, 0x10u, 11, 3000u));

    latch.reset();
    CHECK(!latch.failed);
    CHECK(latch.retryable);
    CHECK(same_pool_key(latch.key, PoolKey {}));
    CHECK_EQ(latch.flags, 0u);
    CHECK_EQ(latch.render_preset, 0);
    CHECK_EQ(latch.fail_tick_ms, 0u);

    latch.record(base, 0x10u, 11, true, 4000u);
    CHECK_EQ(latch.render_preset, 11);
    CHECK(!latch.allow_retry(base, 0x10u, 11, 100000u));
    CHECK(!latch.allow_retry(base, 0x10u, 15, 5999u));
    CHECK(latch.allow_retry(base, 0x10u, 15, 6000u));

    // 非可重试失败：仅切预设在 +60000ms 仍阻塞，改 flags/key 立即放行，reset 恢复允许创建
    latch.record(base, 0x10u, 12, false, 1000u);
    CHECK_EQ(latch.render_preset, 12);
    CHECK(!latch.allow_retry(base, 0x10u, 13, 61000u));
    CHECK(latch.allow_retry(base, 0x11u, 12, 1000u));
    CHECK(latch.allow_retry(key_changed, 0x10u, 12, 1000u));
    latch.reset();
    CHECK(latch.allow_retry(base, 0x10u, 12, 1000u));
}

// ---- provider_retry_exhausted：默认 12 次预算与自定义上限 ----
static void test_provider_retry_exhausted()
{
    for (std::uint32_t attempts = 0u; attempts < 12u; ++attempts)
        CHECK(!provider_retry_exhausted(attempts));
    CHECK(provider_retry_exhausted(12u));
    CHECK(provider_retry_exhausted(13u));
    CHECK(provider_retry_exhausted(100u));

    CHECK(!provider_retry_exhausted(0u, 1u));
    CHECK(provider_retry_exhausted(1u, 1u));
    CHECK(!provider_retry_exhausted(4u, 5u));
    CHECK(provider_retry_exhausted(5u, 5u));
    CHECK(provider_retry_exhausted(0u, 0u));
}

// ---- route_select_release_all：外部 D3D12 挂载时只看 Ngx12，否则看 Ngx11 ----
static void test_route_select_release_all()
{
    for (int ext = 0; ext <= 1; ++ext)
    {
        for (int r12 = 0; r12 <= 1; ++r12)
        {
            for (int r11 = 0; r11 <= 1; ++r11)
            {
                const bool expected = (ext != 0) ? (r12 != 0) : (r11 != 0);
                CHECK_EQ(route_select_release_all(ext != 0, r12 != 0, r11 != 0), expected);
            }
        }
    }
    CHECK(!route_select_release_all(true, false, true));
    CHECK(route_select_release_all(true, true, false));
    CHECK(route_select_release_all(false, false, true));
    CHECK(!route_select_release_all(false, true, false));
}

// ---- should_route_ngx_to_d3d12：仅 OptiScaler 加载时路由至 Ngx12Backend ----
static void test_should_route_ngx_to_d3d12()
{
    CHECK(should_route_ngx_to_d3d12(true));
    CHECK(!should_route_ngx_to_d3d12(false));
}

// ---- is_fence_device_removed / is_fence_value_reached：UINT64_MAX 视为设备移除失败 ----
static void test_fence_wait_predicates()
{
    CHECK(!is_fence_device_removed(0u));
    CHECK(!is_fence_device_removed(1u));
    CHECK(!is_fence_device_removed(UINT64_MAX - 1u));
    CHECK(is_fence_device_removed(UINT64_MAX));

    CHECK(!is_fence_value_reached(0u, 1u));
    CHECK(is_fence_value_reached(0u, 0u));
    CHECK(is_fence_value_reached(1u, 0u));
    CHECK(!is_fence_value_reached(9u, 10u));
    CHECK(is_fence_value_reached(10u, 10u));
    CHECK(is_fence_value_reached(11u, 10u));
    CHECK(is_fence_value_reached(UINT64_MAX - 1u, UINT64_MAX - 1u));
    CHECK(!is_fence_value_reached(UINT64_MAX - 1u, UINT64_MAX));
    CHECK(!is_fence_value_reached(UINT64_MAX, 0u));
    CHECK(!is_fence_value_reached(UINT64_MAX, 1u));
    CHECK(!is_fence_value_reached(UINT64_MAX, UINT64_MAX));
}

// ---- is_real_nvngx_basename / is_external_ngx_proxy_candidate_path：Issue #36 外部代理过滤 ----
static void test_external_ngx_proxy_candidate_path()
{
    CHECK(is_real_nvngx_basename(L"_nvngx.dll"));
    CHECK(is_real_nvngx_basename(L"_NVNGX.DLL"));
    CHECK(is_real_nvngx_basename(L"C:\\Windows\\System32\\DriverStore\\FileRepository\\nv_dispi.inf\\_nvngx.dll"));
    CHECK(is_real_nvngx_basename(L"C:/Game/Dir/_NvNgX.DlL"));
    CHECK(!is_real_nvngx_basename(nullptr));
    CHECK(!is_real_nvngx_basename(L""));
    CHECK(!is_real_nvngx_basename(L"nvngx.dll"));
    CHECK(!is_real_nvngx_basename(L"_nvngx.dll.bak"));
    CHECK(!is_real_nvngx_basename(L"_nvngx.dl"));
    CHECK(!is_real_nvngx_basename(L"x_nvngx.dll"));
    CHECK(!is_real_nvngx_basename(L"C:\\Dir\\"));
    CHECK(!is_real_nvngx_basename(L"C:\\Opti\\OptiScaler.dll"));
    CHECK(!is_real_nvngx_basename(L"C:\\Opti\\nvngx_dlss.dll"));

    const wchar_t *sys = L"C:\\Windows\\System32";
    const wchar_t *sys_slash = L"C:\\Windows\\System32\\";
    const wchar_t *sys_fwd = L"C:/Windows/System32";

    // 允许：OptiScaler 嵌套/平铺及非系统目录改名代理
    CHECK(is_external_ngx_proxy_candidate_path(L"C:\\Games\\payload\\OptiScaler\\OptiScaler.dll", sys));
    CHECK(is_external_ngx_proxy_candidate_path(
        L"C:\\Games\\payload\\OptiScaler_Nightly\\OptiScaler\\OptiScaler.dll", sys));
    CHECK(is_external_ngx_proxy_candidate_path(L"C:\\Games\\GenshinImpact\\dxgi.dll", sys));
    CHECK(is_external_ngx_proxy_candidate_path(L"C:\\Games\\GenshinImpact\\nvngx.dll", sys));
    CHECK(is_external_ngx_proxy_candidate_path(L"C:\\Games\\GenshinImpact\\version.dll", sys));
    CHECK(is_external_ngx_proxy_candidate_path(L"C:\\Games\\GenshinImpact\\winmm.dll", sys));
    CHECK(is_external_ngx_proxy_candidate_path(L"C:\\Games\\GenshinImpact\\d3d12.dll", sys));
    CHECK(is_external_ngx_proxy_candidate_path(L"C:\\Games\\GenshinImpact\\OptiScaler.asi", sys));
    CHECK(is_external_ngx_proxy_candidate_path(L"C:\\Games\\nvngx_dls.dll", sys));

    // 边界：同前缀兄弟目录、短路径、system_dir 为空/null/反斜杠
    CHECK(is_external_ngx_proxy_candidate_path(L"C:\\Windows\\System32Extra\\OptiScaler.dll", sys));
    CHECK(is_external_ngx_proxy_candidate_path(L"C:\\Windows\\System32Extra\\OptiScaler.dll", sys_slash));
    CHECK(is_external_ngx_proxy_candidate_path(L"C:\\Win\\a.dll", sys));
    CHECK(is_external_ngx_proxy_candidate_path(L"C:\\Windows\\System32", sys));
    CHECK(is_external_ngx_proxy_candidate_path(L"C:\\Games\\OptiScaler.dll", nullptr));
    CHECK(is_external_ngx_proxy_candidate_path(L"C:\\Games\\OptiScaler.dll", L""));
    CHECK(is_external_ngx_proxy_candidate_path(L"C:\\Games\\OptiScaler.dll", L"\\"));

    // 拒绝：空/null、驱动本体 _nvngx.dll（任意位置）、特征 snippet nvngx_dlss*.dll（任意大小写/位置）
    CHECK(!is_external_ngx_proxy_candidate_path(nullptr, sys));
    CHECK(!is_external_ngx_proxy_candidate_path(L"", sys));
    CHECK(!is_external_ngx_proxy_candidate_path(L"C:\\Games\\Dir\\", sys));
    CHECK(!is_external_ngx_proxy_candidate_path(L"_nvngx.dll", sys));
    CHECK(!is_external_ngx_proxy_candidate_path(L"C:\\Games\\_NVNGX.DLL", sys));
    CHECK(!is_external_ngx_proxy_candidate_path(
        L"C:\\Windows\\System32\\DriverStore\\FileRepository\\nv\\_nvngx.dll", sys));
    CHECK(!is_external_ngx_proxy_candidate_path(L"C:\\Games\\nvngx_dlss.dll", sys));
    CHECK(!is_external_ngx_proxy_candidate_path(L"C:\\Games\\NVNGX_DLSSG.DLL", sys));
    CHECK(!is_external_ngx_proxy_candidate_path(L"C:\\Games\\NvNgx_DlSsD.dll", sys));

    // 拒绝：System32 下任意模块（含斜杠方向、大小写与尾部反斜杠）
    CHECK(!is_external_ngx_proxy_candidate_path(L"C:\\Windows\\System32\\dxgi.dll", sys));
    CHECK(!is_external_ngx_proxy_candidate_path(L"C:\\WINDOWS\\System32\\nvngx.dll", sys));
    CHECK(!is_external_ngx_proxy_candidate_path(L"C:\\Windows\\System32\\DriverStore\\foo\\bar.dll", sys_slash));
    CHECK(!is_external_ngx_proxy_candidate_path(L"c:/windows/system32/DriverStore/foo/bar.dll", sys));
    CHECK(!is_external_ngx_proxy_candidate_path(L"C:\\Windows\\System32\\dxgi.dll", sys_fwd));

    // OptiScaler.ini [Inputs] EnableDlssInputs 显式关闭判定
    CHECK(is_optiscaler_dlss_inputs_disabled_value(L"false"));
    CHECK(is_optiscaler_dlss_inputs_disabled_value(L"FALSE"));
    CHECK(is_optiscaler_dlss_inputs_disabled_value(L"False"));
    CHECK(is_optiscaler_dlss_inputs_disabled_value(L"  false \t\r\n"));
    CHECK(is_optiscaler_dlss_inputs_disabled_value(L"0"));
    CHECK(is_optiscaler_dlss_inputs_disabled_value(L" 0 "));
    CHECK(!is_optiscaler_dlss_inputs_disabled_value(nullptr));
    CHECK(!is_optiscaler_dlss_inputs_disabled_value(L""));
    CHECK(!is_optiscaler_dlss_inputs_disabled_value(L"   "));
    CHECK(!is_optiscaler_dlss_inputs_disabled_value(L"auto"));
    CHECK(!is_optiscaler_dlss_inputs_disabled_value(L"true"));
    CHECK(!is_optiscaler_dlss_inputs_disabled_value(L"1"));
    CHECK(!is_optiscaler_dlss_inputs_disabled_value(L"falsehood"));
    CHECK(!is_optiscaler_dlss_inputs_disabled_value(L"00"));
    CHECK(!is_optiscaler_dlss_inputs_disabled_value(L"01"));
}

int main()
{
    test_typed_d12_color_format();
    test_resolve_pool_formats();
    test_compute_upscale_dims();
    test_same_pool_key();
    test_is_r10g10b10a2_family();
    test_is_retry_eligible_rc();
    test_clamp_render_preset();
    test_should_retry_create();
    test_create_fail_latch_and_preset_snapshot();
    test_provider_retry_exhausted();
    test_route_select_release_all();
    test_should_route_ngx_to_d3d12();
    test_fence_wait_predicates();
    test_external_ngx_proxy_candidate_path();

    std::printf("Ngx12BackendTest: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
