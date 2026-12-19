// SamplerMipBiasTest.cpp —— SamplerMipBias 纯函数与边界单测（无 GPU / 无 Detours / 无运行期钩子）。
//
// 编译定义：SAMPLER_MIP_BIAS_NO_RUNTIME=1。

#include "SamplerMipBias.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <limits>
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

bool near_eq(float a, float b, float eps = 1e-5f)
{
    return std::fabs(a - b) <= eps;
}

sampler_mip_bias::BiasParseResult parse_bias_str(const wchar_t *s)
{
    constexpr std::size_t kCap = 64;
    wchar_t buf[kCap] {};
    const std::size_t len = std::wcslen(s);
    if (len < kCap)
        std::memcpy(buf, s, len * sizeof(wchar_t));
    buf[len < kCap ? len : 0] = L'\0';
    return sampler_mip_bias::parse_mip_lod_bias(buf, len, kCap);
}

sampler_mip_bias::AnisoParseResult parse_aniso_str(const wchar_t *s)
{
    constexpr std::size_t kCap = 64;
    wchar_t buf[kCap] {};
    const std::size_t len = std::wcslen(s);
    if (len < kCap)
        std::memcpy(buf, s, len * sizeof(wchar_t));
    buf[len < kCap ? len : 0] = L'\0';
    return sampler_mip_bias::parse_force_anisotropy(buf, len, kCap);
}

D3D11_SAMPLER_DESC make_default_linear_wrap()
{
    D3D11_SAMPLER_DESC sd {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.MipLODBias = 0.0f;
    sd.MaxAnisotropy = 1;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MinLOD = 0.0f;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    return sd;
}

void test_parse_mip_lod_bias()
{
    using namespace sampler_mip_bias;

    // 关闭态（大小写不敏感与正负零）
    for (const wchar_t *s : { L"off", L"OFF", L"Off", L" off ", L"0", L"0.0", L"+0.0", L"-0.0", L"0.000" })
    {
        const auto r = parse_bias_str(s);
        CHECK(r.ok && r.mode == BiasMode::Off && r.manual_bias == 0.0f);
    }

    // auto
    for (const wchar_t *s : { L"auto", L"AUTO", L" Auto\t" })
    {
        const auto r = parse_bias_str(s);
        CHECK(r.ok && r.mode == BiasMode::Auto);
    }

    // 合法负浮点数 [-3.0, 0.0)
    {
        const auto r1 = parse_bias_str(L"-1.0");
        CHECK(r1.ok && r1.mode == BiasMode::Manual && near_eq(r1.manual_bias, -1.0f));
        const auto r2 = parse_bias_str(L"-3.0");
        CHECK(r2.ok && r2.mode == BiasMode::Manual && near_eq(r2.manual_bias, -3.0f));
        const auto r3 = parse_bias_str(L"-.5");
        CHECK(r3.ok && r3.mode == BiasMode::Manual && near_eq(r3.manual_bias, -0.5f));
    }

    // 非法边界：超范围、正数、NaN/Inf、十六进制、科学计数法、尾随垃圾、空串
    for (const wchar_t *s : {
        L"", L"   ", L"-3.1", L"0.5", L"+0.1", L"NaN", L"nan", L"-nan",
        L"inf", L"-inf", L"Infinity", L"0x1.0", L"-1e0", L"-1.0abc",
        L"--1.0", L"+-0.0", L"." })
    {
        const auto r = parse_bias_str(s);
        CHECK(!r.ok && r.mode == BiasMode::Off && r.manual_bias == 0.0f);
    }

    // 截断契约：count == buf_cap - 1
    {
        const wchar_t trunc[] = L"-1.0";
        const auto r = parse_mip_lod_bias(trunc, 4, 5);
        CHECK(!r.ok && r.mode == BiasMode::Off);
    }
}

void test_parse_force_anisotropy()
{
    using namespace sampler_mip_bias;

    // 0 / 1 均视为合法关闭
    for (const wchar_t *s : { L"0", L"1", L" 0 ", L" 1\t" })
    {
        const auto r = parse_aniso_str(s);
        CHECK(r.ok && r.value == 0u);
    }

    // 2..16 合法开启
    for (std::uint32_t v = 2; v <= 16; ++v)
    {
        wchar_t buf[16] {};
        std::swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"%u", v);
        const auto r = parse_aniso_str(buf);
        CHECK(r.ok && r.value == v);
    }

    // 非法边界：0x10、0b10、-1、+4、16abc、空串、越界、小数
    for (const wchar_t *s : {
        L"", L"   ", L"0x10", L"0X10", L"0b10", L"-1", L"+4",
        L"16abc", L"17", L"9999999999", L"4.0", L"abc" })
    {
        const auto r = parse_aniso_str(s);
        CHECK(!r.ok && r.value == 0u);
    }

    // 截断契约：count == buf_cap - 1
    {
        const wchar_t trunc[] = L"16";
        const auto r = parse_force_anisotropy(trunc, 2, 3);
        CHECK(!r.ok && r.value == 0u);
    }
}

