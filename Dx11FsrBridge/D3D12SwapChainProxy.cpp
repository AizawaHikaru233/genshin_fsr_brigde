/*
Copyright (c) FufuLauncher Dev Team. All rights reserved.
Licensed under the AGPL-3.0 License.
*/
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include "D3D12SwapChainProxy.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <vector>

namespace d3d12_proxy
{
    namespace
    {
        using Microsoft::WRL::ComPtr;

        DXGI_FORMAT sanitize_swapchain_format(DXGI_FORMAT fmt)
        {
            switch (fmt)
            {
                case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
                    return DXGI_FORMAT_R8G8B8A8_UNORM;
                case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
                    return DXGI_FORMAT_B8G8R8A8_UNORM;
                default:
                    return fmt;
            }
        }

        DXGI_FORMAT game_format_from_real(DXGI_FORMAT real_fmt, DXGI_FORMAT hint)
        {
            if (hint != DXGI_FORMAT_UNKNOWN)
                return hint;
            if (real_fmt == DXGI_FORMAT_R8G8B8A8_UNORM)
                return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            if (real_fmt == DXGI_FORMAT_B8G8R8A8_UNORM)
                return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
            return real_fmt;
        }

        bool is_srgb_format(DXGI_FORMAT fmt)
        {
            return fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                   fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        }

        struct CmdSlot
        {
            ComPtr<ID3D12CommandAllocator> allocator;
            ComPtr<ID3D12GraphicsCommandList> list;
            HANDLE event = nullptr;
            UINT64 fence_value = 0;
        };

        struct SharedFrameSlot
        {
            ComPtr<ID3D11Texture2D> d11;
            ComPtr<ID3D12Resource> d12;
            std::atomic<UINT64> last_v2 { 0 };
        };

        struct PresentJob
        {
            UINT ring_index = 0;
            UINT64 v1 = 0;
            UINT sync_interval = 0;
            UINT flags = 0;
            bool use_present1 = false;
            bool has_params = false;
            bool has_scroll_rect = false;
            bool has_scroll_offset = false;
            RECT scroll_rect {};
            POINT scroll_offset {};
            std::vector<RECT> dirty_rects;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
            bool prof_sample = false;
#endif
        };

        class SwapChainProxy final : public IDXGISwapChain4
        {
        public:
            SwapChainProxy() = default;
            ~SwapChainProxy() { destroy_locked(); }

            HRESULT init(
                IDXGIFactory2 *factory,
                OrigCreateSwapChainForHwndFn orig_create_fn,
                ID3D11Device *d11_device,
                HWND hwnd,
                const DXGI_SWAP_CHAIN_DESC1 *req_desc,
                const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreen_desc,
                IDXGIOutput *restrict_to_output,
                const CreateCallbacks &callbacks)
            {
                if (factory == nullptr || orig_create_fn == nullptr || d11_device == nullptr ||
                    hwnd == nullptr || req_desc == nullptr ||
                    req_desc->Width == 0 || req_desc->Height == 0)
                {
                    return E_INVALIDARG;
                }
                std::lock_guard<std::mutex> lock(m_mutex);
                m_hwnd = hwnd;
                m_cb = callbacks;

                // 1) 查询 D3D11 设备派生接口与同适配器。
                ComPtr<IDXGIDevice> dxgi_dev;
                if (FAILED(d11_device->QueryInterface(IID_PPV_ARGS(&dxgi_dev))) || !dxgi_dev)
                    return E_FAIL;
                ComPtr<IDXGIAdapter> adapter;
                if (FAILED(dxgi_dev->GetAdapter(&adapter)) || !adapter)
                    return E_FAIL;
                if (FAILED(d11_device->QueryInterface(IID_PPV_ARGS(&m_d11_dev))) || !m_d11_dev)
                    return E_FAIL;
                if (FAILED(m_d11_dev.As(&m_d11_dev5)) || !m_d11_dev5)
                    return E_FAIL;
                m_d11_dev->GetImmediateContext(&m_d11_ctx);
                if (!m_d11_ctx || FAILED(m_d11_ctx.As(&m_d11_ctx4)) || !m_d11_ctx4)
                    return E_FAIL;

                // 2) 建 D3D12 设备 + PRESENT 队列。
                if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0,
                                             IID_PPV_ARGS(&m_d12_dev))) ||
                    !m_d12_dev)
                    return E_FAIL;

