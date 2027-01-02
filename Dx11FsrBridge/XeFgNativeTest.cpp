// XeFgNativeTest.cpp —— 原生 XeFG（dlssg-to-xefg）纯逻辑、NGX 参数表与 OSD 差量单测。
// 零 GPU / 零外部 DLL 依赖，在 NGX=ON 与 NGX=OFF 构型下均可编译并运行。

#include "XeFg/XeFgConfig.h"
#include "XeFg/XeFgLowLatency.h"
#include "XeFg/XeFgNgxParams.h"
#include "XeFg/XeFgFourPace.h"
#include "XeFg/XeFgDeferredReap.h"
#include "XeFg/XeFgSoftLowLatency.h"
#include "BridgeOsdLogic.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <process.h>
#include <string>
#include <type_traits>

namespace
{

int g_failures = 0;

void check(bool cond, const char *expr, int line)
{
    if (!cond)
    {
        std::fprintf(stderr, "[FAIL] line %d: %s\n", line, expr);
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void test_config_parsing()
{
    using namespace xefg_native;

    BackendMode m = BackendMode::Stock;
    CHECK(parse_backend_mode(L"auto", m) && m == BackendMode::Auto);
    CHECK(parse_backend_mode(L"  ", m) && m == BackendMode::Auto);
    CHECK(parse_backend_mode(L"WMMA", m) && m == BackendMode::WmmaAmd);
    CHECK(parse_backend_mode(L"  dp4a\t", m) && m == BackendMode::Dp4aAmd);
    CHECK(parse_backend_mode(L"Cuda", m) && m == BackendMode::CudaNvidia);
    CHECK(parse_backend_mode(L"stock", m) && m == BackendMode::Stock);
    CHECK(!parse_backend_mode(L"vulkan", m));
    CHECK(m == BackendMode::Stock); // 失败时保持原值不变
    CHECK(!parse_backend_mode(nullptr, m));
    CHECK(m == BackendMode::Stock);

    CHECK(std::strcmp(backend_mode_to_key(BackendMode::Auto), "auto") == 0);
    CHECK(std::strcmp(backend_mode_to_key(BackendMode::WmmaAmd), "wmma") == 0);
    CHECK(std::strcmp(backend_mode_to_key(BackendMode::Dp4aAmd), "dp4a") == 0);
    CHECK(std::strcmp(backend_mode_to_key(BackendMode::CudaNvidia), "cuda") == 0);
    CHECK(std::strcmp(backend_mode_to_key(BackendMode::Stock), "stock") == 0);

    std::string model = "bad";
    CHECK(parse_model_string(L"", model) && model.empty());
    CHECK(parse_model_string(nullptr, model) && model.empty());
    CHECK(parse_model_string(L"default", model) && model.empty());
    CHECK(parse_model_string(L"Default", model) && model.empty());
    CHECK(parse_model_string(L"auto", model) && model.empty());
    CHECK(parse_model_string(L"  AUTO ", model) && model.empty());
    CHECK(parse_model_string(L"0", model) && model.empty());
    CHECK(parse_model_string(L" 18 ", model) && model == "18");
    CHECK(parse_model_string(L"17", model) && model == "17");
    // build-37 已移除 Model 16/15：旧值需返回 false（由配置加载层平滑回退默认）且不得破坏原 out 值
    CHECK(!parse_model_string(L"16", model) && model == "17");
    CHECK(!parse_model_string(L"15", model) && model == "17");
    CHECK(!parse_model_string(L"19", model) && model == "17");
    CHECK(!parse_model_string(L"abc", model) && model == "17");

    // XeFgSharp 默认开启（1），与 dlssg-to-xefg 内置 Sharp blend 一致；XeFgCleanUi 默认关闭（0）
    const Config default_cfg {};
    CHECK(default_cfg.sharp == true);
    CHECK(default_cfg.async_compute == true);
    CHECK(default_cfg.clean_ui == false);
}

void test_gpu_classification()
{
    using namespace xefg_native;

    // RDNA4 (RX 9070 XT) -> WMMA + rdna4 layout
    {
        const GpuInfo g = classify_gpu(0x1002u, 0x7550u, "AMD Radeon RX 9070 XT", BackendMode::Auto);
        CHECK(g.selected_mode == BackendMode::WmmaAmd);
        CHECK(g.auto_wmma_layout == "rdna4");
    }
    // RDNA3 (RX 7900 XTX) -> WMMA + rdna3 layout
    {
        const GpuInfo g = classify_gpu(0x1002u, 0x744Cu, "AMD Radeon RX 7900 XTX", BackendMode::Auto);
        CHECK(g.selected_mode == BackendMode::WmmaAmd);
        CHECK(g.auto_wmma_layout == "rdna3");
    }
    // Navi 33 (0x73F0) 及 RDNA3.5 (0x1901/0x1902) 必须识别为 RDNA3 (WMMA)，不得落入 RDNA2
    {
        const GpuInfo g_n33 = classify_gpu(0x1002u, 0x73F0u, "", BackendMode::Auto);
        CHECK(g_n33.selected_mode == BackendMode::WmmaAmd);
        CHECK(g_n33.auto_wmma_layout == "rdna3");
        const GpuInfo g_1901 = classify_gpu(0x1002u, 0x1901u, "", BackendMode::Auto);
        CHECK(g_1901.selected_mode == BackendMode::WmmaAmd);
        CHECK(g_1901.auto_wmma_layout == "rdna3");
        const GpuInfo g_1902 = classify_gpu(0x1002u, 0x1902u, "", BackendMode::Auto);
        CHECK(g_1902.selected_mode == BackendMode::WmmaAmd);
        CHECK(g_1902.auto_wmma_layout == "rdna3");
        // 0x73EF / 0x73FF 仍归属 RDNA2 (DP4a)
        const GpuInfo g_73ef = classify_gpu(0x1002u, 0x73EFu, "", BackendMode::Auto);
        CHECK(g_73ef.selected_mode == BackendMode::Dp4aAmd);
        const GpuInfo g_73ff = classify_gpu(0x1002u, 0x73FFu, "", BackendMode::Auto);
        CHECK(g_73ff.selected_mode == BackendMode::Dp4aAmd);
        // NVIDIA 无 Tensor Core 的 TU106 GTX 变种（0x1F09/0x1F0A/0x1F0B）在空描述兜底分支不得误判 CUDA
        CHECK(classify_gpu(0x10DEu, 0x1F09u, "", BackendMode::Auto).selected_mode == BackendMode::Auto);
        CHECK(classify_gpu(0x10DEu, 0x1F0Au, "", BackendMode::Auto).selected_mode == BackendMode::Auto);
        CHECK(classify_gpu(0x10DEu, 0x1F0Bu, "", BackendMode::Auto).selected_mode == BackendMode::Auto);
    }
    // RDNA3.5 (890M iGPU) -> WMMA + rdna3 layout
    {
        const GpuInfo g = classify_gpu(0x1002u, 0x150Eu, "AMD Radeon 890M Graphics", BackendMode::Auto);
        CHECK(g.selected_mode == BackendMode::WmmaAmd);
        CHECK(g.auto_wmma_layout == "rdna3");
    }
    // RDNA2 (RX 6800 XT) -> DP4a
    {
        const GpuInfo g = classify_gpu(0x1002u, 0x73BFu, "AMD Radeon RX 6800 XT", BackendMode::Auto);
        CHECK(g.selected_mode == BackendMode::Dp4aAmd);
        CHECK(g.auto_wmma_layout.empty());
    }
    // Older AMD (Polaris RX 580) -> Auto
    {
        const GpuInfo g = classify_gpu(0x1002u, 0x67DFu, "Radeon RX 580 Series", BackendMode::Auto);
        CHECK(g.selected_mode == BackendMode::Auto);
    }
    // 老款 GCN 1.0 Radeon HD 7900 / HD 7600M / TeraScale HD 6950 / Polaris RX 640 不得误识别为 RDNA3/RDNA2
    {
        const GpuInfo g = classify_gpu(0x1002u, 0x6798u, "AMD Radeon HD 7900 Series", BackendMode::Auto);
        CHECK(g.selected_mode == BackendMode::Auto);
        CHECK(g.auto_wmma_layout.empty());
        const GpuInfo g_hd6 = classify_gpu(0x1002u, 0x6718u, "AMD Radeon HD 6950", BackendMode::Auto);
        CHECK(g_hd6.selected_mode == BackendMode::Auto);
        const GpuInfo g_hd6_noid = classify_gpu(0x1002u, 0u, "AMD Radeon HD 6950", BackendMode::Auto);
        CHECK(g_hd6_noid.selected_mode == BackendMode::Auto);
        const GpuInfo g_hd7600m = classify_gpu(0x1002u, 0x6840u, "AMD Radeon HD 7600M Series", BackendMode::Auto);
        CHECK(g_hd7600m.selected_mode == BackendMode::Auto && g_hd7600m.auto_wmma_layout.empty());
        const GpuInfo g_hd7600m_noid = classify_gpu(0x1002u, 0u, "AMD Radeon HD 7600M Series", BackendMode::Auto);
        CHECK(g_hd7600m_noid.selected_mode == BackendMode::Auto && g_hd7600m_noid.auto_wmma_layout.empty());
        const GpuInfo g_rx640 = classify_gpu(0x1002u, 0x6987u, "AMD Radeon RX 640", BackendMode::Auto);
        CHECK(g_rx640.selected_mode == BackendMode::Auto);
        const GpuInfo g_rx640_noid = classify_gpu(0x1002u, 0u, "AMD Radeon RX 640", BackendMode::Auto);
        CHECK(g_rx640_noid.selected_mode == BackendMode::Auto);
    }
    // RDNA2 Granite Ridge (0x13C0) / Steam Deck OLED Sephiroth (0x1435) / RDNA3 RX 7600M XT (0x7480)
    {
        const GpuInfo g_granite = classify_gpu(0x1002u, 0x13C0u, "AMD Radeon(TM) Graphics", BackendMode::Auto);
        CHECK(g_granite.selected_mode == BackendMode::Dp4aAmd && g_granite.auto_wmma_layout.empty());
        const GpuInfo g_deck_oled = classify_gpu(0x1002u, 0x1435u, "AMD Custom GPU 0932", BackendMode::Auto);
        CHECK(g_deck_oled.selected_mode == BackendMode::Dp4aAmd && g_deck_oled.auto_wmma_layout.empty());
        const GpuInfo g_7600m_xt = classify_gpu(0x1002u, 0x7480u, "AMD Radeon RX 7600M XT", BackendMode::Auto);
        CHECK(g_7600m_xt.selected_mode == BackendMode::WmmaAmd && g_7600m_xt.auto_wmma_layout == "rdna3");
    }
    // RDNA2 Mendocino / RDNA3.5 860M, 840M, Krackan Point
    {
        const GpuInfo g_mend = classify_gpu(0x1002u, 0x1506u, "AMD Radeon 610M Graphics", BackendMode::Auto);
        CHECK(g_mend.selected_mode == BackendMode::Dp4aAmd && g_mend.auto_wmma_layout.empty());
        const GpuInfo g_860m = classify_gpu(0x1002u, 0u, "AMD Radeon 860M Graphics", BackendMode::Auto);
        CHECK(g_860m.selected_mode == BackendMode::WmmaAmd && g_860m.auto_wmma_layout == "rdna3");
        const GpuInfo g_840m = classify_gpu(0x1002u, 0x1114u, "AMD Radeon 840M Graphics", BackendMode::Auto);
        CHECK(g_840m.selected_mode == BackendMode::WmmaAmd && g_840m.auto_wmma_layout == "rdna3");
    }
    // device_id=0 时按名称兜底识别
    {
        const GpuInfo g_r4 = classify_gpu(0x1002u, 0u, "AMD Radeon RX 9070 XT", BackendMode::Auto);
        CHECK(g_r4.selected_mode == BackendMode::WmmaAmd && g_r4.auto_wmma_layout == "rdna4");
        const GpuInfo g_r3 = classify_gpu(0x1002u, 0u, "AMD Radeon RX 7900 XTX", BackendMode::Auto);
        CHECK(g_r3.selected_mode == BackendMode::WmmaAmd && g_r3.auto_wmma_layout == "rdna3");
        const GpuInfo g_r2 = classify_gpu(0x1002u, 0u, "AMD Radeon RX 6700 XT", BackendMode::Auto);
        CHECK(g_r2.selected_mode == BackendMode::Dp4aAmd && g_r2.auto_wmma_layout.empty());
    }
    // NVIDIA RTX 4060 -> Cuda; 无 Tensor Core 的 GTX / MX / GT 系列 -> Auto（不强制 CUDA+WMMA）
    {
        const GpuInfo g = classify_gpu(0x10DEu, 0x28E0u, "NVIDIA GeForce RTX 4060 Laptop GPU", BackendMode::Auto);
        CHECK(g.selected_mode == BackendMode::CudaNvidia);
        const GpuInfo g_turing_noid = classify_gpu(0x10DEu, 0x1E04u, "", BackendMode::Auto);
        CHECK(g_turing_noid.selected_mode == BackendMode::CudaNvidia);
        const GpuInfo g_ampere_noid = classify_gpu(0x10DEu, 0x2204u, "", BackendMode::Auto);
        CHECK(g_ampere_noid.selected_mode == BackendMode::CudaNvidia);
        const GpuInfo g_gtx16 = classify_gpu(0x10DEu, 0x2182u, "NVIDIA GeForce GTX 1660 Ti", BackendMode::Auto);
        CHECK(g_gtx16.selected_mode == BackendMode::Auto);
        const GpuInfo g_gtx10 = classify_gpu(0x10DEu, 0x1B06u, "NVIDIA GeForce GTX 1080 Ti", BackendMode::Auto);
        CHECK(g_gtx10.selected_mode == BackendMode::Auto);
        const GpuInfo g_mx = classify_gpu(0x10DEu, 0x1F97u, "NVIDIA GeForce MX450", BackendMode::Auto);
        CHECK(g_mx.selected_mode == BackendMode::Auto);
        const GpuInfo g_gt = classify_gpu(0x10DEu, 0x1D01u, "NVIDIA GeForce GT 1030", BackendMode::Auto);
        CHECK(g_gt.selected_mode == BackendMode::Auto);
        // "Adapter" 不得因历史 "ada" 子串误判为 Ada 架构；明确 "Ada Generation" 应命中 CudaNvidia
        const GpuInfo g_grid_adapter =
            classify_gpu(0x10DEu, 0x1234u, "NVIDIA GRID Virtual Display Adapter", BackendMode::Auto);
        CHECK(g_grid_adapter.selected_mode == BackendMode::Auto);
        const GpuInfo g_rtx6000_ada =
            classify_gpu(0x10DEu, 0x26B1u, "NVIDIA RTX 6000 Ada Generation", BackendMode::Auto);
        CHECK(g_rtx6000_ada.selected_mode == BackendMode::CudaNvidia);
    }
    // Intel Arc -> Auto
    {
        const GpuInfo g = classify_gpu(0x8086u, 0xE20Bu, "Intel(R) Arc(TM) B580 Graphics", BackendMode::Auto);
        CHECK(g.selected_mode == BackendMode::Auto);
    }
    // Overrides
    {
        const GpuInfo g1 = classify_gpu(0x10DEu, 0x28E0u, "RTX 4060", BackendMode::Stock);
        CHECK(g1.selected_mode == BackendMode::Stock);
        const GpuInfo g2 = classify_gpu(0x1002u, 0x744Cu, "RX 7900 XTX", BackendMode::Dp4aAmd);
        CHECK(g2.selected_mode == BackendMode::Dp4aAmd);
        const GpuInfo g3 = classify_gpu(0x1002u, 0x73BFu, "RX 6800 XT", BackendMode::WmmaAmd);
        CHECK(g3.selected_mode == BackendMode::WmmaAmd);
        const GpuInfo g4 = classify_gpu(0x1002u, 0x744Cu, "RX 7900 XTX", BackendMode::CudaNvidia);
        CHECK(g4.selected_mode == BackendMode::CudaNvidia);
    }
}

void test_ngx_parameter_table()
{
    using namespace xefg_native;

    // 校验标准 NGX C ABI 与结果码常量（防止参数错位与缓存行跨界回归）
    static_assert(std::is_same_v<PFN_NgxD3D12InitExt,
                                 NgxResult (*)(unsigned long long, const wchar_t *, ID3D12Device *,
                                               std::uint32_t, const NgxFeatureCommonInfo *)>,
                  "NVSDK_NGX_D3D12_Init_Ext ABI mismatch");
    CHECK(kNgxResultFail == 0xBAD00000u);
    CHECK(kNgxResultFeatureNotSupported == 0xBAD00001u);
    CHECK(alignof(SimpleNgxParameter) >= 64u);

    SimpleNgxParameter storage;
    CHECK((reinterpret_cast<std::uintptr_t>(&storage) % 64u) == 0u);
    NgxParameter *p = &storage;

    int dummy_d11 = 1;
    int dummy_d12 = 2;
    int dummy_ptr = 3;
    auto *r11 = reinterpret_cast<ID3D11Resource *>(&dummy_d11);
    auto *r12 = reinterpret_cast<ID3D12Resource *>(&dummy_d12);
    void *raw = &dummy_ptr;

    p->Set("DLSSG.Width", 3840u);
    p->Set("DLSSG.Height", 2160u);
    p->Set("DLSSG.MultiFrameCount", 3u);
    p->Set("DLSSG.MultiFrameIndex", 2u);
    p->Set("FrameInterpolation.InterpolationTime", 0.5f);
    p->Set("Test.Double", 1.25);
    p->Set("Test.U64", 0x1122334455667788ull);
    p->Set("Test.Int", -42);
    p->Set("Test.D11", r11);
    p->Set("DLSSG.Backbuffer", r12);
    p->Set("DLSSG.CameraViewToClip", raw);

    unsigned int u32 = 0u;
    int i32 = 0;
    float f32 = 0.0f;
    double f64 = 0.0;
    unsigned long long u64 = 0ull;
    ID3D11Resource *out11 = nullptr;
    ID3D12Resource *out12 = nullptr;
    void *out_ptr = nullptr;

    CHECK(p->Get("DLSSG.Width", &u32) == kNgxResultSuccess && u32 == 3840u);
    CHECK(p->Get("DLSSG.Height", &i32) == kNgxResultSuccess && i32 == 2160);
    CHECK(p->Get("FrameInterpolation.InterpolationTime", &f32) == kNgxResultSuccess && std::fabs(f32 - 0.5f) < 1e-6f);
    CHECK(p->Get("Test.Double", &f64) == kNgxResultSuccess && std::fabs(f64 - 1.25) < 1e-9);
    CHECK(p->Get("Test.U64", &u64) == kNgxResultSuccess && u64 == 0x1122334455667788ull);
    CHECK(p->Get("Test.Int", &i32) == kNgxResultSuccess && i32 == -42);
    CHECK(p->Get("Test.D11", &out11) == kNgxResultSuccess && out11 == r11);
    CHECK(p->Get("DLSSG.Backbuffer", &out12) == kNgxResultSuccess && out12 == r12);
    CHECK(p->Get("DLSSG.CameraViewToClip", &out_ptr) == kNgxResultSuccess && out_ptr == raw);

    // 覆写已有键 + 验证 F64 -> int/uint 转换与负浮点/NaN 安全钳制
    p->Set("DLSSG.MultiFrameIndex", 3u);
    CHECK(p->Get("DLSSG.MultiFrameIndex", &u32) == kNgxResultSuccess && u32 == 3u);
    p->Set("Test.DoubleInt", 42.0);
    CHECK(p->Get("Test.DoubleInt", &u32) == kNgxResultSuccess && u32 == 42u);
    CHECK(p->Get("Test.DoubleInt", &i32) == kNgxResultSuccess && i32 == 42);
    p->Set("Test.NegFloat", -5.5f);
    CHECK(p->Get("Test.NegFloat", &u32) == kNgxResultSuccess && u32 == 0u);
    CHECK(p->Get("Test.NegFloat", &u64) == kNgxResultSuccess && u64 == 0ull);
    CHECK(p->Get("Test.NegFloat", &i32) == kNgxResultSuccess && i32 == -5);
    p->Set("Test.NanDouble", std::numeric_limits<double>::quiet_NaN());
    CHECK(p->Get("Test.NanDouble", &u32) == kNgxResultSuccess && u32 == 0u);
    CHECK(p->Get("Test.NanDouble", &i32) == kNgxResultSuccess && i32 == 0);

    // 验证 >= 39 字符超长键跨独立缓冲区 Set/Get 正常命中（无静默截断失效）
    {
        const char long_key_a[] = "DLSSG.VeryLongParameterNameBeyond39Chars.Alpha";
        const char long_key_b[] = "DLSSG.VeryLongParameterNameBeyond39Chars.Beta";
        char lookup_a[64] {};
        std::memcpy(lookup_a, long_key_a, sizeof(long_key_a));
        p->Set(long_key_a, 777u);
        p->Set(long_key_b, 888u);
        CHECK(p->Get(lookup_a, &u32) == kNgxResultSuccess && u32 == 777u);
        CHECK(p->Get(long_key_b, &u32) == kNgxResultSuccess && u32 == 888u);
    }

    // 验证编译期预哈希 XEFG_NGX_SET_FAST 与运行时 Get 100% 一致
    XEFG_NGX_SET_FAST(storage, "DLSSG.EnableInterp", 1u);
    XEFG_NGX_SET_FAST(storage, "FrameInterpolation.InterpolationTime", 0.25f);
    XEFG_NGX_SET_FAST(storage, "DLSSG.Backbuffer", r12);
    XEFG_NGX_SET_FAST(storage, "DLSSG.CameraViewToClip", raw);
    CHECK(p->Get("DLSSG.EnableInterp", &u32) == kNgxResultSuccess && u32 == 1u);
    CHECK(p->Get("FrameInterpolation.InterpolationTime", &f32) == kNgxResultSuccess && std::fabs(f32 - 0.25f) < 1e-6f);
    CHECK(p->Get("DLSSG.Backbuffer", &out12) == kNgxResultSuccess && out12 == r12);
    CHECK(p->Get("DLSSG.CameraViewToClip", &out_ptr) == kNgxResultSuccess && out_ptr == raw);

    // 缺失 / 非法参数
    CHECK(p->Get("NonExistent.Key", &u32) == kNgxResultFail);
    CHECK(p->Get(nullptr, &u32) == kNgxResultInvalidParam);
    CHECK(p->Get("DLSSG.Width", static_cast<unsigned int *>(nullptr)) == kNgxResultInvalidParam);

    // Reset + 触发 occupied >= 80 HardClear 路径回归
    p->Reset();
    CHECK(p->Get("DLSSG.Width", &u32) == kNgxResultFail);
    for (unsigned int i = 0; i < 90u; ++i)
    {
        char key[32] {};
        std::snprintf(key, sizeof(key), "Key.%u", i);
        p->Set(key, i * 10u);
    }
    for (unsigned int i = 0; i < 90u; ++i)
    {
        char key[32] {};
        std::snprintf(key, sizeof(key), "Key.%u", i);
        CHECK(p->Get(key, &u32) == kNgxResultSuccess && u32 == i * 10u);
    }
    p->Reset(); // occupied >= 80 触发 HardClear
    CHECK(p->Get("Key.0", &u32) == kNgxResultFail);
    p->Set("Key.AfterHardClear", 1234u);
    CHECK(p->Get("Key.AfterHardClear", &u32) == kNgxResultSuccess && u32 == 1234u);

    // >128 键满表安全不崩溃 + 已存在键可覆写 + Reset() 恢复可用 + 低负载代标号递增隔离
    {
        SimpleNgxParameter full_table;
        NgxParameter *fp = &full_table;
        for (unsigned int i = 0; i < 160u; ++i)
        {
            char key[32] {};
            std::snprintf(key, sizeof(key), "FullKey.%u", i);
            fp->Set(key, 1000u + i);
        }
        // 前 128 槽全部可安全读出，超限键 [128..159] 不崩溃且返回 Fail
        for (unsigned int i = 0; i < SimpleNgxParameter::kTableSize; ++i)
        {
            char key[32] {};
            std::snprintf(key, sizeof(key), "FullKey.%u", i);
            CHECK(fp->Get(key, &u32) == kNgxResultSuccess && u32 == 1000u + i);
        }
        for (unsigned int i = SimpleNgxParameter::kTableSize; i < 160u; ++i)
        {
            char key[32] {};
            std::snprintf(key, sizeof(key), "FullKey.%u", i);
            CHECK(fp->Get(key, &u32) == kNgxResultFail);
        }
        // 满表状态下覆写已有键仍成功
        fp->Set("FullKey.0", 9999u);
        CHECK(fp->Get("FullKey.0", &u32) == kNgxResultSuccess && u32 == 9999u);

        // Reset() 触发 HardClear 后满表恢复可用，原先溢出键可正常写入并读出
        fp->Reset();
        CHECK(fp->Get("FullKey.0", &u32) == kNgxResultFail);
        CHECK(fp->Get("FullKey.127", &u32) == kNgxResultFail);
        fp->Set("FullKey.128", 4242u);
        fp->Set("FullKey.159", 5353u);
        CHECK(fp->Get("FullKey.128", &u32) == kNgxResultSuccess && u32 == 4242u);
        CHECK(fp->Get("FullKey.159", &u32) == kNgxResultSuccess && u32 == 5353u);

        // 低负载（occupied < 80）连续多代 Reset()：代标号递增隔离旧代键，且同键可跨代原地复用
        fp->Reset();
        for (unsigned int gen = 1u; gen <= 5u; ++gen)
        {
            char prev_only_key[32] {};
            std::snprintf(prev_only_key, sizeof(prev_only_key), "GenOnly.%u", gen - 1u);
            if (gen > 1u)
                CHECK(fp->Get(prev_only_key, &u32) == kNgxResultFail);

            char cur_only_key[32] {};
            std::snprintf(cur_only_key, sizeof(cur_only_key), "GenOnly.%u", gen);
            fp->Set("GenShared", gen * 100u);
            fp->Set(cur_only_key, gen * 10u);
            CHECK(fp->Get("GenShared", &u32) == kNgxResultSuccess && u32 == gen * 100u);
            CHECK(fp->Get(cur_only_key, &u32) == kNgxResultSuccess && u32 == gen * 10u);

            fp->Reset();
            CHECK(fp->Get("GenShared", &u32) == kNgxResultFail);
            CHECK(fp->Get(cur_only_key, &u32) == kNgxResultFail);
        }
    }
}

void test_motion_params()
{
    using namespace xefg_native;
    struct Rect
    {
        unsigned left, top, width, height;
    };
    SimpleNgxParameter params;
    D3D12_RESOURCE_DESC desc {};
    desc.Width = 2560u;
    desc.Height = 1440u;
    float x = 0.0f, y = 0.0f;
    unsigned value = 0u;

    set_motion_params(params, Rect {}, desc, true, 1.0f / 2560.0f, -1.0f / 1440.0f);
    CHECK(params.Get("DLSSG.MvecScaleX", &x) == kNgxResultSuccess && std::abs(x - 1.0f) < 1e-6f);
    CHECK(params.Get("DLSSG.MvecScaleY", &y) == kNgxResultSuccess && std::abs(y + 1.0f) < 1e-6f);

    params.Reset();
    const Rect crop { 64u, 32u, 2304u, 1296u };
    set_motion_params(params, crop, desc, true, -2.0f / 2304.0f, 0.5f / 1296.0f);
    CHECK(params.Get("DLSSG.MvecScaleX", &x) == kNgxResultSuccess && std::abs(x + 2.0f) < 1e-6f);
    CHECK(params.Get("DLSSG.MvecScaleY", &y) == kNgxResultSuccess && std::abs(y - 0.5f) < 1e-6f);
    CHECK(params.Get("DLSSG.MVecsSubrectBaseX", &value) == kNgxResultSuccess && value == crop.left);
    CHECK(params.Get("DLSSG.MVecsSubrectBaseY", &value) == kNgxResultSuccess && value == crop.top);
    CHECK(params.Get("DLSSG.MVecsSubrectWidth", &value) == kNgxResultSuccess && value == crop.width);
    CHECK(params.Get("DLSSG.MVecsSubrectHeight", &value) == kNgxResultSuccess && value == crop.height);

    params.Reset();
    set_motion_params(params, Rect { 1u, 0u, 2560u, 720u }, desc, true,
                      std::numeric_limits<float>::infinity(), 1.0f);
    CHECK(params.Get("DLSSG.MVecsSubrectWidth", &value) != kNgxResultSuccess);
    CHECK(params.Get("DLSSG.MvecScaleX", &x) == kNgxResultSuccess && x == 1.0f);
    CHECK(params.Get("DLSSG.MvecScaleY", &y) == kNgxResultSuccess && y == 1440.0f);

    params.Reset();
    set_motion_params(params, crop, desc, false, 1.0f, 1.0f);
    CHECK(params.Get("DLSSG.MvecScaleX", &x) == kNgxResultSuccess && x == 1.0f);
    CHECK(params.Get("DLSSG.MvecScaleY", &y) == kNgxResultSuccess && y == 1.0f);
}

void test_four_pace()
{
    using namespace xefg_native;

    // 模拟单个呈现线程，时间单位为微秒。每组最后一次提交是第 4 拍。
    FourPace pace;
    double ready = 100000000.0;
    double last = 0.0;
    auto tick = [&](double delta, double fallback, bool waited)
    {
        ready += delta;
        const auto plan = pace.begin(ready, last, fallback, waited);
        CHECK(plan.step >= 350.0 && plan.step <= 20000.0);
        CHECK(plan.first >= ready && plan.first >= last);
        CHECK(plan.first - ready <= (waited ? 4400.0 : plan.step) + 0.001);
        last = plan.first + 3.0 * plan.step;
        pace.finish(last, last, plan.step);
        return plan;
    };

    // 稳定后不应每组重复累加首拍储备。
    for (int i = 0; i < 24; ++i)
        tick(44000.0, 44000.0, true);
    const double start = last;
    for (int i = 0; i < 128; ++i)
        CHECK(std::abs(tick(44000.0, 44000.0, true).step - 11000.0) < 0.01);
    CHECK(std::abs((last - start) - 128.0 * 44000.0) < 0.01);

    // CPU 估计仍停在 44 ms 时，连续的 56 ms 首帧间隔也应被采纳。
    for (int i = 0; i < 48; ++i)
        tick(56000.0, 44000.0, true);
    CHECK(std::abs(tick(56000.0, 44000.0, true).step - 14000.0) < 0.01);

    // 长停后用本包的估计重新起拍，不继承旧周期和相位。
    const auto after_pause = tick(180000.0, 32000.0, true);
    CHECK(after_pause.first == ready);
    CHECK(std::abs(after_pause.step - 8000.0) < 0.01);

    // 切回 4× 时首帧已就绪，仍与上一组的真实帧保持一拍，避免连发。
    pace.reset();
    ready = last;
    const double before_switch = last;
    const auto early = tick(500.0, 40000.0, false);
    CHECK(std::abs(early.first - before_switch - 10000.0) < 0.01);

    // 交替早到和等待，始终没有两次连续可靠的就绪时间，仍须跟上源帧变化。
    pace.reset();
    tick(44000.0, 44000.0, true);
    for (int i = 0; i < 160; ++i)
        tick(48000.0, 48000.0, (i & 1) != 0);
    CHECK(std::abs(tick(48000.0, 48000.0, false).step - 12000.0) < 1.0);

    // 在最短有效周期下模拟末拍晚到，检查纠偏后的步长下限。
    pace.reset();
    ready += 44000.0;
    const auto fast = pace.begin(ready, last, 1500.0, true);
    last = ready + 1387.5;
    pace.finish(fast.first + 3.0 * fast.step, last, fast.step);
    tick(1500.0, 1500.0, true);

    // 20 ms 上限同时约束正常相位调整和来不及追上目标时的补偿。
    pace.reset();
    tick(80000.0, 80000.0, true);
    tick(80000.0, 80000.0, true);
    tick(100000.0, 80000.0, true);

    // 3× 模式（total_frames = 3，每组 G0/G1/R 共 3 拍）：验证稳态零漂移、负载变化与 3×->4× 切档重置。
    pace.reset();
    ready = last;
    auto tick3 = [&](double delta, double fallback, bool waited)
    {
        ready += delta;
        const auto plan = pace.begin(ready, last, fallback, waited, 3u);
        CHECK(plan.step >= 350.0 && plan.step <= 20000.0);
        CHECK(plan.first >= ready && plan.first >= last);
        CHECK(plan.first - ready <= (waited ? 4400.0 : plan.step) + 0.001);
        last = plan.first + 2.0 * plan.step;
        pace.finish(last, last, plan.step);
        return plan;
    };
    for (int i = 0; i < 24; ++i)
        tick3(9900.0, 9900.0, true);
    const double start3 = last;
    for (int i = 0; i < 128; ++i)
        CHECK(std::abs(tick3(9900.0, 9900.0, true).step - 3300.0) < 0.01);
    CHECK(std::abs((last - start3) - 128.0 * 9900.0) < 0.01);

    for (int i = 0; i < 48; ++i)
        tick3(15000.0, 9900.0, true);
    CHECK(std::abs(tick3(15000.0, 9900.0, true).step - 5000.0) < 0.01);

    // 切回 3× 且首图早到时，仍与上一组末帧错开一拍（1/3 周期），避免连发。
    pace.reset();
    ready = last;
    const double before_switch3 = last;
    const auto early3 = tick3(500.0, 9900.0, false);
    CHECK(std::abs(early3.first - before_switch3 - 3300.0) < 0.01);

    // 3× 切回 4× 时 total_frames 变化必须重置旧相位与周期，首拍直接落在 ready 且步长按 1/4 计算。
    ready = last + 12000.0;
    const auto switched = pace.begin(ready, last, 12000.0, true, 4u);
    CHECK(switched.first == ready);
    CHECK(std::abs(switched.step - 3000.0) < 0.01);
    last = switched.first + 3.0 * switched.step;
    pace.finish(last, last, switched.step);

    // 4× 切回 3× 时同样重置旧相位与周期，步长按 1/3 计算。
    ready = last + 9000.0;
    const auto back_to_3x = pace.begin(ready, last, 9000.0, true, 3u);
    CHECK(back_to_3x.first == ready);
    CHECK(std::abs(back_to_3x.step - 3000.0) < 0.01);

    // 非法小倍率 total_frames=0 夹紧至 2（防除零），NaN fallback 回退安全周期不传播 NaN。
    ready += 10000.0;
    const auto clamped = pace.begin(ready, last, std::numeric_limits<double>::quiet_NaN(), true, 0u);
    CHECK(std::isfinite(clamped.first) && std::isfinite(clamped.step));
    CHECK(clamped.step >= 350.0 && clamped.step <= 20000.0);
}

void test_first_generated_gate()
{
    using xefg_native::FirstGeneratedGate;
    FirstGeneratedGate gate;
    const auto queued = FirstGeneratedGate::Clock::time_point {};
    CHECK(!gate.take(7u).fence);
    CHECK(!gate.replace(101u, 7u, queued));
    CHECK(!gate.take(8u).fence);
    const auto first = gate.take(7u);
    CHECK(first.fence == 101u && first.deadline == queued + std::chrono::milliseconds(65));
    CHECK(!gate.take(7u).fence);

    // 第二个生产线程替换等待目标时，必须唤醒第一个线程。旧组迟到不能清除新组。
    CHECK(gate.replace(102u, 8u, queued));
    CHECK(!gate.finish(first.fence));
    CHECK(gate.take(8u).fence == 102u);
    CHECK(gate.finish(102u));
    CHECK(!gate.pending.fence);

    // 首图在 Sleep 返回前已完成，无人等待，也不再发放旧组。
    CHECK(!gate.replace(103u, 7u, queued));
    CHECK(!gate.finish(103u));
    CHECK(!gate.take(7u).fence);
    CHECK(!gate.replace(104u, 7u, queued));
    CHECK(gate.take(7u).fence == 104u);
    CHECK(gate.cancel());
    CHECK(!gate.pending.fence && !gate.cancel());
}

void test_low_latency_abi_layout()
{
    using namespace xefg_native;

    // 钉住 AMD Anti-Lag 2 与 NVIDIA NVAPI Reflex 结构体尺寸/偏移/版本字（与驱动二进制契约逐字节对齐）
    CHECK(sizeof(AmdAntiLag2UpdateData) == 0x20u);
    CHECK(offsetof(AmdAntiLag2UpdateData, uiSize) == 0x00u);
    CHECK(offsetof(AmdAntiLag2UpdateData, uiVersion) == 0x04u);
    CHECK(offsetof(AmdAntiLag2UpdateData, uiMode) == 0x08u);
    CHECK(offsetof(AmdAntiLag2UpdateData, maxFPS) == 0x1Cu);

    CHECK(sizeof(NvSetSleepModeParamsV1) == 0x2Cu);
    CHECK(kNvSetSleepModeVer1 == 0x0001002Cu);
    CHECK(offsetof(NvSetSleepModeParamsV1, bLowLatencyMode) == 0x04u);
    CHECK(offsetof(NvSetSleepModeParamsV1, bLowLatencyBoost) == 0x05u);
    CHECK(offsetof(NvSetSleepModeParamsV1, minimumIntervalUs) == 0x08u);
    CHECK(offsetof(NvSetSleepModeParamsV1, bUseMarkersToOptimize) == 0x0Cu);

    CHECK(sizeof(NvLatencyMarkerParamsV1) == 0x58u);
    CHECK(kNvLatencyMarkerVer1 == 0x00010058u);
    CHECK(offsetof(NvLatencyMarkerParamsV1, frameID) == 0x08u);
    CHECK(offsetof(NvLatencyMarkerParamsV1, markerType) == 0x10u);
}

void test_osd_logic_xefg_integration()
{
    using namespace bridge_osd_logic;

    EditableConfig saved {};
    EditableConfig cur = saved;
    CHECK(!has_any_changes(saved, cur));
    CHECK(!has_restart_changes(saved, cur, true, true, true, false, true));

    // Selecting FbFrameGenBackend=xefg (3) requires restart and writes "xefg"
    cur.fb_frame_gen_backend = 3;
    CHECK(has_any_changes(saved, cur));
    CHECK(has_restart_changes(saved, cur, true, true, true, false, true));
    auto edits = build_ini_edits(cur, &saved);
    CHECK(edits.size() == 1u);
    if (edits.size() == 1u)
    {
        CHECK(edits[0].key == "FbFrameGenBackend");
        CHECK(edits[0].value == "xefg");
    }

    // Clamp out-of-range fb_frame_gen_backend -> "xefg"
    cur.fb_frame_gen_backend = 99;
    edits = build_ini_edits(cur, &saved);
    CHECK(edits.size() == 1u && edits[0].value == "xefg");

    // XeFgMode hot-switch when fg_is_xefg == true, restart when fg_is_xefg == false
    cur = saved;
    cur.xefg_mode = 5;
    cur.xefg_dynamic_target_fps = 165;
    CHECK(has_any_changes(saved, cur));
    CHECK(!has_restart_changes(saved, cur, true, true, true, false, true));
    CHECK(has_restart_changes(saved, cur, true, true, true, false, false));
    edits = build_ini_edits(cur, &saved);
    CHECK(edits.size() == 1u && edits[0].key == "XeFgMode" && edits[0].value == "dynamic:165");

    // Restart-only XeFG fields emit exact INI keys
    CHECK(saved.xefg_sharp == true);
    CHECK(saved.xefg_clean_ui == false);
    cur = saved;
    cur.xefg_backend = 1;       // wmma
    cur.xefg_model = 1;         // "18"
    cur.xefg_clean_ui = true;   // "1"
    cur.xefg_sharp = false;     // "0"
    cur.xefg_async_compute = false; // "0"
    CHECK(has_restart_changes(saved, cur, true, true, true, false, true));
    edits = build_ini_edits(cur, &saved);
    CHECK(edits.size() == 5u);
    auto find_edit = [&](const char *k) -> std::string {
        for (const auto &e : edits)
            if (e.key == k) return e.value;
        return "<MISSING>";
    };
    CHECK(find_edit("XeFgBackend") == "wmma");
    CHECK(find_edit("XeFgModel") == "18");
    CHECK(find_edit("XeFgCleanUi") == "1");
    CHECK(find_edit("XeFgSharp") == "0");
    CHECK(find_edit("XeFgAsyncCompute") == "0");

    // Model helper round-trip（build-37 仅保留 18 / 17，移除的 16 / 15 与越界索引均回退默认 ""）
    CHECK(xefg_model_str_to_idx("") == 0 && std::strcmp(xefg_model_idx_to_str(0), "") == 0);
    CHECK(xefg_model_str_to_idx("18") == 1 && std::strcmp(xefg_model_idx_to_str(1), "18") == 0);
    CHECK(xefg_model_str_to_idx("17") == 2 && std::strcmp(xefg_model_idx_to_str(2), "17") == 0);
    CHECK(xefg_model_str_to_idx("16") == 0 && std::strcmp(xefg_model_idx_to_str(3), "") == 0);
    CHECK(xefg_model_str_to_idx("15") == 0 && std::strcmp(xefg_model_idx_to_str(4), "") == 0);
}

void test_input_bank_tracker()
{
    using namespace xefg_native;

    int d0 = 0, m0 = 0, h0 = 0;
    int d1 = 0, m1 = 0, h1 = 0;
    int d2 = 0, m2 = 0, h2 = 0;
    int d3 = 0, m3 = 0, h3 = 0;
    const InputBankKey k0 { &d0, &m0, &h0 };
    const InputBankKey k1 { &d1, &m1, &h1 };
    const InputBankKey k2 { &d2, &m2, &h2 };
    const InputBankKey k3 { &d3, &m3, &h3 };

    CHECK(k0.valid() && !k0.has_internal_alias() && k0.equals(k0) && !k0.equals(k1));
    CHECK(input_keys_disjoint(k0, k1));
    CHECK(!input_keys_disjoint(k0, k0));

    // 1) 冷启动 F0 -> F1 -> F2 -> F3 稳态 ping-pong 围栏序列 [10, 10, 20, 30]
    {
        InputBankTracker tr {};
        CHECK(!tr.has_pending_zero_copy());

        const InputBankDecision dec0 = tr.evaluate(k0, true);
        CHECK(dec0.allow_zero_copy && !dec0.need_flush_prev_eval && dec0.bank_idx == 0u && dec0.report_eval_fv == 0u);
        const std::uint64_t pub0 = tr.commit_zero_copy(dec0, k0, 10u);
        CHECK(pub0 == 10u && !tr.has_two_banks && tr.last_bank == 0 && tr.has_pending_zero_copy());

        const InputBankDecision dec1 = tr.evaluate(k1, true);
        CHECK(dec1.allow_zero_copy && !dec1.need_flush_prev_eval && dec1.bank_idx == 1u && dec1.report_eval_fv == 10u);
        const std::uint64_t pub1 = tr.commit_zero_copy(dec1, k1, 20u);
        CHECK(pub1 == 10u && tr.has_two_banks && tr.last_bank == 1 && tr.last_submitted_eval_fv == 20u);

        const InputBankDecision dec2 = tr.evaluate(k0, true);
        CHECK(dec2.allow_zero_copy && !dec2.need_flush_prev_eval && dec2.bank_idx == 0u && dec2.report_eval_fv == 20u);
        const std::uint64_t pub2 = tr.commit_zero_copy(dec2, k0, 30u);
        CHECK(pub2 == 20u && tr.has_two_banks && tr.last_bank == 0 && tr.bank_eval_fv[0] == 30u);

        const InputBankDecision dec3 = tr.evaluate(k1, true);
        CHECK(dec3.allow_zero_copy && !dec3.need_flush_prev_eval && dec3.bank_idx == 1u && dec3.report_eval_fv == 30u);
        const std::uint64_t pub3 = tr.commit_zero_copy(dec3, k1, 40u);
        CHECK(pub3 == 30u && tr.has_two_banks && tr.last_bank == 1 && tr.bank_eval_fv[1] == 40u);
    }

    // 2) 单缓冲 / 指针重叠退化 + commit_snapshot()
    {
        InputBankTracker tr {};
        const InputBankDecision dec0 = tr.evaluate(k0, true);
        CHECK(tr.commit_zero_copy(dec0, k0, 10u) == 10u);

        // 完全同指针（单缓冲）
        const InputBankDecision dec_same = tr.evaluate(k0, true);
        CHECK(!dec_same.allow_zero_copy && dec_same.need_flush_prev_eval);
        tr.commit_snapshot();
        CHECK(!tr.has_pending_zero_copy() && tr.last_bank == -1 && !tr.has_two_banks);

        // 部分指针重叠（depth 独立、mvecs 复用）
        const InputBankDecision dec_re0 = tr.evaluate(k0, true);
        CHECK(tr.commit_zero_copy(dec_re0, k0, 15u) == 15u);
        const InputBankKey partial_overlap { &d1, &m0, &h1 };
        const InputBankDecision dec_ov = tr.evaluate(partial_overlap, true);
        CHECK(!dec_ov.allow_zero_copy && dec_ov.need_flush_prev_eval);
        tr.commit_snapshot();
        CHECK(!tr.has_pending_zero_copy());
    }

    // 3) 同帧内部别名防御与无效空指针
    {
        const InputBankKey alias_dm { &d0, &d0, &h0 };
        const InputBankKey alias_dh { &d0, &m0, &d0 };
        const InputBankKey alias_mh { &d0, &m0, &m0 };
        const InputBankKey missing_m { &d0, nullptr, &h0 };
        CHECK(alias_dm.has_internal_alias());
        CHECK(alias_dh.has_internal_alias());
        CHECK(alias_mh.has_internal_alias());
        CHECK(!missing_m.valid());

        InputBankTracker tr {};
        const InputBankDecision dec0 = tr.evaluate(k0, true);
        CHECK(tr.commit_zero_copy(dec0, k0, 10u) == 10u);

        const InputBankDecision d_dm = tr.evaluate(alias_dm, true);
        CHECK(!d_dm.allow_zero_copy && d_dm.need_flush_prev_eval);
        const InputBankDecision d_dh = tr.evaluate(alias_dh, true);
        CHECK(!d_dh.allow_zero_copy && d_dh.need_flush_prev_eval);
        const InputBankDecision d_mh = tr.evaluate(alias_mh, true);
        CHECK(!d_mh.allow_zero_copy && d_mh.need_flush_prev_eval);
        const InputBankDecision d_inv = tr.evaluate(missing_m, true);
        CHECK(!d_inv.allow_zero_copy && d_inv.need_flush_prev_eval);
    }

    // 4) hudless 动态从 nullptr 出现 / 消失（互异保持 zero-copy；与 prev 重叠则退化）
    {
        const InputBankKey k0_nohud { &d0, &m0, nullptr };
        const InputBankKey k1_nohud { &d1, &m1, nullptr };
        InputBankTracker tr {};

        const InputBankDecision d0_dec = tr.evaluate(k0_nohud, true);
        CHECK(d0_dec.allow_zero_copy && tr.commit_zero_copy(d0_dec, k0_nohud, 10u) == 10u);
        const InputBankDecision d1_dec = tr.evaluate(k1_nohud, true);
        CHECK(d1_dec.allow_zero_copy && tr.commit_zero_copy(d1_dec, k1_nohud, 20u) == 10u);

        // bank 0 动态出现互异 hudless (h0) -> 保持 zero-copy
        const InputBankDecision d2_dec = tr.evaluate(k0, true);
        CHECK(d2_dec.allow_zero_copy && !d2_dec.need_flush_prev_eval && d2_dec.bank_idx == 0u);
        CHECK(tr.commit_zero_copy(d2_dec, k0, 30u) == 20u);

        // bank 1 若复用 prev(bank 0) 的 h0 -> 重叠强制退化并 flush
        const InputBankKey k1_shared_hud { &d1, &m1, &h0 };
        const InputBankDecision d_bad = tr.evaluate(k1_shared_hud, true);
        CHECK(!d_bad.allow_zero_copy && d_bad.need_flush_prev_eval);

        // bank 1 使用独立 h1 -> 保持 zero-copy；下帧 bank 0 hudless 消失 -> 仍保持 zero-copy
        const InputBankDecision d3_dec = tr.evaluate(k1, true);
        CHECK(d3_dec.allow_zero_copy && !d3_dec.need_flush_prev_eval && d3_dec.bank_idx == 1u);
        CHECK(tr.commit_zero_copy(d3_dec, k1, 40u) == 30u);

        const InputBankDecision d4_dec = tr.evaluate(k0_nohud, true);
        CHECK(d4_dec.allow_zero_copy && !d4_dec.need_flush_prev_eval && d4_dec.bank_idx == 0u);
        CHECK(tr.commit_zero_copy(d4_dec, k0_nohud, 50u) == 40u);
    }

    // 5) hw_eligible = false（非 COMMON / is_ds / 非 async_compute）强制退化并要求 flush
    {
        InputBankTracker tr {};
        const InputBankDecision cold_inelig = tr.evaluate(k0, false);
        CHECK(!cold_inelig.allow_zero_copy && !cold_inelig.need_flush_prev_eval);

        const InputBankDecision d0_dec = tr.evaluate(k0, true);
        CHECK(tr.commit_zero_copy(d0_dec, k0, 10u) == 10u);
        const InputBankDecision hot_inelig = tr.evaluate(k1, false);
        CHECK(!hot_inelig.allow_zero_copy && hot_inelig.need_flush_prev_eval);
    }

    // 6) 出现第 3 套纹理 (D2, M2, H2) -> need_flush_prev_eval=true, bank_idx=0 并按冷启动重新配对
    {
        InputBankTracker tr {};
        CHECK(tr.commit_zero_copy(tr.evaluate(k0, true), k0, 10u) == 10u);
        CHECK(tr.commit_zero_copy(tr.evaluate(k1, true), k1, 20u) == 10u);
        CHECK(tr.has_two_banks);

        const InputBankDecision d_third = tr.evaluate(k2, true);
        CHECK(d_third.allow_zero_copy && d_third.need_flush_prev_eval &&
              d_third.bank_idx == 0u && d_third.report_eval_fv == 0u);
        // 镜像 PresentImpl 真实流程：need_flush_prev_eval 触发 FlushZeroCopyEvalFence() -> reset()
        tr.reset();
        const std::uint64_t pub_third = tr.commit_zero_copy(d_third, k2, 30u);
        CHECK(pub_third == 30u && !tr.has_two_banks && tr.last_bank == 0 && tr.bank_eval_fv[0] == 30u);

        // 随后新双缓冲 (k2, k3) 重新配对并进入稳态
        const InputBankDecision d_fourth = tr.evaluate(k3, true);
        CHECK(d_fourth.allow_zero_copy && !d_fourth.need_flush_prev_eval &&
              d_fourth.bank_idx == 1u && d_fourth.report_eval_fv == 30u);
        CHECK(tr.commit_zero_copy(d_fourth, k3, 40u) == 30u);
        CHECK(tr.has_two_banks && tr.last_bank == 1);
    }

    // 7) reset() 清空待等状态；模拟排空后 commit_zero_copy 自动安全回报 cur_final_fv；cur_final_fv == 0u 防御断言
    {
        InputBankTracker tr {};
        CHECK(tr.commit_zero_copy(tr.evaluate(k0, true), k0, 10u) == 10u);
        CHECK(tr.commit_zero_copy(tr.evaluate(k1, true), k1, 20u) == 10u);
        const InputBankDecision d_before_drain = tr.evaluate(k0, true);
        CHECK(d_before_drain.report_eval_fv == 20u);

        tr.reset();
        CHECK(!tr.has_pending_zero_copy() && !tr.has_two_banks && tr.last_bank == -1 &&
              tr.last_submitted_eval_fv == 0u && tr.bank_eval_fv[0] == 0u && tr.bank_eval_fv[1] == 0u);

        // 即使拿着排空前的旧 decision 调 commit_zero_copy，也因 last_bank == -1 安全回报 cur_final_fv
        CHECK(tr.commit_zero_copy(d_before_drain, k0, 30u) == 30u);
        CHECK(!tr.has_two_banks && tr.last_bank == 0 && tr.bank_eval_fv[0] == 30u);

        // cur_final_fv == 0u 防御：冷启动或后续提交 0 围栏后，has_pending_zero_copy() 必为 false
        InputBankTracker tr_zero {};
        CHECK(tr_zero.commit_zero_copy(tr_zero.evaluate(k0, true), k0, 0u) == 0u);
        CHECK(!tr_zero.has_pending_zero_copy() && !tr_zero.prev_was_zero_copy);
        CHECK(tr_zero.commit_zero_copy(tr_zero.evaluate(k1, true), k1, 0u) == 0u);
        CHECK(!tr_zero.has_pending_zero_copy() && !tr_zero.prev_was_zero_copy);
    }
}

void test_camera_pose_params()
{
    using namespace xefg_native;

    SimpleNgxParameter p;
    const float pos[3] = { 10.5f, 20.25f, -30.75f };
    const float right[3] = { 1.0f, 0.0f, 0.0f };
    const float up[3] = { 0.0f, 1.0f, 0.0f };
    const float fwd[3] = { 0.0f, 0.0f, 1.0f };
    CHECK(set_camera_pose_params(p, pos, right, up, fwd));

    auto get_f = [&](const char *k) -> float
    {
        float out = -999.0f;
        CHECK(p.Get(k, &out) == kNgxResultSuccess);
        return out;
    };
    CHECK(get_f("DLSSG.CameraPosX") == 10.5f);
    CHECK(get_f("DLSSG.CameraPosY") == 20.25f);
    CHECK(get_f("DLSSG.CameraPosZ") == -30.75f);
    CHECK(get_f("DLSSG.CameraRightX") == 1.0f);
    CHECK(get_f("DLSSG.CameraRightY") == 0.0f);
    CHECK(get_f("DLSSG.CameraRightZ") == 0.0f);
    CHECK(get_f("DLSSG.CameraUpX") == 0.0f);
    CHECK(get_f("DLSSG.CameraUpY") == 1.0f);
    CHECK(get_f("DLSSG.CameraUpZ") == 0.0f);
    CHECK(get_f("DLSSG.CameraFwdX") == 0.0f);
    CHECK(get_f("DLSSG.CameraFwdY") == 0.0f);
    CHECK(get_f("DLSSG.CameraFwdZ") == 1.0f);

    // 相机位于原点 (0,0,0) 合法，只要正交基非零且有限
    const float zero[3] = { 0.0f, 0.0f, 0.0f };
    SimpleNgxParameter p_origin;
    CHECK(set_camera_pose_params(p_origin, zero, right, up, fwd));
    float ox = -1.0f;
    CHECK(p_origin.Get("DLSSG.CameraPosX", &ox) == kNgxResultSuccess && ox == 0.0f);

    // 零前向/右/上向量或含 NaN / Inf / 超界值时拒传且不写入任何键
    SimpleNgxParameter p_bad;
    const float nan_pos[3] = { std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f };
    const float inf_pos[3] = { std::numeric_limits<float>::infinity(), 0.0f, 0.0f };
    const float huge_pos[3] = { 1e30f, 0.0f, 0.0f };
    CHECK(!set_camera_pose_params(p_bad, pos, right, up, zero));
    CHECK(!set_camera_pose_params(p_bad, pos, zero, up, fwd));
    CHECK(!set_camera_pose_params(p_bad, pos, right, zero, fwd));
    CHECK(!set_camera_pose_params(p_bad, nan_pos, right, up, fwd));
    CHECK(!set_camera_pose_params(p_bad, inf_pos, right, up, fwd));
    CHECK(!set_camera_pose_params(p_bad, huge_pos, right, up, fwd));
    float dummy = 0.0f;
    CHECK(p_bad.Get("DLSSG.CameraPosX", &dummy) != kNgxResultSuccess);
    CHECK(p_bad.Get("DLSSG.CameraFwdZ", &dummy) != kNgxResultSuccess);

    // 单位矩阵与 NgxDlssG 默认无效相机回退态识别
    struct DummyVec4 { float x, y, z, w; };
    struct DummyMat4 { DummyVec4 row[4]; };
    DummyMat4 id_mat { { { 1.0f, 0.0f, 0.0f, 0.0f },
                         { 0.0f, 1.0f, 0.0f, 0.0f },
                         { 0.0f, 0.0f, 1.0f, 0.0f },
                         { 0.0f, 0.0f, 0.0f, 1.0f } } };
    DummyMat4 proj_mat { { { 1.35f, 0.0f, 0.0f, 0.0f },
                           { 0.0f, 2.41f, 0.0f, 0.0f },
                           { 0.0f, 0.0f, -0.0004f, 1.0f },
                           { 0.0f, 0.0f, 0.25f, 0.0f } } };
    DummyMat4 neg_zero_id = id_mat;
    neg_zero_id.row[0].y = -0.0f;
    CHECK(is_identity_matrix_4x4(neg_zero_id));
    DummyMat4 nan_mat = id_mat;
    nan_mat.row[0].x = std::numeric_limits<float>::quiet_NaN();
    CHECK(!is_identity_matrix_4x4(nan_mat));
    CHECK(is_identity_matrix_4x4(id_mat));
    CHECK(!is_identity_matrix_4x4(proj_mat));
    CHECK(is_default_identity_camera_pose(zero, right, up, fwd));
    CHECK(!is_default_identity_camera_pose(pos, right, up, fwd));
    const float rot_fwd[3] = { 0.0f, 0.0f, -1.0f };
    CHECK(!is_default_identity_camera_pose(zero, right, up, rot_fwd));
}

void test_eval_barrier_plan()
{
    using namespace xefg_native;

    auto *const bb = reinterpret_cast<ID3D12Resource *>(static_cast<std::uintptr_t>(0x1000u));
    auto *const out = reinterpret_cast<ID3D12Resource *>(static_cast<std::uintptr_t>(0x2000u));
    auto *const depth = reinterpret_cast<ID3D12Resource *>(static_cast<std::uintptr_t>(0x3000u));
    auto *const mvecs = reinterpret_cast<ID3D12Resource *>(static_cast<std::uintptr_t>(0x4000u));
    auto *const hud = reinterpret_cast<ID3D12Resource *>(static_cast<std::uintptr_t>(0x5000u));

    // 1) 首子帧且全部处于 COMMON（零拷贝/快照拷贝/状态桥接标准路径）-> 5 条屏障且无冲突
    {
        const EvalBarrierPlan p = build_eval_barriers(
            true, bb, out,
            depth, D3D12_RESOURCE_STATE_COMMON,
            mvecs, D3D12_RESOURCE_STATE_COMMON,
            hud, D3D12_RESOURCE_STATE_COMMON);
        CHECK(!p.has_state_conflict);
        CHECK(p.count == 5u);
        CHECK(p.items[0].res == bb && p.items[0].before == D3D12_RESOURCE_STATE_COMMON &&
              p.items[0].after == kXeFgEvalBackbufferState);
        CHECK(p.items[1].res == out && p.items[1].before == D3D12_RESOURCE_STATE_COMMON &&
              p.items[1].after == kXeFgEvalOutputState);
        CHECK(p.items[2].res == depth && p.items[2].before == D3D12_RESOURCE_STATE_COMMON &&
              p.items[2].after == kXeFgEvalInputState);
        CHECK(p.items[3].res == mvecs && p.items[3].before == D3D12_RESOURCE_STATE_COMMON &&
              p.items[3].after == kXeFgEvalInputState);
        CHECK(p.items[4].res == hud && p.items[4].before == D3D12_RESOURCE_STATE_COMMON &&
              p.items[4].after == kXeFgEvalInputState);
    }

    // 2) 首子帧无 HUDLess -> 4 条屏障且无冲突
    {
        const EvalBarrierPlan p = build_eval_barriers(
            true, bb, out,
            depth, D3D12_RESOURCE_STATE_COMMON,
            mvecs, D3D12_RESOURCE_STATE_COMMON,
            nullptr, D3D12_RESOURCE_STATE_COMMON);
        CHECK(!p.has_state_conflict);
        CHECK(p.count == 4u);
    }

    // 3) 后续子帧（MultiFrameIndex >= 2）仅转 backbuffer 与 output，不碰 Depth/MVecs/HUDLess
    {
        const EvalBarrierPlan p = build_eval_barriers(
            false, bb, out,
            depth, D3D12_RESOURCE_STATE_COMMON,
            mvecs, D3D12_RESOURCE_STATE_COMMON,
            hud, D3D12_RESOURCE_STATE_COMMON);
        CHECK(!p.has_state_conflict);
        CHECK(p.count == 2u);
        CHECK(p.items[0].res == bb && p.items[0].before == D3D12_RESOURCE_STATE_COMMON &&
              p.items[0].after == kXeFgEvalBackbufferState);
        CHECK(p.items[1].res == out && p.items[1].before == D3D12_RESOURCE_STATE_COMMON &&
              p.items[1].after == kXeFgEvalOutputState);
    }

    // 4) 输入已处于 COPY_DEST 时跳过冗余屏障，非 COMMON 输入直转至 COPY_DEST
    {
        const EvalBarrierPlan p = build_eval_barriers(
            true, bb, out,
            depth, D3D12_RESOURCE_STATE_COPY_DEST,
            mvecs, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            hud, D3D12_RESOURCE_STATE_COPY_DEST);
        CHECK(!p.has_state_conflict);
        CHECK(p.count == 3u);
        CHECK(p.items[0].res == bb && p.items[0].after == kXeFgEvalBackbufferState);
        CHECK(p.items[1].res == out && p.items[1].after == kXeFgEvalOutputState);
        CHECK(p.items[2].res == mvecs &&
              p.items[2].before == D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE &&
              p.items[2].after == kXeFgEvalInputState);
    }

    // 5a) 同目标状态指针别名去重（mvecs == depth，均要求 COPY_DEST）：合法去重且无冲突
    {
        const EvalBarrierPlan p = build_eval_barriers(
            true, bb, out,
            depth, D3D12_RESOURCE_STATE_COMMON,
            depth, D3D12_RESOURCE_STATE_COMMON,
            hud, D3D12_RESOURCE_STATE_COMMON);
        CHECK(!p.has_state_conflict);
        CHECK(p.count == 4u);
        CHECK(p.items[0].res == bb && p.items[0].before == D3D12_RESOURCE_STATE_COMMON &&
              p.items[0].after == kXeFgEvalBackbufferState);
        CHECK(p.items[1].res == out && p.items[1].before == D3D12_RESOURCE_STATE_COMMON &&
              p.items[1].after == kXeFgEvalOutputState);
        CHECK(p.items[2].res == depth && p.items[2].before == D3D12_RESOURCE_STATE_COMMON &&
              p.items[2].after == kXeFgEvalInputState);
        CHECK(p.items[3].res == hud && p.items[3].before == D3D12_RESOURCE_STATE_COMMON &&
              p.items[3].after == kXeFgEvalInputState);
    }

    // 5b) 跨目标状态别名冲突（hud == bb 要求 COPY_DEST vs NON_PIXEL_SHADER_RESOURCE）：
    //     build_eval_barriers 显式报告 has_state_conflict，且先到者 Backbuffer 胜出
    {
        const EvalBarrierPlan p = build_eval_barriers(
            true, bb, out,
            depth, D3D12_RESOURCE_STATE_COMMON,
            mvecs, D3D12_RESOURCE_STATE_COMMON,
            bb, D3D12_RESOURCE_STATE_COMMON);
        CHECK(p.has_state_conflict);
        CHECK(p.count == 4u);
        CHECK(p.items[0].res == bb && p.items[0].before == D3D12_RESOURCE_STATE_COMMON &&
              p.items[0].after == kXeFgEvalBackbufferState);
        CHECK(p.items[1].res == out && p.items[1].after == kXeFgEvalOutputState);
        CHECK(p.items[2].res == depth && p.items[2].after == kXeFgEvalInputState);
        CHECK(p.items[3].res == mvecs && p.items[3].after == kXeFgEvalInputState);
    }

    // 5c) sanitize_eval_hudless 拦截与 Backbuffer / OutputInterpolated 冲突的 HUDLess（跳过标签），
    //     独立资源及与 Depth/MVecs 同状态资源放行；跳过冲突 HUDLess 后 build_eval_barriers 无冲突
    {
        ID3D12Resource *const outputs[2] = { out, nullptr };
        CHECK(sanitize_eval_hudless(hud, bb, outputs, 2u) == hud);
        CHECK(sanitize_eval_hudless(depth, bb, outputs, 2u) == depth);
        CHECK(sanitize_eval_hudless(bb, bb, outputs, 2u) == nullptr);
        CHECK(sanitize_eval_hudless(out, bb, outputs, 2u) == nullptr);
        CHECK(sanitize_eval_hudless(nullptr, bb, outputs, 2u) == nullptr);

        ID3D12Resource *const safe_hud = sanitize_eval_hudless(bb, bb, outputs, 2u);
        const EvalBarrierPlan p = build_eval_barriers(
            true, bb, out,
            depth, D3D12_RESOURCE_STATE_COMMON,
            mvecs, D3D12_RESOURCE_STATE_COMMON,
            safe_hud, D3D12_RESOURCE_STATE_COMMON);
        CHECK(!p.has_state_conflict);
        CHECK(p.count == 4u);
        CHECK(p.items[0].res == bb && p.items[0].after == kXeFgEvalBackbufferState);
        CHECK(p.items[1].res == out && p.items[1].after == kXeFgEvalOutputState);
        CHECK(p.items[2].res == depth && p.items[2].after == kXeFgEvalInputState);
        CHECK(p.items[3].res == mvecs && p.items[3].after == kXeFgEvalInputState);
    }
}

void test_hudless_capture_policy()
{
    using namespace xefg_native;

    // 环境变量开关解析（严格对齐上游 Settings::Switch：value->front() != '0'）
    CHECK(parse_xefg_env_switch(nullptr) == -1);
    CHECK(parse_xefg_env_switch("") == -1);
    CHECK(parse_xefg_env_switch("0") == 0);
    CHECK(parse_xefg_env_switch("00") == 0);
    CHECK(parse_xefg_env_switch("0_off") == 0);
    CHECK(parse_xefg_env_switch("1") == 1);
    CHECK(parse_xefg_env_switch(" 0") == 1);
    CHECK(parse_xefg_env_switch("\t0\r\n") == 1);
    CHECK(parse_xefg_env_switch("false") == 1);
    CHECK(parse_xefg_env_switch("auto") == 1);

    // 默认 uiInterpolation=true 且 clean_ui=0 -> 上游丢弃 HUDLess，可跳过捕获
    CHECK(!should_capture_hudless_for_xefg(false, true, nullptr));
    CHECK(!should_capture_hudless_for_xefg(false, false, nullptr));
    CHECK(!should_capture_hudless_for_xefg(false, true, "1"));
    CHECK(!should_capture_hudless_for_xefg(false, true, "auto"));
    CHECK(!should_capture_hudless_for_xefg(false, true, " 0"));
    // clean_ui=1 且 sharp=1 -> 上游 CaptureCentre 消费 bare(HUDLess)，必须捕获
    CHECK(should_capture_hudless_for_xefg(true, true, nullptr));
    CHECK(should_capture_hudless_for_xefg(true, true, "1"));
    CHECK(should_capture_hudless_for_xefg(true, true, "0"));
    CHECK(should_capture_hudless_for_xefg(true, true, "auto"));
    // clean_ui=1 但 sharp=0 -> 仅在 uiInterpolation=false 时消费 HUDLess
    CHECK(!should_capture_hudless_for_xefg(true, false, nullptr));
    CHECK(!should_capture_hudless_for_xefg(true, false, "1"));
    CHECK(should_capture_hudless_for_xefg(true, false, "0"));
    // 外部显式设置 DLSSG_TO_XEFG_UI_INTERPOLATION 为 '0' 开头 -> 上游切至 BACKBUFFER_HUDLESS，必须保留
    CHECK(should_capture_hudless_for_xefg(false, false, "0"));
    CHECK(should_capture_hudless_for_xefg(false, true, "00"));
    CHECK(should_capture_hudless_for_xefg(false, true, "0_off"));
}

void test_xefg_low_latency_policy()
{
    using namespace xefg_native;

    // 全厂商（AMD / NVIDIA / Intel / 0 / 其他未知）× 开关（off/on）× 后端（含 -1/3 越界值）完整笛卡尔积验证
    constexpr std::uint32_t kVendors[] = { 0x1002u, 0x10DEu, 0x8086u, 0u, 0x1234u };
    constexpr bool kEnabled[] = { false, true };
    constexpr int kBackends[] = { -1, 0, 1, 2, 3 };
    for (std::uint32_t vendor : kVendors)
    {
        for (bool enabled : kEnabled)
        {
            for (int backend : kBackends)
            {
                const LowLatencyAction expected =
                    (vendor == 0x1002u)
                        ? LowLatencyAction::SkipAmdAntiLag
                        : ((vendor == 0x10DEu && enabled && (backend == 0 || backend == 2))
                               ? LowLatencyAction::InitNvReflex
                               : LowLatencyAction::None);
                CHECK(select_xefg_low_latency_action(enabled, backend, vendor) == expected);
            }
        }
    }
}

void test_soft_low_latency_controller()
{
    using namespace xefg_native;

    // 1) 模式决策全矩阵：原生低延迟激活时必须退让为 Off
    for (int n = 0; n < 2; ++n)
    {
        for (int c = 0; c < 2; ++c)
        {
            for (int s = 0; s < 2; ++s)
            {
                for (std::uint32_t fps : { 0u, 174u })
                {
                    const SoftLlMode got = decide_soft_ll_mode(n != 0, c != 0, s != 0, fps);
                    if (n != 0)
                        CHECK(got == SoftLlMode::Off);
                    else if (c != 0 && s != 0 && fps > 0u)
                        CHECK(got == SoftLlMode::JitAndCap);
                    else if (c != 0 && s != 0)
                        CHECK(got == SoftLlMode::JitOnly);
                    else if (fps > 0u)
                        CHECK(got == SoftLlMode::CapOnly);
                    else
                        CHECK(got == SoftLlMode::Off);
                }
            }
        }
    }

    // 2) 方案 2 闭环收敛：模拟 2x GPU-bound（T_base=10ms, T_cpu=3ms => S + W = 7ms）
    {
        SoftLowLatencyController ctl;
        double now_us = 100000.0;
        const double period_us = 10000.0;
        const double cpu_us = 3000.0;
        double last_pw = 0.0;
        for (int i = 0; i < 60; ++i)
        {
            const auto plan = ctl.plan_sleep(now_us, true, 0u, 2u);
            CHECK(!plan.cap_dominant);
            CHECK(plan.planned_sleep_us == plan.jit_sleep_us);
            if (plan.jit_sleep_us > 0.0)
                CHECK(plan.allow_idle_abort);
            now_us += plan.planned_sleep_us;
            ctl.on_sleep_complete(plan.planned_sleep_us, now_us, false);
            now_us += cpu_us;
            last_pw = std::max(0.0, period_us - plan.planned_sleep_us - cpu_us);
            now_us += last_pw;
            SoftLowLatencyController::FrameFeedback fb {};
            fb.period_us = period_us;
            fb.backpressure_us = last_pw;
            fb.soft_ll_enabled = true;
            ctl.on_frame_feedback(fb);
        }
        // 安全垫 800us，稳态应收敛在 sleep≈6200us、pw≈800us 且不退回 0
        CHECK(std::fabs(ctl.current_sleep_us() - 6200.0) < 50.0);
        CHECK(std::fabs(last_pw - 800.0) < 50.0);
        CHECK(ctl.current_jitter_pad_us() == 0.0);

        // 突发 CPU 尖刺（pw=0 + bubble）：快退并抬高 jitter_pad
        const double before_spike = ctl.current_sleep_us();
        SoftLowLatencyController::FrameFeedback spike {};
        spike.period_us = period_us;
        spike.backpressure_us = 0.0;
        spike.bubble_detected = true;
        spike.soft_ll_enabled = true;
        ctl.on_frame_feedback(spike);
        CHECK(ctl.current_sleep_us() <= before_spike - 1400.0);
        CHECK(ctl.current_jitter_pad_us() >= 500.0);

        // 切入 CPU-bound（持续 pw=0）：数帧内自动归零退让
        for (int i = 0; i < 15; ++i)
        {
            SoftLowLatencyController::FrameFeedback cb {};
            cb.period_us = period_us;
            cb.backpressure_us = 0.0;
            cb.soft_ll_enabled = true;
            ctl.on_frame_feedback(cb);
        }
        CHECK(ctl.current_sleep_us() == 0.0);
    }

    // 3) 4x 低基帧（T_base=33.33ms, T_cpu=3.33ms）收敛到 ~28ms（安全垫 2ms）
    {
        SoftLowLatencyController ctl;
        double now_us = 200000.0;
        const double period_us = 33333.0;
        const double cpu_us = 3333.0;
        for (int i = 0; i < 120; ++i)
        {
            const auto plan = ctl.plan_sleep(now_us, true, 0u, 4u);
            now_us += plan.planned_sleep_us;
            ctl.on_sleep_complete(plan.planned_sleep_us, now_us, false);
            const double pw = std::max(0.0, period_us - plan.planned_sleep_us - cpu_us);
            now_us += cpu_us + pw;
            SoftLowLatencyController::FrameFeedback fb {};
            fb.period_us = period_us;
            fb.backpressure_us = pw;
            fb.soft_ll_enabled = true;
            ctl.on_frame_feedback(fb);
        }
        CHECK(std::fabs(ctl.current_sleep_us() - 28000.0) < 100.0);
        CHECK(std::fabs(ctl.current_margin_us() - 2000.0) < 10.0);
    }

    // 4) 队列空早醒中断：立即下修 m_sleep_us 并抬升 jitter_pad
    {
        SoftLowLatencyController ctl;
        SoftLowLatencyController::FrameFeedback fb {};
        fb.period_us = 10000.0;
        fb.backpressure_us = 7000.0;
        fb.soft_ll_enabled = true;
        for (int i = 0; i < 10; ++i)
            ctl.on_frame_feedback(fb);
        CHECK(ctl.current_sleep_us() >= 4000.0);
        const auto plan = ctl.plan_sleep(500000.0, true, 0u, 2u);
        CHECK(plan.allow_idle_abort);
        ctl.on_sleep_complete(1500.0, 501500.0, true);
        CHECK(ctl.current_sleep_us() <= 1500.0 + 1e-6);
        CHECK(ctl.current_jitter_pad_us() >= 250.0);
    }

    // 5) 方案 4 限帧换算与相位锁步进 + 与方案 2 协同（限帧主导时队列空不打断，也不虚抬 jitter_pad）
    {
        CHECK(std::fabs(SoftLowLatencyController::compute_cap_source_period_us(180u, 2u) - 11111.111) < 1.0);
        CHECK(std::fabs(SoftLowLatencyController::compute_cap_source_period_us(180u, 3u) - 16666.667) < 1.0);
        CHECK(std::fabs(SoftLowLatencyController::compute_cap_source_period_us(240u, 4u) - 16666.667) < 1.0);
        CHECK(SoftLowLatencyController::compute_cap_source_period_us(0u, 2u) == 0.0);

        SoftLowLatencyController ctl;
        double now_us = 1000000.0;
        // 2x 120 输出 FPS -> 16666.67us 源帧周期；首帧无历史锚点不额外多睡，先建立相位基准
        const auto p0 = ctl.plan_sleep(now_us, true, 120u, 2u);
        CHECK(p0.cap_sleep_us == 0.0 && p0.planned_sleep_us == 0.0);
        now_us = p0.target_us;
        ctl.on_sleep_complete(0.0, now_us, false);

        const double t_anchor = now_us;
        now_us += 8000.0; // GPU 轻载，pw=0
        SoftLowLatencyController::FrameFeedback fb {};
        fb.period_us = 16666.67;
        fb.backpressure_us = 0.0;
        fb.bubble_detected = false;
        fb.soft_ll_enabled = true;
        ctl.on_frame_feedback(fb);
        CHECK(ctl.current_jitter_pad_us() == 0.0);

        const auto p1 = ctl.plan_sleep(now_us, true, 120u, 2u);
        CHECK(p1.cap_dominant && !p1.allow_idle_abort);
        CHECK(std::fabs((p1.target_us - t_anchor) - 16666.667) < 1.0);
        ctl.on_sleep_complete(p1.planned_sleep_us, p1.target_us, false);

        // 限帧主导状态下即使下一帧出现 bubble_detected 也不虚抬 jitter_pad
        SoftLowLatencyController::FrameFeedback fb_cap {};
        fb_cap.period_us = 16666.67;
        fb_cap.backpressure_us = 0.0;
        fb_cap.bubble_detected = true;
        fb_cap.soft_ll_enabled = true;
        ctl.on_frame_feedback(fb_cap);
        CHECK(ctl.current_jitter_pad_us() == 0.0);

        // 热关闭方案 2 但保留方案 4 限帧：cap 相位不受影响
        SoftLowLatencyController::FrameFeedback off_fb {};
        off_fb.period_us = 16666.67;
        off_fb.backpressure_us = 0.0;
        off_fb.soft_ll_enabled = false;
        ctl.on_frame_feedback(off_fb);
        const auto p2 = ctl.plan_sleep(p1.target_us + 8000.0, false, 120u, 2u);
        CHECK(p2.cap_dominant && std::fabs((p2.target_us - p1.target_us) - 16666.667) < 1.0);
        ctl.on_sleep_complete(p2.planned_sleep_us, p2.target_us, false);

        // P0 回归防护：重载场景源帧耗时 > 1.5x cap_period 时（如 2x@240 cap=8.33ms，实际耗时 14ms）绝不补睡腰斩帧率
        SoftLowLatencyController heavy;
        double ht = 2000000.0;
        for (int i = 0; i < 10; ++i)
        {
            const auto hp = heavy.plan_sleep(ht, false, 240u, 2u);
            CHECK(hp.cap_sleep_us == 0.0 && hp.planned_sleep_us == 0.0);
            heavy.on_sleep_complete(0.0, ht, false);
            ht += 14000.0; // > 1.5 * 8333us
        }
    }

    // 6) 高倍率低 FPS 上限回归：4x/6x @ 30 FPS 源帧周期分别为 133.33ms/200ms，不被 100ms 截断
    {
        CHECK(std::fabs(SoftLowLatencyController::compute_cap_source_period_us(30u, 4u) - 133333.333) < 1.0);
        CHECK(std::fabs(SoftLowLatencyController::compute_cap_source_period_us(30u, 6u) - 200000.0) < 1.0);
        CHECK(std::fabs(SoftLowLatencyController::compute_cap_source_period_us(5u, 6u) - 600000.0) < 1.0);
        CHECK(resolve_effective_soft_cap_fps(120u, 0u) == 120u);
        CHECK(resolve_effective_soft_cap_fps(120u, 10000u) == 100u);

        for (std::uint32_t mult : { 1u, 2u, 4u, 6u })
        {
            SoftLowLatencyController ctl;
            double now_us = 3000000.0;
            double start_sample_us = 0.0;
            for (int f = 0; f < 100; ++f)
            {
                const auto p = ctl.plan_sleep(now_us, false, 30u, mult);
                now_us = p.target_us;
                ctl.on_sleep_complete(p.planned_sleep_us, now_us, false);
                if (f == 10)
                    start_sample_us = now_us;
                now_us += 4000.0; // 固定 4ms 渲染工作
            }
            const double elapsed_s = (now_us - start_sample_us) / 1000000.0;
            const double out_fps = (90.0 * static_cast<double>(mult)) / elapsed_s;
            CHECK(std::fabs(out_fps - 30.0) < 0.5);
        }
    }

    // 7) 动态倍率 + 软件限帧联动回归（XeFgMode=dynamic:180 + cap=0/180/120，200 帧离线模拟）
    {
        auto run_dynamic_cap_sim = [](double work_us, std::uint32_t cap_fps, std::uint32_t frames,
                                      std::uint32_t &out_final_mult, double &out_base_fps)
        {
            SoftLowLatencyController sll;
            DynamicMfgController dyn;
            double now_us = 4000000.0;
            double prev_enter_us = 0.0;
            double measure_start_us = 0.0;
            std::uint32_t mult = 2u;
            for (std::uint32_t f = 0; f < frames; ++f)
            {
                const auto p = sll.plan_sleep(now_us, false, cap_fps, mult);
                now_us = p.target_us;
                sll.on_sleep_complete(p.planned_sleep_us, now_us, false);

                const double enter_us = now_us + work_us;
                if (f == frames / 2u)
                    measure_start_us = enter_us;
                if (prev_enter_us > 0.0)
                {
                    const double dt_us = enter_us - prev_enter_us;
                    const double cap_period = SoftLowLatencyController::compute_cap_source_period_us(cap_fps, mult);
                    const double max_dt = std::clamp(std::max(50000.0, cap_period * 1.25), 50000.0, 650000.0);
                    dyn.on_present_interval(
                        dt_us, sll.last_applied_sleep_us(), sll.last_cap_dominant(), max_dt);
                }
                prev_enter_us = enter_us;
                now_us = enter_us;

                const auto res = dyn.resolve(180.0, cap_fps, sll.last_cap_dominant(), 5u);
                mult = res.num_generated + 1u;
            }
            out_final_mult = mult;
            const double sample_frames = static_cast<double>(frames - frames / 2u - 1u);
            const double sample_sec = (prev_enter_us - measure_start_us) / 1000000.0;
            out_base_fps = sample_frames / sample_sec;
        };

        // 轻载 9ms（基帧能力 111.11 FPS）：不限 / 180 / 120 全部保持 2x，绝不误升到 3x..6x
        std::uint32_t m_unlim = 0u, m_180 = 0u, m_120 = 0u;
        double b_unlim = 0.0, b_180 = 0.0, b_120 = 0.0;
        run_dynamic_cap_sim(9000.0, 0u, 200u, m_unlim, b_unlim);
        run_dynamic_cap_sim(9000.0, 180u, 200u, m_180, b_180);
        run_dynamic_cap_sim(9000.0, 120u, 200u, m_120, b_120);
        CHECK(m_unlim == 2u && std::fabs(b_unlim - 111.11) < 1.0);
        CHECK(m_180 == 2u && std::fabs(b_180 - 90.0) < 1.0);
        CHECK(m_120 == 2u && std::fabs(b_120 - 60.0) < 1.0);

        // 重载 22ms（基帧能力 45.45 FPS）+ dynamic:180 + cap=120：
        // 2x 仅 90.9 FPS < 120 -> 升至 3x；3x 达标 120 FPS（基帧 40 FPS）后稳住，绝不继续升至 4x..6x
        std::uint32_t m_heavy = 0u;
        double b_heavy = 0.0;
        run_dynamic_cap_sim(22000.0, 120u, 200u, m_heavy, b_heavy);
        CHECK(m_heavy == 3u && std::fabs(b_heavy - 40.0) < 1.0);

        // 8) 不重置控制器的三段式负载恢复往返回归（1000 / 200 / 1000 帧，dynamic:180 + cap=120，关闭 JIT）：
        //    9 -> 22 -> 9 ms 须走 2x -> 3x -> 2x（基帧 60 -> 40 -> 60 FPS）
        //    9 -> 38 -> 9 ms 须走 2x -> 5x -> 2x（基帧 60 -> 24 -> 60 FPS）
        auto run_roundtrip_sim = [](double heavy_work_us,
                                    std::uint32_t expected_heavy_mult,
                                    double expected_heavy_base_fps)
        {
            SoftLowLatencyController sll;
            DynamicMfgController dyn;
            double now_us = 5000000.0;
            double prev_enter_us = 0.0;
            std::uint32_t mult = 2u;

            auto run_stage = [&](double work_us, std::uint32_t stage_frames,
                                 std::uint32_t &out_mult, double &out_tail_base_fps)
            {
                const std::uint32_t tail_begin = (stage_frames > 100u) ? (stage_frames - 100u) : 0u;
                double tail_start_us = 0.0;
                for (std::uint32_t f = 0; f < stage_frames; ++f)
                {
                    const auto p = sll.plan_sleep(now_us, false, 120u, mult);
                    now_us = p.target_us;
                    sll.on_sleep_complete(p.planned_sleep_us, now_us, false);

                    const double enter_us = now_us + work_us;
                    if (f == tail_begin)
                        tail_start_us = enter_us;
                    if (prev_enter_us > 0.0)
                    {
                        const double dt_us = enter_us - prev_enter_us;
                        const double cap_period =
                            SoftLowLatencyController::compute_cap_source_period_us(120u, mult);
                        const double max_dt =
                            std::clamp(std::max(50000.0, cap_period * 1.25), 50000.0, 650000.0);
                        dyn.on_present_interval(
                            dt_us, sll.last_applied_sleep_us(), sll.last_cap_dominant(), max_dt);
                    }
                    prev_enter_us = enter_us;
                    now_us = enter_us;

                    const auto res = dyn.resolve(180.0, 120u, sll.last_cap_dominant(), 5u);
                    mult = res.num_generated + 1u;
                }
                out_mult = mult;
                const double tail_frames = static_cast<double>(stage_frames - tail_begin - 1u);
                const double tail_sec = (prev_enter_us - tail_start_us) / 1000000.0;
                out_tail_base_fps = tail_frames / tail_sec;
            };

            std::uint32_t m1 = 0u, m2 = 0u, m3 = 0u;
            double b1 = 0.0, b2 = 0.0, b3 = 0.0;
            run_stage(9000.0, 1000u, m1, b1);
            run_stage(heavy_work_us, 200u, m2, b2);
            run_stage(9000.0, 1000u, m3, b3);
            CHECK(m1 == 2u && std::fabs(b1 - 60.0) < 1.0);
            CHECK(m2 == expected_heavy_mult && std::fabs(b2 - expected_heavy_base_fps) < 1.0);
            CHECK(m3 == 2u && std::fabs(b3 - 60.0) < 1.0);
        };

        run_roundtrip_sim(22000.0, 3u, 40.0);
        run_roundtrip_sim(38000.0, 5u, 24.0);

        // 9) 并行 GPU 管线防乒乓退避回归：模拟 T_cpu=2ms、T_gpu=22ms 持续重载不恢复（dynamic:180 + cap=120）：
        //    3x 达标后即使 CPU 活跃耗时仅 2ms，试降到 2x 后因 GPU 22ms 跌破上限会快速退回 3x 并指数退避冷却，
        //    1000 帧内绝不会每 20 帧来回乒乓。
        {
            SoftLowLatencyController sll;
            DynamicMfgController dyn;
            double now_us = 6000000.0;
            double prev_enter_us = 0.0;
            std::uint32_t mult = 2u;
            std::uint32_t switches = 0u;
            for (std::uint32_t f = 0; f < 1000u; ++f)
            {
                const auto p = sll.plan_sleep(now_us, false, 120u, mult);
                now_us = p.target_us;
                sll.on_sleep_complete(p.planned_sleep_us, now_us, false);

                // 并行管线：实际帧完成间隔为 max(slept + T_cpu, T_gpu)，其中 T_cpu=2ms, T_gpu=22ms
                const double cpu_end_us = now_us + 2000.0;
                const double gpu_end_us = (prev_enter_us > 0.0) ? (prev_enter_us + 22000.0) : cpu_end_us;
                const double enter_us = std::max(cpu_end_us, gpu_end_us);
                if (prev_enter_us > 0.0)
                {
                    const double dt_us = enter_us - prev_enter_us;
                    const double cap_period =
                        SoftLowLatencyController::compute_cap_source_period_us(120u, mult);
                    const double max_dt =
                        std::clamp(std::max(50000.0, cap_period * 1.25), 50000.0, 650000.0);
                    dyn.on_present_interval(
                        dt_us, sll.last_applied_sleep_us(), sll.last_cap_dominant(), max_dt);
                }
                prev_enter_us = enter_us;
                now_us = enter_us;

                const auto res = dyn.resolve(180.0, 120u, sll.last_cap_dominant(), 5u);
                if (res.switched)
                    ++switches;
                mult = res.num_generated + 1u;
            }
            CHECK(mult == 3u);
            // 首次升到 3x（1 次）+ 指数退避（60/180/360/600）下 1000 帧最多试降并快速回退 3 轮（<= 8 次切换）
            CHECK(switches <= 8u);
            CHECK(dyn.probe_wait_frames() >= 360u);
        }
    }
}

void test_deferred_reap_concurrency()
{
    using namespace xefg_native;

    struct FakeDevice
    {
        std::atomic<int> ref_count { 1 };
        void Release() noexcept { ref_count.fetch_sub(1, std::memory_order_acq_rel); }
    };

    struct FakeItem
    {
        FakeItem *next = nullptr;
        bool has_ngx = false;
        std::uint64_t ngx_epoch = 0u;
        HANDLE entered_evt = nullptr;
        HANDLE resume_evt = nullptr;
        bool try_advance_and_is_ready() noexcept { return true; }
    };

    struct FakeState
    {
        std::atomic<bool> process_detaching { false };
        std::atomic<std::uint32_t> live_proxy_count { 0u };
        std::mutex deferred_mtx;
        FakeItem *deferred_head = nullptr;
        FakeDevice *pending_ngx_shutdown_device = nullptr;
        std::uint64_t pending_ngx_shutdown_epoch = 0u;
        std::atomic<std::uint32_t> deferred_count { 0u };
        std::atomic<bool> has_pending_ngx_shutdown { false };

        std::mutex ngx_api_mtx;
        bool ngx_initialized = true;
        std::atomic<std::uint64_t> ngx_epoch { 7u };

        std::atomic<int> release_feature_calls { 0 };
        std::atomic<int> shutdown_calls { 0 };
        std::mutex order_mtx;
        int order[4] {}; // 1 = ReleaseFeature, 2 = Shutdown1
        int order_count = 0;

        void record_event(int ev) noexcept
        {
            std::lock_guard<std::mutex> lk(order_mtx);
            if (order_count < 4)
                order[order_count++] = ev;
        }
    };

    struct ReapArgs
    {
        FakeState *st = nullptr;
        std::uint32_t wait_ms = 0u;
    };

    struct ThreadThunk
    {
        static unsigned __stdcall entry(void *p) noexcept
        {
            auto *a = static_cast<ReapArgs *>(p);
            reap_deferred_cleanups_core<FakeState, FakeItem>(
                *a->st,
                a->wait_ms,
                [st = a->st](FakeItem *item) noexcept {
                    if (item->entered_evt)
                        SetEvent(item->entered_evt);
                    if (item->resume_evt)
                        WaitForSingleObject(item->resume_evt, 5000);
                    if (item->has_ngx)
                    {
                        std::lock_guard<std::mutex> nlk(st->ngx_api_mtx);
                        if (st->ngx_epoch.load(std::memory_order_acquire) == item->ngx_epoch &&
                            st->ngx_initialized)
                        {
                            st->release_feature_calls.fetch_add(1, std::memory_order_acq_rel);
                            st->record_event(1);
                        }
                        item->has_ngx = false;
                    }
                    delete item;
                },
                [st = a->st](FakeDevice *pending_dev, std::uint64_t pending_epoch) noexcept {
                    {
                        std::lock_guard<std::mutex> nlk(st->ngx_api_mtx);
                        if (st->ngx_epoch.load(std::memory_order_acquire) == pending_epoch &&
                            st->ngx_initialized)
                        {
                            st->shutdown_calls.fetch_add(1, std::memory_order_acq_rel);
                            st->record_event(2);
                            st->ngx_initialized = false;
                            st->ngx_epoch.fetch_add(1u, std::memory_order_acq_rel);
                        }
                    }
                    pending_dev->Release();
                },
                []() noexcept { Sleep(1); },
                []() noexcept -> std::uint64_t { return static_cast<std::uint64_t>(GetTickCount64()); });
            return 0u;
        }
    };

    // 子用例 1：线程 A 摘下两项并停在第一项的 COM Release()，线程 B 并发回收（wait_ms=0）不得抢跑 Shutdown1；
    // 放行 A 后必须严格按先 ReleaseFeature、再 Shutdown1 各执行恰好 1 次。
    {
        FakeDevice dev {};
        FakeState st {};
        st.pending_ngx_shutdown_device = &dev;
        st.pending_ngx_shutdown_epoch = 7u;
        st.has_pending_ngx_shutdown.store(true, std::memory_order_release);

        HANDLE entered_evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE resume_evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(entered_evt != nullptr && resume_evt != nullptr);

        // 头插反转后 ready_list 顺序为：item_pause（先释放并暂停）-> item_ngx（后释放，持有旧代 NGX 句柄）
        auto *item_pause = new FakeItem {};
        item_pause->entered_evt = entered_evt;
        item_pause->resume_evt = resume_evt;
        auto *item_ngx = new FakeItem {};
        item_ngx->has_ngx = true;
        item_ngx->ngx_epoch = 7u;
        item_ngx->next = item_pause;
        st.deferred_head = item_ngx;
        st.deferred_count.store(2u, std::memory_order_release);

        ReapArgs args_a { &st, 0u };
        HANDLE th_a = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0u, &ThreadThunk::entry, &args_a, 0u, nullptr));
        CHECK(th_a != nullptr);
        CHECK(WaitForSingleObject(entered_evt, 5000) == WAIT_OBJECT_0);

        // A 已摘链但停在第一项 Release()：此时 deferred_head 为空，但 deferred_count 仍为 2，视为待清理
        CHECK(has_deferred_cleanups_core(st));
        CHECK(st.deferred_count.load(std::memory_order_acquire) == 2u);

        ReapArgs args_b { &st, 0u };
        HANDLE th_b = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0u, &ThreadThunk::entry, &args_b, 0u, nullptr));
        CHECK(th_b != nullptr);
        CHECK(WaitForSingleObject(th_b, 5000) == WAIT_OBJECT_0);
        CloseHandle(th_b);

