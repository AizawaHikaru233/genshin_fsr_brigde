// NgxDepthSrvFmtTest.cpp —— `NgxDepthSrvFmt.h` 的零设备穷举单测（深度输入 SRV 格式映射）。
//
// 为什么要有它：深度 SRV 的视图格式选错，D3D11 只在**运行期**返回 E_INVALIDARG，而那条失败
//   路径是「静默 fail-open 到原生」（玩家只看到超分没生效、日志无痕）⇒ 靠实机几乎发现不了。
//   把格式选择搬进纯函数之后，「实现 == 映射表」这一半就能在 ctest 里钉死：不需要 GPU、不需要
//   游戏、不需要 NGX、不需要任何 CMake 开关（两个开关都 OFF 的默认构建里也编译并通过）。
// ★ 本测试证明的是「函数返回表里的那一格」，**不**证明「那一格是 D3D11 合法的同族视图」：
//   后者需要真设备（CreateTexture2D + CreateShaderResourceView），不在 ctest 能力范围内。
//   不要把本测试的绿灯读成「视图一定建得出来」。
//
// ★ oracle 独立性（口径同同目录 NgxFeatureGateTest.cpp 的文件头）：下面的 kOracle /
//   kUnmapped 是照 NgxDepthSrvFmt.h 的映射表**手抄**的，不调用 depth_srv_format() 反推期望。
//   若某天表改了而手抄表没跟着改，本测试会红 —— 那正是它的用途。
//
// 断言风格与同目录 NgxFeatureGateTest.cpp 一致（自计数 + 失败行），不引第三方框架。

#include "NgxDepthSrvFmt.h"

#include <cstddef>
#include <cstdio>

using namespace ngx_depth_srv;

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

// 命中表的手抄形态：9 行，逐行给出「输入 → 期望视图」以及这一族的名字
//   （失败信息里带上族名，否则穷举里那 256 个数字无法定位）。
struct OracleRow
{
    DXGI_FORMAT texture;
    DXGI_FORMAT view;
    const char *family;
};

const OracleRow kOracle[] = {
    {DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, "D24S8"},
    {DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, "D24S8"},
    {DXGI_FORMAT_R24_UNORM_X8_TYPELESS, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, "D24S8"},
    {DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, "D32S8"},
    {DXGI_FORMAT_D32_FLOAT_S8X24_UINT, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, "D32S8"},
    {DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, "D32S8"},
    {DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_FLOAT, "D32"},
    {DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_R16_UNORM, "D16"},
    {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM, "D16"},
};
constexpr std::size_t kOracleCount = sizeof(kOracle) / sizeof(kOracle[0]);

// 未命中用例的手抄形态：8 个，每个都写明「为什么它不在表里」。
//   写死具体数字而不是「随便挑一个不在表里的值」：后者等于用实现当 oracle，
//   抓不到「表里被误加了一行」这种变异。
struct UnmappedRow
{
    DXGI_FORMAT fmt;
    const char *why;
};

const UnmappedRow kUnmapped[] = {
    {DXGI_FORMAT_UNKNOWN, "0：无格式（取不到 desc 时的形态，保底分支必须容错）"},
    {DXGI_FORMAT_R32_TYPELESS, "39：与 D32 同族 ⇒ 保底 R32_FLOAT 恰好正确，但本批不登记"},
    {DXGI_FORMAT_R32_FLOAT, "41：已是 typed ⇒ 本批不登记（保底与它同值，结局不变）"},
    {DXGI_FORMAT_R16_UNORM, "56：D16 族成员 ⇒ 保底 R32_FLOAT 是错族（按 E1 族规则必拒；56 作资源未单测），本批不登记"},
    {DXGI_FORMAT_X24_TYPELESS_G8_UINT, "47：只含 stencil 分量，SRV-only 可达（E1 实测）但保底 R32_FLOAT 异族必拒；正解 47→46，本批不登记（§32）"},
    {DXGI_FORMAT_X32_TYPELESS_G8X24_UINT, "22：同上（D32S8 的 stencil 分量）"},
    {DXGI_FORMAT_R10G10B10A2_TYPELESS, "23：颜色格式（motion 侧在用），错传进来的形态"},
    {DXGI_FORMAT_B8G8R8A8_UNORM, "87：颜色格式（HDR 后缓冲的常见形态），错传"},
};
constexpr std::size_t kUnmappedCount = sizeof(kUnmapped) / sizeof(kUnmapped[0]);