                D3D12_COMMAND_QUEUE_DESC qd {};
                qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
                qd.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
                if (FAILED(m_d12_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&m_present_queue))) ||
                    !m_present_queue)
                    return E_FAIL;

                // 3) 双独立共享围栏（D3D11.4 ↔ D3D12）：
                // 2026-12-20：D3D11 线程与 D3D12 异步呈现线程各自信号专用围栏，避免单围栏单调递增竞态。
                if (!create_shared_fence_pair_locked(m_fence12_d11, m_fence11_d11) ||
                    !create_shared_fence_pair_locked(m_fence12_d12, m_fence11_d12))
                    return E_FAIL;

                m_idle_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                // 2026-12-20：v1 自动重置事件与线程停止手动重置事件，供呈现线程 CPU 等待 D3D11 帧完成。
                m_v1_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                m_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                if (m_idle_event == nullptr || m_v1_event == nullptr || m_stop_event == nullptr)
                    return E_FAIL;

                // 4) 4 槽命令环。
                for (CmdSlot &slot : m_slots)
                {
                    slot.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                    if (slot.event == nullptr)
                        return E_FAIL;
                    if (FAILED(m_d12_dev->CreateCommandAllocator(
                            D3D12_COMMAND_LIST_TYPE_DIRECT,
                            IID_PPV_ARGS(&slot.allocator))) ||
                        !slot.allocator ||
                        FAILED(m_d12_dev->CreateCommandList(
                            0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                            slot.allocator.Get(), nullptr,
                            IID_PPV_ARGS(&slot.list))) ||
                        !slot.list ||
                        FAILED(slot.list->Close()))
                    {
                        return E_FAIL;
                    }
                    slot.fence_value = 0;
                }
                m_cursor = 0;

                // 5) 查询 tearing 支持。
                bool allow_tearing = false;
                ComPtr<IDXGIFactory5> f5;
                if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&f5))) && f5)
                {
                    BOOL support = FALSE;
                    if (SUCCEEDED(f5->CheckFeatureSupport(
                            DXGI_FEATURE_PRESENT_ALLOW_TEARING, &support, sizeof(support))))
                        allow_tearing = (support != FALSE);
                }
                m_allow_tearing = allow_tearing;

                // 6) 按游戏请求参数建真实 D3D12 Flip SwapChain（保留 _SRGB 映射）。
                m_game_desc1 = *req_desc;
                DXGI_SWAP_CHAIN_DESC1 d12_desc = *req_desc;
                d12_desc.Format = sanitize_swapchain_format(req_desc->Format);
                d12_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                d12_desc.SampleDesc.Count = 1;
                d12_desc.SampleDesc.Quality = 0;
                d12_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                const UINT req_bc = req_desc->BufferCount == 0 ? 3u : req_desc->BufferCount;
                // 2026-12-20：Flip-Discard 双缓冲在无 VSync 下会频繁等待 DWM 释放后缓冲，
                // 这里强制至少 3 缓冲以消除 Present 排队停顿。
                d12_desc.BufferCount = std::clamp(std::max<UINT>(req_bc, 3u), 3u, 16u);
                if (allow_tearing)
                    d12_desc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
                else
                    d12_desc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

                HRESULT hr = E_FAIL;
                if (orig_create_fn != nullptr &&
                    factory != nullptr)
                {
                    ComPtr<IDXGISwapChain1> sc1;
                    hr = orig_create_fn(factory, m_present_queue.Get(), hwnd,
                                        &d12_desc, fullscreen_desc, restrict_to_output, &sc1);
                    if (SUCCEEDED(hr) && sc1)
                        hr = sc1.As(&m_real_sc);
                }
                if (FAILED(hr) || !m_real_sc)
                {
                    // 兜底：全新出厂 DXGI 工厂，避免旧工厂上 CreateSwapChainForHwnd
                    // 命中已安装的克隆/Detours 钩子或外部 provider 冲突。
                    ComPtr<IDXGIFactory4> fresh_factory;
                    if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&fresh_factory))) &&
                        fresh_factory)
                    {
                        ComPtr<IDXGISwapChain1> sc1;
                        hr = fresh_factory->CreateSwapChainForHwnd(
                            m_present_queue.Get(), hwnd, &d12_desc,
                            fullscreen_desc, restrict_to_output, &sc1);
                        if (SUCCEEDED(hr) && sc1)
                            hr = sc1.As(&m_real_sc);
                    }
                }
                if (FAILED(hr) || !m_real_sc)
                    return FAILED(hr) ? hr : E_FAIL;

                // 2026-12-20：初始化全屏状态，供窗口化 tearing 判据使用。
                m_fullscreen.store(fullscreen_desc != nullptr && fullscreen_desc->Windowed == FALSE,
                                   std::memory_order_release);
                {
                    BOOL real_fs = FALSE;
                    if (SUCCEEDED(m_real_sc->GetFullscreenState(&real_fs, nullptr)))
                        m_fullscreen.store(real_fs != FALSE, std::memory_order_release);
                }

                // 7) 拉取真实 BackBuffer 并创建共享位图。
                if (FAILED(create_shared_backbuffer_locked(req_desc->Format,
                                                           d12_desc.Width,
                                                           d12_desc.Height)))
                    return E_FAIL;

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                // 2026-12-20（Diag 1/256 采样剖析）：初始化 D3D11/D3D12 GPU Timestamp 查询（尽力而为，不阻断创建）。
                {
                    LARGE_INTEGER freq {};
                    if (SUCCEEDED(QueryPerformanceFrequency(&freq)) && freq.QuadPart > 0)
                        m_prof_qpc_freq = static_cast<UINT64>(freq.QuadPart);
                    D3D11_QUERY_DESC qd11 {};
                    qd11.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
                    (void)m_d11_dev->CreateQuery(&qd11, &m_d11_ts_disjoint);
                    qd11.Query = D3D11_QUERY_TIMESTAMP;
                    (void)m_d11_dev->CreateQuery(&qd11, &m_d11_ts_begin);
                    (void)m_d11_dev->CreateQuery(&qd11, &m_d11_ts_end);
                    D3D12_QUERY_HEAP_DESC qhd {};
                    qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
                    qhd.Count = 2;
                    (void)m_d12_dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&m_d12_ts_heap));
                    D3D12_HEAP_PROPERTIES hp {};
                    hp.Type = D3D12_HEAP_TYPE_READBACK;
                    D3D12_RESOURCE_DESC bd {};
                    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    bd.Width = 16;
                    bd.Height = 1;
                    bd.DepthOrArraySize = 1;
                    bd.MipLevels = 1;
                    bd.SampleDesc.Count = 1;
                    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                    (void)m_d12_dev->CreateCommittedResource(
                        &hp, D3D12_HEAP_FLAG_NONE, &bd,
                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                        IID_PPV_ARGS(&m_d12_ts_readback));
                    (void)m_present_queue->GetTimestampFrequency(&m_d12_ts_freq);
                }
