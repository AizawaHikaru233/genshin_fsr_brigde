#include "LiveDsvDepthTracker.h"

#include <Windows.h>
#include <d3d11.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace
{

int g_checks = 0;
int g_failures = 0;

void check_impl(bool cond, const char *case_name, const char *expr, int line)
{
    ++g_checks;
    if (!cond)
    {
        ++g_failures;
        std::printf("FAIL [%s] line=%d: %s\n", case_name, line, expr);
    }
}

#define CHECK(case_name, expr) check_impl((expr), (case_name), #expr, __LINE__)

ULONG get_refcount(IUnknown *obj)
{
    if (obj == nullptr)
        return 0;
    obj->AddRef();
    return obj->Release();
}

void release_tex(ID3D11Texture2D *&tex)
{
    if (tex != nullptr)
    {
        tex->Release();
        tex = nullptr;
    }
}

ID3D11Texture2D *create_tex(ID3D11Device *dev,
                            UINT w,
                            UINT h,
                            DXGI_FORMAT fmt,
                            UINT bind_flags,
                            UINT sample_count = 1,
                            UINT mip_levels = 1,
                            UINT array_size = 1)
{
    D3D11_TEXTURE2D_DESC desc {};
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = mip_levels;
    desc.ArraySize = array_size;
    desc.Format = fmt;
    desc.SampleDesc.Count = sample_count;
    desc.SampleDesc.Quality = 0;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = bind_flags;
    ID3D11Texture2D *tex = nullptr;
    const HRESULT hr = dev->CreateTexture2D(&desc, nullptr, &tex);
    if (FAILED(hr))
    {
        std::printf("CreateTexture2D failed hr=0x%08lX w=%u h=%u fmt=%u bind=0x%X msaa=%u mip=%u arr=%u\n",
                    static_cast<unsigned long>(hr), w, h,
                    static_cast<unsigned>(fmt), bind_flags,
                    sample_count, mip_levels, array_size);
        return nullptr;
    }
    return tex;
}

bool create_hw_device(ID3D11Device **out_dev,
                      ID3D11DeviceContext **out_ctx,
                      ID3D11InfoQueue **out_queue)
{
    *out_dev = nullptr;
    *out_ctx = nullptr;
    if (out_queue != nullptr)
        *out_queue = nullptr;

    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    const HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        D3D11_CREATE_DEVICE_DEBUG,
        &fl,
        1,
        D3D11_SDK_VERSION,
        out_dev,
        nullptr,
        out_ctx);
    if (FAILED(hr) || *out_dev == nullptr || *out_ctx == nullptr)
    {
        std::printf("D3D11CreateDevice(HARDWARE|DEBUG) failed hr=0x%08lX\n",
                    static_cast<unsigned long>(hr));
        return false;
    }
    if (out_queue != nullptr)
    {
        (*out_dev)->QueryInterface(__uuidof(ID3D11InfoQueue),
                                   reinterpret_cast<void **>(out_queue));
    }
    return true;
}

void inspect_info_queue(ID3D11InfoQueue *queue,
                        std::uint64_t &out_corrupt,
                        std::uint64_t &out_errors,
                        std::uint64_t &out_warnings)
{
    out_corrupt = 0;
    out_errors = 0;
    out_warnings = 0;
    if (queue == nullptr)
        return;
    const UINT64 count = queue->GetNumStoredMessages();
    for (UINT64 i = 0; i < count; ++i)
    {
        SIZE_T len = 0;
        queue->GetMessage(i, nullptr, &len);
        if (len == 0)
            continue;
        std::string buf(len, '\0');
        auto *msg = reinterpret_cast<D3D11_MESSAGE *>(buf.data());
        if (FAILED(queue->GetMessage(i, msg, &len)))
            continue;
        if (msg->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION)
        {
            ++out_corrupt;
            std::printf("D3D11 CORRUPTION: %s\n", msg->pDescription ? msg->pDescription : "");
        }
        else if (msg->Severity == D3D11_MESSAGE_SEVERITY_ERROR)
        {
            ++out_errors;
            std::printf("D3D11 ERROR: %s\n", msg->pDescription ? msg->pDescription : "");
        }
        else if (msg->Severity == D3D11_MESSAGE_SEVERITY_WARNING)
        {
            ++out_warnings;
            std::printf("D3D11 WARNING: %s\n", msg->pDescription ? msg->pDescription : "");
        }
    }
}