void test_quantization_and_auto_bias()
{
    using namespace sampler_mip_bias;

    const float qnan = std::numeric_limits<float>::quiet_NaN();
    CHECK(quantize_bias_bucket(0.0f) == 0u);
    CHECK(quantize_bias_bucket(0.5f) == 0u);
    CHECK(quantize_bias_bucket(qnan) == 0u);
    CHECK(quantize_bias_bucket(-0.125f) == 1u);
    CHECK(quantize_bias_bucket(-1.0f) == 8u);
    CHECK(quantize_bias_bucket(-2.0f) == 16u);
    CHECK(quantize_bias_bucket(-3.0f) == 24u);
    CHECK(quantize_bias_bucket(-5.0f) == 24u);
    CHECK(near_eq(bucket_to_bias(0u), 0.0f));
    CHECK(near_eq(bucket_to_bias(8u), -1.0f));
    CHECK(near_eq(bucket_to_bias(24u), -3.0f));
    CHECK(near_eq(bucket_to_bias(99u), -3.0f));

    // auto：零尺寸与 >=1.0 均返回 0.0f
    CHECK(compute_auto_bias(0, 1080, 1920, 1080) == 0.0f);
    CHECK(compute_auto_bias(1920, 0, 1920, 1080) == 0.0f);
    CHECK(compute_auto_bias(1920, 1080, 0, 1080) == 0.0f);
    CHECK(compute_auto_bias(1920, 1080, 1920, 0) == 0.0f);
    CHECK(compute_auto_bias(1920, 1080, 1920, 1080) == 0.0f);
    CHECK(compute_auto_bias(2560, 1440, 1920, 1080) == 0.0f);

    // 0.5x => log2(0.5) = -1.0；0.2x => clamp(-2.32, -2.0, 0.0) = -2.0
    CHECK(near_eq(compute_auto_bias(960, 540, 1920, 1080), -1.0f));
    CHECK(near_eq(compute_auto_bias(384, 216, 1920, 1080), -2.0f));
    CHECK(near_eq(compute_auto_bias(1280, 720, 2560, 1440), -1.0f));
    // 各向异性比例取 min(rw/dw, rh/dh)
    CHECK(near_eq(compute_auto_bias(960, 1080, 1920, 1080), -1.0f));
}

