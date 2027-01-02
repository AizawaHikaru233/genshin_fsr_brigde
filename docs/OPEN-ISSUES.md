# 未解决问题与待办

> 本文件是仓库内**唯一**的待办载体（见 `AGENTS.md` §一.7）。
> 只记**尚未解决**的事项，每条按「现状 / 影响 / 推进需要什么 / 相关代码位置」写全，读者不看别处也能接手。
> **改动历史不在这里**：某段代码为什么是现在这样，用 `git log` / `git blame` 查。
> 条目关闭后直接删除；要留结论就移入文末「已解决」索引表，并注明解决提交。
> **章节号一经分配不再复用** —— 条目删除后编号留空（例如 13 之后直接是 18），因为代码注释按编号引用，重编号会让旧注释指向错误条目。

最后更新：2027-01-02

> 本文用 E0–E3 标注证据强度：E0 静态阅读 / E1 离线可复现实验 / E2 实机运行日志 / E3 玩家侧反馈。

## 未决条目总览

| 编号 | 主题 | 当前状态 | 核心未闭环项 |
|---|---|---|---|
| §13 | `FfxZeroCopy` / `FfxZeroCopyOutput`（实验键，默认 `0`） | NV + AMD 已过 E1/E2 | Intel / RDNA2 / RDNA3、AMD 长跑、`ResizeBuffers`、超 16 张实机回退、PresentMon A/B |
| §22 | issue #29 后续：TextureLoader 失败终态 | 失败终态已过 E2 | `.dds↔.gdds` 回退、GPU 骤降复现、多设备/并发/淘汰、`[stat]` 正常退出 |
| §23 | `NgxMvPrecisionUpgrade`（opt-in 默认 `0`） | 4K HDR10 + `Ngx12Backend` 已过 E2 | SDR、D3D11 NGX / 纯 SR、`=0` 回归局、显存与长跑量化、若干 MINOR |
| §24 | RX 7900 XT + FFX FG `3.1.6` 异步交换链锁死 60 Hz | 直派发可规避 | `FrameGenerationSwapChainDX12`（v3.1.6）同步锁死根因与新版 SDK 验证 |
| §46 | DLSS-G 与 XeFG 运动轮廓黑线差异 | **暂缓** | 同条件（固定尺寸/帧率/2x/路线）双端对照样本 |
| §48 | 输入边界诊断探针自身边界与 CI 异常 | 仅诊断构建 | 自动模式拒绝记录上限、手动模式可观测性、托管 CI Basic Render Driver `0xC0000005` |
| §50 | NGX 实时 DSV 深度（默认 `1`）、描边 MV（默认 `0`）与 `vel3c` | 已默认转正，合入 `V4_opt2F` | `V4_opt2F` 新产物实机巡检、纯默认组合与 `auto -> Native` 实机、JFA 下段空洞排查 |
| §51 | GitHub Issue #58：紫色裂隙折射波后方草地拖影 | `t4`/`t7` 误接线假设已证伪 | 等报告者画质设置与 `FbTransparentJitter=1` 对照、复现帧 `Color.A`/`Motion.A`/`RTV 6` 核验 |
| §52 | NGX 角色界面快速重入 | 常规进出已通过实机验证 | 验证 500 ms 原生保护窗口内重入 |

---

## 13. `FfxZeroCopy` / `FfxZeroCopyOutput`（输入/输出零拷贝，实验键）只在 NVIDIA / AMD + native 同步路径生效

**现状**：`Dx11FsrBridge.ini` 的 `[Dx11FsrBridge]` 段提供 `FfxZeroCopy`（输入颜色零拷贝，默认 `0`）与 `FfxZeroCopyOutput`（输出 RT 零拷贝，默认 `0`，依赖 `FfxZeroCopy=1`）。开启且 `FbUpscaleBackend=native`（旧称 `FbBackend`）、`FfxAsyncUpscale=0` 时，桥在 `ID3D11Device::CreateTexture2D` 里给候选颜色/输出纹理加 `D3D11_RESOURCE_MISC_SHARED | SHARED_NTHANDLE`（不改 BindFlags），D3D12 侧直接打开共享纹理供 FFX 读输入 / 写输出，跳过每帧对应的 `CopyResource`；深度/运动、NGX 后端、异步模式一律走原路径。输入侧预算为活跃在位最多 16 张 / 256 MiB（由无锁 `ZcBudgetToken` 随纹理销毁自动归还；挂接失败时 `disarm()` 退回静态占额），`zc_register_mark` 为 32 槽环形覆写，`zc_mark` 用单调 `g_zc_marked` 维持计数闸门。

**厂商门禁与后端可注入闸门**：
- 仅放行 **NVIDIA（`0x10DE`）与 AMD（`0x1002`）**；桥在首次纹理创建时按「首个成功路由的适配器厂商」粘滞判定一次，其余厂商（含 Intel 与厂商未知 `0`）fail-closed 回退并关掉后端请求位。
- 同一处叠加 `FfxBackend.h::zero_copy_injectable()`（只读启动期常量、不取锁，要求 native 且 `FfxAsyncUpscale=0`），只要综合结论为不注入就同时 `set_zero_copy(false)`，确保桥与后端口径一致。
- 日志行格式：`zc_vendor_gate vendor=0x…. supported=0|1 need=0x10DE|0x1002 action=allow|deny zc_req=on|off out_req=on|off backend=native|ngx async=0|1 inject=on|off inject_out=on|off reason=ok|vendor|backend|async|multiple`。`FfxAsyncUpscale` 默认为 `1`（仅 RDNA2 独显写 `0`），故 NVIDIA/AMD 默认配置下会打 `inject=off reason=async`；并发竞争读到未定案状态时 fail-closed 并最多打一行 `zc_gate_loser_skip count=1 note=skipped-before-gate-decided`。
- 非放行厂商 + 键=1 时日志仍会出现 `vtable_clone_result what=device … patches=3`（键=0 为 2）与 5 条 `texture_device_interface_hook` DEBUG —— 钩子照装、门禁在内部把关，属预期差异。

**已验证（E1 / E2）**：
- **AMD（RX 9070 XT，`0x1002` / `0x7550`）**：
  - E1 探针：输入 `1920×1080` `fmt23` `misc=0x802` 经 D3D12 typed SRV 读 `diff_bytes=0`；输出 `3840×2160` `fmt23` `misc=0x802` 经 D3D12 typed UAV 写 `diff_bytes=0`；两路 `CopyResource` 中位数 `8.64 + 25.52 = 34.16 µs/帧`。
  - E1 活跃回收探针：连续 30 批 × 3 张 = 90 张 1080p 共享纹理 + 30 次 `OpenSharedHandle` 全成，释放后 `reserved=0 bytes=0 reclaimed=90`；并发存活 16 张时第 17 张被拒，释放 1 张后立刻放行。
  - E2 实机（`FfxAsyncUpscale=0` + `FfxZeroCopy=1` + `FfxZeroCopyOutput=1`，覆盖登录→大世界与 `0.5 → 0.3 → 0.2 → 0.5` 精度切换）：`zc_vendor_gate ... vendor=0x1002 action=allow inject=on inject_out=on reason=ok`；`zc_live + zc_reclaimed == zc_mark` 恒等式全程成立（`3+0=3` → `5+1=6` → `2+4=6` → `5+4=9`）；`1080p` 采样行 `zc_in=1`、`zc_out=1` 均 100%，`0.2` 低精度（低于 `1280×720` 下限）正常回退 `not_shared` 且切回 `0.5` 后恢复，0 `zc_budget_exhausted`、0 `[ERROR]`、画面正常（此前静态预算版 19,456 帧亦验证 `24/24` 输入与 `27/27` 输出命中、`zc_mark` 14/16）。