void test_disabled_default_noop(ID3D11Device *dev, ID3D11DeviceContext *ctx)
{
    const char *kName = "disabled_default_noop";
    CHECK(kName, !live_dsv_depth::enabled());

    ID3D11Texture2D *live = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                       D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL);
    ID3D11Texture2D *frozen = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                         D3D11_BIND_SHADER_RESOURCE);
    CHECK(kName, live != nullptr && frozen != nullptr);
    const ULONG base_live = get_refcount(live);
    const ULONG base_frozen = get_refcount(frozen);

    live_dsv_depth::on_copy_resource(ctx, frozen, live);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 0);
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    CHECK(kName, live_dsv_depth::resolve_live_depth(ctx, frozen, 512, 512, &fmt) == nullptr);
    CHECK(kName, get_refcount(live) == base_live);
    CHECK(kName, get_refcount(frozen) == base_frozen);

    live_dsv_depth::set_enabled(true);
    live_dsv_depth::on_copy_resource(ctx, frozen, live);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 1);

    // 关闭开关应立即清空已有映射并归还引用。
    live_dsv_depth::set_enabled(false);
    CHECK(kName, !live_dsv_depth::enabled());
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 0);
    CHECK(kName, live_dsv_depth::resolve_live_depth(ctx, frozen, 512, 512, &fmt) == nullptr);
    CHECK(kName, get_refcount(live) == base_live);
    CHECK(kName, get_refcount(frozen) == base_frozen);

    release_tex(frozen);
    release_tex(live);
}

void test_happy_path_and_refcount_exact(ID3D11Device *dev, ID3D11DeviceContext *ctx)
{
    const char *kName = "happy_path_and_refcount_exact";
    live_dsv_depth::reset_for_test();
    live_dsv_depth::set_enabled(true);

    ID3D11Texture2D *live = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                       D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL);
    ID3D11Texture2D *frozen = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                         D3D11_BIND_SHADER_RESOURCE);
    ID3D11Texture2D *other_frozen = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                               D3D11_BIND_SHADER_RESOURCE);
    CHECK(kName, live != nullptr && frozen != nullptr && other_frozen != nullptr);

    const ULONG base_live = get_refcount(live);
    const ULONG base_frozen = get_refcount(frozen);

    live_dsv_depth::on_copy_resource(ctx, frozen, live);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 1);
    CHECK(kName, get_refcount(live) == base_live + 1);
    CHECK(kName, get_refcount(frozen) == base_frozen + 1);

    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D *resolved = live_dsv_depth::resolve_live_depth(ctx, frozen, 512, 512, &fmt);
    CHECK(kName, resolved == live);
    CHECK(kName, fmt == DXGI_FORMAT_R32G8X24_TYPELESS);
    CHECK(kName, get_refcount(live) == base_live + 2);
    release_tex(resolved);
    CHECK(kName, get_refcount(live) == base_live + 1);

    CHECK(kName, live_dsv_depth::resolve_live_depth(ctx, frozen, 256, 256, &fmt) == nullptr);
    CHECK(kName, live_dsv_depth::resolve_live_depth(ctx, other_frozen, 512, 512, &fmt) == nullptr);
    CHECK(kName, get_refcount(live) == base_live + 1);

    live_dsv_depth::on_present_boundary();
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 0);
    CHECK(kName, get_refcount(live) == base_live);
    CHECK(kName, get_refcount(frozen) == base_frozen);

    release_tex(other_frozen);
    release_tex(frozen);
    release_tex(live);
}

