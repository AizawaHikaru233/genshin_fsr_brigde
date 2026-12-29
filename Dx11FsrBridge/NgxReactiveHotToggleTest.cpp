// NgxReactiveHotToggleTest.cpp —— D3D11 Reactive Mask 热切离线回归测试（L2-Maint / §41）
//
// 验证目标（直接通过 #include "NgxBackend.cpp" 驱动真实生产路径，不依赖修复后才新增的字段）：
//   1. 冷关建池（无 inst.reactive / inst.reactive_uav）→ 同实例热开（pool_epoch 不变）：
//      普通合并与 PQ 合并均自动懒建、256/256 像素为 255、BiasCurrentColorMask 指向当前 inst.reactive。
//   2. 冷开 → 同实例热关：普通合并与 PQ 合并预填哨兵 17 后 256/256 像素保持 17、
//      BiasCurrentColorMask 写入次数递增且最新指针为 nullptr。
//   3. 反复切换 关 → 开 → 关 → 开（同实例不换分辨率，pool_epoch 不变）：每步像素与绑定与冷启动一致。
//   4. 独立派发回退路径（depth 16x16 vs motion 32x32，same_dm == false）：冷关→热开→热关的像素与绑定。
//   5. 强制 R8 分配失败注入与边沿重试：
//      - 注入 R8 E_OUTOFMEMORY 后热开（普通合并 / PQ 合并 / 独立派发）：inst.reactive==nullptr、
//        depth 与 motion 写出非零有效数据（PQ 路径 inst.color 完成独立解码写出非零）、参数必为 nullptr；
//      - 解除注入后同实例继续开启：失败锁存期间不重试（R8 尝试次数不增）；
//      - 热关 → 再热开：关→开边沿清锁存，重新分配成功写满 255、参数指向当前纹理；
//      - 冷开写过有效蒙版 → 热关（保留旧 inst.reactive 且预填哨兵 17）→ 参数必为 nullptr。
//   6. 默认长期关闭：冷关连跑多帧，不分配 inst.reactive / inst.reactive_uav，每帧显式写 nullptr，守卫未触发。
//   7. 设备重建：清理缓存 ctx / shaders / pool 后换新设备，重验冷关→热开与冷开→热关。
//   8. SEH 守卫保留验证（放最后，因为会置位进程级 g_vt_guard_tripped）。

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include "BridgeLogger.h"
#include "FbFamilyTakeover.h"
#include "FfxBackend.h"

// ---- 最小外部桩：满足 NgxBackend.cpp 的链接依赖 ----
namespace blog
{

bool active()
{
    return false;
}

bool enabled(Level, std::string_view)
{
    return false;
}

void write(Level, std::string_view, std::string_view)
{
}

} // namespace blog

namespace ffx
{

BackendKind backend()
{
    return BackendKind::Ngx;
}

bool depth_inverted()
{
    return true;
}

bool motion_vectors_jittered()
{
    return false;
}

bool hdr_input()
{
    return false;
}

} // namespace ffx

namespace fb_family_takeover
{

void notify_accumulate_result(bool, std::uint64_t)
{
}

std::uint64_t accumulate_cleared_count()
{
    return 0;
}

} // namespace fb_family_takeover

#include "NgxBackend.cpp"

namespace
{

using Microsoft::WRL::ComPtr;

constexpr UINT kPoolSize = 16u;
constexpr UINT kPixelCount = kPoolSize * kPoolSize;
constexpr std::uint64_t kInstanceKey = 0x1001ull;
constexpr unsigned char kSentinel = 17u;

int g_checks = 0;
int g_failures = 0;

void check_cond(bool ok, const char *name, const char *detail = "")
{
    ++g_checks;
    if (!ok)
    {
        ++g_failures;
        std::printf("FAIL: %s%s%s\n", name, (detail && detail[0]) ? " | " : "", detail ? detail : "");
    }
}

void require_hr(HRESULT hr, const char *what)
{
    if (FAILED(hr))
    {
        std::printf("FATAL HR: %s hr=0x%08X\n", what, static_cast<unsigned>(hr));
        std::exit(2);
    }
}

// 模拟 NVSDK_NGX_Parameter：记录 BiasCurrentColorMask 写入次数与最新指针。
struct MockNgxParams final : NVSDK_NGX_Parameter
{
    int mask_writes = 0;
    ID3D11Resource *last_mask = nullptr;
    bool throw_on_mask = false;

    void reset_counters()
    {
        mask_writes = 0;
        last_mask = nullptr;
    }

    void Set(const char *name, ID3D11Resource *res) override
    {
        if (name != nullptr && std::strcmp(name, ngxguard::kParamBiasCurrentColorMask.name) == 0)
        {
            if (throw_on_mask)
                RaiseException(0xE0000042u, 0, 0, nullptr);
            ++mask_writes;
            last_mask = res;
        }
    }

#define MOCK_GET(T) \
    NVSDK_NGX_Result Get(const char *, T *) const override { return NVSDK_NGX_Result_Fail; }
#define MOCK_PAIR(T) \
    void Set(const char *, T) override {} \
    MOCK_GET(T)

    MOCK_PAIR(float)
    MOCK_PAIR(double)
    MOCK_PAIR(unsigned long long)
    MOCK_PAIR(unsigned int)
    MOCK_PAIR(int)
    MOCK_PAIR(void *)
    MOCK_PAIR(ID3D12Resource *)
    MOCK_GET(ID3D11Resource *)

#undef MOCK_PAIR
#undef MOCK_GET

    void Reset() override {}
};

// 委托包装 ID3D11Device：可在开关打开时对 DXGI_FORMAT_R8_UNORM 的 CreateTexture2D 注入 E_OUTOFMEMORY。
class FailR8Device final : public ID3D11Device
{
public:
    explicit FailR8Device(ID3D11Device *inner)
        : inner_(inner)
    {
        if (inner_ != nullptr)
            inner_->AddRef();
    }

    ~FailR8Device()
    {
        if (inner_ != nullptr)
            inner_->Release();
    }

