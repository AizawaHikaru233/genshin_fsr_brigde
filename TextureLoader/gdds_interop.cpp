// SPDX-License-Identifier: GPL-3.0-or-later
// gdds_interop.cpp — GDDS DirectStorage GPU 解压互操作层实现
//
// TextureLoader is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// 链路（对齐作者 GDDS 加载器反汇编，GPU 实测通过）：
//   GDDS 解析 → D3D11 SHARED_NTHANDLE 纹理 → D3D12 OpenSharedHandle（同 GPU 别名）
//   → DirectStorage TEXTURE_REGION 逐流（GDeflate GPU 解压直写，每流 ≤8MB）
//   → 共享 fence（D3D12 Signal → D3D11 Wait）→ 替换纹理就绪
//
// GDDS 多子流格式（作者加载器反汇编破解——关键差异，旧实现只加载第一条流，
// 导致 4096² 纹理只有一半数据 → 模糊/颜色异常）：
//   @124  u32 = 子流数量 N
//   @148  N × 16B 记录 { u64 流文件偏移, u32 压缩大小, u32 未压缩大小 }
//   每条流 = 独立 GDeflate TileStream（04 FB 头），未压缩 ≤8MB
//   Σ各流未压缩 = 纹理全尺寸（4096² BC3=2×8MB；16384² BC1=16×8MB）
//   逐流独立 TEXTURE_REGION 请求 → 单请求未压缩 ≤8MB，天然规避 DS
//   单请求 32MB 上限（8192/16384 大纹理不再跳过）。
//
// 关键坑（Phase 1 已解决）：
//   - 队列 qd.Device 必须设（否则 E_DSTORAGE_INVALID_DESTINATION_TYPE 0x89240040）
//   - 跨 API 同步用共享 fence（D3D12 Signal → D3D11 ID3D11DeviceContext4::Wait）

#include "gdds_interop.h"

