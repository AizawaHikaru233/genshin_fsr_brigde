# TextureLoader — 功能与架构文档

> 独立轻量 D3D11 纹理替换 DLL。用 3DMigoto 兼容哈希匹配
> `[TextureOverride] hash=` + `[Resource] filename=` 映射，把运行时创建的纹理
> 替换为 Mod 提供的 DDS / GDDS 贴图。设计为与已 hook 渲染链的插件共存
> （ReShade、Dx11FsrBridge/FSR 等）。
>
> ⚠️ **功能边界**：只做**纹理像素替换**。**不支持模型 / 网格 / 骨骼 / 材质 /
> 着色器类 Mod**（未实现绘制拦截与命令重放）。完整说明见
> [`README.md` 的「支持范围」](README.md#支持范围)。

| 项 | 值 |
|---|---|
| 产物 | `TextureLoader.dll`（~180 KB，随宿主插件加载器 DllList 注入） |
| 许可证 | GPL-3.0-or-later（`LICENSE.GPL.txt` + `NOTICE.md` 完整溯源） |
| 构建 | CMake + Ninja（依赖系统 Windows SDK 与仓库内 `third_party/`） |
| 配置 | `TextureLoader.ini`（`mods_dir`、`observe_only`、`log_level`、`dump_hashes`、`vram_threshold`、`max_texture_side`、`async_load`） |

### 核心链路

```
游戏创建纹理 → HookCreateTexture2D 算 3DMigoto 兼容哈希 → 命中 [TextureOverride]
→ 登记替换条目 + 异步后台加载 DDS/GDDS → 绑定时刻 SetShaderResources 热路径替换 SRV
→ 原纹理销毁时 ReplacementTracker 引用计数释放缓存
```

---

## 1. Hook 面（Detours；镜像 vtable 结构体按成员名访问，零硬编码槽位号）

| Hook | 作用 |
|---|---|
| `D3D11CreateDevice` / `D3D11CreateDeviceAndSwapChain` | 设备就绪时 `AttachToDevice`：挂 device/context vtable、启动后台线程 |
| `ID3D11Device::CreateTexture2D` | 对带初始数据的纹理计算 3DMigoto 兼容哈希；命中则登记替换（refcount++、挂 ReplacementTracker、登记活跃数组、丢异步加载队列） |
| `ID3D11DeviceContext::PSSetShaderResources` / `VS` / `GS` / `HS` / `DS` / `CS` | 六个阶段统一替换（飘带/布料在 VS/CS 采样，只换 PS 会导致阶段间数据不一致） |
| `ID3D11DeviceContext::UpdateSubresource` | **只计数，不改任何替换行为**（2026-11-23）：钩子自增 `upd_calls` 后直接转发，不写私有数据、不碰活跃集、不看任何配置。旧的 `MarkDynamic`+`ActiveRemove`（把纹理永久排除出替换）已删除 —— 它与 `f07bb04` 修掉的 `CopyResource` 私有数据缺陷同型。「只计数、零行为改动」这一形态已被实测证明够用：实机一局 107 秒内该 API 被调用 16.6 万次而命中替换集 0 次（`upd_calls` 可从任意一局 `[stat]` 行复核） |

## 2. 哈希算法（3DMigoto 兼容，逐字移植）

`texture_hash.cpp` 移植自 bo3b/3Dmigoto `DirectX11/ResourceHash.cpp`（GPL-3.0）：
- 数据哈希：`crc32c_hw`（Castagnoli `0x82f63b78`，硬件加速，zlib 许可）
- 描述哈希：`CalcTexture2DDescHash = crc32c_hw(data_hash, desc, sizeof(D3D11_TEXTURE2D_DESC))`
- `texture_hash=0`（GIMI 默认）→ v1.2.1 兼容路径：`length_v12 = W*H*ArraySize`，
  ≤ length 走 v1.2.1 全缓冲 CRC，否则 v1.2.11+ 跳行 padding
- ⚠️ **想按 desc 对账时：`Usage` 会改哈希。** `CalcTexture2DDescHash` 对**整个**
  `D3D11_TEXTURE2D_DESC` 做 CRC-32C（`texture_hash.cpp`：
  `crc32c_hw(data_hash, pDesc, sizeof(D3D11_TEXTURE2D_DESC))`），`Usage` 就在被哈希的范围内
  ⇒ 「改 `Usage` 再比哈希」必然对不上：同一张纹理的 `IMMUTABLE` 与 `DEFAULT` 哈希并不相同
  （实测 `0x63EAE7C3` / `0x91E6EA3D`）。对账只能用**实际提交创建时的那份 desc** 重算。

与 mod 作者预生成的 `hash=` 逐字一致，无需运行时学习。

## 3. 替换缓存与生命周期

- `g_replacements`（`unordered_map<hash, ReplacementEntry{texture, srv, refcount, last_used, mem_bytes, load_states}>`）
- **ReplacementTracker**（IUnknown，经 `SetPrivateDataInterface` 挂到原纹理）：原纹理销毁时
  D3D 回调 Release → refcount-- → 归零释放替换纹理/SRV。**AB-BA 死锁规避**：锁内只操作
  map 收集指针、锁外 Release D3D 资源。
- **活跃资源数组**（`g_activeArr[4096]` 紧凑数组，写互斥/读无锁）：替换命中时登记；
  原纹理销毁时移除（swap-remove）——绑定热路径线性扫存活条目（几十~几百项 ~20ns），
  替代 GetPrivateData COM 调用。
- **加载终态（2026-12-21，issue #29）**：`ReplacementEntry::load_states` 按 `(hash, device)` 记 `LoadState::Failed` / `Skipped`（只存非 None 的条目；裸设备指针只比较、不 AddRef）。`ExecuteLoadTask` 在 `g_lock` 内写入终态，只有首次转换在锁外打一行 `[fail]` / `[skip]`；`HookCreateTexture2D` 的 `need_load` 与 `HookSetShaderResourcesCommon` 的 `need_reload` 对终态设备不再 `EnqueueLoad`，绑定时在锁外 `ActiveRemove` 原纹理并跳过建 SRV。成功加载与显存淘汰不写 `load_states`（仍可重载）；设备不匹配清空 texture 的分支不触碰终态。

## 4. 性能与并发

| 优化 | 效果 |
|---|---|
| 极速通道：`g_activeCount==0` 时单条 volatile 读直接透传 | 未启用替换时零开销 |
| 紧凑活跃数组替代 `unordered_set` + 共享锁 | 消除 93 万次/秒绑定 × 锁的原子操作开销 |
| 异步 DDS/GDDS 加载（`AsyncLoadThread` 消费 `g_loadQueue`；`async_load` 留空按厂商自动：NVIDIA→2 两阶段流水线、AMD/Intel→1 旧版后台异步；0=同步，1=旧版后台建纹理，2=渲染线程建纹理/后台读文件与等 GDDS 完成，GDDS 最多 2 张在途，首次绑定才提交 GPU） | 避免 NVIDIA 在后台线程建纹理的驱动缺陷，同时把 DDS 读取、GDDS 解压等待移出渲染线程；`[HIT] load_ms` 给出分项实测 |
| 渲染线程延迟释放（`QueueRelease`/`FlushPendingRelease`） | 非渲染线程不直接 Release D3D11 对象——修复 AMD 驱动内 UAF（快速切换角色崩溃） |
| 显存压力驱动淘汰 v2（`VramMonitorThread` 查 `IDXGIAdapter3::QueryVideoMemoryInfo`，探针频率按压力 5s/3s/1.5s/0.8s 自适应；四分区 Comfort/Mild/Pressure/Critical + P 压力系数） | 可用显存低于阈值（`vram_threshold`，留空按容量自适应 4GB→20%…24GB→13%）时淘汰 `refcount==0` 缓存：LRU 为主、大纹理优先；热豁免：30s 内重载的纹理 5min 内不再淘汰；未达阈值不清理 |

并发安全：`g_hasReplacement` 读写统一 `g_hitLock`（曾因 `unordered_set` 并发读写在高频切角色
时崩溃，已修复）；`g_replacements` 全量 `g_lock`；淘汰/加载/绑定三线程经引用计数安全互操作。

## 5. GDDS 加载（DirectStorage GPU 解压）

`.gdds` = **GDDS 魔数 + 标准 DDS/DX10 头 + GDDS 元数据 + GDeflate 压缩块**。
全链路 GPU 处理：DirectStorage 直接把压缩纹理送进显卡并完成 GDeflate 解压，不做 CPU 回读。

### 5.1 GDDS 多子流格式（作者加载器反汇编破解）

```
offset   0:  "GDDS" magic (4)
offset   4:  DDS_HEADER (124B)
offset 128:  DDS_HEADER_DXT10 (20B)
offset 148:  GDDS 元数据头
offset 180:  GDeflate TileStream 头 + tile 偏移表 + 压缩 tiles
```

- **关键差异**：文件含 **N 条独立 GDeflate TileStream**（未压缩每流 ≤8MB），
  流记录表在 `@124`（数量）与 `@148`（N×16B：{流偏移, 压缩大小, 未压缩大小}）。
  旧实现只加载第一条流导致 4096² 纹理只有一半数据（模糊/颜色异常）；
  现按**每条流独立 TEXTURE_REGION 请求**（单请求未压缩 ≤8MB，天然规避 DS 32MB
  单请求上限）→ 8192/16384 大纹理完整加载。

### 5.2 跨 API 同步（Phase 1 验证）

```
D3D11 共享纹理（SHARED|SHARED_NTHANDLE）
→ D3D12 OpenSharedHandle（同 GPU 别名）
→ DirectStorage 队列（qd.Device = D3D12 设备，必需）
→ TEXTURE_REGION 逐流请求 → GPU GDeflate 解压直写
→ 共享 fence（D3D12 Signal → D3D11 ID3D11DeviceContext4::Wait，渲染线程执行）
```

关键坑（均已解决）：
- 队列 `qd.Device` 必须设（否则 `E_DSTORAGE_INVALID_DESTINATION_TYPE`）
- `UncompressedSize` 按流未压缩大小；region 按累计未压缩字节 ÷ 行距换算像素行带
- DS 请求飞行期不释放 D3D12 别名（超时走僵尸保活，杜绝驱动 UAF）
- 非渲染线程释放 D3D11 对象一律入 `QueueRelease`，由渲染线程统一释放

### 5.3 降级

GPU 解压不可用（无 D3D12 / `dstorage.dll` 缺失 / 驱动过旧）→ 回退 CPU DDS 路径
（`.dds` 扩展名）；GDDS 依赖 DirectStorage，缺失时按失败记录日志。

## 6. 日志口径：怎么正确读 `[HIT]` / `[srv]` / `[stat]`

> `log_level=1`（默认）下，替换相关只打三种行。**它们的计数不可互相当替身**。

| 行 | 打印时机 | 计数含义 |
|---|---|---|
| `[HIT ]` | **加载完成**、替换纹理已写进缓存条目之后 | 本进程**载入缓存**的替换数 |
| `[srv ]` | **绑定时刻**首次为该 hash 创建 SRV 时（`CreateReplacementSRV` 内） | 本进程**实际建过 SRV** 的替换数 |

负载格式：`[HIT] tex hash=0x… replaced dds=…`；
`[srv] hash=0x… origFmt=… texFmt=… viewFmt=… hr=… mips=…`。

两行都是**每条 hash 只打一次**：`[HIT]` 的守卫是「条目里还没有 texture」，
`[srv]` 在已有 srv 时直接 AddRef 返回、不再创建也不再打。

**关键关系：`[srv]` ⊂ `[HIT]`，恒成立。**

- `[srv]` 只由 `SetShaderResources` 的绑定路径调用 `CreateReplacementSRV` 产生；
  `[HIT]` 在加载完成时就打了，**早于**任何绑定。
- ⇒ 某纹理「加载完了，但本局再没被绑定过」⇒ **只有 `[HIT]` 没有 `[srv]`**。
  差值 = 「已加载但本局未绑定」的数量，**不构成任何缺陷证据**。
- 实测例证：同一 hash 在两局里可以一局有 `[srv]`（加载后 1ms 就绑定）、另一局没有
  （加载后到退出都没再绑定）。**所以两行条数不等是正常的，不要据此判「替换失败」。**
- 判「覆盖率」用 `[HIT]` 的 hash 集合，**不要**用 `[srv]` 条数当替换总数。

### 6.1 `[stat]` 行的 `|schema` 段

行尾 `|schema 累计={…} 当前={…} 配置={…}` 是字段口径自述，**读任何数字前先读它**：

- **累计**（进程内不清零）：`hashed matched bound bind_log_suppressed overflow upd_calls hash_fail tracker_fail`
- **当前状态（退出时刻快照）**：`cache_entries cache_MB active hashes_unique`
- **配置值**：`observe`

⚠️ 最容易读错的是 `active`：原纹理销毁时 `ReplacementTracker` 会调 `ActiveRemove`，
所以**一局里替换全程生效、退出时仍可能读到 0**（实测 `bound>0` 与 `active=0` 共存）。
判「本局是否生效过」要用同行的 `matched>0` 且 `bound>0`，**不要**用 `active`。

⚠️ `hashes_unique` 同时受配置影响：`dump_hashes=0`（默认）时去重容器根本不填 ⇒ 恒为 0，
这个 0 **不含信息**。要读「本局哈希了多少个不同纹理」，必须先在 ini 里开 `dump_hashes=1`。

**引用旧构建的 `copy_hits=0` 时的判据**（`TextureLoader.cpp` 的删除说明按本段引用 §6.1）：
下面四条是**必要条件子集**；2026-11-23 起还可观测到两条补充前提（见段末），四条 + 那两条才构成完整判据。

`copy_hits` 是**旧构建**的字段（2026-11-23 随 `CopyResource` 钩子删除，见
`TextureLoader.cpp` 中「这里曾经是 CopyResource 钩子」那段说明）。它的谓词是
「dst 已在活跃数组 `g_activeArr` 登记」，而绑定慢路径**逐项替换**看的是私有数据 hash +
`g_replacements` 条目、**不逐项查活跃数组** ⇒ 两者只是**有边界的等价**：只在活跃数组无丢弃、
且 tracker 全部挂载成功时才重合。故 `copy_hits=0` 只有在下述四条**同时**成立时才说明
「该路径本局未命中替换」，否则不构成证据：

- `observe=0` —— 替换真的启用了（`ActiveAdd` 只在非 observe-only 分支调用）；
- `overflow=0` —— `g_activeArr` 没有静默丢弃，活跃集完整；
- `matched>0` 且 `bound>0` —— 本局确实命中过替换、且绑定过替换 SRV。

四条都用**累计**字段判，**不要**用 `active`（见上：退出时为 0 不代表没生效）。

⚠️ 两条补充前提（**从 2026-11-23 起可观测**，读同一行的两个新字段即可）：

- `tracker_fail=0` —— `SetPrivateDataInterface`（tracker 挂载）全部成功。
  该失败计入累计字段 `g_trackerAttachFail`，并触发首次/每 1024 次一行 `[warn]`。
  ⚠️ 此判据以 `observe=0` 为前提 —— `observe=1` 时根本不做挂载，该字段是空真。

- `hash_fail=0` 覆盖**另一条**同型前提：`SetPrivateData(TL_HASH_GUID)` 写入 hash 成功。
  它失败时该资源没有 hash ⇒ `GetResourceHash` 恒 false ⇒ **该纹理全或无地永不替换**
  （`tracker_fail` 的失效则是**条件性**的：仍可能在与活跃替换资源同批绑定时被替换）。

## 7. 目录文件索引

```
TextureLoader.cpp      — 主逻辑：hook、替换链路、异步加载、显存淘汰、VEH 崩溃记录
dds_loader.cpp/.h      — DDS + DX10 头解析、BC1-BC7/unorm、mip/数组（自研）
gdds_interop.cpp/.h    — GDDS DirectStorage GPU 解压互操作（D3D12 别名 + DS + 共享 fence）
texture_hash.cpp/.h    — 3DMigoto 兼容哈希（GPL-3.0 移植）
mod_ini.cpp/.h         — [TextureOverride]/[Resource] ini 解析（自研，格式兼容）
crc32c/crc32c.cpp      — 硬件 CRC-32C（zlib 许可）
log.cpp/.h             — 日志
TextureLoader.ini      — 配置（**唯一权威源**；打包与本地部署脚本均从本目录取用）
third_party/dstorage/  — DirectStorage SDK（MIT + MS 条款，含 dstorage.h）
NOTICE.md / LICENSE.GPL.txt / AUTHORS.txt — 许可证与溯源
```

> `TextureLoader.ini` 以**本目录为唯一权威源**，与 Bridge 的做法一致
> （Bridge 的权威源是 `Dx11FsrBridge/Dx11FsrBridge.package.ini`，
> `SharedResources/` 下不保留副本）。打包脚本
> （`Build-OnlineInstaller.ps1` 的 `$tloaderConfig`，4 处 Copy-Item）与本地部署脚本
> （`deploy-test.ps1`）都从本目录取用。
> 2026-09-19：此前 `SharedResources/TextureLoader/runtime/` 另有一份同名副本，
> 两份独立维护 → 漂移后改源码这份不影响打包（静默失效）；已删除该副本并统一到本目录。

> 说明：开发期的测试工程与反汇编验证脚本已从仓库移除；验证结论沉淀于本文档 §5。
