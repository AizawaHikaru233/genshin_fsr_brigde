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

// ---- §44 / TODO-NGX 5.1：可控假队列 / 假围栏 / 假资源替身测试 ----
namespace
{
struct FakeFence
{
    std::uint64_t id = 0;
    std::uint64_t completed = 0;
    bool removed = false;
    bool fail_signal = false;

    std::uint64_t get_completed_value() const noexcept
    {
        return removed ? UINT64_MAX : completed;
    }
};

struct FakeResourceCounters
{
    int resource_releases = 0;
    int device_obj_releases = 0;
    int handle_closes = 0;
    int detach_calls = 0;
    int drain_waits = 0;
};

struct FakePoolBundle
{
    int tag = 0;
    bool has_pool = false;
    bool has_device_objs = false;
    int event_handle_count = 0;
    bool device_removed = false;
    bool d11_device_removed = false;

    bool has_resources() const noexcept
    {
        return has_pool || has_device_objs || event_handle_count > 0;
    }
};

bool try_signal_fake_fence(FakeFence &f, std::uint64_t &val) noexcept
{
    if (f.fail_signal || f.removed)
        return false;
    ++val;
    return true;
}

void release_fake_bundle(FakePoolBundle &b, FakeResourceCounters &c) noexcept
{
    if (b.has_pool)
        ++c.resource_releases;
    if (b.has_device_objs)
        ++c.device_obj_releases;
    c.handle_closes += b.event_handle_count;
    b = FakePoolBundle {};
}

void detach_fake_bundle(FakePoolBundle &b, FakeResourceCounters &c) noexcept
{
    ++c.detach_calls;
    b = FakePoolBundle {};
}

FencePollResult poll_fake_bundle(const FakePoolBundle &b, const FakeFence *fences,
                                 std::size_t fence_count, std::uint64_t fence_id,
                                 std::uint64_t wait_value, bool has_valid_fence) noexcept
{
    if (b.device_removed || b.d11_device_removed)
        return FencePollResult::DeviceRemoved;
    if (!has_valid_fence || fence_id == 0u)
        return FencePollResult::Pending;
    for (std::size_t i = 0u; i < fence_count; ++i)
    {
        if (fences[i].id == fence_id)
        {
            const std::uint64_t completed = fences[i].get_completed_value();
            if (is_fence_device_removed(completed))
                return FencePollResult::DeviceRemoved;
            return is_fence_value_reached(completed, wait_value)
                       ? FencePollResult::Completed
                       : FencePollResult::Pending;
        }
    }
    return FencePollResult::Pending;
}
} // namespace

static void test_decide_retire_action_matrix()
{
    // Exiting 优先级高于一切状态与 has_valid_fence 组合
    static const QueueDrainStatus kAllStatuses[] = {
        QueueDrainStatus::Idle,
        QueueDrainStatus::TimedOut,
        QueueDrainStatus::SignalFailed,
        QueueDrainStatus::DeviceRemoved,
    };
    for (QueueDrainStatus st : kAllStatuses)
    {
        CHECK_EQ(decide_retire_action(QueueDrainOutcome { st, 0u, false }, true),
                 RetireAction::DetachForExit);
        CHECK_EQ(decide_retire_action(QueueDrainOutcome { st, 42u, true }, true),
                 RetireAction::DetachForExit);
    }

    // 非退出路径
    CHECK_EQ(decide_retire_action(QueueDrainOutcome { QueueDrainStatus::Idle, 0u, false }, false),
             RetireAction::ReleaseNow);
    CHECK_EQ(decide_retire_action(QueueDrainOutcome { QueueDrainStatus::Idle, 5u, true }, false),
             RetireAction::ReleaseNow);
    CHECK_EQ(
        decide_retire_action(QueueDrainOutcome { QueueDrainStatus::DeviceRemoved, 0u, false }, false),
        RetireAction::ReleaseNow);
    CHECK_EQ(
        decide_retire_action(QueueDrainOutcome { QueueDrainStatus::DeviceRemoved, 5u, true }, false),
        RetireAction::ReleaseNow);
    CHECK_EQ(
        decide_retire_action(QueueDrainOutcome { QueueDrainStatus::TimedOut, 10u, true }, false),
        RetireAction::DeferWithFence);
    CHECK_EQ(
        decide_retire_action(QueueDrainOutcome { QueueDrainStatus::TimedOut, 0u, false }, false),
        RetireAction::DeferUntilDeviceLost);
    CHECK_EQ(
        decide_retire_action(QueueDrainOutcome { QueueDrainStatus::SignalFailed, 7u, true }, false),
        RetireAction::DeferWithFence);
    CHECK_EQ(
        decide_retire_action(QueueDrainOutcome { QueueDrainStatus::SignalFailed, 0u, false }, false),
        RetireAction::DeferUntilDeviceLost);
}

