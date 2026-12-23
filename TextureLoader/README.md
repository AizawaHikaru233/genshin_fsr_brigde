# TextureLoader

独立轻量 **D3D11 纹理替换 DLL**（GPL-3.0-or-later）。用 3DMigoto 兼容哈希匹配
`[TextureOverride] hash=` + `[Resource] filename=` 映射，把游戏运行时创建的纹理
替换为 Mod 提供的 **DDS / GDDS** 贴图。设计为与已 hook 渲染链的插件共存
（ReShade、Dx11FsrBridge/FSR 等）。

> **当前功能边界（请先读）**：只支持**纯纹理贴图类** Mod，**不支持模型类 Mod**。
> 详见下方「支持范围」。

---

## 支持范围

### ✅ 支持：纯纹理贴图类 Mod

以 `hash=` 匹配 + `filename=` 替换**纹理像素内容**的 Mod：

- **DDS**（CPU 路径）：BC1–BC7 / unorm 等，含 DX10 扩展头
- **GDDS**（GPU 路径）：DirectStorage GDeflate 解压直写共享纹理
- 3DMigoto 格式的 `[TextureOverride]` / `[Resource]` ini
- 示例：角色贴图、场景贴图、UI 贴图、特效贴图（如 `Texture++ Finale 4K` 系列）

### ❌ 暂不支持：模型类 Mod

**本组件目前只做"贴图替换"，不改动几何 / 网格 / 骨骼 / 材质定义。**
因此以下类型的 Mod **不会生效**：

| 不支持的类型 | 说明 |
|---|---|
| 模型 / 网格替换（mesh、`.buf`、`.ib`） | 需要 hook 顶点/索引缓冲与绘制调用，本组件不介入 |
| 骨骼 / 动画修改 | 同上 |
| 材质 / 着色器替换 | 需要 hook shader 编译或材质常量 |
| 顶点着色器 / 常量缓冲注入 | 需要额外的管线 hook 面 |
| `[CommandList*]` / `[Present]` 等绘制阶段指令 | 未实现绘制命令重放 |
| 其他非纹理类 ini 段 | 未识别的段会被忽略 |

> 如果你的 Mod 同时包含贴图与模型，**贴图部分会生效，模型部分不会** ——
> 表现为"贴图变了但外形没变"，这不是缺陷，是当前功能边界。

### 与 3DMigoto / XXMI 的关系

哈希算法逐字移植自 3DMigoto，所以 **mod 作者预生成的 `hash=` 可直接复用**；
但**执行能力远小于 3DMigoto** —— 后者是完整的绘制拦截与命令重放框架，
本组件只实现了"纹理创建时替换像素"这一条路径。

---

## ⚠️ NVIDIA 显卡不推荐（可能丢失贴图 Mod，重要）

**本组件在 N 卡上不推荐使用，但没有被封锁：仍然可以手动开启。**

**N 卡极大概率会出现替换的贴图纹理 mod 加载丢失的问题，而不是完全不可用；但不推荐用，
运气好的时候可以正常使用，没有找到特定条件。**

作者没有 NVIDIA 显卡，只能依靠 QQ 群群友协助反复测试，始终无法定位根因。已排除的因素：

| 排查项 | 结论 |
| --- | --- |
| mod 贴图文件本身 | 3139 个 DDS 全量校验：均为合法 `BC3_UNORM_SRGB`、`mipMapCount=1`，无损坏 |
| 格式 / SRV 视图处理 | N 卡日志的每个字段与 A 卡逐项一致，且 `hr=0`、零兜底回退 |
| 哈希匹配 / ini 覆盖 | 3139 条 `hash=` 全部唯一，无同名文件、无重复定义 |
| 线程路径 | 两机线程拓扑同构（创建钩子与绑定钩子同线程） |
| 跨机文件差异 | 同源文件，FNV 指纹在两机日志中逐位一致 |
| alpha 通道内容 | 全量画像与"哪张贴图异常"无关联 |
| 初始数据缓冲被后继加载复用 | 缺陷真实存在并已修复，但 N 卡画面**仍异常** ⇒ 非充分原因 |

唯一无法在本地复现的环节是 **N 卡驱动的纹理创建 / 上载时机**。

### 发布渠道的处理方式

- **本组件的配置项与安装项不再按显卡隐藏或停用**：芙芙启动器插件包与 **GitHub 发布包**在
  N 卡上同样显示这些项、同样可以手动开启；选择 / 打开时只给出「不推荐」的提示。