#include "log.h" // tloader::log_write（debug_log 同时写 TextureLoader.log）

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <dstorage.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace tloader_gdds
{

namespace
{

void debug_log(const char *msg, HRESULT hr = S_OK); // 前向声明（定义在下方；带默认参数）

// ---- 动态加载 dstorage.dll（不静态链接——注入场景依赖搜索坑）----
// LoadLibrary(TextureLoader.dll) 时 Windows 按 exe/系统目录搜依赖，不包含
// payload\TextureLoader\——静态链接 dstorage.lib 会让整个 DLL 加载失败
// (err=126)。改为运行时按 TextureLoader.dll 同目录绝对路径加载 +
// GetProcAddress 解析 DStorageGetFactory（COM 接口方法走 vtable 无需导入）。
typedef HRESULT(WINAPI *DStorageGetFactoryFn)(REFIID riid, void **ppv);
DStorageGetFactoryFn g_pfn_get_factory = nullptr;
HMODULE g_h_dstorage = nullptr;

bool LoadDstorageRuntime()
{
    if (g_pfn_get_factory != nullptr)
        return true;

    // TextureLoader.dll 同目录
    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(GetModuleHandleW(L"TextureLoader.dll"), self, MAX_PATH);
    wchar_t *slash = wcsrchr(self, L'\\');
    if (!slash)
        return false;
    *slash = L'\0';
    std::wstring dir = self;

    // 先加载 dstoragecore.dll（dstorage.dll 的依赖），再加载 dstorage.dll
    HMODULE h_core = LoadLibraryW((dir + L"\\dstoragecore.dll").c_str());
    if (h_core != nullptr)
        g_h_dstorage = h_core; // 保持句柄存活（core 由 dstorage 持有引用）
    HMODULE h_main = LoadLibraryW((dir + L"\\dstorage.dll").c_str());
    if (h_main == nullptr)
    {
        debug_log("LoadLibrary dstorage.dll failed", HRESULT_FROM_WIN32(GetLastError()));
        return false;
    }
    g_h_dstorage = h_main;
    g_pfn_get_factory = reinterpret_cast<DStorageGetFactoryFn>(
        reinterpret_cast<void *>(GetProcAddress(h_main, "DStorageGetFactory")));
    if (g_pfn_get_factory == nullptr)
    {
        debug_log("GetProcAddress DStorageGetFactory failed");
        return false;
    }
    return true;
}

void UnloadDstorageRuntime()
{
    if (g_h_dstorage != nullptr)
    {
        FreeLibrary(g_h_dstorage);
        g_h_dstorage = nullptr;
    }
    g_pfn_get_factory = nullptr;
}

std::mutex g_mutex;
// ⚠️ 这两个状态位必须用**原子**，不能靠 g_mutex 保护：
// TextureLoader.cpp 的 EnqueueLoad() 在**渲染线程**上调用 Failed()（纹理创建钩子路径），
// 而 g_mutex 会被异步加载线程在 LoadGddsTexture 内长期持有（含 DS 等待与 500ms 忙等，
// 最坏数十秒）。若 Failed() 取该锁，渲染线程就会被堵住数十秒。
// 这两个位只在 Initialize/Shutdown 里改（低频），用 atomic 读取是零成本的正确做法。
std::atomic<bool> g_initialized{false};
std::atomic<bool> g_init_failed{false}; // 终态：初始化失败后不再重试（GDDS 不可用，不影响 DDS）

ID3D11Device *g_game_device = nullptr;

// 自建同适配器 D3D12 设备（唯一——多实例合法但此处单设备足够）
ComPtr<ID3D12Device> g_d12dev;

// DirectStorage
ComPtr<IDStorageFactory> g_ds_factory;
ComPtr<IDStorageQueue> g_ds_queue;
ComPtr<IDStorageQueue1> g_ds_queue1; // 首次加载时缓存，避免每张 GDDS 重复 QueryInterface
HANDLE g_done_event = nullptr;       // 复用完成事件；仅在加载超时（请求仍飞行）时弃用并换新

// 共享 fence（D3D12 Signal → D3D11 Wait）
ComPtr<ID3D12Fence> g_shared_fence;
ComPtr<ID3D11Fence> g_shared_fence11;
std::atomic<UINT64> g_fence_value{ 0 };
std::mutex g_signal_mutex; // 序列化 Signal+完成值轮询，保证 fence 值单调发布
ComPtr<ID3D12CommandQueue> g_signal_queue; // 专用 COPY 队列（Signal 用）
// FreeLibrary 卸载时由 TextureLoader 置位：让流水线 Finish 的等待尽快放弃并保活仍在飞行的请求。
std::atomic<bool> g_abort_waits{ false };

void debug_log(const char *msg, HRESULT hr)
{
    // log_level>=1 才写 GDDS 细节（0=仅关键日志）；错误（hr 失败）总是记录
    if (::tloader::g_log_level < 1 && SUCCEEDED(hr))
        return;
    char line[256];
    if (FAILED(hr))
        std::snprintf(line, sizeof(line), "[gdds] %s (hr=0x%08X)\n", msg, (unsigned)hr);
    else
        std::snprintf(line, sizeof(line), "[gdds] %s\n", msg);
    OutputDebugStringA(line);
    fputs(line, stderr);
    // 同时写入 TextureLoader.log（line 已含 "[gdds] " 前缀，log_write 不再重复加）
    wchar_t wline[320];
    MultiByteToWideChar(CP_UTF8, 0, line, -1, wline, 320);
    ::tloader::log_write(L"%ls", wline);
}

// ---- GDDS 解析（多子流格式，作者加载器反汇编对齐）----
struct GddsStream
{
    uint64_t offset = 0;   // 流在文件中的绝对偏移
    uint32_t compressed = 0;   // 压缩数据大小（字节）
    uint32_t uncompressed = 0; // 该流解压后大小（字节）
};

struct GddsInfo
{
    UINT width = 0, height = 0, mips = 1, array = 1;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    std::vector<GddsStream> streams; // 子流表（记录数组 @148）
    uint64_t total_uncompressed = 0; // Σ各流未压缩 = 纹理全尺寸
};

bool ParseGdds(const std::vector<uint8_t> &data, GddsInfo &out)
{
    if (data.size() < 200 || memcmp(data.data(), "GDDS", 4) != 0)
        return false;
    const uint8_t *dds = data.data() + 4;
    out.height = *(uint32_t *)(dds + 8);
    out.width = *(uint32_t *)(dds + 12);
    out.mips = *(uint32_t *)(dds + 24);
    const uint8_t *dxt = data.data() + 128;
    out.format = (DXGI_FORMAT) * (uint32_t *)dxt;
    out.array = *(uint32_t *)(dxt + 12);

    // 子流数量：DDS_HEADER 尾部 dwReserved2（@124）
    const uint32_t stream_count = *(uint32_t *)(data.data() + 124);
    if (stream_count == 0 || stream_count > 64)
        return false;
    const size_t need = 148 + (size_t)stream_count * 16;
    if (data.size() < need)
        return false;

    out.streams.clear();
    out.total_uncompressed = 0;
    const size_t records_end = 148 + (size_t)stream_count * 16;
    for (uint32_t i = 0; i < stream_count; i++)
    {
        const uint8_t *rec = data.data() + 148 + (size_t)i * 16;
        GddsStream s;
        s.offset = *(uint64_t *)(rec + 0);
        s.compressed = *(uint32_t *)(rec + 8);
        s.uncompressed = *(uint32_t *)(rec + 12);
        // 记录区之后才是流数据；流偏移不能落在记录区内。
        if (s.offset < records_end || s.compressed == 0 || s.uncompressed == 0)
            return false;
        // 仅当流偏移落在已读头部缓冲内才校验 GDeflate magic（04 FB）——
        // 大纹理后段流的偏移远超 4096 头缓冲（如 Gorou 流1 @1281176），
        // 不能越界读取；其余流信任记录表（作者加载器同样只读记录数组）。
        if (s.offset + 2 <= data.size() &&
            (data[s.offset] != 0x04 || data[s.offset + 1] != 0xFB))
        {
            return false;
        }
        out.streams.push_back(s);
        out.total_uncompressed += s.uncompressed;
    }
    return true;
}

std::vector<uint8_t> ReadFileHeader(const wchar_t *path, size_t want, uint64_t *file_size_out)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return {};
    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    if (file_size_out)
        *file_size_out = (uint64_t)sz.QuadPart;
    size_t to_read = sz.QuadPart < (LONGLONG)want ? (size_t)sz.QuadPart : want;
    std::vector<uint8_t> buf(to_read);
    DWORD got = 0;
    if (!ReadFile(h, buf.data(), (DWORD)to_read, &got, nullptr))
        got = 0;
    CloseHandle(h);
    buf.resize(got);
    return buf;
}

// 块压缩格式判定（BC 格式行距按“块行”计，region 像素坐标需 ×4）
bool IsBlockCompressed(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM:
    case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_TYPELESS: case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM: case DXGI_FORMAT_BC7_UNORM_SRGB:
        return true;
    default:
        return false;
    }
}