        // B 完成后不得执行 Shutdown1，也不得推进 epoch 或释放设备
        CHECK(st.shutdown_calls.load(std::memory_order_acquire) == 0);
        CHECK(st.release_feature_calls.load(std::memory_order_acquire) == 0);
        CHECK(st.ngx_epoch.load(std::memory_order_acquire) == 7u);
        CHECK(dev.ref_count.load(std::memory_order_acquire) == 1);
        CHECK(has_deferred_cleanups_core(st));

        // 放行 A：先 ReleaseFeature，再 Shutdown1，各恰好 1 次
        SetEvent(resume_evt);
        CHECK(WaitForSingleObject(th_a, 5000) == WAIT_OBJECT_0);
        CloseHandle(th_a);
        CloseHandle(entered_evt);
        CloseHandle(resume_evt);

        CHECK(st.release_feature_calls.load(std::memory_order_acquire) == 1);
        CHECK(st.shutdown_calls.load(std::memory_order_acquire) == 1);
        CHECK(st.order_count == 2 && st.order[0] == 1 && st.order[1] == 2);
        CHECK(!has_deferred_cleanups_core(st));
        CHECK(st.deferred_count.load(std::memory_order_acquire) == 0u);
        CHECK(st.ngx_epoch.load(std::memory_order_acquire) == 8u);
        CHECK(dev.ref_count.load(std::memory_order_acquire) == 0);
    }

    // 子用例 2：线程 B 带 wait_ms=2000 并发等待（模拟 sl_set_d3d_device），A 暂停期间 B 阻塞且不抢跑，
    // 放行后 A/B 共同竞争收尾仍严格满足先 ReleaseFeature、后 Shutdown1 各恰好 1 次。
    {
        FakeDevice dev {};
        FakeState st {};
        st.pending_ngx_shutdown_device = &dev;
        st.pending_ngx_shutdown_epoch = 7u;
        st.has_pending_ngx_shutdown.store(true, std::memory_order_release);

        HANDLE entered_evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE resume_evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK(entered_evt != nullptr && resume_evt != nullptr);

        auto *item_pause = new FakeItem {};
        item_pause->entered_evt = entered_evt;
        item_pause->resume_evt = resume_evt;
        auto *item_ngx = new FakeItem {};
        item_ngx->has_ngx = true;
        item_ngx->ngx_epoch = 7u;
        item_ngx->next = item_pause;
        st.deferred_head = item_ngx;
        st.deferred_count.store(2u, std::memory_order_release);

        ReapArgs args_a { &st, 0u };
        HANDLE th_a = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0u, &ThreadThunk::entry, &args_a, 0u, nullptr));
        CHECK(th_a != nullptr);
        CHECK(WaitForSingleObject(entered_evt, 5000) == WAIT_OBJECT_0);

        ReapArgs args_b { &st, 2000u };
        HANDLE th_b = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0u, &ThreadThunk::entry, &args_b, 0u, nullptr));
        CHECK(th_b != nullptr);
        // A 仍暂停时，B 在等待窗口内不得退出也不得执行 Shutdown1
        CHECK(WaitForSingleObject(th_b, 30) == WAIT_TIMEOUT);
        CHECK(st.shutdown_calls.load(std::memory_order_acquire) == 0);
        CHECK(st.release_feature_calls.load(std::memory_order_acquire) == 0);

        SetEvent(resume_evt);
        CHECK(WaitForSingleObject(th_a, 5000) == WAIT_OBJECT_0);
        CHECK(WaitForSingleObject(th_b, 5000) == WAIT_OBJECT_0);
        CloseHandle(th_a);
        CloseHandle(th_b);
        CloseHandle(entered_evt);
        CloseHandle(resume_evt);

        CHECK(st.release_feature_calls.load(std::memory_order_acquire) == 1);
        CHECK(st.shutdown_calls.load(std::memory_order_acquire) == 1);
        CHECK(st.order_count == 2 && st.order[0] == 1 && st.order[1] == 2);
        CHECK(!has_deferred_cleanups_core(st));
        CHECK(st.ngx_epoch.load(std::memory_order_acquire) == 8u);
        CHECK(dev.ref_count.load(std::memory_order_acquire) == 0);
    }
}

} // namespace

int main()
{
    test_config_parsing();
    test_gpu_classification();
    test_ngx_parameter_table();
    test_motion_params();
    test_camera_pose_params();
    test_eval_barrier_plan();
    test_hudless_capture_policy();
    test_four_pace();
    test_first_generated_gate();
    test_low_latency_abi_layout();
    test_xefg_low_latency_policy();
    test_soft_low_latency_controller();
    test_deferred_reap_concurrency();
    test_osd_logic_xefg_integration();
    test_input_bank_tracker();
    if (g_failures > 0)
    {
        std::fprintf(stderr, "XeFgNativeTest FAILED (%d failure(s))\n", g_failures);
        return 1;
    }
    std::printf("XeFgNativeTest PASSED\n");
    return 0;
}