    void set_fail_r8(bool on) { fail_r8_ = on; }
    int r8_attempts() const { return r8_attempts_; }
    void reset_r8_attempts() { r8_attempts_ = 0; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override
    {
        if (ppvObject == nullptr)
            return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11Device))
        {
            *ppvObject = static_cast<ID3D11Device *>(this);
            AddRef();
            return S_OK;
        }
        return inner_->QueryInterface(riid, ppvObject);
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return static_cast<ULONG>(ref_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG n = static_cast<ULONG>(ref_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (n == 0)
            delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE CreateBuffer(const D3D11_BUFFER_DESC *pDesc,
                                           const D3D11_SUBRESOURCE_DATA *pInitialData,
                                           ID3D11Buffer **ppBuffer) override
    {
        return inner_->CreateBuffer(pDesc, pInitialData, ppBuffer);
    }

    HRESULT STDMETHODCALLTYPE CreateTexture1D(const D3D11_TEXTURE1D_DESC *pDesc,
                                              const D3D11_SUBRESOURCE_DATA *pInitialData,
                                              ID3D11Texture1D **ppTexture1D) override
    {
        return inner_->CreateTexture1D(pDesc, pInitialData, ppTexture1D);
    }

    HRESULT STDMETHODCALLTYPE CreateTexture2D(const D3D11_TEXTURE2D_DESC *pDesc,
                                              const D3D11_SUBRESOURCE_DATA *pInitialData,
                                              ID3D11Texture2D **ppTexture2D) override
    {
        if (pDesc != nullptr && pDesc->Format == DXGI_FORMAT_R8_UNORM)
        {
            ++r8_attempts_;
            if (fail_r8_)
            {
                if (ppTexture2D != nullptr)
                    *ppTexture2D = nullptr;
                return E_OUTOFMEMORY;
            }
        }
        return inner_->CreateTexture2D(pDesc, pInitialData, ppTexture2D);
    }

    HRESULT STDMETHODCALLTYPE CreateTexture3D(const D3D11_TEXTURE3D_DESC *pDesc,
                                              const D3D11_SUBRESOURCE_DATA *pInitialData,
                                              ID3D11Texture3D **ppTexture3D) override
    {
        return inner_->CreateTexture3D(pDesc, pInitialData, ppTexture3D);
    }

    HRESULT STDMETHODCALLTYPE CreateShaderResourceView(ID3D11Resource *pResource,
                                                       const D3D11_SHADER_RESOURCE_VIEW_DESC *pDesc,
                                                       ID3D11ShaderResourceView **ppSRView) override
    {
        return inner_->CreateShaderResourceView(pResource, pDesc, ppSRView);
    }

    HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(ID3D11Resource *pResource,
                                                        const D3D11_UNORDERED_ACCESS_VIEW_DESC *pDesc,
                                                        ID3D11UnorderedAccessView **ppUAView) override
    {
        return inner_->CreateUnorderedAccessView(pResource, pDesc, ppUAView);
    }

    HRESULT STDMETHODCALLTYPE CreateRenderTargetView(ID3D11Resource *pResource,
                                                     const D3D11_RENDER_TARGET_VIEW_DESC *pDesc,
                                                     ID3D11RenderTargetView **ppRTView) override
    {
        return inner_->CreateRenderTargetView(pResource, pDesc, ppRTView);
    }

    HRESULT STDMETHODCALLTYPE CreateDepthStencilView(ID3D11Resource *pResource,
                                                     const D3D11_DEPTH_STENCIL_VIEW_DESC *pDesc,
                                                     ID3D11DepthStencilView **ppDepthStencilView) override
    {
        return inner_->CreateDepthStencilView(pResource, pDesc, ppDepthStencilView);
    }

    HRESULT STDMETHODCALLTYPE CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC *pInputElementDescs,
                                                UINT NumElements,
                                                const void *pShaderBytecodeWithInputSignature,
                                                SIZE_T BytecodeLength,
                                                ID3D11InputLayout **ppInputLayout) override
    {
        return inner_->CreateInputLayout(pInputElementDescs, NumElements,
                                         pShaderBytecodeWithInputSignature, BytecodeLength,
                                         ppInputLayout);
    }

    HRESULT STDMETHODCALLTYPE CreateVertexShader(const void *pShaderBytecode, SIZE_T BytecodeLength,
                                                 ID3D11ClassLinkage *pClassLinkage,
                                                 ID3D11VertexShader **ppVertexShader) override
    {
        return inner_->CreateVertexShader(pShaderBytecode, BytecodeLength, pClassLinkage, ppVertexShader);
    }

    HRESULT STDMETHODCALLTYPE CreateGeometryShader(const void *pShaderBytecode, SIZE_T BytecodeLength,
                                                   ID3D11ClassLinkage *pClassLinkage,
                                                   ID3D11GeometryShader **ppGeometryShader) override
    {
        return inner_->CreateGeometryShader(pShaderBytecode, BytecodeLength, pClassLinkage, ppGeometryShader);
    }

    HRESULT STDMETHODCALLTYPE CreateGeometryShaderWithStreamOutput(
        const void *pShaderBytecode, SIZE_T BytecodeLength,
        const D3D11_SO_DECLARATION_ENTRY *pSODeclaration, UINT NumEntries,
        const UINT *pBufferStrides, UINT NumStrides, UINT RasterizedStream,
        ID3D11ClassLinkage *pClassLinkage, ID3D11GeometryShader **ppGeometryShader) override
    {
        return inner_->CreateGeometryShaderWithStreamOutput(
            pShaderBytecode, BytecodeLength, pSODeclaration, NumEntries,
            pBufferStrides, NumStrides, RasterizedStream, pClassLinkage, ppGeometryShader);
    }

    HRESULT STDMETHODCALLTYPE CreatePixelShader(const void *pShaderBytecode, SIZE_T BytecodeLength,
                                                ID3D11ClassLinkage *pClassLinkage,
                                                ID3D11PixelShader **ppPixelShader) override
    {
        return inner_->CreatePixelShader(pShaderBytecode, BytecodeLength, pClassLinkage, ppPixelShader);
    }

    HRESULT STDMETHODCALLTYPE CreateHullShader(const void *pShaderBytecode, SIZE_T BytecodeLength,
                                               ID3D11ClassLinkage *pClassLinkage,
                                               ID3D11HullShader **ppHullShader) override
    {
        return inner_->CreateHullShader(pShaderBytecode, BytecodeLength, pClassLinkage, ppHullShader);
    }

    HRESULT STDMETHODCALLTYPE CreateDomainShader(const void *pShaderBytecode, SIZE_T BytecodeLength,
                                                 ID3D11ClassLinkage *pClassLinkage,
                                                 ID3D11DomainShader **ppDomainShader) override
    {
        return inner_->CreateDomainShader(pShaderBytecode, BytecodeLength, pClassLinkage, ppDomainShader);
    }

    HRESULT STDMETHODCALLTYPE CreateComputeShader(const void *pShaderBytecode, SIZE_T BytecodeLength,
                                                  ID3D11ClassLinkage *pClassLinkage,
                                                  ID3D11ComputeShader **ppComputeShader) override
    {
        return inner_->CreateComputeShader(pShaderBytecode, BytecodeLength, pClassLinkage, ppComputeShader);
    }

    HRESULT STDMETHODCALLTYPE CreateClassLinkage(ID3D11ClassLinkage **ppLinkage) override
    {
        return inner_->CreateClassLinkage(ppLinkage);
    }

    HRESULT STDMETHODCALLTYPE CreateBlendState(const D3D11_BLEND_DESC *pBlendStateDesc,
                                               ID3D11BlendState **ppBlendState) override
    {
        return inner_->CreateBlendState(pBlendStateDesc, ppBlendState);
    }

    HRESULT STDMETHODCALLTYPE CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC *pDepthStencilDesc,
                                                      ID3D11DepthStencilState **ppDepthStencilState) override
    {
        return inner_->CreateDepthStencilState(pDepthStencilDesc, ppDepthStencilState);
    }