// 创建 SHARED_NTHANDLE 替换纹理 + D3D12 别名（Phase 1 实测链路）
// 格式：用 GDDS 文件头格式（Phase 1 实测；SRGB 变体映射曾尝试——若游戏按
// UNORM 采样会变暗，日志记录实际视图格式后再定方案）。
bool CreateReplacementTexture(const GddsInfo &info, ComPtr<ID3D11Texture2D> &d11,
                              ComPtr<ID3D12Resource> &d12)
{
    D3D11_TEXTURE2D_DESC d{};
    d.Width = info.width;
    d.Height = info.height;
    // GDDS 只含 mip0（Phase 1 验证文件 mips=1）；强制单 mip，避免
    // 多 mip 纹理的 1+ 级未初始化垃圾被采样（黑/花屏甚至驱动异常）。
    d.MipLevels = 1;
    d.ArraySize = 1; // 仅支持单切片（TEXTURE_REGION 只填 subresource 0）
    d.Format = info.format;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    if (FAILED(g_game_device->CreateTexture2D(&d, nullptr, &d11)))
        return false;
    ComPtr<IDXGIResource1> r1;
    if (FAILED(d11.As(&r1)))
        return false;
    HANDLE h = nullptr;
    // 权限说明（曾有建议收窄为最小权限）：此处保留 GENERIC_ALL 是**有意为之**。
    // 该句柄只在同一进程内被紧接着的 OpenSharedHandle 消费，随即 CloseHandle，
    // 不跨进程、不落盘，因此不构成权限放大面；而 D3D12 侧对 NT 共享纹理的实际
    // 需求权限依驱动与资源用途而定，收窄到 D3D12_RESOURCE_STATE_* 对应位需要
    // 实机验证每种用途——权限不足会让 OpenSharedHandle 直接失败，表现为
    // "替换纹理全部创建失败"（静默退化），代价远高于收益。
    if (FAILED(r1->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &h)))
        return false;
    HRESULT hr = g_d12dev->OpenSharedHandle(h, IID_PPV_ARGS(&d12));
    CloseHandle(h);
    return SUCCEEDED(hr) && d12 != nullptr;
}

// DS 队列完成 → Signal 共享 fence（D3D12 COPY 队列，不占渲染路径）。
// 重要：Signal 只是提交（异步），必须等待 GPU 真正执行完再返回——否则渲染线程
// 绑定替换纹理时 ctx4->Wait(fence) 会阻塞等待 Signal 执行（N 卡笔记本混合显卡
// 上曾导致游戏永久卡死）。等待上限 ~500ms，超时仅告警（渲染线程 Wait 前还有
// GetCompletedValue 快速路径兜底，见 WaitOnRenderThread）。
// 2026-12-23：流水线完成线程与同步加载线程都可能调用本函数；用 g_signal_mutex
// 序列化「取递增 fence 值 + Signal + 轮询」，g_fence_value 用原子维护，避免非原子
// 读写与并发 Signal 的次序颠倒。返回值由调用方保存，不再事后再读全局值。
UINT64 SignalSharedFence()
{
    std::lock_guard<std::mutex> lock(g_signal_mutex);
    if (!g_signal_queue || !g_shared_fence)
        return 0;
    const UINT64 value = g_fence_value.fetch_add(1, std::memory_order_acq_rel) + 1;
    g_signal_queue->Signal(g_shared_fence.Get(), value);
    // 2026-12-22：原实现未完成即 Sleep(10)，高清 GDDS 连续加载时即便信号只晚到几十微秒，
    // 每张也可能平白多等一个约 10ms 的调度节拍（同步模式下全压在渲染线程）。
    // 先短旋，再让出时间片，最后才退回毫秒睡眠；总等待上限仍约 500ms。
    for (int spin = 0; spin < 64; ++spin) {
        if (g_shared_fence->GetCompletedValue() >= value)
            return value;
        YieldProcessor();
    }
    for (int yield = 0; yield < 256; ++yield) {
        if (g_shared_fence->GetCompletedValue() >= value)
            return value;
        SwitchToThread();
    }
    for (int i = 0; i < 500; ++i) {
        if (g_shared_fence->GetCompletedValue() >= value)
            return value;
        Sleep(1);
    }
    debug_log("SignalSharedFence: GPU did not complete signal within 500ms");
    return value;
}

} // namespace (anonymous 内部实现)

// 2026-12-22：流水线作业。Begin 在渲染线程提交后立刻返回；Finish 由独立后台线程等待，
// 多个作业可同时在 DirectStorage/GPU 中飞行。事件每作业独立，超时只弃用该事件。
struct GddsJob
{
    std::wstring path;
    ComPtr<ID3D11Texture2D> d11;
    ComPtr<ID3D12Resource> d12;
    ComPtr<IDStorageFile> ds_file;
    HANDLE done_event = nullptr;
    TextureLoadResult result;
    std::atomic<int> state { 0 }; // 0=等待 1=成功 2=失败
};