- **NVIDIA（RTX 4070 SUPER，`0x10DE`）**：
  - E2 实机四轮（同构建）：native+同步+键=1 ⇒ `inject=on reason=ok`、`zc_mark=6`、`zc_in=1` 17/17；ngx+同步+键=1 ⇒ `inject=off reason=backend`、`zc_mark=0`、`zc_in=0` 22/22；native+异步+键=1 ⇒ `inject=off reason=async`、`zc_mark=0`、`zc_in=0` 20/20；键=0 ⇒ 门禁行 0 条、`patches=2`、`zc_mark=0`、`zc_in=0` 22/22；四轮均无本插件 ERROR。
  - 早期第 5 轮实测确认候选判据（`fmt 23 + RT|SRV + 1 mip/array/sample + ≥1280×720`）会命中多张同规格 1080p RT，真实输入为每批 3 张中的第 2 张（序号随场景推进 2→5→8→11），已由「张数 8→16 + 弱引用活跃回收」消除耗尽风险。
  - 将厂商常量临时改为 `0x1002` 的一次性试验构建在 NVIDIA 上验证了非放行分支 fail-closed（`action=deny`、`zc_mark=0`、`zc_in=0` 18/18、0 错误）。

**影响**：仅影响显式开启 `FfxZeroCopy=1`（及 `FfxZeroCopyOutput=1`）且满足 `FbUpscaleBackend=native`、`FfxAsyncUpscale=0` 与放行厂商的用户；默认 `0` 无影响。

**未验证（NOT VERIFIED）**：
- Intel（`0x8086`）与未识别厂商（`vendor=0`）：仍由厂商门禁 fail-closed 回退；AMD RDNA2/RDNA3 等其它代际尚未逐代实测（已实测 RDNA4 / RX 9070 XT）。
- AMD 10 分钟以上长会话稳定性（当前覆盖约 1.5 分钟 / 19,456 帧）。
- 交换链 `ResizeBuffers` / 窗口模式切换导致的输出尺寸变化路径。
- 并发存活超过 16 张触发预算上限后的实机回退（仅 E1 探针验证）。
- 性能收益：未做 PresentMon A/B，**不得**对外声称改善帧率。

**推进需要什么**：
1. 在 RDNA2（默认同步）或 RDNA4 上以 `FfxZeroCopy=1`、`FfxZeroCopyOutput=1`、`FfxAsyncUpscale=0` 跑 10 分钟以上长会话；若需放行 Intel（`0x8086`），须先完成下方「厂商门禁的扩展步骤」的 E1 + E2。
   - 历史偶发记录：2026-11-28 首次门禁构建进入世界时在 `ReShade64.dll`（RenoDX）崩溃一次（`0xC0000005 @0x1311ce`），随后同构建重跑 3 次均正常，判定与门禁无因果证据。
2. 用 `DX11FSRBRIDGE_DIAGNOSTICS=OFF` 发布构建（关 `upscale=debug`）+ 提权 PresentMon 做键 `0`/`1` 三段 A/B，改善 <1% 按规范写「未测出收益」。
3. 若后续决定默认开启，需同时将两键加入 `scripts/Deploy-Bridge.ps1` 的 `$configValues`（当前有意不加，避免部署覆盖用户手改的 opt-in）。

**相关代码位置**：`Dx11FsrBridge/Dx11FsrBridge.cpp`（`Config::ffx12_zero_copy`、`need_create_texture_hook()`、`zc_input_candidate()`、`hooked_create_texture_2d()`、`k_zc_vendor_nvidia`/`g_adapter_vendor`/`g_zc_gate_state`/`g_zc_gate_loser_seen`/`zc_vendor_gate`/`zc_gate_loser_skip`/`record_adapter_info()`、`ZcBudgetToken`、`zc_register_mark`）；`Dx11FsrBridge/FfxBackend.h`（`zero_copy_injectable()`/`zero_copy_requested()`）；`Dx11FsrBridge/FfxBackend.cpp`（`ZcInput`、`set_zero_copy()`、`zero_copy_enabled()`、dispatch 决策块、`release_zc_inputs()`）；`Dx11FsrBridge/Dx11FsrBridge.package.ini`。

### 厂商门禁的扩展步骤（面向后续接手者，2026-11-28 补；2026-12-04 更新）

门禁**只有一处判据**：纹理创建钩子里的 `vendor_allowed = (gate_vendor == k_zc_vendor_nvidia || gate_vendor == k_zc_vendor_amd)`；结论写入粘滞三态 `g_zc_gate_state`（`undecided` / `allow` / `deny`），一次判定、本进程不再重判。要继续放行其它厂商（如 Intel `0x8086`），**只改那一处谓词并同步 `need=` 允许集合格式串**，不需要动其它任何地方。

**必须遵守的边界**（改动下面任一处都会让门禁失效或误伤别的键）：

1. 不要把这个条件塞进 `need_create_texture_hook()`：钩子安装早于适配器路由（此刻厂商未知 ⇒ 条件恒假 ⇒ 钩子永不安装），且该谓词还被纹理创建追踪与 LDR 终态两个诊断键共用。
2. 不要改判定时机：必须在厂商已落值、纹理创建时判定；`g_adapter_vendor == 0`（未知）时 fail-closed 是刻意行为，不是缺陷。
3. 不要改 `zero_copy_injectable()`：它判的是「后端类型 + 异步交叠」，与厂商正交。
4. 不要为放行而放宽 `zc_input_candidate()` / `zc_output_candidate()` 的尺寸/格式判据与张数/字节预算：那些决定「哪些纹理值得共享」，不是「本厂商能否共享」。

**放行后仍然可能不生效**：注入还要求 `FbUpscaleBackend=native` 且 `FfxAsyncUpscale=0`，否则日志给出 `reason=backend` / `reason=async`、`inject=off`。

**改代码之前必须先拿到目标厂商的证据链**（顺序不可颠倒）：

1. **E1 探针**：确认该驱动下「D3D11 创建时注入 `0x802` 的纹理」能被 D3D12 打开并按 typed SRV 正确读取（NVIDIA 上的实测口径：打开后 flags 含 `ALLOW_UNORDERED_ACCESS`、typed SRV 逐字节比对 `diff_bytes=0`）。失败形态是**黑屏/花屏而不是报错**，所以这一步不能只看返回值。
2. **E2 实机**：用放行后的构建按本节的观测口径跑（输入侧 `zc_mark` / `zc_first_hit` / 采样派发行的 `zc_in=1`；输出侧 `zc_out_mark` 与 `zc_out=1`），至少覆盖两次场景切换与 10 分钟以上连续运行。
3. **失败即回退**：若出现黑屏/花屏/崩溃，保留失败记录并把门禁改回单厂商（按仓库规范标注被证伪的结论，而不是删掉记录）。

**多厂商日志口径（2026-12-04 已落地）**：门禁日志行的 `need=` 已改为允许集合格式（当前 `need=0x10DE|0x1002`），后续再扩展厂商时同步追加至该集合即可。

**刻意不做的事**：目前**不**提供 ini 键或环境变量来关闭厂商门禁。理由：该路径的失败形态是黑屏，把开关暴露给用户等于把未验证组合的风险直接下放；实验者要验证，请改上面这一处谓词并自行构建（产物不随包分发）。

---

## 22. issue #29 后续：TextureLoader 失败终态已落地，但 `.dds↔.gdds` 回退、性能骤降与多设备覆盖仍缺

