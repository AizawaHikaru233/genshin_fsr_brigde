#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <dxgi.h>
#include <cstdio>
#include <cstring>

#include "AmdAntiLag2.h"

namespace amd_antilag2
{
    namespace
    {
        // AMD Anti-Lag 2 DX12 IAmdExtAntiLagApi IID（与 ffx_antilag2_dx12.h 一致）
        // {44085fbe-e839-40c5-bf38-0ebc5ab4d0a6}
        static const GUID k_iid_amd_ext_antilag_api =
        {
            0x44085fbe, 0xe839, 0x40c5,
            { 0xbf, 0x38, 0x0e, 0xbc, 0x5a, 0xb4, 0xd0, 0xa6 }
        };

        // FFX FrameInterpolationSwapchainDX12 私有数据 IID_IFfxAntiLag2Data
        // {5083ae5b-8070-4fca-8ee5-3582dd367d13}
        static const GUID k_iid_ffx_antilag2_data =
        {
            0x5083ae5b, 0x8070, 0x4fca,
            { 0x8e, 0xe5, 0x35, 0x82, 0xdd, 0x36, 0x7d, 0x13 }
        };

        static constexpr const char *k_dx11_control_str = "delag_next_osd_supported_in_dxxp = 1";
        static constexpr unsigned int k_dx11_control_str_len =
            static_cast<unsigned int>(sizeof("delag_next_osd_supported_in_dxxp = 1") - 1);

        // 2026-12-25（Feat #1）：全局 DX11 回退状态（纯 D3D11 无 D3D12 代理路径时使用）。
        // 仅在 dx12_init 成功（FFX 交换链已接管 Anti-Lag 2）时置为 yielded，避免与 DX12 双挂。
        std::atomic<bool> g_dx11_yielded_to_dx12 { false };
        Dx11Context g_dx11_ctx {};
        std::atomic<bool> g_dx11_latched_failed { false };
        FailureLatch g_dx11_latch {};
        bool g_dx11_logged = false;

        // ---- 纯 C SEH 包装（本地变量全 POD，无 C++ 展开对象，遵守 AGENTS.md §二.3）----
        typedef HRESULT(__cdecl *PfnAmdExtD3DCreateInterface)(IUnknown *pOuter, REFIID riid, void **ppvObject);

        HRESULT seh_amdext_create_d3d12(void *fn_ptr, void *device, const GUID *riid,
                                        void **out_api, bool *out_seh) noexcept
        {
            HRESULT hr = E_FAIL;
            *out_api = nullptr;
            *out_seh = false;
            if (fn_ptr == nullptr || device == nullptr || riid == nullptr || out_api == nullptr)
                return E_INVALIDARG;
            PfnAmdExtD3DCreateInterface fn = reinterpret_cast<PfnAmdExtD3DCreateInterface>(fn_ptr);
            __try
            {
                hr = fn(reinterpret_cast<IUnknown *>(device), *riid, out_api);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                *out_seh = true;
                *out_api = nullptr;
                hr = E_FAIL;
            }
            return hr;
        }

        // COM IAmdExtAntiLagApi: vtable 0=QueryInterface, 1=AddRef, 2=Release, 3=UpdateAntiLagState
        HRESULT seh_antilag_dx12_update(void *api, void *data, bool *out_seh) noexcept
        {
            HRESULT hr = E_FAIL;
            *out_seh = false;
            if (api == nullptr)
                return E_NOINTERFACE;
            __try
            {
                typedef HRESULT(__stdcall *UpdateFn)(void *self, void *pData);
                void **vtbl = *reinterpret_cast<void ***>(api);
                if (vtbl == nullptr || vtbl[3] == nullptr)
                {
                    return E_NOINTERFACE;
                }
                UpdateFn fn = reinterpret_cast<UpdateFn>(vtbl[3]);
                hr = fn(api, data);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                *out_seh = true;
                hr = E_FAIL;
            }
            return hr;
        }