bool Initialize(ID3D11Device *game_device)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_initialized.load(std::memory_order_acquire))
        return true;
    if (g_init_failed.load(std::memory_order_acquire))
        return false; // 终态：之前失败过，不再重复初始化
    if (!game_device)
        return false;
    g_game_device = game_device;

    // 1. 同适配器 D3D12 设备（共享纹理互操作必需同一 LUID）
    {
        ComPtr<IDXGIDevice> dxgi_dev;
        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(game_device->QueryInterface(IID_PPV_ARGS(&dxgi_dev))) ||
            FAILED(dxgi_dev->GetAdapter(&adapter)))
        {
            debug_log("get adapter failed");
            g_init_failed.store(true, std::memory_order_release);
            return false;
        }
        if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0,
                                     IID_PPV_ARGS(&g_d12dev))))
        {
            debug_log("D3D12CreateDevice failed");
            g_init_failed.store(true, std::memory_order_release);
            return false;
        }
    }

    // 2. DirectStorage 工厂 + 队列（qd.Device 必须设——GPU 解压目标）
    {
        if (!LoadDstorageRuntime() || g_pfn_get_factory == nullptr)
        {
            debug_log("DStorageGetFactory unavailable (dstorage.dll not loaded)");
            g_init_failed.store(true, std::memory_order_release);
            return false;
        }
        if (FAILED(g_pfn_get_factory(IID_PPV_ARGS(&g_ds_factory))))
        {
            debug_log("DStorageGetFactory failed (dstorage.dll missing?)");
            g_init_failed.store(true, std::memory_order_release);
            return false;
        }
        DSTORAGE_QUEUE_DESC qd = {};
        qd.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        qd.Capacity = DSTORAGE_MIN_QUEUE_CAPACITY;
        qd.Priority = DSTORAGE_PRIORITY_NORMAL;
        qd.Name = "gdds-tloader";
        qd.Device = g_d12dev.Get(); // REQUIRED for GPU decompression
        if (FAILED(g_ds_factory->CreateQueue(&qd, IID_PPV_ARGS(&g_ds_queue))))
        {
            debug_log("CreateQueue failed");
            g_init_failed.store(true, std::memory_order_release);
            return false;
        }
        // 队列扩展接口与完成事件都是设备生命周期资源：初始化一次，之后每张 GDDS 复用。
        if (FAILED(g_ds_queue.As(&g_ds_queue1)) || !g_ds_queue1)
        {
            debug_log("IDStorageQueue1 unavailable");
            g_init_failed.store(true, std::memory_order_release);
            return false;
        }
    }

    // 3. 共享 fence（D3D12 Signal → D3D11 Wait）
    {
        if (FAILED(g_d12dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED,
                                         IID_PPV_ARGS(&g_shared_fence))))
        {
            debug_log("CreateFence shared failed");
            g_init_failed.store(true, std::memory_order_release);
            return false;
        }
        HANDLE fh = nullptr;
        if (FAILED(g_d12dev->CreateSharedHandle(g_shared_fence.Get(), nullptr,
                                                GENERIC_ALL, nullptr, &fh)))
        {
            debug_log("fence CreateSharedHandle failed");
            g_init_failed.store(true, std::memory_order_release);
            return false;
        }
        ComPtr<ID3D11Device5> d11v5;
        if (FAILED(game_device->QueryInterface(IID_PPV_ARGS(&d11v5))) ||
            FAILED(d11v5->OpenSharedFence(fh, IID_PPV_ARGS(&g_shared_fence11))))
        {
            CloseHandle(fh);
            debug_log("D3D11 OpenSharedFence failed");
            g_init_failed.store(true, std::memory_order_release);
            return false;
        }
        CloseHandle(fh);
    }

    // 4. 专用 COPY 队列（Signal 共享 fence）
    {
        D3D12_COMMAND_QUEUE_DESC cqd = {};
        cqd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
        if (FAILED(g_d12dev->CreateCommandQueue(&cqd, IID_PPV_ARGS(&g_signal_queue))))
        {
            debug_log("create signal queue failed");
            g_init_failed.store(true, std::memory_order_release);
            return false;
        }
    }

    g_done_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_done_event)
    {
        debug_log("CreateEvent for GDDS completion failed");
        g_init_failed.store(true, std::memory_order_release);
        return false;
    }
    g_abort_waits.store(false, std::memory_order_release);
    g_initialized.store(true, std::memory_order_release);
    debug_log("GDDS interop initialized (self D3D12 + DirectStorage)");
    return true;
}