**现状**：2026-12-21 已把 `TextureLoader` 的加载失败 / `max_texture_side` 跳过改为 per-(hash, device) 终态（`ReplacementEntry::load_states`）：`ExecuteLoadTask` 失败后在 `g_lock` 内按设备记 `Failed`/`Skipped`，仅首次转换在锁外打一行 `[fail]`/`[skip]`；`HookCreateTexture2D` 与 `HookSetShaderResourcesCommon` 对终态设备不再 `EnqueueLoad`，绑定时在锁外 `ActiveRemove`，终态 hash 的新原纹理不再 `ActiveAdd`。本机 E2（`EnableTextureLoader=1`，3345 个 `.dds` 临时改名 `.gdds`）：修前 48.704 s `230,308` 条 `[fail]` / `41.46 MB` → 修后 `35` 条（35 个不同 hash）/ `11,083 B`；正常回归（恢复 `.dds`）`[HIT]=20`、`[srv]=11`、`[fail]=0`；`max_texture_side=1` 的 skip 分支 `17` 条 / `17` hash 无重复。

**仍待解决 / 未验证（NOT VERIFIED）**：
1. **`.dds` ↔ `.gdds` 扩展名回退未做**（issue #29 期望 1）：ini 写 `.dds`、磁盘只有同名 `.gdds` 时现在只是不再重试/刷日志，hash 仍 `bound=0`。`mod_ini.cpp` 仍原样拼路径；本机没有真实 GDDS 样本，无法做 E2。
2. **「GPU 占用与帧率骤降」未复现**：本机修前复现只有日志风暴；`ffx12_instance` 稳态 `85.24/s` vs 基线 `86.19/s`（`−1.1%`），无 GPU 占用计数器数据。需在同分辨率（`2560×1440` 输出 / `2048×1152` 渲染）或 Windows GPU Engine 计数器下做同场景 A/B。
3. **多设备 / 并发 / 显存淘汰重载 / observe_only 未实机覆盖**：本轮 E2 仅单设备，上述分支只有代码审核（E0）。并发同步加载仍可能两线程各做一次文件 I/O（最多两次，日志只一次），按 D3D11 immediate context 单线程约定接受。
4. **终态槽位每次绑定仍会重复 `ActiveRemove`**：同批有其它成功替换资源使 `g_activeCount>0` 时仍会取 `g_activeMutex` 线性扫（首次移除后为 no-op）；优化需一次性标记或前置 `g_activeCount==0` 快返。
5. **`EnqueueLoad` 早退不置终态**：`!device` / `!loader` / `gdds_enabled=0` / `gdds::Failed()` early return 不写 `load_states`（无日志风暴与文件 I/O，已知 MINOR）。
6. **`[stat]` 的 `active=0` 未取得**：本轮仅能 `stop_game` 强停，无 `[stat]` 行，缺正常退出条件验证。

**推进需要什么**：1) 决定是否做 `.dds↔.gdds` 回退并准备真实 GDDS 样本；2) 做 GPU 计数器 / 同分辨率 A/B 证明性能后果；3) 按需补多设备/淘汰/observe 的 E2；4) 评估 `ActiveRemove` 重复扫描与 `EnqueueLoad` 早退终态；5) 找可正常退出的测试路径核验 `[stat]`。

**相关代码位置**：`TextureLoader/TextureLoader.cpp`（`ReplacementEntry::load_states`、`FindLoadState` / `LoadStateBlocksDevice` / `SetLoadState`、`ExecuteLoadTask`、`HookCreateTexture2D`、`HookSetShaderResourcesCommon`、`EnqueueLoad`）、`TextureLoader/mod_ini.cpp`、`TextureLoader/dds_loader.cpp`、`TextureLoader/ARCHITECTURE.md`。

---

## 23. `NgxMvPrecisionUpgrade`（NGX 专用 16-bit MV/RT 池精度升格，opt-in 默认 `0`）：HDR10 + `Ngx12Backend` + DLSS-G 路径已通过 E2，SDR / D3D11 NGX / 关闭分支仍待实机覆盖

**现状**：2026-12-24 落地 NGX 专用 opt-in 键 `NgxMvPrecisionUpgrade`（默认 `0`；`scripts/Deploy-Bridge.ps1` 走 `Set-IniValueIfMissing` 双侧补 `0` 不覆盖手改）。仅在 `DX11FSRBRIDGE_ENABLE_NGX` 且运行期 `ffx12::backend() == BackendKind::Ngx` 时生效（`FbUpscaleBackend=native` 或非 RTX `auto` 永不升格）。开启时在 `CreateTexture2D` 将符合条件的 `R10G10B10A2_TYPELESS`（`bind=0x28`、`w>=640 && h>=360`）池升格为 `R16G16B16A16_UNORM (11)`，通过 `CreateSRV/UAV/RTV` 钩子重映射 `23/24 -> 11`；`Mv16TrackToken` 无锁令牌随销毁回收 256 槽登记表，满表与创建失败均 fail-open 按原 `desc` 重建。`NgxDlssG` 检测到 `fmt=11` 时跳过 10-bit 去量化（`mv_dequant_skipped reason=mv16_unorm`）。

**已验证（E1 / E2）**：
- **E1**：六道 NGX 门禁全绿、`NGX=OFF` 独立构建 0 错、`MvPrecisionUpgradeTest` 与 `Ngx12BackendTest` 通过，独立前置与代码审核均 `PASS_WITH_NOTES`。
- **E2（RTX 4070 SUPER，4K HDR10，`NgxMvPrecisionUpgrade=1`，`FbFrameGen=1` / 旧键 `NgxDlssg=on`，`9,216` dispatches）**：`fmt=23->11`；跨 2 场景升格 8 张（6×4K + 2×1080p，全 `tracked=1 token=1`），切场景槽位回收复用正常，各类 fallback/view_fail/unexpected_view 均 0；`fsr2_id_sig fmts=c11/d19/m11/o0_48/o1_23`、`mv_dequant_skipped reason=mv16_unorm`、`native_faults=0`、`sl_shutdown_before_exit res=0`、画面正常。原型读回确认 `off10_pct=98.8%~99.2%`、连续 1-LSB 16-bit 步进，Visualizer 网格状假边缘消失。

**仍待解决 / 未验证（NOT VERIFIED）**：
1. **SDR 会话与 D3D11 `NgxBackend` / 纯 DLSS SR 路径（`FbFrameGen=0`）未做 E2**：当前仅有 E1 覆盖。
2. **`NgxMvPrecisionUpgrade=0` 默认关闭分支回归局未单独跑**：E1 已验 `=0` 不挂槽位 `7/8/9`，缺一局实机零异常回归。
3. **显存成本与长跑稳定性未量化**：4K 下约增 ~200 MB 显存（估算，非实测）；无长会话显存曲线与 PresentMon A/B（不得声称帧率收益）。
4. **已知 MINOR（不阻塞放行）**：三类视图钩子共用 `g_mv16_view_fail_logged` / `g_mv16_unexpected_view_logged` 前 8 条配额；`NgxDlssG` 在 `dispatch_dequant_mv` 门控内每帧调 1 次 `fi->motion->GetDesc`；诊断构建下极罕见 `tracker_full` 分支未复位 `effective_desc = desc`；`SetPrivateDataInterface` 失败保持 `tracked=1` 时理论地址复用误重映射风险；`FfxBackend.cpp` 的 `g_backend` 为非原子既有变量；`=1` 且 `FbUpscaleBackend=native` 时仍挂空转钩子（运行期严格拒绝升格）。

**推进需要什么**：1) 补跑 SDR、纯 DLSS SR（`FbFrameGen=0`，含 D3D11 `NgxBackend`）及 `=0` 回归局；2) 据此再评估是否默认改为 `1`；3) 按需独立清理上述 MINOR。

**相关代码位置**：`Dx11FsrBridge/MvPrecisionUpgrade.h`、`Dx11FsrBridge/MvPrecisionUpgradeTest.cpp`、`Dx11FsrBridge/Dx11FsrBridge.cpp`（`mv_precision_tracker`、`Mv16TrackToken`、`hooked_create_texture_2d`、`hooked_create_srv`/`hooked_create_uav`/`hooked_create_rtv`、`need_mv_precision_view_hooks`、`load_config`）、`Dx11FsrBridge/Ngx12Backend.{h,cpp}`、`Dx11FsrBridge/Ngx12BackendTest.cpp`、`Dx11FsrBridge/NgxDlssG.cpp`、`Dx11FsrBridge/NgxBackend.cpp`、`Dx11FsrBridge/Dx11FsrBridge.package.ini`、`scripts/Deploy-Bridge.ps1`。