// 单格断言（view 与 mapped **分开**数，共 2 次）：分开数是为了让「视图对、命中标志错」这种
//   变异单独打红 —— 合成一个断言时失败信息虽然两个都打，但计数上分不清是谁错了。
void check_cell(DXGI_FORMAT f, DXGI_FORMAT want_view, bool want_mapped, const char *tag)
{
    bool mapped = !want_mapped;   // 故意反着初始化：实现漏写 *mapped 也能被抓到
    const DXGI_FORMAT got = depth_srv_format(f, &mapped);

    ++g_checks;
    if (got != want_view)
    {
        ++g_failures;
        std::printf("FAIL [%s] fmt=%u got_view=%u want_view=%u\n", tag, static_cast<unsigned>(f),
                    static_cast<unsigned>(got), static_cast<unsigned>(want_view));
    }

    ++g_checks;
    if (mapped != want_mapped)
    {
        ++g_failures;
        std::printf("FAIL [%s] fmt=%u got_mapped=%d want_mapped=%d\n", tag,
                    static_cast<unsigned>(f), mapped ? 1 : 0, want_mapped ? 1 : 0);
    }
}

// 只查视图格式（mapped 传 nullptr 的路径）：本函数允许空出参，且不得因此改变返回值。
void check_view_only(DXGI_FORMAT f, DXGI_FORMAT want_view, const char *tag)
{
    ++g_checks;
    const DXGI_FORMAT got = depth_srv_format(f, nullptr);
    if (got != want_view)
    {
        ++g_failures;
        std::printf("FAIL [%s] fmt=%u got_view=%u want_view=%u (mapped=nullptr)\n", tag,
                    static_cast<unsigned>(f), static_cast<unsigned>(got),
                    static_cast<unsigned>(want_view));
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)
#define CHECK_EQ(a, b) check((a) == (b), #a " == " #b, __LINE__)
} // namespace

// ---- 判据常量与表的形状：4 checks ----
static void test_shape()
{
    // 手抄表与实现表必须同长度：表加了一行而手抄表没加 ⇒ 那个新输入没有任何断言。
    CHECK_EQ(kMappingCount, kOracleCount);
    // 保底值必须是「改动前 default 的那一格」：改成 UNKNOWN 或别的族都算改了行为。
    CHECK_EQ(kFallbackView, DXGI_FORMAT_R32_FLOAT);
    // 输入不许重复：两行抢同一个输入 ⇒ 后一行永远不可达，且「命中哪一行」取决于书写顺序。
    bool dup = false;
    for (std::size_t i = 0; i < kMappingCount; ++i)
        for (std::size_t j = i + 1; j < kMappingCount; ++j)
            if (kMappings[i].texture == kMappings[j].texture)
                dup = true;
    CHECK(!dup);
    // 每行必须是一次**合法的视图格式选择**，两条规则：
    //   ① 视图格式不许是 UNKNOWN —— desc 里给 UNKNOWN 只会把「族不对」换成「格式没填」，
    //      而 D3D11 没有「UNKNOWN ⇒ 用资源自带格式」这种语义（那是 desc 传 nullptr 的效果）；
    //   ② view == texture 只允许出现在两行**typed 自映射**上：
    //      `R24_UNORM_X8_TYPELESS` 与 `R32_FLOAT_X8X24_TYPELESS` 本身就是同族的 typed 格式，
    //      用同格式建视图 = D3D11 恒等视图，**合法且实际可达**（E1：二者作 SRV-only 资源建得出）——
    //      保留它们是刻意的：改动前 24 族第三格 `:4873`→`:4874`、32G8X24 族第三格 `:4878`→`:4881`
    //      给的就是这两格，删表行就是改行为。其余行若 view == texture，等于这行没做映射，判红。
    //   ★ 本条**不**要求「TYPELESS 资源必须换成另一个格式」：TYPELESS 资源配同族 typed 视图
    //     是标准用法，typed 资源配同格式视图是恒等视图（合法且可达），两者都不是错误 —— 判据只管
    //     「不许 UNKNOWN」+「typed 自映射之外不许偷懒」。
    bool bad = false;
    for (std::size_t i = 0; i < kMappingCount; ++i)
    {
        const bool typed_self = kMappings[i].texture == DXGI_FORMAT_R24_UNORM_X8_TYPELESS ||
                                kMappings[i].texture == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        if (kMappings[i].view == DXGI_FORMAT_UNKNOWN)
            bad = true;
        else if (kMappings[i].view == kMappings[i].texture && !typed_self)
            bad = true;
    }
    CHECK(!bad);
}