void test_classify_and_rewrite()
{
    using namespace sampler_mip_bias;
    const float qnan = std::numeric_limits<float>::quiet_NaN();

    // 合法放行目标
    {
        auto sd = make_default_linear_wrap();
        CHECK(is_sampler_eligible(sd));
        sd.Filter = D3D11_FILTER_ANISOTROPIC;
        sd.MaxAnisotropy = 4;
        CHECK(is_sampler_eligible(sd));
        sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        CHECK(is_sampler_eligible(sd));
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
        CHECK(is_sampler_eligible(sd));
        // U/V 均非 WRAP 时跳过
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        CHECK(!is_sampler_eligible(sd));
    }

    // COMPARISON_* / MINIMUM_* / MAXIMUM_* / Point / 单层 / 正偏置 一律跳过
    {
        auto sd = make_default_linear_wrap();
        sd.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR;
        CHECK(!is_sampler_eligible(sd));
        sd.Filter = D3D11_FILTER_MINIMUM_MIN_MAG_MIP_LINEAR;
        CHECK(!is_sampler_eligible(sd));
        sd.Filter = D3D11_FILTER_MAXIMUM_ANISOTROPIC;
        CHECK(!is_sampler_eligible(sd));
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        CHECK(!is_sampler_eligible(sd));

        sd = make_default_linear_wrap();
        sd.MaxLOD = 0.0f;
        CHECK(!is_sampler_eligible(sd));
        sd.MinLOD = 2.0f;
        sd.MaxLOD = 2.0f;
        CHECK(!is_sampler_eligible(sd));
        sd.MinLOD = 0.0f;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        sd.MipLODBias = 0.25f;
        CHECK(!is_sampler_eligible(sd));
    }

    // NaN 防护（MipLODBias / MaxLOD / MinLOD）
    {
        auto sd = make_default_linear_wrap();
        sd.MipLODBias = qnan;
        CHECK(!is_sampler_eligible(sd));
        sd = make_default_linear_wrap();
        sd.MaxLOD = qnan;
        CHECK(!is_sampler_eligible(sd));
        sd = make_default_linear_wrap();
        sd.MinLOD = qnan;
        CHECK(!is_sampler_eligible(sd));
    }

    // orig.MipLODBias < target_bias：绝不弱化更锐的采样器
    {
        auto sd = make_default_linear_wrap();
        sd.MipLODBias = -1.5f;
        D3D11_SAMPLER_DESC out {};
        CHECK(!rewrite_sampler_for_bias(sd, -1.0f, out));
        CHECK(near_eq(out.MipLODBias, -1.5f));

        // 综合函数：AF 仍可升级，但 bias 必须保持 -1.5f
        const auto cr = classify_and_rewrite_sampler(sd, 16u, -1.0f);
        CHECK(cr.eligible && cr.modified);
        CHECK(cr.desc.Filter == D3D11_FILTER_ANISOTROPIC);
        CHECK(cr.desc.MaxAnisotropy == 16u);
        CHECK(near_eq(cr.desc.MipLODBias, -1.5f));
    }

    // orig.MaxAnisotropy == 0 升级至 [1, 16]
    {
        auto sd = make_default_linear_wrap();
        sd.MaxAnisotropy = 0;
        D3D11_SAMPLER_DESC out {};
        CHECK(rewrite_sampler_for_create(sd, 8u, out));
        CHECK(out.Filter == D3D11_FILTER_ANISOTROPIC);
        CHECK(out.MaxAnisotropy == 8u);

        sd.Filter = D3D11_FILTER_ANISOTROPIC;
        sd.MaxAnisotropy = 0;
        CHECK(rewrite_sampler_for_create(sd, 16u, out));
        CHECK(out.MaxAnisotropy == 16u);

        // 原值更高时不降级
        sd.MaxAnisotropy = 16;
        CHECK(!rewrite_sampler_for_create(sd, 4u, out));
        CHECK(out.MaxAnisotropy == 16u);
    }

    // target_bias = NaN 时不改写偏置
    {
        auto sd = make_default_linear_wrap();
        D3D11_SAMPLER_DESC out {};
        CHECK(!rewrite_sampler_for_bias(sd, qnan, out));
        CHECK(out.MipLODBias == 0.0f);
    }
}

// ============================================================================
// Mock COM 运行期回归测试（零 GPU / 零 d3d11.lib / 零 uuid.lib）
// ============================================================================

std::vector<std::string> g_runtime_logs;
int g_live_samplers = 0;

void runtime_log_sink(const char *line)
{
    if (line != nullptr)
        g_runtime_logs.emplace_back(line);
}