- **在 N 卡上所有自动路径都不会主动开启它**：N 卡的「一键安装全部模块」不含本组件
  （模块 5 需手动输入）、恢复出厂设置、还原配置 / 应用配置模板、配置缺失或配置损坏时的默认值，
  都不会开启本组件——没手动启用过时它保持**关闭**，已手动启用的也不会被这些路径替你关掉；
  只有显式启用（安装时手动选择模块 5、在插件配置界面打开开关，或命令行传入 `-EnableTextureLoader`）才会加载本 DLL。
  ini 中缺 `EnableTextureLoader` 键同样视为关闭。
- **想彻底修复的 N 卡用户**：欢迎自行拉取本仓库源码修复后提交合并请求（PR）。
- **赞助作者一张 NVIDIA 显卡**，作者会尝试定位并修复。

> A 卡用户不受影响，可正常启用本组件（交互式安装仍会询问，默认否）。

---

## 功能

- **3DMigoto 兼容哈希**：`texture_hash.cpp` 逐字移植 bo3b/3Dmigoto
  `DirectX11/ResourceHash.cpp`（GPL-3.0），与 mod 作者预生成的 `hash=` 完全一致。
- **DDS 加载**（CPU 路径）：DDS + DX10 头解析，BC1-BC7 / unorm / mip / 数组。
- **GDDS 加载**（GPU 路径）：DirectStorage GPU GDeflate 解压直写共享纹理
  （D3D12 同适配器别名 + 共享 fence 同步），多子流逐请求，支持 8192/16384 大纹理。
- **异步加载**：后台线程消费加载队列，渲染线程不阻塞于磁盘 IO。
- **显存容量驱动淘汰**：缓存超预算（默认 = 物理显存的 20%）或可用显存低于临界值
  （按容量自适应：4GB→20%、8GB→18.6%、16GB→15.8%、24GB→13%）时，
  按大小优先 + LRU 淘汰**已销毁原纹理**的缓存；未达阈值不清理。
- **渲染线程延迟释放**：非渲染线程不直接 Release D3D11 对象，规避驱动 UAF。

> ⚠️ **仅纹理替换**：以上全部围绕"替换纹理像素内容"。**不支持模型 / 网格 /
> 骨骼 / 材质 / 着色器类 Mod** —— 见上方「支持范围」。

## 构建

依赖：Visual Studio（C++ 桌面工作负载）、CMake、Ninja。
- **Detours**（MIT）：取自同仓库 `Dx11FsrBridge/third_party/detours`（构建时按
  `../Dx11FsrBridge/third_party/detours` 相对路径引用）。
- **DirectStorage SDK**：仓库内 `third_party/dstorage/` 已含头文件（MIT + MS 条款）。

```powershell
# 方式一：自动定位 VS（vswhere）+ 配置 + 构建
powershell -ExecutionPolicy Bypass -File .\build.ps1

# 方式二：手动
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
```

产物：`build/TextureLoader.dll`（约 180 KB）。

> 说明：CMake 不链接 `dstorage.lib`（GDDS 运行时经 `LoadLibraryW` 动态加载）；
> SDK 二进制（`dstorage.dll`/`dstoragecore.dll`）不进入 git，构建时若存在则自动
> 复制到输出目录，缺失仅告警——GDDS 功能需运行时自行提供这两个 DLL。

## 配置（TextureLoader.ini，放 DLL 同目录）

```ini
mods_dir =                      ; Mods 根目录；留空 = DLL 同目录 Mods（自动创建空的）
observe_only = 0                ; 1=只记录哈希匹配不替换；0=真正替换（默认）
log_level = 1                   ; 0=仅关键 1=常规（默认） 2=详细（每次运行覆盖上次日志）
dump_hashes = 0                 ; 1=每个不同纹理哈希导出一行 `[hash] 0x.. WxH fmt=.. mips=.. usage=..`（Mods 为空时拿游戏哈希写 mod）；0=关（默认）
vram_threshold =                ; 显存危急阈值；留空=按显存容量自适应（4GB→20%...24GB→13%）
max_texture_side = 0            ; 替换纹理最大边长；0=不限制（默认）
gdds_enabled = 1                ; 1=启用 GDDS（DirectStorage GPU 解压，默认）；0=禁用
async_load =                    ; 留空=自动（NVIDIA→2 两阶段流水线，AMD/Intel→1）；0=强制同步；1=旧版后台异步；2=两阶段流水线
```