ID3D11Texture2D *LoadGddsTexture(const wchar_t *gdds_path, uint64_t *out_ready_fence,
                                 bool *out_skipped)
{
    if (out_skipped)
        *out_skipped = false; // 默认非跳过；仅 max_texture_side 分支置 true
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_initialized.load(std::memory_order_acquire) || !g_ds_queue)
        return nullptr;

    // 1. 读头 + 解析 GDDS（多子流：流数 @124，记录数组 @148）
    const auto header = ReadFileHeader(gdds_path, 4096, nullptr);
    GddsInfo info;
    if (!ParseGdds(header, info))
    {
        debug_log("not GDDS / parse failed");
        return nullptr;
    }

    // 仅支持单 mip + 单数组切片：GDDS 若含多子资源（mips>1/array>1），
    // 其子流映射规则不同（按子资源而非行条带），后续再实现。
    if (info.mips != 1 || info.array != 1)
    {
        debug_log("unsupported GDDS (mips/array != 1)");
        return nullptr;
    }

    // 可调上限：max_texture_side>0 时跳过超大纹理（保留原版，避免显存压力）
    if (::tloader::g_max_texture_side > 0 &&
        ((int)info.width > ::tloader::g_max_texture_side ||
         (int)info.height > ::tloader::g_max_texture_side))
    {
        if (out_skipped)
            *out_skipped = true;
        char big[256];
        std::snprintf(big, sizeof(big), "skip GDDS over max_texture_side %ux%u (>%d)",
                      info.width, info.height, ::tloader::g_max_texture_side);
        debug_log(big);
        return nullptr;
    }

    // 2. 替换纹理（SHARED_NTHANDLE）+ D3D12 别名
    ComPtr<ID3D11Texture2D> d11;
    ComPtr<ID3D12Resource> d12;
    if (!CreateReplacementTexture(info, d11, d12))
    {
        debug_log("create replacement texture failed");
        return nullptr;
    }

    // 3. DS 打开 GDDS 文件
    ComPtr<IDStorageFile> ds_file;
    if (FAILED(g_ds_factory->OpenFile(gdds_path, IID_PPV_ARGS(&ds_file))))
    {
        debug_log("OpenFile failed");
        return nullptr;
    }

    // 4. 逐流 EnqueueRequest（作者加载器同款：每流独立 TEXTURE_REGION）。
    //    每条流未压缩 ≤8MB → 单请求远低于 DS 32MB 上限，8192/16384 纹理
    //    无需跳过（旧实现单请求 64MB 报 REQUEST_TOO_LARGE 被跳过）。
    //    流按未压缩字节量连续切分纹理行带：region.top/bottom 由累计
    //    未压缩字节 ÷ 行距换算（块压缩格式 ×4 像素/块行）。
    //
    //    注意：q1 As() 必须在入队之前完成——入队后任何提前返回都会在 DS
    //    请求仍飞行时释放 d12（驱动 UAF，快速切换角色崩溃现场 amdxx64）。
    IDStorageQueue1 *q1 = g_ds_queue1.Get();
    if (!q1)
        return nullptr;

    D3D12_RESOURCE_DESC texdesc = d12->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total_bytes = 0;
    g_d12dev->GetCopyableFootprints(&texdesc, 0, 1, 0, &fp, nullptr, nullptr, &total_bytes);

    // 校验：Σ各流未压缩 == 纹理 footprint（防止记录表与纹理不匹配）
    if (info.total_uncompressed != total_bytes)
    {
        char bad[256];
        std::snprintf(bad, sizeof(bad),
                      "GDDS stream sum mismatch: sum=%llu footprint=%llu (%ux%u fmt=%d n=%zu)",
                      (unsigned long long)info.total_uncompressed,
                      (unsigned long long)total_bytes,
                      info.width, info.height, (int)info.format, info.streams.size());
        debug_log(bad);
        return nullptr;
    }

    const UINT64 row_pitch = fp.Footprint.RowPitch;      // 每块行字节（BC 格式=块行）
    const UINT block_h = IsBlockCompressed(info.format) ? 4u : 1u; // 像素/块行
    if (row_pitch == 0 || info.total_uncompressed % row_pitch != 0)
    {
        char bad2[256];
        std::snprintf(bad2, sizeof(bad2),
                      "GDDS row-pitch mismatch: rowPitch=%llu total=%llu (%ux%u)",
                      (unsigned long long)row_pitch,
                      (unsigned long long)info.total_uncompressed,
                      info.width, info.height);
        debug_log(bad2);
        return nullptr;
    }
    uint64_t acc = 0;
    for (size_t i = 0; i < info.streams.size(); i++)
    {
        const GddsStream &s = info.streams[i];
        const uint64_t rows = s.uncompressed / (row_pitch ? row_pitch : 1);
        const UINT top_px = (UINT)((acc / (row_pitch ? row_pitch : 1)) * block_h);
        const UINT bot_px = (UINT)(((acc + s.uncompressed) / (row_pitch ? row_pitch : 1)) * block_h);

        DSTORAGE_REQUEST req = {};
        req.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        req.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_TEXTURE_REGION;
        req.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_GDEFLATE;
        req.Source.File.Source = ds_file.Get();
        req.Source.File.Offset = (UINT32)s.offset;
        req.Source.File.Size = s.compressed;
        req.Destination.Texture.Resource = d12.Get();
        req.Destination.Texture.SubresourceIndex = 0;
        req.Destination.Texture.Region = {0, top_px, 0, info.width, bot_px, 1};
        req.UncompressedSize = s.uncompressed; // 该流解压后大小（≤8MB）

        g_ds_queue->EnqueueRequest(&req);
        acc += s.uncompressed;
    }

    if (!g_done_event)
    {
        g_done_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!g_done_event)
            return nullptr;
    }
    ResetEvent(g_done_event);
    q1->EnqueueSetEvent(g_done_event);
    g_ds_queue->Submit();
    DWORD wr = WaitForSingleObject(g_done_event, 30000);
    if (wr != WAIT_OBJECT_0)
    {
        // 超时：DS 请求可能仍在飞行——绝不能在此释放 d11/d12（驱动 UAF），
        // 也不能复用/关闭这个事件（旧请求完成时仍会写它）；弃用并让下次加载新建。
        g_done_event = nullptr;
        // 僵尸保活：把对象挂到静态列表，直到进程退出才释放（请求终将完成）。
        static std::mutex zombie_mx;
        static std::vector<ComPtr<ID3D11Texture2D>> zombie_tex;
        static std::vector<ComPtr<ID3D12Resource>> zombie_res;
        {
            std::lock_guard<std::mutex> lk(zombie_mx);
            zombie_tex.push_back(d11);
            zombie_res.push_back(d12);
        }
        debug_log("DS wait timeout (texture zombie-kept)");
        return nullptr;
    }
    HANDLE errEvt = g_ds_queue->GetErrorEvent();
    if (errEvt && WaitForSingleObject(errEvt, 0) == WAIT_OBJECT_0)
    {
        DSTORAGE_ERROR_RECORD rec = {};
        g_ds_queue->RetrieveErrorRecord(&rec);
        // 记录文件上下文，定位超限/异常文件
        char ctx[512];
        std::snprintf(ctx, sizeof(ctx),
                      "DS ERROR file=%ls %ux%u mips=%u arr=%u fmt=%d streams=%zu sum=%llu",
                      gdds_path, info.width, info.height, info.mips, info.array,
                      (int)info.format, info.streams.size(),
                      (unsigned long long)info.total_uncompressed);
        debug_log(ctx, rec.FirstFailure.HResult);
        return nullptr;
    }

    // 5. Signal 共享 fence（D3D12 COPY 队列）——GPU 侧完成标记。
    //    不做显式 resource barrier：DirectStorage 的 TEXTURE_REGION 由驱动
    //    内部管理目标状态，且 barrier 的 allocator 生命周期在异步加载线程
    //    中释放会与 GPU 执行竞争（曾导致 ntdll 崩溃）。D3D11 侧共享纹理
    //    由渲染线程 WaitOnRenderThread 建立读写可见性（Phase 1 已验证）。
    const UINT64 ready_fence = SignalSharedFence();
    if (out_ready_fence != nullptr)
        *out_ready_fence = ready_fence;

    d11.Get()->AddRef();
    return d11.Get();
}