#endif

                if (m_cb.log)
                {
                    m_cb.log("d3d12_proxy_swapchain created size=" +
                             std::to_string(d12_desc.Width) + "x" +
                             std::to_string(d12_desc.Height) +
                             " format=" + std::to_string(static_cast<unsigned>(req_desc->Format)) +
                             " real_format=" +
                             std::to_string(static_cast<unsigned>(d12_desc.Format)) +
                             " buffers=" + std::to_string(d12_desc.BufferCount) +
                             " ring=" + std::to_string(m_ring.size()) +
                             " tearing=" + std::to_string(allow_tearing ? 1 : 0) +
                             " fs=" + std::to_string(m_fullscreen.load(std::memory_order_acquire) ? 1 : 0) +
                             " req_se=" + std::to_string(static_cast<unsigned>(req_desc->SwapEffect)) +
                             " req_flags=" + std::to_string(req_desc->Flags));
                }
                // 2026-12-20（异步呈现线程）：启动后 D3D12 拷贝与 Present 不再阻塞游戏 D3D11 渲染线程。
                m_worker_stop.store(false, std::memory_order_release);
                m_worker_busy = false;
                ResetEvent(m_stop_event);
                m_worker_thread = CreateThread(nullptr, 0, &SwapChainProxy::worker_thread_proc, this, 0, nullptr);
                if (m_worker_thread == nullptr)
                    return E_FAIL;
                // 2026-12-20：呈现线程绝大部分时间在睡眠等 GPU/CV，仅执行 ~45 us CPU 提交；
                // 提高优先级避免游戏 CPU 繁忙时被调度延迟 0.2-0.5 ms 导致帧时间小锯齿。
                (void)SetThreadPriority(m_worker_thread, THREAD_PRIORITY_HIGHEST);
                return S_OK;
            }

            // ---- IUnknown ----
            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
            {
                if (ppv == nullptr)
                    return E_POINTER;
                *ppv = nullptr;
                if (riid == __uuidof(IUnknown) ||
                    riid == __uuidof(IDXGIObject) ||
                    riid == __uuidof(IDXGIDeviceSubObject) ||
                    riid == __uuidof(IDXGISwapChain) ||
                    riid == __uuidof(IDXGISwapChain1) ||
                    riid == __uuidof(IDXGISwapChain2) ||
                    riid == __uuidof(IDXGISwapChain3) ||
                    riid == __uuidof(IDXGISwapChain4))
                {
                    *ppv = static_cast<IDXGISwapChain4 *>(this);
                    AddRef();
                    return S_OK;
                }
                return E_NOINTERFACE;
            }

            ULONG STDMETHODCALLTYPE AddRef() override
            {
                return m_ref.fetch_add(1, std::memory_order_relaxed) + 1;
            }

            ULONG STDMETHODCALLTYPE Release() override
            {
                const ULONG r = m_ref.fetch_sub(1, std::memory_order_acq_rel) - 1;
                if (r == 0)
                    delete this;
                return r;
            }

            // ---- IDXGIObject ----
            HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID name, UINT data_size, const void *data) override
            {
                return m_real_sc ? m_real_sc->SetPrivateData(name, data_size, data) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID name, const IUnknown *unk) override
            {
                return m_real_sc ? m_real_sc->SetPrivateDataInterface(name, unk) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID name, UINT *data_size, void *data) override
            {
                return m_real_sc ? m_real_sc->GetPrivateData(name, data_size, data) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void **ppParent) override
            {
                return m_real_sc ? m_real_sc->GetParent(riid, ppParent) : E_FAIL;
            }

            // ---- IDXGIDeviceSubObject ----
            HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void **ppDevice) override
            {
                if (m_d11_dev)
                    return m_d11_dev->QueryInterface(riid, ppDevice);
                return E_FAIL;
            }

            // ---- IDXGISwapChain ----
            HRESULT STDMETHODCALLTYPE Present(UINT sync_interval, UINT flags) override
            {
                return present_locked(sync_interval, flags, nullptr, false);
            }

            HRESULT STDMETHODCALLTYPE GetBuffer(UINT buffer, REFIID riid, void **ppSurface) override
            {
                if (ppSurface == nullptr)
                    return E_POINTER;
                *ppSurface = nullptr;
                if (buffer == 0 && m_bb_d11)
                    return m_bb_d11->QueryInterface(riid, ppSurface);
                return DXGI_ERROR_INVALID_CALL;
            }

            HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL fullscreen, IDXGIOutput *target) override
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (!m_real_sc)
                    return E_FAIL;
                drain_present_thread_locked();
                const HRESULT hr = m_real_sc->SetFullscreenState(fullscreen, target);
                if (SUCCEEDED(hr))
                    m_fullscreen.store(fullscreen != FALSE, std::memory_order_release);
                return hr;
            }

            HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL *fullscreen, IDXGIOutput **target) override
            {
                if (!m_real_sc)
                    return E_FAIL;
                if (fullscreen != nullptr)
                    *fullscreen = m_fullscreen.load(std::memory_order_acquire) ? TRUE : FALSE;
                if (target != nullptr)
                {
                    *target = nullptr;
                    return m_real_sc->GetFullscreenState(nullptr, target);
                }
                return S_OK;
            }

            HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC *desc) override
            {
                if (desc == nullptr)
                    return E_POINTER;
                std::memset(desc, 0, sizeof(*desc));
                if (!m_real_sc)
                    return E_FAIL;
                DXGI_SWAP_CHAIN_DESC1 real1 {};
                if (FAILED(m_real_sc->GetDesc1(&real1)))
                    return E_FAIL;
                std::memset(desc, 0, sizeof(*desc));
                desc->BufferDesc.Width = m_game_desc1.Width;
                desc->BufferDesc.Height = m_game_desc1.Height;
                desc->BufferDesc.RefreshRate.Numerator = 0;
                desc->BufferDesc.RefreshRate.Denominator = 0;
                desc->BufferDesc.Format = m_game_desc1.Format;
                desc->BufferDesc.ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED;
                desc->BufferDesc.Scaling = DXGI_MODE_SCALING_UNSPECIFIED;
                desc->SampleDesc = m_game_desc1.SampleDesc;
                desc->BufferUsage = m_game_desc1.BufferUsage;
                desc->BufferCount = m_game_desc1.BufferCount;
                desc->OutputWindow = m_hwnd;
                desc->Windowed = m_fullscreen.load(std::memory_order_acquire) ? FALSE : TRUE;
                desc->SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
                desc->Flags = 0;
                return S_OK;
            }

            HRESULT STDMETHODCALLTYPE ResizeBuffers(
                UINT buffer_count, UINT width, UINT height,
                DXGI_FORMAT new_format, UINT swap_chain_flags) override
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (!m_real_sc)
                    return E_FAIL;
                if (!wait_idle_locked())
                    return E_FAIL;
                const DXGI_FORMAT game_fmt = (new_format == DXGI_FORMAT_UNKNOWN)
                    ? m_game_desc1.Format
                    : new_format;
                const DXGI_FORMAT real_fmt = sanitize_swapchain_format(game_fmt);
                const UINT req_bc = (buffer_count == 0) ? m_game_desc1.BufferCount : buffer_count;
                const UINT real_count = std::clamp(std::max<UINT>(req_bc, 3u), 3u, 16u);
                UINT real_flags = swap_chain_flags;
                if (m_allow_tearing)
                    real_flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
                release_backbuffers_locked();
                HRESULT hr = m_real_sc->ResizeBuffers(
                    real_count, width, height, real_fmt, real_flags);
                if (FAILED(hr))
                    return hr;
                DXGI_SWAP_CHAIN_DESC1 real1 {};
                if (FAILED(m_real_sc->GetDesc1(&real1)))
                    return E_FAIL;
                m_game_desc1.Width = real1.Width;
                m_game_desc1.Height = real1.Height;
                m_game_desc1.Format = game_format_from_real(real1.Format, game_fmt);
                m_game_desc1.BufferCount = real1.BufferCount;
                m_game_desc1.Flags = swap_chain_flags;
                if (FAILED(create_shared_backbuffer_locked(
                        m_game_desc1.Format, real1.Width, real1.Height)))
                    return E_FAIL;
                if (m_cb.on_size)
                    m_cb.on_size(real1.Width, real1.Height);
                return S_OK;
            }

            HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC *new_target) override
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (!m_real_sc)
                    return E_FAIL;
                drain_present_thread_locked();
                return m_real_sc->ResizeTarget(new_target);
            }
            HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput **output) override
            {
                return m_real_sc ? m_real_sc->GetContainingOutput(output) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS *stats) override
            {
                return m_real_sc ? m_real_sc->GetFrameStatistics(stats) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT *last_present_count) override
            {
                return m_real_sc ? m_real_sc->GetLastPresentCount(last_present_count) : E_FAIL;
            }

            // ---- IDXGISwapChain1 ----
            HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1 *desc) override
            {
                if (desc == nullptr)
                    return E_POINTER;
                if (!m_real_sc || FAILED(m_real_sc->GetDesc1(desc)))
                    return E_FAIL;
                desc->Format = m_game_desc1.Format;
                desc->BufferCount = m_game_desc1.BufferCount;
                return S_OK;
            }
            HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC *desc) override
            {
                return m_real_sc ? m_real_sc->GetFullscreenDesc(desc) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetHwnd(HWND *hwnd) override
            {
                if (hwnd != nullptr)
                {
                    *hwnd = m_hwnd;
                    return S_OK;
                }
                return E_POINTER;
            }
            HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID riid, void **ppUnk) override
            {
                if (ppUnk != nullptr)
                    *ppUnk = nullptr;
                return E_NOINTERFACE;
            }
            HRESULT STDMETHODCALLTYPE Present1(
                UINT sync_interval, UINT present_flags,
                const DXGI_PRESENT_PARAMETERS *params) override
            {
                return present_locked(sync_interval, present_flags, params, true);
            }
            BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override
            {
                return m_real_sc ? m_real_sc->IsTemporaryMonoSupported() : FALSE;
            }
            HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput **output) override
            {
                return m_real_sc ? m_real_sc->GetRestrictToOutput(output) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA *color) override
            {
                return m_real_sc ? m_real_sc->SetBackgroundColor(color) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA *color) override
            {
                return m_real_sc ? m_real_sc->GetBackgroundColor(color) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION rotation) override
            {
                return m_real_sc ? m_real_sc->SetRotation(rotation) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION *rotation) override
            {
                return m_real_sc ? m_real_sc->GetRotation(rotation) : E_FAIL;
            }

            // ---- IDXGISwapChain2 ----
            HRESULT STDMETHODCALLTYPE SetSourceSize(UINT w, UINT h) override
            {
                return m_real_sc ? m_real_sc->SetSourceSize(w, h) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetSourceSize(UINT *w, UINT *h) override
            {
                return m_real_sc ? m_real_sc->GetSourceSize(w, h) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT max_latency) override
            {
                return m_real_sc ? m_real_sc->SetMaximumFrameLatency(max_latency) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *max_latency) override
            {
                return m_real_sc ? m_real_sc->GetMaximumFrameLatency(max_latency) : E_FAIL;
            }
            HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override
            {
                return m_real_sc ? m_real_sc->GetFrameLatencyWaitableObject() : nullptr;
            }
            HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F *matrix) override
            {
                return m_real_sc ? m_real_sc->SetMatrixTransform(matrix) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F *matrix) override
            {
                return m_real_sc ? m_real_sc->GetMatrixTransform(matrix) : E_FAIL;
            }

            // ---- IDXGISwapChain3 ----
            UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override
            {
                return 0;
            }
            HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(
                DXGI_COLOR_SPACE_TYPE color_space, UINT *support) override
            {
                return m_real_sc ? m_real_sc->CheckColorSpaceSupport(color_space, support) : E_FAIL;
            }
            HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE color_space) override
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (!m_real_sc)
                    return E_FAIL;
                drain_present_thread_locked();
                const HRESULT hr = m_real_sc->SetColorSpace1(color_space);
                if (SUCCEEDED(hr))
                {
                    const bool hdr10 =
                        (color_space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
                         color_space == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020);
                    if (m_cb.log && m_last_logged_color_space != static_cast<int>(color_space))
                    {
                        m_last_logged_color_space = static_cast<int>(color_space);
                        m_cb.log("d3d12_proxy_colorspace cs=" +
                                 std::to_string(static_cast<int>(color_space)) +
                                 " hdr10=" + std::to_string(hdr10 ? 1 : 0));
                    }
                    if (m_cb.on_hdr)
                        m_cb.on_hdr(hdr10);
                }
                return hr;
            }
            HRESULT STDMETHODCALLTYPE ResizeBuffers1(
                UINT buffer_count, UINT width, UINT height,
                DXGI_FORMAT format, UINT swap_chain_flags,
                const UINT *creation_node_mask,
                IUnknown *const *present_queue) override
            {
                // 强制回落到通用 ResizeBuffers（我们的 PRESENT 队列始终是根显式队列）。
                (void)creation_node_mask;
                (void)present_queue;
                return ResizeBuffers(buffer_count, width, height, format, swap_chain_flags);
            }

            // ---- IDXGISwapChain4 ----
            HRESULT STDMETHODCALLTYPE SetHDRMetaData(
                DXGI_HDR_METADATA_TYPE type, UINT size, void *metadata) override
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (!m_real_sc)
                    return E_FAIL;
                drain_present_thread_locked();
                return m_real_sc->SetHDRMetaData(type, size, metadata);
            }

            ID3D12Device *d12_device_borrowed() const
            {
                return m_d12_dev.Get();
            }

        private:
            // 2026-12-20：创建一对跨 D3D11.4 ↔ D3D12 共享围栏（D3D12 侧为原对象、D3D11 侧为打开句柄）。
            bool create_shared_fence_pair_locked(ComPtr<ID3D12Fence> &f12, ComPtr<ID3D11Fence> &f11)
            {
                if (!m_d12_dev || !m_d11_dev5)
                    return false;
                if (FAILED(m_d12_dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&f12))) || !f12)
                    return false;
                HANDLE fence_handle = nullptr;
                if (FAILED(m_d12_dev->CreateSharedHandle(
                        f12.Get(), nullptr, GENERIC_ALL, nullptr, &fence_handle)) ||
                    fence_handle == nullptr)
                    return false;
                const HRESULT open_hr = m_d11_dev5->OpenSharedFence(
                    fence_handle, IID_PPV_ARGS(&f11));
                CloseHandle(fence_handle);
                return SUCCEEDED(open_hr) && f11 != nullptr;
            }

            static DWORD WINAPI worker_thread_proc(LPVOID param)
            {
                if (param != nullptr)
                    static_cast<SwapChainProxy *>(param)->worker_thread_loop();
                return 0;
            }

            // 2026-12-20（异步呈现线程主循环）：串行化所有 D3D12 Present 工作，不在主线程持 m_mutex。
            void worker_thread_loop()
            {
                for (;;)
                {
                    PresentJob job {};
                    {
                        std::unique_lock<std::mutex> qlock(m_queue_mutex);
                        m_worker_cv.wait(qlock, [this]() {
                            return m_worker_stop.load(std::memory_order_acquire) || !m_present_jobs.empty();
                        });
                        if (m_worker_stop.load(std::memory_order_acquire))
                            return;
                        job = std::move(m_present_jobs.front());
                        m_present_jobs.pop_front();
                        m_worker_busy = true;
                    }

                    execute_present_job(job);

                    // 2026-12-20：锁外 notify；若队列已有下一帧则直接接续执行，避免多余睡眠唤醒往返。
                    for (;;)
                    {
                        bool popped_next = false;
                        {
                            std::lock_guard<std::mutex> qlock(m_queue_mutex);
                            if (m_worker_stop.load(std::memory_order_acquire))
                            {
                                m_worker_busy = false;
                                break;
                            }
                            if (!m_present_jobs.empty())
                            {
                                job = std::move(m_present_jobs.front());
                                m_present_jobs.pop_front();
                                popped_next = true;
                            }
                            else
                            {
                                m_worker_busy = false;
                            }
                        }
                        m_space_cv.notify_all();
                        if (!popped_next)
                            break;
                        execute_present_job(job);
                    }
                    if (m_worker_stop.load(std::memory_order_acquire))
                        return;
                }
            }

            void execute_present_job(const PresentJob &job)
            {
                if (m_worker_stop.load(std::memory_order_acquire))
                    return;
                if (!m_real_sc || !m_present_queue || !m_fence12_d11 || !m_fence12_d12 ||
                    job.ring_index >= m_ring.size())
                    return;
                SharedFrameSlot &frame = m_ring[job.ring_index];
                if (!frame.d12)
                    return;

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                auto qpc_now = []() -> UINT64
                {
                    LARGE_INTEGER c {};
                    QueryPerformanceCounter(&c);
                    return static_cast<UINT64>(c.QuadPart);
                };
                auto us_between = [](UINT64 freq, UINT64 a, UINT64 b) -> long long
                {
                    if (freq == 0 || b < a)
                        return -1;
                    return static_cast<long long>(((b - a) * 1000000ULL) / freq);
                };
                UINT64 prof_t_v1_start = 0;
                UINT64 prof_t_start = 0;
                long long prof_copy12_gpu_us = -1;
                bool prof_d12_ts = false;
                if (job.prof_sample)
                {
                    if (m_d12_ts_inflight && m_d12_ts_readback && m_d12_ts_freq != 0 && m_fence12_d12 &&
                        m_fence12_d12->GetCompletedValue() >= m_prof_last_d12_ts_v2)
                    {
                        D3D12_RANGE read_range { 0, 16 };
                        void *mapped = nullptr;
                        if (SUCCEEDED(m_d12_ts_readback->Map(0, &read_range, &mapped)) && mapped != nullptr)
                        {
                            const UINT64 *ts = static_cast<const UINT64 *>(mapped);
                            if (ts[1] >= ts[0])
                                prof_copy12_gpu_us = static_cast<long long>(((ts[1] - ts[0]) * 1000000ULL) / m_d12_ts_freq);
                            D3D12_RANGE empty_range { 0, 0 };
                            m_d12_ts_readback->Unmap(0, &empty_range);
                        }
                        m_d12_ts_inflight = false;
                    }
                    prof_t_v1_start = qpc_now();
                }
#endif

                // 2026-12-20（消除 Dxgkrnl Present 7-10ms 阻塞抖动）：在工作线程先等 D3D11 v1 完成，
                // 再向 D3D12 队列提交 CopyResource + Present，避免 m_present_queue 带未就绪跨设备围栏进 Present。
                bool v1_ready_on_cpu = (m_fence12_d11->GetCompletedValue() >= job.v1);
                if (!v1_ready_on_cpu && m_v1_event != nullptr && m_stop_event != nullptr)
                {
                    if (SUCCEEDED(m_fence12_d11->SetEventOnCompletion(job.v1, m_v1_event)))
                    {
                        HANDLE waits[2] = { m_v1_event, m_stop_event };
                        const DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 1000);
                        if (wr == WAIT_OBJECT_0 + 1 || m_worker_stop.load(std::memory_order_acquire))
                            return;
                        v1_ready_on_cpu = (m_fence12_d11->GetCompletedValue() >= job.v1);
                    }
                }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                if (job.prof_sample && prof_t_v1_start != 0)
                {
                    const UINT64 t_v1_end = qpc_now();
                    m_prof_last_wait_v1_us.store(us_between(m_prof_qpc_freq, prof_t_v1_start, t_v1_end),
                                                 std::memory_order_relaxed);
                    prof_t_start = t_v1_end;
                }