void test_bind_flag_guard(ID3D11Device *dev, ID3D11DeviceContext *ctx)
{
    const char *kName = "bind_flag_guard";
    live_dsv_depth::reset_for_test();
    live_dsv_depth::set_enabled(true);

    ID3D11Texture2D *frozen = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                         D3D11_BIND_SHADER_RESOURCE);
    ID3D11Texture2D *no_srv = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                         D3D11_BIND_DEPTH_STENCIL);
    ID3D11Texture2D *no_dsv = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                         D3D11_BIND_SHADER_RESOURCE);
    CHECK(kName, frozen != nullptr && no_srv != nullptr && no_dsv != nullptr);
    const ULONG base_frozen = get_refcount(frozen);
    const ULONG base_no_srv = get_refcount(no_srv);
    const ULONG base_no_dsv = get_refcount(no_dsv);

    live_dsv_depth::on_copy_resource(ctx, frozen, no_srv);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 0);
    CHECK(kName, live_dsv_depth::resolve_live_depth(ctx, frozen, 512, 512, nullptr) == nullptr);

    live_dsv_depth::on_copy_resource(ctx, frozen, no_dsv);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 0);
    CHECK(kName, live_dsv_depth::resolve_live_depth(ctx, frozen, 512, 512, nullptr) == nullptr);

    CHECK(kName, get_refcount(frozen) == base_frozen);
    CHECK(kName, get_refcount(no_srv) == base_no_srv);
    CHECK(kName, get_refcount(no_dsv) == base_no_dsv);

    release_tex(no_dsv);
    release_tex(no_srv);
    release_tex(frozen);
}

void test_format_size_msaa_self_deferred_filters(ID3D11Device *dev, ID3D11DeviceContext *ctx)
{
    const char *kName = "format_size_msaa_self_deferred_filters";
    live_dsv_depth::reset_for_test();
    live_dsv_depth::set_enabled(true);

    // 正向：R24G8_TYPELESS。
    ID3D11Texture2D *d24_live = create_tex(dev, 512, 512, DXGI_FORMAT_R24G8_TYPELESS,
                                           D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL);
    ID3D11Texture2D *d24_frozen = create_tex(dev, 512, 512, DXGI_FORMAT_R24G8_TYPELESS,
                                             D3D11_BIND_SHADER_RESOURCE);
    CHECK(kName, d24_live != nullptr && d24_frozen != nullptr);
    const ULONG base_d24_live = get_refcount(d24_live);
    const ULONG base_d24_frozen = get_refcount(d24_frozen);
    live_dsv_depth::on_copy_resource(ctx, d24_frozen, d24_live);
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D *r24 = live_dsv_depth::resolve_live_depth(ctx, d24_frozen, 512, 512, &fmt);
    CHECK(kName, r24 == d24_live && fmt == DXGI_FORMAT_R24G8_TYPELESS);
    release_tex(r24);
    live_dsv_depth::on_present_boundary();
    CHECK(kName, get_refcount(d24_live) == base_d24_live);
    CHECK(kName, get_refcount(d24_frozen) == base_d24_frozen);

    // RGBA8 拒收。
    ID3D11Texture2D *rgba_src = create_tex(dev, 512, 512, DXGI_FORMAT_R8G8B8A8_UNORM,
                                           D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    ID3D11Texture2D *rgba_dst = create_tex(dev, 512, 512, DXGI_FORMAT_R8G8B8A8_UNORM,
                                           D3D11_BIND_SHADER_RESOURCE);
    CHECK(kName, rgba_src != nullptr && rgba_dst != nullptr);
    live_dsv_depth::on_copy_resource(ctx, rgba_dst, rgba_src);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 0);

    // 跨族（R32G8X24 -> R24G8）拒收。
    ID3D11Texture2D *d32_live = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                           D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL);
    ID3D11Texture2D *d32_frozen = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                             D3D11_BIND_SHADER_RESOURCE);
    CHECK(kName, d32_live != nullptr && d32_frozen != nullptr);
    live_dsv_depth::on_copy_resource(ctx, d24_frozen, d32_live);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 0);

    // <256px 拒收。
    ID3D11Texture2D *small_live = create_tex(dev, 128, 128, DXGI_FORMAT_R32G8X24_TYPELESS,
                                             D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL);
    ID3D11Texture2D *small_frozen = create_tex(dev, 128, 128, DXGI_FORMAT_R32G8X24_TYPELESS,
                                               D3D11_BIND_SHADER_RESOURCE);
    CHECK(kName, small_live != nullptr && small_frozen != nullptr);
    live_dsv_depth::on_copy_resource(ctx, small_frozen, small_live);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 0);

    // 尺寸不符拒收。
    ID3D11Texture2D *mismatch_dst = create_tex(dev, 256, 256, DXGI_FORMAT_R32G8X24_TYPELESS,
                                               D3D11_BIND_SHADER_RESOURCE);
    CHECK(kName, mismatch_dst != nullptr);
    live_dsv_depth::on_copy_resource(ctx, mismatch_dst, d32_live);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 0);

    // MSAA 拒收。
    ID3D11Texture2D *msaa_live = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                            D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL, 4);
    ID3D11Texture2D *msaa_frozen = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                              D3D11_BIND_SHADER_RESOURCE, 4);
    CHECK(kName, msaa_live != nullptr && msaa_frozen != nullptr);
    live_dsv_depth::on_copy_resource(ctx, msaa_frozen, msaa_live);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 0);

    // MipLevels > 1 拒收。
    ID3D11Texture2D *mip_live = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                           D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL, 1, 2);
    ID3D11Texture2D *mip_frozen = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                             D3D11_BIND_SHADER_RESOURCE, 1, 2);
    CHECK(kName, mip_live != nullptr && mip_frozen != nullptr);
    live_dsv_depth::on_copy_resource(ctx, mip_frozen, mip_live);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 0);

    // ArraySize > 1 拒收。
    ID3D11Texture2D *arr_live = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                           D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL, 1, 1, 2);
    ID3D11Texture2D *arr_frozen = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                             D3D11_BIND_SHADER_RESOURCE, 1, 1, 2);
    CHECK(kName, arr_live != nullptr && arr_frozen != nullptr);
    live_dsv_depth::on_copy_resource(ctx, arr_frozen, arr_live);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 0);

    // 自拷贝拒收。
    live_dsv_depth::on_copy_resource(ctx, d32_live, d32_live);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 0);

    // Deferred context 拒收。
    ID3D11DeviceContext *def_ctx = nullptr;
    const HRESULT dhr = dev->CreateDeferredContext(0, &def_ctx);
    CHECK(kName, SUCCEEDED(dhr) && def_ctx != nullptr);
    if (def_ctx != nullptr)
    {
        live_dsv_depth::on_copy_resource(def_ctx, d32_frozen, d32_live);
        CHECK(kName, live_dsv_depth::entry_count_for_test() == 0);
        def_ctx->Release();
    }

    release_tex(arr_frozen);
    release_tex(arr_live);
    release_tex(mip_frozen);
    release_tex(mip_live);
    release_tex(msaa_frozen);
    release_tex(msaa_live);
    release_tex(mismatch_dst);
    release_tex(small_frozen);
    release_tex(small_live);
    release_tex(d32_frozen);
    release_tex(d32_live);
    release_tex(rgba_dst);
    release_tex(rgba_src);
    release_tex(d24_frozen);
    release_tex(d24_live);
}