void WaitOnRenderThread(ID3D11DeviceContext *immediate_ctx, uint64_t fence_value)
{
    // 渲染线程专用：立即上下文 Wait 与游戏提交串行，无竞态。
    // DS 完成事件已保证 GPU 写入完成——此处通常立即返回（fence 已 Signal）。
    // 快速路径：fence 已完成则跳过 Wait（D3D12 fence CPU 查询，零成本）——
    // 即便 SignalSharedFence 超时未确认，渲染线程也绝不阻塞（防 N 卡卡死）。
    if (g_shared_fence != nullptr &&
        g_shared_fence->GetCompletedValue() >= fence_value)
        return;
    ComPtr<ID3D11DeviceContext4> ctx4;
    if (immediate_ctx != nullptr && SUCCEEDED(immediate_ctx->QueryInterface(IID_PPV_ARGS(&ctx4))))
    {
        if (g_shared_fence11 != nullptr)
            ctx4->Wait(g_shared_fence11.Get(), fence_value);
    }
}

void Shutdown()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_initialized.load(std::memory_order_acquire))
        return;
    if (g_done_event)
    {
        CloseHandle(g_done_event);
        g_done_event = nullptr;
    }
    g_signal_queue.Reset();
    g_shared_fence11.Reset();
    g_shared_fence.Reset();
    g_ds_queue1.Reset();
    g_ds_queue.Reset();
    g_ds_factory.Reset();
    g_d12dev.Reset();
    g_game_device = nullptr;
    g_initialized.store(false, std::memory_order_release);
    UnloadDstorageRuntime(); // 释放动态加载的 dstorage.dll
    debug_log("GDDS interop shutdown");
}

// ⚠️ 这两个查询**绝不能取 g_mutex**：Failed() 由 TextureLoader.cpp 的 EnqueueLoad()
// 在**渲染线程**上调用，而 g_mutex 会被异步加载线程在 LoadGddsTexture 内长期持有
// （含 DS 等待与 500ms 忙等，最坏数十秒）→ 渲染线程被堵住数十秒。
// 两个状态位已是 atomic，直接读即可（零成本，无阻塞）。
void RequestAbortPendingWaits() noexcept
{
    g_abort_waits.store(true, std::memory_order_release);
}

void DetachGlobalsForUnload() noexcept
{
    (void)g_signal_queue.Detach();
    (void)g_shared_fence11.Detach();
    (void)g_shared_fence.Detach();
    (void)g_ds_queue1.Detach();
    (void)g_ds_queue.Detach();
    (void)g_ds_factory.Detach();
    (void)g_d12dev.Detach();
    g_game_device = nullptr;
    g_done_event = nullptr;
    g_initialized.store(false, std::memory_order_release);
}

bool Active()
{
    return g_initialized.load(std::memory_order_acquire);
}

bool Failed()
{
    return g_init_failed.load(std::memory_order_acquire);
}