bool guid_eq(const GUID &a, const GUID &b) noexcept
{
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

class MockSampler final : public ID3D11SamplerState
{
public:
    MockSampler(ID3D11Device *owner, const D3D11_SAMPLER_DESC &desc) noexcept
        : m_owner(owner), m_desc(desc)
    {
        ++g_live_samplers;
    }

    ~MockSampler() noexcept
    {
        for (auto &entry : m_private_ifaces)
        {
            if (entry.iface != nullptr)
                entry.iface->Release();
        }
        --g_live_samplers;
    }

    ULONG ref_count() const noexcept
    {
        return m_ref;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) noexcept override
    {
        if (ppv == nullptr)
            return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11DeviceChild) ||
            riid == __uuidof(ID3D11SamplerState))
        {
            *ppv = static_cast<ID3D11SamplerState *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return ++m_ref;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG next = --m_ref;
        if (next == 0)
            delete this;
        return next;
    }

    void STDMETHODCALLTYPE GetDevice(ID3D11Device **ppDevice) noexcept override
    {
        if (ppDevice == nullptr)
            return;
        *ppDevice = m_owner;
        if (m_owner != nullptr)
            m_owner->AddRef();
    }

    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT *pDataSize, void *pData) noexcept override
    {
        if (pDataSize == nullptr)
            return E_INVALIDARG;
        for (const auto &entry : m_private_ifaces)
        {
            if (guid_eq(entry.guid, guid))
            {
                if (pData == nullptr)
                {
                    *pDataSize = sizeof(IUnknown *);
                    return S_OK;
                }
                if (*pDataSize < sizeof(IUnknown *))
                    return E_INVALIDARG;
                *pDataSize = sizeof(IUnknown *);
                auto **out = reinterpret_cast<IUnknown **>(pData);
                *out = entry.iface;
                if (entry.iface != nullptr)
                    entry.iface->AddRef();
                return S_OK;
            }
        }
        return DXGI_ERROR_NOT_FOUND;
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void *) noexcept override
    {
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown *pData) noexcept override
    {
        auto *iface = const_cast<IUnknown *>(pData);
        for (auto &entry : m_private_ifaces)
        {
            if (guid_eq(entry.guid, guid))
            {
                if (entry.iface == iface)
                    return S_OK;
                if (iface != nullptr)
                    iface->AddRef();
                if (entry.iface != nullptr)
                    entry.iface->Release();
                entry.iface = iface;
                return S_OK;
            }
        }
        if (iface != nullptr)
            iface->AddRef();
        m_private_ifaces.push_back(PrivateEntry { guid, iface });
        return S_OK;
    }

    void STDMETHODCALLTYPE GetDesc(D3D11_SAMPLER_DESC *pDesc) noexcept override
    {
        if (pDesc != nullptr)
            *pDesc = m_desc;
    }

private:
    struct PrivateEntry
    {
        GUID guid;
        IUnknown *iface;
    };

    ULONG m_ref = 1;
    ID3D11Device *m_owner = nullptr;
    D3D11_SAMPLER_DESC m_desc {};
    std::vector<PrivateEntry> m_private_ifaces;
};