void test_present_epoch_clears_stale(ID3D11Device *dev, ID3D11DeviceContext *ctx)
{
    const char *kName = "present_epoch_clears_stale";
    live_dsv_depth::reset_for_test();
    live_dsv_depth::set_enabled(true);

    ID3D11Texture2D *live1 = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                        D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL);
    ID3D11Texture2D *live2 = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                        D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL);
    ID3D11Texture2D *frozen = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                         D3D11_BIND_SHADER_RESOURCE);
    CHECK(kName, live1 != nullptr && live2 != nullptr && frozen != nullptr);
    const ULONG base_live1 = get_refcount(live1);
    const ULONG base_frozen = get_refcount(frozen);

    live_dsv_depth::on_copy_resource(ctx, frozen, live1);
    ID3D11Texture2D *r1 = live_dsv_depth::resolve_live_depth(ctx, frozen, 512, 512, nullptr);
    CHECK(kName, r1 == live1);
    release_tex(r1);

    live_dsv_depth::on_present_boundary();
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 0);
    CHECK(kName, live_dsv_depth::resolve_live_depth(ctx, frozen, 512, 512, nullptr) == nullptr);
    CHECK(kName, get_refcount(live1) == base_live1);
    CHECK(kName, get_refcount(frozen) == base_frozen);

    live_dsv_depth::on_copy_resource(ctx, frozen, live2);
    ID3D11Texture2D *r2 = live_dsv_depth::resolve_live_depth(ctx, frozen, 512, 512, nullptr);
    CHECK(kName, r2 == live2);
    release_tex(r2);
    live_dsv_depth::on_present_boundary();

    release_tex(frozen);
    release_tex(live2);
    release_tex(live1);
}