// 2026-12-22：流水线第一阶段——只做头解析、共享纹理创建、DS 入队/提交，不等待完成。
GddsJob *BeginGddsLoad(const wchar_t *gdds_path, ID3D11Device *device, bool *out_skipped)
{
    if (out_skipped)
        *out_skipped = false;
    if (!gdds_path || !device)
        return nullptr;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_initialized.load(std::memory_order_acquire) || !g_ds_queue || !g_ds_queue1 ||
        !g_ds_factory || !g_d12dev || !g_signal_queue || !g_shared_fence)
        return nullptr;
    // 多设备防护：与同步入口 LoadGddsTextureEntry 同口径。GDDS 的共享纹理、DS 队列与
    // 共享 fence 全部绑定在首次初始化的 g_game_device 上，其他设备的请求必须拒绝，
    // 不能把旧设备创建的资源登记到另一个设备。
    if (!g_game_device || device != g_game_device)
    {
        char msg[192];
        std::snprintf(msg, sizeof(msg),
                      "reject pipeline GDDS load on mismatched device=%p (g_game_device=%p)",
                      static_cast<const void *>(device),
                      static_cast<const void *>(g_game_device));
        debug_log(msg);
        return nullptr;
    }

    const auto header = ReadFileHeader(gdds_path, 4096, nullptr);
    GddsInfo info;
    if (!ParseGdds(header, info))
    {
        debug_log("not GDDS / parse failed");
        return nullptr;
    }
    if (info.mips != 1 || info.array != 1)
    {
        debug_log("unsupported GDDS (mips/array != 1)");
        return nullptr;
    }
    if (::tloader::g_max_texture_side > 0 &&
        ((int)info.width > ::tloader::g_max_texture_side ||
         (int)info.height > ::tloader::g_max_texture_side))
    {
        if (out_skipped)
            *out_skipped = true;
        char big[256];
        std::snprintf(big, sizeof(big), "skip GDDS over max_texture_side %ux%u (>%d)",
                      info.width, info.height, ::tloader::g_max_texture_side);
        debug_log(big);
        return nullptr;
    }

    GddsJob *job = new (std::nothrow) GddsJob;
    if (!job)
        return nullptr;
    job->path = gdds_path;
    if (!CreateReplacementTexture(info, job->d11, job->d12))
    {
        debug_log("create replacement texture failed");
        delete job;
        return nullptr;
    }
    if (FAILED(g_ds_factory->OpenFile(gdds_path, IID_PPV_ARGS(&job->ds_file))))
    {
        debug_log("OpenFile failed");
        delete job;
        return nullptr;
    }

    D3D12_RESOURCE_DESC texdesc = job->d12->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp {};
    UINT64 total_bytes = 0;
    g_d12dev->GetCopyableFootprints(&texdesc, 0, 1, 0, &fp, nullptr, nullptr, &total_bytes);
    if (info.total_uncompressed != total_bytes)
    {
        debug_log("GDDS stream sum mismatch");
        delete job;
        return nullptr;
    }
    const UINT64 row_pitch = fp.Footprint.RowPitch;
    const UINT block_h = IsBlockCompressed(info.format) ? 4u : 1u;
    if (row_pitch == 0 || info.total_uncompressed % row_pitch != 0)
    {
        debug_log("GDDS row-pitch mismatch");
        delete job;
        return nullptr;
    }
    job->done_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!job->done_event)
    {
        delete job;
        return nullptr;
    }

    uint64_t acc = 0;
    for (size_t i = 0; i < info.streams.size(); i++)
    {
        const GddsStream &s = info.streams[i];
        const UINT top_px = (UINT)((acc / row_pitch) * block_h);
        const UINT bot_px = (UINT)(((acc + s.uncompressed) / row_pitch) * block_h);
        DSTORAGE_REQUEST req = {};
        req.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        req.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_TEXTURE_REGION;
        req.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_GDEFLATE;
        req.Source.File.Source = job->ds_file.Get();
        req.Source.File.Offset = (UINT32)s.offset;
        req.Source.File.Size = s.compressed;
        req.Destination.Texture.Resource = job->d12.Get();
        req.Destination.Texture.SubresourceIndex = 0;
        req.Destination.Texture.Region = {0, top_px, 0, info.width, bot_px, 1};
        req.UncompressedSize = s.uncompressed;
        g_ds_queue->EnqueueRequest(&req);
        acc += s.uncompressed;
    }
    g_ds_queue1->EnqueueSetEvent(job->done_event);
    g_ds_queue->Submit();
    return job;
}