#endif

                // 1) D3D11 帧已就绪（CPU 侧）；若极少数情况未能 CPU 确认则回落到队列 Wait(v1)。
                const bool queue_ready = v1_ready_on_cpu ||
                    SUCCEEDED(m_present_queue->Wait(m_fence12_d11.Get(), job.v1));
                if (queue_ready)
                {
                    // 2) 拿空闲命令环槽
                    CmdSlot &slot = m_slots[m_cursor++ % m_slots.size()];
                    if (slot.allocator && slot.list)
                    {
                        bool slot_ok = true;
                        if (slot.fence_value != 0 && m_fence12_d12->GetCompletedValue() < slot.fence_value)
                        {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                            m_prof_wait_slot_hits.fetch_add(1, std::memory_order_relaxed);
#endif
                            const ULONGLONG deadline = GetTickCount64() + 1000;
                            while (m_fence12_d12->GetCompletedValue() < slot.fence_value)
                            {
                                if (GetTickCount64() >= deadline)
                                {
                                    slot_ok = false;
                                    break;
                                }
                                if (slot.event == nullptr ||
                                    FAILED(m_fence12_d12->SetEventOnCompletion(slot.fence_value, slot.event)))
                                {
                                    slot_ok = false;
                                    break;
                                }
                                if (WaitForSingleObject(slot.event, 1000) != WAIT_OBJECT_0)
                                {
                                    slot_ok = false;
                                    break;
                                }
                            }
                        }
                        if (slot_ok && SUCCEEDED(slot.allocator->Reset()) &&
                            SUCCEEDED(slot.list->Reset(slot.allocator.Get(), nullptr)))
                        {
                            ID3D12GraphicsCommandList *cmd = slot.list.Get();
                            const UINT idx = m_real_sc->GetCurrentBackBufferIndex() % m_real_bbs.size();
                            ID3D12Resource *dst = m_real_bbs[idx].Get();

                            D3D12_RESOURCE_BARRIER barriers[2] {};
                            barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            barriers[0].Transition.pResource = frame.d12.Get();
                            barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                            barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                            barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                            barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            barriers[1].Transition.pResource = dst;
                            barriers[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                            barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                            barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                            cmd->ResourceBarrier(2, barriers);

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                            prof_d12_ts = (job.prof_sample && m_d12_ts_heap && m_d12_ts_readback && m_d12_ts_freq != 0);
                            if (prof_d12_ts)
                                cmd->EndQuery(m_d12_ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
#endif
                            cmd->CopyResource(dst, frame.d12.Get());
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                            if (prof_d12_ts)
                            {
                                cmd->EndQuery(m_d12_ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
                                cmd->ResolveQueryData(m_d12_ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2,
                                                      m_d12_ts_readback.Get(), 0);
                            }
#endif
                            // 2026-12-20：post-barrier 必须与原屏障索引/资源一一对应。
                            barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                            barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                            barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                            barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                            cmd->ResourceBarrier(2, barriers);

                            if (SUCCEEDED(slot.list->Close()))
                            {
                                ID3D12CommandList *lists[] = {cmd};
                                m_present_queue->ExecuteCommandLists(1, lists);
                                const UINT64 v2 = ++m_d12_fence_val;
                                if (SUCCEEDED(m_present_queue->Signal(m_fence12_d12.Get(), v2)))
                                {
                                    slot.fence_value = v2;
                                    frame.last_v2.store(v2, std::memory_order_release);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                                    if (prof_d12_ts)
                                    {
                                        m_d12_ts_inflight = true;
                                        m_prof_last_d12_ts_v2 = v2;
                                    }
#endif
                                }
                            }
                        }
                    }
                }

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                if (job.prof_sample && prof_t_start != 0)
                {
                    const UINT64 t_exec_end = qpc_now();
                    m_prof_last_exec12_us.store(us_between(m_prof_qpc_freq, prof_t_start, t_exec_end),
                                                std::memory_order_relaxed);
                    m_prof_last_copy12_gpu_us.store(prof_copy12_gpu_us, std::memory_order_relaxed);
                }
#endif

                // 4) 真实 Present：窗口化无 VSync 时若游戏未带 tearing 标志则补上；
                //    若驱动/状态拒绝则自动去掉重试。
                UINT eff_flags = job.flags;
                bool auto_added_tearing = false;
                const bool fullscreen = m_fullscreen.load(std::memory_order_acquire);
                if (m_allow_tearing && job.sync_interval == 0 && !fullscreen &&
                    (eff_flags & (DXGI_PRESENT_TEST | DXGI_PRESENT_RESTART)) == 0)
                {
                    if ((eff_flags & DXGI_PRESENT_ALLOW_TEARING) == 0)
                    {
                        eff_flags |= DXGI_PRESENT_ALLOW_TEARING;
                        auto_added_tearing = true;
                    }
                }
                else if ((eff_flags & DXGI_PRESENT_ALLOW_TEARING) != 0)
                {
                    eff_flags &= ~DXGI_PRESENT_ALLOW_TEARING;
                }

                DXGI_PRESENT_PARAMETERS local_params {};
                const DXGI_PRESENT_PARAMETERS *use_params = nullptr;
                RECT local_scroll_rect {};
                POINT local_scroll_offset {};
                if (job.use_present1 && job.has_params)
                {
                    local_params.DirtyRectsCount = static_cast<UINT>(job.dirty_rects.size());
                    local_params.pDirtyRects = job.dirty_rects.empty() ? nullptr : const_cast<RECT *>(job.dirty_rects.data());
                    if (job.has_scroll_rect)
                    {
                        local_scroll_rect = job.scroll_rect;
                        local_params.pScrollRect = &local_scroll_rect;
                    }
                    if (job.has_scroll_offset)
                    {
                        local_scroll_offset = job.scroll_offset;
                        local_params.pScrollOffset = &local_scroll_offset;
                    }
                    use_params = &local_params;
                }

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                UINT64 prof_t_present_start = 0;
                if (job.prof_sample)
                    prof_t_present_start = qpc_now();
#endif
                HRESULT hr = (job.use_present1 && job.has_params)
                    ? m_real_sc->Present1(job.sync_interval, eff_flags, use_params)
                    : (job.use_present1
                        ? m_real_sc->Present1(job.sync_interval, eff_flags, nullptr)
                        : m_real_sc->Present(job.sync_interval, eff_flags));
                if (hr == DXGI_ERROR_INVALID_CALL && auto_added_tearing)
                {
                    BOOL real_fs = FALSE;
                    if (SUCCEEDED(m_real_sc->GetFullscreenState(&real_fs, nullptr)))
                        m_fullscreen.store(real_fs != FALSE, std::memory_order_release);
                    eff_flags &= ~DXGI_PRESENT_ALLOW_TEARING;
                    hr = (job.use_present1 && job.has_params)
                        ? m_real_sc->Present1(job.sync_interval, eff_flags, use_params)
                        : (job.use_present1
                            ? m_real_sc->Present1(job.sync_interval, eff_flags, nullptr)
                            : m_real_sc->Present(job.sync_interval, eff_flags));
                }

                if (m_cb.log && m_present_log_count < 3)
                {
                    ++m_present_log_count;
                    m_cb.log("d3d12_proxy_present n=" + std::to_string(m_present_log_count) +
                             " sync=" + std::to_string(job.sync_interval) +
                             " in_flags=" + std::to_string(job.flags) +
                             " eff_flags=" + std::to_string(eff_flags) +
                             " fs=" + std::to_string(m_fullscreen.load(std::memory_order_acquire) ? 1 : 0) +
                             " hr=" + std::to_string(static_cast<long>(hr)));
                }
                if (FAILED(hr))
                    m_last_present_hr.store(hr, std::memory_order_release);
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                if (job.prof_sample && prof_t_present_start != 0)
                {
                    const UINT64 t_present_end = qpc_now();
                    m_prof_last_present_us.store(us_between(m_prof_qpc_freq, prof_t_present_start, t_present_end),
                                                 std::memory_order_relaxed);
                }
#endif
            }

            void drain_present_thread_locked()
            {
                std::unique_lock<std::mutex> qlock(m_queue_mutex);
                m_space_cv.wait(qlock, [this]() {
                    return (m_present_jobs.empty() && !m_worker_busy) ||
                           m_worker_stop.load(std::memory_order_acquire);
                });
            }

            void stop_present_thread_locked()
            {
                HANDLE h = nullptr;
                {
                    std::lock_guard<std::mutex> qlock(m_queue_mutex);
                    m_worker_stop.store(true, std::memory_order_release);
                    h = m_worker_thread;
                    m_worker_thread = nullptr;
                }
                m_worker_cv.notify_all();
                m_space_cv.notify_all();
                if (m_stop_event != nullptr)
                    SetEvent(m_stop_event);
                if (h != nullptr)
                {
                    WaitForSingleObject(h, 2000);
                    CloseHandle(h);
                }
            }

            bool wait_idle_locked()
            {
                drain_present_thread_locked();
                if (m_d11_ctx)
                    m_d11_ctx->Flush();
                if (!m_present_queue || !m_fence12_d11 || !m_fence12_d12)
                    return true;
                if (m_fence12_d11->GetCompletedValue() < m_d11_fence_val)
                {
                    if (m_idle_event == nullptr ||
                        FAILED(m_fence12_d11->SetEventOnCompletion(m_d11_fence_val, m_idle_event)) ||
                        WaitForSingleObject(m_idle_event, 1000) != WAIT_OBJECT_0)
                        return false;
                }
                if (m_fence12_d12->GetCompletedValue() < m_d12_fence_val)
                {
                    if (m_idle_event == nullptr ||
                        FAILED(m_fence12_d12->SetEventOnCompletion(m_d12_fence_val, m_idle_event)) ||
                        WaitForSingleObject(m_idle_event, 1000) != WAIT_OBJECT_0)
                        return false;
                }
                return true;
            }

            void release_backbuffers_locked()
            {
                m_real_bbs.clear();
                m_bb_d11.Reset();
                for (SharedFrameSlot &slot : m_ring)
                {
                    slot.d12.Reset();
                    slot.d11.Reset();
                    slot.last_v2.store(0, std::memory_order_release);
                }
                m_ring_cursor = 0;
            }

            bool create_shared_backbuffer_locked(DXGI_FORMAT game_fmt, UINT width, UINT height)
            {
                if (!m_real_sc || !m_d12_dev || !m_d11_dev || width == 0 || height == 0)
                    return false;
                release_backbuffers_locked();

                DXGI_SWAP_CHAIN_DESC1 real1 {};
                if (FAILED(m_real_sc->GetDesc1(&real1)))
                    return false;
                const UINT count = std::max<UINT>(real1.BufferCount, 2u);
                m_real_bbs.reserve(count);
                for (UINT i = 0; i < count; ++i)
                {
                    ComPtr<ID3D12Resource> bb;
                    if (FAILED(m_real_sc->GetBuffer(i, IID_PPV_ARGS(&bb))) || !bb)
                    {
                        release_backbuffers_locked();
                        return false;
                    }
                    m_real_bbs.push_back(bb);
                }

                // 2026-12-20：m_bb_d11 保留为非共享原生 D3D11 RT，避免游戏最终合成/UI 阶段
                // 因跨 API 共享纹理丢失原生 DCC 压缩或引入 D3D12 同步等待。
                D3D11_TEXTURE2D_DESC td {};
                td.Width = width;
                td.Height = height;
                td.MipLevels = 1;
                td.ArraySize = 1;
                td.Format = game_fmt;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                td.MiscFlags = 0;
                if (FAILED(m_d11_dev->CreateTexture2D(&td, nullptr, &m_bb_d11)) || !m_bb_d11)
                {
                    release_backbuffers_locked();
                    return false;
                }

                // 2026-12-20：4 槽共享 NT 传输环承接每帧 CopyResource；异步呈现线程最多有 2 帧在途，
                // 槽位复用时仅等待 4 帧前同槽位 D3D12 信号完成（几乎总是已完成）。
                // 2026-12-20：共享环纹理仅作 D3D11 CopyResource 目标与 D3D12 COPY_SOURCE/SRV，
                // 不作 RTV 绑定；去掉 D3D11_BIND_RENDER_TARGET 以免驱动维护多余 RT 元数据（CMASK/DCC）。
                D3D11_TEXTURE2D_DESC shared_td = td;
                shared_td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                shared_td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
                for (SharedFrameSlot &slot : m_ring)
                {
                    if (FAILED(m_d11_dev->CreateTexture2D(&shared_td, nullptr, &slot.d11)) || !slot.d11)
                    {
                        release_backbuffers_locked();
                        return false;
                    }
                    ComPtr<IDXGIResource1> dxgi_res;
                    if (FAILED(slot.d11.As(&dxgi_res)) || !dxgi_res)
                    {
                        release_backbuffers_locked();
                        return false;
                    }
                    HANDLE bb_handle = nullptr;
                    if (FAILED(dxgi_res->CreateSharedHandle(
                            nullptr, GENERIC_ALL, nullptr, &bb_handle)) ||
                        bb_handle == nullptr)
                    {
                        release_backbuffers_locked();
                        return false;
                    }
                    const HRESULT open_hr = m_d12_dev->OpenSharedHandle(
                        bb_handle, IID_PPV_ARGS(&slot.d12));
                    CloseHandle(bb_handle);
                    if (FAILED(open_hr) || !slot.d12)
                    {
                        release_backbuffers_locked();
                        return false;
                    }
                    slot.last_v2.store(0, std::memory_order_release);
                }
                return true;
            }

            HRESULT present_locked(
                UINT sync_interval, UINT flags,
                const DXGI_PRESENT_PARAMETERS *params, bool use_present1)
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (flags & DXGI_PRESENT_TEST)
                {
                    if (!m_real_sc)
                        return E_FAIL;
                    drain_present_thread_locked();
                    return use_present1
                        ? m_real_sc->Present1(0, DXGI_PRESENT_TEST, params)
                        : m_real_sc->Present(0, DXGI_PRESENT_TEST);
                }
                if (!m_real_sc || !m_present_queue || !m_fence12_d11 || !m_fence11_d11 ||
                    !m_fence12_d12 || !m_fence11_d12 || !m_d11_ctx || !m_d11_ctx4 ||
                    !m_bb_d11 || m_real_bbs.empty())
                    return E_FAIL;

                const HRESULT prev_hr = m_last_present_hr.exchange(S_OK, std::memory_order_acq_rel);
                if (FAILED(prev_hr))
                    return prev_hr;

                // 2026-12-20：缩小 m_queue_mutex 临界区——仅在等待空位与最终入队瞬间持有，
                // D3D11 CopyResource + Signal(v1) 期间释放队列锁并锁外 notify，降低与呈现线程的锁竞争。
                std::size_t inflight_now = 0;
                {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    UINT64 prof_qpc_q_enter = 0;
                    if ((m_prof_present_count & 255u) == 255u)
                    {
                        LARGE_INTEGER c {};
                        QueryPerformanceCounter(&c);
                        prof_qpc_q_enter = static_cast<UINT64>(c.QuadPart);
                    }
#endif
                    {
                        std::unique_lock<std::mutex> qlock(m_queue_mutex);
                        m_space_cv.wait(qlock, [this]() {
                            const std::size_t pending = m_present_jobs.size() + (m_worker_busy ? 1u : 0u);
                            return m_worker_stop.load(std::memory_order_acquire) || pending < k_max_pending_presents;
                        });
                        if (m_worker_stop.load(std::memory_order_acquire))
                            return E_FAIL;
                    }

                    const UINT ring_idx = m_ring_cursor++ % static_cast<UINT>(m_ring.size());
                    SharedFrameSlot &frame = m_ring[ring_idx];
                    if (!frame.d11 || !frame.d12)
                        return E_FAIL;

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    // 2026-12-20（Diag 1/256 采样剖析）：非采样帧不做任何计时或查询，保持零扰动。
                    const UINT64 prof_n = ++m_prof_present_count;
                    const bool prof_sample = ((prof_n & 255u) == 0);
                    long long prof_wait_q_us = -1;
                    UINT64 prof_qpc_start = 0;
                    UINT64 prof_qpc_copy11_end = 0;
                    UINT64 prof_qpc_sig11_end = 0;
                    long long prof_copy11_gpu_us = -1;
                    auto qpc_now = []() -> UINT64
                    {
                        LARGE_INTEGER c {};
                        QueryPerformanceCounter(&c);
                        return static_cast<UINT64>(c.QuadPart);
                    };
                    if (prof_sample)
                    {
                        const UINT64 prof_qpc_queue_done = qpc_now();
                        if (m_prof_qpc_freq != 0 && prof_qpc_q_enter != 0 && prof_qpc_queue_done >= prof_qpc_q_enter)
                        {
                            prof_wait_q_us = static_cast<long long>(
                                ((prof_qpc_queue_done - prof_qpc_q_enter) * 1000000ULL) / m_prof_qpc_freq);
                        }
                        if (m_d11_ts_inflight && m_d11_ts_disjoint && m_d11_ts_begin && m_d11_ts_end)
                        {
                            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj {};
                            UINT64 tb = 0;
                            UINT64 te = 0;
                            if (m_d11_ctx->GetData(m_d11_ts_disjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                                m_d11_ctx->GetData(m_d11_ts_begin.Get(), &tb, sizeof(tb), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                                m_d11_ctx->GetData(m_d11_ts_end.Get(), &te, sizeof(te), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                                !dj.Disjoint && dj.Frequency != 0 && te >= tb)
                            {
                                prof_copy11_gpu_us = static_cast<long long>(((te - tb) * 1000000ULL) / dj.Frequency);
                            }
                            m_d11_ts_inflight = false;
                        }
                        prof_qpc_start = qpc_now();
                    }
#endif

                    // 2026-12-20：槽位复用仅等待 4 帧前同槽位 D3D12 信号完成（由 m_fence12_d12 独立追踪）。
                    const UINT64 last_v2 = frame.last_v2.load(std::memory_order_acquire);
                    if (last_v2 != 0 && m_fence12_d12->GetCompletedValue() < last_v2)
                    {
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                        ++m_prof_wait_v2_hits;
#endif
                        if (FAILED(m_d11_ctx4->Wait(m_fence11_d12.Get(), last_v2)))
                            return E_FAIL;
                    }

                    // 1) D3D11 主线程只负责把原生后缓冲拷入共享环槽并 Signal(v1)，剩余 D3D12 工作全部入队。
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    if (prof_sample && m_d11_ts_disjoint && m_d11_ts_begin && m_d11_ts_end)
                    {
                        m_d11_ctx->Begin(m_d11_ts_disjoint.Get());
                        m_d11_ctx->End(m_d11_ts_begin.Get());
                    }
#endif
                    m_d11_ctx->CopyResource(frame.d11.Get(), m_bb_d11.Get());
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    if (prof_sample && m_d11_ts_disjoint && m_d11_ts_begin && m_d11_ts_end)
                    {
                        m_d11_ctx->End(m_d11_ts_end.Get());
                        m_d11_ctx->End(m_d11_ts_disjoint.Get());
                        m_d11_ts_inflight = true;
                    }
                    if (prof_sample)
                        prof_qpc_copy11_end = qpc_now();
#endif
                    const UINT64 v1 = ++m_d11_fence_val;
                    if (FAILED(m_d11_ctx4->Signal(m_fence11_d11.Get(), v1)))
                        return E_FAIL;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    if (prof_sample)
                        prof_qpc_sig11_end = qpc_now();
#endif

                    PresentJob job {};
                    job.ring_index = ring_idx;
                    job.v1 = v1;
                    job.sync_interval = sync_interval;
                    job.flags = flags;
                    job.use_present1 = use_present1;
                    if (use_present1 && params != nullptr)
                    {
                        job.has_params = true;
                        if (params->pScrollRect != nullptr)
                        {
                            job.has_scroll_rect = true;
                            job.scroll_rect = *params->pScrollRect;
                        }
                        if (params->pScrollOffset != nullptr)
                        {
                            job.has_scroll_offset = true;
                            job.scroll_offset = *params->pScrollOffset;
                        }
                        if (params->pDirtyRects != nullptr && params->DirtyRectsCount > 0)
                        {
                            job.dirty_rects.assign(params->pDirtyRects,
                                                    params->pDirtyRects + params->DirtyRectsCount);
                        }
                    }
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    job.prof_sample = prof_sample;
#endif
                    {
                        std::lock_guard<std::mutex> qlock(m_queue_mutex);
                        if (m_worker_stop.load(std::memory_order_acquire))
                            return E_FAIL;
                        m_present_jobs.push_back(std::move(job));
                        inflight_now = m_present_jobs.size() + (m_worker_busy ? 1u : 0u);
                    }
                    m_worker_cv.notify_one();

#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                    if (prof_sample)
                    {
                        const UINT64 prof_qpc_enqueue_end = qpc_now();
                        long long avg_dt_us = -1;
                        if (m_prof_prev_qpc != 0 && m_prof_qpc_freq != 0 && prof_qpc_enqueue_end >= m_prof_prev_qpc)
                        {
                            avg_dt_us = static_cast<long long>(
                                (((prof_qpc_enqueue_end - m_prof_prev_qpc) * 1000000ULL) / m_prof_qpc_freq) / 256ULL);
                        }
                        m_prof_prev_qpc = prof_qpc_enqueue_end;
                        if (m_cb.log)
                        {
                            auto us_between = [](UINT64 freq, UINT64 a, UINT64 b) -> long long
                            {
                                if (freq == 0 || b < a)
                                    return -1;
                                return static_cast<long long>(((b - a) * 1000000ULL) / freq);
                            };
                            m_cb.log("d3d12_proxy_prof n=" + std::to_string(prof_n) +
                                     " avg_dt_us=" + std::to_string(avg_dt_us) +
                                     " wait_q_us=" + std::to_string(prof_wait_q_us) +
                                     " wait_v1_us=" + std::to_string(m_prof_last_wait_v1_us.load(std::memory_order_relaxed)) +
                                     " copy11_cpu_us=" + std::to_string(us_between(m_prof_qpc_freq, prof_qpc_start, prof_qpc_copy11_end)) +
                                     " sig11_cpu_us=" + std::to_string(us_between(m_prof_qpc_freq, prof_qpc_copy11_end, prof_qpc_sig11_end)) +
                                     " enqueue_cpu_us=" + std::to_string(us_between(m_prof_qpc_freq, prof_qpc_sig11_end, prof_qpc_enqueue_end)) +
                                     " copy11_gpu_us=" + std::to_string(prof_copy11_gpu_us) +
                                     " exec12_cpu_us=" + std::to_string(m_prof_last_exec12_us.load(std::memory_order_relaxed)) +
                                     " present_cpu_us=" + std::to_string(m_prof_last_present_us.load(std::memory_order_relaxed)) +
                                     " copy12_gpu_us=" + std::to_string(m_prof_last_copy12_gpu_us.load(std::memory_order_relaxed)) +
                                     " wait_v2_hits=" + std::to_string(m_prof_wait_v2_hits) +
                                     " wait_slot_hits=" + std::to_string(m_prof_wait_slot_hits.load(std::memory_order_relaxed)) +
                                     " inflight=" + std::to_string(inflight_now));
                        }
                        m_prof_wait_v2_hits = 0;
                        m_prof_wait_slot_hits.store(0, std::memory_order_relaxed);
                    }
#endif
                }
                return S_OK;
            }

            void destroy_locked()
            {
                stop_present_thread_locked();
                (void)wait_idle_locked();
                release_backbuffers_locked();
                if (m_real_sc)
                {
                    m_real_sc->SetFullscreenState(FALSE, nullptr);
                    m_real_sc.Reset();
                }
                m_present_queue.Reset();
                m_d12_dev.Reset();
                for (CmdSlot &slot : m_slots)
                {
                    slot.list.Reset();
                    slot.allocator.Reset();
                    if (slot.event != nullptr)
                    {
                        CloseHandle(slot.event);
                        slot.event = nullptr;
                    }
                    slot.fence_value = 0;
                }
                m_fence11_d11.Reset();
                m_fence12_d11.Reset();
                m_fence11_d12.Reset();
                m_fence12_d12.Reset();
                m_d11_fence_val = 0;
                m_d12_fence_val = 0;
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
                m_d12_ts_readback.Reset();
                m_d12_ts_heap.Reset();
                m_d11_ts_end.Reset();
                m_d11_ts_begin.Reset();
                m_d11_ts_disjoint.Reset();
                m_d11_ts_inflight = false;
                m_d12_ts_inflight = false;
#endif
                m_d11_ctx4.Reset();
                m_d11_ctx.Reset();
                m_d11_dev5.Reset();
                m_d11_dev.Reset();
                if (m_idle_event != nullptr)
                {
                    CloseHandle(m_idle_event);
                    m_idle_event = nullptr;
                }
                if (m_v1_event != nullptr)
                {
                    CloseHandle(m_v1_event);
                    m_v1_event = nullptr;
                }
                if (m_stop_event != nullptr)
                {
                    CloseHandle(m_stop_event);
                    m_stop_event = nullptr;
                }
            }

            std::atomic<ULONG> m_ref { 1 };
            std::mutex m_mutex;
            ComPtr<ID3D11Device> m_d11_dev;
            ComPtr<ID3D11Device5> m_d11_dev5;
            ComPtr<ID3D11DeviceContext> m_d11_ctx;
            ComPtr<ID3D11DeviceContext4> m_d11_ctx4;
            ComPtr<ID3D12Device> m_d12_dev;
            ComPtr<ID3D12CommandQueue> m_present_queue;
            ComPtr<IDXGISwapChain4> m_real_sc;
            std::vector<ComPtr<ID3D12Resource>> m_real_bbs;
            ComPtr<ID3D11Texture2D> m_bb_d11;
            std::array<SharedFrameSlot, 4> m_ring {};
            std::uint32_t m_ring_cursor = 0;
            std::uint32_t m_present_log_count = 0;
            int m_last_logged_color_space = -1;
            ComPtr<ID3D12Fence> m_fence12_d11;
            ComPtr<ID3D11Fence> m_fence11_d11;
            UINT64 m_d11_fence_val = 0;
            ComPtr<ID3D12Fence> m_fence12_d12;
            ComPtr<ID3D11Fence> m_fence11_d12;
            UINT64 m_d12_fence_val = 0;
            HANDLE m_idle_event = nullptr;
            std::array<CmdSlot, 4> m_slots {};
            std::uint32_t m_cursor = 0;
            DXGI_SWAP_CHAIN_DESC1 m_game_desc1 {};
            HWND m_hwnd = nullptr;
            bool m_allow_tearing = false;
            std::atomic<bool> m_fullscreen { false };
            CreateCallbacks m_cb {};
            static constexpr std::size_t k_max_pending_presents = 2;
            std::mutex m_queue_mutex;
            std::condition_variable m_worker_cv;
            std::condition_variable m_space_cv;
            std::deque<PresentJob> m_present_jobs;
            bool m_worker_busy = false;
            std::atomic<bool> m_worker_stop { false };
            HANDLE m_worker_thread = nullptr;
            HANDLE m_v1_event = nullptr;
            HANDLE m_stop_event = nullptr;
            std::atomic<HRESULT> m_last_present_hr { S_OK };
#if defined(DX11FSRBRIDGE_ENABLE_DIAGNOSTICS)
            // 2026-12-20：Diag 1/256 帧采样剖析（Release 构型不展开，零开销）。
            ComPtr<ID3D11Query> m_d11_ts_disjoint;
            ComPtr<ID3D11Query> m_d11_ts_begin;
            ComPtr<ID3D11Query> m_d11_ts_end;
            bool m_d11_ts_inflight = false;
            ComPtr<ID3D12QueryHeap> m_d12_ts_heap;
            ComPtr<ID3D12Resource> m_d12_ts_readback;
            UINT64 m_d12_ts_freq = 0;
            bool m_d12_ts_inflight = false;
            UINT64 m_prof_present_count = 0;
            UINT64 m_prof_qpc_freq = 0;
            UINT64 m_prof_prev_qpc = 0;
            std::uint32_t m_prof_wait_v2_hits = 0;
            std::atomic<std::uint32_t> m_prof_wait_slot_hits { 0 };
            UINT64 m_prof_last_d12_ts_v2 = 0;
            std::atomic<long long> m_prof_last_exec12_us { -1 };
            std::atomic<long long> m_prof_last_present_us { -1 };
            std::atomic<long long> m_prof_last_copy12_gpu_us { -1 };
            std::atomic<long long> m_prof_last_wait_v1_us { -1 };
#endif
        };
    }

    HRESULT create_swap_chain_for_hwnd(
        IDXGIFactory2 *factory,
        OrigCreateSwapChainForHwndFn orig_create_fn,
        ID3D11Device *d11_device,
        HWND hwnd,
        const DXGI_SWAP_CHAIN_DESC1 *req_desc,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreen_desc,
        IDXGIOutput *restrict_to_output,
        const CreateCallbacks &callbacks,
        CreateResult &out)
    {
        out.proxy_swapchain = nullptr;
        out.d12_device = nullptr;
        if (d11_device == nullptr || hwnd == nullptr || req_desc == nullptr)
            return E_INVALIDARG;

        SwapChainProxy *proxy = new (std::nothrow) SwapChainProxy();
        if (proxy == nullptr)
            return E_OUTOFMEMORY;

        HRESULT hr = proxy->init(factory, orig_create_fn, d11_device, hwnd,
                                 req_desc, fullscreen_desc, restrict_to_output, callbacks);
        if (FAILED(hr))
        {
            proxy->Release();
            return hr;
        }
        // 借出 IDXGISwapChain1*（持有代理的 1 份引用）以及内部 D3D12 设备（AddRef 保护）。
        ID3D12Device *d12 = proxy->d12_device_borrowed();
        if (d12 != nullptr)
            d12->AddRef();
        out.d12_device = d12;
        out.proxy_swapchain = static_cast<IDXGISwapChain1 *>(proxy);
        return S_OK;
    }
}