static void test_retired_queue_idle_and_timeout_isolation()
{
    // 场景 1：Idle 立即单次释放，不入退休队列
    {
        FakeResourceCounters counters {};
        RetiredGenerationQueue<FakePoolBundle, 4u> rq;
        FakePoolBundle active {};
        active.tag = 1;
        active.has_pool = true;
        active.event_handle_count = 4;
        const QueueDrainOutcome out { QueueDrainStatus::Idle, 1u, true };
        CHECK_EQ(decide_retire_action(out, false), RetireAction::ReleaseNow);
        release_fake_bundle(active, counters);
        CHECK_EQ(counters.resource_releases, 1);
        CHECK_EQ(counters.handle_closes, 4);
        CHECK(rq.empty());
        CHECK(!rq.blocks_new_creation(1u));
    }

    // 场景 2：TimedOut 后异 fence_id 不误回收；非 pinned 阻塞同 queue_id、不阻塞异 queue_id；
    // 同 fence_id 达标后精确单次回收并验证重入时槽位已先清零
    {
        FakeFence fences[2] {};
        fences[0] = FakeFence { 101u, 9u, false, false };
        fences[1] = FakeFence { 202u, 999u, false, false };
        FakeResourceCounters counters {};
        RetiredGenerationQueue<FakePoolBundle, 4u> rq;

        FakePoolBundle b {};
        b.tag = 10;
        b.has_pool = true;
        const QueueDrainOutcome out { QueueDrainStatus::TimedOut, 10u, true };
        CHECK_EQ(decide_retire_action(out, false), RetireAction::DeferWithFence);
        CHECK(rq.enqueue(std::move(b), 1u, 101u, 10u, true));
        CHECK_EQ(rq.size(), 1u);
        CHECK(!rq.has_untracked_pinned());
        CHECK(rq.has_pending_for_queue(1u));
        CHECK(!rq.has_pending_for_queue(2u));
        CHECK(rq.blocks_new_creation(1u));
        CHECK(!rq.blocks_new_creation(2u));
        CHECK(!rq.blocks_new_creation(0u));

        // 异 fence_id=202 已到 999，但本槽绑定 101 仍为 9 -> 不回收
        std::size_t n = rq.reclaim(
            [&](const FakePoolBundle &item, std::uint64_t fid, std::uint64_t val, bool valid) {
                return poll_fake_bundle(item, fences, 2u, fid, val, valid);
            },
            [&](FakePoolBundle &item) { release_fake_bundle(item, counters); });
        CHECK_EQ(n, 0u);
        CHECK_EQ(counters.resource_releases, 0);
        CHECK_EQ(rq.size(), 1u);

        // 同 fence_id=101 达到 10 -> 精确单次回收；回调执行瞬间槽位必须已清零且 count 已递减
        fences[0].completed = 10u;
        bool slot_already_cleared_in_cb = false;
        n = rq.reclaim(
            [&](const FakePoolBundle &item, std::uint64_t fid, std::uint64_t val, bool valid) {
                return poll_fake_bundle(item, fences, 2u, fid, val, valid);
            },
            [&](FakePoolBundle &item) {
                slot_already_cleared_in_cb = (rq.size() == 0u && rq.empty());
                release_fake_bundle(item, counters);
            });
        CHECK_EQ(n, 1u);
        CHECK(slot_already_cleared_in_cb);
        CHECK_EQ(counters.resource_releases, 1);
        CHECK(rq.empty());
        CHECK(!rq.blocks_new_creation(1u));
    }
}

