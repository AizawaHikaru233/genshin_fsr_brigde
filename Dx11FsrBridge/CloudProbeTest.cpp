// CloudProbeTest.cpp —— CloudProbe 纯函数与状态机单测（无 GPU / 无 D3D11）。
//
// 编译定义：DX11FSRBRIDGE_CLOUD_PROBE=1 + CLOUD_PROBE_NO_D3D11=1。
// 覆盖：
//   1) 16 个 7.3.0 已知体积云/升采样着色器表查找（stage + fnv64 + size 精确匹配）；
//   2) DXBC RDEF 块解析（有 RDEF + 关键字 / 无 RDEF / 截断 / 畸形 chunk_count）；
//   3) format_mask_names 掩码格式化；
//   4) on_cs_created + on_cs_set_shader + shutdown 生命周期日志输出。

#include "CloudProbe.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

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

std::vector<std::string> g_logs;

void test_sink(const char *line)
{
    if (line != nullptr)
        g_logs.emplace_back(line);
}

bool any_log_contains(const char *needle)
{
    for (const auto &s : g_logs)
    {
        if (s.find(needle) != std::string::npos)
            return true;
    }
    return false;
}

void test_known_shader_table()
{
    using namespace cloud_probe;
    CHECK(k_known_shader_count == 16u);
    for (std::size_t i = 0; i < k_known_shader_count; ++i)
    {
        const KnownShader &e = k_known_shaders[i];
        const KnownShader *m = match_known_shader(e.stage, e.fnv64, e.bytecode_size);
        CHECK(m == &e);
    }
    // 错误 stage、错误长度、未知哈希必须拒绝
    const KnownShader &trace = k_known_shaders[1];
    CHECK(match_known_shader(ShaderStage::Pixel, trace.fnv64, trace.bytecode_size) == nullptr);
    CHECK(match_known_shader(ShaderStage::Compute, trace.fnv64, trace.bytecode_size + 1) == nullptr);
    CHECK(match_known_shader(ShaderStage::Compute, 0x123456789ABCDEF0ULL, 1280) == nullptr);
}