void test_same_dst_overwrite_and_cap4_eviction(ID3D11Device *dev, ID3D11DeviceContext *ctx)
{
    const char *kName = "same_dst_overwrite_and_cap4_eviction";
    live_dsv_depth::reset_for_test();
    live_dsv_depth::set_enabled(true);

    ID3D11Texture2D *lives[6] {};
    ID3D11Texture2D *frozens[6] {};
    ULONG base_lives[6] {};
    ULONG base_frozens[6] {};
    for (int i = 0; i < 6; ++i)
    {
        lives[i] = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                              D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL);
        frozens[i] = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                D3D11_BIND_SHADER_RESOURCE);
        CHECK(kName, lives[i] != nullptr && frozens[i] != nullptr);
        base_lives[i] = get_refcount(lives[i]);
        base_frozens[i] = get_refcount(frozens[i]);
    }

    // 同 dst 覆盖。
    live_dsv_depth::on_copy_resource(ctx, frozens[0], lives[0]);
    live_dsv_depth::on_copy_resource(ctx, frozens[0], lives[1]);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 1);
    CHECK(kName, get_refcount(lives[0]) == base_lives[0]);
    ID3D11Texture2D *r_ov = live_dsv_depth::resolve_live_depth(ctx, frozens[0], 512, 512, nullptr);
    CHECK(kName, r_ov == lives[1]);
    release_tex(r_ov);
    live_dsv_depth::on_present_boundary();
    CHECK(kName, get_refcount(lives[1]) == base_lives[1]);
    CHECK(kName, get_refcount(frozens[0]) == base_frozens[0]);

    // 容量满 4 淘汰最旧项。
    for (int i = 1; i <= 4; ++i)
        live_dsv_depth::on_copy_resource(ctx, frozens[i], lives[i]);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 4);

    live_dsv_depth::on_copy_resource(ctx, frozens[5], lives[5]);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 4);
    CHECK(kName, live_dsv_depth::resolve_live_depth(ctx, frozens[1], 512, 512, nullptr) == nullptr);
    CHECK(kName, get_refcount(lives[1]) == base_lives[1]);
    CHECK(kName, get_refcount(frozens[1]) == base_frozens[1]);

    for (int i = 2; i <= 5; ++i)
    {
        ID3D11Texture2D *ri = live_dsv_depth::resolve_live_depth(ctx, frozens[i], 512, 512, nullptr);
        CHECK(kName, ri == lives[i]);
        release_tex(ri);
    }

    live_dsv_depth::on_present_boundary();
    for (int i = 0; i < 6; ++i)
    {
        CHECK(kName, get_refcount(lives[i]) == base_lives[i]);
        CHECK(kName, get_refcount(frozens[i]) == base_frozens[i]);
        release_tex(frozens[i]);
        release_tex(lives[i]);
    }
}