    HRESULT STDMETHODCALLTYPE CreateRasterizerState(const D3D11_RASTERIZER_DESC *pRasterizerDesc,
                                                    ID3D11RasterizerState **ppRasterizerState) override
    {
        return inner_->CreateRasterizerState(pRasterizerDesc, ppRasterizerState);
    }

    HRESULT STDMETHODCALLTYPE CreateSamplerState(const D3D11_SAMPLER_DESC *pSamplerDesc,
                                                 ID3D11SamplerState **ppSamplerState) override
    {
        return inner_->CreateSamplerState(pSamplerDesc, ppSamplerState);
    }

    HRESULT STDMETHODCALLTYPE CreateQuery(const D3D11_QUERY_DESC *pQueryDesc, ID3D11Query **ppQuery) override
    {
        return inner_->CreateQuery(pQueryDesc, ppQuery);
    }

    HRESULT STDMETHODCALLTYPE CreatePredicate(const D3D11_QUERY_DESC *pPredicateDesc,
                                              ID3D11Predicate **ppPredicate) override
    {
        return inner_->CreatePredicate(pPredicateDesc, ppPredicate);
    }

    HRESULT STDMETHODCALLTYPE CreateCounter(const D3D11_COUNTER_DESC *pCounterDesc,
                                            ID3D11Counter **ppCounter) override
    {
        return inner_->CreateCounter(pCounterDesc, ppCounter);
    }

    HRESULT STDMETHODCALLTYPE CreateDeferredContext(UINT ContextFlags,
                                                    ID3D11DeviceContext **ppDeferredContext) override
    {
        return inner_->CreateDeferredContext(ContextFlags, ppDeferredContext);
    }

    HRESULT STDMETHODCALLTYPE OpenSharedResource(HANDLE hResource, REFIID ReturnedInterface,
                                                 void **ppResource) override
    {
        return inner_->OpenSharedResource(hResource, ReturnedInterface, ppResource);
    }

    HRESULT STDMETHODCALLTYPE CheckFormatSupport(DXGI_FORMAT Format, UINT *pFormatSupport) override
    {
        return inner_->CheckFormatSupport(Format, pFormatSupport);
    }

    HRESULT STDMETHODCALLTYPE CheckMultisampleQualityLevels(DXGI_FORMAT Format, UINT SampleCount,
                                                          UINT *pNumQualityLevels) override
    {
        return inner_->CheckMultisampleQualityLevels(Format, SampleCount, pNumQualityLevels);
    }

    void STDMETHODCALLTYPE CheckCounterInfo(D3D11_COUNTER_INFO *pCounterInfo) override
    {
        inner_->CheckCounterInfo(pCounterInfo);
    }

    HRESULT STDMETHODCALLTYPE CheckCounter(const D3D11_COUNTER_DESC *pDesc, D3D11_COUNTER_TYPE *pType,
                                           UINT *pActiveCounters, LPSTR szName, UINT *pNameLength,
                                           LPSTR szUnits, UINT *pUnitsLength, LPSTR szDescription,
                                           UINT *pDescriptionLength) override
    {
        return inner_->CheckCounter(pDesc, pType, pActiveCounters, szName, pNameLength,
                                    szUnits, pUnitsLength, szDescription, pDescriptionLength);
    }

    HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D11_FEATURE Feature, void *pFeatureSupportData,
                                                  UINT FeatureSupportDataSize) override
    {
        return inner_->CheckFeatureSupport(Feature, pFeatureSupportData, FeatureSupportDataSize);
    }

    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT *pDataSize, void *pData) override
    {
        return inner_->GetPrivateData(guid, pDataSize, pData);
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT DataSize, const void *pData) override
    {
        return inner_->SetPrivateData(guid, DataSize, pData);
    }

    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown *pData) override
    {
        return inner_->SetPrivateDataInterface(guid, pData);
    }

    D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetFeatureLevel() override
    {
        return inner_->GetFeatureLevel();
    }

    UINT STDMETHODCALLTYPE GetCreationFlags() override
    {
        return inner_->GetCreationFlags();
    }

    HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override
    {
        return inner_->GetDeviceRemovedReason();
    }

    void STDMETHODCALLTYPE GetImmediateContext(ID3D11DeviceContext **ppImmediateContext) override
    {
        inner_->GetImmediateContext(ppImmediateContext);
    }

    HRESULT STDMETHODCALLTYPE SetExceptionMode(UINT RaiseFlags) override
    {
        return inner_->SetExceptionMode(RaiseFlags);
    }

    UINT STDMETHODCALLTYPE GetExceptionMode() override
    {
        return inner_->GetExceptionMode();
    }