---

## 24. RX 7900 XT（RDNA3）开启 FFX FG `3.1.6` 异步交换链时，传送后偶发总帧率锁死 60 Hz（`59.7 FPS = 29.8×2`）

**现状（E2 / E3，2026-12-27）**：RX 7900 XT（RDNA3，驱动 `32.0.32031.5009`，`2560×1440` SDR，`mode=ffx_fg_async`，`FFX FG 3.1.6`）在传送读图后，插帧输出帧时间阶跃并死平在 `16.69 ms`（总帧率 `59.7 FPS`，原始帧率被压半至 `29.8 FPS`，而上采样耗时仅 `2.54 ms`、GPU 未满载）。
- **已验证现象**：① `Alt+Tab` 切焦点仅缓解；② 关闭 Anti-Lag 2 仅缓解；③ 启用 **直派发帧生成（`FfxFgDirectDispatch=1`）** 绕过 `FrameGenerationSwapChainDX12` 后彻底解决；④ 同系统版本下 RX 9070 XT（RDNA4）手动切至 FG `3.1.6` 未复现。
- **已证伪尝试**：在 `execute_ffx_fg_present_job` 的 `run_fg` 切态（`true → false → true`）前后补充 `wait_fg_presents_locked()`、恢复首帧重下发 `FramePacingTuning`（`pacing_rc=0`）并强制 `prep.reset=true`；RX 7900 XT 实测恢复首帧参数全部正常（`sync=0 eff_flags=512 [ALLOW_TEARING] fs=0 pacing_rc=0 hr=0`），但随后 6.15 s 仍被 `FrameGenerationSwapChainDX12` 锁在 `29.6 × 2 = 59.2 FPS`（该试验改动已撤回）。

**影响**：仅影响在 RDNA3 / 部分显示环境下走 `ffx_fg_async`（`FfxFgDirectDispatch=0`）且使用 FFX FG `3.1.6` 的用户；开启 OSD 中的「直派发帧生成」并保存 INI 可稳定规避（代价为不走交换链独立 UI 通道，回落 HUDLess 合成）。

**推进需要什么**：若需在不切直派发的情况下根治，需在可稳定复现的 RDNA3 环境定位 `FrameGenerationSwapChainDX12`（v3.1.6）丢失 Tearing / 触发 60 Hz 同步的具体触发条件（如独立 UI 注销/重注册、`allowWaitForSingleObjectOnFence`、或上游新版 `amd_fidelityfx_framegeneration_dx12.dll` 是否修复）；或者评估更多 RDNA3 样本后再决定是否针对仅支持 3.1.x 的设备调整默认模式。

**相关代码位置**：`Dx11FsrBridge/D3D12SwapChainProxy.cpp`（`execute_ffx_fg_present_job`、`execute_ffx_fg_direct_dispatch_locked`、`FfxApiSwapchainFramePacingTuning`、`wait_fg_presents_locked`）。

---

## 46. DLSS-G 与 XeFG 在运动轮廓处的黑线差异待同条件验证（暂缓）

**现状与影响**　玩家反馈 XeFG 转镜时看不到黑线。现有两组记录的输入分辨率和插帧倍率不同，无法区分后端差异、输入差异与深度及运动矢量膨胀的影响。直接缩窄保护范围可能让角色或静态栏杆的黑线复现。

**恢复条件**　当前保留 DLSS-G 的 `auto`。运动时角色附近的背景直线仍可能弯曲。暂缓继续调整膨胀和开发半分辨率深度与运动矢量原型。若上游模型或接口发生相关变化、出现可复现的画质回退，或取得能确认生成帧身份和实际输入尺寸的同条件样本，再评估。

**恢复后如何验证**　固定超分、输入输出尺寸、真实帧率、2× 插帧和镜头路线，先在两端关闭桥接层膨胀，对比能够确认身份的生成帧。再单独恢复 DLSS-G 的 `auto`，同时检查轮廓暗影与背景直线弯曲。记录实际后端、资源尺寸、运动单位及 `motionVectorsDilated` 的传递情况。区分整条路径的表现与具体融合阶段的因果证据。

**相关代码**　`Dx11FsrBridge/NgxDlssG.cpp` 的 `on_upscale_submit`、`dispatch_dilate_mv`，`Dx11FsrBridge/XeFg/XeFgNgxParams.h` 的 `set_motion_params` 和 `Dx11FsrBridge/XeFg/XeFgSwapChain.cpp` 的 `DLSSG.MVecs` 等输入绑定。

---

## 48. 输入边界诊断探针：场景归属、异常记录上限与退出安全待验证

**现状（E1）**　诊断侧车的自动模式 `Enable=1` 仍在启动时抓取，`MaxEvents` 只限制已启动的包。限额为 1 时，连续 6 次不安全互操作拒绝或一个在途包加 5 次忙丢弃均可产生 6 份元数据。手动模式 `Enable=manual` 只允许一次请求，要求独占新目录；轮询及焦点切换可能漏采。DLL 分离后不再依赖普通退出回调排空，子进程测试不替代真实进程退出。

**软件渲染下的校准待验证**　托管 CI 使用 Microsoft Basic Render Driver 时，普通和手动两个 D3D11On12 强制移除设备的子进程均在写完成功标记后以 `0xC0000005` 异常退出。本机显式选用 WARP 时两者均退出 `0`，未复现异常。软件渲染测试暂缺强制设备移除覆盖。需在托管环境复测通用 D3D11 用例并核对 `[SKIPPED]` 摘要，隔离运行两个子进程并采集异常调用栈，再决定何时恢复软件渲染下的强制移除用例。见 `Dx11FsrBridge/ResearchCaptureTest.cpp` 的 `run_child_device_removed`、`test_child_lifecycle` 和 `.github/workflows/compile-check.yml` 的诊断测试步骤。

**实机边界（E2）**　4K DLAA、HDR10、NGX D3D11 直接路径下，自动模式首两笔可按代次、实例低位、帧号、reset、输入和输出资源对上成功派发，但帧号均为 1 且早于首次记录的 FG 开启和后续实例切换。手动模式已完成三局前台单次采集与正常进程退出验证：产出唯一 A/B 同调用派发收据（`dsv_bound=false`，选源前后颜色、深度、运动各自逐字节一致），退出无 `device_removed` 或 `DXGI_ERROR`。另有 `backend_name=ngx` 与 `selected_version=ffx/FSR4`、`pq_chain_active=false` 并存，而 NGX 自身报告 PQ 线性链已启用——派发前 FFX 状态不能代替 NGX 生效参数。（注：同帧上游绘制/实时 DSV 深度缺口、镜头转动半透明描边 MV 缺失及 `t4`/`t7` 溯源等研究结论已分别在 §50 与 §51 完成并推进，本条仅聚焦探针自身边界与 CI 异常。）

**影响**　首批自动样本可能来自加载期，按帧号单独配对会合并不同事件。自动模式持续拒绝时可能反复写元数据，复用目录可能覆盖旧样本。手动模式只有等待日志、无终态文件时，无法区分未触发、后续无收割入口和写入失败；不得由此推断不存在目标 draw。未编译诊断模块的生产路径不受影响。

**推进需要什么**　1) 隔离排查托管 CI Microsoft Basic Render Driver 下强制设备移除子进程的 `0xC0000005` 调用栈；2) 独立核对跨进程目录竞争、过期裁决与渲染领取并发边界，使测试超时阈值与配置同源；3) 评估自动模式拒绝记录总上限与手动模式无文件时的可观测性，并在元数据中分别标明派发前观测值与实际后端生效状态来源；4) 如需进一步追查选源前已存在的分数 `B` 通道语义，可基于现有探针另行定向溯源。