static void test_retired_queue_signal_failed_and_pinned()
{
    // 场景 3A：Signal 失败但存在上一有效围栏 -> 不推进 internal_val，回退 DeferWithFence 并在达标后回收
    {
        std::uint64_t fake_internal_val = 5u;
        FakeFence internal_fence { 300u, 5u, false, true };
        FakeFence fallback_fence { 301u, 6u, false, false };
        CHECK(!try_signal_fake_fence(internal_fence, fake_internal_val));
        CHECK_EQ(fake_internal_val, 5u); // Signal 失败绝不推进

        internal_fence.fail_signal = false;
        CHECK(try_signal_fake_fence(internal_fence, fake_internal_val));
        CHECK_EQ(fake_internal_val, 6u);

        const QueueDrainOutcome out { QueueDrainStatus::SignalFailed, 7u, true };
        CHECK_EQ(decide_retire_action(out, false), RetireAction::DeferWithFence);
        RetiredGenerationQueue<FakePoolBundle, 4u> rq;
        FakeResourceCounters counters {};
        FakePoolBundle b {};
        b.tag = 21;
        b.has_pool = true;
        CHECK(rq.enqueue(std::move(b), 1u, 301u, 7u, true));
        CHECK_EQ(rq.reclaim(
                     [&](const FakePoolBundle &item, std::uint64_t fid, std::uint64_t val,
                         bool valid) {
                         return poll_fake_bundle(item, &fallback_fence, 1u, fid, val, valid);
                     },
                     [&](FakePoolBundle &item) { release_fake_bundle(item, counters); }),
                 0u);
        fallback_fence.completed = 7u;
        CHECK_EQ(rq.reclaim(
                     [&](const FakePoolBundle &item, std::uint64_t fid, std::uint64_t val,
                         bool valid) {
                         return poll_fake_bundle(item, &fallback_fence, 1u, fid, val, valid);
                     },
                     [&](FakePoolBundle &item) { release_fake_bundle(item, counters); }),
                 1u);
        CHECK_EQ(counters.resource_releases, 1);
    }

    // 场景 3B：Signal 失败且无有效围栏 -> DeferUntilDeviceLost 钉住阻塞所有队列新建，直至设备移除
    {
        std::uint64_t fake_internal_val = 0u;
        FakeFence internal_fence { 400u, 0u, false, true };
        CHECK(!try_signal_fake_fence(internal_fence, fake_internal_val));
        CHECK_EQ(fake_internal_val, 0u);
        FakeFence high_fence { 401u, 100000u, false, false };
        const QueueDrainOutcome out { QueueDrainStatus::SignalFailed, 0u, false };
        CHECK_EQ(decide_retire_action(out, false), RetireAction::DeferUntilDeviceLost);
        RetiredGenerationQueue<FakePoolBundle, 4u> rq;
        FakeResourceCounters counters {};
        FakePoolBundle b {};
        b.tag = 22;
        b.has_pool = true;
        CHECK(rq.enqueue(std::move(b), 1u, 0u, 0u, false));
        CHECK(rq.has_untracked_pinned());
        CHECK(rq.blocks_new_creation(1u));
        CHECK(rq.blocks_new_creation(99u));
        CHECK_EQ(rq.reclaim(
                     [&](const FakePoolBundle &item, std::uint64_t fid, std::uint64_t val,
                         bool valid) {
                         return poll_fake_bundle(item, &high_fence, 1u, fid, val, valid);
                     },
                     [&](FakePoolBundle &item) { release_fake_bundle(item, counters); }),
                 0u);
        CHECK_EQ(counters.resource_releases, 0);

        // 模拟设备移除后精确单次释放
        FakePoolBundle *slot = rq.find_pending_for_queue(1u);
        CHECK(slot != nullptr);
        slot->device_removed = true;
        CHECK_EQ(rq.reclaim(
                     [&](const FakePoolBundle &item, std::uint64_t fid, std::uint64_t val,
                         bool valid) {
                         return poll_fake_bundle(item, &high_fence, 1u, fid, val, valid);
                     },
                     [&](FakePoolBundle &item) { release_fake_bundle(item, counters); }),
                 1u);
        CHECK_EQ(counters.resource_releases, 1);
        CHECK(!rq.has_untracked_pinned());
        CHECK(!rq.blocks_new_creation(1u));
    }
}