// 第二阶段在后台线程执行：只等待/检查/Signal，不调用任何 D3D11 立即上下文方法。
// 2026-12-23：等待期间每 50ms 检查一次 g_abort_waits（FreeLibrary 卸载请求），避免
// DllMain 等 3s 超时后释放仍被本线程访问的 DStorage 全局对象；超时/中止均走僵尸保活。
// 注意：IDStorageQueue 的 ErrorEvent / RetrieveErrorRecord 是队列级而非请求级；最多
// 两张 GDDS 同时在途时，某张失败可能让随后完成的另一张也观察到同一错误事件（保守
// 失败，不会误用坏数据），首错记录不一定精确对应 job。这里只把当前 job 标记失败并
// 记录队列首错，不声称请求级归因。队列访问用 g_mutex 与 Begin 串行，fence 用原子值。
void FinishGddsLoad(GddsJob *job)
{
    if (!job)
        return;
    const ULONGLONG start_ms = GetTickCount64();
    bool completed = false;
    while (true)
    {
        const DWORD wr = WaitForSingleObject(job->done_event, 50);
        if (wr == WAIT_OBJECT_0)
        {
            completed = true;
            break;
        }
        if (g_abort_waits.load(std::memory_order_acquire) ||
            GetTickCount64() - start_ms >= 30000ull)
            break;
    }
    if (!completed)
    {
        static std::mutex zombie_mx;
        static std::vector<ComPtr<ID3D11Texture2D>> zombie_tex;
        static std::vector<ComPtr<ID3D12Resource>> zombie_res;
        {
            std::lock_guard<std::mutex> lk(zombie_mx);
            zombie_tex.push_back(job->d11);
            zombie_res.push_back(job->d12);
        }
        job->d11.Reset();
        job->d12.Reset();
        job->done_event = nullptr; // 请求仍可能写该事件：不能关闭/复用
        debug_log(g_abort_waits.load(std::memory_order_acquire)
                      ? "DS pipeline wait aborted at unload (texture zombie-kept)"
                      : "DS pipeline wait timeout (texture zombie-kept)");
        job->state.store(2, std::memory_order_release);
        return;
    }
    bool queue_error = false;
    DSTORAGE_ERROR_RECORD rec = {};
    {
        // 与渲染线程 Begin 的 EnqueueRequest/Submit 串行；只做瞬时队列检查，不等待完成。
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_initialized.load(std::memory_order_acquire) || !g_ds_queue)
        {
            debug_log("DS pipeline queue unavailable after wait");
            job->state.store(2, std::memory_order_release);
            return;
        }
        HANDLE errEvt = g_ds_queue->GetErrorEvent();
        if (errEvt && WaitForSingleObject(errEvt, 0) == WAIT_OBJECT_0)
        {
            g_ds_queue->RetrieveErrorRecord(&rec);
            queue_error = true;
        }
    }
    if (queue_error)
    {
        char ctx[256];
        std::snprintf(ctx, sizeof(ctx), "DS pipeline ERROR file=%ls", job->path.c_str());
        debug_log(ctx, rec.FirstFailure.HResult);
        job->state.store(2, std::memory_order_release);
        return;
    }
    const UINT64 ready_fence = SignalSharedFence();
    D3D11_TEXTURE2D_DESC td;
    job->d11->GetDesc(&td);
    job->result.texture = job->d11.Get();
    job->result.texture->AddRef();
    job->result.format = td.Format;
    job->result.width = td.Width;
    job->result.height = td.Height;
    job->result.array_size = td.ArraySize;
    job->result.mip_levels = td.MipLevels;
    job->result.ready_fence = ready_fence;
    job->state.store(1, std::memory_order_release);
}

int TakeGddsResult(GddsJob *job, TextureLoadResult *out)
{
    if (!job)
        return 2;
    const int st = job->state.load(std::memory_order_acquire);
    if (st == 1 && out)
    {
        *out = job->result;
        job->result.texture = nullptr; // 所有权转交
    }
    return st;
}

void DestroyGddsJob(GddsJob *job)
{
    if (!job)
        return;
    if (job->result.texture)
        job->result.texture->Release();
    if (job->done_event)
        CloseHandle(job->done_event);
    delete job;
}

// TextureLoaderFn 适配：统一加载器注册表入口。
// 与 DDS 路径完全隔离——GDDS 不可用（未初始化/初始化失败）时立即返回失败，
// 不抛异常、不阻塞、不重试；DDS 加载不受任何影响。
HRESULT LoadGddsTextureEntry(ID3D11Device *device, const wchar_t *path,
                             TextureLoadResult *out)
{
    if (!device || !path || !out)
        return E_INVALIDARG;
    out->texture = nullptr;
    out->skipped = false;

    // 惰性初始化：未初始化且未失败才尝试；失败为终态
    if (!Active() && !Initialize(device))
        return E_FAIL;

    // 多设备防护：GDDS 互操作当前绑定在首次初始化的 g_game_device 与共享 fence 上，
    // 若调用方传入不同设备，拒绝返回旧设备创建的纹理，避免绕过上层跨设备校验。
    ID3D11Device *init_dev = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_initialized.load(std::memory_order_acquire))
            init_dev = g_game_device;
    }
    if (init_dev && init_dev != device)
    {
        char msg[192];
        std::snprintf(msg, sizeof(msg),
                      "reject GDDS load on mismatched device=%p (initialized g_game_device=%p)",
                      static_cast<const void *>(device), static_cast<const void *>(init_dev));
        debug_log(msg);
        return E_FAIL;
    }

    uint64_t ready_fence = 0;
    bool skipped = false;
    ID3D11Texture2D *tex = LoadGddsTexture(path, &ready_fence, &skipped);
    out->skipped = skipped;
    if (!tex)
        return skipped ? HRESULT_FROM_WIN32(ERROR_REQUEST_ABORTED) : E_FAIL;

    D3D11_TEXTURE2D_DESC td;
    tex->GetDesc(&td);
    out->texture = tex; // 已 AddRef（登记持有）
    out->format = td.Format;
    out->width = td.Width;
    out->height = td.Height;
    out->array_size = td.ArraySize;
    out->mip_levels = td.MipLevels;
    out->ready_fence = ready_fence;
    return S_OK;
}

} // namespace tloader_gdds