**相关代码位置**　`Dx11FsrBridge/Dx11FsrBridge.cpp`（`initialize`、`try_fb_upscale_draw`）、`Dx11FsrBridge/ResearchCapture.cpp`（`manual_poll`、`DrawCapture`、`submit_manual`、`observe_pre_selection_impl`）、`Dx11FsrBridge/ResearchCaptureTest.cpp`（`test_manual_logic`、`test_manual_failures`、`run_manual_detach`）、`Dx11FsrBridge/FfxBackend.cpp`（`selected_version_name`、`pq_chain_active`、`create_flags_hex`）。退出路径核对桥的 `final_shutdown`、`DllMain` 与探针的 `detach_on_process_exit`、`shutdown`。

---

## 50. NGX 实时 DSV 深度（已默认开启 `1`）、半透明描边 MV 修复（默认 `0`）及高速膨胀半径权衡

**现状（E1 + E2 + E3）**　针对冻结深度缺失前景深度与半透明描边缺失 MV 写入两类数据源头缺陷，已完成 4K DLAA + DLSS-G 2× 受控单变量实机对比（按高频能量对齐真实帧与生成帧）及两轮多场景巡检；现已将 `NgxLiveDsvDepth` 转正为默认 `1`（仅 NGX 后端挂钩追踪），`NgxTransOutlineMvRepair` 与 `NgxClothDepthRepair` 仍保持默认 `0`：
- **`NgxLiveDsvDepth`（第 1 层，默认 `1`）**：离线验证证实修复冻结深度缺口（`16,548` 像素严格更近，使 `vel3c` 对 `outside_cloth_d1` 放行率由 `0.68%` 升至 `70.80%`），`LiveDsvDepthTrackerTest` `131/0` 通过。默认仅 `ngx` 或 `auto` 后端挂接 `CopyResource`/`ClearDSV` 追踪，显式 `native`/非法后端不挂钩，`auto -> Native` 落位后关闭并清空追踪表；若 `auto -> NGX` 则不因钩子安装与适配器落位交错误关闭；运行时未命中自动回退冻结深度。兜底行为按侧区分：**DLSS-G 侧**在 `!live_dsv_depth_active` 时自动运行 `JFA` 兜底（不受 `NgxClothDepthRepair` 开关限制），**SR 侧** `NgxClothDepthRepair` 全仓库默认 `0`，仅在手动设为 `1` 时启用 SR `JFA`。中低速运镜（`~31–33 px/真实帧`）及静止待机下对比 `1` vs `0` 未测出肉眼收益，但配合双槽 `vel3c` 在高速甩镜头下可单独消除下段细长半透明飘带的边缘碎裂。
- **`NgxTransOutlineMvRepair`（第 2 层，默认 `0`）**：离线单遍修复命中 `210/210` 与 `771/773`（`0` 误报），`NgxTransOutlineMvTest` `219/0` 及 3 项等行对抗变异全红通过；但在中低速运镜（`~25–32 px/真实帧`）下，对比 `1` vs `0` **未测出可确证的肉眼正收益**（两组均未出现高速下的明显 1px 黑虚线，且配对帧存在姿势/飘带角度与武器消失动画混淆）。
- **高速甩镜头膨胀策略对比（`NgxDlssgDilateMv=auto` vs `12` / `6`）**：固定 `NgxLiveDsvDepth=1` 与 `NgxTransOutlineMvRepair=1`，在高速甩镜头（`~220–268 px/真实帧`）下，`manual 12`（旧两遍固定半径 `12`）与 `manual 6`（旧两遍固定半径 `6`）相对旧 `auto`（单槽 `vel3c r=6`）均**明显消除**了深色半透明飘带上贯穿的 1px 黑虚线/断续锯齿（`manual 12` 引入轻微全局边缘发糊及小前景周围约 `12 px` 块状光晕；`manual 6` 光晕约 `6 px`）。由此证实主因不是半径 `6` 不足，而是旧 `vel3c` 单槽最近点选点被外缘未写 MV 的静物像素（毒饵）提前截断。
- **`vel3c` 双槽前景优先与同层高速前景挽救（保持 `NgxDlssgDilateMv=auto` 半径 `6`）**：
  - `NgxLiveDsvDepth=1` + `NgxTransOutlineMvRepair=0`（4K DLAA，单压测）：在 `~228–256 px/真实帧` 下深色半透明飘带与蝴蝶结根部连续平滑、零 1px 黑白交替虚线，静止态与真实帧一致。
  - `NgxLiveDsvDepth=0`（手动开 `NgxClothDepthRepair=1` 走 SR 共享 `JFA=1`）+ `NgxTransOutlineMvRepair=0`（4K DLAA，白天同条件）：上段蝴蝶结/飘带根部干净连续（消除旧 `auto` 1px 虚线），白天蓝色伴宠光晕显著窄于 `legacy r=6/12`，静止态无退化；但在下段细长半透明飘带上，即便在严格更慢/同速区间（负向 `~208 px/真实帧`、正向 `~216–252 px/真实帧`）仍残留斑驳/噪点式边缘碎裂与飘离的暗色孤立像素点。
- **多场景实机巡检（均手动开启 `NgxClothDepthRepair=1`，即 `JFA=1` 为手动开启配置）**：`V4`（当前双槽前景优先 `vel3c`）`+ LiveDSV=1 + JFA=1` 实机运行 `6,145` 次派发、`5,122` 次相机回调 `0` 故障、`33` 次 `presented=2`、双端 `JFA` 因实时 DSV 激活而让位、`0` 报错，正常退出且用户目视无问题。
- **离线 D3D11 GPU 耗时回归与零语义优化（`V0`〔旧单槽 `vel3c` 基线〕 vs `V4`〔未优化双槽前景优先 `vel3c`〕 vs `V4_opt2F`〔当前生产特化 `vel3c`：2-bit 候选类型掩码 + `[loop]` 单份内联写回 + 早退后常量下沉 + 移除循环内中心 MV 缓存 + 纯静态简化分支〕，E1）**：此前 `V4` 在 `4K` 合成混合横甩/高速飘带场景（`mixed_panning` / `fast_ribbon_pan`）相比 `V0` 增加 `+0.22–0.25 ms`，合成高密度边缘压力场景（`dense_edges_near`）增加 `+1.55 ms`，着色器 `dcl_temps` 由 `14` 升至 `24`。现已向生产固定半径特化着色器合入 **`V4_opt2F`**（不含负收益相对偏移移位打包）：`r=6` 下 `dcl_temps` 由 `24` 降至 `19`，字节码 `26,732 → 26,664 B`，全部验证场景逐位 `0 diff`（与未优化 `V4` 及非特化回退路径严格一致）；RTX 4070 SUPER 离线 `ABBA` 配对基准（`4K dispatch`）显示：相对未优化 `V4`，`dense_edges_near` `-1,431 µs (-26.6%)`、`mixed_panning` `-196.8 µs (-20.0%)`、`fast_ribbon_pan` `-91.9 µs (-6.2%)`；相对旧单槽 `V0` 残差为：`4K` 合成混合场景（`mixed_scene`）`+16.6 µs (+2.19%)`、`mixed_panning` `+16.0 µs (+2.06%)`、陡坡未命中场景（`steep_miss`）`+14.9 µs (+1.21%)`、平坦背景/全前景早退场景（`flat_bg/all_fg`）`+20.7–21.6 µs (+6.09–6.61%)`、`dense_edges_near` `+164.4 µs (+4.49%)`、`fast_ribbon_pan` `+160.8 µs (+12.99%)`（仅离线合成时间戳微基准，无游戏内 PresentMon 端到端帧率 A/B 实测）。