void test_overwrite_invalidation(ID3D11Device *dev, ID3D11DeviceContext *ctx)
{
    const char *kName = "overwrite_invalidation";
    live_dsv_depth::reset_for_test();
    live_dsv_depth::set_enabled(true);

    ID3D11Texture2D *live = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                       D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL);
    ID3D11Texture2D *other_live = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                             D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL);
    ID3D11Texture2D *non_srv = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                          D3D11_BIND_DEPTH_STENCIL);
    ID3D11Texture2D *frozen = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                         D3D11_BIND_SHADER_RESOURCE);
    CHECK(kName, live != nullptr && other_live != nullptr && non_srv != nullptr && frozen != nullptr);
    const ULONG base_live = get_refcount(live);
    const ULONG base_other = get_refcount(other_live);
    const ULONG base_frozen = get_refcount(frozen);

    // 场景 A：CopyResource(frozen <- non_srv_src) 必须剔除旧映射且不注册新映射。
    live_dsv_depth::on_copy_resource(ctx, frozen, live);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 1);
    live_dsv_depth::on_copy_resource(ctx, frozen, non_srv);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 0);
    CHECK(kName, live_dsv_depth::resolve_live_depth(ctx, frozen, 512, 512, nullptr) == nullptr);
    CHECK(kName, get_refcount(live) == base_live);
    CHECK(kName, get_refcount(frozen) == base_frozen);

    // 场景 B：CopyResource(live <- other_live) 覆写源 live 必须剔除 (frozen <- live)。
    live_dsv_depth::on_copy_resource(ctx, frozen, live);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 1);
    live_dsv_depth::on_copy_resource(ctx, live, other_live);
    CHECK(kName, live_dsv_depth::resolve_live_depth(ctx, frozen, 512, 512, nullptr) == nullptr);
    CHECK(kName, get_refcount(frozen) == base_frozen);
    live_dsv_depth::on_present_boundary();
    CHECK(kName, get_refcount(live) == base_live);
    CHECK(kName, get_refcount(other_live) == base_other);

    // 场景 C：CopyResource(live <- non_srv) 同样剔除 (frozen <- live) 并归还引用。
    live_dsv_depth::on_copy_resource(ctx, frozen, live);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 1);
    live_dsv_depth::on_copy_resource(ctx, live, non_srv);
    CHECK(kName, live_dsv_depth::entry_count_for_test() == 0);
    CHECK(kName, live_dsv_depth::resolve_live_depth(ctx, frozen, 512, 512, nullptr) == nullptr);
    CHECK(kName, get_refcount(live) == base_live);
    CHECK(kName, get_refcount(frozen) == base_frozen);

    release_tex(frozen);
    release_tex(non_srv);
    release_tex(other_live);
    release_tex(live);
}

void test_clear_dsv_invalidation(ID3D11Device *dev, ID3D11DeviceContext *ctx)
{
    const char *kName = "clear_dsv_invalidation";
    live_dsv_depth::reset_for_test();
    live_dsv_depth::set_enabled(true);

    ID3D11Texture2D *live = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                       D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL);
    ID3D11Texture2D *frozen = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                         D3D11_BIND_SHADER_RESOURCE);
    CHECK(kName, live != nullptr && frozen != nullptr);

    D3D11_DEPTH_STENCIL_VIEW_DESC dsv_desc {};
    dsv_desc.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    dsv_desc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    ID3D11DepthStencilView *dsv = nullptr;
    const HRESULT hr = dev->CreateDepthStencilView(live, &dsv_desc, &dsv);
    CHECK(kName, SUCCEEDED(hr) && dsv != nullptr);
    if (dsv != nullptr)
    {
        const ULONG base_live = get_refcount(live);
        const ULONG base_frozen = get_refcount(frozen);
        const ULONG base_dsv = get_refcount(dsv);

        live_dsv_depth::on_copy_resource(ctx, frozen, live);
        CHECK(kName, live_dsv_depth::entry_count_for_test() == 1);

        // STENCIL-only 清空必须保留映射。
        live_dsv_depth::on_clear_dsv(dsv, D3D11_CLEAR_STENCIL);
        CHECK(kName, live_dsv_depth::entry_count_for_test() == 1);
        ID3D11Texture2D *r_keep = live_dsv_depth::resolve_live_depth(ctx, frozen, 512, 512, nullptr);
        CHECK(kName, r_keep == live);
        release_tex(r_keep);

        // DEPTH 清空必须剔除映射并归还引用。
        live_dsv_depth::on_clear_dsv(dsv, D3D11_CLEAR_DEPTH);
        CHECK(kName, live_dsv_depth::entry_count_for_test() == 0);
        CHECK(kName, live_dsv_depth::resolve_live_depth(ctx, frozen, 512, 512, nullptr) == nullptr);
        CHECK(kName, get_refcount(live) == base_live);
        CHECK(kName, get_refcount(frozen) == base_frozen);
        CHECK(kName, get_refcount(dsv) == base_dsv);

        // DEPTH|STENCIL 复合清空同样必须剔除。
        live_dsv_depth::on_copy_resource(ctx, frozen, live);
        CHECK(kName, live_dsv_depth::entry_count_for_test() == 1);
        live_dsv_depth::on_clear_dsv(dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL);
        CHECK(kName, live_dsv_depth::entry_count_for_test() == 0);
        CHECK(kName, live_dsv_depth::resolve_live_depth(ctx, frozen, 512, 512, nullptr) == nullptr);
        CHECK(kName, get_refcount(live) == base_live);
        CHECK(kName, get_refcount(frozen) == base_frozen);
        CHECK(kName, get_refcount(dsv) == base_dsv);

        dsv->Release();
    }

    release_tex(frozen);
    release_tex(live);
}