static void test_retired_queue_device_removed_and_device_obj_handoff()
{
    // 场景 4A：围栏返回 UINT64_MAX -> DeviceRemoved 精确单次回收
    {
        FakeFence removed_fence { 501u, 0u, true, false };
        CHECK(is_fence_device_removed(removed_fence.get_completed_value()));
        RetiredGenerationQueue<FakePoolBundle, 4u> rq;
        FakeResourceCounters counters {};
        FakePoolBundle b {};
        b.tag = 31;
        b.has_pool = true;
        CHECK(rq.enqueue(std::move(b), 1u, 501u, 100u, true));
        CHECK_EQ(rq.reclaim(
                     [&](const FakePoolBundle &item, std::uint64_t fid, std::uint64_t val,
                         bool valid) {
                         return poll_fake_bundle(item, &removed_fence, 1u, fid, val, valid);
                     },
                     [&](FakePoolBundle &item) { release_fake_bundle(item, counters); }),
                 1u);
        CHECK_EQ(counters.resource_releases, 1);
        CHECK(rq.empty());
    }

    // 场景 4B：find_pending_for_queue 优先级（pinned > 最新 seq）与设备级对象 + 4 事件句柄随包回收
    {
        RetiredGenerationQueue<FakePoolBundle, 4u> rq;
        FakeFence fence_q1 { 601u, 0u, false, false };
        FakeResourceCounters counters {};

        FakePoolBundle b1 {};
        b1.tag = 1;
        b1.has_pool = true;
        FakePoolBundle b2 {};
        b2.tag = 2;
        b2.has_pool = true;
        FakePoolBundle b3 {};
        b3.tag = 3;
        b3.has_pool = true;
        CHECK(rq.enqueue(std::move(b1), 1u, 601u, 5u, true));  // seq=1 valid fence
        CHECK(rq.enqueue(std::move(b2), 1u, 0u, 0u, false));    // seq=2 pinned
        CHECK(rq.enqueue(std::move(b3), 1u, 601u, 9u, true));  // seq=3 newer valid fence

        CHECK(rq.find_pending_for_queue(0u) == nullptr);
        CHECK(rq.find_pending_for_queue(2u) == nullptr);
        FakePoolBundle *pinned_hit = rq.find_pending_for_queue(1u);
        CHECK(pinned_hit != nullptr);
        CHECK_EQ(pinned_hit->tag, 2); // 优先命中 pinned 槽

        // 模拟 release_device_objects_locked 把设备级 GPU 对象与 4 个围栏事件句柄挂入命中槽
        pinned_hit->has_device_objs = true;
        pinned_hit->event_handle_count = 4;

        // 即使 fence_q1 完成到 99，tag=1/3 可先回收，tag=2（pinned 含设备级对象与事件句柄）仍保活
        fence_q1.completed = 99u;
        CHECK_EQ(rq.reclaim(
                     [&](const FakePoolBundle &item, std::uint64_t fid, std::uint64_t val,
                         bool valid) {
                         return poll_fake_bundle(item, &fence_q1, 1u, fid, val, valid);
                     },
                     [&](FakePoolBundle &item) { release_fake_bundle(item, counters); }),
                 2u);
        CHECK_EQ(counters.resource_releases, 2);
        CHECK_EQ(counters.device_obj_releases, 0);
        CHECK_EQ(counters.handle_closes, 0);
        CHECK_EQ(rq.size(), 1u);

        // 移除设备后 tag=2 随设备级对象与 4 事件句柄精确单次回收/关闭
        FakePoolBundle *still = rq.find_pending_for_queue(1u);
        CHECK(still != nullptr);
        CHECK_EQ(still->tag, 2);
        still->device_removed = true;
        CHECK_EQ(rq.reclaim(
                     [&](const FakePoolBundle &item, std::uint64_t fid, std::uint64_t val,
                         bool valid) {
                         return poll_fake_bundle(item, &fence_q1, 1u, fid, val, valid);
                     },
                     [&](FakePoolBundle &item) { release_fake_bundle(item, counters); }),
                 1u);
        CHECK_EQ(counters.resource_releases, 3);
        CHECK_EQ(counters.device_obj_releases, 1);
        CHECK_EQ(counters.handle_closes, 4);
        CHECK(rq.empty());
    }

    // 场景 4C：无 pinned 槽时 find_pending_for_queue 返回同 queue_id 中 seq 最大的最新未完成槽
    {
        RetiredGenerationQueue<FakePoolBundle, 4u> rq;
        FakePoolBundle a {};
        a.tag = 11;
        FakePoolBundle b {};
        b.tag = 22;
        CHECK(rq.enqueue(std::move(a), 7u, 701u, 1u, true));
        CHECK(rq.enqueue(std::move(b), 7u, 701u, 2u, true));
        FakePoolBundle *hit = rq.find_pending_for_queue(7u);
        CHECK(hit != nullptr);
        CHECK_EQ(hit->tag, 22);
    }

    // 场景 4D：仅 D3D11 设备移除（device_removed=false && d11_device_removed=true）时对称回收
    {
        // pending 槽：有效围栏未达标时保持 Pending，仅置 d11_device_removed 后精确单次回收
        RetiredGenerationQueue<FakePoolBundle, 4u> rq_pending;
        FakeFence pending_fence { 751u, 3u, false, false };
        FakeResourceCounters c_pending {};
        FakePoolBundle pending_bundle {};
        pending_bundle.tag = 41;
        pending_bundle.has_pool = true;
        CHECK(rq_pending.enqueue(std::move(pending_bundle), 3u, 751u, 10u, true));
        CHECK_EQ(rq_pending.reclaim(
                     [&](const FakePoolBundle &item, std::uint64_t fid, std::uint64_t val,
                         bool valid) {
                         return poll_fake_bundle(item, &pending_fence, 1u, fid, val, valid);
                     },
                     [&](FakePoolBundle &item) { release_fake_bundle(item, c_pending); }),
                 0u);
        CHECK_EQ(c_pending.resource_releases, 0);
        FakePoolBundle *p_slot = rq_pending.find_pending_for_queue(3u);
        CHECK(p_slot != nullptr);
        CHECK(!p_slot->device_removed);
        p_slot->d11_device_removed = true;
        CHECK_EQ(rq_pending.reclaim(
                     [&](const FakePoolBundle &item, std::uint64_t fid, std::uint64_t val,
                         bool valid) {
                         return poll_fake_bundle(item, &pending_fence, 1u, fid, val, valid);
                     },
                     [&](FakePoolBundle &item) { release_fake_bundle(item, c_pending); }),
                 1u);
        CHECK_EQ(c_pending.resource_releases, 1);
        CHECK(rq_pending.empty());

        // pinned 槽：无有效围栏、挂有设备级对象与 4 个事件句柄，仅 D3D11 移除后精确单次回收
        RetiredGenerationQueue<FakePoolBundle, 4u> rq_pinned;
        FakeFence unused_fence { 752u, 9999u, false, false };
        FakeResourceCounters c_pinned {};
        FakePoolBundle pinned_bundle {};
        pinned_bundle.tag = 42;
        pinned_bundle.has_pool = true;
        pinned_bundle.has_device_objs = true;
        pinned_bundle.event_handle_count = 4;
        CHECK(rq_pinned.enqueue(std::move(pinned_bundle), 4u, 0u, 0u, false));
        CHECK_EQ(rq_pinned.reclaim(
                     [&](const FakePoolBundle &item, std::uint64_t fid, std::uint64_t val,
                         bool valid) {
                         return poll_fake_bundle(item, &unused_fence, 1u, fid, val, valid);
                     },
                     [&](FakePoolBundle &item) { release_fake_bundle(item, c_pinned); }),
                 0u);
        CHECK_EQ(c_pinned.resource_releases, 0);
        CHECK_EQ(c_pinned.device_obj_releases, 0);
        CHECK_EQ(c_pinned.handle_closes, 0);
        FakePoolBundle *pin_slot = rq_pinned.find_pending_for_queue(4u);
        CHECK(pin_slot != nullptr);
        CHECK(!pin_slot->device_removed);
        pin_slot->d11_device_removed = true;
        CHECK_EQ(rq_pinned.reclaim(
                     [&](const FakePoolBundle &item, std::uint64_t fid, std::uint64_t val,
                         bool valid) {
                         return poll_fake_bundle(item, &unused_fence, 1u, fid, val, valid);
                     },
                     [&](FakePoolBundle &item) { release_fake_bundle(item, c_pinned); }),
                 1u);
        CHECK_EQ(c_pinned.resource_releases, 1);
        CHECK_EQ(c_pinned.device_obj_releases, 1);
        CHECK_EQ(c_pinned.handle_closes, 4);
        CHECK(rq_pinned.empty());
    }
}