// ---- 表的每一行：9 行 × 2 = 18 checks ----
static void test_table_rows()
{
    for (std::size_t i = 0; i < kOracleCount; ++i)
        check_cell(kOracle[i].texture, kOracle[i].view, true, kOracle[i].family);
}

// ---- 未命中的 8 个格式：1（保底契约）+ 8 × 2 = 17 checks ----
static void test_unmapped()
{
    // 保底契约的第二重防线（2026-12-03 评审补）。第一重是 test_shape 里那条
    //   CHECK_EQ(kFallbackView, R32_FLOAT)：它只证「常量值对不对」；这一条证「未命中时返回的
    //   就是那个常量」。两条都不可省 —— 只留前者时，函数若改成「未命中返回别的东西」全绿；
    //   只留后者时，常量被改掉也全绿（下面的 want_view 跟着常量一起变，恒等）。
    CHECK_EQ(kFallbackView, DXGI_FORMAT_R32_FLOAT);
    for (std::size_t i = 0; i < kUnmappedCount; ++i)
        check_cell(kUnmapped[i].fmt, kFallbackView, false, kUnmapped[i].why);
}

// ---- mapped == nullptr：9 + 8 = 17 checks ----
//   为什么单独一轮：出参可空是本函数的接口承诺；写 `*mapped = ...` 而不判空在这里会崩，
//   而「崩」与「返回错」是两类缺陷，必须落在不同的断言/不同的退出形态上。
static void test_null_out()
{
    for (std::size_t i = 0; i < kOracleCount; ++i)
        check_view_only(kOracle[i].texture, kOracle[i].view, kOracle[i].family);
    for (std::size_t i = 0; i < kUnmappedCount; ++i)
        check_view_only(kUnmapped[i].fmt, kFallbackView, kUnmapped[i].why);
}

// ---- 0..255 穷举：256 × 2 = 512 checks ----
//   为什么是 0..255 而不是「表里 9 个 + 手挑 8 个」：DXGI_FORMAT 是**开放枚举**，游戏可能给出
//   任何值（含本文件没见过的族）。表必须对全部低 256 个取值给出确定答案，而不是只对已知族正确。
//   期望由手抄表推出（先查 kOracle，查不到就是保底），**不调用实现**。
static void test_exhaustive()
{
    for (unsigned v = 0; v <= 255u; ++v)
    {
        const DXGI_FORMAT f = static_cast<DXGI_FORMAT>(v);
        DXGI_FORMAT want_view = kFallbackView;
        bool want_mapped = false;
        for (std::size_t i = 0; i < kOracleCount; ++i)
        {
            if (kOracle[i].texture != f)
                continue;
            want_view = kOracle[i].view;
            want_mapped = true;
            break;
        }
        check_cell(f, want_view, want_mapped, "exhaustive 0..255");
    }
}

// ---- 大值 / 越界：4 × 2 = 8 checks ----
//   DXGI_FORMAT_FORCE_UINT 是 SDK 自己的「强制无符号」哨兵；0x100 / 0x80000000 是表外的族。
//   三者都必须走保底，且不得越界读表。
static void test_large_values()
{
    const DXGI_FORMAT kBig[] = {
        static_cast<DXGI_FORMAT>(0x100u),
        static_cast<DXGI_FORMAT>(0x80000000u),
        DXGI_FORMAT_FORCE_UINT,
        static_cast<DXGI_FORMAT>(0x0000FFFFu),
    };
    for (std::size_t i = 0; i < sizeof(kBig) / sizeof(kBig[0]); ++i)
        check_cell(kBig[i], kFallbackView, false, "large value");
}

int main()
{
    test_shape();
    test_table_rows();
    test_unmapped();
    test_null_out();
    test_exhaustive();
    test_large_values();

    std::printf("NgxDepthSrvFmtTest: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