        ULONG seh_antilag_dx12_release(void *api, bool *out_seh) noexcept
        {
            ULONG refs = 0;
            *out_seh = false;
            if (api == nullptr)
                return 0;
            __try
            {
                typedef ULONG(__stdcall *ReleaseFn)(void *self);
                void **vtbl = *reinterpret_cast<void ***>(api);
                if (vtbl != nullptr && vtbl[2] != nullptr)
                {
                    ReleaseFn fn = reinterpret_cast<ReleaseFn>(vtbl[2]);
                    refs = fn(api);
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                *out_seh = true;
                refs = 0;
            }
            return refs;
        }

        // ---- DX11 扩展纯 C 入口 ----
        typedef unsigned int(__cdecl *PfnAmdDxExtCreate11)(void *pDevice, void **ppAntiLagApi);

        unsigned int seh_amdext_create_dx11(void *fn_ptr, void **ctx_api_ptr, bool *out_seh) noexcept
        {
            unsigned int ret = 0;
            *out_seh = false;
            if (fn_ptr == nullptr || ctx_api_ptr == nullptr)
                return 0;
            PfnAmdDxExtCreate11 fn = reinterpret_cast<PfnAmdDxExtCreate11>(fn_ptr);
            __try
            {
                // 与 ffx_antilag2_dx11.h 官方实现一致：调用前写入请求标识魔数。
                *reinterpret_cast<volatile std::uint64_t *>(ctx_api_ptr) = 0xbf380ebc5ab4d0a6ULL;
                HRESULT hr = fn(nullptr, ctx_api_ptr);
                ret = static_cast<unsigned int>(hr);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                *out_seh = true;
                *ctx_api_ptr = nullptr;
                ret = static_cast<unsigned int>(E_FAIL);
            }
            return ret;
        }

        // DX11 IAmdDxExtAntiLagApi: vtable 0=AddRef, 1=Release, 2=UpdateAntiLagStateDx11
        unsigned int seh_antilag_dx11_update(void *api, ApiDataV1 *data, bool *out_seh) noexcept
        {
            unsigned int hr = static_cast<unsigned int>(E_FAIL);
            *out_seh = false;
            if (api == nullptr)
                return static_cast<unsigned int>(E_NOINTERFACE);
            __try
            {
                typedef unsigned int(__stdcall *UpdateDx11Fn)(void *self, ApiDataV1 *pData);
                void **vtbl = *reinterpret_cast<void ***>(api);
                if (vtbl != nullptr && vtbl[2] != nullptr)
                {
                    UpdateDx11Fn fn = reinterpret_cast<UpdateDx11Fn>(vtbl[2]);
                    hr = fn(api, data);
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                *out_seh = true;
                hr = static_cast<unsigned int>(E_FAIL);
            }
            return hr;
        }

        unsigned int seh_antilag_dx11_release(void *api, bool *out_seh) noexcept
        {
            unsigned int refs = 0;
            *out_seh = false;
            if (api == nullptr)
                return 0;
            __try
            {
                typedef unsigned int(__stdcall *ReleaseDx11Fn)(void *self);
                void **vtbl = *reinterpret_cast<void ***>(api);
                if (vtbl != nullptr && vtbl[1] != nullptr)
                {
                    ReleaseDx11Fn fn = reinterpret_cast<ReleaseDx11Fn>(vtbl[1]);
                    refs = fn(api);
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                *out_seh = true;
                refs = 0;
            }
            return refs;
        }
    }  // namespace

    bool dx12_init(Dx12State &state, void *d12_device, void *real_swapchain,
                   bool bind_ffx_swapchain, std::uint32_t max_fps,
                   const char **out_diag) noexcept
    {
        if (out_diag != nullptr)
            *out_diag = "skipped";
        if (state.ctx.m_pAntiLagAPI != nullptr)
            return true;
        if (d12_device == nullptr)
        {
            if (out_diag != nullptr)
                *out_diag = "no_device";
            return false;
        }

        HMODULE mod = GetModuleHandleA("amdxc64.dll");
        if (mod == nullptr)
        {
            if (out_diag != nullptr)
                *out_diag = "no_amdxc64";
            return false;
        }
        void *fn_ptr = reinterpret_cast<void *>(GetProcAddress(mod, "AmdExtD3DCreateInterface"));
        if (fn_ptr == nullptr)
        {
            if (out_diag != nullptr)
                *out_diag = "no_entry";
            return false;
        }

        void *api = nullptr;
        bool seh_fault = false;
        const HRESULT create_hr = seh_amdext_create_d3d12(
            fn_ptr, d12_device, &k_iid_amd_ext_antilag_api, &api, &seh_fault);
        if (FAILED(create_hr) || api == nullptr || seh_fault)
        {
            if (api != nullptr)
            {
                bool rel_seh = false;
                (void)seh_antilag_dx12_release(api, &rel_seh);
            }
            if (out_diag != nullptr)
                *out_diag = seh_fault ? "seh_fault" : "create_failed";
            return false;
        }

        // 先送 eMode=2（初始化禁用态），立刻送 eMode=1 + max_fps 进入启用态，
        // 并把 ctx.m_enabled/m_maxFPS 提前落位，使运行期跨线程只调用 UpdateAntiLagState(nullptr)，
        // 免除并发读写 Dx12Context 的数据竞争。
        ApiDataV1 init_off {};
        init_off.uiSize = sizeof(init_off);
        init_off.uiVersion = 1u;
        init_off.eMode = 2u;
        init_off.maxFPS = 0u;
        (void)seh_antilag_dx12_update(api, &init_off, &seh_fault);

        ApiDataV1 init_on {};
        init_on.uiSize = sizeof(init_on);
        init_on.uiVersion = 1u;
        init_on.eMode = 1u;
        init_on.maxFPS = max_fps;
        const HRESULT on_hr = seh_antilag_dx12_update(api, &init_on, &seh_fault);
        if (FAILED(on_hr) || seh_fault)
        {
            bool rel_seh = false;
            (void)seh_antilag_dx12_release(api, &rel_seh);
            if (out_diag != nullptr)
                *out_diag = seh_fault ? "seh_fault" : "init_failed";
            return false;
        }

        state.ctx.m_pAntiLagAPI = api;
        state.ctx.m_enabled = true;
        state.ctx.m_maxFPS = max_fps;
        state.active_max_fps = max_fps;
        state.latch.reset();
        state.latched_failed.store(false, std::memory_order_release);

        bool bound = false;
        if (bind_ffx_swapchain && real_swapchain != nullptr)
        {
            // 通过 FFX 交换链私有数据把 DX12 Context 绑定给 MLFI 4.0.2 交换链：
            // FFX presenterThread 在真实帧/插帧 Present 前自动读取并调用 SetFrameGenFrameType。
            FfxSwapChainPrivateData priv {};
            priv.context = &state.ctx;
            priv.enabled = true;
            IDXGISwapChain *sc = reinterpret_cast<IDXGISwapChain *>(real_swapchain);
            if (SUCCEEDED(sc->SetPrivateData(
                    k_iid_ffx_antilag2_data, sizeof(priv), &priv)))
            {
                state.swapchain_bound = true;
                bound = true;
            }
        }

        state.ready.store(true, std::memory_order_release);
        dx11_yield_to_dx12();
        if (out_diag != nullptr)
            *out_diag = bound ? "fg_bind=1" : "fg_bind=0";
        return true;
    }

    void dx12_update(Dx12State &state, bool enabled, std::uint32_t max_fps) noexcept
    {
        (void)enabled;
        (void)max_fps;
        if (!state.ready.load(std::memory_order_acquire) ||
            state.latched_failed.load(std::memory_order_acquire))
            return;
        void *api = state.ctx.m_pAntiLagAPI;
        if (api == nullptr)
            return;

        // 稳态只传 nullptr 插入驱动侧低延迟同步延时（官方推荐，避免每帧重设状态）。
        bool seh_fault = false;
        const HRESULT hr = seh_antilag_dx12_update(api, nullptr, &seh_fault);
        if (seh_fault || FAILED(hr))
        {
            if (state.latch.record_failure())
                state.latched_failed.store(true, std::memory_order_release);
        }
        else
        {
            state.latch.record_success();
        }
    }

    void dx12_mark_end_of_frame(Dx12State &state) noexcept
    {
        if (!state.ready.load(std::memory_order_acquire) ||
            state.latched_failed.load(std::memory_order_acquire))
            return;
        void *api = state.ctx.m_pAntiLagAPI;
        if (api == nullptr)
            return;

        // 提交游戏主渲染后调用 MarkEndOfFrameRendering（signalEndOfFrameIdx=1）。
        ApiDataV2 data {};
        data.uiSize = sizeof(data);
        data.uiVersion = 2u;
        data.flags.signalEndOfFrameIdx = 1u;
        data.iiFrameIdx = 0;
        bool seh_fault = false;
        (void)seh_antilag_dx12_update(api, &data, &seh_fault);
    }

    void dx12_deinit(Dx12State &state, void *real_swapchain) noexcept
    {
        state.ready.store(false, std::memory_order_release);
        if (state.swapchain_bound && real_swapchain != nullptr)
        {
            IDXGISwapChain *sc = reinterpret_cast<IDXGISwapChain *>(real_swapchain);
            (void)sc->SetPrivateData(k_iid_ffx_antilag2_data, 0u, nullptr);
            state.swapchain_bound = false;
        }
        void *api = state.ctx.m_pAntiLagAPI;
        state.ctx.m_pAntiLagAPI = nullptr;
        state.ctx.m_enabled = false;
        state.ctx.m_maxFPS = 0u;
        state.active_max_fps = 0u;
        state.latch.reset();
        if (api != nullptr)
        {
            bool seh_fault = false;
            (void)seh_antilag_dx12_release(api, &seh_fault);
        }
    }

    void dx12_detach_on_exit(Dx12State &state) noexcept
    {
        // loader-lock 安全：零 COM Release、零锁、仅清标志与指针。
        state.ready.store(false, std::memory_order_release);
        state.swapchain_bound = false;
        state.ctx.m_pAntiLagAPI = nullptr;
        state.ctx.m_enabled = false;
        state.ctx.m_maxFPS = 0u;
    }

    void dx11_yield_to_dx12() noexcept
    {
        g_dx11_yielded_to_dx12.store(true, std::memory_order_release);
    }

    bool dx11_is_yielded() noexcept
    {
        return g_dx11_yielded_to_dx12.load(std::memory_order_acquire);
    }

    void dx11_on_present_post(bool enabled, std::uint32_t max_fps,
                              std::int32_t present_hr, Dx11LogFn log_fn) noexcept
    {
        if (!enabled || present_hr < 0)
            return;
        if (g_dx11_yielded_to_dx12.load(std::memory_order_acquire) ||
            g_dx11_latched_failed.load(std::memory_order_acquire))
            return;

        if (g_dx11_ctx.m_pAntiLagAPI == nullptr)
        {
            HMODULE mod = GetModuleHandleA("amdxx64.dll");
            const char *reason = nullptr;
            if (mod == nullptr)
            {
                reason = "no_amdxx64";
            }
            else
            {
                void *fn_ptr = reinterpret_cast<void *>(GetProcAddress(mod, "AmdDxExtCreate11"));
                if (fn_ptr == nullptr)
                {
                    reason = "no_entry";
                }
                else
                {
                    bool seh_fault = false;
                    void *api = nullptr;
                    const unsigned int hr = seh_amdext_create_dx11(fn_ptr, &api, &seh_fault);
                    if (static_cast<HRESULT>(hr) != S_OK || api == nullptr || seh_fault)
                    {
                        if (api != nullptr)
                        {
                            bool rel_seh = false;
                            (void)seh_antilag_dx11_release(api, &rel_seh);
                        }
                        reason = seh_fault ? "seh_fault" : "create_failed";
                    }
                    else
                    {
                        ApiDataV1 off_data {};
                        off_data.uiSize = sizeof(off_data);
                        off_data.uiVersion = 1u;
                        off_data.eMode = 2u;
                        off_data.maxFPS = 0u;
                        (void)seh_antilag_dx11_update(api, &off_data, &seh_fault);

                        ApiDataV1 on_data {};
                        on_data.uiSize = sizeof(on_data);
                        on_data.uiVersion = 1u;
                        on_data.eMode = 1u;
                        on_data.sControlStr = k_dx11_control_str;
                        on_data.uiControlStrLength = k_dx11_control_str_len;
                        on_data.maxFPS = max_fps;
                        const unsigned int on_hr = seh_antilag_dx11_update(api, &on_data, &seh_fault);
                        if (static_cast<HRESULT>(on_hr) != S_OK || seh_fault)
                        {
                            bool rel_seh = false;
                            (void)seh_antilag_dx11_release(api, &rel_seh);
                            reason = seh_fault ? "seh_fault" : "init_failed";
                        }
                        else
                        {
                            g_dx11_ctx.m_pAntiLagAPI = api;
                            g_dx11_ctx.m_enabled = true;
                            g_dx11_ctx.m_maxFPS = max_fps;
                            g_dx11_latch.reset();
                            g_dx11_latched_failed.store(false, std::memory_order_release);
                            if (!g_dx11_logged && log_fn != nullptr)
                            {
                                g_dx11_logged = true;
                                log_fn("amd_antilag2 active=1 api=dx11 max_fps=0");
                            }
                        }
                    }
                }
            }
            if (reason != nullptr)
            {
                g_dx11_latched_failed.store(true, std::memory_order_release);
                if (!g_dx11_logged && log_fn != nullptr)
                {
                    g_dx11_logged = true;
                    char buf[128] {};
                    std::snprintf(buf, sizeof(buf), "amd_antilag2 active=0 api=dx11 reason=%s", reason);
                    log_fn(buf);
                }
                return;
            }
        }

        if (g_dx11_ctx.m_pAntiLagAPI == nullptr)
            return;
        bool seh_fault = false;
        const unsigned int hr = seh_antilag_dx11_update(g_dx11_ctx.m_pAntiLagAPI, nullptr, &seh_fault);
        if (seh_fault || (static_cast<HRESULT>(hr) != S_OK && static_cast<HRESULT>(hr) != S_FALSE))
        {
            if (g_dx11_latch.record_failure())
                g_dx11_latched_failed.store(true, std::memory_order_release);
        }
        else
        {
            g_dx11_latch.record_success();
        }
    }

    void dx11_shutdown() noexcept
    {
        if (g_dx11_ctx.m_pAntiLagAPI != nullptr)
        {
            bool seh_fault = false;
            (void)seh_antilag_dx11_release(g_dx11_ctx.m_pAntiLagAPI, &seh_fault);
            g_dx11_ctx.m_pAntiLagAPI = nullptr;
        }
        g_dx11_ctx.m_enabled = false;
        g_dx11_ctx.m_maxFPS = 0u;
        g_dx11_latch.reset();
    }

    void dx11_detach_on_exit() noexcept
    {
        // loader-lock 安全：零 Release，仅清指针/标志。
        g_dx11_ctx.m_pAntiLagAPI = nullptr;
        g_dx11_ctx.m_enabled = false;
        g_dx11_ctx.m_maxFPS = 0u;
    }

}  // namespace amd_antilag2