static void test_retired_queue_idempotent_cleanup()
{
    // 场景 5：重复清理 5 连调幂等（零多余等待、零双释放、零重复入队）
    FakeFence f { 801u, 1u, false, false };
    FakeResourceCounters counters {};
    RetiredGenerationQueue<FakePoolBundle, 4u> rq;
    FakePoolBundle active {};
    active.tag = 50;
    active.has_pool = true;
    bool gpu_submitted = true;

    auto release_active = [&](bool drain_times_out) {
        FakePoolBundle extracted = std::move(active);
        active = FakePoolBundle {};
        const bool was_submitted = gpu_submitted;
        gpu_submitted = false;
        if (!extracted.has_resources())
            return;
        if (was_submitted)
        {
            ++counters.drain_waits;
            if (drain_times_out)
            {
                (void)rq.enqueue(std::move(extracted), 1u, 801u, 2u, true);
                return;
            }
        }
        release_fake_bundle(extracted, counters);
    };

    for (int i = 0; i < 5; ++i)
        release_active(true);
    CHECK_EQ(counters.drain_waits, 1);
    CHECK_EQ(rq.size(), 1u);
    CHECK_EQ(counters.resource_releases, 0);

    // 达标后连续 reclaim 5 次仅释放一次
    f.completed = 2u;
    for (int i = 0; i < 5; ++i)
    {
        (void)rq.reclaim(
            [&](const FakePoolBundle &item, std::uint64_t fid, std::uint64_t val, bool valid) {
                return poll_fake_bundle(item, &f, 1u, fid, val, valid);
            },
            [&](FakePoolBundle &item) { release_fake_bundle(item, counters); });
    }
    CHECK_EQ(counters.resource_releases, 1);
    CHECK(rq.empty());
}