**影响**　默认配置转为 `NgxLiveDsvDepth=1`、`NgxTransOutlineMvRepair=0`、`NgxClothDepthRepair=0`、`NgxDlssgDilateMv=auto`；升级部署通过 `Set-IniValueIfMissing` 保留用户显式写入的 `NgxLiveDsvDepth=0`。默认 `NgxLiveDsvDepth=1` 可在高速甩镜头下消除下段深色半透明飘带 1px 虚线与边缘碎裂；`V4_opt2F` 已将离线 GPU 耗时退化大幅收敛至距旧单槽基线约 `+15–164 µs`（合成混合场景 `+16 µs / +2.1–2.2%`），但新编译产物尚未经实机巡检与端到端帧率 A/B 验证。不建议将固定全局膨胀半径硬改为 `12`。

**推进需要什么**：
1. 对合入 `V4_opt2F` 后的新生产 DLL 补跑实机巡检（核验画质与稳定性），并在需要时继续评估 `fast_ribbon_pan`（`+160.8 µs`）与 `dense_edges_near`（`+164.4 µs`）相对旧单槽 `V0` 的剩余离线耗时差。
2. 补验纯默认组合（`NgxLiveDsvDepth=1` + `NgxClothDepthRepair=0`）与 `auto -> Native` 路径的实机表现，以及在 `NgxLiveDsvDepth=0` 下排查 1/4 分辨率 `JFA` 在细长半透明飘带下端的深度空洞。

**相关代码位置**　`Dx11FsrBridge/LiveDsvDepthTracker.{h,cpp}`、`Dx11FsrBridge/LiveDsvDepthTrackerTest.cpp`、`Dx11FsrBridge/NgxDlssGDilateHlsl.h`、`Dx11FsrBridge/NgxDlssG.{h,cpp}`（`dispatch_dilate_mv`、`ensure_trans_outline_frozen_depth_srv`、`set_trans_outline_mv_repair`）、`Dx11FsrBridge/NgxDlssGDilate3cTest.cpp`、`Dx11FsrBridge/NgxTransOutlineMvTest.cpp`、`Dx11FsrBridge/NgxBackend.cpp`、`Dx11FsrBridge/Ngx12Backend.cpp`、`Dx11FsrBridge/Dx11FsrBridge.cpp`（`load_config`、`install_context_hooks`、`apply_backend_auto_result`）、`Dx11FsrBridge/Dx11FsrBridge.package.ini`、`scripts/Deploy-Bridge.ps1`。

---

## 51. GitHub Issue #58：幽境危战紫色裂隙折射波后方草地拖影（`t4` 透明蒙版假设已证伪，待补复现条件）

**现状（E2 实机证伪 + E1 反汇编核验 + 录屏核验）**　围绕 Issue #58（半透明扭曲特效后方草地在转视角时拖影，原生 FSR 2 清晰而桥接下 NGX DLSS / FFX FSR 3.1.6 拖影）完成了源码核查、诊断探针补强、两轮实机抓取与 9 份目标 DXBC（`fxc /dumpbin`）离线反汇编：
- **`t4`（`R8_TYPELESS / view=R8_UNORM`）不是防拖影蒙版**：两轮实机帧追踪证实 `t4` 仅在 G-buffer 不透明阶段写入（`RTV 3`，`475` 次），延迟光照后零写入；ROI 仅 `9` 个离散值 `{0, 2, 3, 4, 5, 8, 15, 21, 22}`（最大 `22/255`），对应模板材质类别。原生 FSR 2（`ps=0xFEAC669E48FD931E`）经 `ubfe(2, 6)` 仅取高 2 位；高 2 位 `== 1` 时反而执行 `max(current, history)` 并置 `o0.x = 1.0`（抗闪烁锁历史），为 `0` 时走常规速度自适应邻域裁剪。**绝不能**直接喂给 `dispatch.transparencyAndComposition` 或 `Bias_Current_Color_Mask`。
- **`t7`（`R8G8B8A8_TYPELESS / view=R8G8B8A8_UNORM`）不参与防拖影**：反汇编证实 `R16_FLOAT` 中间纹理（`ps=0x25180CED807AD7CB` / `0xBE162B710C1BFC29`）实为带 dither/alpha-test 的 16-bit 浮点深度；`cs=0x1BE96F5F3C9121A7` 仅对 `0.15 < motion.B < 0.85` 像素（及其 4-邻域深度连续区）按编码方向角做 `2N+1`（`N∈[2..8]`）点深度感知 1D 定向平均模糊并输出 `float4(blurred_rgb, 1.0)`；原生 FSR 2 仅对其做 `lerp(current_color, t7.rgb, t7.a)`，不参与历史权重或裁剪。
- **原生 FSR 2 的硬清历史闸门与上游写入逻辑**：`ps=0xFEAC669E48FD931E` 真正强制清历史的是 **`Color.A > 0`（`t0.w`）**（设 `r3.x = lerp(0.95, 1.0, saturate(length(MV) * 6000))`，移动时历史上限归零并关抖动偏移）与 **`Motion.A > 0.25`（`t3.w`）**（直接置 `r3.x = 1.0`），配合移动时从 `2.0 * |luma_diff|` 收窄至 `0.1 * |luma_diff|` 的邻域裁剪。上游反汇编证实：`Color` 写入者（`ps=0x218A0A25E9147BD5`）仅按全局开关 `cb0[104].x > 0.5` 把 Rec.709 亮度写入 `o0.w`（否则恒 `0`），不读逐像素扭曲蒙版；`Motion` 背景 Pass（`ps=0x74E5B61C7D20BE61`）透传 G-buffer `RTV 6` 中 `|t0.x| > 0.005` 或 `t0.w > 0.5` 的像素（其余 `o0.zw = 0`），动态物体 Pass（`ps=0xC67DF74E30E43FFF` / `0xD6A9E6978719881C`）仅在抖动淡出（`fade < 0.95`）时置 `Motion.A = 1.0`。
- **报告者录屏特征与本地复现边界**：报告者 `1920×1080` SDR 60fps 录屏显示，拖影集中在璃月幽境危战紫色裂隙周期性向外扩散的透明球形折射波边界内部（镜头微动时球体内草地糊成均质色块，边界外草地保持锐利，波面扫过后约 `0.3–1` 秒恢复）。本地 4K HDR10（`1920x1080 -> 3840x2160`，NGX 默认预设 / Preset K，`FbUseReactiveMask=0/1`）在同一地点暂未复现。

**影响**　已排除 `t4`/`t7` 误接线方向，但尚未在复现帧上锁定原生 FSR 2 与桥接后端观感差异的真实触发源；生产渲染路径未作改动。

**推进需要什么**：
1. 等待报告者补充复现时的游戏内画质设置（特效质量、场景细节、动态模糊、泛光）与 `FbTransparentJitter=1` 对照结果。
2. 若在紫色裂隙透明球形折射波扫过草地瞬间能够稳定复现，抓帧核验 `Color.A`（是否打开 `cb0[104].x`）、`Motion.A > 0.25` 及 G-buffer `RTV 6` 是否被该球体改写；否则差异可能源于原生 FSR 2 与 DLSS/FSR 3.1.6 的移动邻域裁剪策略不同。

**相关代码位置**　`Dx11FsrBridge/Dx11FsrBridge.cpp`（`fixed_slot_identify`、诊断采集块、shader dump 钩子）、`Dx11FsrBridge/FfxBackend.cpp`、`Dx11FsrBridge/NgxBackend.cpp`、`Dx11FsrBridge/Ngx12Backend.cpp`、`Dx11FsrBridge/ResearchCapture.{h,cpp}`、`Dx11FsrBridge/ResearchFrameTrace.{h,cpp}`、`Dx11FsrBridge/ResearchShaderDump.{h,cpp}`。

---