std::vector<std::uint8_t> make_dxbc_with_rdef(const char *payload_text)
{
    // 最小合法 DXBC：36 B 头 + 1 个 RDEF 块（8 B 块头 + payload）
    const std::size_t payload_len = std::strlen(payload_text);
    const std::size_t rdef_size = 8 + payload_len;
    const std::size_t total = 32 + 4 + rdef_size;
    std::vector<std::uint8_t> buf(total, 0);
    buf[0] = 'D'; buf[1] = 'X'; buf[2] = 'B'; buf[3] = 'C';
    auto put32 = [&](std::size_t off, std::uint32_t v)
    {
        buf[off] = static_cast<std::uint8_t>(v & 0xFF);
        buf[off + 1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
        buf[off + 2] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
        buf[off + 3] = static_cast<std::uint8_t>((v >> 24) & 0xFF);
    };
    put32(24, static_cast<std::uint32_t>(total));
    put32(28, 1); // chunk_count
    put32(32, 36); // chunk offset
    buf[36] = 'R'; buf[37] = 'D'; buf[38] = 'E'; buf[39] = 'F';
    put32(40, static_cast<std::uint32_t>(payload_len));
    std::memcpy(buf.data() + 44, payload_text, payload_len);
    return buf;
}

void test_dxbc_rdef()
{
    using namespace cloud_probe;

    {
        auto buf = make_dxbc_with_rdef("float4 _CascadeCloud0; Texture2D _CloudMap;");
        char match[32] {};
        CHECK(dxbc_rdef_has_cloud_keyword(buf.data(), buf.size(), match, sizeof(match)));
        CHECK(std::strcmp(match, "cascadecloud") == 0);
    }

    {
        auto buf = make_dxbc_with_rdef("cbuffer UnityPerCamera { float4 _WorldSpaceCameraPos; };");
        char match[32] {};
        CHECK(!dxbc_rdef_has_cloud_keyword(buf.data(), buf.size(), match, sizeof(match)));
        CHECK(match[0] == '\0');
    }

    {
        // 无 RDEF（只有 SHEX）的 DXBC（与游戏发行版实际 DXBC 形态一致）
        const std::uint8_t shex_only[48] = {
            'D', 'X', 'B', 'C',
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
            48, 0, 0, 0,   // total_size = 48
            1, 0, 0, 0,    // chunk_count = 1
            36, 0, 0, 0,   // chunk offset = 36
            'S', 'H', 'E', 'X',
            4, 0, 0, 0,    // chunk size = 4
            0, 0, 0, 0
        };
        char match[32] {};
        CHECK(!dxbc_rdef_has_cloud_keyword(shex_only, sizeof(shex_only), match, sizeof(match)));
    }

    {
        // 畸形 / 截断缓冲必须安全拒绝
        const std::uint8_t garbage[16] = { 'D', 'X', 'B', 'C', 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
        char match[32] {};
        CHECK(!dxbc_rdef_has_cloud_keyword(garbage, sizeof(garbage), match, sizeof(match)));
        CHECK(!dxbc_rdef_has_cloud_keyword(nullptr, 0, match, sizeof(match)));

        std::vector<std::uint8_t> bad_chunks(40, 0);
        bad_chunks[0] = 'D'; bad_chunks[1] = 'X'; bad_chunks[2] = 'B'; bad_chunks[3] = 'C';
        bad_chunks[24] = 40;
        bad_chunks[28] = 0xFF; // 巨大 chunk_count
        CHECK(!dxbc_rdef_has_cloud_keyword(bad_chunks.data(), bad_chunks.size(), match, sizeof(match)));
    }
}

void test_format_mask_names()
{
    using namespace cloud_probe;
    char out[192] {};

    format_mask_names(0, out, sizeof(out));
    CHECK(std::strcmp(out, "none") == 0);

    format_mask_names(1u << 1, out, sizeof(out));
    CHECK(std::strcmp(out, "TraceCloud") == 0);

    format_mask_names((1u << 1) | (1u << 11) | (1u << 15), out, sizeof(out));
    CHECK(std::strcmp(out, "TraceCloud,ResolveCascadeCloud7,CloudUpSample_3") == 0);
}

void test_lifecycle_logs()
{
    using namespace cloud_probe;
    g_logs.clear();
    configure(nullptr, &test_sink);
    log_startup();
    // configure(nullptr) 在非 Win32 或空路径下默认启用
    CHECK(enabled());
    CHECK(any_log_contains("cloud_probe_init enabled=1"));
    CHECK(any_log_contains("force_dispatch=0"));

    // 伪造一个 TraceCloud 指针 + 哈希（不触发 D3D11 访问路径）
    const KnownShader &trace = k_known_shaders[1];
    const int fake_shader = 0x1234;
    on_cs_created(&fake_shader, trace.fnv64, nullptr, trace.bytecode_size);
    CHECK(any_log_contains("cloud_probe_create stage=CS name=TraceCloud"));

    // 非云着色器创建不应记录 create 行
    const std::size_t before = g_logs.size();
    const int other_shader = 0x5678;
    on_cs_created(&other_shader, 0xDEADBEEFULL, nullptr, 64);
    CHECK(g_logs.size() == before);

    on_cs_set_shader(&fake_shader);
    on_dispatch(nullptr, 16, 8, 1);
    // 主动试派发：未按热键时 take 必须返回 false；已登记 CS 能被按序号取回。
    CHECK(!take_force_dispatch());
    CHECK(cs_dispatch_kernel_count() == 1u);
    void *shader_out = nullptr;
    const char *name_out = nullptr;
    std::uint64_t hash_out = 0;
    CHECK(cs_dispatch_kernel_at(0, &shader_out, &name_out, &hash_out));
    CHECK(shader_out == &fake_shader);
    CHECK(name_out != nullptr && std::strcmp(name_out, "TraceCloud") == 0);
    CHECK(hash_out == trace.fnv64);
    CHECK(!cs_dispatch_kernel_at(1, &shader_out, &name_out, &hash_out));
    shutdown();
    CHECK(any_log_contains("cloud_probe_summary"));
    CHECK(any_log_contains("cs_created=2"));
    CHECK(any_log_contains("dispatches=1"));
    CHECK(any_log_contains("TraceCloud"));
    CHECK(!enabled());
}

} // namespace

int main()
{
    std::printf("CloudProbeTest\n");
    test_known_shader_table();
    test_dxbc_rdef();
    test_format_mask_names();
    test_lifecycle_logs();
    if (g_failures == 0)
        std::printf("ALL PASS (%d checks)\n", g_checks);
    else
        std::printf("%d FAILURE(S) out of %d checks\n", g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