static void test_retired_queue_full_cap_and_exit_detach()
{
    // 场景 6A：满槽上限（第 5 个入队返回 false，不破坏已有 4 槽与第 5 个待入队对象，回收后恢复）
    RetiredGenerationQueue<FakePoolBundle, 4u> rq;
    FakeFence fences[5] {};
    FakeResourceCounters counters {};
    for (int i = 0; i < 5; ++i)
        fences[i] = FakeFence { static_cast<std::uint64_t>(901 + i), 0u, false, false };

    CHECK_EQ(rq.capacity(), 4u);
    for (int i = 0; i < 4; ++i)
    {
        FakePoolBundle b {};
        b.tag = 100 + i;
        b.has_pool = true;
        b.event_handle_count = 1;
        CHECK(rq.enqueue(std::move(b), static_cast<std::uint64_t>(1 + i), fences[i].id, 10u, true));
    }
    CHECK(rq.full());
    CHECK_EQ(rq.size(), 4u);
    CHECK(rq.blocks_new_creation(999u)); // 满槽时即使不同 queue_id 也阻塞

    FakePoolBundle fifth {};
    fifth.tag = 104;
    fifth.has_pool = true;
    fifth.event_handle_count = 2;
    CHECK(!rq.enqueue(std::move(fifth), 5u, fences[4].id, 10u, true));
    // 失败时第 5 个对象未被破坏/清空，已有 4 槽保持原样
    CHECK_EQ(fifth.tag, 104);
    CHECK(fifth.has_pool);
    CHECK_EQ(rq.size(), 4u);
    for (int i = 0; i < 4; ++i)
    {
        FakePoolBundle *p = rq.find_pending_for_queue(static_cast<std::uint64_t>(1 + i));
        CHECK(p != nullptr);
        CHECK_EQ(p->tag, 100 + i);
    }

    // 回收第 1 槽后满槽解除，第 5 个入队恢复成功
    fences[0].completed = 10u;
    CHECK_EQ(rq.reclaim(
                 [&](const FakePoolBundle &item, std::uint64_t fid, std::uint64_t val, bool valid) {
                     return poll_fake_bundle(item, fences, 5u, fid, val, valid);
                 },
                 [&](FakePoolBundle &item) { release_fake_bundle(item, counters); }),
             1u);
    CHECK(!rq.full());
    CHECK_EQ(rq.size(), 3u);
    CHECK_EQ(counters.resource_releases, 1);
    CHECK_EQ(counters.handle_closes, 1);
    CHECK(rq.enqueue(std::move(fifth), 5u, fences[4].id, 10u, true));
    CHECK(rq.full());

    // 场景 6B：退出 detach_all 零 Release / 零 CloseHandle / 零阻塞
    const int releases_before_exit = counters.resource_releases;
    const int closes_before_exit = counters.handle_closes;
    rq.detach_all([&](FakePoolBundle &item) { detach_fake_bundle(item, counters); });
    CHECK_EQ(counters.detach_calls, 4);
    CHECK_EQ(counters.resource_releases, releases_before_exit);
    CHECK_EQ(counters.handle_closes, closes_before_exit);
    CHECK(rq.empty());
    CHECK(!rq.full());
    CHECK(!rq.has_untracked_pinned());
    CHECK(!rq.has_pending_for_queue(2u));
    CHECK(!rq.has_pending_for_queue(5u));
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
    test_decide_retire_action_matrix();
    test_retired_queue_idle_and_timeout_isolation();
    test_retired_queue_signal_failed_and_pinned();
    test_retired_queue_device_removed_and_device_obj_handoff();
    test_retired_queue_idempotent_cleanup();
    test_retired_queue_full_cap_and_exit_detach();

    std::printf("Ngx12BackendTest: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