int run_detach_child()
{
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    if (!create_hw_device(&dev, &ctx, nullptr))
        return 2;

    ID3D11Texture2D *live = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                       D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL);
    ID3D11Texture2D *frozen = create_tex(dev, 512, 512, DXGI_FORMAT_R32G8X24_TYPELESS,
                                         D3D11_BIND_SHADER_RESOURCE);
    if (live == nullptr || frozen == nullptr)
        return 3;

    live_dsv_depth::set_enabled(true);
    live_dsv_depth::on_copy_resource(ctx, frozen, live);
    if (live_dsv_depth::entry_count_for_test() != 1)
        return 4;

    // 模拟 DLL_PROCESS_DETACH：带活跃条目退出，不得卡锁或崩溃。
    live_dsv_depth::detach_on_process_exit();
    if (live_dsv_depth::enabled())
        return 5;
    live_dsv_depth::on_copy_resource(ctx, frozen, live);
    live_dsv_depth::on_present_boundary();
    if (live_dsv_depth::resolve_live_depth(ctx, frozen, 512, 512, nullptr) != nullptr)
        return 6;
    return 0;
}

void test_detach_subprocess_exit_zero()
{
    const char *kName = "detach_subprocess_exit_zero";
    wchar_t exe_path[MAX_PATH] {};
    const DWORD len = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    CHECK(kName, len > 0 && len < MAX_PATH);
    if (len == 0 || len >= MAX_PATH)
        return;

    std::wstring cmd = L"\"";
    cmd += exe_path;
    cmd += L"\" --detach-child";

    STARTUPINFOW si {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi {};
    const BOOL ok = CreateProcessW(exe_path, cmd.data(), nullptr, nullptr, FALSE,
                                   0, nullptr, nullptr, &si, &pi);
    CHECK(kName, ok != FALSE);
    if (!ok)
        return;

    const DWORD wait_rc = WaitForSingleObject(pi.hProcess, 15000);
    DWORD exit_code = 999;
    if (wait_rc == WAIT_OBJECT_0)
        GetExitCodeProcess(pi.hProcess, &exit_code);
    else
        TerminateProcess(pi.hProcess, 998);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CHECK(kName, wait_rc == WAIT_OBJECT_0 && exit_code == 0);
}

} // namespace

int main(int argc, char **argv)
{
    if (argc >= 2 && std::strcmp(argv[1], "--detach-child") == 0)
        return run_detach_child();

    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    ID3D11InfoQueue *queue = nullptr;
    if (!create_hw_device(&dev, &ctx, &queue))
        return 1;
    CHECK("device_init", queue != nullptr);

    test_disabled_default_noop(dev, ctx);
    test_happy_path_and_refcount_exact(dev, ctx);
    test_bind_flag_guard(dev, ctx);
    test_format_size_msaa_self_deferred_filters(dev, ctx);
    test_present_epoch_clears_stale(dev, ctx);
    test_same_dst_overwrite_and_cap4_eviction(dev, ctx);
    test_overwrite_invalidation(dev, ctx);
    test_clear_dsv_invalidation(dev, ctx);
    test_detach_subprocess_exit_zero();

    std::uint64_t corrupt = 0;
    std::uint64_t errors = 0;
    std::uint64_t warnings = 0;
    inspect_info_queue(queue, corrupt, errors, warnings);
    CHECK("d3d11_debug_layer", corrupt == 0 && errors == 0 && warnings == 0);

    if (queue != nullptr)
        queue->Release();
    ctx->Release();
    dev->Release();

    std::printf("debug_layer=1 corrupt=%llu errors=%llu warnings=%llu\n",
                static_cast<unsigned long long>(corrupt),
                static_cast<unsigned long long>(errors),
                static_cast<unsigned long long>(warnings));
    std::printf("=== %d checks, %d failures ===\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