private:
    ID3D11Device *inner_ = nullptr;
    std::atomic<long> ref_ { 1 };
    bool fail_r8_ = false;
    int r8_attempts_ = 0;
};

struct TestEnv
{
    ComPtr<ID3D11Device> real_dev;
    ComPtr<FailR8Device> wrap_dev;
    ComPtr<ID3D11DeviceContext> ctx;

    ComPtr<ID3D11Texture2D> color_tex;
    ComPtr<ID3D11Texture2D> output_tex;
    ComPtr<ID3D11Texture2D> depth_tex;
    ComPtr<ID3D11Texture2D> motion_same_tex;
    ComPtr<ID3D11Texture2D> motion_diff_tex;

    ComPtr<ID3D11Texture2D> read_r8;
    ComPtr<ID3D11Texture2D> read_r32;
    ComPtr<ID3D11Texture2D> read_rg16f;
    ComPtr<ID3D11Texture2D> read_rgba16f;

    D3D11_TEXTURE2D_DESC cdesc {};
    D3D11_TEXTURE2D_DESC odesc {};
    MockNgxParams params;

    bool init(bool try_hardware = true)
    {
        D3D_DRIVER_TYPE drivers[2] = { D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP };
        const int start = try_hardware ? 0 : 1;
        HRESULT hr = E_FAIL;
        D3D_DRIVER_TYPE used = D3D_DRIVER_TYPE_UNKNOWN;
        for (int i = start; i < 2; ++i)
        {
            hr = D3D11CreateDevice(nullptr, drivers[i], nullptr, 0, nullptr, 0,
                                   D3D11_SDK_VERSION, real_dev.ReleaseAndGetAddressOf(),
                                   nullptr, ctx.ReleaseAndGetAddressOf());
            if (SUCCEEDED(hr) && real_dev && ctx)
            {
                used = drivers[i];
                break;
            }
        }
        if (FAILED(hr) || !real_dev || !ctx)
        {
            std::printf("FATAL: D3D11CreateDevice failed hr=0x%08X\n", static_cast<unsigned>(hr));
            return false;
        }
        std::printf("driver=%s\n", used == D3D_DRIVER_TYPE_HARDWARE ? "HARDWARE" : "WARP");

        wrap_dev.Attach(new FailR8Device(real_dev.Get()));

        auto make_rt = [&](UINT w, UINT h, DXGI_FORMAT fmt, UINT extra_bind, const float clear[4])
        {
            D3D11_TEXTURE2D_DESC d {};
            d.Width = w;
            d.Height = h;
            d.MipLevels = 1;
            d.ArraySize = 1;
            d.Format = fmt;
            d.SampleDesc.Count = 1;
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | extra_bind;
            ComPtr<ID3D11Texture2D> t;
            require_hr(real_dev->CreateTexture2D(&d, nullptr, t.GetAddressOf()), "CreateTexture2D rt");
            ComPtr<ID3D11RenderTargetView> rtv;
            require_hr(real_dev->CreateRenderTargetView(t.Get(), nullptr, rtv.GetAddressOf()), "CreateRTV");
            ctx->ClearRenderTargetView(rtv.Get(), clear);
            return t;
        };

        auto make_staging = [&](UINT w, UINT h, DXGI_FORMAT fmt)
        {
            D3D11_TEXTURE2D_DESC d {};
            d.Width = w;
            d.Height = h;
            d.MipLevels = 1;
            d.ArraySize = 1;
            d.Format = fmt;
            d.SampleDesc.Count = 1;
            d.Usage = D3D11_USAGE_STAGING;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> t;
            require_hr(real_dev->CreateTexture2D(&d, nullptr, t.GetAddressOf()), "CreateTexture2D staging");
            return t;
        };

        const float clear_color[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
        const float clear_depth[4] = { 0.25f, 0.0f, 0.0f, 1.0f };
        // RG=(0.75, 0.25) -> 非零 MV；B=1.0 -> reactive=255。
        const float clear_motion[4] = { 0.75f, 0.25f, 1.0f, 1.0f };

        color_tex = make_rt(kPoolSize, kPoolSize, DXGI_FORMAT_R10G10B10A2_UNORM, 0u, clear_color);
        output_tex = make_rt(kPoolSize, kPoolSize, DXGI_FORMAT_R10G10B10A2_UNORM,
                             D3D11_BIND_UNORDERED_ACCESS, clear_color);
        depth_tex = make_rt(kPoolSize, kPoolSize, DXGI_FORMAT_R32_FLOAT, 0u, clear_depth);
        motion_same_tex = make_rt(kPoolSize, kPoolSize, DXGI_FORMAT_R16G16B16A16_UNORM, 0u, clear_motion);
        motion_diff_tex = make_rt(kPoolSize * 2u, kPoolSize * 2u, DXGI_FORMAT_R16G16B16A16_UNORM, 0u, clear_motion);

        read_r8 = make_staging(kPoolSize, kPoolSize, DXGI_FORMAT_R8_UNORM);
        read_r32 = make_staging(kPoolSize, kPoolSize, DXGI_FORMAT_R32_FLOAT);
        read_rg16f = make_staging(kPoolSize, kPoolSize, DXGI_FORMAT_R16G16_FLOAT);
        read_rgba16f = make_staging(kPoolSize, kPoolSize, DXGI_FORMAT_R16G16B16A16_FLOAT);

        color_tex->GetDesc(&cdesc);
        output_tex->GetDesc(&odesc);

        ngx::g_device = wrap_dev.Get();
        ngx::g_cached_ctx = ctx.Get();
        ngx::g_params = &params;
        ngx::g_release_all.store(false, std::memory_order_relaxed);
        return true;
    }

    void teardown()
    {
        ngx::g_params = nullptr;
        ngx::g_cached_ctx.Reset();
        ngx::release_pool_resources(ngx::g_inst);
        ngx::g_inst.key_valid = false;
        ngx::g_inst.feature_create_failed = false;
        ngx::g_inst.feature_flags_valid = false;
        ngxshaders::on_device_lost();
        ngx::g_device.Reset();
    }

    ffx::FrameInput make_input(bool same_dm) const
    {
        ffx::FrameInput in {};
        in.color = color_tex.Get();
        in.depth = depth_tex.Get();
        in.motion = same_dm ? motion_same_tex.Get() : motion_diff_tex.Get();
        in.output_target = output_tex.Get();
        in.render_w = kPoolSize;
        in.render_h = kPoolSize;
        in.display_w = kPoolSize;
        in.display_h = kPoolSize;
        in.jitter_x = 0.0f;
        in.jitter_y = 0.0f;
        in.motion_scale_x = 1.0f;
        in.motion_scale_y = 1.0f;
        in.pre_exposure = 1.0f;
        in.frame_time_delta_ms = 16.6f;
        in.reset = false;
        return in;
    }

    void cold_setup(bool use_reactive, bool pq_mode)
    {
        ngx::release_pool_resources(ngx::g_inst);
        ngxshaders::on_device_lost();
        ngx::g_inst.key = kInstanceKey;
        ngx::g_inst.key_valid = true;
        ngx::g_inst.rw = kPoolSize;
        ngx::g_inst.rh = kPoolSize;
        ngx::g_inst.dw = kPoolSize;
        ngx::g_inst.dh = kPoolSize;
        ngx::g_inst.color_fmt = cdesc.Format;
        ngx::g_inst.output_fmt = odesc.Format;
        ngx::g_inst.feature_create_failed = false;
        ngx::g_inst.feature_flags_valid = false;
        ngx::g_inst.zc_in_ok = false;
        ngx::g_inst.zc_out_ok = false;

        ngx::g_pq_chain.store(pq_mode, std::memory_order_relaxed);
        ngx::g_swapchain_hdr_state.store(pq_mode ? 2u : 0u, std::memory_order_release);
        ngx::set_use_reactive_mask(use_reactive);

        wrap_dev->set_fail_r8(false);
        wrap_dev->reset_r8_attempts();
        params.reset_counters();

        const bool pool_ok = ngx::create_pool(wrap_dev.Get(), ngx::g_inst,
                                              kPoolSize, kPoolSize, kPoolSize, kPoolSize,
                                              kInstanceKey);
        check_cond(pool_ok, "cold_setup.create_pool");
        check_cond(ngx::g_inst.pq_linear_active == pq_mode, "cold_setup.pq_linear_active");
        if (use_reactive)
            check_cond(ngx::g_inst.reactive != nullptr && ngx::g_inst.reactive_uav != nullptr,
                       "cold_setup.reactive_allocated_when_on");
        else
            check_cond(ngx::g_inst.reactive == nullptr && ngx::g_inst.reactive_uav == nullptr,
                       "cold_setup.reactive_skipped_when_off");
    }

    void prefill_reactive_sentinel() const
    {
        if (ngx::g_inst.reactive_uav)
        {
            const float sentinel[4] = { static_cast<float>(kSentinel) / 255.0f, 0.0f, 0.0f, 0.0f };
            ctx->ClearUnorderedAccessViewFloat(ngx::g_inst.reactive_uav.Get(), sentinel);
        }
    }

    bool run_frame(bool same_dm, bool prefill_sentinel)
    {
        if (prefill_sentinel)
            prefill_reactive_sentinel();

        const ffx::FrameInput in = make_input(same_dm);
        ngx::DispatchContext c { in, ctx.Get(), kInstanceKey };
        c.inst = &ngx::g_inst;
        c.cdesc = cdesc;
        c.odesc = odesc;

        if (ngx::dispatch_step_prologue(c) != ngx::StepResult::Proceed)
            return false;
        if (ngx::dispatch_step_pool(c) != ngx::StepResult::Proceed)
            return false;
        if (ngx::dispatch_step_shaders(c) != ngx::StepResult::Proceed)
            return false;
        if (ngx::dispatch_step_inputs(c) != ngx::StepResult::Proceed)
            return false;
        if (ngx::dispatch_step_params(c) != ngx::StepResult::Proceed)
            return false;
        return true;
    }

    void read_r8_counts(int &out_255, int &out_17) const
    {
        out_255 = 0;
        out_17 = 0;
        if (!ngx::g_inst.reactive)
            return;
        ctx->CopyResource(read_r8.Get(), ngx::g_inst.reactive.Get());
        D3D11_MAPPED_SUBRESOURCE m {};
        require_hr(ctx->Map(read_r8.Get(), 0, D3D11_MAP_READ, 0, &m), "Map r8");
        for (UINT y = 0; y < kPoolSize; ++y)
        {
            const unsigned char *row = static_cast<const unsigned char *>(m.pData) + y * m.RowPitch;
            for (UINT x = 0; x < kPoolSize; ++x)
            {
                if (row[x] == 255u)
                    ++out_255;
                if (row[x] == kSentinel)
                    ++out_17;
            }
        }
        ctx->Unmap(read_r8.Get(), 0);
    }

    bool has_nonzero_r32(ID3D11Texture2D *src) const
    {
        ctx->CopyResource(read_r32.Get(), src);
        D3D11_MAPPED_SUBRESOURCE m {};
        require_hr(ctx->Map(read_r32.Get(), 0, D3D11_MAP_READ, 0, &m), "Map r32");
        bool nz = false;
        for (UINT y = 0; y < kPoolSize && !nz; ++y)
        {
            const float *row = reinterpret_cast<const float *>(
                static_cast<const unsigned char *>(m.pData) + y * m.RowPitch);
            for (UINT x = 0; x < kPoolSize; ++x)
            {
                if (std::fabs(row[x]) > 1e-6f)
                {
                    nz = true;
                    break;
                }
            }
        }
        ctx->Unmap(read_r32.Get(), 0);
        return nz;
    }

    bool has_nonzero_rg16f(ID3D11Texture2D *src) const
    {
        ctx->CopyResource(read_rg16f.Get(), src);
        D3D11_MAPPED_SUBRESOURCE m {};
        require_hr(ctx->Map(read_rg16f.Get(), 0, D3D11_MAP_READ, 0, &m), "Map rg16f");
        bool nz = false;
        for (UINT y = 0; y < kPoolSize && !nz; ++y)
        {
            const std::uint16_t *row = reinterpret_cast<const std::uint16_t *>(
                static_cast<const unsigned char *>(m.pData) + y * m.RowPitch);
            for (UINT x = 0; x < kPoolSize * 2u; ++x)
            {
                if ((row[x] & 0x7FFFu) != 0u)
                {
                    nz = true;
                    break;
                }
            }
        }
        ctx->Unmap(read_rg16f.Get(), 0);
        return nz;
    }

    bool has_nonzero_rgba16f(ID3D11Texture2D *src) const
    {
        ctx->CopyResource(read_rgba16f.Get(), src);
        D3D11_MAPPED_SUBRESOURCE m {};
        require_hr(ctx->Map(read_rgba16f.Get(), 0, D3D11_MAP_READ, 0, &m), "Map rgba16f");
        bool nz = false;
        for (UINT y = 0; y < kPoolSize && !nz; ++y)
        {
            const std::uint16_t *row = reinterpret_cast<const std::uint16_t *>(
                static_cast<const unsigned char *>(m.pData) + y * m.RowPitch);
            for (UINT x = 0; x < kPoolSize * 3u; ++x)
            {
                if ((row[x] & 0x7FFFu) != 0u)
                {
                    nz = true;
                    break;
                }
            }
        }
        ctx->Unmap(read_rgba16f.Get(), 0);
        return nz;
    }

    void clear_outputs() const
    {
        const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        if (ngx::g_inst.depth_uav)
            ctx->ClearUnorderedAccessViewFloat(ngx::g_inst.depth_uav.Get(), zero);
        if (ngx::g_inst.motion_uav)
            ctx->ClearUnorderedAccessViewFloat(ngx::g_inst.motion_uav.Get(), zero);
        if (ngx::g_inst.color_uav)
            ctx->ClearUnorderedAccessViewFloat(ngx::g_inst.color_uav.Get(), zero);
    }
};

void print_case(const char *tag, bool pq, bool same_dm, int m255, int s17, int writes, bool ptr_eq_cur, bool ptr_null)
{
    std::printf("[%s] pq=%d same_dm=%d m255=%d s17=%d writes=%d ptr_cur=%d ptr_null=%d\n",
                tag, pq ? 1 : 0, same_dm ? 1 : 0, m255, s17, writes, ptr_eq_cur ? 1 : 0, ptr_null ? 1 : 0);
}

void run_cold_off_hot_on(TestEnv &env, bool pq_mode, const char *prefix)
{
    env.cold_setup(false, pq_mode);
    const std::uint64_t epoch0 = ngx::g_inst.pool_epoch;

    const int w0 = env.params.mask_writes;
    check_cond(env.run_frame(true, true), (std::string(prefix) + ".cold_off.run").c_str());
    check_cond(ngx::g_inst.pool_epoch == epoch0, (std::string(prefix) + ".cold_off.epoch").c_str());
    check_cond(ngx::g_inst.reactive == nullptr, (std::string(prefix) + ".cold_off.no_reactive_tex").c_str());
    check_cond(env.params.mask_writes == w0 + 1 && env.params.last_mask == nullptr,
               (std::string(prefix) + ".cold_off.param_null").c_str());
    print_case((std::string(prefix) + ".cold_off").c_str(), pq_mode, true, 0, 0,
               env.params.mask_writes - w0, false, env.params.last_mask == nullptr);

    ngx::set_use_reactive_mask(true);
    const int w1 = env.params.mask_writes;
    check_cond(env.run_frame(true, true), (std::string(prefix) + ".hot_on.run").c_str());
    check_cond(ngx::g_inst.pool_epoch == epoch0, (std::string(prefix) + ".hot_on.epoch_unchanged").c_str());
    check_cond(ngx::g_inst.reactive != nullptr && ngx::g_inst.reactive_uav != nullptr,
               (std::string(prefix) + ".hot_on.lazy_alloc").c_str());
    int m255 = 0, s17 = 0;
    env.read_r8_counts(m255, s17);
    const bool ptr_cur = (ngx::g_inst.reactive != nullptr && env.params.last_mask == ngx::g_inst.reactive.Get());
    print_case((std::string(prefix) + ".hot_on").c_str(), pq_mode, true, m255, s17,
               env.params.mask_writes - w1, ptr_cur, env.params.last_mask == nullptr);
    check_cond(m255 == static_cast<int>(kPixelCount) && s17 == 0,
               (std::string(prefix) + ".hot_on.pixels_255").c_str());
    check_cond(env.params.mask_writes == w1 + 1 && ptr_cur,
               (std::string(prefix) + ".hot_on.param_cur").c_str());
}

void run_cold_on_hot_off(TestEnv &env, bool pq_mode, const char *prefix)
{
    env.cold_setup(true, pq_mode);
    const std::uint64_t epoch0 = ngx::g_inst.pool_epoch;

    const int w0 = env.params.mask_writes;
    check_cond(env.run_frame(true, true), (std::string(prefix) + ".cold_on.run").c_str());
    int m255 = 0, s17 = 0;
    env.read_r8_counts(m255, s17);
    const bool ptr_cur = (env.params.last_mask == ngx::g_inst.reactive.Get());
    print_case((std::string(prefix) + ".cold_on").c_str(), pq_mode, true, m255, s17,
               env.params.mask_writes - w0, ptr_cur, env.params.last_mask == nullptr);
    check_cond(m255 == static_cast<int>(kPixelCount) && s17 == 0,
               (std::string(prefix) + ".cold_on.pixels_255").c_str());
    check_cond(env.params.mask_writes == w0 + 1 && ptr_cur,
               (std::string(prefix) + ".cold_on.param_cur").c_str());

    ngx::set_use_reactive_mask(false);
    const int w1 = env.params.mask_writes;
    check_cond(env.run_frame(true, true), (std::string(prefix) + ".hot_off.run").c_str());
    check_cond(ngx::g_inst.pool_epoch == epoch0, (std::string(prefix) + ".hot_off.epoch_unchanged").c_str());
    env.read_r8_counts(m255, s17);
    print_case((std::string(prefix) + ".hot_off").c_str(), pq_mode, true, m255, s17,
               env.params.mask_writes - w1,
               env.params.last_mask == ngx::g_inst.reactive.Get(),
               env.params.last_mask == nullptr);
    check_cond(s17 == static_cast<int>(kPixelCount) && m255 == 0,
               (std::string(prefix) + ".hot_off.sentinel_preserved").c_str());
    check_cond(env.params.mask_writes == w1 + 1 && env.params.last_mask == nullptr,
               (std::string(prefix) + ".hot_off.param_null").c_str());
}

void run_repeat_toggle(TestEnv &env, bool pq_mode, const char *prefix)
{
    env.cold_setup(false, pq_mode);
    const std::uint64_t epoch0 = ngx::g_inst.pool_epoch;
    const bool seq[4] = { false, true, false, true };
    for (int i = 0; i < 4; ++i)
    {
        const bool on = seq[i];
        ngx::set_use_reactive_mask(on);
        const int w = env.params.mask_writes;
        check_cond(env.run_frame(true, true), (std::string(prefix) + ".step" + std::to_string(i)).c_str());
        check_cond(ngx::g_inst.pool_epoch == epoch0, (std::string(prefix) + ".epoch" + std::to_string(i)).c_str());
        int m255 = 0, s17 = 0;
        env.read_r8_counts(m255, s17);
        const bool ptr_cur = (ngx::g_inst.reactive != nullptr && env.params.last_mask == ngx::g_inst.reactive.Get());
        print_case((std::string(prefix) + ".step" + std::to_string(i)).c_str(), pq_mode, true, m255, s17,
                   env.params.mask_writes - w, ptr_cur, env.params.last_mask == nullptr);
        if (on)
        {
            check_cond(m255 == static_cast<int>(kPixelCount) && s17 == 0,
                       (std::string(prefix) + ".on_pixels" + std::to_string(i)).c_str());
            check_cond(env.params.mask_writes == w + 1 && ptr_cur,
                       (std::string(prefix) + ".on_param" + std::to_string(i)).c_str());
        }
        else
        {
            if (ngx::g_inst.reactive != nullptr)
                check_cond(s17 == static_cast<int>(kPixelCount) && m255 == 0,
                           (std::string(prefix) + ".off_sentinel" + std::to_string(i)).c_str());
            check_cond(env.params.mask_writes == w + 1 && env.params.last_mask == nullptr,
                       (std::string(prefix) + ".off_param" + std::to_string(i)).c_str());
        }
    }
}

void run_separate_dispatch_fallback(TestEnv &env)
{
    env.cold_setup(false, false);
    const std::uint64_t epoch0 = ngx::g_inst.pool_epoch;

    const int w0 = env.params.mask_writes;
    check_cond(env.run_frame(false, true), "sep.cold_off.run");
    check_cond(ngx::g_inst.reactive == nullptr, "sep.cold_off.no_reactive");
    check_cond(env.params.mask_writes == w0 + 1 && env.params.last_mask == nullptr, "sep.cold_off.param_null");

    ngx::set_use_reactive_mask(true);
    const int w1 = env.params.mask_writes;
    check_cond(env.run_frame(false, true), "sep.hot_on.run");
    check_cond(ngx::g_inst.pool_epoch == epoch0, "sep.hot_on.epoch");
    int m255 = 0, s17 = 0;
    env.read_r8_counts(m255, s17);
    print_case("sep.hot_on", false, false, m255, s17,
               env.params.mask_writes - w1,
               ngx::g_inst.reactive != nullptr && env.params.last_mask == ngx::g_inst.reactive.Get(),
               env.params.last_mask == nullptr);
    check_cond(m255 == static_cast<int>(kPixelCount) && s17 == 0, "sep.hot_on.pixels_255");
    check_cond(env.params.mask_writes == w1 + 1 && env.params.last_mask == ngx::g_inst.reactive.Get(),
               "sep.hot_on.param_cur");

    ngx::set_use_reactive_mask(false);
    const int w2 = env.params.mask_writes;
    check_cond(env.run_frame(false, true), "sep.hot_off.run");
    env.read_r8_counts(m255, s17);
    print_case("sep.hot_off", false, false, m255, s17,
               env.params.mask_writes - w2,
               env.params.last_mask == ngx::g_inst.reactive.Get(),
               env.params.last_mask == nullptr);
    check_cond(s17 == static_cast<int>(kPixelCount) && m255 == 0, "sep.hot_off.sentinel_17");
    check_cond(env.params.mask_writes == w2 + 1 && env.params.last_mask == nullptr, "sep.hot_off.param_null");
}

void run_alloc_failure_and_edge_retry(TestEnv &env, bool pq_mode, bool same_dm, const char *prefix)
{
    env.cold_setup(false, pq_mode);
    env.wrap_dev->reset_r8_attempts();
    env.wrap_dev->set_fail_r8(true);

    // 注入 R8 失败后热开：确保 depth/motion (及 PQ color) 仍写出非零有效值，且参数写 nullptr。
    ngx::set_use_reactive_mask(true);
    env.clear_outputs();
    const int w1 = env.params.mask_writes;
    check_cond(env.run_frame(same_dm, false), (std::string(prefix) + ".fail_hot_on.run").c_str());
    check_cond(ngx::g_inst.reactive == nullptr, (std::string(prefix) + ".fail_hot_on.reactive_null").c_str());
    check_cond(env.wrap_dev->r8_attempts() == 1, (std::string(prefix) + ".fail_hot_on.attempts_1").c_str());
    check_cond(env.has_nonzero_r32(ngx::g_inst.depth.Get()),
               (std::string(prefix) + ".fail_hot_on.depth_nz").c_str());
    check_cond(env.has_nonzero_rg16f(ngx::g_inst.motion.Get()),
               (std::string(prefix) + ".fail_hot_on.motion_nz").c_str());
    if (pq_mode)
        check_cond(env.has_nonzero_rgba16f(ngx::g_inst.color.Get()),
                   (std::string(prefix) + ".fail_hot_on.pq_color_nz").c_str());
    check_cond(env.params.mask_writes == w1 + 1 && env.params.last_mask == nullptr,
               (std::string(prefix) + ".fail_hot_on.param_null").c_str());

    // 解除注入但保持开启：失败锁存期间不得重试。
    env.wrap_dev->set_fail_r8(false);
    const int w2 = env.params.mask_writes;
    check_cond(env.run_frame(same_dm, false), (std::string(prefix) + ".latch_hold.run").c_str());
    check_cond(ngx::g_inst.reactive == nullptr, (std::string(prefix) + ".latch_hold.still_null").c_str());
    check_cond(env.wrap_dev->r8_attempts() == 1, (std::string(prefix) + ".latch_hold.no_retry").c_str());
    check_cond(env.params.mask_writes == w2 + 1 && env.params.last_mask == nullptr,
               (std::string(prefix) + ".latch_hold.param_null").c_str());

    // 热关 → 再热开：关→开边沿清除失败锁存，重试成功并写满 255。
    ngx::set_use_reactive_mask(false);
    check_cond(env.run_frame(same_dm, false), (std::string(prefix) + ".edge_off.run").c_str());
    ngx::set_use_reactive_mask(true);
    const int w3 = env.params.mask_writes;
    check_cond(env.run_frame(same_dm, true), (std::string(prefix) + ".edge_on.run").c_str());
    check_cond(ngx::g_inst.reactive != nullptr, (std::string(prefix) + ".edge_on.reactive_ok").c_str());
    check_cond(env.wrap_dev->r8_attempts() == 2, (std::string(prefix) + ".edge_on.attempts_2").c_str());
    int m255 = 0, s17 = 0;
    env.read_r8_counts(m255, s17);
    check_cond(m255 == static_cast<int>(kPixelCount) && s17 == 0,
               (std::string(prefix) + ".edge_on.pixels_255").c_str());
    check_cond(env.params.mask_writes == w3 + 1 && env.params.last_mask == ngx::g_inst.reactive.Get(),
               (std::string(prefix) + ".edge_on.param_cur").c_str());
}

void run_cold_off_long_run(TestEnv &env)
{
    env.cold_setup(false, false);
    const int w0 = env.params.mask_writes;
    for (int i = 0; i < 6; ++i)
    {
        check_cond(env.run_frame(true, false), "long_off.run");
        check_cond(ngx::g_inst.reactive == nullptr && ngx::g_inst.reactive_uav == nullptr,
                   "long_off.no_alloc");
        check_cond(env.params.last_mask == nullptr, "long_off.param_null");
    }
    check_cond(env.params.mask_writes == w0 + 6, "long_off.writes_per_frame");
    check_cond(!ngxguard::ngx_guard_tripped(), "long_off.guard_untripped");
}

void run_seh_guard_check()
{
    MockNgxParams throwing;
    throwing.throw_on_mask = true;
    ngxguard::FrameParamBatch batch {};
    batch.has_bias_current_color_mask = true;
    batch.bias_current_color_mask = reinterpret_cast<ID3D11Resource *>(0x1234ull);
    NgxGuardResult gr {};
    const char *failed_key = nullptr;
    ngxguard::set_frame_params_batch(&throwing, &batch, &gr, &failed_key);
    check_cond(gr.tripped && gr.first_trip, "seh.tripped");
    check_cond(failed_key != nullptr &&
                   std::strcmp(failed_key, ngxguard::kParamBiasCurrentColorMask.name) == 0,
               "seh.failed_key");

    NgxGuardResult gr2 {};
    const char *failed_key2 = nullptr;
    ngxguard::set_frame_params_batch(&throwing, &batch, &gr2, &failed_key2);
    check_cond(gr2.skipped && !gr2.tripped, "seh.subsequent_skipped");
}

} // namespace