class MockDeviceBase : public ID3D11Device
{
public:
    virtual ~MockDeviceBase() = default;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) noexcept override
    {
        if (ppv == nullptr)
            return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11Device))
        {
            *ppv = static_cast<ID3D11Device *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++m_ref; }
    ULONG STDMETHODCALLTYPE Release() noexcept override { return (m_ref > 0) ? --m_ref : 0; }

    HRESULT STDMETHODCALLTYPE CreateBuffer(const D3D11_BUFFER_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Buffer **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateTexture1D(const D3D11_TEXTURE1D_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Texture1D **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateTexture2D(const D3D11_TEXTURE2D_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Texture2D **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateTexture3D(const D3D11_TEXTURE3D_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Texture3D **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateShaderResourceView(ID3D11Resource *, const D3D11_SHADER_RESOURCE_VIEW_DESC *, ID3D11ShaderResourceView **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(ID3D11Resource *, const D3D11_UNORDERED_ACCESS_VIEW_DESC *, ID3D11UnorderedAccessView **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateRenderTargetView(ID3D11Resource *, const D3D11_RENDER_TARGET_VIEW_DESC *, ID3D11RenderTargetView **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateDepthStencilView(ID3D11Resource *, const D3D11_DEPTH_STENCIL_VIEW_DESC *, ID3D11DepthStencilView **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC *, UINT, const void *, SIZE_T, ID3D11InputLayout **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateVertexShader(const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11VertexShader **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateGeometryShader(const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11GeometryShader **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateGeometryShaderWithStreamOutput(const void *, SIZE_T, const D3D11_SO_DECLARATION_ENTRY *, UINT, const UINT *, UINT, UINT, ID3D11ClassLinkage *, ID3D11GeometryShader **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreatePixelShader(const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11PixelShader **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateHullShader(const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11HullShader **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateDomainShader(const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11DomainShader **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateComputeShader(const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11ComputeShader **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateClassLinkage(ID3D11ClassLinkage **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateBlendState(const D3D11_BLEND_DESC *, ID3D11BlendState **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC *, ID3D11DepthStencilState **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateRasterizerState(const D3D11_RASTERIZER_DESC *, ID3D11RasterizerState **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateQuery(const D3D11_QUERY_DESC *, ID3D11Query **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreatePredicate(const D3D11_QUERY_DESC *, ID3D11Predicate **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateCounter(const D3D11_COUNTER_DESC *, ID3D11Counter **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateDeferredContext(UINT, ID3D11DeviceContext **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE OpenSharedResource(HANDLE, REFIID, void **) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CheckFormatSupport(DXGI_FORMAT, UINT *) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CheckMultisampleQualityLevels(DXGI_FORMAT, UINT, UINT *) noexcept override { return E_NOTIMPL; }
    void STDMETHODCALLTYPE CheckCounterInfo(D3D11_COUNTER_INFO *) noexcept override {}
    HRESULT STDMETHODCALLTYPE CheckCounter(const D3D11_COUNTER_DESC *, D3D11_COUNTER_TYPE *, UINT *, LPSTR, UINT *, LPSTR, UINT *, LPSTR, UINT *) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D11_FEATURE, void *, UINT) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT *, void *) noexcept override { return DXGI_ERROR_NOT_FOUND; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void *) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown *) noexcept override { return E_NOTIMPL; }
    D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetFeatureLevel() noexcept override { return D3D_FEATURE_LEVEL_11_1; }
    UINT STDMETHODCALLTYPE GetCreationFlags() noexcept override { return 0; }
    HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() noexcept override { return S_OK; }
    void STDMETHODCALLTYPE GetImmediateContext(ID3D11DeviceContext **) noexcept override {}
    HRESULT STDMETHODCALLTYPE SetExceptionMode(UINT) noexcept override { return S_OK; }
    UINT STDMETHODCALLTYPE GetExceptionMode() noexcept override { return 0; }

private:
    ULONG m_ref = 1;
};

class MockRawDevice final : public MockDeviceBase
{
public:
    int create_count = 0;
    bool force_dedup = false;
    ID3D11SamplerState *dedup_target = nullptr;
    D3D11_SAMPLER_DESC last_desc {};

    HRESULT STDMETHODCALLTYPE CreateSamplerState(
        const D3D11_SAMPLER_DESC *pSamplerDesc,
        ID3D11SamplerState **ppSamplerState) noexcept override
    {
        if (pSamplerDesc == nullptr || ppSamplerState == nullptr)
            return E_INVALIDARG;
        ++create_count;
        last_desc = *pSamplerDesc;
        if (force_dedup && dedup_target != nullptr)
        {
            dedup_target->AddRef();
            *ppSamplerState = dedup_target;
            return S_OK;
        }
        *ppSamplerState = new MockSampler(this, *pSamplerDesc);
        return S_OK;
    }
};

// 模拟 ReShade64 + OptiScaler：包装设备，但返回未包装的 raw 采样器（其 GetDevice 返回 raw）。
class MockProxyDevice final : public MockDeviceBase
{
public:
    explicit MockProxyDevice(MockRawDevice *raw) noexcept
        : m_raw(raw)
    {
    }

    HRESULT STDMETHODCALLTYPE CreateSamplerState(
        const D3D11_SAMPLER_DESC *pSamplerDesc,
        ID3D11SamplerState **ppSamplerState) noexcept override
    {
        return m_raw->CreateSamplerState(pSamplerDesc, ppSamplerState);
    }

    MockRawDevice *m_raw = nullptr;
};

// 模拟原生无包装设备：设备 vtable 已被 hook，CreateSamplerState 直接重入 on_create_sampler_state。
class MockHookedRawDevice final : public MockDeviceBase
{
public:
    int raw_create_count = 0;
    int hook_entry_count = 0;

    static HRESULT STDMETHODCALLTYPE orig_create(
        ID3D11Device *dev, const D3D11_SAMPLER_DESC *desc, ID3D11SamplerState **out) noexcept
    {
        auto *self = static_cast<MockHookedRawDevice *>(dev);
        ++self->raw_create_count;
        *out = new MockSampler(self, *desc);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE CreateSamplerState(
        const D3D11_SAMPLER_DESC *pSamplerDesc,
        ID3D11SamplerState **ppSamplerState) noexcept override
    {
        ++hook_entry_count;
        return sampler_mip_bias::on_create_sampler_state(
            this, pSamplerDesc, ppSamplerState, &MockHookedRawDevice::orig_create);
    }
};

MockProxyDevice *g_expected_proxy = nullptr;
bool g_proxy_this_mismatch = false;
int g_proxy_orig_calls = 0;

HRESULT STDMETHODCALLTYPE proxy_orig_create_sampler(
    ID3D11Device *device, const D3D11_SAMPLER_DESC *desc, ID3D11SamplerState **ppSamplerState) noexcept
{
    ++g_proxy_orig_calls;
    if (device != g_expected_proxy)
    {
        g_proxy_this_mismatch = true;
        return E_UNEXPECTED;
    }
    return g_expected_proxy->CreateSamplerState(desc, ppSamplerState);
}

ID3D11SamplerState *g_last_bound_sampler = nullptr;
int g_pss_orig_calls = 0;

void STDMETHODCALLTYPE mock_orig_ps_set_samplers(
    ID3D11DeviceContext *, UINT, UINT count, ID3D11SamplerState *const *samplers) noexcept
{
    ++g_pss_orig_calls;
    g_last_bound_sampler = (count > 0 && samplers != nullptr) ? samplers[0] : nullptr;
}

void test_runtime_proxy_device_regression()
{
    using namespace sampler_mip_bias;
    g_runtime_logs.clear();
    g_live_samplers = 0;
    g_proxy_this_mismatch = false;
    g_proxy_orig_calls = 0;
    g_pss_orig_calls = 0;
    g_last_bound_sampler = nullptr;

    Config cfg {};
    cfg.bias_mode = BiasMode::Auto;
    cfg.force_anisotropy = 16;
    configure(cfg, &runtime_log_sink);

    MockRawDevice raw_dev;
    MockProxyDevice proxy_dev(&raw_dev);
    g_expected_proxy = &proxy_dev;

    // 经代理设备创建 base（其内部 GetDevice 返回 &raw_dev）
    D3D11_SAMPLER_DESC sd = make_default_linear_wrap();
    ID3D11SamplerState *base = nullptr;
    const HRESULT hr = on_create_sampler_state(&proxy_dev, &sd, &base, &proxy_orig_create_sampler);
    CHECK(hr == S_OK && base != nullptr);
    CHECK(g_proxy_orig_calls == 1);
    CHECK(!g_proxy_this_mismatch);

    // 2560x1440 -> 3840x2160：ratio=2/3, log2=-0.585, bucket=5 (-0.625f)
    on_resolution(2560, 1440, 3840, 2160);
    ID3D11SamplerState *bind_arr[1] = { base };
    on_ps_set_samplers(nullptr, 0, 1, bind_arr, &mock_orig_ps_set_samplers);
    CHECK(!g_proxy_this_mismatch);
    CHECK(g_proxy_orig_calls == 1); // 变体绝不能拿 raw_dev 去调 proxy_orig_create_sampler
    CHECK(raw_dev.create_count == 2); // 1 次 base + 1 次 variant
    CHECK(g_last_bound_sampler != nullptr && g_last_bound_sampler != base);

    D3D11_SAMPLER_DESC vdesc {};
    g_last_bound_sampler->GetDesc(&vdesc);
    CHECK(near_eq(vdesc.MipLODBias, -0.625f));
    CHECK(vdesc.Filter == D3D11_FILTER_ANISOTROPIC);
    CHECK(vdesc.MaxAnisotropy == 16u);

    // 第二次命中 seqlock 快表：不再创建新变体
    ID3D11SamplerState *first_variant = g_last_bound_sampler;
    on_ps_set_samplers(nullptr, 0, 1, bind_arr, &mock_orig_ps_set_samplers);
    CHECK(g_last_bound_sampler == first_variant);
    CHECK(raw_dev.create_count == 2);

    // 释放 base 必须连带释放变体（零泄漏）
    base->Release();
    CHECK(g_live_samplers == 0);
}

void test_runtime_hooked_raw_device_reentrancy()
{
    using namespace sampler_mip_bias;
    g_runtime_logs.clear();
    g_live_samplers = 0;
    g_last_bound_sampler = nullptr;

    Config cfg {};
    cfg.bias_mode = BiasMode::Auto;
    cfg.force_anisotropy = 16;
    configure(cfg, &runtime_log_sink);

    MockHookedRawDevice hooked_dev;
    D3D11_SAMPLER_DESC sd = make_default_linear_wrap();
    ID3D11SamplerState *base = nullptr;
    const HRESULT hr = hooked_dev.CreateSamplerState(&sd, &base);
    CHECK(hr == S_OK && base != nullptr);
    CHECK(hooked_dev.hook_entry_count == 1);
    CHECK(hooked_dev.raw_create_count == 1);
    const std::size_t logs_after_base = g_runtime_logs.size();
    CHECK(logs_after_base == 1u);

    on_resolution(1920, 1080, 3840, 2160); // bucket=8 (-1.0f)
    const std::size_t logs_after_res = g_runtime_logs.size();
    CHECK(logs_after_res == logs_after_base + 1u);

    ID3D11SamplerState *bind_arr[1] = { base };
    on_ps_set_samplers(nullptr, 0, 1, bind_arr, &mock_orig_ps_set_samplers);
    // ScopedInternalCreate 放行重入：无额外 sample 日志、无死锁、无双重改写
    CHECK(hooked_dev.hook_entry_count == 2);
    CHECK(hooked_dev.raw_create_count == 2);
    CHECK(g_runtime_logs.size() == logs_after_res);
    CHECK(g_last_bound_sampler != nullptr && g_last_bound_sampler != base);

    D3D11_SAMPLER_DESC vdesc {};
    g_last_bound_sampler->GetDesc(&vdesc);
    CHECK(near_eq(vdesc.MipLODBias, -1.0f));
    CHECK(vdesc.Filter == D3D11_FILTER_ANISOTROPIC);
    CHECK(vdesc.MaxAnisotropy == 16u);

    base->Release();
    CHECK(g_live_samplers == 0);
}

void test_runtime_bucket_lifecycle_dedup_and_detach()
{
    using namespace sampler_mip_bias;
    g_runtime_logs.clear();
    g_live_samplers = 0;
    g_last_bound_sampler = nullptr;

    Config cfg {};
    cfg.bias_mode = BiasMode::Auto;
    cfg.force_anisotropy = 16;
    configure(cfg, &runtime_log_sink);

    MockRawDevice raw_dev;
    MockProxyDevice proxy_dev(&raw_dev);
    g_expected_proxy = &proxy_dev;

    // 1) bucket 切换 5 -> 0 -> 8
    D3D11_SAMPLER_DESC sd = make_default_linear_wrap();
    ID3D11SamplerState *base = nullptr;
    CHECK(on_create_sampler_state(&proxy_dev, &sd, &base, &proxy_orig_create_sampler) == S_OK);
    ID3D11SamplerState *bind_arr[1] = { base };

    on_resolution(2560, 1440, 3840, 2160); // bucket 5
    on_ps_set_samplers(nullptr, 0, 1, bind_arr, &mock_orig_ps_set_samplers);
    CHECK(g_last_bound_sampler != nullptr && g_last_bound_sampler != base);
    D3D11_SAMPLER_DESC vd {};
    g_last_bound_sampler->GetDesc(&vd);
    CHECK(near_eq(vd.MipLODBias, -0.625f));

    // >=1.0 零偏移态直接透传 base
    on_resolution(3840, 2160, 3840, 2160); // bucket 0
    on_ps_set_samplers(nullptr, 0, 1, bind_arr, &mock_orig_ps_set_samplers);
    CHECK(g_last_bound_sampler == base);

    on_resolution(1920, 1080, 3840, 2160); // bucket 8
    on_ps_set_samplers(nullptr, 0, 1, bind_arr, &mock_orig_ps_set_samplers);
    CHECK(g_last_bound_sampler != nullptr && g_last_bound_sampler != base);
    g_last_bound_sampler->GetDesc(&vd);
    CHECK(near_eq(vd.MipLODBias, -1.0f));

    // 释放 base 必须连带释放全部变体（bucket 5 + bucket 8）
    base->Release();
    CHECK(g_live_samplers == 0);

    // 2) 去重 (created == base)：不得产生 COM 循环引用
    ID3D11SamplerState *dedup_base = nullptr;
    CHECK(on_create_sampler_state(&proxy_dev, &sd, &dedup_base, &proxy_orig_create_sampler) == S_OK);
    raw_dev.force_dedup = true;
    raw_dev.dedup_target = dedup_base;
    ID3D11SamplerState *dedup_arr[1] = { dedup_base };
    on_ps_set_samplers(nullptr, 0, 1, dedup_arr, &mock_orig_ps_set_samplers);
    CHECK(g_last_bound_sampler == dedup_base);
    raw_dev.force_dedup = false;
    raw_dev.dedup_target = nullptr;
    dedup_base->Release();
    CHECK(g_live_samplers == 0);

    // 3) 最终用例：detach_on_process_exit 后 Release() 返回 0 且不释放变体
    ID3D11SamplerState *exit_base = nullptr;
    CHECK(on_create_sampler_state(&proxy_dev, &sd, &exit_base, &proxy_orig_create_sampler) == S_OK);
    ID3D11SamplerState *exit_arr[1] = { exit_base };
    on_ps_set_samplers(nullptr, 0, 1, exit_arr, &mock_orig_ps_set_samplers);
    ID3D11SamplerState *exit_var = g_last_bound_sampler;
    CHECK(exit_var != nullptr && exit_var != exit_base);
    auto *exit_var_mock = static_cast<MockSampler *>(exit_var);
    CHECK(exit_var_mock->ref_count() == 1u);

    detach_on_process_exit();
    // 退出后调 on_ps_set_samplers 直接透传 base；释放 base 不释放 exit_var
    on_ps_set_samplers(nullptr, 0, 1, exit_arr, &mock_orig_ps_set_samplers);
    CHECK(g_last_bound_sampler == exit_base);
    exit_base->Release();
    CHECK(exit_var_mock->ref_count() == 1u);
}

} // namespace

int main()
{
    test_parse_mip_lod_bias();
    test_parse_force_anisotropy();
    test_quantization_and_auto_bias();
    test_classify_and_rewrite();
    test_runtime_proxy_device_regression();
    test_runtime_hooked_raw_device_reentrancy();
    test_runtime_bucket_lifecycle_dedup_and_detach();

    std::printf("=== %d checks, %d failures ===\n", g_checks, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