## 52. NGX 角色界面在原生保护窗口内快速重入待验证

- **现状与影响**　4K HDR10、NGX 超分、DLSS-G 2×、`FbSingleInstancePick=0` 下，6 次返回大世界的相邻成功超分派发均相差 1 个 Present。实测最短切换间隔为 686 ms，未覆盖 500 ms 内再次打开角色界面的情况。此时角色实例可能仍受原生保护窗口限制。
- **推进需要**　在游戏允许的最短间隔内退出后重新进入，对照 `return_hit`、成功派发的 Present 序号和目视画面，检查是否有超分中断、回切反复或 UI 错位。
- **相关位置**　`Dx11FsrBridge/Dx11FsrBridge.cpp` 的 `try_fb_upscale_draw`、`k_p1_native_release_ms` 和 `Dx11FsrBridge/FbFamilyTakeover.h` 的 `p1_apply_return`。

---

## 已解决

> 历史已关闭条目已按 `AGENTS.md` §一.7 收敛为索引表（共 53 条），完整上下文与实现细节请通过对应提交（`git log`）查证；编号留空不复用。

| 日期 | 原编号/类别 | 主题与核心结论 | 定位提交/依据 |
|---|---|---|---|
| 2027-01-02 | 原 §49 | DLSS-G `streamline_gap_reset` 同帧重复设置不同常量修复（E1 `NgxH4ConsistencyTest --strict-h4` 145/0 + 常规 E2 11,268 派发零报错；前台 >1s `streamline_gap_reset`、`reason=camera_switch` 命中日志与 `om_guard` 异常路径仍 `NOT VERIFIED`） | `bed08e7`、`36852d5`、`52ed6e7` |
| 2027-01-01 | 原 §47 | N 卡 DLSS-G 前台/切回掉帧（D3D11 动态 VB/IB 重命名池耗尽）修复：1×1 占位链默认仅建链 `DX11FSRBRIDGE_D11_BOUNDARY_CREATE_ONLY=1` + Streamline 立即等待，E2 消除 `CResource::Map` 阻塞与监测跳数（长时切后台、XeFG `streamline_bg` 与等待时机独立 A/B 仍 `NOT VERIFIED`） | `dd3ebae`、`45c341d`、`2715021` |
| 2027-01-01 | 原 §19 | `FbLowLatency` / NVIDIA Reflex（默认 `on`，旧称 `NgxReflex`）Phase 1/2 Render 线程精准边界与诊断遥测已过 E2，原生 PCL Stats ETW / `PC_LATENCY_PING` 握手已接入（原生 `off`/`boost`/热切/PCL Stats E2、`low_lat` 翻转与外部 A/B 仍 `NOT VERIFIED`） | `1763b8b`、`5509a51`、`6724689` |
| 2026-12-29 | 原 §45 | NGX D3D12 创建失败后仅切换超分预设无法重试：扩展 `should_retry_create` 并引入 `CreateFailLatch`，统一记录预设快照 | `git log --grep="实际创建超分预设纳入 D3D12 可重试失败快照"` |
| 2026-12-29 | 原 §44 | NGX D3D12 队列排空失败时的资源延后与单次回收：新增 `QueueDrainStatus`/`RetiredGenerationQueue`，未确证排空延后退休，退出零 `Release` | `git log --grep="队列排空失败时延后并单次回收"` |
| 2026-12-29 | 原 §43 | DLSS-G 膨胀低速背景扭曲与高速黑环取舍：`auto` 升级为 `kDilateMvVel3cHlsl` 双来源轮廓 + 相对速度自适应（失败回退 `legacy`）；后续高速双槽优化见 §50 | `git log --grep="双来源轮廓与相对速度自适应"` |
| 2026-12-29 | 原 §42 | HDR10 下 NGX PQ 转换与零拷贝成本分离：配对实测后决定保留 FP16 | 无代码改动（实测决策关闭） |
| 2026-12-29 | 原 §41 | D3D11 Reactive Mask 同实例热切一致性：`NgxShaders` 双变体懒编同步选型，每帧无条件写 `BiasCurrentColorMask`，`g_use_reactive` 原子化 | `git log --grep="修复 D3D11 Reactive Mask 同实例热切"` |
| 2026-12-28 | 原 §20 | `FbFrameGen` + `FbFrameGenBackend=ngx`（DLSS-G，旧键 `NgxDlssg`）主链、HDR10/SDR `UIAlpha`、无锁相机矩阵、静态世界 MV 去量化（`NgxSrMvDequant` 自 `82abd35` 默认 `0`）、`NgxClothDepthRepair`、多实例交棒、Reflex Boost 热切与 SDR RTV 缓存均已落地并过 RTX 40 2x E2（`eEnableFullscreenMenuDetection`、`FGOutput=DLSSG` 嵌套、RTX 50 真 MFG 与外部 A/B 仍 `NOT VERIFIED`） | `ec96fa2`、`5e4e78d`、`759cdf7`、`9954001`、`00867a5`、`82abd35`、`07f30ec`、`5509a51`、`4a4bc07` |
| 2026-12-22 | 原 §21 | DLSS-G 帧生成路径性能改动验证收口：回退延迟 `Wait(next_v_post)`、修复 `ngx_dlssg_prof` 64 位窄化、`kFlipUiAlphaHlsl` 32×8 降本 `-60.4%` GPU 耗时且 PresentMon 3×2s 端到端无可测 FPS 差（其余旧单项拆分与 Nsight Systems 时间线不再单独推进，标 `NOT VERIFIED`） | `5ec3e1c` / `git log --grep=ngx_dlssg_prof` |
| 2026-12-19 | 原 §18 | `FfxComputeQueue`（默认 `1`，RDNA2 与同步模式 `0`）已在 RX 9070 XT 通过 E1 Debug Layer + E2 17,408 帧 + 实机 A/B（`+6 FPS / -0.13 ms/帧`；跨厂商/RDNA2/RDNA3 逐代实测与 OptiFG 共存仍 `NOT VERIFIED`） | `git log --grep=FfxComputeQueue` |
| 2026-12-06 | 原 §31 | `ensure_depth_src_srv` desc 每帧内省改为身份缓存：移入重建分支，命中零 D3D 调用 | `git log --grep="深度 t0 视图的 desc"` |
| 2026-12-05 | 原 §40 | 零拷贝三条 D3D 副作用入账：`kSideEffects` 44→48 条（颜色/输出方向守卫及调用） | `b4072fa` / `git log --grep="零拷贝三条 D3D 副作用入账"` |
| 2026-12-05 | 原 §39 第二件 | 参数袋读侧「回读覆盖」由形状守卫覆盖：`check_t16` 新增腿 i、正则与 T-15 同源并补负例 N44 | `git log --grep="create_feature 写入点增加回读覆盖判据"`、`git log --grep="专属负例 N44"` |
| 2026-12-05 | 原 §39 第一件 | 生成侧 `CreateFeatureInputKey` 字段清单改由形状守卫覆盖：`check_t6` 从三处扩至六处互校 | `git log --grep="key 字段集互校由三处扩到六处"` |
| 2026-12-05 | 原 §38 第一组 | `g_hdr` / `set_hdr` 死状态清理：删除只写不读全局 `g_hdr` 与零调用 `set_hdr(bool)` | `git log --grep="删除 g_hdr/set_hdr 死状态"` |
| 2026-12-04 | 原 §37 | 主链失败返回补限频日志与 `qpc_us` 处置：四条静默失败路径补独立限频槽；保留现有 `qpc_us` 计时点 | `git log --grep="给四条静默失败路径补限频日志"` |
| 2026-12-04 | 原 §36 | `ffx12_dispatch` 的 `fmt=` 在 ngx 下改为 `fmt=-/-/-/- fmt_src=init_mirror`（`ffx12` 分支逐字节不变） | `git log --grep="ngx 后端下 ffx12_dispatch 的 fmt="` |
| 2026-12-04 | 原 §32 | 深度格式映射两表差异与未覆盖格式族：决定维持现状（不扩表、不对齐） | 决策条目（无代码改动） |
| 2026-12-04 | 原 §16 | FbUpscale 独立 depth 提取与 motion 解码拆分 `depth_cb`/`motion_cb`/`merged_cb`，消除共用 `b0` 隐患 | `git log --grep=depth_cb` |
| 2026-12-04 | 原 §11 | Draw 路径 PS 门控新增 64 槽无锁已见环形表与 `first_sight` 无条件放行观测 | `git log --grep=first_sight` |
| 2026-12-04 | 原 §9 | 发布构建明确按设计不默认装 `Present` 钩子；补 `TransparentJitterHook` 帧号回退与 present 日志闸门 | `git log --grep=TransparentJitter` |
| 2026-12-04 | 原 §1 | 长期未定案路线问题归档关闭（DX11 FSR2 导出层路线等不再投入） | `git log --grep="归档关闭原"` |
| 2026-12-04 | 工程/构建 | Ninja + MSVC 头文件依赖失效由构建入口码页闸兜住（`Set-ConsoleCodePage65001` 回读校验 + 构建目录码页认证） | `git log --grep="控制台码页闸"` |
| 2026-12-04 | 测试纪律 | 枚举型判据出口可达性改为自告警断言（22 行覆盖表 + 6 例定向 + `check_reuse_domain_pin()`） | 随 `instance_reuse` 矩阵落地 |
| 2026-12-04 | NGX 配置 | `NgxRenderPreset` 的 `5..15` 区间决定维持现状（仅修正两处配置注释） | `git log --grep="NgxRenderPreset 取值说明"` |
| 2026-12-04 | D3D 事实 | `D*` 深度纹理在任何 bind 组合下均建不出 SRV（真设备 11×3 矩阵闭合） | 实测结论条目 |
| 2026-12-04 | NGX 日志 | `depth_srv_fmt_unmapped` 的 Error 等级维持现状（健康会话 `R32G8X24_TYPELESS` 下 0 行） | 决策条目（无代码改动） |
| 2026-12-04 | NGX 契约 | provider 三态值与 `ngx_provider_pick::Mode` 编译期 `static_assert` 绑死；收窄位比较注释 | `git log --grep="provider 三态值与纯决策层的 Mode"` |
| 2026-12-02 | NGX 初始化 | 第 9 步 500 ms 结算等待改由实际绑定入口归因（`proxy == 0` 才付）并抽纯层 `settle_wait_ms()` | `git log --grep="首次初始化的结算等待"` |
| 2026-12-01 | NGX 选档 | 选档与区间判据搬入 `NgxParamMap` 纯函数层，`rewrite_interval_pick` 增区间否证与 `rewrite=` 日志字段 | `git log --grep="兜底改写加区间否证"` |
| 2026-12-01 | NGX 归还 | 归还路径增一次性 `ngx_core let_go` 日志及诊断开关 `DX11FSRBRIDGE_FORCE_NGX_RELEASE` | `git log --grep="归还路径加一次性日志"` |
| 2026-12-01 | NGX HDR | `NgxHdr` 由三态 + auto 四级探测链收敛为两态 `{0,1}` 并新增 `hdr_mode` 快照行（`set_hdr` 后于 §38 清理） | `git log --grep="NgxHdr 改为两态"` |
| 2026-12-01 | 文档规范 | 文档内指向本仓代码的裸行号引用统一改为「符号名 + 特征串」定位 | `git log --grep="裸行号引用改为符号名"` |
| 2026-11-30 | NGX 账本 | 重建尾部 `g_prev_key` 两处回写各自补上整块账本条目与对抗变异 | `git log --grep="为重建尾部的 g_prev_key 回写补判据"` |
| 2026-11-30 | NGX 账本 | `ensure_instance` 跨 key 复用动作块三行补整块账本条目（均被同长度变异判红） | `git log --grep="把跨 key 实例复用判据搬进纯决策层"` |
| 2026-11-29 | 焦点日志 | 焦点日志块按后端分流（2026-11-14 修，11-29 收口）：`ngx` 下不再报 FFX 信息，补 `entry=` 并修正锁存缺陷 | `f945231`、`1a9df8f`、`987e43d` |
| 2026-11-29 | DLSS 选档 | 9/9 非默认渲染精度全部 `create_feature ok=1` 实机验收（2026-11-13 测，11-29 收口） | `5f37dd6`、`a37c965`、`b632cc5` |
| 2026-11-24 | NGX 安全 | NGX 参数袋（`NVSDK_NGX_Parameter` 虚表）厂商调用补 SEH 守卫（新增 `NgxParamGuard.h` 9 个 POD 包装） | `b87c859` |
| 2026-11-23 | issue #19 | NVNGX 启动即静默退出：修正 `k_idx_set_hdr_metadata` 槽号 `39→40`、按原表长度克隆及按原 vtable 登记 | `970c5e0`、`87de7f6`、`ecc12f7`、`12841a5`、`36d3ea4` |
| 2026-11-23 | issue #20 | 随包 OptiScaler 启动期缺 TLS 槽崩溃（第三方缺陷，`not planned` 关闭，绕过 `StreamlineSpoofing=false`） | `f334ce7` |
| 2026-11-23 | 平台事实 | 本游戏退出不执行 `DllMain(DLL_PROCESS_DETACH)` 与 CRT `atexit`；透明队列抖动汇总改为每 30 s 运行期心跳 | `fbf650e` |
| 2026-11-14 | 原 §2 | 代码注释悬空编号清理（27 处）与 `NgxBackend.cpp` 本文件漂移行号自引用锚点化（2026-12-04 收尾） | `git log --grep="行号自引用"` |
| 2026-11-13 | NGX 画面 | NGX 后端画面与平台验证完成并随 2.5.0 发版（`NgxHdr` 默认改 `0` 避免 `IsHDR` 拖影） | `40a6d8e`、`d76a437`、`9e1d301` |
| 2026-11-13 | NGX 平台 | 非 NVIDIA 平台支持借用外部实现呈现 DLSS 接口，随 2.5.0 发版 | `c67daf5`、`40a6d8e` |
| 2026-11-13 | 多实例 | `FbSingleInstance` 缺省恢复 `0`（纠正 `d76a437` 误改回 `1`）+ NGX 后端真全局单实例强制只接管一个 | `d76a437`、`379f343`、`f9e52b3`、`68ed170` |
| 2026-11-13 | 自动选型 | `FbBackend=auto` 按显卡型号选后端 + 安装器补 DLSS 运行时，随 2.5.0 发版 | `af3f9ad`、`42020f2` |
| 2026-11-13 | NGX 准入 | `create_feature` 参数性失败按输入 key 重试（构建/单测/实机通过） | `5f37dd6` |
| 2026-11-13 | NGX 准入 | DLSS 选档改由 NGX 合法区间查询决定（不再假设固定比例） | `5f37dd6`、`b632cc5` |
| 2026-11-12 | 上游 OptiScaler | 帧生成开启 HDR 时画面发灰（上游缺陷，本地补丁绕过并实机通过） | `d95e4e1`、`d6b02459` |
| 2026-11-12 | 上游 OptiScaler | 游戏退出后进程卡死需手动结束（上游 issue #512 未修，本仓无动作，已归档） | `02a36b2` |
| 2026-11-10 | 构建管线 | 发布管线启用 NGX 构型（2 个编译所需 NGX 头随仓库分发） | `a291cc7` / `git log --grep="chore(ngx)"` |
| 2026-11-10 | 文档同步 | `third_party/ngx/README.md` 按现状重写（列 2 头、禁用第 3 头原因、升级 5 步） | `git log --grep="chore(ngx)"` |