int main()
{
    {
        TestEnv env;
        if (!env.init(true))
            return 2;

        // 1. 冷关建池 → 同实例热开（普通合并 & PQ 合并）
        run_cold_off_hot_on(env, false, "m1_std");
        run_cold_off_hot_on(env, true, "m1_pq");

        // 2. 冷开 → 同实例热关（普通合并 & PQ 合并）
        run_cold_on_hot_off(env, false, "m2_std");
        run_cold_on_hot_off(env, true, "m2_pq");

        // 3. 反复切换 关→开→关→开（同实例）
        run_repeat_toggle(env, false, "m3_std");
        run_repeat_toggle(env, true, "m3_pq");

        // 4. 独立派发回退路径（depth 16x16 vs motion 32x32）
        run_separate_dispatch_fallback(env);

        // 5. 强制 R8 分配失败注入 + 锁存 + 关→开边沿重试
        run_alloc_failure_and_edge_retry(env, false, true, "m5_std");
        run_alloc_failure_and_edge_retry(env, true, true, "m5_pq");
        run_alloc_failure_and_edge_retry(env, false, false, "m5_sep");

        // 6. 默认长期关闭
        run_cold_off_long_run(env);

        // 7. 设备重建（使用全新设备）
        env.teardown();
    }

    {
        TestEnv env2;
        if (!env2.init(false))
            return 2;
        run_cold_off_hot_on(env2, false, "m7_redev_std");
        run_cold_on_hot_off(env2, true, "m7_redev_pq");
        env2.teardown();
    }

    // 8. SEH 守卫保留验证（放最后，避免污染前面用例）
    run_seh_guard_check();

    std::printf("=== NgxReactiveHotToggleTest: %d checks, %d failures ===\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