> **加载方式说明**：`async_load` 留空时按 GPU 厂商自动选择——NVIDIA 用 **2 两阶段流水线**
> （纹理仍在渲染线程创建，规避驱动对后台线程建纹理的缺陷，实测 RTX 4060 Laptop +
> 566.64 异步会崩溃/卡死；DDS 后台读取、GDDS 后台等解压，渲染线程只做纹理创建/提交）；
> AMD/Intel 用 **1 旧版异步**（后台线程加载，避免渲染线程阻塞磁盘 IO/纹理创建导致 GPU
> 负载不满）。可显式设置 `0` 同步、`1` 旧异步、`2` 两阶段流水线覆盖。

## 架构

- **统一加载器注册表**（`dds_loader.h`）：`TextureLoadResult` 统一结果类型 +
  `TextureLoaderEntry{extension, load}` 注册表；入队时按扩展名选定加载器
  （`.gdds` → DirectStorage GPU 解压；`.dds`/默认 → CPU 加载），替代运行时 if/else。
- **两阶段流水线（`async_load=2`，NVIDIA 默认）**：DDS 后台线程只读文件到内存，
  GDDS 完成线程等待解压并 Signal fence（最多 2 张在途）；纹理创建/提交仍在渲染线程，
  首次绑定才请求 GPU 上传。`async_load=1` 保留旧版双队列双线程（后台线程直接建纹理），
  `async_load=0` 为显式强制同步、绕过队列在渲染线程直接加载。
- **GDDS 失败终态隔离**：DirectStorage 初始化失败后 `Failed()` 置位，GDDS 任务不再
  入队（避免队列堆积/日志刷屏）；DDS 路径完全不受影响。
- **热路径两级无锁判定**：绑定热路径先比替换 SRV 指针（命中=无需处理，省 GetResource
  COM 调用），未命中才查原纹理活跃数组——替换视图反复绑定场景接近零开销。
- **渲染线程延迟释放**：非渲染线程不直接 Release D3D11 对象，规避 AMD 驱动 UAF。
- **替换缓存全局持久化**（3DMigoto 同策略）：原纹理销毁只减引用计数，不释放
  替换纹理/SRV——同 hash 再创建直接复用缓存（免重载、免释放，规避 NVIDIA 驱动
  释放路径缺陷）；显存压力时 VramMonitor 淘汰（释放资源保留条目，命中重载），
  进程退出时统一释放。
- **显存回收（v2 低开销）**：四分区状态机（舒适/温和/压力/危急）+ 压力系数 P
  连续驱动回收参数（闲置阈值 10min→30s、每轮 2→32 条、LRU↔大纹理优先渐进
  切换）。临界百分比随显存容量自适应（4GB→20%、16GB→15.8%、24GB→13%），
  `vram_threshold` 可显式覆盖。**闲置候选索引**（`std::set<{last_used,hash}>`
  增量维护，登记/归零/淘汰/豁免到期时 O(log n) 更新，绑定热路径零开销，
  巡检惰性修正）——每轮 O(K log n) 而非全表扫描；缓存总量原子维护 O(1) 读。
  动态探针频率按 zone 定频（5s→0.8s，变化立即响应）；热缓存豁免（淘汰后
  30s 内重载 → 5 分钟豁免）防抖动；缓存总量预算（总显存 20%）防膨胀；
  危急区缺口自适应兜底；使用中（refcount>0）永不回收。

## 目录结构

```
TextureLoader.cpp   — 主逻辑：hook、替换链路、异步加载、显存淘汰
dds_loader.cpp/.h   — DDS + DX10 头解析（自研）
gdds_interop.cpp/.h — GDDS DirectStorage GPU 解压互操作
texture_hash.cpp/.h — 3DMigoto 兼容哈希（GPL-3.0 移植）
mod_ini.cpp/.h      — [TextureOverride]/[Resource] ini 解析（自研）
crc32c/             — 硬件 CRC-32C（Mark Adler / Robert Vazan，zlib 许可）
log.cpp/.h          — 日志
third_party/dstorage/ — DirectStorage SDK 头文件与许可证（MIT + MS 条款）
```

## 许可证

- 本项目：**GPL-3.0-or-later**（见 `LICENSE.GPL.txt`）。
- 纹理哈希算法：移植自 bo3b/3Dmigoto `ResourceHash.cpp`（GPL-3.0），
  [来源仓库](https://github.com/bo3b/3Dmigoto)。3Dmigoto 作者：Chiri、Bo3b Johnson、
  Ian Munsie（AKA DarkStarSword）等（详见上游仓库 AUTHORS）。
- CRC-32C：Mark Adler / Robert Vazan 的 `crc32c-hw-1.0.5`（zlib 风格，见文件头）。
- DirectStorage SDK：Microsoft（MIT + MS 软件许可条款，见 `third_party/dstorage/`）。
